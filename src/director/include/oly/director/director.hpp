// OLY · director: persistent director control plane over F5 timeline sessions.
//
// A director head is one mutable per-(tenant, world, session) state machine (running /
// paused_autonomy / paused_full, clock rate, cumulative steps, injection/recall
// counters) plus immutable injections, immutable recalls and immutable idempotent command
// receipts. Commands carry a signed cell::CommandIdentity and a canonical request digest;
// replays never repeat effects. Sessions must already exist in the persistent timeline
// and a sealed branch is terminal for every write. Writes require the world
// `perm_director` permission, reads require `perm_read_world`, and a frozen/archived
// world rejects writes while remaining readable for audit.
//
// The runtime turn ledger (F5++) appends immutable autonomous-intent turns, and the
// consumption cursor (F5+++) is the executor's per-session watermark over the turn and
// injection ledgers: it only moves forward through idempotent acks, and a pending read
// never returns a consumed turn or a recalled injection.
//
// This module is pure domain: vocabulary, state algebra, shape validation, canonical
// digests and deterministic identities. Storage adapters own locks, transaction
// boundaries, world permission/wall-clock checks and the receipt replay test.
#pragma once

#include "oly/cell/command_identity.hpp"
#include "oly/core/result.hpp"
#include "oly/director/id.hpp"
#include "oly/world/world.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace oly::director {

inline constexpr const char* director_action_pause = "director.pause";
inline constexpr const char* director_action_resume = "director.resume";
inline constexpr const char* director_action_step = "director.step";
inline constexpr const char* director_action_set_rate = "director.set_rate";
inline constexpr const char* director_action_inject = "director.inject";
inline constexpr const char* director_action_recall = "director.recall";
inline constexpr const char* director_action_batch_pause = "director.batch_pause";
inline constexpr const char* director_action_batch_resume = "director.batch_resume";
inline constexpr const char* director_action_batch_step = "director.batch_step";

// ── Vocabulary ───────────────────────────────────────────────────────────────

enum class DirectorMode : std::uint8_t { running = 1, paused_autonomy = 2, paused_full = 3 };
const char* director_mode_name(DirectorMode mode) noexcept;
std::optional<DirectorMode> director_mode_from_name(std::string_view name) noexcept;

enum class DirectorInjectionKind : std::uint8_t { narration = 1, ambient = 2 };
const char* director_injection_kind_name(DirectorInjectionKind kind) noexcept;
std::optional<DirectorInjectionKind> director_injection_kind_from_name(
    std::string_view name) noexcept;

// ── Views and rows ───────────────────────────────────────────────────────────

struct DirectorScope {
    cell::TenantId tenant;
    world::WorldId world;

    friend bool operator==(const DirectorScope&, const DirectorScope&) = default;
};

// No row exists until the first successful mutation: `initialized=false` with revision
// 0, paused_autonomy mode, default rate, zero counters and absent timestamps is the
// canonical pre-command view and is never materialized by a read. Autonomous execution
// is opt-in: a session must receive an explicit resume command before a worker may act.
struct DirectorState {
    DirectorScope scope;
    SessionId session;
    DirectorMode mode{DirectorMode::paused_autonomy};
    std::uint32_t rate_q16{director_default_rate_q16};
    std::uint64_t steps_issued{};
    std::uint64_t injections_total{};
    std::uint64_t recalls_total{};
    std::uint64_t revision{};
    std::optional<std::int64_t> created_at_ms;
    std::optional<std::int64_t> updated_at_ms;
    bool initialized{};

    friend bool operator==(const DirectorState&, const DirectorState&) = default;
};

struct DirectorInjection {
    DirectorInjectionId injection_id;
    DirectorScope scope;
    SessionId session;
    std::uint64_t seq{};
    DirectorInjectionKind kind{DirectorInjectionKind::narration};
    std::string text;
    PrincipalId actor;
    CommandId command;
    cell::RequestDigest digest;
    std::int64_t created_at_ms{};

    friend bool operator==(const DirectorInjection&, const DirectorInjection&) = default;
};

struct DirectorRecall {
    DirectorRecallId recall_id;
    DirectorScope scope;
    SessionId session;
    std::uint64_t target_seq{};
    std::string reason;
    PrincipalId actor;
    CommandId command;
    cell::RequestDigest digest;
    std::int64_t created_at_ms{};

    friend bool operator==(const DirectorRecall&, const DirectorRecall&) = default;
};

struct DirectorInjectionPage {
    std::vector<DirectorInjection> injections;
    bool truncated{};
};

struct DirectorRecallPage {
    std::vector<DirectorRecall> recalls;
    bool truncated{};
};

// ── Mutation requests (identity/digest are filled by the service layer) ──────

struct PauseDirectorRequest {
    DirectorScope scope;
    SessionId session;
    // Must be paused_autonomy or paused_full; mode `running` is rejected.
    DirectorMode mode{DirectorMode::paused_autonomy};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct ResumeDirectorRequest {
    DirectorScope scope;
    SessionId session;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct StepDirectorRequest {
    DirectorScope scope;
    SessionId session;
    std::uint32_t count{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct SetDirectorRateRequest {
    DirectorScope scope;
    SessionId session;
    std::uint32_t rate_q16{director_default_rate_q16};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct InjectDirectorRequest {
    DirectorScope scope;
    SessionId session;
    DirectorInjectionKind kind{DirectorInjectionKind::narration};
    std::string text;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct RecallDirectorRequest {
    DirectorScope scope;
    SessionId session;
    std::uint64_t target_seq{};
    std::string reason;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// ── Results ──────────────────────────────────────────────────────────────────

struct DirectorStateResult {
    DirectorState state;
    bool replayed{};
};

struct DirectorInjectionResult {
    DirectorState state;
    DirectorInjection injection;
    bool replayed{};
};

struct DirectorRecallResult {
    DirectorState state;
    DirectorRecall recall;
    bool replayed{};
};

// ── Read requests ────────────────────────────────────────────────────────────

struct GetDirectorStateRequest {
    DirectorScope scope;
    SessionId session;
    PrincipalId reader;
};

struct ListDirectorInjectionsRequest {
    DirectorScope scope;
    SessionId session;
    std::uint32_t limit{default_director_page_rows};
    std::optional<std::uint64_t> after_seq;
    PrincipalId reader;
};

struct ListDirectorRecallsRequest {
    DirectorScope scope;
    SessionId session;
    std::uint32_t limit{default_director_page_rows};
    std::optional<std::uint64_t> after_seq;
    PrincipalId reader;
};

// ── Deterministic identities and canonical digests ──────────────────────────

DirectorInjectionId director_injection_id_for(const cell::CommandKey& key);
DirectorRecallId director_recall_id_for(const cell::CommandKey& key);

Result<cell::RequestDigest> digest_pause_director(const PauseDirectorRequest& request);
Result<cell::RequestDigest> digest_resume_director(const ResumeDirectorRequest& request);
Result<cell::RequestDigest> digest_step_director(const StepDirectorRequest& request);
Result<cell::RequestDigest> digest_set_director_rate(const SetDirectorRateRequest& request);
Result<cell::RequestDigest> digest_inject_director(const InjectDirectorRequest& request);
Result<cell::RequestDigest> digest_recall_director(const RecallDirectorRequest& request);

// ── Validation and pure state algebra ───────────────────────────────────────

Result<void> validate_director_scope(const DirectorScope& scope);
Result<void> validate_director_session(SessionId session);
Result<void> validate_director_command_identity(const cell::CommandIdentity& identity,
                                                std::string_view expected_action,
                                                cell::TenantId tenant,
                                                PrincipalId expected_actor);

Result<void> validate_director_state(const DirectorState& state);
Result<void> validate_director_injection(const DirectorInjection& injection);
Result<void> validate_director_recall(const DirectorRecall& recall);

Result<void> validate_pause_director_request(const PauseDirectorRequest& request);
Result<void> validate_resume_director_request(const ResumeDirectorRequest& request);
Result<void> validate_step_director_request(const StepDirectorRequest& request);
Result<void> validate_set_director_rate_request(const SetDirectorRateRequest& request);
Result<void> validate_inject_director_request(const InjectDirectorRequest& request);
Result<void> validate_recall_director_request(const RecallDirectorRequest& request);
Result<void> validate_get_director_state_request(const GetDirectorStateRequest& request);
Result<void> validate_list_director_injections_request(
    const ListDirectorInjectionsRequest& request);
Result<void> validate_list_director_recalls_request(
    const ListDirectorRecallsRequest& request);

// Canonical pre-command view (uninitialized=false fields set; timestamps absent).
DirectorState initial_director_state(const DirectorScope& scope, SessionId session);

// Pure transitions: validate the current state and command semantics, reject same-state
// no-ops, illegal transitions (paused_full -> paused_autonomy, step while running), and
// signed 64-bit counter overflow. They increment `revision`, set `initialized=true` and
// preserve scope/session; adapters stamp created_at_ms/updated_at_ms and persist.
Result<DirectorState> apply_director_pause(const DirectorState& current,
                                           DirectorMode target);
Result<DirectorState> apply_director_resume(const DirectorState& current);
Result<DirectorState> apply_director_step(const DirectorState& current,
                                          std::uint32_t count);
Result<DirectorState> apply_director_set_rate(const DirectorState& current,
                                              std::uint32_t rate_q16);
Result<DirectorState> apply_director_inject(const DirectorState& current);
Result<DirectorState> apply_director_recall(const DirectorState& current);

// True only when the target mode is one of the paused states.
bool legal_director_pause_target(DirectorMode mode) noexcept;

// ── Runtime turn ledger (F5++) ──────────────────────────────────────────────
//
// A director turn is a deterministic, immutable *intent snapshot*: it records how many
// autonomous beats an execution runtime should advance for a session at a given director
// state, and which injection/recall watermarks were visible when it was produced. It never
// mutates the timeline's committed_seq or any fact — the runtime executor consumes turns
// and drives the model separately. Turns are additive evidence and carry a signed command
// identity and canonical digest so replays are idempotent and divergent payloads conflict.

inline constexpr const char* director_action_tick = "director.tick";

struct DirectorTurnScope {
    DirectorScope scope;
    SessionId session;

    friend bool operator==(const DirectorTurnScope&, const DirectorTurnScope&) = default;
};

// Immutable ledger row. `seq` is the per-(tenant,world,session) monotone turn ordinal;
// `turns` is the bounded number of autonomous beats granted by this tick; `accumulator`
// is the carried Q16.16 fraction in [0, 65536); `ticks` is the quantized beats observed;
// `injection_watermark`/`recall_watermark` are the last consumed per-session seq values
// (0 = none consumed). mode/rate are snapshots taken at decision time.
struct DirectorTurn {
    DirectorTurnId turn_id;
    DirectorTurnScope ledger_scope;
    std::uint64_t seq{};
    DirectorMode mode{DirectorMode::running};
    std::uint32_t rate_q16{director_default_rate_q16};
    std::uint32_t ticks{};
    std::uint32_t turns{};
    std::uint64_t accumulator{};
    std::uint64_t injection_watermark{};
    std::uint64_t recall_watermark{};
    PrincipalId actor;
    CommandId command;
    cell::RequestDigest digest;
    std::int64_t created_at_ms{};

    friend bool operator==(const DirectorTurn&, const DirectorTurn&) = default;
};

struct DirectorTurnPage {
    std::vector<DirectorTurn> turns;
    bool truncated{};
};

// The tick command is the only runtime-ledger mutation. `ticks` is the quantized beat
// count observed by the caller (1..max_director_ticks); identity/digest are service-filled.
struct TickDirectorRequest {
    DirectorTurnScope ledger_scope;
    std::uint32_t ticks{1};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct DirectorTurnResult {
    DirectorTurn turn;
    bool replayed{};
};

struct GetDirectorTurnRequest {
    DirectorTurnScope ledger_scope;
    PrincipalId reader;
};

struct ListDirectorTurnsRequest {
    DirectorTurnScope ledger_scope;
    std::uint32_t limit{default_director_page_rows};
    std::optional<std::uint64_t> after_seq;
    PrincipalId reader;
};

// Pure decision algebra: given a director state snapshot, the previous accumulator and
// the observed beat count, compute the bounded turn grant and the carried remainder.
// running -> turns>0 per rate; paused_autonomy/paused_full -> zero turns (accumulator held).
// The burst cap clamps `turns` and saturates `accumulator`, keeping both bounded.
struct DirectorTurnDecision {
    std::uint32_t turns{};
    std::uint64_t accumulator{};
};

Result<DirectorTurnDecision> decide_director_turn(DirectorMode mode,
                                                   std::uint32_t rate_q16,
                                                   std::uint64_t previous_accumulator,
                                                   std::uint32_t ticks);

DirectorTurnId director_turn_id_for(const cell::CommandKey& key);
Result<cell::RequestDigest> digest_tick_director(const TickDirectorRequest& request);

Result<void> validate_director_turn_scope(const DirectorTurnScope& ledger_scope);
Result<void> validate_director_turn(const DirectorTurn& turn);
Result<void> validate_tick_director_request(const TickDirectorRequest& request);
Result<void> validate_get_director_turn_request(const GetDirectorTurnRequest& request);
Result<void> validate_list_director_turns_request(const ListDirectorTurnsRequest& request);

// ── Consumption cursor (F5+++) ──────────────────────────────────────────────
//
// The runtime executor consumes the two append-only ledgers of a session (turns from
// 0026, injections from 0023) and records how far it got in one mutable cursor:
// `turn_seq` is the last consumed turn sequence and `injection_seq` the last delivered
// injection sequence (0 = nothing consumed). The cursor only moves forward, never past
// the ledgers, and every accepted ack writes an immutable receipt holding the effect
// that command established, so a retry of the same command replays instead of
// advancing the cursor twice. Nothing here mutates the timeline committed_seq or
// consumes an injection as a side effect of reading.
//
// A pending read returns what sits strictly after the cursor, ascending and bounded.
// Recalled injections are excluded whether or not they were consumed: F5+ recalls mark
// committed timeline prefix positions, and an injection is not a timeline position, so
// `RecallDirectorInjectionRequest` is the explicit binding that makes "a recalled
// injection" addressable. Once bound it takes effect immediately on delivery.

inline constexpr const char* director_action_ack = "director.ack";
inline constexpr const char* director_action_recall_injection = "director.recall_injection";

// Mutable per-session head. No row exists until the first successful ack: `initialized=
// false`, revision 0 and both watermarks 0 is the canonical pre-ack view and is never
// materialized by a read.
struct DirectorCursor {
    DirectorTurnScope ledger_scope;
    std::uint64_t turn_seq{};
    std::uint64_t injection_seq{};
    std::uint64_t revision{};
    std::optional<std::int64_t> created_at_ms;
    std::optional<std::int64_t> updated_at_ms;
    bool initialized{};

    friend bool operator==(const DirectorCursor&, const DirectorCursor&) = default;
};

// Immutable receipted effect of one ack: the watermarks the command left behind and
// the cursor revision immediately after it. The cursor head keeps moving; this does not.
struct DirectorCursorAck {
    DirectorTurnScope ledger_scope;
    std::uint64_t turn_seq{};
    std::uint64_t injection_seq{};
    std::uint64_t cursor_revision{};
    PrincipalId actor;
    CommandId command;
    cell::RequestDigest digest;
    std::int64_t created_at_ms{};

    friend bool operator==(const DirectorCursorAck&, const DirectorCursorAck&) = default;
};

// The ack command. Each watermark is optional: absent leaves that watermark untouched,
// and at least one must strictly advance. `turn_seq`/`injection_seq` are exact targets,
// never deltas. Identity/digest are service-filled.
struct AckDirectorRequest {
    DirectorTurnScope ledger_scope;
    std::optional<std::uint64_t> turn_seq;
    std::optional<std::uint64_t> injection_seq;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// `cursor` is the current head (also on replay); `ack` is the effect this command
// established, replayed from its receipt when `replayed` is true.
struct AckDirectorResult {
    DirectorCursor cursor;
    DirectorCursorAck ack;
    bool replayed{};
};

// One consistent pending snapshot: both lists hold only rows strictly after the cursor
// watermarks, ascending, each bounded by the same page limit with its own truncation
// flag. Recalled injections never appear.
struct DirectorPending {
    DirectorCursor cursor;
    DirectorTurnPage turns;
    DirectorInjectionPage injections;
};

// Recall bound to exactly one existing injection. A recalled injection is excluded
// from pending delivery whether or not it was already consumed.
struct DirectorInjectionRecall {
    DirectorRecallId recall_id;
    DirectorScope scope;
    SessionId session;
    std::uint64_t injection_seq{};
    std::string reason;
    PrincipalId actor;
    CommandId command;
    cell::RequestDigest digest;
    std::int64_t created_at_ms{};

    friend bool operator==(const DirectorInjectionRecall&, const DirectorInjectionRecall&) = default;
};

struct RecallDirectorInjectionRequest {
    DirectorScope scope;
    SessionId session;
    std::uint64_t injection_seq{};
    std::string reason;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// Additive ledger write, like a tick: the director head is not revised.
struct DirectorInjectionRecallResult {
    DirectorInjectionRecall recall;
    bool replayed{};
};

struct GetDirectorCursorRequest {
    DirectorTurnScope ledger_scope;
    PrincipalId reader;
};

// Bounded pending read. `after_turn_seq`/`after_injection_seq` are optional exclusive
// keyset anchors for paging through a large pending window without acking; they default
// to the cursor watermarks and may never point below them (consumed rows are not
// pending).
struct ListDirectorPendingRequest {
    DirectorTurnScope ledger_scope;
    std::uint32_t limit{default_director_page_rows};
    std::optional<std::uint64_t> after_turn_seq;
    std::optional<std::uint64_t> after_injection_seq;
    PrincipalId reader;
};

// Canonical pre-ack cursor (watermarks 0, revision 0, no timestamps).
DirectorCursor initial_director_cursor(const DirectorTurnScope& ledger_scope);

// Pure transition: validate the current cursor, reject an ack that names no watermark,
// would rewind (`director.cursor_behind`), moves nothing (`director.cursor_not_advanced`)
// or targets a sequence the ledgers do not hold yet (`director.cursor_beyond_ledger`).
// `latest_turn_seq`/`latest_injection_seq` are the ledgers' highest sequences (0 when
// empty). It increments `revision`, sets `initialized=true` and preserves the scope;
// adapters stamp created_at_ms/updated_at_ms and persist.
Result<DirectorCursor> advance_director_cursor(const DirectorCursor& current,
                                               const std::optional<std::uint64_t>& turn_seq,
                                               const std::optional<std::uint64_t>& injection_seq,
                                               std::uint64_t latest_turn_seq,
                                               std::uint64_t latest_injection_seq);

Result<cell::RequestDigest> digest_ack_director(const AckDirectorRequest& request);
Result<cell::RequestDigest> digest_recall_director_injection(
    const RecallDirectorInjectionRequest& request);

Result<void> validate_director_cursor(const DirectorCursor& cursor);
Result<void> validate_director_cursor_ack(const DirectorCursorAck& ack);
Result<void> validate_director_injection_recall(const DirectorInjectionRecall& recall);

Result<void> validate_ack_director_request(const AckDirectorRequest& request);
Result<void> validate_recall_director_injection_request(
    const RecallDirectorInjectionRequest& request);
Result<void> validate_get_director_cursor_request(const GetDirectorCursorRequest& request);
Result<void> validate_list_director_pending_request(const ListDirectorPendingRequest& request);

// ── Injection -> memory translation (F5++++) ───────────────────────────────
//
// Every committed director injection is also an immutable episode for the injecting
// principal. The inject transaction appends one translation row in the same transaction
// as the injection (no orphan or lost intent): `translation_id` derives from the
// injection id, `memory` derives from the translation id, and `memory_command` is a
// deterministic memory command id that keeps the original inject command timestamp.
// Reconciliation (`apply`) is idempotent per translation: it issues the existing F3
// memory command to put a candidate revision in scope {tenant, world, owner, persona,
// session} where owner and persona both name the injecting principal, records the
// resulting `candidate_revision` on success, blocks deterministic rejections
// (retryable) and leaves ambiguous COMMITs pending for the next attempt. It never
// mutates the injection, the timeline committed_seq or any fact.

enum class DirectorMemoryTranslationStatus : std::uint8_t {
    pending = 1,
    applied = 2,
    blocked = 3,
};
const char* director_memory_translation_status_name(
    DirectorMemoryTranslationStatus status) noexcept;
std::optional<DirectorMemoryTranslationStatus> director_memory_translation_status_from_name(
    std::string_view name) noexcept;

struct DirectorMemoryTranslation {
    DirectorMemoryTranslationId translation_id;
    DirectorInjectionId injection_id;
    DirectorScope scope;
    SessionId session;
    std::uint64_t injection_seq{};
    DirectorInjectionKind kind{DirectorInjectionKind::narration};
    // Memory scope owner and persona: both are the injection's authenticated actor.
    PrincipalId owner;
    MemoryId memory;
    // Original inject command and digest (immutable provenance).
    CommandId command;
    cell::RequestDigest digest;
    // Deterministic memory.revision.put command id for this translation.
    CommandId memory_command;
    DirectorMemoryTranslationStatus status{DirectorMemoryTranslationStatus::pending};
    std::string error_code;
    std::optional<std::uint64_t> candidate_revision;
    std::int64_t created_at_ms{};
    std::int64_t updated_at_ms{};
    std::optional<std::int64_t> applied_at_ms;

    friend bool operator==(const DirectorMemoryTranslation&,
                           const DirectorMemoryTranslation&) = default;
};

struct ListDirectorMemoryTranslationsRequest {
    DirectorScope scope;
    SessionId session;
    std::optional<DirectorMemoryTranslationStatus> status;
    std::uint32_t limit{default_director_memory_translation_page};
    std::optional<DirectorMemoryTranslationId> after_translation;
    PrincipalId reader;
};

struct DirectorMemoryTranslationPage {
    std::vector<DirectorMemoryTranslation> translations;
    bool truncated{};
};

// Tenant-wide reconciliation batch request. Only translations whose world is active and
// where the actor currently holds `perm_director` are eligible; other pending rows are
// left untouched for an authorized operator.
struct PrepareDirectorMemoryTranslationsRequest {
    cell::TenantId tenant;
    std::uint32_t limit{max_director_memory_translation_batch};
    bool retry_blocked{false};
    PrincipalId actor;
};

struct DirectorMemoryTranslationWork {
    DirectorMemoryTranslation translation;
    // Body of the referenced immutable injection, joined under the same snapshot.
    std::string text;
};

struct DirectorMemoryTranslationBatch {
    std::vector<DirectorMemoryTranslationWork> items;
    bool truncated{};
};

struct CompleteDirectorMemoryTranslationRequest {
    cell::TenantId tenant;
    DirectorMemoryTranslationId translation;
    bool applied{false};
    std::optional<std::uint64_t> candidate_revision;
    // Required machine error code when `applied` is false.
    std::string error_code;
};

struct DirectorMemoryTranslationCompletion {
    DirectorMemoryTranslation translation;
    bool replayed{};
};

DirectorMemoryTranslationId director_memory_translation_id_for(
    const DirectorInjectionId& injection_id);
MemoryId director_memory_id_for(const DirectorMemoryTranslationId& translation_id);
CommandId director_memory_command_id_for(const DirectorMemoryTranslationId& translation_id,
                                         const CommandId& injection_command);

Result<void> validate_director_memory_translation(
    const DirectorMemoryTranslation& translation);
Result<void> validate_list_director_memory_translations_request(
    const ListDirectorMemoryTranslationsRequest& request);
Result<void> validate_prepare_director_memory_translations_request(
    const PrepareDirectorMemoryTranslationsRequest& request);
Result<void> validate_complete_director_memory_translation_request(
    const CompleteDirectorMemoryTranslationRequest& request);

// ── World-level batch director control (F5+++++) ───────────────────────────
//
// A batch command applies one control action (pause/resume/step) to an explicit bounded
// set of sessions of one world in one transaction. Sessions are canonicalized by
// ascending id for digest and lock order; duplicates are rejected. Every target keeps
// its existing state machine, world permission/lifecycle and seal checks, and gets a
// deterministic per-session command id. The batch receipt and its immutable per-session
// outcome snapshots are audit evidence; replay returns the original snapshots and never
// re-applies the transitions. The three actions are separate signed director.batch_*
// commands over the deterministic (tenant, world) control resource.

enum class DirectorBatchAction : std::uint8_t { pause = 1, resume = 2, step = 3 };
const char* director_batch_action_name(DirectorBatchAction action) noexcept;
std::optional<DirectorBatchAction> director_batch_action_from_name(
    std::string_view name) noexcept;

struct DirectorBatch {
    DirectorBatchId batch_id;
    DirectorScope scope;
    DirectorBatchAction action{DirectorBatchAction::pause};
    std::optional<DirectorMode> mode;
    std::optional<std::uint32_t> step_count;
    PrincipalId actor;
    CommandId command;
    cell::RequestDigest digest;
    std::uint32_t session_count{};
    std::int64_t created_at_ms{};

    friend bool operator==(const DirectorBatch&, const DirectorBatch&) = default;
};

struct DirectorBatchItem {
    DirectorBatchId batch_id;
    DirectorScope scope;
    std::uint32_t ordinal{};
    SessionId session;
    CommandId command;
    DirectorState state;

    friend bool operator==(const DirectorBatchItem&, const DirectorBatchItem&) = default;
};

struct BatchDirectorRequest {
    DirectorScope scope;
    DirectorBatchAction action{DirectorBatchAction::pause};
    // Pause target only (must be paused_autonomy or paused_full).
    DirectorMode mode{DirectorMode::paused_autonomy};
    // Step count only (1..16).
    std::uint32_t step_count{};
    std::vector<SessionId> sessions;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct DirectorBatchResult {
    DirectorBatch batch;
    std::vector<DirectorBatchItem> items;
    bool replayed{};
};

struct DirectorBatchView {
    DirectorBatch batch;
    std::vector<DirectorBatchItem> items;
};

struct GetDirectorBatchRequest {
    DirectorScope scope;
    DirectorBatchId batch;
    PrincipalId reader;
};

struct ListDirectorBatchesRequest {
    DirectorScope scope;
    std::uint32_t limit{default_director_batch_page_rows};
    std::optional<DirectorBatchId> after_batch;
    PrincipalId reader;
};

struct DirectorBatchPage {
    std::vector<DirectorBatch> batches;
    bool truncated{};
};

DirectorBatchId director_batch_id_for(const cell::CommandKey& key);
CommandId director_batch_item_command_id_for(const CommandId& batch_command,
                                             const DirectorBatchId& batch_id,
                                             SessionId session);
// Sorts a validated (unique, non-nil) session list by ascending 16-byte id. Digest and
// storage both use this canonical order.
std::vector<SessionId> canonical_director_batch_sessions(
    const std::vector<SessionId>& sessions);
Result<cell::RequestDigest> digest_batch_director(const BatchDirectorRequest& request);
Result<void> validate_batch_director_request(const BatchDirectorRequest& request);
Result<void> validate_director_batch(const DirectorBatch& batch);
Result<void> validate_director_batch_item(const DirectorBatchItem& item);
Result<void> validate_get_director_batch_request(const GetDirectorBatchRequest& request);
Result<void> validate_list_director_batches_request(
    const ListDirectorBatchesRequest& request);

} // namespace oly::director
