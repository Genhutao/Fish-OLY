// 主备复制 e2e（M2 多节点·数据面）：两个真实 Server + **真实 TCP**，然后接管。
// 验收（对应 docs/03 §22.2 的「节点 kill -9 接管零事件丢失」）：
//   ① 备份节点通过 replica 端口收到主的**已持久前缀**，持久游标追平；
//   ② owner 读面看得到每流 source/mirrored/lag 与收包侧清单；
//   ③ 主停掉后，用备份的 replica_root 作为 store_root 起一次恢复——消息一条不少
//      （"零丢失"的精确含义：已镜像前缀零丢失；未镜像的尾段由 RPO 决定）。
// 注意：三个 Server 都在同一测试进程里，但复制走的是 loopback TCP（长度前缀帧），
// 与跨机器部署是同一条代码路径。
#include <oly/api/server.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/replica/replica.hpp>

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
bool poll_until(F&& pred, const int timeout_ms = 8000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

// 数一段读面里的消息条数（每条 message 在 JSON 里有一个 "text" 字段）。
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
               ("oly-replica-e2e-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

const replica::StreamStatus* find_stream(const std::vector<replica::StreamStatus>& v,
                                         const std::string_view key) {
    for (const auto& s : v) {
        if (s.stream == key) return &s;
    }
    return nullptr;
}

}   // namespace

TEST_CASE("主备复制 e2e：TCP 追平 → 主下线 → 备份目录接管", "[golden][replica]") {
    TempDir dir{"takeover"};
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    const std::string sess_key =
        events::stream_key(events::StreamRef{events::StreamKind::Session, sid.bytes()});

    // ── 备份节点：接受副本，落 <root>/replica（接管时它就是 store_root）──
    oly::api::ServerConfig bcfg;
    bcfg.bind = "127.0.0.1";
    bcfg.store_root = dir.path / "backup" / "seg";
    bcfg.snapshot_root = dir.path / "backup" / "snap";
    bcfg.session_loops = 1;
    bcfg.tick_period_ms = 50;
    bcfg.replica_listen = true;
    bcfg.replica_listen_port = 0;   // 临时端口
    bcfg.replica_root = dir.path / "backup" / "replica";
    bcfg.replica_interval_ms = 0;   // 轮次由测试显式驱动（确定性）

    auto backup = oly::api::Server::create(bcfg);
    REQUIRE(backup.has_value());
    REQUIRE((*backup)->start().has_value());
    const auto replica_port = (*backup)->replica_port();
    REQUIRE(replica_port != 0);
    CHECK((*backup)->replica_receive_enabled());
    CHECK_FALSE((*backup)->replica_ship_enabled());

    // ── 主节点：向备份送持久前缀 ──
    oly::api::ServerConfig acfg;
    acfg.bind = "127.0.0.1";
    acfg.store_root = dir.path / "primary" / "seg";
    acfg.snapshot_root = dir.path / "primary" / "snap";
    acfg.session_loops = 1;
    acfg.tick_period_ms = 50;
    acfg.platform_owner = root;
    acfg.replica_peer_node = "backup";
    acfg.replica_peer_host = "127.0.0.1";
    acfg.replica_peer_port = replica_port;
    acfg.replica_interval_ms = 0;

    const auto bootstrap_primary = [&](oly::api::Server& s) {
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
    };

    std::size_t messages_before = 0;
    std::optional<uint64_t> durable_before;
    {
        auto primary = oly::api::Server::create(acfg);
        REQUIRE(primary.has_value());
        auto& p = **primary;
        REQUIRE(p.replica_ship_enabled());
        bootstrap_primary(p);
        REQUIRE(p.bootstrap_host().create_session(sid, 0).has_value());
        p.identity_shard().publish_now();
        p.allow(sid, root);
        p.auth().register_token("tok-root", root);
        const auto port = p.start();
        REQUIRE(port.has_value());

        constexpr int kMessages = 3;
        for (int i = 0; i < kMessages; ++i) {
            const auto r = http_call(
                *port, http::verb::post, "/v1/sessions/" + sid.str() + "/messages",
                R"({"text":"（用户）第 )" + std::to_string(i) + R"( 句。"})",
                {{"Authorization", "Bearer tok-root"},
                 {"Idempotency-Key", "replica-" + std::to_string(i)}});
            REQUIRE(r.result_int() == 202);
            CHECK(r.body().find("denied") == std::string::npos);
        }
        // 先证消息落到会话历史（否则"没复制"分不清是复制坏了还是消息没到）
        REQUIRE(poll_until([&] {
            const auto r = http_call(*port, http::verb::get,
                                     "/v1/sessions/" + sid.str() + "/messages", {},
                                     {{"Authorization", "Bearer tok-root"}});
            return count_occurrences(r.body(), "第 ") >= static_cast<std::size_t>(kMessages);
        }));

        // ① 追平：主送一轮 + 备份收口一轮，交替到 lag 归零。
        // 判据用**游标**而不是"跑过一轮"：source 是主的持久前缀，mirrored 是备份的
        // 持久游标，两者相等才叫"已镜像"，这才是接管能丢多少数据的定量说明。
        REQUIRE(poll_until([&] {
            (void)p.run_replica_once();
            (void)(*backup)->run_replica_once();
            const auto st = p.replica_status();
            const auto* row = find_stream(st, sess_key);
            return row != nullptr && row->source.has_value() && row->mirrored.has_value() &&
                   *row->source == *row->mirrored && row->lag == 0;
        }));

        const auto st = p.replica_status();
        const auto* row = find_stream(st, sess_key);
        REQUIRE(row != nullptr);
        CHECK(row->lag == 0);
        CHECK(row->source == row->mirrored);
        durable_before = row->source;
        CHECK(p.replica_last_error().empty());

        // 连接复用必须可量化：多轮追平只建 1 条连接，其余都是 reuses。
        const auto net = p.rpc_stats();
        REQUIRE(net.has_value());
        CHECK(net->calls >= 2);
        CHECK(net->connections_created == 1);
        CHECK(net->reuses == net->calls - 1);
        CHECK(net->failures == 0);
        CHECK(net->pool_busy == 0);

        // 备份侧：收到的流与持久游标（"我收到了什么"必须可查）
        const auto received = (*backup)->replica_received();
        REQUIRE(received.size() == 1);
        CHECK(received.front().first == sess_key);
        CHECK(received.front().second == durable_before);

        // ② 运维读面（owner-only）
        const auto status = http_call(*port, http::verb::get, "/v1/replica/status", {},
                                      {{"Authorization", "Bearer tok-root"}});
        REQUIRE(status.result_int() == 200);
        CHECK(status.body().find("\"ship_enabled\":true") != std::string::npos);
        CHECK(status.body().find(sess_key) != std::string::npos);
        CHECK(status.body().find("\"lag\":0") != std::string::npos);

        const auto net_status = http_call(*port, http::verb::get, "/v1/rpc/status", {},
                                          {{"Authorization", "Bearer tok-root"}});
        REQUIRE(net_status.result_int() == 200);
        CHECK(net_status.body().find("\"enabled\":true") != std::string::npos);
        CHECK(net_status.body().find("\"connections_created\":1") != std::string::npos);
        CHECK(net_status.body().find("\"reuses\":") != std::string::npos);

        p.auth().register_token("tok-persona", persona);
        const auto denied = http_call(*port, http::verb::get, "/v1/replica/status", {},
                                      {{"Authorization", "Bearer tok-persona"}});
        CHECK(denied.result_int() == 403);
        const auto net_denied = http_call(*port, http::verb::get, "/v1/rpc/status", {},
                                          {{"Authorization", "Bearer tok-persona"}});
        CHECK(net_denied.result_int() == 403);

        // 手动追平口与复制线同一条 pass（owner + admin scope）
        const auto sync = http_call(*port, http::verb::post, "/v1/replica/sync", "{}",
                                    {{"Authorization", "Bearer tok-root"}});
        REQUIRE(sync.result_int() == 200);
        CHECK(sync.body().find("\"sent\":0") != std::string::npos);

        // 记下主侧读面的消息条数（接管后必须一致）
        const auto readback = http_call(*port, http::verb::get,
                                        "/v1/sessions/" + sid.str() + "/messages", {},
                                        {{"Authorization", "Bearer tok-root"}});
        messages_before = count_occurrences(readback.body(), "第 ");
        // The three user messages are the replicated prefix this test controls.
        // A reflection/autonomy append may land after the last sync and is not part
        // of the mirrored prefix, so do not require the readback to stop at exactly 3.
        REQUIRE(messages_before >= static_cast<std::size_t>(kMessages));

        p.stop();
    }
    // 主已下线（进程被杀的最接近形态：不再有任何写入者）
    (*backup)->stop();

    // ── ③ 接管：用备份的 replica_root 作为 store_root 起一次恢复 ──
    oly::api::ServerConfig ccfg;
    ccfg.bind = "127.0.0.1";
    ccfg.store_root = bcfg.replica_root;   // 备份目录 = 新的段目录（布局原样，无需导出）
    ccfg.snapshot_root = dir.path / "takeover" / "snap";
    ccfg.session_loops = 1;
    ccfg.tick_period_ms = 50;
    ccfg.platform_owner = root;

    auto next = oly::api::Server::create(ccfg);
    REQUIRE(next.has_value());
    auto& n = **next;
    bootstrap_primary(n);
    REQUIRE(n.bootstrap_host().recover_session(sid, 0).has_value());
    n.identity_shard().publish_now();
    n.allow(sid, root);
    n.auth().register_token("tok-root", root);
    const auto port = n.start();
    REQUIRE(port.has_value());

    // 消息一条不少（已镜像前缀零丢失）：逐条核对测试写入的三条用户消息。
    const auto after = http_call(*port, http::verb::get,
                                 "/v1/sessions/" + sid.str() + "/messages", {},
                                 {{"Authorization", "Bearer tok-root"}});
    REQUIRE(after.result_int() == 200);
    CHECK(count_occurrences(after.body(), "第 ") >= 3u);
    for (int i = 0; i < 3; ++i) {
        CHECK(after.body().find("第 " + std::to_string(i) + " 句") != std::string::npos);
    }

    // 接管侧的持久游标 = 主下线前的持久游标（副本是逐字的那一段）
    CHECK(n.replica_status().empty());   // 接管节点未配置复制（角色已切换）
    n.stop();
}

TEST_CASE("主备复制 e2e：旧 epoch 主在复制线发现后拒绝 session 写",
          "[golden][replica][fence]") {
    TempDir dir{"fence-e2e"};
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());

    api::ServerConfig bcfg;
    bcfg.bind = "127.0.0.1";
    bcfg.store_root = dir.path / "backup" / "seg";
    bcfg.snapshot_root = dir.path / "backup" / "snap";
    bcfg.session_loops = 1;
    bcfg.tick_period_ms = 50;
    bcfg.replica_listen = true;
    bcfg.replica_listen_port = 0;
    bcfg.replica_root = dir.path / "backup" / "replica";
    bcfg.replica_interval_ms = 0;
    bcfg.replica_epoch = 2;   // backup has already been promoted past the old primary

    auto backup = api::Server::create(bcfg);
    REQUIRE(backup.has_value());
    REQUIRE((*backup)->start().has_value());
    const auto replica_port = (*backup)->replica_port();
    REQUIRE(replica_port != 0);

    api::ServerConfig acfg;
    acfg.bind = "127.0.0.1";
    acfg.store_root = dir.path / "primary" / "seg";
    acfg.snapshot_root = dir.path / "primary" / "snap";
    acfg.session_loops = 1;
    acfg.tick_period_ms = 50;
    acfg.platform_owner = root;
    acfg.replica_peer_node = "backup";
    acfg.replica_peer_host = "127.0.0.1";
    acfg.replica_peer_port = replica_port;
    acfg.replica_interval_ms = 0;
    acfg.replica_epoch = 1;

    {
        auto primary = api::Server::create(acfg);
        REQUIRE(primary.has_value());
        auto& p = **primary;
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(p.registry().add_principal(r).has_value());
        domain::Principal a;
        a.id = persona;
        a.kind = domain::PrincipalKind::Persona;
        a.owner = root;
        REQUIRE(p.registry().add_principal(a).has_value());
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "栅栏庭院。";
        sess.members.push_back({root, domain::SessionRole::Owner, 0});
        sess.members.push_back({persona, domain::SessionRole::Member, 0});
        REQUIRE(p.registry().create_session(sess).has_value());
        REQUIRE(p.bootstrap_host().create_session(sid, 0).has_value());
        p.identity_shard().publish_now();
        p.allow(sid, root);
        p.auth().register_token("tok-root", root);
        const auto port = p.start();
        REQUIRE(port.has_value());

        const auto first = http_call(*port, http::verb::post,
                                     "/v1/sessions/" + sid.str() + "/messages",
                                     R"({"text":"before-fence"})",
                                     {{"Authorization", "Bearer tok-root"}});
        REQUIRE(first.result_int() == 202);
        REQUIRE(poll_until([&] {
            const auto r = http_call(*port, http::verb::get,
                                     "/v1/sessions/" + sid.str() + "/messages", {},
                                     {{"Authorization", "Bearer tok-root"}});
            return r.result_int() == 200 &&
                   r.body().find("before-fence") != std::string::npos;
        }));

        // The next replication pass asks for the backup cursor with epoch 1 and
        // must latch this node as fenced.
        (void)p.run_replica_once();
        REQUIRE(poll_until([&] { return p.replica_fenced(); }));

        const auto blocked = http_call(*port, http::verb::post,
                                       "/v1/sessions/" + sid.str() + "/messages",
                                       R"({"text":"must-not-write"})",
                                       {{"Authorization", "Bearer tok-root"}});
        CHECK(blocked.result_int() == 503);
        CHECK(blocked.body().find("fenced") != std::string::npos);

        // Reads stay available for diagnosis.
        const auto history = http_call(*port, http::verb::get,
                                       "/v1/sessions/" + sid.str() + "/messages", {},
                                       {{"Authorization", "Bearer tok-root"}});
        CHECK(history.result_int() == 200);
        CHECK(history.body().find("before-fence") != std::string::npos);
        p.stop();
    }
    (*backup)->stop();
}
