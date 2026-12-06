// 串门协议 e2e（M3 生态）：真实 HTTP 授予访客令牌 → 公开场景切片 → 回归摘要。
// 验收要点：
//   ① 访客令牌只在 VisitRegistry——用它打普通 API 必须 401（不能提权）；
//   ② 场景切片只含 canon + 有界消息，不含成员/角色/presence（去敏）；
//   ③ 令牌绑定单一会话 / 过期 / 满容即拒；
//   ④ 回归摘要落进程流 audit（visit.granted / visit.returned）。
#include <oly/api/server.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/process/process.hpp>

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

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-visit-e2e-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::size_t count_occurrences(const std::string_view body, const std::string_view needle) {
    std::size_t n = 0;
    for (std::size_t at = body.find(needle); at != std::string_view::npos;
         at = body.find(needle, at + needle.size())) {
        ++n;
    }
    return n;
}

}   // namespace

TEST_CASE("串门 e2e：访客令牌 → 公开场景切片 → 回归摘要", "[golden][visit]") {
    TempDir dir{"flow"};
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto visitor = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());

    api::ServerConfig cfg;
    cfg.bind = "127.0.0.1";
    cfg.store_root = dir.path / "seg";
    cfg.snapshot_root = dir.path / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 50;
    cfg.platform_owner = root;
    cfg.visit_capacity = 4;
    cfg.visit_scene_limit = 8;

    auto server = api::Server::create(cfg);
    REQUIRE(server.has_value());
    auto& s = **server;

    domain::Principal r;
    r.id = r.owner = root;
    REQUIRE(s.registry().add_principal(r).has_value());
    domain::Principal v;
    v.id = visitor;
    v.kind = domain::PrincipalKind::Persona;
    v.owner = root;
    REQUIRE(s.registry().add_principal(v).has_value());
    domain::Session sess;
    sess.id = sid;
    sess.owner = root;
    sess.canon = "月下庭院。";
    sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
    sess.members.push_back(domain::Member{visitor, domain::SessionRole::Member, 0});
    REQUIRE(s.registry().create_session(sess).has_value());
    REQUIRE(s.bootstrap_host().create_session(sid, 0).has_value());
    s.identity_shard().publish_now();
    s.allow(sid, root);
    s.auth().register_token("tok-root", root);
    const auto port = s.start();
    REQUIRE(port.has_value());

    // 宿主写 3 条消息（场景切片应看到它们）
    for (int i = 0; i < 3; ++i) {
        const auto m = http_call(
            *port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
            R"({"text":"（用户）第 )" + std::to_string(i) + R"( 句。"})",
            {{"Authorization", "Bearer tok-root"},
             {"Idempotency-Key", "visit-e2e-" + std::to_string(i)}});
        REQUIRE(m.result_int() == 202);
    }
    REQUIRE(poll_until([&] {
        const auto g = http_call(*port, http::verb::get,
                                 "/v1/sessions/" + sid.str() + "/messages", {},
                                 {{"Authorization", "Bearer tok-root"}});
        return count_occurrences(g.body(), "第 ") >= 3;
    }));

    // ── 授予访客令牌（owner + admin）──
    const auto grant = http_call(
        *port, http::verb::post, "/v1/sessions/" + sid.str() + "/visits",
        R"({"visitor_principal_id":")" + visitor.str() + R"(","ttl_ms":60000})",
        {{"Authorization", "Bearer tok-root"}});
    INFO("grant body: " + grant.body());
    REQUIRE(grant.result_int() == 200);
    // 从响应体提取 token
    const auto bp = grant.body().find("\"token\":\"");
    REQUIRE(bp != std::string::npos);
    const auto te = grant.body().find('"', bp + 10);
    REQUIRE(te != std::string::npos);
    const std::string vt = grant.body().substr(bp + 9, te - (bp + 9));
    REQUIRE(vt.rfind("vis-", 0) == 0);

    // ① 访客令牌不能用于普通 API（不在 Auth 表 → 401）
    const auto escalated = http_call(*port, http::verb::get, "/v1/me", {},
                                     {{"Authorization", "Bearer " + vt}});
    CHECK(escalated.result_int() == 401);

    // ② 公开场景切片：只含 canon + 消息；去敏（无 members/role/presence）
    const auto scene = http_call(*port, http::verb::get,
                                 "/v1/sessions/" + sid.str() + "/visits/scene", {},
                                 {{"X-Visit-Token", vt}});
    INFO("scene body: " + scene.body());
    REQUIRE(scene.result_int() == 200);
    CHECK(scene.body().find("月下庭院") != std::string::npos);
    CHECK(count_occurrences(scene.body(), "第 ") >= 3);
    CHECK(scene.body().find("\"members\"") == std::string::npos);
    CHECK(scene.body().find("\"role\"") == std::string::npos);
    CHECK(scene.body().find("\"presence\"") == std::string::npos);

    // ③ 跨会话使用 → 403（令牌绑定单一会话）
    const auto other = SessionId::from_bytes(UlidFactory{}.next().bytes());
    const auto cross = http_call(*port, http::verb::get,
                                 "/v1/sessions/" + other.str() + "/visits/scene", {},
                                 {{"X-Visit-Token", vt}});
    CHECK(cross.result_int() == 403);

    // ④ owner 台账读面：issued=1, active=1
    const auto status = http_call(*port, http::verb::get, "/v1/visits/status", {},
                                  {{"Authorization", "Bearer tok-root"}});
    REQUIRE(status.result_int() == 200);
    CHECK(status.body().find("\"issued\":1") != std::string::npos);
    CHECK(status.body().find("\"active\":1") != std::string::npos);

    // ⑤ 回归：提交 seen_seqs → 摘要 → 令牌撤销（再用即 403）
    const auto ret = http_call(*port, http::verb::post,
                               "/v1/sessions/" + sid.str() + "/visits/return",
                               R"({"seen_seqs":[1,2,3]})", {{"X-Visit-Token", vt}});
    INFO("return body: " + ret.body());
    REQUIRE(ret.result_int() == 200);
    CHECK(ret.body().find("\"digest\"") != std::string::npos);
    CHECK(ret.body().find("\"revoked\":true") != std::string::npos);
    const auto after = http_call(*port, http::verb::get,
                                 "/v1/sessions/" + sid.str() + "/visits/scene", {},
                                 {{"X-Visit-Token", vt}});
    CHECK(after.result_int() == 403);

    // ⑥ 审计：进程流落了 visit.granted + visit.returned
    auto proc = process::ProcessStream::open_read_only(dir.path / "seg" / "process");
    REQUIRE(proc.has_value());
    const auto evs = proc->replay(0, 64);
    REQUIRE(evs.has_value());
    std::size_t n_granted = 0, n_returned = 0;
    for (const auto& e : *evs) {
        if (e.type == visit::kVisitGranted) ++n_granted;
        if (e.type == visit::kVisitReturned) ++n_returned;
    }
    CHECK(n_granted == 1);
    CHECK(n_returned == 1);

    s.stop();
}
