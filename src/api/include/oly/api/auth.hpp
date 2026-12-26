// OLY · api —— 鉴权（10 §1/§4.1）：Bearer token → 凭据（主体 + 种类 + 权限域）。
// 凭据表按 SHA-256(token) 摘要定位，内存与持久文件都不保存 Bearer 明文；签发期
// 可选写入持久快照（credential_store），重启后仍可解析同一 token。
//
// 凭据种类（M2 开放 API）：
//   User    —— 人类会话令牌：权限完全由域裁决（成员/角色/所有权），无 scope 限制。
//   Service —— 第三方服务令牌：**scope 限定**，且不能是平台 Owner（签发处拒绝）——
//              运维面的 owner 判定不该被一个可粘贴的令牌绕过。
//   scope 位：read（GET/HEAD）· reply（写会话内容）· admin（平台运维动作，
//   如迁移/恢复）。最小权限 = 只给 read；reply 不隐含 admin。
//
// 凭据生命周期：created_at_ms 仅运维读面；expires_at_ms/revoked_at_ms 由调用方
// 按墙钟判定（Auth 表本身无时钟，避免热路径隐式取时）。过期或撤销通过 active()
// 统一裁决，Server 在鉴权入口拒绝。
//
// E3.4 RCU 家族（docs/04-engineering.md，B9）：token 表属基础设施读模型，读侧是每请求热路径。
//   · 写侧：COW——持写锁复制一份新表、插入后原子发布（签发低频，拷贝成本可忽略）
//   · 读侧：原子快照 + 摘要查找——零锁、无明文比较、可被持久快照整体替换
#pragma once

#include "oly/core/hash.hpp"
#include "oly/core/id.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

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

// Bounded admin listing (`GET /v1/auth/tokens`): keyset by digest ascending.
inline constexpr std::uint32_t default_credential_list_limit = 64;
inline constexpr std::uint32_t max_credential_list_limit = 256;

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
    std::uint64_t created_at_ms = 0;    // Unix epoch 毫秒；0 = 旧内存注册（无签发时间）
    std::optional<std::uint64_t> expires_at_ms;   // 空 = 不过期
    std::optional<std::uint64_t> revoked_at_ms;   // 空 = 未撤销

    bool allows(const std::uint32_t need) const noexcept {
        return kind == TokenKind::User || (scopes & need) == need;
    }
    bool is_service() const noexcept { return kind == TokenKind::Service; }
    bool revoked() const noexcept { return revoked_at_ms.has_value(); }
    bool expired(const std::uint64_t now_ms) const noexcept {
        return expires_at_ms.has_value() && now_ms >= *expires_at_ms;
    }
    bool active(const std::uint64_t now_ms) const noexcept {
        return !revoked() && !expired(now_ms);
    }
};

// 持久化/运维读面记录：digest = SHA-256(token)（64 位小写 hex 渲染），不存明文。
struct CredentialRecord {
    ContentId digest;
    Credential credential;
};

struct CredentialStats {
    std::size_t total = 0;
    std::size_t active = 0;
    std::size_t expired = 0;
    std::size_t revoked = 0;
};

class Auth {
public:
    // 人类令牌（既有形态，行为不变）。
    void register_token(std::string token, PrincipalId principal) {
        Credential c;
        c.principal = principal;
        c.kind = TokenKind::User;
        c.scopes = kScopeAll;
        insert(digest_of(token), std::move(c));
    }

    // 服务令牌：scopes 必须非空（空 = 什么都不允许，签发它没有意义）。
    void register_service_token(std::string token, PrincipalId principal,
                                const std::uint32_t scopes) {
        Credential c;
        c.principal = principal;
        c.kind = TokenKind::Service;
        c.scopes = scopes;
        insert(digest_of(token), std::move(c));
    }

    // 摘要即查表键：不保留 token 明文，也不依赖明文比较。
    static ContentId digest_of(const std::string_view token) {
        const auto bytes = token.empty()
                               ? std::span<const std::byte>{}
                               : std::span<const std::byte>{
                                     reinterpret_cast<const std::byte*>(token.data()),
                                     token.size()};
        return sha256(bytes);
    }

    std::optional<PrincipalId> resolve(const std::string_view token) const {
        const auto c = credential(token);
        return c.has_value() ? std::optional<PrincipalId>{c->principal} : std::nullopt;
    }

    // 凭据（热路径）：原子快照 + 摘要查找，无锁、无明文比较/分配。
    // 返回原始记录（含过期/撤销标记），由调用方用 active(now_ms) 裁决。
    std::optional<Credential> credential(const std::string_view token) const {
        return find_digest(digest_of(token));
    }

    std::optional<Credential> find_digest(const ContentId& digest) const {
        const auto cur = view_.load(std::memory_order_acquire);
        if (cur == nullptr) return std::nullopt;
        const auto it = cur->find(digest);
        return it == cur->end() ? std::nullopt : std::optional<Credential>{it->second};
    }

    // 运维/持久化读面：按摘要升序的完整记录副本（不含 token 明文）。
    std::vector<CredentialRecord> records() const {
        const auto cur = view_.load(std::memory_order_acquire);
        std::vector<CredentialRecord> out;
        if (cur == nullptr) return out;
        out.reserve(cur->size());
        for (const auto& [digest, credential] : *cur) {
            out.push_back(CredentialRecord{digest, credential});
        }
        return out;
    }

    // 以完整记录集合原子替换表（持久快照加载/提交成功后调用）。
    void replace_records(const std::vector<CredentialRecord>& records) {
        std::scoped_lock lk(write_mu_);
        auto next = std::make_shared<Table>();
        for (const auto& record : records) {
            next->insert_or_assign(record.digest, record.credential);
        }
        view_.store(std::move(next), std::memory_order_release);
    }

    CredentialStats stats(const std::uint64_t now_ms) const {
        CredentialStats out;
        const auto cur = view_.load(std::memory_order_acquire);
        if (cur == nullptr) return out;
        out.total = cur->size();
        for (const auto& [digest, credential] : *cur) {
            (void)digest;
            if (credential.revoked()) {
                ++out.revoked;
            } else if (credential.expired(now_ms)) {
                ++out.expired;
            } else {
                ++out.active;
            }
        }
        return out;
    }

    std::size_t size() const noexcept {
        const auto cur = view_.load(std::memory_order_acquire);
        return cur == nullptr ? 0 : cur->size();
    }

private:
    void insert(ContentId digest, Credential c) {
        std::scoped_lock lk(write_mu_);
        auto cur = view_.load(std::memory_order_acquire);
        auto next = cur != nullptr ? std::make_shared<Table>(*cur) : std::make_shared<Table>();
        next->insert_or_assign(digest, std::move(c));
        view_.store(std::move(next), std::memory_order_release);
    }

    using Table = std::map<ContentId, Credential>;
    std::mutex write_mu_;   // 仅签发/替换路径（COW 串行化）
    std::atomic<std::shared_ptr<const Table>> view_{};
};

}   // namespace oly::api
