// OLY · api —— 鉴权（10 §1/§4.1）：Bearer token → 凭据（主体 + 种类 + 权限域）。
// M0 形态 = 静态 token 表（进程内注册；服务端引导期签发）。OAuth/真实 IdP
// 尚未实现；当前外部接入依赖服务令牌 + scope + GCRA 限流 + 审计。
//
// 凭据种类（M2 开放 API）：
//   User    —— 人类会话令牌：权限完全由域裁决（成员/角色/所有权），无 scope 限制。
//   Service —— 第三方服务令牌：**scope 限定**，且不能是平台 Owner（签发处拒绝）——
//              运维面的 owner 判定不该被一个可粘贴的令牌绕过。
//   scope 位：read（GET/HEAD）· reply（写会话内容）· admin（平台运维动作，
//   如迁移/恢复）。最小权限 = 只给 read；reply 不隐含 admin。
//
// E3.4 RCU 家族（docs/04-engineering.md，B9）：token 表属基础设施读模型，读侧是每请求热路径。
//   · 写侧：COW——持写锁复制一份新表、插入后原子发布（签发低频，拷贝成本可忽略）
//   · 读侧：原子快照 + 透明比较查找——零锁、零临时字符串分配
#pragma once

#include "oly/core/id.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace oly::api {

// "Authorization: Bearer <token>" 提取
inline std::optional<std::string_view> bearer_of(const std::string_view header) {
    constexpr std::string_view kScheme = "Bearer ";
    if (header.size() <= kScheme.size() || !header.starts_with(kScheme)) {
        return std::nullopt;
    }
    return header.substr(kScheme.size());
}

enum class TokenKind : std::uint8_t { User, Service };

// scope 位（服务令牌）。User 令牌不受限（等价于全部位置 1）。
inline constexpr std::uint32_t kScopeRead = 1u << 0;    // GET/HEAD 只读面
inline constexpr std::uint32_t kScopeReply = 1u << 1;   // 写会话内容（消息/成员/卡片/命令）
inline constexpr std::uint32_t kScopeAdmin = 1u << 2;   // 平台运维（迁移/恢复等）
inline constexpr std::uint32_t kScopeAll = kScopeRead | kScopeReply | kScopeAdmin;

// scope 名称 ↔ 位（部署/签发两侧共用同一张表；未知名称一律拒绝，不静默忽略）
inline std::optional<std::uint32_t> scope_from_name(const std::string_view name) {
    if (name == "read") return kScopeRead;
    if (name == "reply") return kScopeReply;
    if (name == "admin") return kScopeAdmin;
    return std::nullopt;
}
inline std::string scope_list_text(const std::uint32_t scopes) {
    std::string out;
    const auto add = [&](const std::string_view s) {
        if (!out.empty()) out.push_back(',');
        out += s;
    };
    if ((scopes & kScopeRead) != 0) add("read");
    if ((scopes & kScopeReply) != 0) add("reply");
    if ((scopes & kScopeAdmin) != 0) add("admin");
    return out;
}

struct Credential {
    PrincipalId principal;
    TokenKind kind = TokenKind::User;
    std::uint32_t scopes = kScopeAll;   // 仅 Service 有意义；User 恒全部

    bool allows(const std::uint32_t need) const noexcept {
        return kind == TokenKind::User || (scopes & need) == need;
    }
    bool is_service() const noexcept { return kind == TokenKind::Service; }
};

class Auth {
public:
    // 人类令牌（既有形态，行为不变）。
    void register_token(std::string token, PrincipalId principal) {
        insert(std::move(token), Credential{principal, TokenKind::User, kScopeAll});
    }

    // 服务令牌：scopes 必须非空（空 = 什么都不允许，签发它没有意义）。
    void register_service_token(std::string token, PrincipalId principal,
                                const std::uint32_t scopes) {
        insert(std::move(token), Credential{principal, TokenKind::Service, scopes});
    }

    std::optional<PrincipalId> resolve(std::string_view token) const {
        const auto c = credential(token);
        return c.has_value() ? std::optional<PrincipalId>{c->principal} : std::nullopt;
    }

    // 凭据（热路径）：原子快照 + 透明比较，无锁无分配。
    std::optional<Credential> credential(std::string_view token) const {
        const auto cur = view_.load(std::memory_order_acquire);
        if (cur == nullptr) return std::nullopt;
        const auto it = cur->find(token);
        return it == cur->end() ? std::nullopt : std::optional<Credential>{it->second};
    }

private:
    void insert(std::string token, Credential c) {
        const std::scoped_lock lk(write_mu_);
        auto cur = view_.load(std::memory_order_acquire);
        auto next = cur != nullptr ? std::make_shared<Table>(*cur) : std::make_shared<Table>();
        next->insert_or_assign(std::move(token), c);
        view_.store(std::move(next), std::memory_order_release);
    }

    // std::map + std::less<>：异构查找（避免每请求构造临时 std::string）
    using Table = std::map<std::string, Credential, std::less<>>;
    std::mutex write_mu_;   // 仅签发路径（COW 串行化）
    std::atomic<std::shared_ptr<const Table>> view_{};
};

}   // namespace oly::api
