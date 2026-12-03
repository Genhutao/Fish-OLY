// 内置工具集（生产默认工具面）：确定性、InProcess 隔离、无需沙箱后端。
// 为什么这条必须有：内置工具若被误标 External，生产（无后端）会全部 fail-closed，
// 工具面看起来"接好了"实际一个都跑不了——这条用例正是那个失败的守门人。
#include <oly/tool/builtin_tools.hpp>
#include <oly/tool/tool_executor.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <memory>
#include <string>

using namespace oly;

namespace {

bool has(const std::vector<tool::ToolDecl>& decls, const std::string& name) {
    return std::any_of(decls.begin(), decls.end(),
                       [&](const tool::ToolDecl& d) { return d.name == name; });
}

}   // namespace

TEST_CASE("内置工具：注册清单稳定（echo/clock/list）且全部 InProcess", "[tool][builtin]") {
    tool::ToolRegistry reg;
    const auto decls = tool::register_builtin_tools(reg);
    REQUIRE(decls.size() == 3);
    REQUIRE(has(decls, "text.echo"));
    REQUIRE(has(decls, "world.clock"));
    REQUIRE(has(decls, "tool.list"));
    // 注册即查得到：key 计算若被 move 打断，三个工具会塌成同一个键
    REQUIRE(reg.entries().size() == 3);
    REQUIRE(reg.find("text.echo") != nullptr);
    REQUIRE(reg.find("world.clock") != nullptr);
    for (const auto& d : decls) {
        REQUIRE(d.isolation == tool::Isolation::InProcess);
        REQUIRE(d.pure_readonly);
    }
}

TEST_CASE("内置工具：无沙箱后端仍可执行（隔离形态决定强制点适用面）", "[tool][builtin]") {
    tool::ToolRegistry reg;
    const auto decls = tool::register_builtin_tools(reg);
    (void)decls;
    sandbox::Gate gate;
    tool::ToolExecutor exec(reg, gate);

    // 关键：backend 为空（生产尚未接沙箱后端）——InProcess 工具不得因此被拒。
    const auto echo = exec.run(tool::ToolCall{"text.echo", R"({"text":"风起了"})"}, "s", 7, nullptr);
    REQUIRE(echo.ok);
    REQUIRE(echo.text == "风起了");

    const auto clock = exec.run(tool::ToolCall{"world.clock", "{}"}, "s", 1234, nullptr);
    REQUIRE(clock.ok);
    REQUIRE(clock.text == "1234");   // 拍位点，不是墙钟（可重放）

    const auto list = exec.run(tool::ToolCall{"tool.list", "{}"}, "s", 0, nullptr);
    REQUIRE(list.ok);
    REQUIRE(list.text.find("text.echo") != std::string::npos);
    REQUIRE(list.text.find("tool.list") != std::string::npos);
}

TEST_CASE("内置工具：坏参数显式失败，绝不猜默认值", "[tool][builtin]") {
    tool::ToolRegistry reg;
    tool::register_builtin_tools(reg);
    sandbox::Gate gate;
    tool::ToolExecutor exec(reg, gate);

    // 缺 text 字段 / 不是对象 / 空载荷 → 一律 bad-args（"看起来成功"的脏结果更危险）
    REQUIRE(exec.run(tool::ToolCall{"text.echo", "{}"}, "s", 0, nullptr).code == "tool:bad-args");
    REQUIRE(exec.run(tool::ToolCall{"text.echo", R"([1,2])"}, "s", 0, nullptr).code ==
            "tool:bad-args");
    REQUIRE(exec.run(tool::ToolCall{"text.echo", ""}, "s", 0, nullptr).code == "tool:bad-args");
    REQUIRE(exec.run(tool::ToolCall{"world.clock", "not json"}, "s", 0, nullptr).code ==
            "tool:bad-args");
}

TEST_CASE("外部工具：同注册表内仍 fail-closed（内置通道不放松沙箱）", "[tool][builtin]") {
    tool::ToolRegistry reg;
    tool::register_builtin_tools(reg);
    // 外部工具（默认 Isolation::External）——无后端必须拒绝，哪怕与内置工具共存。
    REQUIRE(reg.add(tool::ToolDecl{"fs.read", 1, true}, [](const tool::ToolCall&,
                                                         const tool::ExecContext&) {
        return tool::ExecOutcome{true, "不该执行", {}};
    }));
    sandbox::Gate gate;
    tool::ToolExecutor exec(reg, gate);

    const auto denied = exec.run(tool::ToolCall{"fs.read", R"({"path":"/etc/passwd"})"}, "s", 0,
                                 nullptr);
    REQUIRE_FALSE(denied.ok);
    REQUIRE(denied.code == "sandbox:unavailable");
}
