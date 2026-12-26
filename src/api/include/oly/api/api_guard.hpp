// OLY · api —— 开放 API 的速率面与独立审计面（M2 开放 API 未完成项收口）。
// 两个能力都必须是**每请求热路径**上可接受的成本：不新增线程、不新增锁、
// 不随请求数增长内存（定容）。
//
// ① 按令牌限流：GCRA（虚拟调度/漏桶的等价实现），单原子 CAS 状态——
//    状态就是"该令牌的理论到达时间 tat"，一次 admit = 一次 CAS（无竞争时一次成功）。
//    按**令牌指纹**分桶而不是明文 token：审计/读面绝不回显凭据本身；定容槽数
//    由装配期给定（默认 4096），槽满即拒（rate:table-full）——与"连接不随请求增长"
//    同一纪律，不允许攻击者用陌生 token 无限撑大内存。
// ② 独立审计：定容环形，每个槽一个 atomic<shared_ptr<const Entry>>（RCU 家族）。
//    写侧只一次 release store；读侧 acquire load 即拿到不可变整条，无撕裂、无锁。
//    记录方法/路径/status/裁决/令牌指纹/主体，**不记 Authorization 原文**。
#pragma once

#include "oly/core/id.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace oly::api {

// FNV-1a 64：短 token 的指纹；不是安全哈希，只用于定容分桶 + 审计去敏。
// 碰撞只会让两个 token 共享一份速率状态（更保守），不会泄漏明文。
inline uint64_t token_fingerprint(const std::string_view token) noexcept {
    uint64_t h = 14695981039346656037ull;
    for (const unsigned char c : token) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

struct RateConfig {
    double rate_per_s = 0.0;   // 0 = 不限流（既有部署行为不变）
    double burst = 0.0;        // 桶容量（请求数）
    std::size_t slots = 4096;  // 装配期定容；必须 > 0
};

struct RateVerdict {
    enum class Code : uint8_t { Ok, Limited, TableFull, Disabled };
    Code code = Code::Ok;
    uint32_t retry_after_ms = 0;   // 受限时建议重试延迟
    bool limited() const noexcept { return code == Code::Limited || code == Code::TableFull; }
};

class RateLimiter {
public:
    explicit RateLimiter(RateConfig cfg);

    RateVerdict admit(uint64_t fingerprint, uint64_t now_us);

    // 读面计数（观测"是否真的在限流"，不是只有 429 数）
    std::uint64_t admitted() const noexcept { return admitted_.load(std::memory_order_relaxed); }
    std::uint64_t limited() const noexcept { return limited_.load(std::memory_order_relaxed); }
    std::uint64_t table_full() const noexcept {
        return table_full_.load(std::memory_order_relaxed);
    }
    const RateConfig& config() const noexcept { return cfg_; }

private:
    struct Slot {
        std::atomic<uint64_t> fp{0};     // 0 = 空；CAS 认领（冲突即换槽）
        std::atomic<uint64_t> tat_us{0}; // GCRA 理论到达时间（us）
    };

    RateConfig cfg_;
    double emission_us_ = 0.0;      // 1/rate 秒（us）
    double burst_us_ = 0.0;         // burst * emission
    std::vector<std::unique_ptr<Slot>> slots_;   // atomic 不可移动 → 指针化定容数组
    std::atomic<std::uint64_t> admitted_{0};
    std::atomic<std::uint64_t> limited_{0};
    std::atomic<std::uint64_t> table_full_{0};
};

struct AuditEntry {
    uint64_t seq = 0;
    uint64_t at_ms = 0;
    uint64_t token_fp = 0;   // 0 = 匿名请求
    uint64_t principal = 0;  // ULID 键（0 = 未解析）
    std::string method;      // GET/POST/...
    std::string path;        // 不含 query（避免把 token/密钥写进审计）
    std::string decision;    // admit / rate_limited / table_full / anonymous / unknown_token
    unsigned status = 0;
};

inline constexpr std::size_t default_api_audit_page_limit = 64;
inline constexpr std::size_t max_api_audit_page_limit = 512;

// Closed set of gate decisions emitted by the HTTP server gate.
bool valid_audit_decision_name(std::string_view name) noexcept;

// Keyset query over retained ring entries ordered by seq descending. before_seq is an
// exclusive upper bound on entry seq (first page omits it); filters apply before limit.
struct ApiAuditQuery {
    std::size_t limit{default_api_audit_page_limit};
    std::optional<std::uint64_t> before_seq;
    std::optional<std::string> decision;
    std::optional<unsigned> status;
};

struct ApiAuditPage {
    std::vector<std::shared_ptr<const AuditEntry>> entries;
    bool truncated{};
};

// 定容环形审计（RCU 家族）：槽数装配期定容；写覆盖最旧，不随请求增长内存。
class ApiAudit {
public:
    explicit ApiAudit(std::size_t capacity);

    void record(AuditEntry e);

    // 最新在前，最多 limit 条；快照不可变，读侧无锁。
    std::vector<std::shared_ptr<const AuditEntry>> snapshot(std::size_t limit) const;

    // Keyset/filtered page over the retained ring; entries are immutable once loaded.
    ApiAuditPage query(const ApiAuditQuery& request) const;

    std::uint64_t recorded() const noexcept { return seq_.load(std::memory_order_relaxed); }
    std::size_t capacity() const noexcept { return slots_.size(); }

private:
    using EntrySlot = std::atomic<std::shared_ptr<const AuditEntry>>;
    std::vector<std::unique_ptr<EntrySlot>> slots_;   // atomic 不可移动 → 指针化
    std::atomic<uint64_t> seq_{0};
};

}   // namespace oly::api
