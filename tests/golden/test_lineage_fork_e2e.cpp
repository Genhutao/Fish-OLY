// D2：fork / 谱系读面 / 父链只读继承 / 兄弟隔离 / discard。
// 反证点：若 lineage 未与会话创建同 loop 原子接线，fork 后 lineage 读面为空；
// 若父链未拼接，子会话消息历史为空。
#include <oly/api/server.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>

#include <catch2/catch_test_macros.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <algorithm>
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
              const std::string& body = {}, const std::string& token = {}) {
    net::io_context ioc;
    net::ip::tcp::socket sock{ioc};
    sock.connect({net::ip::make_address("127.0.0.1"), port});
    http::request<http::string_body> req{method, target, 11};
    req.set(http::field::host, "127.0.0.1");
    if (!token.empty()) req.set(http::field::authorization, "Bearer " + token);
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
bool until(F&& pred, const int timeout_ms = 4000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

std::size_t msg_count(const std::string& body) {
    const auto v = bj::parse(body);
    return v.at("messages").as_array().size();
}

}   // namespace

TEST_CASE("D2：fork 谱系接线 + 父链继承 + 兄弟隔离 + discard", "[golden][d2]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-d2-" + UlidFactory{}.next().str());
    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    cfg.session_loops = 2;
    cfg.tick_period_ms = 25;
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
    const auto tr = call(*port, http::verb::post, "/v1/auth/tokens",
                         R"({"principal_id":")" + root.str() + R"("})");
    REQUIRE(tr.result_int() == 200);
    const auto token = std::string(bj::parse(tr.body()).at("token").as_string());
    auto req = [&](const http::verb m, const std::string& t, const std::string& b = {}) {
        return call(*port, m, t, b, token);
    };

    const auto members = R"([{"principal_id":")" + root.str() + R"(","role":"owner"},)"
                         R"({"principal_id":")" + persona.str() + R"(","role":"member"}])";
    const auto parent_res = req(http::verb::post, "/v1/sessions",
                                R"({"canon":"月下庭院。","members":)" + members + "}");
    REQUIRE(parent_res.result_int() == 202);
    const auto parent = std::string(bj::parse(parent_res.body()).at("session_id").as_string());
    REQUIRE(until([&] {
        return req(http::verb::post, "/v1/sessions/" + parent + "/messages",
                   R"({"text":"起。"})").result_int() == 202;
    }));

    // 父会话产生 3 条消息（每条独立 command_id 走幂等路径）
    for (int i = 0; i < 3; ++i) {
        const auto mr = req(http::verb::post, "/v1/sessions/" + parent + "/messages",
                            R"({"text":"父句)" + std::to_string(i) + R"(","command_id":")" +
                                UlidFactory{}.next().str() + R"("})");
        REQUIRE(mr.result_int() == 202);
    }
    REQUIRE(until([&] {
        const auto r = req(http::verb::get, "/v1/sessions/" + parent + "/messages?limit=20");
        return r.result_int() == 200 && msg_count(r.body()) >= 3;
    }));
    const auto pm = req(http::verb::get, "/v1/sessions/" + parent);
    const auto committed = static_cast<uint64_t>(
        bj::parse(pm.body()).at("committed_seq").to_number<double>());
    REQUIRE(committed >= 3);

    // ── fork A：从父已提交位点分叉 ───────────────────────────────
    const auto f1 = req(http::verb::post, "/v1/sessions/" + parent + "/fork",
                        R"({"offset_seq":)" + std::to_string(committed) + "}");
    REQUIRE(f1.result_int() == 202);
    const auto child_a = std::string(bj::parse(f1.body()).at("session_id").as_string());
    REQUIRE(until([&] {
        return req(http::verb::get, "/v1/sessions/" + child_a + "/lineage").result_int() == 200;
    }));
    const auto la = bj::parse(req(http::verb::get, "/v1/sessions/" + child_a + "/lineage").body());
    REQUIRE(std::string(la.at("parent_id").as_string()) == parent);
    REQUIRE(la.at("chain").as_array().size() >= 1);

    // 关键反证：子会话读面必须继承父链历史（不复制事件，按段现场解码）
    REQUIRE(until([&] {
        const auto r = req(http::verb::get, "/v1/sessions/" + child_a + "/messages?limit=20");
        return r.result_int() == 200 && msg_count(r.body()) >= 3;
    }));
    const auto cm = req(http::verb::get, "/v1/sessions/" + child_a + "/messages?limit=20");
    const auto cm_parsed = bj::parse(cm.body());
    const auto& arr = cm_parsed.at("messages").as_array();
    bool saw_parent = false;
    for (const auto& m : arr) {
        if (std::string(m.as_object().at("text").as_string()).find("父句") != std::string::npos) saw_parent = true;
    }
    REQUIRE(saw_parent);

    // ── 兄弟支 B：更早位点分叉，链长度不同且互不污染 ─────────────
    const auto f2 = req(http::verb::post, "/v1/sessions/" + parent + "/fork",
                        R"({"offset_seq":1})");
    REQUIRE(f2.result_int() == 202);
    const auto child_b = std::string(bj::parse(f2.body()).at("session_id").as_string());
    REQUIRE(until([&] {
        return req(http::verb::get, "/v1/sessions/" + child_b + "/lineage").result_int() == 200;
    }));
    const auto lb = bj::parse(req(http::verb::get, "/v1/sessions/" + child_b + "/lineage").body());
    REQUIRE(lb.at("offset_seq").to_number<uint64_t>() == 1);
    REQUIRE(std::string(lb.at("parent_id").as_string()) == parent);

    // ── discard：封存 B 与子孙，A 不受影响 ──────────────────────
    REQUIRE(req(http::verb::post, "/v1/sessions/" + child_b + "/discard").result_int() == 202);
    REQUIRE(until([&] {
        const auto r = req(http::verb::get, "/v1/sessions/" + child_b + "/lineage");
        return r.result_int() == 200 && bj::parse(r.body()).at("sealed").as_bool();
    }));
    const auto la2 = bj::parse(req(http::verb::get,
                                   "/v1/sessions/" + child_a + "/lineage").body());
    REQUIRE_FALSE(la2.at("sealed").as_bool());
    REQUIRE(req(http::verb::post, "/v1/sessions/" + child_b + "/fork",
                R"({"offset_seq":1})").result_int() == 409);

    s.stop();
}
