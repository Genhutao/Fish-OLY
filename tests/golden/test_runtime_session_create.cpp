// D1：运行期建会话全链 —— API 校验 → 身份分片单写 → 快照发布 → 回调装配会话 loop。
// 反证点：若回调链缺失，身份表有会话但 runtime 未创建，POST /messages 会一直失败。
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

using namespace oly;

namespace {

using Response = http::response<http::string_body>;

Response call(const uint16_t port, const http::verb method, const std::string& target,
              const std::string& body = {}, const std::string& token = "tok-root") {
    net::io_context ioc;
    net::ip::tcp::socket sock{ioc};
    sock.connect({net::ip::make_address("127.0.0.1"), port});
    http::request<http::string_body> req{method, target, 11};
    req.set(http::field::host, "127.0.0.1");
    req.set(http::field::authorization, "Bearer " + token);
    if (!body.empty()) {
        req.set(http::field::content_type, "application/json");
        req.body() = body;
        req.prepare_payload();
    }
    http::write(sock, req);
    beast::flat_buffer buf;
    Response res;
    http::read(sock, buf, res);
    boost::system::error_code ec;
    sock.close(ec);
    return res;
}

template <typename F>
bool until(F&& pred, const int timeout_ms = 3000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

std::string members_json(const domain::PrincipalId owner, const domain::PrincipalId member) {
    return R"([{"principal_id":")" + owner.str() + R"(","role":"owner"},)"
           R"({"principal_id":")" + member.str() + R"(","role":"member"}])";
}

}   // namespace

TEST_CASE("D1：运行期建会话经身份分片回调装配 runtime", "[golden][d1]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-d1-" + UlidFactory{}.next().str());
    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 2;
    cfg.tick_period_ms = 50;
    const auto root = domain::PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    const auto persona = domain::PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
    cfg.platform_owner = root;

    auto srv = api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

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
    s.identity_shard().publish_now();
    (void)s.bootstrap_host();

    const auto port = s.start();
    REQUIRE(port.has_value());

    // 鉴权：必须先用真实签发接口拿 token（硬编码 tok-root 不被 auth 接受）
    const auto tr = call(*port, http::verb::post, "/v1/auth/tokens",
                         R"({"principal_id":")" + root.str() + R"("})");
    REQUIRE(tr.result_int() == 200);
    const auto token = std::string(bj::parse(tr.body()).at("token").as_string());
    auto req = [&](const http::verb m, const std::string& t, const std::string& b = {}) {
        return call(*port, m, t, b, token);
    };

    // ── 校验路径：每个拒绝都有确定状态码 ─────────────────────────
    const auto good = R"({"canon":"月下庭院。","members":)" + members_json(root, persona) + "}";
    REQUIRE(req(http::verb::post, "/v1/sessions",
                 R"({"canon":"","members":)" + members_json(root, persona) + "}").result_int() == 400);
    REQUIRE(req(http::verb::post, "/v1/sessions",
                 R"({"canon":"x","members":[{"principal_id":")" + root.str() + R"(","role":"owner"}]})").result_int() == 400);
    // actor 非 Owner → 403
    REQUIRE(req(http::verb::post, "/v1/sessions",
                 R"({"canon":"x","members":)" + members_json(persona, root) + "}").result_int() == 403);

    // ── 正常路径 ───────────────────────────────────────────────────
    const auto res = req(http::verb::post, "/v1/sessions", good);
    REQUIRE(res.result_int() == 202);
    const auto out = bj::parse(res.body());
    const auto sid_str = std::string(out.at("session_id").as_string());
    const auto sid = domain::SessionId::from_string(sid_str);
    REQUIRE(sid.has_value());

    // 身份权威表可见（apply + publish 已落）
    REQUIRE(until([&] {
        return req(http::verb::get, "/v1/sessions/" + sid_str).result_int() == 200;
    }));
    // 关键反证：runtime 必须在会话 loop 上被装配，否则消息端点永远拒绝。
    const auto msg = R"({"text":"新会话第一句。","command_id":")" +
                     UlidFactory{}.next().str() + R"("})";
    REQUIRE(until([&] {
        return req(http::verb::post, "/v1/sessions/" + sid_str + "/messages", msg).result_int() == 202;
    }));

    // 并发创建：ULID 唯一，两条会话各自独立可读
    std::vector<std::string> ids;
    for (int i = 0; i < 4; ++i) {
        const auto r2 = req(http::verb::post, "/v1/sessions", good);
        REQUIRE(r2.result_int() == 202);
        ids.push_back(std::string(bj::parse(r2.body()).at("session_id").as_string()));
    }
    std::sort(ids.begin(), ids.end());
    REQUIRE(std::adjacent_find(ids.begin(), ids.end()) == ids.end());
    for (const auto& id : ids) {
        REQUIRE(until([&] {
            return req(http::verb::get, "/v1/sessions/" + id).result_int() == 200;
        }));
    }

    s.stop();
}
