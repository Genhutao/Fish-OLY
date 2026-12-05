// 跨节点会话交接 e2e（M2 最后一项）：两个真实 Server + 真实 TCP。
// 验收：源侧 REST 发起 handoff → 目标侧收包 handler 重建 store/运行态/装配物 →
//       目标侧 resident + 历史消息一条不少 + 源侧已摘除（不再受理）。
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

template <typename F>
bool poll_until(F&& pred, const int timeout_ms = 8000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

std::size_t count_occurrences(const std::string_view body, const std::string_view needle) {
    std::size_t n = 0;
    for (std::size_t at = body.find(needle); at != std::string_view::npos;
         at = body.find(needle, at + needle.size())) {
        ++n;
    }
    return n;
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-handoff-e2e-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void bootstrap(oly::api::Server& s, const domain::PrincipalId root,
               const domain::PrincipalId persona, const domain::SessionId sid) {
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
    domain::Session sess;
    sess.id = sid;
    sess.owner = root;
    sess.canon = "月下庭院。";
    sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
    sess.members.push_back(domain::Member{persona, domain::SessionRole::Member, 0});
    REQUIRE(s.registry().create_session(sess).has_value());
}

}   // namespace

TEST_CASE("跨节点交接 e2e：历史随会话跨 TCP 搬家", "[golden][handoff]") {
    TempDir dir{"move"};
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());

    // ── 目标节点：只装配收包端，session 在盘上但不在内存里 ──
    oly::api::ServerConfig bcfg;
    bcfg.bind = "127.0.0.1";
    bcfg.store_root = dir.path / "target" / "seg";
    bcfg.snapshot_root = dir.path / "target" / "snap";
    bcfg.session_loops = 1;
    bcfg.tick_period_ms = 50;
    bcfg.platform_owner = root;
    bcfg.handoff_listen = true;
    bcfg.handoff_listen_port = 0;
    auto target = oly::api::Server::create(bcfg);
    REQUIRE(target.has_value());
    bootstrap(**target, root, persona, sid);
    const auto target_http_port = (*target)->start();
    REQUIRE(target_http_port.has_value());
    const auto target_port = (*target)->handoff_port();
    REQUIRE(target_port != 0);
    CHECK_FALSE((*target)->bootstrap_host().resident(sid));

    // ── 源节点：装配发送端，会话在内存里且有历史 ──
    oly::api::ServerConfig acfg;
    acfg.bind = "127.0.0.1";
    acfg.store_root = dir.path / "source" / "seg";
    acfg.snapshot_root = dir.path / "source" / "snap";
    acfg.session_loops = 1;
    acfg.tick_period_ms = 50;
    acfg.platform_owner = root;
    acfg.handoff_peer_node = "target";
    acfg.handoff_peer_host = "127.0.0.1";
    acfg.handoff_peer_port = target_port;
    auto source = oly::api::Server::create(acfg);
    REQUIRE(source.has_value());
    auto& src = **source;
    bootstrap(src, root, persona, sid);
    REQUIRE(src.bootstrap_host().create_session(sid, 0).has_value());
    src.identity_shard().publish_now();
    src.allow(sid, root);
    src.auth().register_token("tok-root", root);
    const auto source_port = src.start();
    REQUIRE(source_port.has_value());

    constexpr int kMessages = 3;
    for (int i = 0; i < kMessages; ++i) {
        const auto r = http_call(
            *source_port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
            R"({"text":"（用户）第 )" + std::to_string(i) + R"( 句。"})",
            {{"Authorization", "Bearer tok-root"},
             {"Idempotency-Key", "handoff-" + std::to_string(i)}});
        REQUIRE(r.result_int() == 202);
    }
    // 先证消息真的落到源的历史（否则"目标没消息"分不清是交接坏了还是源没写）
    REQUIRE(poll_until([&] {
        const auto r = http_call(*source_port, http::verb::get,
                                 "/v1/sessions/" + sid.str() + "/messages", {},
                                 {{"Authorization", "Bearer tok-root"}});
        return count_occurrences(r.body(), "第 ") >= static_cast<std::size_t>(kMessages);
    }));

    // ── 发起交接：跨 TCP 搬载荷 + 双面确认 ──
    const auto h = http_call(*source_port, http::verb::post,
                             "/v1/sessions/" + sid.str() + "/handoff", {},
                             {{"Authorization", "Bearer tok-root"}});
    INFO("handoff body: " + h.body());
    REQUIRE(h.result_int() == 200);

    // 源侧已摘除：不再驻留
    CHECK_FALSE(src.bootstrap_host().resident(sid));
    // 目标侧已驻留：会话与历史都在（resident 是 RCU 读面，异步完成后可见）
    REQUIRE(poll_until([&] { return (*target)->bootstrap_host().resident(sid); }));

    // 目标侧身份层可见 + 读历史（验"零丢失"）
    (*target)->identity_shard().publish_now();
    (*target)->allow(sid, root);
    (*target)->auth().register_token("tok-root", root);
    const auto msgs = http_call(*target_http_port, http::verb::get,
                                "/v1/sessions/" + sid.str() + "/messages", {},
                                {{"Authorization", "Bearer tok-root"}});
    CHECK(msgs.result_int() == 200);
    CHECK(count_occurrences(msgs.body(), "第 ") >= static_cast<std::size_t>(kMessages));

    // 目标侧还能继续受理新消息（不是"能读不能写"的假迁移）
    const auto added = http_call(
        *target_http_port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
        R"({"text":"（用户）交接后第四句。"})",
        {{"Authorization", "Bearer tok-root"}, {"Idempotency-Key", "handoff-after-3"}});
    CHECK(added.result_int() == 202);

    src.stop();
    (*target)->stop();
}
