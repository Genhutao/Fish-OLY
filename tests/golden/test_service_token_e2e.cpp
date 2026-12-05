// 开放 API 服务令牌 e2e（M2 开放）：scope 限定的第三方凭据。
// 验收：
//   ① 只有平台 Owner 能签发；主体不能是平台 Owner；未知 scope = 400；
//   ② read 令牌能读、不能写（403 insufficient_scope）；
//   ③ read+reply 令牌能写会话内容；
//   ④ 服务令牌不能自我繁殖（换全权人类令牌也不行）。
#include <oly/api/server.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>

#include <catch2/catch_test_macros.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <filesystem>
#include <string>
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
               ("oly-svc-e2e-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}   // namespace

TEST_CASE("服务令牌 e2e：scope 收缩、不可自我繁殖、owner-only 签发", "[golden][api][auth]") {
    TempDir dir{"scope"};
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());

    oly::api::ServerConfig cfg;
    cfg.store_root = dir.path / "seg";
    cfg.snapshot_root = dir.path / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 50;
    cfg.platform_owner = root;

    auto srv = oly::api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;
    {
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
    }
    auto& host = s.bootstrap_host();
    {
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "月下庭院。";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{persona, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        REQUIRE(host.create_session(sid, 0).has_value());
    }
    s.identity_shard().publish_now();
    s.allow(sid, root);
    s.auth().register_token("tok-root", root);
    s.auth().register_token("tok-persona", persona);

    const auto port = s.start();
    REQUIRE(port.has_value());
    const std::string msgs = "/v1/sessions/" + sid.str() + "/messages";

    // ① 签发 read-only 服务令牌（主体 = 会话成员 persona）
    std::string svc_read;
    {
        const auto res = http_call(
            *port, http::verb::post, "/v1/auth/service-tokens",
            R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FBW","scopes":["read"]})",
            {{"Authorization", "Bearer tok-root"}});
        REQUIRE(res.result_int() == 200);
        const auto v = bj::parse(res.body());
        svc_read = bj::value_to<std::string>(v.at("token"));
        CHECK(svc_read.rfind("svc-", 0) == 0);
        CHECK(bj::value_to<std::string>(v.at("kind")) == "service");
        CHECK(v.at("scopes").as_array().size() == 1);
    }
    // ② read 令牌：能读、不能写
    {
        const auto me = http_call(*port, http::verb::get, "/v1/me", {},
                                  {{"Authorization", "Bearer " + svc_read}});
        CHECK(me.result_int() == 200);
        const auto read = http_call(*port, http::verb::get, msgs, {},
                                    {{"Authorization", "Bearer " + svc_read}});
        CHECK(read.result_int() == 200);
        const auto write = http_call(*port, http::verb::post, msgs,
                                     R"({"text":"（第三方）不该写进这里。"})",
                                     {{"Authorization", "Bearer " + svc_read}});
        REQUIRE(write.result_int() == 403);
        CHECK(write.body().find("insufficient_scope") != std::string::npos);
        // owner-only 平台读面：scope 救不了"不是平台 owner"
        const auto tier = http_call(*port, http::verb::get, "/v1/tier/status", {},
                                    {{"Authorization", "Bearer " + svc_read}});
        CHECK(tier.result_int() == 403);
    }
    // ③ reply 令牌：能写（read+reply 是最小可用组合）
    {
        const auto issued = http_call(
            *port, http::verb::post, "/v1/auth/service-tokens",
            R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FBW","scopes":["read","reply"]})",
            {{"Authorization", "Bearer tok-root"}});
        REQUIRE(issued.result_int() == 200);
        const auto svc_reply =
            bj::value_to<std::string>(bj::parse(issued.body()).at("token"));
        const auto write = http_call(*port, http::verb::post, msgs,
                                     R"({"text":"（第三方）庭院安好。"})",
                                     {{"Authorization", "Bearer " + svc_reply},
                                      {"Idempotency-Key", "svc-1"}});
        CHECK(write.result_int() == 202);
        CHECK(write.body().find("denied") == std::string::npos);
    }
    // ④ 服务令牌不能自我繁殖（新签发口与 M0 公开口都堵上）
    {
        const auto self = http_call(
            *port, http::verb::post, "/v1/auth/service-tokens",
            R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FBW","scopes":["admin"]})",
            {{"Authorization", "Bearer " + svc_read}});
        CHECK(self.result_int() == 403);
        const auto mint_user = http_call(
            *port, http::verb::post, "/v1/auth/tokens",
            R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})",
            {{"Authorization", "Bearer " + svc_read}});
        CHECK(mint_user.result_int() == 403);
    }
    // ⑤ 签发纪律：非 owner 403、主体为平台 owner 400、未知 scope 400
    {
        const auto not_owner = http_call(
            *port, http::verb::post, "/v1/auth/service-tokens",
            R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FBW","scopes":["read"]})",
            {{"Authorization", "Bearer tok-persona"}});
        CHECK(not_owner.result_int() == 403);

        const auto owner_subject = http_call(
            *port, http::verb::post, "/v1/auth/service-tokens",
            R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","scopes":["read"]})",
            {{"Authorization", "Bearer tok-root"}});
        CHECK(owner_subject.result_int() == 400);

        const auto bad_scope = http_call(
            *port, http::verb::post, "/v1/auth/service-tokens",
            R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FBW","scopes":["write"]})",
            {{"Authorization", "Bearer tok-root"}});
        CHECK(bad_scope.result_int() == 400);

        const auto no_scopes = http_call(
            *port, http::verb::post, "/v1/auth/service-tokens",
            R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FBW","scopes":[]})",
            {{"Authorization", "Bearer tok-root"}});
        CHECK(no_scopes.result_int() == 400);

        const auto unknown_principal = http_call(
            *port, http::verb::post, "/v1/auth/service-tokens",
            R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5ZZZ","scopes":["read"]})",
            {{"Authorization", "Bearer tok-root"}});
        CHECK(unknown_principal.result_int() == 404);
    }

    s.stop();
}
