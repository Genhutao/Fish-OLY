// P2：驱动态跨重启一致（docs/04-engineering.md）。
//
// 驱动态（energy/streak/cooldown/activity_ema）是累加量，事实流里没有"每拍"这一维
// （纯静默拍不落事实、非 Social 拍不推进能量），所以**无法重算**，只能随快照物化。
// 这条用例把"停机写快照 → 恢复后回灌"整条链路钉住：
//   ① 跑若干拍让 energy 偏离初值；
//   ② 停机（quiesce 拍快照）；
//   ③ 新 Host 同目录恢复后挂**新**驱动 → 状态必须是停机前那一份，而不是满血 1.0。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/session/deliberation.hpp>
#include <oly/session/shard.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}
SessionId sid_of(std::string_view s) {
    return SessionId::from_string(s).value();
}

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kAlice = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
constexpr const char* kSess = "01ARZ3NDEKTSV4RRFFQ69G5FDY";

void build_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    domain::Principal a;
    a.id = pid_of(kAlice);
    a.kind = domain::PrincipalKind::Persona;
    a.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(a).has_value());
    REQUIRE(reg.add_persona(pid_of(kAlice), pid_of(kRoot),
                            domain::CardBody{"苍月千鹤", "锚", ""})
                .has_value());
    domain::Session s;
    s.id = sid_of(kSess);
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院。";
    s.members.push_back(domain::Member{pid_of(kRoot), domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

session::IdentitySource snapshot_of(domain::DomainRegistry& reg) {
    auto snap = std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1));
    return [s = std::move(snap)] { return s; };
}

// 点名驱动：被点名才发言 → 拍内必走一次 speak，energy 每次 -0.2
session::DeliberationConfig mention_only() {
    session::DeliberationConfig cfg;
    session::AttentionWeights w{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    w.mention = 2.0f;
    cfg.weights = w;
    cfg.score.tau_base = 0.5f;
    cfg.score.hard_cooldown = 0;
    return cfg;
}

}   // namespace

TEST_CASE("P2：停机快照承载驱动态，恢复后回灌而非满血", "[golden][snapshot][scoring]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-scoring-snap-" + UlidFactory{}.next().str());
    const auto seg = dir / "seg";
    const auto snaps = dir / "snap";
    const auto sid = sid_of(kSess);

    domain::DomainRegistry reg;
    build_world(reg);

    gateway::FakeProvider prov({"【千鹤】花开一瞬。", "【千鹤】月已上。"});
    gateway::Gateway gw(prov);

    session::ScoringState before;
    std::size_t snap_files = 0;

    // ── 第一段：跑几拍让 energy 偏离初值，然后停机（quiesce 拍快照）────
    {
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        REQUIRE(host->create_session(sid, 0).has_value());

        auto drv = std::make_unique<session::DeliberationDriver>(
            pid_of(kAlice), gw, std::vector<std::string>{"……"}, mention_only());
        REQUIRE(host->attach_autonomy(sid, pid_of(kAlice), std::move(drv)));

        host->start();
        session::Command c;
        c.id = CommandId::from_string("01ARZ3NDEKTSV4RRFFQ69G5G2Z").value();
        c.actor = pid_of(kRoot);
        c.action = session::CmdAction::SendMessage;
        c.text = "苍月千鹤。";
        REQUIRE(host->post(sid, c));
        std::this_thread::sleep_for(std::chrono::milliseconds(250));

        const auto* d = host->session(sid)->autonomy_driver_of(pid_of(kAlice));
        REQUIRE(d != nullptr);
        // 读数必须在**停机之后**：拍泵线程还在推进 energy，测试线程此刻导出的
        // 可能是"再过一拍之前"的旧值，而 quiesce 写进快照的是更新后的值——
        // 两者不等就会偶发 `after != before`（实测过）。停机后无并发，读的才是
        // 快照里那一份。
        host->stop();   // quiesce → 逐会话写快照（此后无并发驱动）
        REQUIRE(d->export_scoring(before));
        REQUIRE(before.energy < 1.0f);   // 真的消耗过，否则下面的断言没有区分力
    }

    for (const auto& e : std::filesystem::directory_iterator(snaps / sid.str())) {
        if (e.path().extension() == ".bin") ++snap_files;
    }
    REQUIRE(snap_files >= 1);

    // ── 第二段：同目录恢复，新驱动必须继承停机前那份驱动态 ─────────────
    {
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        REQUIRE(host->recover_session(sid, 0).has_value());

        auto fresh = std::make_unique<session::DeliberationDriver>(
            pid_of(kAlice), gw, std::vector<std::string>{"……"}, mention_only());
        REQUIRE(host->attach_autonomy(sid, pid_of(kAlice), std::move(fresh)));

        const auto* d = host->session(sid)->autonomy_driver_of(pid_of(kAlice));
        REQUIRE(d != nullptr);
        session::ScoringState after;
        REQUIRE(d->export_scoring(after));
        // 逐位相等：快照按 IEEE754 位型直写，恢复即原值（不是"接近"）
        REQUIRE(after == before);
        REQUIRE(after.energy < 1.0f);
    }
}
