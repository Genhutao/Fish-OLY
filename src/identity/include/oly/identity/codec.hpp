// OLY · identity —— 身份 mutation 的持久编码（共享日志 Identity 流）。
//
// 为什么需要逐条 mutation 事件：全量检查点每次都要复制/编码整张身份表。
// 顺序创建 N 个会话时，N 份检查点 = O(N²) 字节与 CPU。这里把每条变更编码成
// 紧凑事件，检查点只做周期性压缩；重启时“最近检查点 + 其后事件”即可复原。
//
// 兼容纪律：op 数值是持久格式的一部分，只能追加，不能重排 variant。
#pragma once

#include "oly/codec/codec.hpp"
#include "oly/core/result.hpp"
#include "oly/domain/domain.hpp"
#include "oly/identity/shard.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace oly::identity {
namespace detail {

enum class MutationOp : std::uint8_t {
    AddPrincipal = 0,
    AddPersona = 1,
    PublishCard = 2,
    CreateSession = 3,
    AddMember = 4,
    SetRole = 5,
    ForkSession = 6,
    DiscardBranch = 7,
    RecordIdempotency = 8,
};

inline void encode_principal(codec::Encoder& e, const domain::Principal& p) {
    e.ulid(p.id.bytes());
    e.u8(static_cast<std::uint8_t>(p.kind));
    e.ulid(p.owner.bytes());
    e.u8(static_cast<std::uint8_t>(p.visibility));
    e.u32(static_cast<std::uint32_t>(p.shared_with.size()));
    for (const auto& who : p.shared_with) e.ulid(who.bytes());
}

inline domain::Principal decode_principal(codec::Decoder& d) {
    domain::Principal p;
    p.id = domain::PrincipalId::from_bytes(d.ulid());
    p.kind = static_cast<domain::PrincipalKind>(d.u8());
    p.owner = domain::PrincipalId::from_bytes(d.ulid());
    p.visibility = static_cast<domain::Visibility>(d.u8());
    const auto shared = d.u32();
    if (shared > 1'000'000) return {};
    p.shared_with.reserve(shared);
    for (std::uint32_t i = 0; i < shared && d.ok(); ++i) {
        p.shared_with.push_back(domain::PrincipalId::from_bytes(d.ulid()));
    }
    return p;
}

inline void encode_card(codec::Encoder& e, const domain::CardBody& body) {
    e.text(body.name);
    e.text(body.core_anchor);
    e.text(body.description);
}

inline domain::CardBody decode_card(codec::Decoder& d) {
    domain::CardBody body;
    body.name = d.text();
    body.core_anchor = d.text();
    body.description = d.text();
    return body;
}

inline void encode_session(codec::Encoder& e, const domain::Session& s) {
    e.ulid(s.id.bytes());
    e.ulid(s.owner.bytes());
    e.text(s.canon);
    e.u8(s.canon_lock ? 1 : 0);
    e.u32(static_cast<std::uint32_t>(s.members.size()));
    for (const auto& m : s.members) {
        e.ulid(m.principal.bytes());
        e.u8(static_cast<std::uint8_t>(m.role));
        e.u64(m.read_seq);
    }
}

inline domain::Session decode_session(codec::Decoder& d) {
    domain::Session s;
    s.id = domain::SessionId::from_bytes(d.ulid());
    s.owner = domain::PrincipalId::from_bytes(d.ulid());
    s.canon = d.text();
    s.canon_lock = d.u8() != 0;
    const auto members = d.u32();
    if (members > 1'000'000) return {};
    s.members.reserve(members);
    for (std::uint32_t i = 0; i < members && d.ok(); ++i) {
        domain::Member m;
        m.principal = domain::PrincipalId::from_bytes(d.ulid());
        m.role = static_cast<domain::SessionRole>(d.u8());
        m.read_seq = d.u64();
        s.members.push_back(m);
    }
    return s;
}

inline void note_lock(std::vector<std::pair<domain::SessionId, bool>>* locks,
                      const domain::Session& s) {
    if (locks != nullptr) locks->emplace_back(s.id, s.canon_lock);
}

}   // namespace detail

// 一条 mutation → 持久载荷。失败只可能是编码器内部约定被破坏（不会返回空）。
inline std::vector<std::byte> encode_mutation(const Mutation& m) {
    using namespace detail;
    codec::Encoder e;
    std::visit(
        [&](const auto& c) {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, AddPrincipalCmd>) {
                e.u8(static_cast<std::uint8_t>(MutationOp::AddPrincipal));
                encode_principal(e, c.principal);
            } else if constexpr (std::is_same_v<T, AddPersonaCmd>) {
                e.u8(static_cast<std::uint8_t>(MutationOp::AddPersona));
                e.ulid(c.id.bytes());
                e.ulid(c.owner.bytes());
                encode_card(e, c.body);
            } else if constexpr (std::is_same_v<T, PublishCardCmd>) {
                e.u8(static_cast<std::uint8_t>(MutationOp::PublishCard));
                e.ulid(c.persona.bytes());
                encode_card(e, c.body);
            } else if constexpr (std::is_same_v<T, CreateSessionCmd>) {
                e.u8(static_cast<std::uint8_t>(MutationOp::CreateSession));
                encode_session(e, c.session);
            } else if constexpr (std::is_same_v<T, AddMemberCmd>) {
                e.u8(static_cast<std::uint8_t>(MutationOp::AddMember));
                e.ulid(c.session.bytes());
                e.ulid(c.who.bytes());
                e.u8(static_cast<std::uint8_t>(c.role));
            } else if constexpr (std::is_same_v<T, SetRoleCmd>) {
                e.u8(static_cast<std::uint8_t>(MutationOp::SetRole));
                e.ulid(c.session.bytes());
                e.ulid(c.who.bytes());
                e.u8(static_cast<std::uint8_t>(c.role));
            } else if constexpr (std::is_same_v<T, ForkSessionCmd>) {
                e.u8(static_cast<std::uint8_t>(MutationOp::ForkSession));
                e.ulid(c.parent.bytes());
                e.u64(c.offset_seq);
                encode_session(e, c.session);
                e.u8(c.sandbox ? 1 : 0);
            } else if constexpr (std::is_same_v<T, DiscardBranchCmd>) {
                e.u8(static_cast<std::uint8_t>(MutationOp::DiscardBranch));
                e.ulid(c.branch.bytes());
            } else if constexpr (std::is_same_v<T, RecordIdempotencyCmd>) {
                e.u8(static_cast<std::uint8_t>(MutationOp::RecordIdempotency));
                e.text(c.key);
                e.ulid(c.command.bytes());
                e.u64(c.epoch_ms);
            }
        },
        m);
    return std::move(e).take();
}

// 启动恢复：把一条 mutation 事件应用到权威注册表。只做语义等价的直接写入
// （调用发生在身份冻结之前）。重复项按幂等跳过；会话相关事件在会话尚未
// 发现时跳过（与既有检查点口径一致：会话由 genesis 发现，不在这里造流）。
inline Result<void> apply_mutation(
    domain::DomainRegistry& reg, const std::span<const std::byte> payload,
    std::vector<std::pair<domain::SessionId, bool>>* canon_locks = nullptr) {
    using namespace detail;
    codec::Decoder d(payload);
    const auto op = static_cast<MutationOp>(d.u8());
    if (!d.ok()) return unexpected(err("identity:mutation", "truncated mutation header"));
    switch (op) {
        case MutationOp::AddPrincipal: {
            auto p = decode_principal(d);
            if (!d.ok()) break;
            if (reg.principal(p.id) == nullptr) {
                if (auto r = reg.add_principal(std::move(p)); !r) return unexpected(r.error());
            }
            break;
        }
        case MutationOp::AddPersona: {
            const auto id = domain::PrincipalId::from_bytes(d.ulid());
            const auto owner = domain::PrincipalId::from_bytes(d.ulid());
            auto body = decode_card(d);
            if (!d.ok()) break;
            if (reg.persona(id) == nullptr) {
                if (auto r = reg.add_persona(id, owner, std::move(body)); !r) {
                    return unexpected(r.error());
                }
            }
            break;
        }
        case MutationOp::PublishCard: {
            const auto persona = domain::PrincipalId::from_bytes(d.ulid());
            auto body = decode_card(d);
            if (!d.ok()) break;
            if (reg.persona(persona) != nullptr) {
                if (auto r = reg.publish_card(persona, std::move(body)); !r) {
                    return unexpected(r.error());
                }
            }
            break;
        }
        case MutationOp::CreateSession: {
            auto s = decode_session(d);
            if (!d.ok()) break;
            note_lock(canon_locks, s);
            if (reg.session(s.id) == nullptr) {
                if (auto r = reg.create_session(std::move(s)); !r) return unexpected(r.error());
            }
            break;
        }
        case MutationOp::AddMember:
        case MutationOp::SetRole: {
            const auto sid = domain::SessionId::from_bytes(d.ulid());
            const auto who = domain::PrincipalId::from_bytes(d.ulid());
            const auto role = static_cast<domain::SessionRole>(d.u8());
            if (!d.ok()) break;
            // 会话尚未发现：不在这里造流，也不把成员变更算作已恢复
            // （既有检查点同样不携带创建后的成员变更）。
            if (reg.session(sid) == nullptr) break;
            const auto r = op == MutationOp::AddMember ? reg.add_member(sid, who, role)
                                                      : reg.set_role(sid, who, role);
            // 重复成员/已设置的角色是重放中的正常幂等情形。
            if (!r && r.error().code != "domain:exists" && r.error().code != "domain:not-found") {
                return unexpected(r.error());
            }
            break;
        }
        case MutationOp::ForkSession: {
            (void)domain::SessionId::from_bytes(d.ulid());   // parent：谱系不在此恢复
            (void)d.u64();                                   // offset_seq
            auto s = decode_session(d);
            const bool sandbox = d.u8() != 0;
            (void)sandbox;
            if (!d.ok()) break;
            note_lock(canon_locks, s);
            if (reg.session(s.id) == nullptr) {
                if (auto r = reg.create_session(std::move(s)); !r) return unexpected(r.error());
            }
            break;
        }
        case MutationOp::DiscardBranch: {
            (void)domain::SessionId::from_bytes(d.ulid());
            break;
        }
        case MutationOp::RecordIdempotency: {
            (void)d.text();
            (void)d.ulid();
            (void)d.u64();
            break;
        }
        default:
            return unexpected(err("identity:mutation", "unknown mutation op"));
    }
    if (!d.ok() || d.remaining() != 0) {
        return unexpected(err("identity:mutation", "mutation framing mismatch"));
    }
    return {};
}

// P1-7: decode a persisted legacy-idempotency fact. Returns nullopt for every other
// mutation, and for a malformed record (the caller keeps replaying domain mutations).
struct IdempotencyRecord {
    std::string key;
    CommandId command;
    uint64_t epoch_ms = 0;
};

inline std::optional<IdempotencyRecord> decode_idempotency(
    const std::span<const std::byte> payload) {
    codec::Decoder d(payload);
    const auto op = static_cast<detail::MutationOp>(d.u8());
    if (!d.ok() || op != detail::MutationOp::RecordIdempotency) return std::nullopt;
    IdempotencyRecord out;
    out.key = d.text();
    out.command = CommandId::from_bytes(d.ulid());
    out.epoch_ms = d.u64();
    if (!d.ok() || d.remaining() != 0 || out.key.empty()) return std::nullopt;
    return out;
}

}   // namespace oly::identity
