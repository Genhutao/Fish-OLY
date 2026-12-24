// OLY · cell_svc: persistent director control-plane service contract. Mutations are
// server-signed Cell command attempts over a deterministic per-(tenant, world) director
// control resource; the durable port owns world permission/lifecycle checks, session
// seals, state transitions, immutable directives and idempotent receipts. This layer only
// validates structure, issues the identity, computes the canonical digest and maps a lost
// COMMIT to cell::UnknownCommit. The HTTP edge injects the authenticated actor.
#pragma once

#include "oly/cell/store.hpp"
#include "oly/director/director_store.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace oly::cell_svc {

using DirectorStateOutcome = std::variant<director::DirectorStateResult,
                                          cell::NotCommitted, cell::UnknownCommit>;
using DirectorInjectionOutcome = std::variant<director::DirectorInjectionResult,
                                              cell::NotCommitted, cell::UnknownCommit>;
using DirectorRecallOutcome = std::variant<director::DirectorRecallResult,
                                           cell::NotCommitted, cell::UnknownCommit>;
using DirectorTurnOutcome = std::variant<director::DirectorTurnResult,
                                         cell::NotCommitted, cell::UnknownCommit>;
using DirectorAckOutcome = std::variant<director::AckDirectorResult,
                                        cell::NotCommitted, cell::UnknownCommit>;
using DirectorInjectionRecallOutcome = std::variant<director::DirectorInjectionRecallResult,
                                                   cell::NotCommitted,
                                                   cell::UnknownCommit>;
using DirectorBatchOutcome = std::variant<director::DirectorBatchResult,
                                          cell::NotCommitted, cell::UnknownCommit>;

// ── Commands ────────────────────────────────────────────────────────────────

struct PauseDirectorCommand {
    director::DirectorScope scope;
    SessionId session;
    director::DirectorMode mode{director::DirectorMode::paused_autonomy};
    PrincipalId actor;
    CommandId command;
};

struct ResumeDirectorCommand {
    director::DirectorScope scope;
    SessionId session;
    PrincipalId actor;
    CommandId command;
};

struct StepDirectorCommand {
    director::DirectorScope scope;
    SessionId session;
    std::uint32_t count{};
    PrincipalId actor;
    CommandId command;
};

struct SetDirectorRateCommand {
    director::DirectorScope scope;
    SessionId session;
    std::uint32_t rate_q16{director::director_default_rate_q16};
    PrincipalId actor;
    CommandId command;
};

struct InjectDirectorCommand {
    director::DirectorScope scope;
    SessionId session;
    director::DirectorInjectionKind kind{director::DirectorInjectionKind::narration};
    std::string text;
    PrincipalId actor;
    CommandId command;
};

struct RecallDirectorCommand {
    director::DirectorScope scope;
    SessionId session;
    std::uint64_t target_seq{};
    std::string reason;
    PrincipalId actor;
    CommandId command;
};

// Runtime ledger tick: `ticks` is the quantized beat count observed by the caller's beat
// pump (1..max_director_ticks). The service signs a director.tick command over the same
// deterministic control resource and the store decides the bounded autonomous grant.
struct TickDirectorCommand {
    director::DirectorScope scope;
    SessionId session;
    std::uint32_t ticks{1};
    PrincipalId actor;
    CommandId command;
};

// F5+++ consumption cursor. The ack names the exact watermarks it consumed (absent =
// untouched) and at least one must move forward; the store decides whether the target is
// inside the ledgers. It is a signed director.ack command over the same control resource.
struct AckDirectorCommand {
    director::DirectorScope scope;
    SessionId session;
    std::optional<std::uint64_t> turn_seq;
    std::optional<std::uint64_t> injection_seq;
    PrincipalId actor;
    CommandId command;
};

// Recall bound to one injection: the injection stops being pending immediately. Signed
// as director.recall_injection; the store checks existence, uniqueness and the seal.
struct RecallDirectorInjectionCommand {
    director::DirectorScope scope;
    SessionId session;
    std::uint64_t injection_seq{};
    std::string reason;
    PrincipalId actor;
    CommandId command;
};

// Deterministic per-(tenant, world) director control resource. It is not a Cell stream:
// it gives each signed director command a stable resource value independent of session.
cell::StreamId director_control_resource(const director::DirectorScope& scope);

// ── Read faces (reader is the authenticated caller; store re-checks world permission) ─

struct DirectorStateQuery {
    director::DirectorScope scope;
    SessionId session;
    PrincipalId reader;
};

struct DirectorListInjectionsQuery {
    director::DirectorScope scope;
    SessionId session;
    std::uint32_t limit{director::default_director_page_rows};
    std::optional<std::uint64_t> after_seq;
    PrincipalId reader;
};

struct DirectorListRecallsQuery {
    director::DirectorScope scope;
    SessionId session;
    std::uint32_t limit{director::default_director_page_rows};
    std::optional<std::uint64_t> after_seq;
    PrincipalId reader;
};

struct DirectorGetTurnQuery {
    director::DirectorScope scope;
    SessionId session;
    PrincipalId reader;
};

struct DirectorListTurnsQuery {
    director::DirectorScope scope;
    SessionId session;
    std::uint32_t limit{director::default_director_page_rows};
    std::optional<std::uint64_t> after_seq;
    PrincipalId reader;
};

struct DirectorCursorQuery {
    director::DirectorScope scope;
    SessionId session;
    PrincipalId reader;
};

// Optional keyset anchors page through a large pending window without acking; they
// default to the cursor watermarks and may not point below them.
struct DirectorPendingQuery {
    director::DirectorScope scope;
    SessionId session;
    std::uint32_t limit{director::default_director_page_rows};
    std::optional<std::uint64_t> after_turn_seq;
    std::optional<std::uint64_t> after_injection_seq;
    PrincipalId reader;
};

// ── F5++++ injection -> memory translation ─────────────────────────────────
// Reconciliation is not a CommandKey command: each translation is applied
// idempotently through the deterministic memory.revision.put command derived at
// injection time. A successful memory write is recorded as the applied candidate
// revision; deterministic rejections are recorded as blocked (retryable) and an
// ambiguous memory COMMIT leaves the translation pending and reports unknown.
struct ApplyDirectorMemoryTranslationsCommand {
    cell::TenantId tenant;
    std::uint32_t limit{director::max_director_memory_translation_batch};
    bool retry_blocked{};
    PrincipalId actor;
};

struct DirectorMemoryTranslationsQuery {
    director::DirectorScope scope;
    SessionId session;
    std::optional<director::DirectorMemoryTranslationStatus> status;
    std::uint32_t limit{director::default_director_memory_translation_page};
    std::optional<director::DirectorMemoryTranslationId> after_translation;
    PrincipalId reader;
};

struct DirectorMemoryApplyItem {
    director::DirectorMemoryTranslationId translation;
    director::DirectorInjectionId injection;
    director::DirectorScope scope;
    SessionId session;
    std::uint64_t injection_seq{};
    oly::MemoryId memory;
    director::DirectorMemoryTranslationStatus status{
        director::DirectorMemoryTranslationStatus::pending};
    std::uint64_t candidate_revision{};
    std::string error_code;
    bool memory_replayed{};
    bool unknown{};
};

struct DirectorMemoryApplyResult {
    std::vector<DirectorMemoryApplyItem> items;
    std::size_t applied{};
    std::size_t blocked{};
    std::size_t unknown{};
    bool truncated{};
};

// ── F5+++++ world-level batch director control ─────────────────────────────
struct BatchDirectorCommand {
    director::DirectorScope scope;
    director::DirectorBatchAction action{director::DirectorBatchAction::pause};
    director::DirectorMode mode{director::DirectorMode::paused_autonomy};
    std::uint32_t step_count{};
    std::vector<SessionId> sessions;
    PrincipalId actor;
    CommandId command;
};

struct DirectorBatchQuery {
    director::DirectorScope scope;
    director::DirectorBatchId batch;
    PrincipalId reader;
};

struct DirectorListBatchesQuery {
    director::DirectorScope scope;
    std::uint32_t limit{director::default_director_batch_page_rows};
    std::optional<director::DirectorBatchId> after_batch;
    PrincipalId reader;
};

// ── F5++++++ autonomy executor run checkpoint ──────────────────────────────
struct DirectorAutonomyRunQuery {
    director::DirectorScope scope;
    SessionId session;
    PrincipalId reader;
};

// Optimistic CAS over the executor checkpoint; `next.revision` and timestamps are
// assigned by the store. A lost CAS is director.autonomy_conflict.
struct SaveDirectorAutonomyRunCommand {
    director::DirectorScope scope;
    SessionId session;
    std::uint64_t expected_revision{};
    director::DirectorAutonomyRun next;
    PrincipalId actor;
};

// Explicit operator recovery of a parked (`failed`) step: resets it to 'none' with a
// fresh attempt budget and no command/error while keeping the active turn and step
// position. Guarded by `expected_revision` and current `perm_director`. Never acks or
// advances the cursor itself; the runtime worker resumes on its next sweep.
struct RetryDirectorAutonomyRunCommand {
    director::DirectorScope scope;
    SessionId session;
    std::uint64_t expected_revision{};
    PrincipalId actor;
};

} // namespace oly::cell_svc
