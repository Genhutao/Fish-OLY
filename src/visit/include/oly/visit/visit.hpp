// OLY · visit —— 串门协议（M3 生态 / docs/03 §22.2）。
//
// 访客令牌与人类/服务令牌**不同源**：它只在 VisitRegistry 里，从不进 Auth 表——
// 因此一张访客令牌无法被用于普通 REST/WS 路由（没有 Credential 就过不了门槛），
// 这是权限面最要紧的一条；把访客令牌塞进 Auth 再用 scope 限制，等于给它一条
// "换张表就能提权"的路。
//
// 公开场景切片只投影 canon + 有界消息窗口（E2.2 可见表同源），**不含**：
// 成员表/角色、presence、pending 队列、内部事实、审计——那些是宿主的内部态。
// 回归摘要 = 访问期间看到的消息 seq 集合的确定性指纹（sha256），宿主据此能
// 回答"访客到底看到了什么"，不是一句口头承诺。
//
// 注册表 COW + 原子快照（RCU 家族，读侧无锁）；容量装配期定容，满即拒——
// 访客令牌不随访问次数增长内存/线程。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/domain/domain.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace oly::visit {

// 一条访客授予（token 原文只留在调用方；注册表按指纹索引，不存 token 本身）。
struct Grant {
    uint64_t fingerprint = 0;                 // token 指纹（SHA-256 前 8 字节）
    domain::SessionId session{};              // 限定单一会话
    domain::PrincipalId visitor{};            // 访客身份（只读投影中的 actor 归属）
    domain::PrincipalId host{};               // 授予者（平台 Owner / 会话 Owner）
    uint64_t issued_ms = 0;                   // 授予时刻（调用方注入时钟）
    uint64_t expires_ms = 0;                  // 到期时刻；0 = 不过期
    std::uint32_t scene_limit = 64;           // 该令牌单次场景切片最大消息数
};

// 公开场景切片（可证伪：字段集就是全部对外暴露的内容）。
struct SceneSlice {
    domain::SessionId session{};
    std::string canon;
    struct Row {
        uint64_t seq = 0;
        domain::PrincipalId actor{};
        std::string text;
    };
    std::vector<Row> rows;
    uint64_t digest = 0;   // 规范编码的 sha256 前 8 字节（大端）
};

// 从领域会话投影公开切片：只读 canon + 最近 limit 条消息；不碰成员/角色/审计。
SceneSlice public_scene(const domain::Session& s, std::size_t limit, uint64_t seed_seq = 0);
// 回归摘要：访问期间实际看到的行（按 seq 去重、升序）→ 确定性指纹。
uint64_t return_digest(const domain::SessionId& sid, const domain::PrincipalId& visitor,
                       const std::vector<uint64_t>& seen_seqs);

// 进程流事实载荷（visit.granted / visit.returned）。
struct GrantedFact {
    domain::SessionId session{};
    domain::PrincipalId visitor{};
    domain::PrincipalId host{};
    uint64_t fingerprint = 0;
    uint64_t issued_ms = 0;
    uint64_t expires_ms = 0;
    std::uint32_t scene_limit = 0;
};
struct ReturnedFact {
    domain::SessionId session{};
    domain::PrincipalId visitor{};
    uint64_t digest = 0;        // 回归摘要
    uint64_t rows = 0;          // 看到的行数
    uint64_t returned_ms = 0;
};

std::vector<std::byte> encode_granted(const GrantedFact& v);
std::optional<GrantedFact> decode_granted(std::span<const std::byte> payload);
std::vector<std::byte> encode_returned(const ReturnedFact& v);
std::optional<ReturnedFact> decode_returned(std::span<const std::byte> payload);

inline constexpr std::string_view kVisitGranted = "visit.granted";
inline constexpr std::string_view kVisitReturned = "visit.returned";

class VisitRegistry {
public:
    explicit VisitRegistry(std::size_t capacity) : capacity_(capacity == 0 ? 1 : capacity) {}

    // 授予：重复指纹 = 显式拒绝（不静默覆盖别人的令牌）；满容 = visit:table-full。
    Result<void> issue(Grant g);
    // 解析：只返回未过期、且 session 匹配的授予。过期项按调用方时钟判定，不写表。
    std::optional<Grant> resolve(uint64_t fingerprint, const domain::SessionId& session,
                                 uint64_t now_ms) const;
    // 撤销（访客回归/宿主主动吊销）：命中返回 true。
    bool revoke(uint64_t fingerprint);
    // 观测（owner-only 读面）：总授予数、当前活跃、过期未撤销数（惰性计算）。
    struct Status {
        uint64_t issued = 0;
        uint64_t revoked = 0;
        uint64_t capacity = 0;
        uint64_t active = 0;
        uint64_t expired = 0;
    };
    Status status(uint64_t now_ms) const;

private:
    using Table = std::map<uint64_t, Grant>;
    // COW 写侧串行化；读侧原子快照无锁。与 Auth 同族，不新增线程。
    mutable std::mutex write_mu_;
    std::atomic<std::shared_ptr<const Table>> view_{};
    std::atomic<uint64_t> issued_{0};
    std::atomic<uint64_t> revoked_{0};
    std::size_t capacity_ = 0;
};

}   // namespace oly::visit
