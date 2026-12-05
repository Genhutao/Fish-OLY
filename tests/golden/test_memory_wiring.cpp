// 记忆面生产接线（docs/04-engineering.md）：记忆是事实流的确定性派生，不单独持久化。
// 角色挂驱动时，运行时把本会话历史折成一条 Summary 入册 → 召回有内容。
//
// 这条用例盯的是"记忆在生产形态下到底有没有东西"：此前 memory::Store 生产零实例，
// 驱动 config.memory 永远为空，召回永远返回空——再快的检索也没有对象。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/memory/memory.hpp>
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

}   // namespace

TEST_CASE("记忆面：角色挂驱动即按历史入册，召回可见", "[golden][memory][wiring]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-mem-wire-" + UlidFactory{}.next().str());
    const auto seg = dir / "seg";
    const auto snaps = dir / "snap";
    const auto sid = sid_of(kSess);

    domain::DomainRegistry reg;
    build_world(reg);
    memory::Store store;   // 跨会话共享的记忆册（生产由 Server 持有）

    // ── 第一段：留下两轮对话历史 ────────────────────────────────────
    {
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        hd.memory = &store;
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        REQUIRE(host->create_session(sid, 0).has_value());
        host->start();
        for (const auto [text, id] :
             {std::pair{"青石上落了一片桂叶。", "01ARZ3NDEKTSV4RRFFQ69G5G2Z"},
              std::pair{"她说今晚不必点灯。", "01ARZ3NDEKTSV4RRFFQ69G5G3A"}}) {
            session::Command c;
            c.id = CommandId::from_string(id).value();
            c.actor = pid_of(kRoot);
            c.action = session::CmdAction::SendMessage;
            c.text = text;
            REQUIRE(host->post(sid, c));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        host->stop();
    }

    // ── 第二段：恢复 + 挂驱动（此刻才入册；驱动是装配方最后挂的）──────
    {
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        hd.memory = &store;
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        REQUIRE(host->recover_session(sid, 0).has_value());

        gateway::FakeProvider prov({"【千鹤】嗯。"});
        gateway::Gateway gw(prov);
        session::DeliberationConfig cfg;
        cfg.memory = &store;
        auto drv = std::make_unique<session::DeliberationDriver>(
            pid_of(kAlice), gw, std::vector<std::string>{"……"}, cfg);
        REQUIRE(host->attach_autonomy(sid, pid_of(kAlice), std::move(drv)));

        // 入册是同步的（装配期单线程）：挂上即可见
        const auto view = store.view();
        REQUIRE(view != nullptr);
        const domain::PrincipalId rooms[]{pid_of(kRoot)};
        std::vector<memory::Recalled> hits;
        view->recall(pid_of(kAlice), rooms, "桂叶", 100, 5, hits);
        REQUIRE_FALSE(hits.empty());
        REQUIRE(hits.front().content.find("桂叶") != std::string::npos);
        REQUIRE_FALSE(hits.front().source_seqs.empty());   // 可溯源到消息 seq
    }
}
