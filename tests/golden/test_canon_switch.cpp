// 黄金场景：Canon 版本指针与在线切换（P26，docs/04-engineering.md M2-7）
//   验收：切换前后 30 轮，历史 provenance 不变、新消息引用新 canon；
//   两种产品模式（开关开/关）回放均绿；24h 漂移断言（风险 9：切后 canon 稳定不漂）。
//
// 纪律：canon.switched 只在产品开关开启时存在——关闭态事件流与既有黄金流
// 逐字节一致（开关是 Deps 字段，不是运行期配置事件）。
#include <oly/codec/codec.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/canon.hpp>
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
constexpr uint64_t kTickMs = 1000;
constexpr uint64_t kDayTicks = 24ull * 3600 * 1000 / kTickMs;   // 24h 虚拟拍

void build_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    domain::Principal p;
    p.id = pid_of(kAlice);
    p.kind = domain::PrincipalKind::Persona;
    p.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(p).has_value());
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
                        std::string text = {}, std::string reason = {}, uint64_t n = 0) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = actor;
    c.action = action;
    c.text = std::move(text);
    c.director_kind = std::move(reason);
    c.read_seq = n;
    return c;
}

struct Fixture {
    std::filesystem::path dir;
    domain::DomainRegistry reg;
    std::optional<logdb::SegmentStore> store;
    exec::TickWheel wheel;

    explicit Fixture() {
        dir = std::filesystem::temp_directory_path() /
              ("oly-golden-canon-" + UlidFactory{}.next().str());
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
    session::SessionRuntime::Deps deps(const bool canon_enabled) {
        session::SessionRuntime::Deps d{reg, *store, wheel, kTickMs, {}};
        d.canon_switch_enabled = canon_enabled;
        return d;
    }
};

void speak(session::SessionRuntime& rt, const domain::PrincipalId who, int n,
           std::string_view prefix) {
    for (int i = 0; i < n; ++i) {
        REQUIRE(rt.enqueue(cmd_of(session::CmdAction::SendMessage, who,
                                  std::string{prefix} + std::to_string(i) + "。")) ==
                session::SessionRuntime::Enqueue::Ok);
    }
    (void)rt.drain(256);
}

std::vector<events::EventEnvelope> dump(logdb::SegmentStore& store) {
    auto all = store.read_range(0, 4096);
    if (!all) {
        FAIL("read_range failed: " << all.error().code << " / " << all.error().message);
    }
    return all.value();
}

std::size_t count_type(const std::vector<events::EventEnvelope>& all, std::string_view type) {
    std::size_t n = 0;
    for (const auto& e : all) {
        if (e.type == type) ++n;
    }
    return n;
}

// 事件流前缀逐字节对比（provenance 不变的可证伪形态）
bool prefix_equal(const std::vector<events::EventEnvelope>& a,
                  const std::vector<events::EventEnvelope>& b, const std::size_t n) {
    if (a.size() < n || b.size() < n) return false;
    for (std::size_t i = 0; i < n; ++i) {
        if (a[i].seq != b[i].seq || a[i].type != b[i].type ||
            a[i].payload_bin != b[i].payload_bin) {
            return false;
        }
    }
    return true;
}

}   // namespace

// ── 关闭态：denial 且事件流零影响 ─────────────────────────────────────────
TEST_CASE("P26 关闭态：switch 命令 denial，canon 不变，无切换事实", "[golden][p26]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(/*canon_enabled=*/false), 0);
    REQUIRE(rt.has_value());
    speak(*rt, pid_of(kRoot), 5, "（用户）关");

    const auto before = [&] { return count_type(dump(*fx.store), "canon.switched"); };
    CHECK(before() == 0);
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::CanonSwitch, pid_of(kRoot),
                               "新世界观。", "operational")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    CHECK(before() == 0);   // 无切换事实
    CHECK(fx.reg.session(sid_of(kSess))->canon == "月下庭院。");
    CHECK(rt->canon_pointer().history().empty());
    // denial 可审计
    CHECK(count_type(dump(*fx.store), "cmd.denied") == 1);
}

// ── 开启态：切换 + 历史 provenance 不变 + 回放复原 ─────────────────────────
TEST_CASE("P26 开启态：30 轮跨切换，历史 provenance 不变，回放复原", "[golden][p26]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(/*canon_enabled=*/true), 0);
    REQUIRE(rt.has_value());

    // 切换前 15 轮
    speak(*rt, pid_of(kRoot), 15, "（用户）前");
    // 切换前事件流快照（append-only 凭据）
    const auto pre_events = dump(*fx.store);
    const auto pre_count = pre_events.size();

    // 在线切换（Owner/Admin；位点 = 当前流头）
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::CanonSwitch, pid_of(kRoot),
                               "秋日庭院。落叶满阶。", "seasonal-update")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);

    // 切换后 15 轮（合计 30 轮）
    speak(*rt, pid_of(kRoot), 15, "（用户）后");

    // ① 历史 provenance 不变：切换前前缀逐字节未被追改
    const auto after_events = dump(*fx.store);
    CHECK(after_events.size() > pre_count);
    CHECK(prefix_equal(pre_events, after_events, pre_count));
    // ② 恰一条切换事实；原因随载荷可审计
    CHECK(count_type(after_events, "canon.switched") == 1);
    for (const auto& e : after_events) {
        if (e.type == "cmd.denied") {
            codec::Decoder d(e.payload_bin);
            UNSCOPED_INFO("denied at seq " << e.seq << ": " << d.text());
        }
    }
    CHECK(count_type(after_events, "cmd.denied") == 0);   // 探针：切换不应被拒
    // ③ 域投影与指针：新装配用新 canon
    CHECK(fx.reg.session(sid_of(kSess))->canon == "秋日庭院。落叶满阶。");
    CHECK(rt->canon_pointer().history().size() == 1);
    CHECK(rt->canon_pointer().effective_at(rt->canon_pointer().history()[0].at_seq) ==
          "月下庭院。");   // 位点本身仍用旧 canon（seq > at_seq 才用新的）
    CHECK(rt->canon_pointer().effective_at(rt->canon_pointer().history()[0].at_seq + 1) ==
          "秋日庭院。落叶满阶。");

    // ④ 回放复原：kill-9 式恢复 → canon/消息投影一致（两模式回放绿）
    auto rt2 = session::SessionRuntime::recover(sid_of(kSess), fx.deps(true), 0);
    REQUIRE(rt2.has_value());
    CHECK(fx.reg.session(sid_of(kSess))->canon == "秋日庭院。落叶满阶。");
    CHECK(rt2->canon_pointer().effective_at(1 << 20) == "秋日庭院。落叶满阶。");
    // 恢复必须同时复原**切换历史**：history 为空时 effective_at 对任何 seq 都返回
    // 最新 canon → 回看历史位点会被解释成"当时就是新 canon"，时间旅行篡改叙事。
    REQUIRE(rt2->canon_pointer().history().size() == 1);
    CHECK(rt2->canon_pointer().effective_at(rt2->canon_pointer().history()[0].at_seq) ==
          "月下庭院。");   // 位点本身仍属旧 canon（seq > at_seq 才用新的）
    CHECK(rt2->canon_pointer().effective_at(rt2->canon_pointer().history()[0].at_seq + 1) ==
          "秋日庭院。落叶满阶。");
    CHECK(rt2->canon_pointer().initial() == "月下庭院。");   // 初始版本来自 session.created
    const auto& msgs = fx.reg.session(sid_of(kSess))->messages;
    CHECK(msgs.size() == 30);
    CHECK(msgs.front().text.starts_with("（用户）前"));
    CHECK(msgs.back().text.starts_with("（用户）后"));
}

// ── 24h 漂移断言（风险 9）+ 回切 ─────────────────────────────────────────
TEST_CASE("P26 24h 快进零漂移 + 回写一条 switch 回旧 canon", "[golden][p26]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(true), 0);
    REQUIRE(rt.has_value());

    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::CanonSwitch, pid_of(kRoot),
                               "冬雪封园。", "seasonal-update")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    const auto switches_before = count_type(dump(*fx.store), "canon.switched");
    CHECK(switches_before == 1);

    // 快进 24h（零模型调用，P32）：canon 指针不得漂移
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::ClockFastForward, pid_of(kRoot),
                               "24h-jump", "", kDayTicks)) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    speak(*rt, pid_of(kRoot), 10, "（用户）冬");
    CHECK(count_type(dump(*fx.store), "canon.switched") == switches_before);   // 无漂移
    CHECK(fx.reg.session(sid_of(kSess))->canon == "冬雪封园。");

    // 回滚语义 = 再写一条 switch 回旧 canon（无特殊路径）
    REQUIRE(rt->enqueue(cmd_of(session::CmdAction::CanonSwitch, pid_of(kRoot),
                               "月下庭院。", "rollback-to-original")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    CHECK(fx.reg.session(sid_of(kSess))->canon == "月下庭院。");
    CHECK(rt->canon_pointer().history().size() == 2);   // 旧版本永不删
    CHECK(rt->canon_pointer().effective_at(1 << 20) == "月下庭院。");
}

// ── 权限：Member 切换被拒 ────────────────────────────────────────────────
TEST_CASE("P26 Member 无权切换：denial 且 canon 不变", "[golden][p26]") {
    Fixture fx;
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(true), 0);
    REQUIRE(rt.has_value());
    CHECK(rt->enqueue(cmd_of(session::CmdAction::CanonSwitch, pid_of(kBob),
                             "越权世界观。", "malicious")) ==
          session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);
    CHECK(count_type(dump(*fx.store), "canon.switched") == 0);
    CHECK(fx.reg.session(sid_of(kSess))->canon == "月下庭院。");
}

// ── 指针逻辑单元面：位点单调 + 生效语义 ──────────────────────────────────
TEST_CASE("P26 指针：at_seq 严格递增，effective_at 语义", "[p26]") {
    session::canon::Pointer p{"初版。"};
    CHECK(p.effective_at(1) == "初版。");
    CHECK_FALSE(p.enabled());
    CHECK_FALSE(p.apply_switch(5, "二版。", "r", pid_of(kRoot)).has_value());   // 未启用

    p.set_enabled(true);
    REQUIRE(p.apply_switch(5, "二版。", "r", pid_of(kRoot)).has_value());
    CHECK(p.effective_at(5) == "初版。");      // 位点本身 = 旧 canon
    CHECK(p.effective_at(6) == "二版。");
    CHECK_FALSE(p.apply_switch(5, "三版。", "r", pid_of(kRoot)).has_value());   // 位点回退
    CHECK_FALSE(p.apply_switch(10, "", "r", pid_of(kRoot)).has_value());        // 空目标拒绝
    CHECK(p.history().size() == 1);   // 旧版本永不删：拒绝的尝试不入史
    REQUIRE(p.apply_switch(10, "三版。", "r2", pid_of(kRoot)).has_value());
    CHECK(p.effective_at(10) == "二版。");
    CHECK(p.effective_at(11) == "三版。");
    CHECK(p.initial() == "初版。");
}
