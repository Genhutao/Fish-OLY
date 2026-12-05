// 第二档收口 e2e：① 公开签发口 bootstrap 令牌门槛；② 非 loopback 明文 fail-fast。
#include <oly/api/server.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>

#include <catch2/catch_test_macros.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <filesystem>
#include <string>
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
               ("oly-closeout-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}   // namespace

TEST_CASE("第二档收口 e2e：签发口 bootstrap 门槛 + 明文暴露 fail-fast", "[golden][closeout]") {
    TempDir dir{"boot"};
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");

    // ① 非 loopback 且未声明 plaintext_allowed → 启动失败（TLS 由 sidecar 终结）
    api::ServerConfig bad;
    bad.bind = "0.0.0.0";
    bad.store_root = dir.path / "bad";
    auto refused = api::Server::create(bad);
    REQUIRE(refused.has_value());
    const auto started = (*refused)->start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().code == "api:plaintext-exposed");

    // ② bootstrap 门槛：无令牌 401，错令牌 403，正确引导令牌签发成功
    api::ServerConfig cfg;
    cfg.bind = "127.0.0.1";
    cfg.store_root = dir.path / "seg";
    cfg.snapshot_root = dir.path / "snap";
    cfg.session_loops = 1;
    cfg.platform_owner = root;
    cfg.bootstrap_token = "boot-secret";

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
    s.identity_shard().publish_now();
    const auto port = s.start();
    REQUIRE(port.has_value());

    const auto body = R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FBW"})";
    const auto none = http_call(*port, http::verb::post, "/v1/auth/tokens", body);
    CHECK(none.result_int() == 401);
    const auto wrong = http_call(*port, http::verb::post, "/v1/auth/tokens", body,
                                 {{"Authorization", "Bearer wrong"}});
    CHECK(wrong.result_int() == 403);
    const auto ok = http_call(*port, http::verb::post, "/v1/auth/tokens", body,
                              {{"Authorization", "Bearer boot-secret"}});
    REQUIRE(ok.result_int() == 200);
    CHECK(ok.body().find("token") != std::string::npos);

    s.stop();
}
