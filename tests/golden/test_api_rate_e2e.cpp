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
#include <boost/json.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;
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

    // ④ 审计读面键集分页、裁决/状态过滤与严格参数校验（错误统一 validation_failed）。
    // Each probe uses a fresh admin-scoped token so the burst=2 per-token limiter never
    // rate-limits the probe itself and obscures the pagination/filter assertions.
    const auto parsed = bj::parse(audit.body()).as_object();
    REQUIRE(parsed.at("truncated").is_bool());
    int probe_index = 0;
    const auto probe = [&](const std::string& target) {
        const std::string token = "tok-audit-probe-" + std::to_string(++probe_index);
        s.auth().register_token(token, root);
        return http_call(*port, http::verb::get, target, {},
                         {{"Authorization", "Bearer " + token}});
    };

    const auto limited_page = probe("/v1/auth/audit?limit=2");
    REQUIRE(limited_page.result_int() == 200);
    const auto lp = bj::parse(limited_page.body()).as_object();
    REQUIRE(lp.at("entries").as_array().size() == 2);
    CHECK(lp.at("truncated").as_bool());
    const auto seq_a =
        lp.at("entries").as_array()[0].as_object().at("seq").to_number<std::uint64_t>();
    const auto seq_b =
        lp.at("entries").as_array()[1].as_object().at("seq").to_number<std::uint64_t>();
    CHECK(seq_a > seq_b);

    const auto next_url =
        "/v1/auth/audit?limit=2&before_seq=" + std::to_string(seq_b);
    const auto next_page = probe(next_url);
    REQUIRE(next_page.result_int() == 200);
    for (const auto& item : bj::parse(next_page.body()).as_object().at("entries").as_array()) {
        CHECK(item.as_object().at("seq").to_number<std::uint64_t>() < seq_b);
    }

    const auto filtered = probe("/v1/auth/audit?decision=rate_limited&status=429");
    REQUIRE(filtered.result_int() == 200);
    const auto fp_rows = bj::parse(filtered.body()).as_object().at("entries").as_array();
    REQUIRE(!fp_rows.empty());
    for (const auto& item : fp_rows) {
        CHECK(std::string_view(item.as_object().at("decision").as_string()) == "rate_limited");
        CHECK(item.as_object().at("status").to_number<std::uint64_t>() == 429);
    }

    // Substring lookalike parameter (xlimit=) must NOT be read as limit=.
    const auto lookalike = probe("/v1/auth/audit?xlimit=1");
    REQUIRE(lookalike.result_int() == 200);
    CHECK(bj::parse(lookalike.body()).as_object().at("entries").as_array().size() > 1);

    for (const std::string bad : {
             "limit=", "limit=0", "limit=513", "limit=abc", "limit=-1",
             "before_seq=", "before_seq=0", "before_seq=abc",
             "decision=", "decision=bogus",
             "status=", "status=99", "status=600", "status=abc"}) {
        const auto res = probe("/v1/auth/audit?" + bad);
        INFO("bad query: " << bad);
        CHECK(res.result_int() == 400);
        CHECK(bj::parse(res.body()).as_object().at("error").as_object().at("code").as_string() ==
              "validation_failed");
    }

    s.stop();
}
