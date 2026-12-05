// 记忆册落盘的装配面验收（docs/04-engineering.md R10）。
//
// 盯两件事：
//   ① 重启后册内容逐位不变（不丢窗口、不多出重复残窗）——语义等价；
//   ② 加速路径**真的生效**：挂驱动时只提交残窗（≤1 条），而不是把整段历史
//      重新折一遍。①即使不做加速也成立，只有②能证明加速没写死。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/memory/memory.hpp>
#include <oly/memory/memory_persist.hpp>
#include <oly/memory/memory_writer.hpp>
#include <oly/session/deliberation.hpp>
#include <oly/session/shard.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdio>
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
                            domain::CardBody{"\u82cd\u6708\u5343\u9e64", "\u951a", ""})
                .has_value());
    domain::Session s;
    s.id = sid_of(kSess);
    s.owner = pid_of(kRoot);
    s.canon = "\u6708\u4e0b\u5ead\u9662\u3002";
    s.members.push_back(domain::Member{pid_of(kRoot), domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

session::IdentitySource snapshot_of(domain::DomainRegistry& reg) {
    auto snap = std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1));
    return [s = std::move(snap)] { return s; };
}

}   // namespace

TEST_CASE("R10 记忆册恢复：重启后册不变，且挂驱动只补残窗", "[golden][memory][persist]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-memdump-" + UlidFactory{}.next().str());
    const auto seg = dir / "seg";
    const auto snaps = dir / "snap";
    const auto dump = dir / "memory" / "mem.bin";
    const auto sid = sid_of(kSess);
    const auto persona = pid_of(kAlice);

    session::ReflectionPolicy rp;
    rp.window_msgs = 2;

    std::size_t count_a = 0;
    std::size_t submitted_a = 0;

    // ── 第一段：跑出册 → 落盘（模拟正常停机）────────────────────────
    {
        domain::DomainRegistry reg;
        build_world(reg);
        memory::Store store;
        memory::MemoryWriter writer(store);
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        hd.memory = &store;
        hd.memory_writer = &writer;
        hd.reflection_policy = rp;
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        auto created = host->create_session(sid, 0);
        REQUIRE(created.has_value());
        auto* rt = *created;

        gateway::FakeProvider prov({"\u3010\u5343\u9e64\u3011\u55ef\u3002"});
        gateway::Gateway gw(prov);
        session::DeliberationConfig cfg;
        cfg.memory = &store;
        auto drv = std::make_unique<session::DeliberationDriver>(
            persona, gw, std::vector<std::string>{"\u2026\u2026"}, cfg);
        REQUIRE(host->attach_autonomy(sid, persona, std::move(drv)));

        uint64_t now = 0;
        const char* texts[] = {"\u9752\u77f3\u4e0a\u843d\u4e86\u4e00\u7247\u6842\u53f6\u3002",
                               "\u5979\u8bf4\u4eca\u665a\u4e0d\u5fc5\u70b9\u706f\u3002",
                               "\u591c\u98ce\u8d77\u4e86\u3002",
                               "\u8fdc\u5904\u7684\u949f\u54cd\u4e86\u4e00\u58f0\u3002"};
        for (std::size_t i = 0; i < 4; ++i) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "01ARZ3NDEKTSV4RRFFQ69G5F%02llu",
                          static_cast<unsigned long long>(i + 1));
            session::Command c;
            c.id = CommandId::from_string(buf).value();
            c.actor = pid_of(kRoot);
            c.action = session::CmdAction::SendMessage;
            c.text = texts[i];
            REQUIRE(rt->enqueue(std::move(c)) == session::SessionRuntime::Enqueue::Ok);
            (void)rt->drain(64);
            now += 50;
            (void)rt->advance_clock(now);
            (void)rt->drain(64);
        }
        // 再走一拍（无新用户消息）：让反思追上驱动在上一拍末尾发的发言，
        // 否则册的观测点比消息尾少一条，加速路径本就不应生效。
        now += 50;
        (void)rt->advance_clock(now);
        (void)rt->drain(64);
        (void)rt->quiesce();
        writer.wait_idle();

        count_a = store.candidate_count();
        submitted_a = store.submitted();
        REQUIRE(count_a >= 2);   // 两个完整窗口各成一条

        const auto items = store.export_entries();
        REQUIRE(memory::save_memory_dump(dump, items).has_value());
    }

    // ── 第二段：从盘恢复 → 会话重放 → 挂驱动 ────────────────────────
    {
        domain::DomainRegistry reg;
        build_world(reg);
        memory::Store store;
        auto loaded = memory::load_memory_dump(dump);
        REQUIRE(loaded.has_value());
        REQUIRE(loaded.value().has_value());
        REQUIRE(loaded.value()->items.size() == count_a);
        store.adopt(std::move(loaded.value()->items));
        REQUIRE(store.candidate_count() == count_a);

        memory::MemoryWriter writer(store);
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        hd.memory = &store;
        hd.memory_writer = &writer;
        hd.reflection_policy = rp;
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        auto rr = host->recover_session(sid, 0);
        REQUIRE(rr.has_value());
        REQUIRE(*rr != nullptr);
        auto* rt = *rr;
        REQUIRE(reg.session(sid)->messages.size() >= 4);   // 用户 4 条 + 角色若干发言

        // 前置：册里已折到末条消息（否则加速路径本就不该生效）
        REQUIRE(store.covered_seq(sid, persona) >= reg.session(sid)->messages.back().seq);

        const auto before_attach = store.submitted();
        gateway::FakeProvider prov({"\u3010\u5343\u9e64\u3011\u55ef\u3002"});
        gateway::Gateway gw(prov);
        session::DeliberationConfig cfg;
        cfg.memory = &store;
        auto drv = std::make_unique<session::DeliberationDriver>(
            persona, gw, std::vector<std::string>{"\u2026\u2026"}, cfg);
        REQUIRE(host->attach_autonomy(sid, persona, std::move(drv)));
        writer.wait_idle();

        // ① 册内容不变：没有因为重折而多出条目，也没有因为跳过而丢条目
        REQUIRE(store.candidate_count() == count_a);
        // ② 加速真的生效：挂驱动只提交残窗（≤1 条），而不是整段历史
        const auto submitted = store.submitted() - before_attach;
        REQUIRE(submitted <= 1);
        REQUIRE(submitted < submitted_a);

        // ③ 续写一条消息 → 增量反思沿原链推进（旧残窗被取代，不是并存）
        uint64_t now = 0;
        session::Command c;
        c.id = CommandId::from_string("01ARZ3NDEKTSV4RRFFQ69G5G99").value();
        c.actor = pid_of(kRoot);
        c.action = session::CmdAction::SendMessage;
        c.text = "\u706f\u706d\u4e86\u3002";
        REQUIRE(rt->enqueue(std::move(c)) == session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);
        now += 50;
        (void)rt->advance_clock(now);
        (void)rt->drain(64);
        writer.wait_idle();

        // 当前位点召回"灯灭了"只有一条（两条并存 = 残窗链断了）
        std::vector<memory::Recalled> hits;
        const domain::PrincipalId rooms[]{pid_of(kRoot)};
        store.view()->recall(persona, rooms, "\u706f\u706d\u4e86", 1000, 8, hits);
        std::size_t alive = 0;
        for (const auto& h : hits) {
            if (h.content.find("\u706f\u706d\u4e86") != std::string::npos) ++alive;
        }
        REQUIRE(alive == 1);
        (void)rt->quiesce();
    }
}
