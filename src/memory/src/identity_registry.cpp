#include "oly/memory/identity_registry.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"

#include <algorithm>
#include <type_traits>
#include <utility>

namespace oly::memory {
namespace {

bool valid_scope(const IdentityScope& scope) {
    return !scope.tenant.is_nil() && !scope.owner.is_nil() && !scope.persona.is_nil() &&
           !scope.session.is_nil();
}

void encode_binding(codec::Encoder& out, const IdentityBinding& binding) {
    out.ulid(binding.scope.tenant.bytes());
    out.ulid(binding.scope.owner.bytes());
    out.ulid(binding.scope.persona.bytes());
    out.ulid(binding.scope.session.bytes());
    out.ulid(binding.memory.bytes());
    out.content(binding.legacy_fingerprint.bytes);
    out.u64(binding.candidate_revision);
}

Result<cell::RequestDigest> registration_digest(const IdentityBinding& binding,
                                               const cell::CommandIdentity& identity) {
    codec::Encoder bytes;
    encode_binding(bytes, binding);
    cell::CanonicalRequest request{memory_identity_schema,
                                   {{"binding", std::move(bytes).take()}}};
    return cell::digest_request(identity.key, request);
}

Result<void> validate_shape(const IdentityBinding& binding, const cell::CommandIdentity& identity) {
    const auto& key = identity.key;
    if (!valid_scope(binding.scope) || binding.memory.is_nil() ||
        binding.legacy_fingerprint.is_nil() || binding.candidate_revision != 1 ||
        key.resource.tenant != binding.scope.tenant || key.resource.stream.is_nil() ||
        key.resource.stream.bytes() != binding.scope.session.bytes() || key.principal.is_nil() ||
        key.command.is_nil() || key.action != memory_identity_action ||
        identity.format != cell::command_identity_version || identity.issuer_generation.value <= 0 ||
        identity.issued_at.value < 0 || identity.admission_until <= identity.issued_at ||
        identity.authentication.is_nil()) {
        return unexpected(err("memory.identity_invalid", "invalid registration scope or identity"));
    }
    return {};
}

Result<void> validate_registration(const IdentityRegistration& fact) {
    auto valid = validate_shape(fact.binding, fact.identity);
    if (!valid) return unexpected(valid.error());
    auto expected = registration_digest(fact.binding, fact.identity);
    if (!expected) return unexpected(expected.error());
    if (fact.digest != *expected) {
        return unexpected(err("memory.identity_conflict", "registration digest does not match binding"));
    }
    return {};
}

bool same_identity(const cell::CommandIdentity& a, const cell::CommandIdentity& b) {
    return a.format == b.format && a.key == b.key && a.issuer_generation == b.issuer_generation &&
           a.issued_at == b.issued_at && a.admission_until == b.admission_until &&
           a.authentication == b.authentication;
}

} // namespace

Result<IdentityRegistration> make_identity_registration(
    const IdentityBinding& binding, const cell::CommandIdentity& identity) {
    auto valid = validate_shape(binding, identity);
    if (!valid) return unexpected(valid.error());
    auto digest = registration_digest(binding, identity);
    if (!digest) return unexpected(digest.error());
    return IdentityRegistration{binding, identity, *digest};
}

Result<std::vector<std::byte>> encode_identity_registration(const IdentityRegistration& fact) {
    auto valid = validate_registration(fact);
    if (!valid) return unexpected(valid.error());
    codec::Encoder out;
    out.u16(memory_identity_schema);
    encode_binding(out, fact.binding);
    const auto& identity = fact.identity;
    out.u32(identity.format);
    out.ulid(identity.key.resource.tenant.bytes());
    out.ulid(identity.key.resource.stream.bytes());
    out.ulid(identity.key.principal.bytes());
    out.ulid(identity.key.command.bytes());
    out.i64(identity.issuer_generation.value);
    out.i64(identity.issued_at.value);
    out.i64(identity.admission_until.value);
    out.content(identity.authentication.bytes);
    out.u32(fact.digest.version);
    out.content(fact.digest.hash.bytes);
    return std::move(out).take();
}

Result<IdentityRegistration> decode_identity_registration(std::span<const std::byte> payload) {
    if (payload.size() > max_memory_identity_payload) {
        return unexpected(err("memory.identity_payload_too_large"));
    }
    codec::Decoder in(payload);
    const auto version = in.u16();
    if (!in.ok()) return unexpected(err("memory.identity_invalid", "truncated schema"));
    if (version != memory_identity_schema) {
        return unexpected(err("memory.identity_schema_unsupported"));
    }
    IdentityRegistration fact;
    fact.binding.scope.tenant = cell::TenantId::from_bytes(in.ulid());
    fact.binding.scope.owner = PrincipalId::from_bytes(in.ulid());
    fact.binding.scope.persona = PrincipalId::from_bytes(in.ulid());
    fact.binding.scope.session = SessionId::from_bytes(in.ulid());
    fact.binding.memory = MemoryId::from_bytes(in.ulid());
    fact.binding.legacy_fingerprint = ContentId::from_bytes(in.content());
    fact.binding.candidate_revision = in.u64();
    auto& identity = fact.identity;
    identity.format = in.u32();
    identity.key.resource.tenant = cell::TenantId::from_bytes(in.ulid());
    identity.key.resource.stream = cell::StreamId::from_bytes(in.ulid());
    identity.key.principal = PrincipalId::from_bytes(in.ulid());
    identity.key.command = CommandId::from_bytes(in.ulid());
    identity.key.action = memory_identity_action;
    identity.issuer_generation = cell::Generation{in.i64()};
    identity.issued_at = cell::UnixMillis{in.i64()};
    identity.admission_until = cell::UnixMillis{in.i64()};
    identity.authentication = ContentId::from_bytes(in.content());
    fact.digest.version = in.u32();
    fact.digest.hash = ContentId::from_bytes(in.content());
    if (!in.ok() || in.remaining() != 0) {
        return unexpected(err("memory.identity_invalid", "truncated or noncanonical registration"));
    }
    auto valid = validate_registration(fact);
    if (!valid) return unexpected(valid.error());
    return fact;
}

Result<events::EventEnvelope> identity_registration_event(const IdentityRegistration& fact) {
    auto payload = encode_identity_registration(fact);
    if (!payload) return unexpected(payload.error());
    events::EventEnvelope event;
    event.stream = {events::StreamKind::Session, fact.binding.scope.session.bytes()};
    event.kind = events::EventKind::Fact;
    event.command = fact.identity.key.command;
    event.actor = fact.identity.key.principal;
    event.type = memory_identity_fact_type;
    event.schema_ver = memory_identity_schema;
    event.payload_bin = std::move(*payload);
    return event;
}

Result<IdentityRegistrationResult> IdentityRegistry::apply(const IdentityRegistration& fact) {
    auto valid = validate_registration(fact);
    if (!valid) return unexpected(valid.error());
    const auto& key = fact.identity.key;
    const CommandKey command{key.resource, key.principal, key.action, key.command};
    if (const auto existing = commands_.find(command); existing != commands_.end()) {
        if (!same_identity(existing->second.identity, fact.identity) ||
            existing->second.digest != fact.digest || existing->second.binding != fact.binding) {
            return unexpected(err("memory.identity_conflict", "command identity or payload changed"));
        }
        return IdentityRegistrationResult{existing->second.binding, true};
    }
    const auto& binding = fact.binding;
    const auto id_key = std::make_pair(binding.scope, binding.memory);
    const auto legacy_key = std::make_pair(binding.scope, binding.legacy_fingerprint);
    const auto by_id = by_id_.find(id_key);
    const auto by_legacy = by_legacy_.find(legacy_key);
    if ((by_id != by_id_.end() && by_id->second != binding) ||
        (by_legacy != by_legacy_.end() && by_legacy->second != binding.memory)) {
        return unexpected(err("memory.identity_binding_conflict", "scope binding is not one-to-one"));
    }
    // Prepare the return value before changing any map; returning it cannot throw.
    Result<IdentityRegistrationResult> result{IdentityRegistrationResult{binding, false}};
    static_assert(std::is_nothrow_move_constructible_v<decltype(result)>);
    static_assert(std::is_nothrow_destructible_v<IdentityRegistration>);
    static_assert(std::is_nothrow_destructible_v<IdentityBinding>);

    // Single writer. Each try_emplace leaves its map unchanged on failure. Keep
    // iterators so rollback neither allocates nor compares keys, and erase only
    // nodes created by this command (an identical binding may already exist).
    const auto installed_command = commands_.try_emplace(command, fact).first;
    auto installed_id = by_id_.end();
    bool inserted_id = false;
    try {
        const auto [position, inserted] = by_id_.try_emplace(id_key, binding);
        installed_id = position;
        inserted_id = inserted;
        // Last potentially throwing step: no legacy rollback is needed after success.
        by_legacy_.try_emplace(legacy_key, binding.memory);
    } catch (...) {
        if (inserted_id) by_id_.erase(installed_id);
        commands_.erase(installed_command);
        throw;
    }
    return result;
}

Result<IdentityRegistrationResult> IdentityRegistry::replay(const events::EventEnvelope& event) {
    if (event.type != memory_identity_fact_type || event.kind != events::EventKind::Fact ||
        event.stream.kind != events::StreamKind::Session || event.seq == 0) {
        return unexpected(err("memory.identity_invalid", "not a committed registration fact"));
    }
    if (event.schema_ver != memory_identity_schema) {
        return unexpected(err("memory.identity_schema_unsupported"));
    }
    auto fact = decode_identity_registration(event.payload_bin);
    if (!fact) return unexpected(fact.error());
    if (event.stream.id != fact->binding.scope.session.bytes() ||
        event.command != fact->identity.key.command || event.actor != fact->identity.key.principal ||
        !event.on_behalf_of.is_nil()) {
        return unexpected(err("memory.identity_invalid", "envelope and registration identity differ"));
    }
    if (chain_hash(event.prev_hash, events::canonical_bytes(event)) != event.hash) {
        return unexpected(err("memory.identity_invalid", "registration event hash mismatch"));
    }
    return apply(*fact);
}

Result<IdentityBinding> IdentityRegistry::resolve(const IdentityScope& scope, MemoryId memory) const {
    if (!valid_scope(scope) || memory.is_nil()) return unexpected(err("memory.identity_invalid"));
    const auto found = by_id_.find({scope, memory});
    if (found == by_id_.end()) return unexpected(err("memory.identity_unknown"));
    return found->second;
}

Result<IdentityBinding> IdentityRegistry::resolve_legacy(const IdentityScope& scope,
                                                       ContentId fingerprint) const {
    if (!valid_scope(scope) || fingerprint.is_nil()) return unexpected(err("memory.identity_invalid"));
    const auto found = by_legacy_.find({scope, fingerprint});
    if (found == by_legacy_.end()) return unexpected(err("memory.identity_unknown"));
    return resolve(scope, found->second);
}

Result<IdentityBinding> IdentityRegistry::resolve_legacy_id(const IdentityScope& scope,
                                                          MemoryId legacy_id) const {
    if (!valid_scope(scope) || legacy_id.is_nil()) return unexpected(err("memory.identity_invalid"));
    const IdentityBinding* match = nullptr;
    // Ordered full-scope range; never matches another owner/persona/session by a prefix hash.
    for (auto it = by_legacy_.lower_bound({scope, ContentId{}});
         it != by_legacy_.end() && it->first.first == scope; ++it) {
        const auto& fingerprint = it->first.second.bytes;
        if (!std::equal(legacy_id.bytes().begin(), legacy_id.bytes().end(), fingerprint.begin())) continue;
        if (match != nullptr) return unexpected(err("memory.identity_ambiguous"));
        match = &by_id_.at({scope, it->second});
    }
    if (match == nullptr) return unexpected(err("memory.identity_unknown"));
    return *match;
}

} // namespace oly::memory
