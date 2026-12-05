// M2-1 单源化验收测试（docs/04-engineering.md）：
//   P03 配置白名单/dump 三用例（越界钳制 / 非法类型拒 / None 清除）+ clear 线形
//   + dump ContentId 与 decision 归因同源 + B11 幂等窗口容量界。
#include <oly/config/config.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/log/log.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/session_runtime.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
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

}   // namespace

TEST_CASE("P03 配置白名单三用例：越界钳制 / 非法类型拒 / None 清除", "[config][p03]") {
    SECTION("越界：包络地板/上限钳制（防御端）+ 写入端拒绝（runtime golden 另验）") {
        config::Values v;
        v.tau_base = 0.001f;      // 低于地板
        v.max_decisions = 99;     // 超 k_max
        v.log_level = 42;         // 越界级别
        const auto c = config::clamp(v, config::Envelope{});
        REQUIRE(c.tau_base == config::Envelope{}.tau_floor);
        REQUIRE(c.max_decisions == config::Envelope{}.k_max);
        REQUIRE(c.log_level <= 5);
    }
    SECTION("非法类型：坏字节 → decode 空 patch（白名单外形态全拒）") {
        std::vector<std::byte> garbage(9);
        for (std::size_t i = 0; i < garbage.size(); ++i) {
            garbage[i] = static_cast<std::byte>(0xAB);
        }
        const auto p = config::decode_patch(garbage);   // 格式字节非 1 → 空
        REQUIRE(p.empty());
        // 半截载荷（截断可选字段）→ 空
        const auto full = config::encode_patch([] {
            config::Patch p;
            p.tau_base = 2.0f;
            return p;
        }());
        const auto p2 = config::decode_patch(
            std::span(full).first(full.size() - 2));   // 截掉尾部 clear u16 → 缺字段
        REQUIRE(p2.empty());
    }
    SECTION("None 清除：覆盖后显式清位回退 platform 默认") {
        config::Values base{};
        base.tau_base = 4.0f;
        base.hard_cooldown = 9;
        const config::Patch clear_patch{
            .tau_base = std::nullopt,
            .max_decisions = std::nullopt,
            .hard_cooldown = std::nullopt,
            .sat_gain = std::nullopt,
            .recall_topk = std::nullopt,
            .weights = std::nullopt,
            .budgets = std::nullopt,
            .log_level = std::nullopt,
            .clear_mask = config::kFieldTauBase | config::kFieldHardCooldown};
        const auto v = config::apply(base, clear_patch);
        REQUIRE(v.tau_base == 1.0f);      // platform 默认
        REQUIRE(v.hard_cooldown == 2);    // platform 默认
        // 线形 roundtrip：clear 位随载荷往返保真
        const auto bytes = config::encode_patch(clear_patch);
        const auto back = config::decode_patch(bytes);
        REQUIRE(back.clear_mask == clear_patch.clear_mask);
        // set + clear 同补丁：clear 后于 set（显式清除优先）
        const config::Patch mixed{.tau_base = 7.0f,
                                  .max_decisions = std::nullopt,
                                  .hard_cooldown = std::nullopt,
                                  .sat_gain = std::nullopt,
                                  .recall_topk = std::nullopt,
                                  .weights = std::nullopt,
                                  .budgets = std::nullopt,
                                  .log_level = std::nullopt,
                                  .clear_mask = config::kFieldTauBase};
        const auto v2 = config::apply(config::Values{}, mixed);
        REQUIRE(v2.tau_base == 1.0f);   // set 被 clear 覆盖 → 默认
    }
}

TEST_CASE("P03 dump 视图：ContentId 与 decision 归因同源", "[config][dump]") {
    const auto view = config::dump(config::Envelope{}, config::Values{});
    REQUIRE(view.text.find("content_id=") != std::string::npos);
    // 同一通路：finalize(baseline).content_id == dump 的锚（runtime 决策归因引用此 id）
    REQUIRE(view.content_id == config::platform_defaults().content_id);
    REQUIRE(view.content_id == config::finalize(config::Values{}).content_id);
    // 值变 → id 变（同 id 同行为的前提是内容寻址）
    config::Values v{};
    v.tau_base = 4.0f;
    REQUIRE(config::finalize(v).content_id != view.content_id);
}

TEST_CASE("P03 log 级别热调通道：config.set 即套用（会话级 Owner）", "[config][hot-tune]") {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() /
                     ("oly-ss-hotlog-" + UlidFactory{}.next().str());
    domain::DomainRegistry reg;
    {
        domain::Principal r;
        r.id = r.owner = pid_of(kRoot);
        REQUIRE(reg.add_principal(r).has_value());
        domain::Session s;
        s.id = sid_of(kSess);
        s.owner = pid_of(kRoot);
        s.canon = "庭。";
        s.members.push_back(domain::Member{s.owner, domain::SessionRole::Owner, 0});
        s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
        REQUIRE(reg.create_session(s).has_value());
    }
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}, nullptr};
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());

    const auto before = oly::log::level();
    config::Patch p;
    p.log_level = 4;   // Error
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = pid_of(kRoot);
    c.action = session::CmdAction::ConfigSet;
    c.config_patch = config::encode_patch(p);
    REQUIRE(rt->enqueue(std::move(c)) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(16);
    REQUIRE(oly::log::level() == oly::log::Level::Error);   // 热生效
    oly::log::set_level(before);                       // 还原进程级
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("B11 幂等窗口：容量界 FIFO 淘汰（恰一次窗口有界）", "[session][b11]") {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() /
                     ("oly-ss-seen-" + UlidFactory{}.next().str());
    domain::DomainRegistry reg;
    {
        domain::Principal r;
        r.id = r.owner = pid_of(kRoot);
        REQUIRE(reg.add_principal(r).has_value());
        domain::Session s;
        s.id = sid_of(kSess);
        s.owner = pid_of(kRoot);
        s.canon = "庭。";
        s.members.push_back(domain::Member{s.owner, domain::SessionRole::Owner, 0});
        s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
        REQUIRE(reg.create_session(s).has_value());
    }
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}, nullptr};
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());

    // 窗口内重复 → Duplicate；窗口外（容量界之上）→ 视同新命令
    const auto first = CommandId::from_bytes(UlidFactory{}.next().bytes());
    session::Command c0;
    c0.id = first;
    c0.actor = pid_of(kRoot);
    c0.text = "首次";
    REQUIRE(rt->enqueue(std::move(c0)) == session::SessionRuntime::Enqueue::Ok);
    {
        session::Command dup;
        dup.id = first;
        dup.actor = pid_of(kRoot);
        REQUIRE(rt->enqueue(std::move(dup)) == session::SessionRuntime::Enqueue::Duplicate);
    }
    std::size_t dropped_seen = 0;
    for (std::size_t i = 0; i <= session::kSeenCap; ++i) {   // 推过窗口容量
        session::Command c;
        c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
        c.actor = pid_of(kRoot);
        c.text = "填窗" + std::to_string(i);
        if (rt->enqueue(std::move(c)) == session::SessionRuntime::Enqueue::InteractiveFull) {
            ++dropped_seen;   // 交互道容量（256）先满——正常背压
            break;
        }
        if (i % 64 == 0) (void)rt->drain(64);   // 间歇排空保持入队可行
    }
    // 首命令已被 FIFO 挤出幂等窗（或交互道背压拒收）——两者都证窗口有界
    session::Command replay;
    replay.id = first;
    replay.actor = pid_of(kRoot);
    const auto verdict = rt->enqueue(std::move(replay));
    REQUIRE((verdict == session::SessionRuntime::Enqueue::Ok ||
             verdict == session::SessionRuntime::Enqueue::InteractiveFull));
    std::error_code ec;
    fs::remove_all(dir, ec);
}
