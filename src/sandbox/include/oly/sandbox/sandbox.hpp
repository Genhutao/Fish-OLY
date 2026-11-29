// OLY · sandbox —— 逐调用沙箱策略与 fail-closed（P16，docs/14 §3 M2-7；
// 提案 12 §3/§7 / dsh sandbox 模式与强制完整性）。
//
// 问题：没有"策略逐调用携带"与"部分强制"概念——工具调用要么全裸跑，
// 要么静默降级，出错面不可归因。
//
// 设计落点：
//   · SandboxPolicy{workspace_root, extra_writable_roots, session_id, limits}
//     每次 tools/call 前解析，来源优先级：**显式批准 > 会话最近 > 部署默认**。
//   · 后端只声明能力：enforcement ∈ {Full, Partial} + available()。
//     Partial 后端按配置 partial_action 处置：Reject（Windows 默认，风险 3）
//     或 Warn——两条路都**不得静默放行**：Warn 的 Decision.enforcement=Partial
//     显式携带，调用方必须记录（Full 才是唯一可静默的形态）。
//   · **无后端 / 后端不可用 → SANDBOX_UNAVAILABLE fail-closed**：拒绝调用，
//     绝不裸跑。
//   · limits 对齐 cpu/memory/file_size/open_files/processes（0 = 不限）。
//   · 插件（后端宿主）崩溃：指数退避（base 100ms，2^n，上界 30s），
//     连续失败达阈值熔断（open），冷却期满半开——一次成功即闭合归零。
//   · 宿主蓝绿替换（P22）保证后端升级不断连：Gate 只持 shared_ptr<Backend>，
//     换后端 = 换指针，在途请求持旧引用跑完。
//
// 线程契约：Gate 属一个 loop（同 OlyContext 约定），串行访问零锁。
#pragma once

#include "oly/core/result.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace oly::sandbox {

enum class Enforcement : uint8_t { Full = 1, Partial = 2 };
const char* enforcement_name(Enforcement e);

enum class PartialAction : uint8_t { Reject = 1, Warn = 2 };
const char* partial_action_name(PartialAction a);

enum class PolicySource : uint8_t { ExplicitApproval = 1, SessionRecent = 2, DeploymentDefault = 3 };
const char* policy_source_name(PolicySource s);

struct Limits {
    uint64_t cpu_ms = 0;         // 0 = 不限（真钳制由后端执行；模块只携带）
    uint64_t memory_mb = 0;
    uint64_t file_size_mb = 0;
    uint32_t open_files = 0;
    uint32_t processes = 0;
};

struct Policy {
    std::string session_id;
    std::filesystem::path workspace_root;
    std::vector<std::filesystem::path> extra_writable_roots;
    Limits limits;
};

struct Request {
    std::string session_id;
    std::string tool_name;
};

struct Decision {
    bool allowed = false;
    Enforcement enforcement = Enforcement::Full;
    PolicySource source = PolicySource::DeploymentDefault;
    std::string code;    // 拒绝/告警码：sandbox:unavailable / sandbox:partial-rejected /
                         // sandbox:breaker-open / sandbox:bad-policy（允许时为空）
};

// 后端抽象：宿主实现（Windows Job Object / Linux namespaces…）。蓝绿替换 =
// 换 shared_ptr，Gate 不感知。
class Backend {
public:
    virtual ~Backend() = default;
    virtual Enforcement enforcement() const = 0;
    virtual bool available() const = 0;
};

class Gate {
public:
    // deployment_default：部署默认策略（兜底）；partial_action：Windows 默认 Reject（风险 3）
    explicit Gate(Policy deployment_default = {}, PartialAction partial_action = PartialAction::Reject);

    // ── 策略登记（来源三级）────────────────────────────────────────────
    // 显式批准：用户/管理面逐会话批准（覆盖会话最近）。空 workspace_root 拒绝。
    Result<void> approve_explicit(const Policy& p);
    // 会话最近批准（显式未登记时的次选）。
    Result<void> remember_session(const Policy& p);

    // ── 每次 tools/call 前的强制点 ─────────────────────────────────────
    Decision check(const Request& req, const std::shared_ptr<Backend>& backend, uint64_t now_ms);

    // ── 崩溃退避与熔断（后端宿主崩溃时由宿主回调）──────────────────────
    void on_backend_crash(uint64_t now_ms);
    // 熔断当前是否打开（now_ms 在冷却窗内 → true）
    bool breaker_open(uint64_t now_ms) const;
    // 半开成功（check 通过一次）自动闭合归零；手动复位留给测试/运维
    void reset_breaker() noexcept;

    // 观测面
    std::uint32_t consecutive_crashes() const noexcept { return consecutive_crashes_; }
    PartialAction partial_action() const noexcept { return partial_action_; }

private:
    struct Resolved {
        Policy policy;
        PolicySource source = PolicySource::DeploymentDefault;
    };
    Result<Resolved> resolve(const Request& req) const;

    Policy default_;
    PartialAction partial_action_;
    std::map<std::string, Policy> explicit_;     // 显式批准（覆盖会话最近）
    std::map<std::string, Policy> recent_;       // 会话最近

    // 崩溃退避（毫秒）：base 100ms，2^n，上界 30s；连续 5 次熔断
    std::uint32_t consecutive_crashes_ = 0;
    std::uint64_t next_attempt_ms_ = 0;   // 0 = 不在退避窗
    static constexpr std::uint32_t kBreakThreshold = 5;
    static constexpr std::uint64_t kBackoffBaseMs = 100;
    static constexpr std::uint64_t kBackoffCapMs = 30000;
};

}   // namespace oly::sandbox
