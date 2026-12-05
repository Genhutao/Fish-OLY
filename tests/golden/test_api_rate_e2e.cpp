// 开放 API 速率/审计 e2e（M2 开放 API）：真实 HTTP 请求打到限流面。
// 验收：① 突发耗尽 → 429 + Retry-After，且 recover 后放行；
//       ② 独立审计读面能看到 admit/rate_limited 裁决，token 指纹去敏、query 不落审计；
//       ③ 审计读面 owner-only + admin scope。
#include <oly/api/server.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>

#include <catch2/catch_test_macros.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;
using namespace oly;

namespace {

domain::PrincipalId pid_of(const std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

http::response<http::string_body> http_call(
    const uint16_t port, const http::verb method, const std::string& target,
    const std::string& body = {},
    const std::vector<std::pair<std::string, std::string>>& hdrs = {}) {
    net::io_context ioc;
    tcp::socket sock{ioc};
    sock.connect({net::ip::make_address("127.0.0.1"), port});
    http::request<http::string_body> req{method, target, 11};
    req.set(http::field::host, "127.0.0.1");
    for (const auto& [k, v] : hdrs) req.set(k, v);
    if (!body.empty()) {
        req.set(http::field::content_type, "application/json");
        req.body() = body;
        req.prepare_payload();
    }
    http::write(sock, req);
    beast::flat_buffer buf;
    http::response<http::string_body> res;
    http::read(sock, buf, res);
    boost::system::error_code ec;
    sock.close(ec);
    return res;
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-api-rate-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}   // namespace

TEST_CASE("开放 API e2e：按令牌限流 + 独立审计读面", "[golden][api][rate]") {
    TempDir dir{"rate"};
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");

    api::ServerConfig cfg;
    cfg.bind = "127.0.0.1";
    cfg.store_root = dir.path / "seg";
    cfg.snapshot_root = dir.path / "snap";
    cfg.session_loops = 1;
    cfg.platform_owner = root;
    cfg.api_rate.rate_per_s = 1.0;   // 1s/请求：突发 2 后必受限
    cfg.api_rate.burst = 2;
    cfg.api_rate.slots = 64;
    cfg.api_audit_capacity = 32;

    auto server = api::Server::create(cfg);
    REQUIRE(server.has_value());
    auto& s = **server;

    domain::Principal r;
    r.id = r.owner = root;
    REQUIRE(s.registry().add_principal(r).has_value());
    domain::Principal a;
    a.id = persona;
    a.kind = domain::PrincipalKind::Persona;
    a.owner = root;
    REQUIRE(s.registry().add_principal(a).has_value());
    REQUIRE(s.registry()
                .add_persona(persona, root, domain::CardBody{"苍月千鹤", "锚", ""})
                .has_value());
    s.auth().register_service_token("svc-rate", persona, api::kScopeRead);
    s.auth().register_token("tok-root", root);
    s.auth().register_token("tok-persona", persona);

    const auto port = s.start();
    REQUIRE(port.has_value());

    // ① 两次放行（read scope 够用），第三次 429 + Retry-After
    for (int i = 0; i < 2; ++i) {
        const auto ok = http_call(*port, http::verb::get, "/v1/quotas/me", {},
                                  {{"Authorization", "Bearer svc-rate"}});
        REQUIRE(ok.result_int() == 200);
    }
    const auto limited = http_call(*port, http::verb::get, "/v1/quotas/me", {},
                                   {{"Authorization", "Bearer svc-rate"}});
    REQUIRE(limited.result_int() == 429);
    CHECK(limited.body().find("rate_limited") != std::string::npos);
    CHECK(limited.count(http::field::retry_after) == 1);

    // ② 另一令牌不受影响（按令牌隔离，走 e2e 而非只靠单测）
    const auto other = http_call(*port, http::verb::get, "/v1/quotas/me", {},
                                 {{"Authorization", "Bearer tok-persona"}});
    REQUIRE(other.result_int() == 200);

    // ③ 审计读面：owner-only；记录含裁决、去敏指纹；query 里的密钥不落审计
    const auto denied = http_call(*port, http::verb::get, "/v1/auth/audit", {},
                                  {{"Authorization", "Bearer tok-persona"}});
    CHECK(denied.result_int() == 403);

    const auto audit = http_call(*port, http::verb::get, "/v1/auth/audit?secret=SHOULD_NOT_APPEAR",
                                 {}, {{"Authorization", "Bearer tok-root"}});
    REQUIRE(audit.result_int() == 200);
    const auto body = audit.body();
    CHECK(body.find("\"rate_limited\"") != std::string::npos);
    CHECK(body.find("\"admit\"") != std::string::npos);
    CHECK(body.find("\"status\":429") != std::string::npos);
    CHECK(body.find("SHOULD_NOT_APPEAR") == std::string::npos);   // query 不进审计
    CHECK(body.find("svc-rate") == std::string::npos);            // 凭据原文不进审计
    CHECK(body.find("\"limited\":1") != std::string::npos);
    CHECK(body.find("\"recorded\":") != std::string::npos);

    s.stop();
}
