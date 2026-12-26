// OLY · memory: RMContext immutable pinned recall context ledger contracts.
//
// A pinned context is a replayable snapshot of a recall result bound to
// (tenant, world, session, turn_seq, policy_digest). Its context_id and binding_key
// are derived deterministically by domain-separated SHA-256 so independent instances
// (for example a fail-over autonomy worker that never saw the original context_id)
// converge on the exact same durable snapshot instead of re-querying a moving corpus.
//
// Replay invariant (07 §3.3 RMContext):
//   content comes from the pinned (candidate_revision, overlay_revision) snapshot;
//   visibility and authority are re-evaluated against CURRENT database state:
//     * only the context's bound requester may read it;
//     * cross-owner items re-verify their exact share grant (recall capability,
//       not revoked, not expired, covering persona/session) — if any cross-owner
//       share is no longer valid the whole replay fails with memory.permission_denied;
//     * items forgotten, retention-expired or deleted by a later overlay are
//       suppressed and counted in redacted_count (never served from stale snapshots).
#pragma once

#include "oly/memory/scoped_memory.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace oly::memory {

struct TagMemoryContext {};
using MemoryContextId = UlidId<TagMemoryContext>;

enum class MemoryContextOrigin : std::uint8_t {
    explicit_request = 1,
    autonomy = 2,
};

const char* memory_context_origin_name(MemoryContextOrigin origin) noexcept;
std::optional<MemoryContextOrigin> memory_context_origin_from_name(
    std::string_view name) noexcept;

inline constexpr std::int64_t min_memory_context_ttl_ms = 100;
inline constexpr std::int64_t max_memory_context_ttl_ms = 30LL * 24 * 60 * 60 * 1000;
inline constexpr std::uint32_t max_memory_context_items = 64;
inline constexpr std::size_t max_memory_context_label = 96;

struct MemoryContextPinRequest {
    MemoryRecallRequest recall;
    // Director turn / logical turn binding. 0 is allowed for explicit non-turn snapshots.
    std::uint64_t turn_seq{};
    std::int64_t ttl_ms{60000};
    MemoryContextOrigin origin{MemoryContextOrigin::explicit_request};
    // Optional strategy label mixed into policy_digest (for example autonomy policy name).
    std::string policy_label;
};

// Pure deterministic derivations. All independent instances with identical logical
// inputs compute identical policy_digest, binding_key and context_id.
ContentId memory_context_policy_digest(const MemoryContextPinRequest& request);
ContentId memory_context_binding_key(cell::TenantId tenant, world::WorldId world,
                                     SessionId session, std::uint64_t turn_seq,
                                     const ContentId& policy_digest);
MemoryContextId memory_context_derive_id(cell::TenantId tenant, world::WorldId world,
                                         const ContentId& binding_key);

Result<void> validate_memory_context_pin_request(const MemoryContextPinRequest& request);

struct MemoryContextHeader {
    cell::TenantId tenant;
    world::WorldId world;
    MemoryContextId context_id;
    ContentId binding_key;
    ContentId policy_digest;
    ContentId context_digest;
    SessionId session;
    std::uint64_t turn_seq{};
    PrincipalId requester;
    MemoryRecallMode mode{MemoryRecallMode::lexical};
    MemoryContextOrigin origin{MemoryContextOrigin::explicit_request};
    std::string policy_label;
    std::string query;
    std::uint32_t item_count{};
    std::int64_t created_at_ms{};
    std::int64_t expires_at_ms{};

    friend bool operator==(const MemoryContextHeader&, const MemoryContextHeader&) = default;
};

struct MemoryContextItem {
    std::uint32_t ordinal{};
    MemoryScope scope;
    MemoryId memory;
    std::uint64_t candidate_revision{};
    std::uint64_t overlay_revision{};
    std::optional<MemoryShareId> share_grant;
    // Pinned effective content at (candidate_revision, overlay_revision) at pin time.
    std::string content;
    MemoryScoreBreakdown score;

    friend bool operator==(const MemoryContextItem&, const MemoryContextItem&) = default;
};

struct GetMemoryContextRequest {
    cell::TenantId tenant;
    world::WorldId world;
    PrincipalId requester;
    // Exactly one lookup mode: explicit context_id, or binding tuple
    // (session, turn_seq, policy_digest).
    std::optional<MemoryContextId> context_id;
    std::optional<SessionId> session;
    std::uint64_t turn_seq{};
    std::optional<ContentId> policy_digest;
};

Result<void> validate_get_memory_context_request(const GetMemoryContextRequest& request);

// Canonical digest over ordered pinned items (used to stamp context_digest).
ContentId memory_context_items_digest(const std::vector<MemoryContextItem>& items);

struct MemoryContextView {
    MemoryContextHeader header;
    // Surviving items in pinned order after current-state redaction.
    std::vector<MemoryContextItem> items;
    std::uint32_t pinned_item_count{};
    std::uint32_t redacted_count{};
    std::int64_t wall_ms{};
    bool replayed{};

    friend bool operator==(const MemoryContextView&, const MemoryContextView&) = default;
};

} // namespace oly::memory
