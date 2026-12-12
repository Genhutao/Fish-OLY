#include "oly/memory/versioned_review.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"

#include <bit>
#include <cmath>
#include <limits>
#include <type_traits>
#include <utility>

namespace oly::memory {
namespace {

void encode_request(codec::Encoder& out, const VersionedReviewRequest& request) {
    out.ulid(request.scope.tenant.bytes());
    out.ulid(request.scope.owner.bytes());
    out.ulid(request.scope.persona.bytes());
    out.ulid(request.scope.session.bytes());
    out.ulid(request.memory.bytes());
    out.u64(request.candidate_revision);
    out.u64(request.expected_overlay_revision);
    out.u8(static_cast<std::uint8_t>(request.op));
    out.text(request.content);
    out.u64(std::bit_cast<std::uint64_t>(request.importance));
}

Result<void> validate_shape(const VersionedReviewRequest& request,
                            const cell::CommandIdentity& identity) {
    const auto& scope = request.scope;
    const auto& key = identity.key;
    if (scope.tenant.is_nil() || scope.owner.is_nil() || scope.persona.is_nil() ||
        scope.session.is_nil() || request.memory.is_nil() || request.candidate_revision == 0 ||
        key.resource.tenant != scope.tenant || key.resource.stream.bytes() != scope.session.bytes() ||
        key.principal.is_nil() || key.command.is_nil() || key.action != versioned_review_action ||
        identity.format != cell::command_identity_version || identity.issuer_generation.value <= 0 ||
        identity.issued_at.value < 0 || identity.admission_until <= identity.issued_at ||
        identity.authentication.is_nil()) {
        return unexpected(err("memory.review_invalid", "invalid scope or command identity"));
    }
    if (request.content.size() > max_versioned_review_text) {
        return unexpected(err("memory.review_payload_too_large"));
    }
    if (request.expected_overlay_revision >=
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("memory.review_revision_exhausted"));
    }
    if (!std::isfinite(request.importance) || request.importance < 0 || request.importance > 1 ||
        (request.importance == 0 && std::signbit(request.importance))) {
        return unexpected(err("memory.review_invalid", "invalid pin importance"));
    }
    switch (request.op) {
        case ReviewOp::Edit:
            if (request.content.empty() || request.importance != 0) {
                return unexpected(err("memory.review_invalid", "Edit requires only nonempty content"));
            }
            break;
        case ReviewOp::Delete:
        case ReviewOp::Restore:
        case ReviewOp::PinImportance:
            if (!request.content.empty() ||
                (request.op != ReviewOp::PinImportance && request.importance != 0)) {
                return unexpected(err("memory.review_invalid", "unexpected operation fields"));
            }
            break;
        default:
            return unexpected(err("memory.review_invalid", "unsupported review operation"));
    }
    return {};
}

Result<cell::RequestDigest> review_digest(const VersionedReviewRequest& request,
                                         const cell::CommandIdentity& identity) {
    codec::Encoder out;
    encode_request(out, request);
    return cell::digest_request(identity.key,
        cell::CanonicalRequest{versioned_review_schema, {{"review", std::move(out).take()}}});
}

Result<void> validate_fact(const VersionedReviewFact& fact) {
    auto shape = validate_shape(fact.request, fact.identity);
    if (!shape) return unexpected(shape.error());
    auto digest = review_digest(fact.request, fact.identity);
    if (!digest) return unexpected(digest.error());
    if (fact.digest != *digest) return unexpected(err("memory.review_identity_conflict"));
    return {};
}

bool same_identity(const cell::CommandIdentity& a, const cell::CommandIdentity& b) {
    return a.format == b.format && a.key == b.key && a.issuer_generation == b.issuer_generation &&
           a.issued_at == b.issued_at && a.admission_until == b.admission_until &&
           a.authentication == b.authentication;
}

Result<IdentityBinding> resolve_target(const IdentityRegistry& identities,
                                      const VersionedReviewRequest& request) {
    auto binding = identities.resolve(request.scope, request.memory);
    if (!binding) return unexpected(binding.error());
    if (binding->candidate_revision != request.candidate_revision) {
        return unexpected(err("memory.review_candidate_conflict"));
    }
    return *binding;
}

Review legacy_review(const VersionedReviewFact& fact) {
    Review review;
    review.by = fact.identity.key.principal;
    review.op = fact.request.op;
    review.content = fact.request.content;
    review.importance = fact.request.importance;
    return review;
}

// The four existing Review operations, preserving orthogonal Overlay fields. No new
// lifecycle states: Delete/Restore retain content/pin; Pin never clears deleted.
void fold(Overlay& overlay, const Review& review) {
    switch (review.op) {
        case ReviewOp::Edit:
            overlay.content = review.content;
            overlay.deleted = false;
            break;
        case ReviewOp::Delete: overlay.deleted = true; break;
        case ReviewOp::Restore: overlay.deleted = false; break;
        case ReviewOp::PinImportance: overlay.importance = review.importance; break;
        default: break; // Unsupported operations were rejected before folding.
    }
    overlay.last_op = review.op;
}

} // namespace

Result<VersionedReviewFact> make_versioned_review(
    const VersionedReviewRequest& request, const cell::CommandIdentity& identity) {
    auto shape = validate_shape(request, identity);
    if (!shape) return unexpected(shape.error());
    auto digest = review_digest(request, identity);
    if (!digest) return unexpected(digest.error());
    return VersionedReviewFact{request, identity, *digest};
}

Result<std::vector<std::byte>> encode_versioned_review(const VersionedReviewFact& fact) {
    auto valid = validate_fact(fact);
    if (!valid) return unexpected(valid.error());
    codec::Encoder out;
    out.u16(versioned_review_schema);
    encode_request(out, fact.request);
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

Result<VersionedReviewFact> decode_versioned_review(std::span<const std::byte> payload) {
    if (payload.size() > max_versioned_review_payload) {
        return unexpected(err("memory.review_payload_too_large"));
    }
    codec::Decoder in(payload);
    const auto version = in.u16();
    if (!in.ok()) return unexpected(err("memory.review_invalid", "truncated schema"));
    if (version != versioned_review_schema) return unexpected(err("memory.review_schema_unsupported"));
    VersionedReviewFact fact;
    auto& request = fact.request;
    request.scope.tenant = cell::TenantId::from_bytes(in.ulid());
    request.scope.owner = PrincipalId::from_bytes(in.ulid());
    request.scope.persona = PrincipalId::from_bytes(in.ulid());
    request.scope.session = SessionId::from_bytes(in.ulid());
    request.memory = MemoryId::from_bytes(in.ulid());
    request.candidate_revision = in.u64();
    request.expected_overlay_revision = in.u64();
    request.op = static_cast<ReviewOp>(in.u8());
    // Check the encoded length BEFORE allocating/copying the string, including a hostile
    // u32 prefix in an otherwise bounded frame. Exact exhaustion is checked below.
    const auto length = in.u32();
    if (!in.ok()) return unexpected(err("memory.review_invalid", "truncated review"));
    if (length > max_versioned_review_text) return unexpected(err("memory.review_payload_too_large"));
    const auto content = in.raw(length);
    if (!in.ok()) return unexpected(err("memory.review_invalid", "truncated content"));
    if (!content.empty()) request.content.assign(reinterpret_cast<const char*>(content.data()), content.size());
    request.importance = std::bit_cast<double>(in.u64());
    auto& identity = fact.identity;
    identity.format = in.u32();
    identity.key.resource.tenant = cell::TenantId::from_bytes(in.ulid());
    identity.key.resource.stream = cell::StreamId::from_bytes(in.ulid());
    identity.key.principal = PrincipalId::from_bytes(in.ulid());
    identity.key.command = CommandId::from_bytes(in.ulid());
    identity.key.action = versioned_review_action;
    identity.issuer_generation = cell::Generation{in.i64()};
    identity.issued_at = cell::UnixMillis{in.i64()};
    identity.admission_until = cell::UnixMillis{in.i64()};
    identity.authentication = ContentId::from_bytes(in.content());
    fact.digest.version = in.u32();
    fact.digest.hash = ContentId::from_bytes(in.content());
    if (!in.ok() || in.remaining() != 0) {
        return unexpected(err("memory.review_invalid", "truncated or trailing payload"));
    }
    auto valid = validate_fact(fact);
    if (!valid) return unexpected(valid.error());
    return fact;
}

Result<events::EventEnvelope> versioned_review_event(const VersionedReviewFact& fact) {
    auto payload = encode_versioned_review(fact);
    if (!payload) return unexpected(payload.error());
    events::EventEnvelope event;
    event.stream = {events::StreamKind::Session, fact.request.scope.session.bytes()};
    event.kind = events::EventKind::Fact;
    event.command = fact.identity.key.command;
    event.actor = fact.identity.key.principal;
    event.type = versioned_review_fact_type;
    event.schema_ver = versioned_review_schema;
    event.payload_bin = std::move(*payload);
    return event;
}

Result<std::pair<ContentId, Review>> export_legacy_review(
    const IdentityRegistry& identities, const VersionedReviewFact& fact) {
    auto valid = validate_fact(fact);
    if (!valid) return unexpected(valid.error());
    auto binding = resolve_target(identities, fact.request);
    if (!binding) return unexpected(binding.error());
    return std::make_pair(binding->legacy_fingerprint, legacy_review(fact));
}

Result<VersionedReviewResult> VersionedReviewStore::apply(const IdentityRegistry& identities,
                                                        const VersionedReviewFact& fact) {
    auto valid = validate_fact(fact);
    if (!valid) return unexpected(valid.error());
    const auto& identity = fact.identity;
    const CommandKey command{identity.key.resource, identity.key.principal,
                             identity.key.action, identity.key.command};
    const auto previous = commands_.find(command);
    if (previous != commands_.end()) {
        if (!same_identity(previous->second.fact.identity, identity) ||
            previous->second.fact.digest != fact.digest) {
            return unexpected(err("memory.review_identity_conflict"));
        }
        auto binding = resolve_target(identities, fact.request);
        if (!binding) return unexpected(binding.error());
        if (*binding != previous->second.result.binding) {
            return unexpected(err("memory.review_candidate_conflict"));
        }
        return VersionedReviewResult{previous->second.result, true};
    }
    auto current = get(identities, fact.request.scope, fact.request.memory);
    if (!current) return unexpected(current.error());
    if (current->binding.candidate_revision != fact.request.candidate_revision) {
        return unexpected(err("memory.review_candidate_conflict"));
    }
    if (current->overlay_revision != fact.request.expected_overlay_revision) {
        return unexpected(err("memory.review_overlay_conflict"));
    }
    ++current->overlay_revision;
    fold(current->overlay, legacy_review(fact));
    Result<VersionedReviewResult> result{VersionedReviewResult{*current, false}};
    static_assert(std::is_nothrow_move_constructible_v<decltype(result)>);
    const auto applied = commands_.emplace(command, Applied{fact, *current}).first;
    // Allocation must not leave a revision without its original command result.
    // Existing state replacement cannot throw; a failed new node rolls back deduplication.
    static_assert(std::is_nothrow_move_assignable_v<VersionedReviewState>);
    try {
        const auto [state, inserted] = states_.try_emplace(
            std::make_pair(fact.request.scope, fact.request.memory), std::move(*current));
        if (!inserted) state->second = std::move(*current);
    } catch (...) {
        commands_.erase(applied);
        throw;
    }
    return result;
}

Result<VersionedReviewResult> VersionedReviewStore::replay(const IdentityRegistry& identities,
                                                         const events::EventEnvelope& event) {
    if (event.type != versioned_review_fact_type || event.kind != events::EventKind::Fact ||
        event.stream.kind != events::StreamKind::Session || event.seq == 0) {
        return unexpected(err("memory.review_invalid", "not a committed review fact"));
    }
    if (event.schema_ver != versioned_review_schema) return unexpected(err("memory.review_schema_unsupported"));
    auto fact = decode_versioned_review(event.payload_bin);
    if (!fact) return unexpected(fact.error());
    if (event.stream.id != fact->request.scope.session.bytes() ||
        event.command != fact->identity.key.command || event.actor != fact->identity.key.principal ||
        !event.on_behalf_of.is_nil() ||
        chain_hash(event.prev_hash, events::canonical_bytes(event)) != event.hash) {
        return unexpected(err("memory.review_invalid", "envelope identity or hash mismatch"));
    }
    return apply(identities, *fact);
}

Result<VersionedReviewState> VersionedReviewStore::get(const IdentityRegistry& identities,
                                                     const IdentityScope& scope, MemoryId memory) const {
    auto binding = identities.resolve(scope, memory);
    if (!binding) return unexpected(binding.error());
    const auto found = states_.find({scope, memory});
    if (found == states_.end()) return VersionedReviewState{*binding, 0, {}};
    if (found->second.binding != *binding) return unexpected(err("memory.review_candidate_conflict"));
    return found->second;
}

} // namespace oly::memory
