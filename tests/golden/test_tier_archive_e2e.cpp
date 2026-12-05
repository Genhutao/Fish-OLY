// 归档装配 e2e（M2 开放·归档层）：真实 REST + 真实段存储 + 文件 sink。
// 验收：
//   ① 会话流与进程流都被登记并镜像到 durable 前缀（lag 归零）；
//   ② owner 读面可见每流游标，非 owner 403；
//   ③ 重启后 sink 游标对齐 → 零重发（run_once 返回 0，行数不变）。
#include <oly/api/server.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/tier/tier.hpp>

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

template <typename F>
bool poll_until(F&& pred, const int timeout_ms = 5000) {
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
               ("oly-tier-e2e-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

const tier::StreamStatus* find_stream(const std::vector<tier::StreamStatus>& v,
                                      const std::string_view key) {
    for (const auto& s : v) {
        if (s.stream == key) return &s;
    }
    return nullptr;
}

}   // namespace

TEST_CASE("归档装配 e2e：会话/进程流镜像、owner 读面、重启零重发", "[golden][tier]") {
    TempDir dir{"archive"};
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    const std::string sess_key =
        events::stream_key(events::StreamRef{events::StreamKind::Session, sid.bytes()});

    oly::api::ServerConfig cfg;
    cfg.store_root = dir.path / "seg";
    cfg.snapshot_root = dir.path / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 50;
    cfg.platform_owner = root;
    cfg.tier_dir = dir.path / "tier";
    cfg.tier_interval_ms = 0;   // 手动 pass：测试要确定性，不靠定时器抢跑

    // 引导（首启与重启共用一份；重启走 recover 而不是 create）
    const auto bootstrap = [&](oly::api::Server& s, const bool recover) {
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
        auto& host = s.bootstrap_host();
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "月下庭院。";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{persona, domain::SessionRole::Member, 0});
        REQUIRE(s.registry().create_session(sess).has_value());
        REQUIRE((recover ? host.recover_session(sid, 0) : host.create_session(sid, 0))
                    .has_value());
        s.identity_shard().publish_now();
        s.allow(sid, root);
        s.auth().register_token("tok-root", root);
    };

    std::uint64_t rows_before = 0;
    {
        auto srv = oly::api::Server::create(cfg);
        REQUIRE(srv.has_value());
        auto& s = **srv;
        REQUIRE(s.tier_enabled());
        bootstrap(s, /*recover=*/false);
        const auto port = s.start();
        REQUIRE(port.has_value());

        // ① 一条消息（会话流事实）
        const auto msg = http_call(*port, http::verb::post,
                                   "/v1/sessions/" + sid.str() + "/messages",
                                   R"({"text":"（用户）庭院安好。"})",
                                   {{"Authorization", "Bearer tok-root"},
                                    {"Idempotency-Key", "tier-1"}});
        REQUIRE(msg.result_int() == 202);
        CHECK(msg.body().find("denied") == std::string::npos);   // 权限裁决未拒绝
        const auto saw_message = poll_until([&] {
            const auto r = http_call(*port, http::verb::get,
                                     "/v1/sessions/" + sid.str() + "/messages", {},
                                     {{"Authorization", "Bearer tok-root"}});
            return r.body().find("庭院安好") != std::string::npos;
        });
        // 先证"消息真的落到会话历史"（读面同源），再断言它进了归档：
        // 否则"没镜像"分不清是归档坏了还是消息根本没到。
        REQUIRE(saw_message);
        // ② 一次配置热调（进程流事实）
        const auto patched = http_call(*port, http::verb::patch, "/v1/config",
                                       R"({"deadline_ms":3000})",
                                       {{"Authorization", "Bearer tok-root"}});
        REQUIRE(patched.result_int() == 200);

        // 落盘是异步的（会话 loop → writer 收口）：跑到 durable 追平为止。
        // 判据用**游标推进**（committed ≥ 1 = 创世 + 消息），不能只看 lag==0——
        // 消息还没落盘时 lag 也是 0，那样会在"什么都还没发生"时提前通过。
        REQUIRE(poll_until([&] {
            (void)s.run_tier_once();
            const auto st = s.tier_status();
            const auto* sess = find_stream(st, sess_key);
            return sess != nullptr && sess->committed.value_or(0) >= 1 && sess->lag == 0 &&
                   st.size() >= 2;
        }));

        // 会话流：已镜像到持久游标（含创世与消息），lag 归零
        auto st = s.tier_status();
        const auto* sess = find_stream(st, sess_key);
        REQUIRE(sess != nullptr);
        CHECK(sess->committed.has_value());
        CHECK(sess->mirrored.has_value());
        CHECK(sess->committed == sess->mirrored);
        CHECK(sess->lag == 0);
        CHECK(*sess->committed >= 1);   // 创世 + message.appended（seq 0/1）

        // 进程流：config.patched 也入档（两条流各自独立游标）
        bool process_ok = false;
        for (const auto& x : st) {
            if (x.stream != sess_key) {
                process_ok = x.mirrored.has_value() && x.lag == 0;
            }
        }
        CHECK(process_ok);
        CHECK(s.tier_rows() >= 3);
        CHECK(std::filesystem::exists(s.tier_path()));
        CHECK(s.tier_last_error().empty());

        // ③ owner 读面 / 非 owner 403
        const auto status = http_call(*port, http::verb::get, "/v1/tier/status", {},
                                      {{"Authorization", "Bearer tok-root"}});
        REQUIRE(status.result_int() == 200);
        const auto body = status.body();
        CHECK(body.find("\"enabled\":true") != std::string::npos);
        CHECK(body.find("\"lag\":0") != std::string::npos);
        CHECK(body.find(sess_key) != std::string::npos);

        s.auth().register_token("tok-persona", persona);
        const auto denied = http_call(*port, http::verb::get, "/v1/tier/status", {},
                                      {{"Authorization", "Bearer tok-persona"}});
        CHECK(denied.result_int() == 403);
        const auto anon = http_call(*port, http::verb::get, "/v1/tier/status");
        CHECK(anon.result_int() == 401);

        rows_before = s.tier_rows();
        s.stop();
    }

    // ④ 重启：sink 游标从文件派生 → 已入档前缀零重发
    {
        auto srv2 = oly::api::Server::create(cfg);
        REQUIRE(srv2.has_value());
        auto& s2 = **srv2;
        bootstrap(s2, /*recover=*/true);
        CHECK(s2.tier_rows() == rows_before);   // 打开即恢复游标（行数一致）
        CHECK(s2.run_tier_once() == 0);         // 没有新持久记录 → 零重发
        CHECK(s2.tier_rows() == rows_before);

        const auto st = s2.tier_status();
        const auto* sess = find_stream(st, sess_key);
        REQUIRE(sess != nullptr);
        CHECK(sess->lag == 0);
        s2.stop();
    }
}
