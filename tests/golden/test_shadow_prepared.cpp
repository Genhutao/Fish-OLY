// P23 完整层 + P08（docs/04-engineering.md M2-4 记忆目标态）：
//   P08 模型可见即已记录——驱动在提交网关之前把提示板落成 shadow 事实
//       （decision.prepared），载荷含"板字节摘要 + manifest"。验收 = 同一 seq 的
//       板摘要逐字节一致（两次独立运行比对，等价于 kill-9 后重放重算）。
//   P23 完整层 shadow 保留窗——窗口外的观测面在读取时剪除：read_window 返回
//       shadow_pruned 与剪除计数，不返回、不编造；恢复（recover）必须精确复原
//       durable 前沿，否则剪除判定会漂移。
#include <oly/codec/codec.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/logdb/store.hpp>
#include <oly/memory/memory.hpp>
#include <oly/session/deliberation.hpp>
#include <oly/session/session_runtime.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <map>
#include <string>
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

void seed_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    domain::Principal p;
    p.id = pid_of(kAlice);
    p.kind = domain::PrincipalKind::Persona;
    p.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(p).has_value());
    REQUIRE(reg.add_persona(p.id, pid_of(kRoot), domain::CardBody{"苍月千鹤", "锚", ""}).has_value());
    domain::Session s;
    s.id = sid_of(kSess);
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院。";
    s.members.push_back(domain::Member{s.owner, domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

session::DeliberationConfig mention_only() {
    session::DeliberationConfig cfg;
    session::AttentionWeights w{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    w.mention = 2.0f;
    cfg.weights = w;
    cfg.score.tau_base = 0.5f;
    cfg.score.hard_cooldown = 0;
    return cfg;
}

void say(session::SessionRuntime& rt, const std::string& text, UlidFactory& ulids) {
    session::Command c;
    c.id = CommandId::from_bytes(ulids.next().bytes());
    c.actor = pid_of(kRoot);
    c.action = session::CmdAction::SendMessage;
    c.text = text;
    REQUIRE(rt.enqueue(c) == session::SessionRuntime::Enqueue::Ok);
    (void)rt.drain(64);
}

struct Prepared {
    uint64_t tick = 0;
    ContentId board{};
    std::vector<uint32_t> used;
    std::vector<uint8_t> truncated;
    uint32_t total = 0;
    uint32_t budget = 0;
};

// 扫一遍流：返回 seq → prepared 记录
std::map<uint64_t, Prepared> prepared_map(const logdb::SegmentStore& store) {
    std::map<uint64_t, Prepared> out;
    const auto all = store.read_range(0, 100000);
    REQUIRE(all.has_value());
    for (const auto& e : all.value()) {
        if (e.type != "decision.prepared") continue;
        codec::Decoder d(e.payload_bin);
        Prepared p;
        p.tick = d.u64();
        p.board = ContentId::from_bytes(d.content());
        for (std::size_t i = 0; i < session::kSlotCount; ++i) p.used.push_back(d.u32());
        for (std::size_t i = 0; i < session::kSlotCount; ++i) p.truncated.push_back(d.u8());
        p.total = d.u32();
        p.budget = d.u32();
        REQUIRE(d.ok());
        out.emplace(e.seq, std::move(p));
    }
    return out;
}

}   // namespace

TEST_CASE("P08 模型可见即已记录：同一 seq 板摘要逐字节一致", "[golden][shadow][p08]") {
    // 两次独立运行（不同目录/不同命令 ULID），比对同 seq 的板摘要与 manifest
    const auto run = [](const std::string& tag) {
        const auto dir = std::filesystem::temp_directory_path() /
                         ("oly-p08-" + tag + "-" + UlidFactory{}.next().str());
        domain::DomainRegistry reg;
        seed_world(reg);
        auto store = logdb::SegmentStore::open(
            dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
        REQUIRE(store.has_value());
        exec::TickWheel wheel;
        session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};
        auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
        REQUIRE(rt.has_value());

        gateway::FakeProvider prov({"【千鹤】锚点未忘。"});
        gateway::Gateway gw(prov);
        auto cfg = mention_only();
        cfg.effective = &rt->effective();
        rt->attach_autonomy(pid_of(kAlice),
                            std::make_unique<session::DeliberationDriver>(
                                pid_of(kAlice), gw, std::vector<std::string>{}, cfg));

        UlidFactory ulids;
        say(*rt, "苍月千鹤，还记得月下之约吗？", ulids);
        (void)rt->on_tick(1000);
        (void)rt->drain(64);

        auto pm = prepared_map(*store);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        return pm;
    };

    const auto a = run("a");
    const auto b = run("b");
    REQUIRE(a.size() == 1);   // 一拍决策 → 一条 prepared
    REQUIRE(b.size() == 1);
    REQUIRE(a.begin()->second.tick == 1);
    REQUIRE(a.begin()->second.board == b.begin()->second.board);   // 板字节一致
    REQUIRE(a.begin()->second.used == b.begin()->second.used);
    REQUIRE(a.begin()->second.truncated == b.begin()->second.truncated);
    REQUIRE(a.begin()->second.total == b.begin()->second.total);
    REQUIRE(a.begin()->second.budget == b.begin()->second.budget);
    // 板确实装配出了内容（不是空板——否则摘要一致是平凡结论）
    uint32_t used_sum = 0;
    for (const auto u : a.begin()->second.used) used_sum += u;
    REQUIRE(used_sum > 0);
    REQUIRE(a.begin()->second.budget > 0);
}

TEST_CASE("P23 完整层：窗口外 shadow 剪除 + 恢复复原 durable 前沿", "[golden][shadow][p23]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-p23-" + UlidFactory{}.next().str());
    domain::DomainRegistry reg;
    seed_world(reg);
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};
    deps.shadow_span = 0;   // 前沿之前的 shadow 一律剪除（窗口退化为"仅尾部")
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());

    // 确定性观测面驱动：每拍记一条 decision.recorded（shadow），奇数拍发言（durable）。
    // 这里要验证的是 tier 分层与保留窗，不掺决策链内部状态——故不用 DeliberationDriver。
    struct TickRecorder final : session::AutonomyDriver {
        session::TickOutcome on_tick(const session::TickContext& ctx) override {
            session::TickOutcome oc;
            oc.model = "test:model";   // 非空 → 运行时记 decision.recorded（shadow）
            oc.attention = 1.0f;
            oc.tau = 0.5f;
            oc.tokens_in = 1;
            oc.tokens_out = 1;
            if (ctx.tick % 2 == 1) {
                oc.speak = true;
                oc.text = "应声" + std::to_string(ctx.tick);
            }
            return oc;
        }
    };
    rt->attach_autonomy(pid_of(kAlice), std::make_unique<TickRecorder>());

    UlidFactory ulids;
    // 三轮：每轮先落一条 durable 消息，再产生 shadow 观测面（决策记录）
    for (int i = 0; i < 3; ++i) {
        say(*rt, "苍月千鹤，第" + std::to_string(i + 1) + "次点名。", ulids);
        (void)rt->on_tick(static_cast<uint64_t>(1000 * (i + 1)));
        (void)rt->drain(64);
    }

    const auto durable_head = rt->durable_head();
    REQUIRE(durable_head > 0);

    // 窗口读：出窗 shadow 剪除，durable 事实不受影响
    const auto win = rt->read_window(0, 100000);
    REQUIRE(win.prune_before == durable_head);   // span=0 → 界 = 前沿
    REQUIRE(win.shadow_pruned);
    REQUIRE(win.pruned_shadow > 0);
    std::size_t recorded_kept = 0, durable_kept = 0;
    for (const auto& e : win.events) {
        if (e.type == "decision.recorded") {
            ++recorded_kept;
            REQUIRE(e.seq > durable_head);   // 只有尾窗内的 shadow 留下
        }
        if (e.type == "message.appended") ++durable_kept;
    }
    // 叙事面一条不少：3 条用户消息 + 2 条角色应声（第 1、3 拍）
    REQUIRE(durable_kept == 5);
    // 3 拍决策记录：前两拍已出窗，尾窗最多留最后一条
    REQUIRE(recorded_kept <= 1);
    REQUIRE(win.pruned_shadow == 3 - recorded_kept);

    // 恢复：durable 前沿必须精确复原（否则剪除判定会漂移）
    {
        session::SessionRuntime::Deps rdeps{reg, *store, wheel, 1000, {}};
        rdeps.shadow_span = 0;
        auto rec = session::SessionRuntime::recover(sid_of(kSess), rdeps, 9000);
        REQUIRE(rec.has_value());
        REQUIRE(rec->durable_head() == durable_head);
        const auto win2 = rec->read_window(0, 100000);
        REQUIRE(win2.prune_before == win.prune_before);
        REQUIRE(win2.pruned_shadow == win.pruned_shadow);
        REQUIRE(win2.events.size() == win.events.size());
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("P34 回滚后驱动态回退：残留归因清空 + 后续拍可继续", "[golden][rollback][p34]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-p34-" + UlidFactory{}.next().str());
    domain::DomainRegistry reg;
    seed_world(reg);
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());

    gateway::FakeProvider prov({"【千鹤】锚点未忘。"});
    gateway::Gateway gw(prov);
    auto cfg = mention_only();
    cfg.effective = &rt->effective();
    rt->attach_autonomy(pid_of(kAlice),
                        std::make_unique<session::DeliberationDriver>(
                            pid_of(kAlice), gw, std::vector<std::string>{}, cfg));
    const auto* drv = dynamic_cast<const session::DeliberationDriver*>(
        rt->autonomy_driver_of(pid_of(kAlice)));
    REQUIRE(drv != nullptr);

    UlidFactory ulids;
    say(*rt, "苍月千鹤，还记得月下之约吗？", ulids);   // seq 1 = 用户消息
    (void)rt->on_tick(1000);
    (void)rt->drain(64);
    REQUIRE(drv->last_trace().has_value());   // 已产生归因（回滚后这就是"残留"）

    // 回滚到 seq 1：投影只保留用户消息，决策事实退出有效时间线
    {
        session::Command rb;
        rb.id = CommandId::from_bytes(ulids.next().bytes());
        rb.actor = pid_of(kRoot);
        rb.action = session::CmdAction::DirectorRollback;
        rb.read_seq = 1;
        REQUIRE(rt->enqueue(rb) == session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);
    }
    REQUIRE(rt->superseded_from() == 2);
    // 核心断言：已撤回的决策不得继续作为当前归因被 explain 读到（不编造）
    REQUIRE_FALSE(drv->last_trace().has_value());
    REQUIRE(drv->last_manifest().used[static_cast<std::size_t>(session::Slot::Memory)] == 0);

    // 回滚后仍可继续工作：新拍照常产生 prepared（驱动态已回到起点，不是半截态）
    (void)rt->on_tick(2000);
    (void)rt->drain(64);
    const auto all = store->read_range(0, 100000);
    REQUIRE(all.has_value());
    std::size_t prepared_total = 0;
    for (const auto& e : all.value()) {
        if (e.type == "decision.prepared") ++prepared_total;
    }
    REQUIRE(prepared_total >= 2);   // 回滚前 1 条 + 回滚后 1 条

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
