// 导演命令 REST 入口 + 撤回 REST 标记的端到端验证。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/identity/shard.hpp>
#include <oly/api/server.hpp>

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;

using namespace oly;

namespace {

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kPersona = "01ARZ3NDEKTSV4RRFFQ69G5FBW";

http::response<http::string_body> call(const uint16_t port, const http::verb m,
                                       const std::string& target, const std::string& body = {}) {
    net::io_context ioc;
    net::ip::tcp::socket sock{ioc};
    sock.connect({net::ip::make_address("127.0.0.1"), port});
    http::request<http::string_body> req{m, target, 11};
    req.set(http::field::host, "127.0.0.1");
    req.set(http::field::authorization, "Bearer tok-root");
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

bool has_seq(const std::string& body, uint64_t seq, bool* recalled) {
    const auto v = bj::parse(body);
    for (const auto& m : v.at("messages").as_array()) {
        if (bj::value_to<uint64_t>(m.at("seq")) != seq) continue;
        if (recalled) *recalled = m.as_object().contains("recalled") &&
                                  bj::value_to<bool>(m.at("recalled"));
        return true;
    }
    return false;
}

}   // namespace

TEST_CASE("导演 REST：撤回标记在 REST 历史可见", "[golden][api][director][rest]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-dir-rest-" + UlidFactory{}.next().str());
    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 50;
    cfg.platform_owner = PrincipalId::from_string(kRoot).value();
    auto srv = api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    const auto root = PrincipalId::from_string(kRoot).value();
    const auto persona = PrincipalId::from_string(kPersona).value();
    {
        domain::Principal r; r.id = r.owner = root;
        REQUIRE(s.registry().add_principal(r).has_value());
        domain::Principal a; a.id = persona; a.kind = domain::PrincipalKind::Persona; a.owner = root;
        REQUIRE(s.registry().add_principal(a).has_value());
        REQUIRE(s.registry().add_persona(persona, root, domain::CardBody{"千鹤", "锚", ""}).has_value());
    }
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    {
        domain::Session sess;
        sess.id = sid; sess.owner = root; sess.canon = "月下。";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{persona, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        REQUIRE(s.bootstrap_host().create_session(sid, 0).has_value());
    }
    s.allow(sid, root);
    s.auth().register_token("tok-root", root);
    const auto port = s.start();
    REQUIRE(port.has_value());

    const auto path = "/v1/sessions/" + sid.str();
    // 用户消息：命令 id 需合法 ULID。
    const auto post = call(*port, http::verb::post, path + "/messages",
                           R"({"text":"第一句。","command_id":"01ARZ3NDEKTSV4RRFFQ69G5H01"})");
    REQUIRE(post.result_int() == 202);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    const auto before = call(*port, http::verb::get, path + "/messages?limit=20");
    REQUIRE(before.result_int() == 200);
    uint64_t target = 0;
    {
        const auto v = bj::parse(before.body());
        const auto& arr = v.at("messages").as_array();
        REQUIRE_FALSE(arr.empty());
        target = bj::value_to<uint64_t>(arr.back().at("seq"));
    }
    bool marked = true;
    REQUIRE(has_seq(before.body(), target, &marked));
    REQUIRE_FALSE(marked);   // 撤回前无标记

    // 经新 REST 端点撤回：权限在会话 loop 内 judge。
    const auto rec = call(*port, http::verb::post, path + "/director",
                          R"({"op":"recall","seq":)" + std::to_string(target) + "}");
    REQUIRE(rec.result_int() == 202);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    const auto after = call(*port, http::verb::get, path + "/messages?limit=20");
    REQUIRE(after.result_int() == 200);
    REQUIRE(has_seq(after.body(), target, &marked));
    REQUIRE(marked);   // REST 历史带撤回标记，原文仍在

    // 非法 op 必须 schema 拒绝，不进 loop。
    const auto bad = call(*port, http::verb::post, path + "/director", R"({"op":"bogus"})");
    REQUIRE(bad.result_int() == 400);
}
