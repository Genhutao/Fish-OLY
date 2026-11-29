// oly-server —— M0 开发服务器入口：装配单世界（根用户 + 一角色 + 一会话），
// 监听 REST + WS（10）。Ctrl+C 终止（信号处理随 M1 统一接入进程流）。
#include <oly/api/server.hpp>
#include <oly/app/budget.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/identity/shard.hpp>
#include <oly/log/log.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>

using namespace oly;

namespace {

log::Level level_from_env() {
    const char* v = std::getenv("OLY_LOG_LEVEL");
    if (v == nullptr) return log::Level::Info;
    const std::string s{v};
    if (s == "trace") return log::Level::Trace;
    if (s == "debug") return log::Level::Debug;
    if (s == "warn") return log::Level::Warn;
    if (s == "error") return log::Level::Error;
    return log::Level::Info;
}

// 部署期容量从环境注入（P1 上限参数化）：入口不再写死 loop/io 数。
// 返回 default 当变量缺失/非法/越界；上界防御防止误配拉起海量线程。
std::size_t size_from_env(const char* name, const std::size_t def,
                          const std::size_t lo, const std::size_t hi) {
    const char* v = std::getenv(name);
    if (v == nullptr || *v == '\0') return def;
    char* end = nullptr;
    const unsigned long long n = std::strtoull(v, &end, 10);
    if (end == v || *end != '\0') return def;
    if (n < lo || n > hi) return def;
    return static_cast<std::size_t>(n);
}

}   // namespace

int main(const int argc, char** argv) {
    const uint16_t port = argc > 1 ? static_cast<uint16_t>(std::atoi(argv[1])) : 8080;
    const std::filesystem::path root_dir = argc > 2 ? argv[2] : "data";

    // 观测面（E1）：级别随环境装载（M2-0 形态；热调随 M2-1 P03）
    log::init(level_from_env(), std::getenv("OLY_LOG_FILE"));

    oly::api::ServerConfig cfg;
    cfg.port = port;
    cfg.store_root = root_dir / "seg";
    cfg.snapshot_root = root_dir / "snap";
    // 部署期定容（docs/16 L4）：默认仍为 2/2/100ms，可按 CPU 与负载调优。
    cfg.session_loops = size_from_env("OLY_SESSION_LOOPS", 2, 1, 256);
    cfg.api_io_threads = size_from_env("OLY_API_IO_THREADS", 2, 1, 256);
    cfg.tick_period_ms = size_from_env("OLY_TICK_MS", 100, 1, 60000);

    auto srv = oly::api::Server::create(cfg);
    if (!srv.has_value()) {
        std::fprintf(stderr, "server create failed: %s\n", srv.error().message.c_str());
        return 1;
    }
    auto& s = **srv;

    // 引导世界：根用户 + 角色 + 单会话
    const auto root_pid = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    const auto persona_pid = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
    {
        domain::Principal r;
        r.id = r.owner = root_pid;
        (void)s.registry().add_principal(r);
        domain::Principal a;
        a.id = persona_pid;
        a.kind = domain::PrincipalKind::Persona;
        a.owner = root_pid;
        (void)s.registry().add_principal(a);
        (void)s.registry().add_persona(persona_pid, root_pid, domain::CardBody{"苍月千鹤", "锚", ""});

        // 身份分片同镜像（快照路径权限源；drain_once 直驱，池未启动前完成）
        (void)s.identity_shard().post(identity::AddPrincipalCmd{r});
        (void)s.identity_shard().post(identity::AddPrincipalCmd{a});
        (void)s.identity_shard().post(
            identity::AddPersonaCmd{persona_pid, root_pid, domain::CardBody{"苍月千鹤", "锚", ""}});
        s.identity_shard().drain_once();
    }

    auto& host = s.bootstrap_host();
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    {
        domain::Session sess;
        sess.id = sid;
        sess.owner = root_pid;
        sess.canon = "月下庭院：青石铺地，桂影婆娑。";
        sess.members.push_back(domain::Member{root_pid, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{persona_pid, domain::SessionRole::Member, 0});
        (void)s.registry().create_session(sess);
        (void)host.create_session(sid, 0);
    }
    s.allow(sid, root_pid);
    s.auth().register_token("dev-root", root_pid);

    const auto actual = s.start();
    if (!actual.has_value()) {
        std::fprintf(stderr, "listen failed: %s\n", actual.error().message.c_str());
        return 1;
    }

    // 线程预算断言（P25/E4）：启动即核对，预算外线程 = 架构回归
    {
        const auto budget = app::ThreadBudget::standard(cfg.session_loops, cfg.api_io_threads);
        const auto bad = budget.check(1, cfg.api_io_threads, cfg.session_loops, 1, 1, 1);
        for (const auto& r : budget.rows) {
            OLY_LOG_INFO(app, "budget thread={} n={} note={}", r.name, r.n, r.note);
        }
        if (!bad.empty()) {
            for (const auto& r : bad) {
                OLY_LOG_CRITICAL(app, "budget mismatch thread={} actual={}", r.name, r.n);
            }
        }
    }

    OLY_LOG_INFO(app, "app listening addr=127.0.0.1 port={} session={} token=dev-root",
                 static_cast<unsigned>(*actual), sid.str());

    for (;;) {
        std::this_thread::sleep_for(std::chrono::hours(1));
    }
}
