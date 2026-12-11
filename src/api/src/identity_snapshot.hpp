#pragma once

// Identity-domain checkpoint payload for the shared session journal. The checkpoint is
// written as one durable record on the Identity stream after each identity apply and
// loaded before CLI/bootstrap assembly. Session messages and heads stay in their own
// session streams; this payload only restores principals, persona cards and session ACL.
// v1/v2 already persist full ULIDs, never registry bucket keys. Changing the in-memory
// registry to PrincipalId/SessionId keys therefore preserves this wire format verbatim.
#include "oly/codec/codec.hpp"
#include "oly/core/result.hpp"
#include "oly/domain/domain.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace oly::api::detail {

inline std::vector<std::byte> encode_identity_state(const domain::DomainRegistry& reg) {
    codec::Encoder e;
    e.u32(2);   // format version
    const auto& principals = reg.all_principals();
    e.u32(static_cast<uint32_t>(principals.size()));
    for (const auto& [key, p] : principals) {
        (void)key;
        e.ulid(p.id.bytes());
        e.u8(static_cast<uint8_t>(p.kind));
        e.ulid(p.owner.bytes());
        e.u8(static_cast<uint8_t>(p.visibility));
        e.u32(static_cast<uint32_t>(p.shared_with.size()));
        for (const auto& who : p.shared_with) e.ulid(who.bytes());
    }
    const auto& personas = reg.all_personas();
    e.u32(static_cast<uint32_t>(personas.size()));
    for (const auto& [key, p] : personas) {
        (void)key;
        e.ulid(p.id.bytes());
        e.ulid(p.owner.bytes());
        e.u32(static_cast<uint32_t>(p.versions.size()));
        for (const auto& v : p.versions) {
            e.u64(v.seq);
            e.content(v.content.bytes);
        }
        e.u32(static_cast<uint32_t>(p.bodies.size()));
        for (const auto& b : p.bodies) {
            e.text(b.name);
            e.text(b.core_anchor);
            e.text(b.description);
        }
    }
    // Sessions are not part of the identity checkpoint: their genesis is the durable
    // authority and startup discovery rebuilds them. Only canon_lock is carried here
    // because genesis predates that field; a missing stream ignores the flag.
    e.u32(0);
    const auto& sessions = reg.all_sessions();
    e.u32(static_cast<uint32_t>(sessions.size()));
    for (const auto& [key, s] : sessions) {
        (void)key;
        e.ulid(s.id.bytes());
        e.u8(s.canon_lock ? 1 : 0);
    }
    return std::move(e).take();
}

inline Result<void> restore_identity_state(
    domain::DomainRegistry& reg, const std::span<const std::byte> payload,
    std::vector<std::pair<domain::SessionId, bool>>* canon_locks = nullptr) {
    codec::Decoder d(payload);
    const auto version = d.u32();
    if (version != 1 && version != 2) {
        return unexpected(err("identity:checkpoint", "unsupported checkpoint format"));
    }
    constexpr uint32_t kMaxRecords = 1'000'000;
    const auto principals = d.u32();
    if (principals > kMaxRecords) return unexpected(err("identity:checkpoint", "principal count"));
    for (uint32_t i = 0; i < principals && d.ok(); ++i) {
        domain::Principal p;
        p.id = domain::PrincipalId::from_bytes(d.ulid());
        p.kind = static_cast<domain::PrincipalKind>(d.u8());
        p.owner = domain::PrincipalId::from_bytes(d.ulid());
        p.visibility = static_cast<domain::Visibility>(d.u8());
        const auto shared = d.u32();
        if (shared > kMaxRecords) break;
        p.shared_with.reserve(shared);
        for (uint32_t j = 0; j < shared && d.ok(); ++j) {
            p.shared_with.push_back(domain::PrincipalId::from_bytes(d.ulid()));
        }
        if (!d.ok() || (p.kind != domain::PrincipalKind::User &&
                        p.kind != domain::PrincipalKind::Persona) ||
            p.visibility < domain::Visibility::Private ||
            p.visibility > domain::Visibility::Shared) {
            return unexpected(err("identity:checkpoint", "invalid principal record"));
        }
        if (auto added = reg.add_principal(std::move(p)); !added) return unexpected(added.error());
    }
    const auto personas = d.u32();
    if (personas > kMaxRecords) return unexpected(err("identity:checkpoint", "persona count"));
    for (uint32_t i = 0; i < personas && d.ok(); ++i) {
        const auto id = domain::PrincipalId::from_bytes(d.ulid());
        const auto owner = domain::PrincipalId::from_bytes(d.ulid());
        const auto versions = d.u32();
        if (versions > kMaxRecords) break;
        std::vector<domain::CardRef> refs;
        refs.reserve(versions);
        for (uint32_t j = 0; j < versions && d.ok(); ++j) {
            domain::CardRef ref;
            ref.seq = d.u64();
            ref.content = ContentId::from_bytes(d.content());
            refs.push_back(ref);
        }
        const auto bodies = d.u32();
        if (bodies > kMaxRecords || bodies != versions) {
            return unexpected(err("identity:checkpoint", "persona card count mismatch"));
        }
        std::vector<domain::CardBody> cards;
        cards.reserve(bodies);
        for (uint32_t j = 0; j < bodies && d.ok(); ++j) {
            domain::CardBody body;
            body.name = d.text();
            body.core_anchor = d.text();
            body.description = d.text();
            cards.push_back(std::move(body));
        }
        if (!d.ok() || cards.empty()) {
            return unexpected(err("identity:checkpoint", "invalid persona record"));
        }
        if (auto added = reg.add_persona(id, owner, cards.front()); !added) {
            return unexpected(added.error());
        }
        for (std::size_t j = 1; j < cards.size(); ++j) {
            if (auto published = reg.publish_card(id, std::move(cards[j])); !published) {
                return unexpected(published.error());
            }
        }
    }
    const auto sessions = d.u32();
    if (sessions > kMaxRecords) return unexpected(err("identity:checkpoint", "session count"));
    for (uint32_t i = 0; i < sessions && d.ok(); ++i) {
        domain::Session s;
        s.id = domain::SessionId::from_bytes(d.ulid());
        s.owner = domain::PrincipalId::from_bytes(d.ulid());
        s.canon = d.text();
        s.canon_lock = d.u8() != 0;
        const auto members = d.u32();
        if (members > kMaxRecords) break;
        s.members.reserve(members);
        for (uint32_t j = 0; j < members && d.ok(); ++j) {
            domain::Member m;
            m.principal = domain::PrincipalId::from_bytes(d.ulid());
            m.role = static_cast<domain::SessionRole>(d.u8());
            m.read_seq = d.u64();
            if (m.role < domain::SessionRole::Owner || m.role > domain::SessionRole::Member) {
                return unexpected(err("identity:checkpoint", "invalid session role"));
            }
            s.members.push_back(m);
        }
        if (!d.ok() || s.members.size() < 2) {
            return unexpected(err("identity:checkpoint", "invalid session record"));
        }
        if (auto added = reg.create_session(std::move(s)); !added) return unexpected(added.error());
    }
    if (version >= 2) {
        const auto locks = d.u32();
        if (locks > kMaxRecords) {
            return unexpected(err("identity:checkpoint", "canon lock count"));
        }
        if (canon_locks != nullptr) canon_locks->reserve(locks);
        for (uint32_t i = 0; i < locks && d.ok(); ++i) {
            const auto id = domain::SessionId::from_bytes(d.ulid());
            const bool lock = d.u8() != 0;
            if (canon_locks != nullptr) canon_locks->emplace_back(id, lock);
        }
    }
    if (!d.ok() || d.remaining() != 0) {
        return unexpected(err("identity:checkpoint", "checkpoint framing mismatch"));
    }
    return {};
}

}   // namespace oly::api::detail
