// OLY · artifact —— 版本化制品与热重载协议（P22，docs/14 §3 M2-6）。
//
// 真正的问题不是"能不能换代码"，而是两个：
//   ① 替换后**旧事件还能不能用旧代码重放**？→ 制品内容寻址 + artifact_set_hash
//     写进 decision.recorded；缺制品时重放**显式失败**，不许静默用当前版本顶上。
//   ② **在途决策会不会被换掉一半语义**？→ 在途持旧 shared_ptr，DRAIN 到 0 才 SWAP；
//      绝不允许一个请求前半段用旧制品、后半段用新制品。
//
// 状态机（每 scope 独立、串行）：
//   PREPARE（带外构建校验）→ DRAIN（停准入，等在途归零）→ SWAP（发布新 shared_ptr）
//   → VERIFY（健康检查 / 影子决策）→ COMMIT（activation 落盘后才宣称完成）
// 任一步失败 → ROLLBACK（回到上一个已提交集，恢复是 O(1)：换回旧指针）。
//
// 纪律：
//   · flag 控制（默认关）：热重载是运维能力，不是默认行为。
//   · 回放期间禁用（set_replay(true)）——回放中途换制品会让"同一段历史"用两套代码解释。
//   · 只替换声明 compat 的制品；引擎结构性变更仍走版本发布 + 迁移（P20）。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace oly::artifact {

// 语义化版本（只实现比较与解析：M2 不需要 range 语法糖）
struct Version {
    uint16_t major = 0;
    uint16_t minor = 0;
    uint16_t patch = 0;

    friend bool operator==(const Version&, const Version&) = default;
    friend auto operator<=>(const Version&, const Version&) = default;
};

// "1.2.3" → Version；非法返回 nullopt（不猜、不截断）
std::optional<Version> parse_version(std::string_view text);
std::string to_string(const Version& v);

enum class ArtifactKind : uint8_t { Tool = 1, Hook = 2, Llm = 3, Skill = 4, Render = 5 };
const char* kind_name(ArtifactKind k);

// 兼容范围：同 major 且 minor ≥ min_minor 才能在线替换（跨 major = 结构性变更）
struct CompatRange {
    uint16_t major = 0;
    uint16_t min_minor = 0;

    bool accepts(const Version& v) const noexcept {
        return v.major == major && v.minor >= min_minor;
    }
};

struct Artifact {
    ContentId id{};                  // 内容寻址（同 id 同字节）
    ArtifactKind kind = ArtifactKind::Tool;
    Version version{};
    std::vector<ContentId> deps;     // 依赖制品（必须在同一 set 里解析到）
    CompatRange compat{};            // 可在线替换的范围
    std::string signature;           // 非空 = 已签（M2 校验存在性；真验证随发布链）
};

struct ArtifactSet {
    uint64_t generation = 0;
    std::vector<Artifact> items;     // 按 (kind, id) 排序 —— set hash 稳定
    ContentId hash{};                // 由 compute_set_hash 填

    const Artifact* find(ArtifactKind kind, const ContentId& id) const noexcept;
};

// 集合哈希：对排序后的 (kind, id, version, deps) 求 sha256。
// 顺序敏感 → 先排序（同集合不同构造顺序必须同哈希，否则重放对不上账）。
ContentId compute_set_hash(ArtifactSet& set);

enum class ReloadState : uint8_t { Idle, Prepare, Drain, Swap, Verify, Commit };
const char* state_name(ReloadState s);

enum class ReloadError : uint8_t {
    None = 0,
    Disabled,       // flag 关闭
    ReplayLocked,   // 回放期间
    RateLimited,    // 重载过频
    BadSet,         // 集合自校验失败（依赖缺失/未签/compat 不符）
    InFlight,       // 在途请求未归零（DRAIN 未完成）
    NotPrepared,    // 状态机乱序
    VerifyFailed,   // 健康检查失败（已自动回滚）
};
const char* reload_error_name(ReloadError e);

// 提交产物（runtime.artifact.activated 的载荷原料）
struct Activation {
    ArtifactKind kind = ArtifactKind::Tool;
    ContentId artifact_set_hash{};
    std::string scope;
    std::string strategy;   // "drain-swap-verify"
    uint64_t at_seq = 0;
};

class ArtifactHost {
public:
    // initial：启动时加载的集合（空集合法：还没有任何制品）
    explicit ArtifactHost(ArtifactSet initial = {}, bool enabled = false);

    // 只读快照：在途请求持它，SWAP 只换指针，不会把语义从中间劈开
    std::shared_ptr<const ArtifactSet> current() const noexcept {
        return set_.load(std::memory_order_acquire);
    }
    ContentId current_hash() const noexcept {
        const auto s = current();
        return s == nullptr ? ContentId{} : s->hash;
    }

    // 重放：按 hash 取历史集合。缺制品 → 显式失败（绝不退回当前版本）
    Result<std::shared_ptr<const ArtifactSet>> require(const ContentId& set_hash) const;

    void set_enabled(bool on) noexcept { enabled_.store(on, std::memory_order_release); }
    bool enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }
    void set_replay(bool replaying) noexcept { replaying_.store(replaying, std::memory_order_release); }
    bool replaying() const noexcept { return replaying_.load(std::memory_order_acquire); }
    // 最小重载间隔（毫秒；0 = 不限）。过频 = 拿生产环境当开发环境用。
    void set_min_interval_ms(uint64_t ms) noexcept { min_interval_ms_ = ms; }

    // ── 状态机（每 scope 串行；跨 scope 并发由调用方分片保证）────────────
    ReloadError prepare(const std::string& scope, ArtifactSet next, uint64_t now_ms);
    ReloadError drain(std::size_t in_flight);       // 在途 > 0 → InFlight
    ReloadError swap();                             // 发布新指针（Drain 之后）
    ReloadError verify(bool healthy);               // false → 自动回滚 + VerifyFailed
    std::optional<Activation> commit(uint64_t at_seq);
    ReloadError abort();                            // 任意阶段放弃（回滚到已提交集）

    ReloadState state() const noexcept { return state_; }
    std::size_t pending_generation() const noexcept { return pending_ == nullptr ? 0 : pending_->generation; }
    // 回滚次数（观测面：坏制品不是异常，是预期内的事件）
    uint64_t rollbacks() const noexcept { return rollbacks_; }

private:
    // 自校验：依赖齐全、签名非空、compat 覆盖自身版本、同 (kind,id) 不重复
    bool validate(const ArtifactSet& set) const;

    std::atomic<std::shared_ptr<const ArtifactSet>> set_{};
    std::shared_ptr<const ArtifactSet> pending_{};
    std::shared_ptr<const ArtifactSet> previous_{};   // 已提交的上一版（回滚目标）
    // 制品库（内容寻址史）：重放按 artifact_set_hash 取回历史集合。
    // 上限滚动淘汰——淘汰的集合再被要求重放就是 artifact:missing（显式失败）。
    std::vector<std::shared_ptr<const ArtifactSet>> history_;
    std::atomic<bool> enabled_{false};
    std::atomic<bool> replaying_{false};
    uint64_t min_interval_ms_ = 0;
    uint64_t last_commit_ms_ = 0;
    bool committed_once_ = false;   // now_ms=0 也是合法时刻，不能拿 0 当"没提交过"
    uint64_t started_ms_ = 0;
    uint64_t rollbacks_ = 0;
    ReloadState state_ = ReloadState::Idle;
    std::string scope_;
};

}   // namespace oly::artifact
