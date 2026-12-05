// 黄金场景：turn/step 生命周期与 inbox 边界（P13）+ 虚拟时钟三层解耦（P32）
//   docs/04-engineering.md M2-6 验收：pause/step/inject/rollback 四场景中与本批相关的三项
//   （pause 不开新 turn、step(n) 显式开 n 个 turn、取消后无半截 decision.recorded）
//   + set_rate(4) → pause → step(3) → resume → fast_forward(2d) 全序列。
//
// 纪律说明：step.start/end 是**可选观测面**（Deps::step_trace，默认关）。
// 关掉时状态机照常（turn/step 计数、pre_step 拒绝、inbox 边界），只是不落盘——
// 默认落盘会让全部既有黄金流的 seq 布局平移、锚哈希被迫重新基线化。
#include <oly/codec/codec.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/clock.hpp>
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

void build_world(domain::DomainRegistry& reg, const domain::SessionRole bob_role) {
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
    s.members.push_back(domain::Member{pid_of(kBob), bob_role, 0});
    REQUIRE(reg.create_session(s).has_value());
}

session::Command cmd_of(session::CmdAction action, const domain::PrincipalId actor,
                        std::string text = {}, uint64_t n = 0,
                        session::InboxTarget inbox = session::InboxTarget::NextTurn) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = actor;
    c.action = action;
    c.text = std::move(text);
    c.read_seq = n;
    c.inbox_target = inbox;
    return c;
}

// 只数调用次数/产出固定台词的驱动：用来断言"这一步到底跑没跑"。
struct CountingDriver final : session::AutonomyDriver {
    std::string line;
    int calls = 0;
    int cancelled_after = -1;   // ≥0：这次调用起返回 cancelled

    explicit CountingDriver(std::string l) : line(std::move(l)) {}

    session::TickOutcome on_tick(const session::TickContext&) override {
        session::TickOutcome oc;
        if (cancelled_after >= 0 && calls >= cancelled_after) {
            oc.cancelled = true;
            ++calls;
            return oc;
        }
        ++calls;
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

std::size_t count_type(const std::vector<events::EventEnvelope>& all, std::string_view type) {
    std::size_t n = 0;
    for (const auto& e : all) {
        if (e.type == type) ++n;
    }
    return n;
}

struct Fixture {
    std::filesystem::path dir;
    domain::DomainRegistry reg;
    std::optional<logdb::SegmentStore> store;
    exec::TickWheel wheel;

    explicit Fixture(domain::SessionRole bob_role = domain::SessionRole::Member) {
        dir = std::filesystem::temp_directory_path() /
              ("oly-golden-ts-" + UlidFactory{}.next().str());
        build_world(reg, bob_role);
        auto s = logdb::SegmentStore::open(
            dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
        REQUIRE(s.has_value());
        store = std::move(s.value());
    }
    ~Fixture() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    session::SessionRuntime::Deps deps(bool step_trace = false) {
        session::SessionRuntime::Deps d{reg, *store, wheel, 1000, {}};
        d.step_trace = step_trace;
        return d;
    }
};

}   // namespace

// ── P13 ①：turn/step 计数 + pre_step 拒绝不消耗步号 ──────────────────────
TEST_CASE("P13 turn/step：pre_step 拒绝不占步号，放行后仍是第 0 步", "[golden][p13]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(/*step_trace=*/true), 0);
    REQUIRE(rt.has_value());

    auto drv = std::make_unique<CountingDriver>("【千鹤】好。");
    auto* drv_p = drv.get();
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    // 前两个 turn 的 step 0 一律拒绝（"不是执行"），第三个放行
    int attempts = 0;
    rt->set_pre_step([&](const session::StepView& v) {
        REQUIRE(v.persona == pid_of(kAlice));
        if (attempts++ < 2) return session::PreStepVerdict{false, "waiting-for-cue"};
        return session::PreStepVerdict{};
    });

    REQUIRE(rt->advance_clock(1000) == 0);   // turn 1：被拒 → 无发言
    (void)rt->drain(64);
    REQUIRE(drv_p->calls == 0);
    REQUIRE(rt->turns() == 1);
    REQUIRE(rt->current_step() == 0);        // 拒绝不推进步号

    REQUIRE(rt->advance_clock(2000) == 0);   // turn 2：再拒
    (void)rt->drain(64);
    REQUIRE(drv_p->calls == 0);
    REQUIRE(rt->turns() == 2);
    REQUIRE(rt->current_step() == 0);

    REQUIRE(rt->advance_clock(3000) == 1);   // turn 3：放行
    (void)rt->drain(64);
    REQUIRE(drv_p->calls == 1);
    REQUIRE(rt->turns() == 3);
    REQUIRE(rt->current_step() == 1);

    const auto all = dump(*fx.store);
    // 两次拒绝 + 一次正常：三次 step.end 全部落在 step=0（被拒不占号）
    std::size_t rejected = 0, ok = 0;
    for (const auto& e : all) {
        if (e.type != "step.end") continue;
        codec::Decoder d(e.payload_bin);
        const auto turn = d.u64();
        const auto step = d.u32();
        const auto persona = d.ulid();
        (void)d.u64();   // virtual_tick
        const auto status = d.text();
        INFO("turn=" << turn << " step=" << step << " status=" << status);
        REQUIRE(d.ok());
        REQUIRE(persona == pid_of(kAlice).bytes());
        REQUIRE(step == 0);   // ← 关键：无论拒绝几次，放行那次仍是第 0 步
        if (status == "rejected") ++rejected;
        else if (status == "ok") ++ok;
    }
    REQUIRE(rejected == 2);
    REQUIRE(ok == 1);
    REQUIRE(count_type(all, "step.start") == 1);   // 只有真正执行的那次有 start
}

// ── P13 ②：inbox 边界——next_turn 只在 turn 打开时被消费 ─────────────────
TEST_CASE("P13 inbox：暂停期间消息堆积不自动开 turn，step(n) 才消费", "[golden][p13]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());

    // 先把创建时登记的首拍消费掉（否则"暂停后仍执行已登记的一拍"会干扰计数）
    (void)rt->advance_clock(1000);
    (void)rt->drain(64);
    REQUIRE(rt->turns() == 1);

    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::DirectorPause, pid_of(kRoot), "autonomy")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->paused());

    // 暂停只摘"下一拍"的槽：暂停前已登记的那一拍仍会执行（11 §2 既有语义）。
    // 先把它消费掉，后面才是在"真暂停"下观察消息是否会偷偷开 turn。
    (void)rt->advance_clock(2000);
    const auto turns_at_pause = rt->turns();

    // 暂停期间两条用户发言：进投影（成员可读）但只排队，不开 turn
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::SendMessage, pid_of(kRoot), "在吗")) ==
            session::SessionRuntime::Enqueue::Ok);
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::SendMessage, pid_of(kRoot), "还在吗")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->inbox().next_turn == 2);
    REQUIRE(rt->turns() == turns_at_pause);   // ← 消息不推生命周期

    (void)rt->advance_clock(9000);
    REQUIRE(rt->turns() == turns_at_pause);   // ← 暂停下物理拍推进也不开 turn（摘槽）

    // step(1) = 显式开 1 个 turn，next_turn 收件被消费
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::DirectorStep, pid_of(kRoot), {}, 1)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->turns() == turns_at_pause + 1);
    REQUIRE(rt->inbox().next_turn == 0);

    // context_only（inject）：只进上下文，永不消费、永不开 turn
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::DirectorInject, pid_of(kRoot), "夜风起了",
                               0, session::InboxTarget::ContextOnly)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->inbox().context_only == 1);
    REQUIRE(rt->inbox().next_turn == 0);
    REQUIRE(rt->turns() == turns_at_pause + 1);

    // next_step 走另一个消费点
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::SendMessage, pid_of(kRoot), "工具结果",
                               0, session::InboxTarget::NextStep)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->inbox().next_step == 1);
    REQUIRE(rt->inbox().next_turn == 0);
}

// ── P13 ③：取消后无半截结果（不落 decision.recorded、不发言） ─────────────
TEST_CASE("P13 取消：step 返回 cancelled 时不写 decision.recorded", "[golden][p13]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());

    auto drv = std::make_unique<CountingDriver>("不该出现");
    drv->cancelled_after = 0;   // 第一次调用就取消
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    REQUIRE(rt->advance_clock(1000) == 0);   // 取消 → 没有发言命令
    (void)rt->drain(64);
    REQUIRE(rt->turns() == 1);

    const auto all = dump(*fx.store);
    REQUIRE(count_type(all, "decision.recorded") == 0);
    REQUIRE(count_type(all, "message.appended") == 0);
    REQUIRE(count_type(all, "autonomy.silent") == 0);   // 取消不是沉默（不伪造结论）
}

// ── P32 ①：虚拟时钟算术（余数进位，不让低速永久丢时间） ───────────────────
TEST_CASE("P32 虚拟时钟：1.001× 连续 1000 拍正好走 1001 拍", "[unit][p32]") {
    // 段一：1× 基线
    session::VirtualClock a;
    REQUIRE(a.rate_milli() == 1000);
    REQUIRE(a.on_physical_ticks(1) == 1);
    REQUIRE(a.virtual_tick() == 1);

    // 段二：1.001× 跑 1000 拍 = 1001 个虚拟拍（逐拍截断欠下的 0.999 在第 1000 拍进位）
    session::VirtualClock c;
    REQUIRE(c.set_rate(1001, session::ClockScope::Session) == 1000);
    for (int i = 0; i < 999; ++i) (void)c.on_physical_ticks(1);
    REQUIRE(c.virtual_tick() == 999);    // 999.999 → 999
    (void)c.on_physical_ticks(1);
    REQUIRE(c.virtual_tick() == 1001);   // 第 1000 拍把欠的 0.999 一起补上——不丢时间

    // 越界钳制而非报错
    (void)c.set_rate(0, session::ClockScope::Session);
    REQUIRE(c.rate_milli() == session::VirtualClock::kMinRateMilli);
    (void)c.set_rate(1'000'000, session::ClockScope::World);
    REQUIRE(c.rate_milli() == session::VirtualClock::kMaxRateMilli);
    REQUIRE(c.scope() == session::ClockScope::World);
}

// ── P32 ②：set_rate(4) → pause → step(3) → resume → fast_forward(2d) ─────
TEST_CASE("P32 全序列：变速不增拍，快进不调模型，末态可重放", "[golden][p32]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());

    auto drv = std::make_unique<CountingDriver>("【千鹤】四倍速。");
    auto* drv_p = drv.get();
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    // 4×：Owner 对本会话可直接发起（session 作用域 = 导演权）
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::ClockSet, pid_of(kRoot), "session", 4000)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->clock().rate_milli() == 4000);

    // 一个物理拍 = 四个虚拟拍（物理拍频不变）
    (void)rt->advance_clock(1000);
    (void)rt->drain(64);
    REQUIRE(rt->ticks() == 1);
    REQUIRE(rt->clock().virtual_tick() == 4);
    const auto calls_after_first = drv_p->calls;
    REQUIRE(calls_after_first == 1);

    // 暂停（摘槽 + 取消在途）。暂停前已登记的那一拍仍会执行 → 先把它消费掉，
    // 从这里开始才是"真暂停"：物理时间前进也不再有任何拍。
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::DirectorPause, pid_of(kRoot), "autonomy")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    (void)rt->advance_clock(2000);
    const auto vt_paused = rt->clock().virtual_tick();
    const auto turns_paused = rt->turns();
    const auto calls_paused = drv_p->calls;
    (void)rt->advance_clock(60'000);
    REQUIRE(rt->clock().virtual_tick() == vt_paused);   // 虚拟时间停住
    REQUIRE(rt->turns() == turns_paused);

    // step(3) = 显式开 3 个 turn；每步仍按 4× 走 4 个虚拟拍
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::DirectorStep, pid_of(kRoot), {}, 3)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->turns() == turns_paused + 3);
    REQUIRE(rt->clock().virtual_tick() == vt_paused + 3 * 4);
    REQUIRE(drv_p->calls == calls_paused + 3);

    // 恢复：槽位回填，不补拍
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::DirectorResume, pid_of(kRoot))) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE_FALSE(rt->paused());
    const auto wheel_before = fx.wheel.size();
    const auto ticks_before = rt->ticks();
    const auto calls_before = drv_p->calls;
    const auto msgs_before = fx.reg.session(sid_of(kSess))->messages.size();

    // 快进两天：跳变，不逐拍补算、不调模型
    constexpr uint64_t kTwoDays = 2ull * 24 * 3600;   // 虚拟拍（1 拍 = 1s）
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::ClockFastForward, pid_of(kRoot), "user-skip",
                               kTwoDays)) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->clock().skipped_total() == kTwoDays);
    REQUIRE(rt->clock().virtual_tick() == vt_paused + 12 + kTwoDays);
    REQUIRE(rt->ticks() == ticks_before);              // 物理拍一拍没走
    REQUIRE(drv_p->calls == calls_before);             // 零模型/驱动调用
    REQUIRE(fx.reg.session(sid_of(kSess))->messages.size() == msgs_before);
    REQUIRE(fx.wheel.size() == wheel_before);          // 调度器规模不变（无 per-user loop）

    // 再变速到 64×：线程/槽位数不随变速增长（结构性断言）
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::ClockSet, pid_of(kRoot), "session", 64000)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->clock().rate_milli() == 64000);
    REQUIRE(fx.wheel.size() == wheel_before);

    // kill -9 语义：丢掉内存态，用同一份日志恢复 → 快进的跳变与速率原样回来
    const auto vt = rt->clock().virtual_tick();
    auto rt2 = session::SessionRuntime::recover(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt2.has_value());
    REQUIRE(rt2->clock().rate_milli() == 64000);
    REQUIRE(rt2->clock().skipped_total() == kTwoDays);
    REQUIRE(rt2->clock().virtual_tick() == vt);
}

// ── P32 ③：时钟冲突按 Admin 门禁拒绝 ─────────────────────────────────────
TEST_CASE("P32 权限：普通成员不能改 world 作用域时钟", "[golden][p32]") {
    Fixture fx(domain::SessionRole::Member);
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());

    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::ClockSet, pid_of(kBob), "world", 8000)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->clock().rate_milli() == 1000);   // 未生效

    const auto all = dump(*fx.store);
    REQUIRE(count_type(all, "cmd.denied") == 1);
    REQUIRE(count_type(all, "clock.set_rate") == 0);

    // 快进同样收在 ClockControl 之后
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::ClockFastForward, pid_of(kBob), "skip", 100)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    REQUIRE(rt->clock().skipped_total() == 0);
    REQUIRE(count_type(dump(*fx.store), "cmd.denied") == 2);
}
