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
// 0, running mode, default rate, zero counters and absent timestamps is the canonical
// pre-command view and is never materialized by a read.
struct DirectorState {
    DirectorScope scope;
    SessionId session;
    DirectorMode mode{DirectorMode::running};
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

} // namespace oly::director
