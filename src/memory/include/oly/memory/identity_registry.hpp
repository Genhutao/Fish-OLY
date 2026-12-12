// OLY · memory: immutable scoped identity registrations, folded from committed facts.
// This compatibility component does not change Store/View IDs or authorize commands.
#pragma once

#include "oly/cell/command_identity.hpp"
#include "oly/events/envelope.hpp"

#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <tuple>
#include <vector>

namespace oly::memory {

inline constexpr const char* memory_identity_action = "memory.identity.register";
inline constexpr const char* memory_identity_fact_type = "memory.identity_registered";
inline constexpr std::uint16_t memory_identity_schema = 1;
// v1 is fixed width. Its action is implied by the schema, never supplied as variable text.
inline constexpr std::size_t max_memory_identity_payload =
    2 + (4 * 16 + 16 + 32 + 8) + (4 + 4 * 16 + 3 * 8 + 32) + (4 + 32);

struct IdentityScope {
    // Explicit migration tenant is mandatory, including for legacy-only inputs.
    cell::TenantId tenant;
    PrincipalId owner;
    PrincipalId persona;
    SessionId session;
    friend bool operator==(const IdentityScope&, const IdentityScope&) = default;
    friend auto operator<=>(const IdentityScope&, const IdentityScope&) = default;
};

struct IdentityBinding {
    IdentityScope scope;
    MemoryId memory;
    ContentId legacy_fingerprint;
    // This slice registers the initial candidate only; revisions are not content updates.
    std::uint64_t candidate_revision{1};
    friend bool operator==(const IdentityBinding&, const IdentityBinding&) = default;
};

struct IdentityRegistration {
    IdentityBinding binding;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct IdentityRegistrationResult {
    IdentityBinding binding;
    bool replayed{};
};

// The caller supplies an independently allocated stable ID and the ORIGINAL authenticated
// command identity. This code neither signs identities nor refreshes admission windows.
// Command resource.tenant must equal scope.tenant and resource.stream must equal
// scope.session in all 16 bytes; principal is the actor,
// not necessarily owner. Authorization belongs to the committing application transaction.
Result<IdentityRegistration> make_identity_registration(
    const IdentityBinding& binding, const cell::CommandIdentity& identity);
Result<std::vector<std::byte>> encode_identity_registration(const IdentityRegistration& fact);
Result<IdentityRegistration> decode_identity_registration(std::span<const std::byte> payload);

// Produces an UNSEALED session fact. The committing writer must assign seq/times/prev_hash
// and seal/persist it. Registry state is a rebuildable projection, not a second durable store.
Result<events::EventEnvelope> identity_registration_event(const IdentityRegistration& fact);

class IdentityRegistry {
public:
    // Fold a trusted committed registration. Identical command replays preserve the first
    // binding; changing its complete identity/window/digest/result is a conflict.
    Result<IdentityRegistrationResult> apply(const IdentityRegistration& fact);
    // Verifies envelope hash, scope and schema before folding. Cross-event chain/sequence
    // validation and proof of commit remain the durable event reader's responsibility.
    Result<IdentityRegistrationResult> replay(const events::EventEnvelope& event);

    // All lookups require complete scope. Return values own their data, not snapshot views.
    Result<IdentityBinding> resolve(const IdentityScope& scope, MemoryId memory) const;
    Result<IdentityBinding> resolve_legacy(const IdentityScope& scope, ContentId fingerprint) const;
    // Explicit compatibility path for OLD truncated IDs (e.g. merge/supersedes references).
    // It never treats a truncated legacy ID as an independently allocated stable ID.
    Result<IdentityBinding> resolve_legacy_id(const IdentityScope& scope, MemoryId legacy_id) const;
    std::size_t size() const noexcept { return by_id_.size(); }

private:
    using CommandKey = std::tuple<cell::StreamKey, PrincipalId, std::string, CommandId>;
    std::map<std::pair<IdentityScope, MemoryId>, IdentityBinding> by_id_;
    std::map<std::pair<IdentityScope, ContentId>, MemoryId> by_legacy_;
    std::map<CommandKey, IdentityRegistration> commands_;
};

} // namespace oly::memory
