// OLY · timeline: F5 persistent session lineage, timeline branches, immutable cutpoints
// and cutpoint retention pins.
//
// A timeline is a per-(tenant, world) session graph: one root session plus fork branches
// that reference a parent session and a committed fork offset. Fork offsets never point
// into the parent's future, depth is bounded, and a branch only sees its own ancestor
// chain. Sandbox branches are drafts that may be discarded; discard seals the branch and
// every descendant (append-only: rows are never deleted) and a root can never be
// discarded. Rollback is a corrective fork from an earlier committed offset: it appends a
// new branch and never reuses sequence numbers or rewrites the source line.
//
// Cutpoints are immutable, canonical checkpoints of one committed prefix. Pins are
// append-only retention evidence: pin/release are idempotent commands, release is
// one-way, and the pin count is never used to delete data. A persisted chain can be
// converted into the pure lineage::Lineage graph so memory recall/explain can expose
// ancestor-only visibility after restart (F3 left this seam to F5).
#pragma once

#include "oly/cell/command_identity.hpp"
#include "oly/core/result.hpp"
#include "oly/lineage/lineage.hpp"
#include "oly/timeline/id.hpp"
#include "oly/world/world.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace oly::timeline {

inline constexpr const char* timeline_action_register_root = "timeline.session.register";
inline constexpr const char* timeline_action_advance = "timeline.session.advance";
inline constexpr const char* timeline_action_fork = "timeline.session.fork";
inline constexpr const char* timeline_action_discard = "timeline.session.discard";
inline constexpr const char* timeline_action_rollback = "timeline.session.rollback";
inline constexpr const char* timeline_action_checkpoint = "timeline.cutpoint.create";
inline constexpr const char* timeline_action_pin = "timeline.cutpoint.pin";
inline constexpr const char* timeline_action_release = "timeline.cutpoint.release";
inline constexpr const char* timeline_action_reap = "timeline.cutpoint.reap";

// ── Vocabulary ───────────────────────────────────────────────────────────────

// Derived read-side state. A sealed node wins over the sandbox marker because sealing is
// the irreversible terminal state.
enum class TimelineNodeState : std::uint8_t { active = 1, sandbox = 2, sealed = 3 };
const char* timeline_node_state_name(TimelineNodeState state) noexcept;
std::optional<TimelineNodeState> timeline_node_state_from_name(std::string_view name) noexcept;

// Derived cutpoint retention state: pinned wins while any unreleased, unexpired pin
// protects the cutpoint; otherwise an elapsed retention window makes it expired (hidden
// from default listings, never deleted or rewritten).
enum class TimelineCutpointState : std::uint8_t { active = 1, pinned = 2, expired = 3 };
const char* timeline_cutpoint_state_name(TimelineCutpointState state) noexcept;
std::optional<TimelineCutpointState> timeline_cutpoint_state_from_name(
    std::string_view name) noexcept;

// ── Stored rows and views ────────────────────────────────────────────────────

struct TimelineScope {
    cell::TenantId tenant;
    world::WorldId world;

    friend bool operator==(const TimelineScope&, const TimelineScope&) = default;
};

struct TimelineNode {
    SessionId session;
    cell::TenantId tenant;
    world::WorldId world;
    std::optional<SessionId> parent;
    std::uint64_t fork_offset{};
    SessionId canon;
    std::uint64_t committed_seq{};
    std::uint32_t depth{};
    bool sandbox{};
    bool sealed{};
    std::uint64_t revision{};
    std::int64_t created_at_ms{};
    std::int64_t updated_at_ms{};

    friend bool operator==(const TimelineNode&, const TimelineNode&) = default;
    friend auto operator<=>(const TimelineNode&, const TimelineNode&) = default;
};

TimelineNodeState timeline_node_state(const TimelineNode& node) noexcept;

struct TimelineCutpoint {
    TimelineCutId cut_id;
    cell::TenantId tenant;
    world::WorldId world;
    SessionId session;
    std::uint64_t cut_seq{};
    SessionId canon;
    std::uint32_t schema_version{timeline_cut_digest_version};
    ContentId digest;
    // Active pins only: unreleased pins whose own expiry has not elapsed at read time.
    std::uint64_t pin_count{};
    std::uint64_t retention_ms{};
    std::optional<std::int64_t> expires_at_ms;
    TimelineCutpointState state{TimelineCutpointState::active};
    std::int64_t created_at_ms{};

    friend bool operator==(const TimelineCutpoint&, const TimelineCutpoint&) = default;
};

struct TimelineChain {
    cell::TenantId tenant;
    world::WorldId world;
    SessionId viewer;
    // Root -> viewer order, one node per depth level, at most max_timeline_depth + 1.
    std::vector<TimelineNode> nodes;
};

struct TimelineNodePage {
    std::vector<TimelineNode> nodes;
    bool truncated{};
};

struct TimelineCutpointPage {
    std::vector<TimelineCutpoint> cutpoints;
    bool truncated{};
};

// ── Mutation requests (identity/digest are filled by the service layer) ─────

struct RegisterTimelineRootRequest {
    TimelineScope scope;
    SessionId session;
    SessionId canon;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// Advance only moves the committed watermark forward. Replaying the same value with the
// same command is idempotent; a lower value is a conflict, never a rollback.
struct AdvanceTimelineRequest {
    TimelineScope scope;
    SessionId session;
    std::uint64_t committed_seq{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct ForkTimelineRequest {
    TimelineScope scope;
    SessionId parent;
    std::uint64_t fork_offset{};
    SessionId new_session;
    std::optional<SessionId> canon;
    bool sandbox{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct DiscardTimelineRequest {
    TimelineScope scope;
    SessionId branch;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// Corrective fork from an earlier committed offset. The source line is not rewritten or
// deleted; callers that want it retired issue an explicit discard afterwards.
struct RollbackTimelineRequest {
    TimelineScope scope;
    SessionId source;
    std::uint64_t to_seq{};
    SessionId new_session;
    std::optional<SessionId> canon;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct CreateTimelineCutpointRequest {
    TimelineScope scope;
    SessionId session;
    std::uint64_t cut_seq{};
    SessionId canon;
    std::uint32_t schema_version{timeline_cut_digest_version};
    std::string reason;
    // 0 disables expiry; otherwise the cutpoint expires after this window unless an
    // active pin still protects it. Omitted in the digest when zero (old receipts replay).
    std::uint64_t retention_ms{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct PinTimelineCutpointRequest {
    TimelineScope scope;
    TimelineCutId cut;
    std::string reason;
    // 0 disables expiry; otherwise the pin stops protecting the cutpoint after this
    // window (one-way release still available). Omitted in the digest when zero.
    std::uint64_t retention_ms{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct ReleaseTimelineCutpointRequest {
    TimelineScope scope;
    TimelineCutId cut;
    TimelinePinId pin;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// Bounded maintenance command: releases due expired pins in the scope so the derived
// unreleased-pin index reclaims their entries. Cutpoints are never deleted; the result
// also reports a bounded count of currently expired unpinned cutpoints for observability.
struct ReapTimelineCutpointsRequest {
    TimelineScope scope;
    std::uint32_t limit{default_timeline_reap_limit};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// ── Results ─────────────────────────────────────────────────────────────────

struct TimelineNodeResult {
    TimelineNode node;
    bool replayed{};
};

struct TimelineDiscardResult {
    std::uint64_t sealed_nodes{};
    bool replayed{};
};

struct TimelineCutpointResult {
    TimelineCutpoint cutpoint;
    bool replayed{};
};

struct ReapTimelineCutpointsResult {
    std::uint64_t released_pins{};
    std::uint64_t expired_cutpoints{};
    bool replayed{};
};

// ── Read requests (reader is the authenticated caller; storage re-checks permission) ─

struct GetTimelineNodeRequest {
    TimelineScope scope;
    SessionId session;
    PrincipalId reader;
};

struct ListTimelineNodesRequest {
    TimelineScope scope;
    std::optional<SessionId> parent;
    std::optional<TimelineNodeState> state;
    std::uint32_t limit{max_timeline_node_page};
    std::optional<SessionId> after_session;
    PrincipalId reader;
};

struct TimelineChainRequest {
    TimelineScope scope;
    SessionId viewer;
    PrincipalId reader;
};

struct GetTimelineCutpointRequest {
    TimelineScope scope;
    TimelineCutId cut;
    PrincipalId reader;
};

struct ListTimelineCutpointsRequest {
    TimelineScope scope;
    std::optional<SessionId> session;
    // Default listings hide retention-expired (unpinned) cutpoints; expired rows remain
    // readable by id and through explicit include_expired audit listings.
    bool include_expired{false};
    std::uint32_t limit{max_timeline_cutpoint_page};
    std::optional<TimelineCutId> after_cut;
    PrincipalId reader;
};

// ── Deterministic identities and canonical digests ──────────────────────────

TimelineCutId timeline_cut_id_for(const cell::CommandKey& key);
TimelinePinId timeline_pin_id_for(const cell::CommandKey& key);

// Canonical digest of an immutable cutpoint payload. The same tuple always yields the
// same 32-byte ContentId, and every field change yields a different one.
Result<ContentId> timeline_cut_digest(const TimelineScope& scope, SessionId session,
                                      std::uint64_t cut_seq, SessionId canon,
                                      std::uint32_t schema_version);

Result<cell::RequestDigest> digest_register_timeline_root(
    const RegisterTimelineRootRequest& request);
Result<cell::RequestDigest> digest_advance_timeline(const AdvanceTimelineRequest& request);
Result<cell::RequestDigest> digest_fork_timeline(const ForkTimelineRequest& request);
Result<cell::RequestDigest> digest_discard_timeline(const DiscardTimelineRequest& request);
Result<cell::RequestDigest> digest_rollback_timeline(const RollbackTimelineRequest& request);
Result<cell::RequestDigest> digest_create_timeline_cutpoint(
    const CreateTimelineCutpointRequest& request);
Result<cell::RequestDigest> digest_pin_timeline_cutpoint(
    const PinTimelineCutpointRequest& request);
Result<cell::RequestDigest> digest_release_timeline_cutpoint(
    const ReleaseTimelineCutpointRequest& request);
Result<cell::RequestDigest> digest_reap_timeline_cutpoints(
    const ReapTimelineCutpointsRequest& request);

// ── Validation and pure algebra ─────────────────────────────────────────────

Result<void> validate_timeline_scope(const TimelineScope& scope);
Result<void> validate_timeline_session(SessionId session);
Result<void> validate_timeline_retention_reason(std::string_view reason);

Result<void> validate_register_timeline_root_request(
    const RegisterTimelineRootRequest& request);
Result<void> validate_advance_timeline_request(const AdvanceTimelineRequest& request);
Result<void> validate_fork_timeline_request(const ForkTimelineRequest& request);
Result<void> validate_discard_timeline_request(const DiscardTimelineRequest& request);
Result<void> validate_rollback_timeline_request(const RollbackTimelineRequest& request);
Result<void> validate_create_timeline_cutpoint_request(
    const CreateTimelineCutpointRequest& request);
Result<void> validate_pin_timeline_cutpoint_request(
    const PinTimelineCutpointRequest& request);
Result<void> validate_release_timeline_cutpoint_request(
    const ReleaseTimelineCutpointRequest& request);
Result<void> validate_reap_timeline_cutpoints_request(
    const ReapTimelineCutpointsRequest& request);
Result<void> validate_timeline_retention_window(std::uint64_t retention_ms);
Result<void> validate_list_timeline_nodes_request(
    const ListTimelineNodesRequest& request);
Result<void> validate_list_timeline_cutpoints_request(
    const ListTimelineCutpointsRequest& request);

// Every mutation must carry the exact action expected for its command key and a non-nil
// tenant/actor/command. Signature authenticity itself belongs to the service layer.
Result<void> validate_timeline_command_identity(const cell::CommandIdentity& identity,
                                               std::string_view expected_action,
                                               cell::TenantId tenant,
                                               PrincipalId expected_actor);

// Derived state for one cutpoint given its active (unreleased, unexpired) pin count and
// optional expiry against the authoritative clock.
TimelineCutpointState timeline_cutpoint_state_for(std::uint64_t active_pins,
                                                  std::optional<std::int64_t> expires_at_ms,
                                                  std::int64_t now_ms) noexcept;

// Strictly increasing committed watermark: a new command may only advance it. Repeating
// the current value with a new command is rejected; only same-command-same-digest replay
// is idempotent.
bool timeline_advance_allowed(std::uint64_t current, std::uint64_t next) noexcept;

// A cutpoint must name a sequence that has already been committed by the session.
bool timeline_cut_seq_allowed(std::uint64_t committed_seq, std::uint64_t cut_seq) noexcept;

// Structural validation of one persisted node (non-negative, depth bound, root shape).
Result<void> validate_timeline_node(const TimelineNode& node);

// Builds a root -> viewer chain from persisted nodes and validates every link: one node
// per depth level, each child's parent is the previous node, fork_offset <= parent's
// committed_seq, depth increments, same tenant/world. Bounded to max depth + 1.
Result<TimelineChain> build_timeline_chain(const TimelineScope& scope, SessionId viewer,
                                           std::vector<TimelineNode> nodes);

// Converts a validated persisted chain into the pure lineage graph. Registering the root
// then each derived fork reproduces replay_chain / memory_visible semantics exactly, so
// F5 memory recall uses the same ancestor/sibling isolation rules as F3.
Result<lineage::Lineage> build_lineage_from_chain(const TimelineChain& chain);

} // namespace oly::timeline
