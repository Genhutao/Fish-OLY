// OLY · sandbox —— 逐调用沙箱策略与 fail-closed（P16，docs/14 §3 M2-7；
// 提案 12 §3/§7 / dsh sandbox 模式与强制完整性）。
//
// 三条设计原则（2026-12-04 重做）：
//   ① 通用性：后端能力从 Full/Partial 二分升级为**能力位**（文件读/写、网络、
//      进程、环境变量）。工具声明"本次调用需要哪些能力"，门只放行"后端覆盖
//      且策略允许"的集合——一个只读文件工具不必因为有网络后端就被当成全能。
//   ② 扩展性：后端宿主在装配期按名字注册实现，热调时只做**选择/换手**；
//      REST 不能凭空声明能力（那等于用口头承诺代替隔离，是安全剧场）。
//   ③ 性能：热路径只读两份 atomic<shared_ptr<const T>>（策略快照 + 当前后端），
//      无锁查表、能力位与；写路径 copy-on-write 整份快照并原子换手，
//      所以"热调"不会让正在进行的调用看到半份配置。
//
// fail-closed 不变：无后端 / 后端不可用 / 缺能力 / 熔断 → 显式拒绝，绝不裸跑。
#pragma once

#include "oly/core/result.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace oly::sandbox {

enum class Enforcement : uint8_t { Full = 1, Partial = 2 };
const char* enforcement_name(Enforcement e);

enum class PartialAction : uint8_t { Reject = 1, Warn = 2 };
const char* partial_action_name(PartialAction a);

enum class PolicySource : uint8_t { ExplicitApproval = 1, SessionRecent = 2, DeploymentDefault = 3 };
const char* policy_source_name(PolicySource s);

// 能力位（可组合）：工具按最小必要声明，门按位裁决。
enum class Capability : uint32_t {
    None = 0,
    FsRead = 1u << 0,
    FsWrite = 1u << 1,
    Net = 1u << 2,
    Process = 1u << 3,
    Env = 1u << 4,
    All = FsRead | FsWrite | Net | Process | Env,
};
constexpr Capability operator|(const Capability a, const Capability b) noexcept {
    return static_cast<Capability>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
constexpr Capability operator&(const Capability a, const Capability b) noexcept {
    return static_cast<Capability>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}
constexpr bool has_all(const Capability have, const Capability need) noexcept {
    return (have & need) == need;
}
std::string capability_names(Capability c);   // 稳定文本（审计/GET 读面）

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
    Capability required = Capability::None;   // 最小必要能力；默认无系统调用面
};

struct Decision {
    bool allowed = false;
    Enforcement enforcement = Enforcement::Full;
    PolicySource source = PolicySource::DeploymentDefault;
    Capability granted = Capability::None;    // 本次实际授予（归因，不参与裁决）
    std::string backend_name;                 // 空 = 无后端（拒绝）
    std::string code;    // 拒绝/告警码：sandbox:unavailable / sandbox:capability-denied …
    // 本次解析出的策略载荷（workspace_root / extra_writable_roots / limits）。
    // 判定不再是终点：执行面据此强制路径白名单与资源上限。
    // 拒绝路径上为空——根本不会执行，无需载荷。
    Policy policy;
};

// 执行面路径强制：把参数路径按词法约束到本次策略允许的根内。
// 纯计算（lexically_normal，不碰文件系统）——保持 ExecFn 可 offload / 可重放；
// 符号链接逃逸由工作区部署纪律保证（区内不放指向外部的链接）。
// 返回规范化后的绝对路径；越界 / 未授权写 → sandbox:path-outside-workspace。
Result<std::filesystem::path> confine_path(const std::string& raw, const Decision& decision,
                                           bool for_write = false);

// 后端抽象：宿主实现（Windows Job Object / Linux namespaces…）。蓝绿替换 =
// 换 shared_ptr，Gate 不感知。capabilities() 是**宿主代码声明**的能力事实，
// 不是 REST 可以改的配置——这条边界是 fail-closed 能成立的前提。
class Backend {
public:
    virtual ~Backend() = default;
    virtual Enforcement enforcement() const = 0;
    virtual bool available() const = 0;
    // 默认按 enforcement 推导：Full=全部，Partial=只读文件（最保守的可验证子集）
    virtual Capability capabilities() const {
        return enforcement() == Enforcement::Full ? Capability::All : Capability::FsRead;
    }
};

// 宿主后端注册表：装配期注册、运行期只允许按名字选择。
// 读侧 atomic_load（无锁）；写侧 COW 整张表（热调不打断在途调用）。
class BackendRegistry {
public:
    bool register_backend(std::string name, std::shared_ptr<Backend> backend);
    bool remove(const std::string& name);
    std::shared_ptr<Backend> get(const std::string& name) const;
    std::vector<std::string> names() const;
    std::size_t size() const;

private:
    using Map = std::map<std::string, std::shared_ptr<Backend>>;
    std::atomic<std::shared_ptr<const Map>> map_{std::make_shared<const Map>()};
    mutable std::mutex write_mu_;   // 只保护写写竞争；读侧完全无锁
};

class Gate {
public:
    explicit Gate(Policy deployment_default = {}, PartialAction partial_action = PartialAction::Reject);

    // ── 策略登记（来源三级）────────────────────────────────────────────
    Result<void> approve_explicit(const Policy& p);
    Result<void> remember_session(const Policy& p);
    // R19 热调：部署默认 / Partial 处置整体换手（COW，读侧零锁）
    void set_deployment_default(const Policy& p);
    void set_partial_action(PartialAction a);

    // ── 后端管理（只选宿主注册过的名字）────────────────────────────────
    Result<void> select_backend(const BackendRegistry& registry, const std::string& name);
    void clear_backend() noexcept;

    // ── 每次 tools/call 前的强制点 ─────────────────────────────────────
    // 热路径：读策略快照 + 当前后端快照，无锁查表 + 位运算。
    Decision check(const Request& req, uint64_t now_ms) const;
    // 兼容/测试形态：显式指定后端（不查注册表），语义与上面完全一致。
    Decision check(const Request& req, const std::shared_ptr<Backend>& backend,
                   uint64_t now_ms) const;

    // ── 崩溃退避与熔断 ─────────────────────────────────────────────────
    void on_backend_crash(uint64_t now_ms);
    bool breaker_open(uint64_t now_ms) const;
    void reset_breaker() noexcept;

    // 观测面
    uint32_t consecutive_crashes() const noexcept {
        return consecutive_crashes_.load(std::memory_order_relaxed);
    }
    PartialAction partial_action() const;
    std::string backend_name() const;
    Policy deployment_default() const;
    std::size_t policy_revision() const noexcept {
        return policy_revision_.load(std::memory_order_acquire);
    }

private:
    struct PolicySet {
        Policy default_policy;
        PartialAction partial = PartialAction::Reject;
        std::unordered_map<std::string, Policy> explicit_policies;
        std::unordered_map<std::string, Policy> recent_policies;
    };
    struct Binding {
        std::string name;
        std::shared_ptr<Backend> backend;
    };

    struct Resolved {
        Policy policy;
        PolicySource source = PolicySource::DeploymentDefault;
    };
    Resolved resolve(const PolicySet& snap, const Request& req) const noexcept;
    Decision decide(const Request& req, const PolicySet& snap,
                    const std::shared_ptr<Backend>& backend, const std::string& backend_name,
                    uint64_t now_ms) const;
    void mutate_policy(const std::function<void(PolicySet&)>& fn);

    std::atomic<std::shared_ptr<const PolicySet>> policies_;
    std::atomic<std::shared_ptr<const Binding>> binding_;
    mutable std::mutex policy_write_mu_;
    std::atomic<std::size_t> policy_revision_{0};

    // 熔断计数全原子：热路径不与写路径共享可变状态
    mutable std::atomic<uint32_t> consecutive_crashes_{0};
    mutable std::atomic<uint64_t> next_attempt_ms_{0};
    static constexpr uint32_t kBreakThreshold = 5;
    static constexpr uint64_t kBackoffBaseMs = 100;
    static constexpr uint64_t kBackoffCapMs = 30000;
};

}   // namespace oly::sandbox
