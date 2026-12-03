// R20 执行契约验收：Gate 判定出的 granted/policy 必须下传到执行面并真正强制。
//
// 为什么需要这一层：sandbox 若只做"放行/拒绝"一位判定，执行面无从知道
// workspace_root/limits，策略就是安全剧场。本测试钉死三件事：
//   ① 允许路径的 Decision 必带策略载荷，拒绝路径必不带；
//   ② confine_path 用语义（规范化后是否落在根内）而非表象（是否含 ".."）裁决；
//   ③ ToolExecutor 把判定随 ExecContext 下传，InProcess 工具显式零能力。
#include <oly/sandbox/sandbox.hpp>
#include <oly/tool/tool_executor.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <memory>
#include <string>
#include <utility>

using namespace oly;
using namespace oly::sandbox;

namespace {

class CapBackend final : public Backend {
public:
    explicit CapBackend(Capability caps, Enforcement e = Enforcement::Full, bool avail = true)
        : caps_(caps), e_(e), avail_(avail) {}
    Enforcement enforcement() const override { return e_; }
    bool available() const override { return avail_; }
    Capability capabilities() const override { return caps_; }

private:
    Capability caps_;
    Enforcement e_;
    bool avail_;
};

Policy ws_policy(std::string sid = "s") {
    return Policy{.session_id = std::move(sid),
                  .workspace_root = std::filesystem::path("D:/ws"),
                  .extra_writable_roots = {std::filesystem::path("D:/scratch")},
                  .limits = {}};
}

Request fs_req(const std::string& sid = "s", Capability need = Capability::FsRead) {
    return Request{.session_id = sid, .tool_name = "fs.read", .required = need};
}

}   // namespace

TEST_CASE("R20 判定携带策略载荷：允许非空 / 拒绝为空 / Partial-Warn 不裸奔", "[sandbox][contract]") {
    Gate gate(ws_policy());
    auto full = std::make_shared<CapBackend>(Capability::FsRead | Capability::FsWrite);

    const auto d = gate.check(fs_req(), full, 0);
    REQUIRE(d.allowed);
    REQUIRE(d.policy.workspace_root == std::filesystem::path("D:/ws"));
    REQUIRE(d.policy.extra_writable_roots.size() == 1);
    REQUIRE(has_all(d.granted, Capability::FsWrite));

    // 能力不足 → 拒绝，且不携带载荷（根本不会执行）
    const auto denied = gate.check(fs_req("s", Capability::Net), full, 0);
    REQUIRE_FALSE(denied.allowed);
    REQUIRE(denied.code == "sandbox:capability-denied");
    REQUIRE(denied.policy.workspace_root.empty());

    // 无后端 → fail-closed，同样不带载荷
    const auto none = gate.check(fs_req(), nullptr, 0);
    REQUIRE_FALSE(none.allowed);
    REQUIRE(none.policy.workspace_root.empty());

    // Partial+Warn 放行也必须带载荷，否则执行面无从强制 = "口头 Partial"
    Gate warn_gate(ws_policy(), PartialAction::Warn);
    auto partial = std::make_shared<CapBackend>(Capability::FsRead, Enforcement::Partial);
    const auto dw = warn_gate.check(fs_req(), partial, 0);
    REQUIRE(dw.allowed);
    REQUIRE_FALSE(dw.policy.workspace_root.empty());
}

TEST_CASE("R20 confine_path：语义裁决（规范化后是否落根内），不靠表象正则", "[sandbox][contract]") {
    Gate gate(ws_policy());
    auto full = std::make_shared<CapBackend>(Capability::All);
    const auto d = gate.check(fs_req(), full, 0);
    REQUIRE(d.allowed);

    // 合规：相对路径 / 区内含 ".." 但最终仍在区内 / 根本身 / 额外可写根
    const auto p1 = confine_path("notes/a.txt", d);
    REQUIRE(p1.has_value());
    REQUIRE(*p1 == std::filesystem::path("D:/ws/notes/a.txt"));

    const std::string benign = "notes/../a.txt";
    REQUIRE(benign.find("..") != std::string::npos);   // 表象上"可疑"
    const auto p2 = confine_path(benign, d);            // 语义上合法 → 不误伤
    REQUIRE(p2.has_value());
    REQUIRE(*p2 == std::filesystem::path("D:/ws/a.txt"));

    const auto p3 = confine_path(".", d);              // 根本身
    REQUIRE(p3.has_value());
    // MSVC 的 lexically_normal 对目录根留尾随分隔符（D:\ws\），与字面 D:/ws
    // 语义等价却字符串不等。故不比字面值——用幂等性证明根被接受且规范化稳定。
    const auto p3_again = confine_path(p3->string(), d);
    REQUIRE(p3_again.has_value());
    REQUIRE(*p3_again == *p3);

    const auto p4 = confine_path("D:/scratch/tmp.out", d, true);
    REQUIRE(p4.has_value());

    // 违规：向上穿越 / 绝对路径出区 / 只读写
    const auto bad1 = confine_path("../outside.txt", d);
    REQUIRE_FALSE(bad1.has_value());
    REQUIRE(bad1.error().code == "sandbox:path-outside-workspace");

    const auto bad2 = confine_path("D:/Windows/system32/x.dll", d);
    REQUIRE_FALSE(bad2.has_value());
    REQUIRE(bad2.error().code == "sandbox:path-outside-workspace");

    // 只授予 FsRead，却要求写 → 能力拒绝（不是"路径不在区内"）
    auto read_gate = std::make_shared<CapBackend>(Capability::FsRead);
    const auto ro = gate.check(fs_req("s", Capability::FsRead), read_gate, 0);
    const auto bad3 = confine_path("a.txt", ro, true);
    REQUIRE_FALSE(bad3.has_value());
    REQUIRE(bad3.error().code == "sandbox:capability-denied");

    // 未允许的决策 / 空工作区根 → 一律拒绝
    Decision disallowed;
    const auto bad4 = confine_path("a.txt", disallowed);
    REQUIRE_FALSE(bad4.has_value());
    REQUIRE(bad4.error().code == "sandbox:denied");

    Policy empty_root = ws_policy();
    empty_root.workspace_root.clear();
    Decision no_root;
    no_root.allowed = true;
    no_root.granted = Capability::FsRead;
    no_root.policy = empty_root;
    const auto bad5 = confine_path("a.txt", no_root);
    REQUIRE_FALSE(bad5.has_value());
    REQUIRE(bad5.error().code == "sandbox:path-outside-workspace");
}

TEST_CASE("R20 ToolExecutor 下传判定：External 带策略载荷 / InProcess 零能力", "[tool][contract]") {
    tool::ToolRegistry reg;
    sandbox::Decision external_seen;
    sandbox::Decision internal_seen;

    REQUIRE(reg.add(tool::ToolDecl{"fs.read", 1, true, tool::Isolation::External,
                                   Capability::FsRead},
                    [&external_seen](const tool::ToolCall&, const tool::ExecContext& ctx) {
                        external_seen = ctx.sandbox_decision;
                        return tool::ExecOutcome{true, "ok", {}};
                    }));
    REQUIRE(reg.add(tool::ToolDecl{"builtin.pure", 1, true, tool::Isolation::InProcess},
                    [&internal_seen](const tool::ToolCall&, const tool::ExecContext& ctx) {
                        internal_seen = ctx.sandbox_decision;
                        return tool::ExecOutcome{true, "ok", {}};
                    }));

    Gate gate(ws_policy());
    auto full = std::make_shared<CapBackend>(Capability::All);
    tool::ToolExecutor exec(reg, gate);

    const auto out = exec.run(tool::ToolCall{"fs.read", "{}"}, "s", 0, full);
    REQUIRE(out.ok);
    REQUIRE(external_seen.allowed);
    REQUIRE(external_seen.policy.workspace_root == std::filesystem::path("D:/ws"));
    REQUIRE(external_seen.source == PolicySource::DeploymentDefault);

    const auto in = exec.run(tool::ToolCall{"builtin.pure", "{}"}, "s", 0, full);
    REQUIRE(in.ok);
    REQUIRE(internal_seen.allowed);
    REQUIRE(internal_seen.granted == Capability::None);   // 纯函数不得被误当文件工具
    REQUIRE(internal_seen.policy.workspace_root.empty());

    // 被拒的 External 绝不进入执行面（判定快照不被污染）
    external_seen = Decision{};
    auto dead = std::make_shared<CapBackend>(Capability::All, Enforcement::Full, false);
    const auto denied = exec.run(tool::ToolCall{"fs.read", "{}"}, "s", 0, dead);
    REQUIRE_FALSE(denied.ok);
    REQUIRE(denied.code == "sandbox:unavailable");
    REQUIRE_FALSE(external_seen.allowed);
}
