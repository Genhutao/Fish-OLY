// 黄金场景：presence.mode 独处 + 个人时间线（P31，docs/04-engineering.md M2-6）。
// 四条验收：成员恒 ≥2 / solo 不在 attention 候选集 / 漂移可重放 / 被 @ 切换入 explain。
// 24h 无人值守用注入时钟虚拟加速（不 sleep、不真等一天）。
#include <oly/codec/codec.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/session_runtime.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <optional>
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
constexpr const char* kBob = "01ARZ3NDEKTSV4RRFFQ69G5FCX";
constexpr const char* kSess = "01ARZ3NDEKTSV4RRFFQ69G5FDY";
constexpr uint64_t kDayMs = 24ull * 3600 * 1000;

void build_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    domain::Principal p;
    p.id = pid_of(kAlice);
    p.kind = domain::PrincipalKind::Persona;
    p.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(p).has_value());
    REQUIRE(reg.add_persona(p.id, pid_of(kRoot), domain::CardBody{"苍月千鹤", "锚", ""}).has_value());
    domain::Principal b;
    b.id = pid_of(kBob);
    REQUIRE(reg.add_principal(b).has_value());
    domain::Session s;
    s.id = sid_of(kSess);
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院。";
    s.members.push_back(domain::Member{s.owner, domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    s.members.push_back(domain::Member{pid_of(kBob), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

session::Command cmd_of(session::CmdAction action, const domain::PrincipalId actor,
                        std::string text = {}, uint64_t n = 0, std::string kind = {}) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = actor;
    c.action = action;
    c.text = std::move(text);
    c.read_seq = n;
    c.director_kind = std::move(kind);
    return c;
}

struct CountingDriver final : session::AutonomyDriver {
    std::string line;
    int calls = 0;
    explicit CountingDriver(std::string l) : line(std::move(l)) {}
    session::TickOutcome on_tick(const session::TickContext&) override {
        ++calls;
        session::TickOutcome oc;
        oc.speak = true;
        oc.text = line;
        return oc;
    }
};

std::vector<events::EventEnvelope> dump(logdb::SegmentStore& store) {
    auto all = store.read_range(0, 4096);
    REQUIRE(all.has_value());
    return all.value();
}

struct Reason {
    std::string mode;
    std::string reason;
};

// 收集 presence.mode_changed 的 (mode, reason) 序列（explain 原料）
std::vector<Reason> mode_changes(const std::vector<events::EventEnvelope>& all) {
    std::vector<Reason> out;
    for (const auto& e : all) {
        if (e.type != "presence.mode_changed") continue;
        codec::Decoder d(e.payload_bin);
        (void)d.ulid();
        const auto mode = d.u8();
        const auto reason = d.text();
        (void)d.u64();
        if (!d.ok()) continue;
        out.push_back({domain::presence_mode_name(static_cast<domain::PresenceMode>(mode)), reason});
    }
    return out;
}

struct Fixture {
    std::filesystem::path dir;
    domain::DomainRegistry reg;
    std::optional<logdb::SegmentStore> store;
    exec::TickWheel wheel;

    Fixture() {
        dir = std::filesystem::temp_directory_path() /
              ("oly-golden-p31-" + UlidFactory{}.next().str());
        build_world(reg);
        auto s = logdb::SegmentStore::open(
            dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
        REQUIRE(s.has_value());
        store = std::move(s.value());
    }
    ~Fixture() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    session::SessionRuntime::Deps deps() {
        return session::SessionRuntime::Deps{reg, *store, wheel, 1000, {}};
    }
};

}   // namespace

// ── ① 成员恒 ≥2 + solo 结构性排除 + 时间线推进 ────────────────────────────
TEST_CASE("P31 solo：成员不变、不进候选集、个人时间线推进", "[golden][p31]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());

    auto drv = std::make_unique<CountingDriver>("【千鹤】我在。");
    auto* drv_p = drv.get();
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    // Owner 设置独处
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::PresenceSet, pid_of(kRoot), "solo", 0,
                               "user_left")) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->presence_of(pid_of(kAlice)) == domain::PresenceMode::Solo);

    // I1：成员表一个都没少（独处 ≠ 一人会话）
    REQUIRE(fx.reg.session(sid_of(kSess))->members.size() == 3);

    // solo 不在 attention 候选集：连驱动都不被调用（结构性掩码，不是降权）
    REQUIRE(rt->advance_clock(1000) == 0);
    (void)rt->drain(64);
    REQUIRE(drv_p->calls == 0);
    REQUIRE(fx.reg.session(sid_of(kSess))->messages.empty());

    // 但个人时间线在走（独处有"没有对话的生活"）
    const auto t = rt->persona_timeline(pid_of(kAlice));
    REQUIRE(t.has_value());
    REQUIRE(t->agenda_cursor == 1);
    REQUIRE(t->energy_milli >= 400);
    REQUIRE(t->energy_milli <= 900);

    // explain 原料：迁移原因被记下
    const auto changes = mode_changes(dump(*fx.store));
    REQUIRE(changes.size() == 1);
    REQUIRE(changes.front().mode == "solo");
    REQUIRE(changes.front().reason == "user_left");
}

// ── ② 被 @ 切回 social（reason=mention），下一拍恢复决策 ─────────────────
TEST_CASE("P31 mention：被点名切回 social，reason 可解释", "[golden][p31]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());

    auto drv = std::make_unique<CountingDriver>("【千鹤】你叫我了。");
    auto* drv_p = drv.get();
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::PresenceSet, pid_of(kRoot), "solo")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->advance_clock(1000) == 0);
    (void)rt->drain(64);
    REQUIRE(drv_p->calls == 0);

    // 用户点名（含卡片名）→ 切回 social
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::SendMessage, pid_of(kRoot),
                               "苍月千鹤，你在吗")) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->presence_of(pid_of(kAlice)) == domain::PresenceMode::Social);

    REQUIRE(rt->advance_clock(2000) == 1);   // 回到候选集，正常决策
    (void)rt->drain(64);
    REQUIRE(drv_p->calls == 1);

    const auto changes = mode_changes(dump(*fx.store));
    REQUIRE(changes.size() == 2);
    REQUIRE(changes[1].mode == "social");
    REQUIRE(changes[1].reason == "mention");   // ← explain 能答"为什么醒了"
}

// ── ③ 24h 无人值守 → dormant（world.dormant_entered，漂移也停） ──────────
TEST_CASE("P31 dormant：24h 无人值守进入休眠，连漂移都停", "[golden][p31]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());

    auto drv = std::make_unique<CountingDriver>("【千鹤】夜安。");
    auto* drv_p = drv.get();
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    // 先在会话里"说一句"，让活动计时从现在开始
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::PresenceSet, pid_of(kRoot), "solo")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    (void)rt->advance_clock(1000);
    (void)rt->drain(64);
    const auto cursor_before = rt->persona_timeline(pid_of(kAlice))->agenda_cursor;

    // 跳到 24h 之后：进入休眠
    (void)rt->advance_clock(kDayMs + 2000);
    (void)rt->drain(64);
    REQUIRE(rt->presence_of(pid_of(kAlice)) == domain::PresenceMode::Dormant);
    const auto all = dump(*fx.store);
    std::size_t dormant_events = 0;
    for (const auto& e : all) {
        if (e.type == "world.dormant_entered") ++dormant_events;
    }
    REQUIRE(dormant_events == 1);

    // 休眠期间：不决策、也不漂移（"没有对话的生活"同样停止）
    (void)rt->advance_clock(kDayMs + 3000);
    (void)rt->advance_clock(kDayMs + 4000);
    (void)rt->drain(64);
    REQUIRE(drv_p->calls == 0);
    REQUIRE(rt->persona_timeline(pid_of(kAlice))->agenda_cursor == cursor_before);

    // 有人回来 → 醒（user_entered），恢复决策
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::SendMessage, pid_of(kRoot), "我回来了")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->presence_of(pid_of(kAlice)) == domain::PresenceMode::Social);
    REQUIRE(rt->advance_clock(kDayMs + 5000) == 1);
    (void)rt->drain(64);
    REQUIRE(drv_p->calls == 1);

    // 重复进入休眠的判据要重新计满 24h（不是"醒一次就再也不休眠"）
    const auto changes = mode_changes(dump(*fx.store));
    REQUIRE(changes.size() >= 3);
    REQUIRE(changes.back().mode == "social");
    REQUIRE(changes.back().reason == "user_entered");
}

// ── ④ 独处漂移可重放（纯函数：同 persona 同日 → 同结果） ──────────────────
TEST_CASE("P31 漂移可重放：重启后同一天重算出同样的生活", "[golden][p31]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());

    auto drv = std::make_unique<CountingDriver>("不该出现");
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::PresenceSet, pid_of(kRoot), "solo")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    (void)rt->advance_clock(1000);
    (void)rt->drain(64);

    // 快进到第 3 天再漂一次（虚拟时间，不执行拍）
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::ClockFastForward, pid_of(kRoot), "skip",
                               3 * 86400)) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    (void)rt->advance_clock(2000);
    (void)rt->drain(64);

    const auto before = rt->persona_timeline(pid_of(kAlice));
    REQUIRE(before.has_value());
    REQUIRE(before->agenda_cursor == 2);   // 两个不同的日子各漂一次

    // kill -9 → 重放：presence 从迁移事件复原，时间线由纯函数重算
    auto rt2 = session::SessionRuntime::recover(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt2.has_value());
    REQUIRE(rt2->presence_of(pid_of(kAlice)) == domain::PresenceMode::Solo);
    auto drv2 = std::make_unique<CountingDriver>("不该出现");
    rt2->attach_autonomy(pid_of(kAlice), std::move(drv2));
    (void)rt2->advance_clock(3000);
    (void)rt2->drain(64);

    const auto after = rt2->persona_timeline(pid_of(kAlice));
    REQUIRE(after.has_value());
    REQUIRE(after->last_day == before->last_day);
    REQUIRE(after->mood == before->mood);
    REQUIRE(after->position == before->position);
    REQUIRE(after->energy_milli == before->energy_milli);
}
