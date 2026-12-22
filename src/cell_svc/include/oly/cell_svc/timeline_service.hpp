// OLY · cell_svc: F5 persistent timeline/lineage service contract. Mutations are
// server-signed Cell command attempts over a deterministic per-(tenant, world) timeline
// control resource; the durable port owns session head locks, sealed transitions,
// immutable cutpoints/pins and idempotent receipts. This layer only validates structure,
// issues the identity, computes the canonical digest and maps a lost COMMIT to
// cell::UnknownCommit. Every mutation names the authenticated actor explicitly; the HTTP
// edge injects it and never reads it from a client body/query.
#pragma once

#include "oly/cell/store.hpp"
#include "oly/timeline/timeline_store.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace oly::cell_svc {

// Every timeline mutation observes the same durable outcome algebra as worlds, scenes,
// memories and budgets: the store's own result, a definite non-commit, or an unknown
// COMMIT that must be reconciled under the original command key.
using TimelineNodeOutcome = std::variant<timeline::TimelineNodeResult, cell::NotCommitted,
                                         cell::UnknownCommit>;
using TimelineDiscardOutcome = std::variant<timeline::TimelineDiscardResult,
                                            cell::NotCommitted, cell::UnknownCommit>;
using TimelineCutpointOutcome = std::variant<timeline::TimelineCutpointResult,
                                             cell::NotCommitted, cell::UnknownCommit>;
using TimelineReapOutcome = std::variant<timeline::ReapTimelineCutpointsResult,
                                         cell::NotCommitted, cell::UnknownCommit>;

// ── Session graph mutations ─────────────────────────────────────────────────

struct RegisterTimelineRootCommand {
    timeline::TimelineScope scope;
    SessionId session;
    SessionId canon;
    // Authenticated caller injected by the trusted HTTP edge.
    PrincipalId actor;
    // Required stable retry key; the command ULID timestamp is the signed issue time.
    CommandId command;
};

// Advance only moves the committed watermark forward. Replaying the same value with the
// same command is idempotent; a lower value is a conflict, never a rollback.
struct AdvanceTimelineCommand {
    timeline::TimelineScope scope;
    SessionId session;
    std::uint64_t committed_seq{};
    PrincipalId actor;
    CommandId command;
};

struct ForkTimelineCommand {
    timeline::TimelineScope scope;
    SessionId parent;
    std::uint64_t fork_offset{};
    // Required: the caller owns branch identity so a lost response stays reconcilable.
    SessionId new_session;
    std::optional<SessionId> canon;
    bool sandbox{};
    PrincipalId actor;
    CommandId command;
};

struct DiscardTimelineCommand {
    timeline::TimelineScope scope;
    SessionId branch;
    PrincipalId actor;
    CommandId command;
};

// Corrective fork from an earlier committed offset. The source line is never rewritten.
struct RollbackTimelineCommand {
    timeline::TimelineScope scope;
    SessionId source;
    std::uint64_t to_seq{};
    SessionId new_session;
    std::optional<SessionId> canon;
    PrincipalId actor;
    CommandId command;
};

// ── Immutable cutpoints and retention pins ──────────────────────────────────

struct CreateTimelineCutpointCommand {
    timeline::TimelineScope scope;
    SessionId session;
    std::uint64_t cut_seq{};
    SessionId canon;
    std::uint32_t schema_version{timeline::timeline_cut_digest_version};
    std::string reason;
    std::uint64_t retention_ms{};
    PrincipalId actor;
    CommandId command;
};

struct PinTimelineCutpointCommand {
    timeline::TimelineScope scope;
    timeline::TimelineCutId cut;
    std::string reason;
    std::uint64_t retention_ms{};
    PrincipalId actor;
    CommandId command;
};

struct ReleaseTimelineCutpointCommand {
    timeline::TimelineScope scope;
    timeline::TimelineCutId cut;
    timeline::TimelinePinId pin;
    PrincipalId actor;
    CommandId command;
};

// Bounded maintenance: releases due expired pins so the derived unreleased-pin index
// reclaims their entries. Cutpoints themselves are never deleted.
struct ReapTimelineCutpointsCommand {
    timeline::TimelineScope scope;
    std::uint32_t limit{timeline::default_timeline_reap_limit};
    PrincipalId actor;
    CommandId command;
};

// Deterministic per-(tenant, world) timeline control resource. It is not a Cell stream:
// it only gives each signed timeline command a stable resource bit. Public because
// retention pins are addressed by their derived identity, so callers that need to name a
// pin (for release) derive it from the same public rule as the service issuer.
cell::StreamId timeline_control_resource(const timeline::TimelineScope& scope);

// Deterministic retention pin identity of one pin/release (or cutpoint) command. `action`
// is the timeline action that created the pin (`timeline.cutpoint.create` or
// `timeline.cutpoint.pin`); the value is the first 16 bytes of the domain-separated
// SHA-256 over the complete CommandKey, so the same command can never address another pin.
timeline::TimelinePinId timeline_pin_id(const timeline::TimelineScope& scope,
                                        PrincipalId actor, std::string_view action,
                                        const CommandId& command);

// ── Read faces (reader is the authenticated caller; store re-checks permission) ─

struct TimelineGetNodeQuery {
    timeline::TimelineScope scope;
    SessionId session;
    PrincipalId reader;
};

struct TimelineListNodesQuery {
    timeline::TimelineScope scope;
    std::optional<SessionId> parent;
    std::optional<timeline::TimelineNodeState> state;
    std::uint32_t limit{timeline::max_timeline_node_page};
    std::optional<SessionId> after_session;
    PrincipalId reader;
};

struct TimelineChainQuery {
    timeline::TimelineScope scope;
    SessionId viewer;
    PrincipalId reader;
};

struct TimelineGetCutpointQuery {
    timeline::TimelineScope scope;
    timeline::TimelineCutId cut;
    PrincipalId reader;
};

struct TimelineListCutpointsQuery {
    timeline::TimelineScope scope;
    std::optional<SessionId> session;
    bool include_expired{false};
    std::uint32_t limit{timeline::max_timeline_cutpoint_page};
    std::optional<timeline::TimelineCutId> after_cut;
    PrincipalId reader;
};

} // namespace oly::cell_svc
