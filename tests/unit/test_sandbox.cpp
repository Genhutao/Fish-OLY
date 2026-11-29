// P16 逐调用沙箱策略与 fail-closed 的验收测试。
// 提案验收：full/partial/unavailable 三后端断言拒绝行为；插件崩溃指数退避、
// 连续失败熔断；Windows partial 策略默认拒绝（风险 3）。
#include <oly/sandbox/sandbox.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>

using namespace oly;
using namespace oly::sandbox;

namespace {

class FakeBackend final : public Backend {
public:
    FakeBackend(Enforcement e, bool available = true) : e_(e), ok_(available) {}
    Enforcement enforcement() const override { return e_; }
    bool available() const override { return ok_; }
    void set_available(bool on) { ok_ = on; }

private:
    Enforcement e_;
    bool ok_;
};

Policy make_policy(std::string session) {
    return Policy{.session_id = std::move(session),
                  .workspace_root = std::filesystem::path("D:/ws"),
                  .extra_writable_roots = {},
                  .limits = {}};
}

Request req(std::string session, std::string tool = "fs.write") {
    return Request{.session_id = std::move(session), .tool_name = std::move(tool)};
}

}   // namespace

TEST_CASE("P16 full/partial/unavailable 三后端 fail-closed", "[p16]") {
    // Full 后端：允许，来源归因部署默认
    Gate gate(make_policy("s"), PartialAction::Reject);
    auto full = std::make_shared<FakeBackend>(Enforcement::Full);
    auto d = gate.check(req("s"), full, 0);
    CHECK(d.allowed);
    CHECK(d.enforcement == Enforcement::Full);
    CHECK(d.source == PolicySource::DeploymentDefault);
    CHECK(d.code.empty());

    // Partial 后端 + 默认 Reject（Windows，风险 3）：拒绝而非降级
    auto partial = std::make_shared<FakeBackend>(Enforcement::Partial);
    auto dp = gate.check(req("s"), partial, 0);
    CHECK_FALSE(dp.allowed);
    CHECK(dp.enforcement == Enforcement::Partial);
    CHECK(dp.code == "sandbox:partial-rejected");

    // Partial 后端 + Warn 配置：允许但 enforcement=Partial 显式携带（不得静默放行）
    Gate warn_gate(make_policy("s"), PartialAction::Warn);
    auto dw = warn_gate.check(req("s"), partial, 0);
    CHECK(dw.allowed);
    CHECK(dw.enforcement == Enforcement::Partial);
    CHECK(dw.code == "sandbox:partial-warned");

    // 无后端：fail-closed
    auto d0 = gate.check(req("s"), nullptr, 0);
    CHECK_FALSE(d0.allowed);
    CHECK(d0.code == "sandbox:unavailable");

    // 后端存在但不可用：fail-closed
    auto dead = std::make_shared<FakeBackend>(Enforcement::Full, false);
    auto d1 = gate.check(req("s"), dead, 0);
    CHECK_FALSE(d1.allowed);
    CHECK(d1.code == "sandbox:unavailable");
}

TEST_CASE("P16 策略三级来源：显式批准 > 会话最近 > 部署默认", "[p16]") {
    Gate gate(make_policy("s"), PartialAction::Reject);
    auto full = std::make_shared<FakeBackend>(Enforcement::Full);

    // 部署默认
    auto d0 = gate.check(req("s"), full, 0);
    CHECK(d0.source == PolicySource::DeploymentDefault);

    // 会话最近
    auto recent = make_policy("s");
    recent.workspace_root = std::filesystem::path("D:/ws-recent");
    REQUIRE(gate.remember_session(recent).has_value());
    CHECK(gate.check(req("s"), full, 0).source == PolicySource::SessionRecent);

    // 显式批准覆盖会话最近
    auto explicit_p = make_policy("s");
    explicit_p.workspace_root = std::filesystem::path("D:/ws-explicit");
    REQUIRE(gate.approve_explicit(explicit_p).has_value());
    auto d2 = gate.check(req("s"), full, 0);
    CHECK(d2.source == PolicySource::ExplicitApproval);

    // 其他会话不受影响：仍走部署默认
    CHECK(gate.check(req("other"), full, 0).source == PolicySource::DeploymentDefault);

    // 非法策略拒绝：缺 workspace_root / 缺 session
    auto bad1 = make_policy("s");
    bad1.workspace_root.clear();
    CHECK_FALSE(gate.approve_explicit(bad1).has_value());
    auto bad2 = make_policy("");
    CHECK_FALSE(gate.remember_session(bad2).has_value());
}

TEST_CASE("P16 崩溃指数退避 + 连续失败熔断 + 半开恢复", "[p16]") {
    Gate gate(make_policy("s"), PartialAction::Reject);
    auto full = std::make_shared<FakeBackend>(Enforcement::Full);

    // 退避序列：100,200,400,800,1600 → 第 5 次后熔断窗 = t + 1600
    uint64_t t = 1000;
    gate.on_backend_crash(t);            // n=1 → 窗到 1100
    CHECK(gate.breaker_open(1099));
    CHECK_FALSE(gate.breaker_open(1100));
    // 冷却期内 check → breaker-open 拒绝
    auto blocked = gate.check(req("s"), full, 1050);
    CHECK_FALSE(blocked.allowed);
    CHECK(blocked.code == "sandbox:breaker-open");

    gate.on_backend_crash(1100);         // n=2 → 到 1300
    CHECK(gate.breaker_open(1299));
    gate.on_backend_crash(1300);         // n=3 → 到 1700
    gate.on_backend_crash(1700);         // n=4 → 到 2500
    gate.on_backend_crash(2500);         // n=5 → 到 4100（已连续 5 次）
    CHECK(gate.consecutive_crashes() == 5);
    CHECK(gate.breaker_open(4099));
    CHECK_FALSE(gate.breaker_open(4100));

    // 冷却期满半开：后端恢复 → check 成功即闭合归零
    auto d = gate.check(req("s"), full, 4100);
    CHECK(d.allowed);
    CHECK(d.code.empty());
    CHECK(gate.consecutive_crashes() == 0);
    CHECK_FALSE(gate.breaker_open(999999));

    // 上界：10 次以上连续崩溃 → 退避钳在 30s
    gate.reset_breaker();
    for (int i = 0; i < 12; ++i) gate.on_backend_crash(0);
    CHECK(gate.breaker_open(29999));
    CHECK_FALSE(gate.breaker_open(30000));
}
