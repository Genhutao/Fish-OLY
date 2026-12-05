// 工具执行闭环（docs/04-engineering.md ToolHost 生产 attach / sandbox 强制点）。
// 验收：未注册 → fail-closed；沙箱无后端 → unavailable（绝不裸跑）；
// Partia l+Reject → 拒绝；Full + 注册 → 结果可回填；确定性（同输入同输出）。
#include <oly/sandbox/sandbox.hpp>
#include <oly/tool/tool_executor.hpp>

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>

using namespace oly;

namespace {

class BackendStub final : public sandbox::Backend {
public:
    explicit BackendStub(sandbox::Enforcement e, bool avail = true)
        : e_(e), avail_(avail) {}
    sandbox::Enforcement enforcement() const override { return e_; }
    bool available() const override { return avail_; }
private:
    sandbox::Enforcement e_;
    bool avail_;
};

tool::ToolRegistry registry_with_echo() {
    tool::ToolRegistry r;
    REQUIRE(r.add(tool::ToolDecl{"echo", 1, true},
                  [](const tool::ToolCall& c, const tool::ExecContext&) {
                      return tool::ExecOutcome{true, c.args_json, {}};
                  }));
    return r;
}

}   // namespace

TEST_CASE("工具执行：沙箱 fail-closed（无后端 / Partial+Reject / 熔断）", "[tool][executor]") {
    auto reg = registry_with_echo();
    sandbox::Gate gate;
    tool::ToolExecutor exec(reg, gate);
    const tool::ToolCall call{"echo", "{\"x\":1}"};

    // 无后端 → unavailable，绝不执行。
    const auto none = exec.run(call, "session-1", 0, nullptr);
    REQUIRE_FALSE(none.ok);
    REQUIRE(none.code == "sandbox:unavailable");

    // 后端不可用同样拒绝。
    const auto down = exec.run(call, "session-1", 0, std::make_shared<BackendStub>(sandbox::Enforcement::Full, false));
    REQUIRE_FALSE(down.ok);
    REQUIRE(down.code == "sandbox:unavailable");

    // Partial + 默认 Reject → 拒绝（Windows 风险口径）。
    const auto partial = exec.run(call, "session-1", 0, std::make_shared<BackendStub>(sandbox::Enforcement::Partial));
    REQUIRE_FALSE(partial.ok);
    REQUIRE(partial.code == "sandbox:partial-rejected");

    // 熔断窗内 → 拒绝。
    auto full = std::make_shared<BackendStub>(sandbox::Enforcement::Full);
    for (int i = 0; i < 5; ++i) gate.on_backend_crash(1000);
    REQUIRE(gate.breaker_open(1000));
    const auto open = exec.run(call, "session-1", 1000, full);
    REQUIRE_FALSE(open.ok);
    REQUIRE(open.code == "sandbox:breaker-open");
}

TEST_CASE("工具执行：Full 后端 + 已注册工具 → 确定性结果；未注册拒绝", "[tool][executor]") {
    auto reg = registry_with_echo();
    sandbox::Gate gate;
    tool::ToolExecutor exec(reg, gate);
    auto full = std::make_shared<BackendStub>(sandbox::Enforcement::Full);
    const tool::ToolCall call{"echo", "{\"x\":1}"};

    const auto a = exec.run(call, "session-1", 0, full);
    const auto b = exec.run(call, "session-1", 0, full);
    REQUIRE(a.ok);
    REQUIRE(a.text == call.args_json);
    REQUIRE(b.ok);
    REQUIRE(b.text == a.text);   // 同输入同输出（可重放）

    const auto unknown = exec.run(tool::ToolCall{"hacker.root", "{}"}, "session-1", 0, full);
    REQUIRE_FALSE(unknown.ok);
    REQUIRE(unknown.code == "tool:unknown");

    const auto badargs = exec.run(tool::ToolCall{"echo", ""}, "session-1", 0, full);
    REQUIRE_FALSE(badargs.ok);
    REQUIRE(badargs.code == "tool:bad-args");
}
