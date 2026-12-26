// OLY · director: F5++++++ autonomy executor run state and deterministic helpers.
//
// The turn ledger (F5++) records immutable intents, the consumption cursor (F5+++)
// records what has been consumed, and this module describes the executor's own
// optimistic checkpoint per session: which immutable turn is being worked through,
// which bounded step is active and which fresh command identity was reserved for that
// step's pure-text model task. The checkpoint is not the source of truth for the task
// outcome (the Cell receipt is); it only lets retries and restarts reuse the same
// command instead of creating a second model request.
//
// Everything in this header is pure: vocabulary, shape validation, deterministic
// command identities for executor-driven director operations and the deterministic
// prompt assembly. Storage, locks and world permissions stay in the adapter.
#pragma once

#include "oly/director/director.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace oly::director {

inline constexpr std::uint32_t max_director_autonomy_ticks_per_beat = 16;
inline constexpr std::uint32_t max_director_autonomy_turns = 16;
inline constexpr std::uint32_t max_director_autonomy_attempts = 8;
inline constexpr std::size_t max_director_autonomy_prior_outputs = 4;
inline constexpr std::size_t max_director_autonomy_memories = 8;
inline constexpr std::size_t max_director_autonomy_prompt_bytes = 64 * 1024;
inline constexpr std::size_t max_director_autonomy_error_chars = 64;
// Step output -> F3 memory write-back constants (D-AUTO-9): committed step outputs become
// episode candidates with the same confidence/importance as director injections and an
// inducer version distinct from `director.inject.v1`, so provenance stays attributable.
inline constexpr double director_autonomy_memory_confidence = 1.0;
inline constexpr double director_autonomy_memory_importance = 0.5;
inline constexpr std::string_view director_autonomy_memory_inducer_version =
    "director.autonomy.step.v1";

// `none` = the active step has no reserved command yet (`step_attempts` carries the
// failed attempts already spent on this step); `submitted` = a fresh command was
// persisted and must be observed/submitted idempotently; `failed` = the step exhausted
// its attempt budget on terminal non-commits and parks the turn (no cursor ack, so the
// turn and its injections are never silently consumed) until an explicit retry resets it.
enum class AutonomyStepState : std::uint8_t { none = 1, submitted = 2, failed = 3 };
const char* autonomy_step_state_name(AutonomyStepState state) noexcept;
std::optional<AutonomyStepState> autonomy_step_state_from_name(std::string_view name) noexcept;

// One mutable head per (tenant, world, session). revision 0 is the canonical default
// (no active turn, step none) returned by reads without materializing a row; every
// stored or saved head has revision >= 1. Timestamps are store-assigned database time.
struct DirectorAutonomyRun {
    DirectorTurnScope ledger_scope;
    std::uint64_t revision{};
    std::optional<DirectorTurnId> active_turn;
    std::uint64_t active_turn_seq{};
    std::int64_t active_turn_created_at_ms{};
    std::uint32_t active_turn_turns{};
    std::uint64_t active_turn_injection_watermark{};
    std::uint32_t active_step{};
    std::uint32_t step_attempts{};
    AutonomyStepState step_state{AutonomyStepState::none};
    CommandId step_command;
    std::string step_error;
    std::optional<std::int64_t> created_at_ms;
    std::optional<std::int64_t> updated_at_ms;

    friend bool operator==(const DirectorAutonomyRun&, const DirectorAutonomyRun&) = default;
};

struct GetAutonomyRunRequest {
    DirectorTurnScope ledger_scope;
    PrincipalId reader;
};

// Optimistic CAS save: expected_revision 0 inserts revision 1 (conflict when a row
// already exists); expected_revision N > 0 updates only the row whose stored revision
// equals N, advancing it to N + 1. `next.revision` and timestamps are assigned by the
// store. A conflict is `director.autonomy_conflict`.
struct SaveAutonomyRunRequest {
    DirectorTurnScope ledger_scope;
    std::uint64_t expected_revision{};
    DirectorAutonomyRun next;
    PrincipalId actor;
};

Result<void> validate_director_autonomy_run(const DirectorAutonomyRun& run);
Result<void> validate_get_autonomy_run_request(const GetAutonomyRunRequest& request);
Result<void> validate_save_autonomy_run_request(const SaveAutonomyRunRequest& request);

// Deterministic command identities for executor-driven director operations. The first
// six bytes carry `timestamp_ms` as the ULID time prefix; the remaining ten bytes are a
// domain-separated SHA-256 over the scope, session and explicit arguments. The same
// logical operation therefore maps to one command across retries and across executors,
// so duplicate ticks/acks/advances converge on the existing receipt instead of
// applying twice. Out-of-range timestamps yield a nil command id.
CommandId director_autonomy_tick_command(const DirectorScope& scope, SessionId session,
                                         std::uint64_t expected_turn_seq,
                                         std::int64_t timestamp_ms);
CommandId director_autonomy_ack_command(const DirectorScope& scope, SessionId session,
                                        std::uint64_t turn_seq, std::uint64_t injection_seq,
                                        std::int64_t timestamp_ms);
CommandId director_autonomy_advance_command(const DirectorScope& scope, SessionId session,
                                            std::uint64_t target_seq,
                                            std::int64_t timestamp_ms);

// Deterministic F3 memory identities for one autonomy step output. The memory id derives
// from (tenant, world, session, actor, turn_seq, step_index) under a dedicated domain so
// one logical step maps to exactly one episode memory; the memory command keeps
// `timestamp_ms` (the active turn creation time) as its ULID time prefix and appends the
// same tuple under its own domain. None of the executor's own command domains collide.
// Nil scope/session/actor, turn_seq 0/out of range, step_index >= 16 or an out-of-range
// timestamp yield a nil id/command respectively.
MemoryId director_autonomy_step_memory_id(const DirectorScope& scope, SessionId session,
                                          PrincipalId actor, std::uint64_t turn_seq,
                                          std::uint32_t step_index);
CommandId director_autonomy_step_memory_command(const DirectorScope& scope, SessionId session,
                                                PrincipalId actor, std::uint64_t turn_seq,
                                                std::uint32_t step_index,
                                                std::int64_t timestamp_ms);

struct AutonomyPrompt {
    std::string text;
    std::uint32_t memories_included{};
    std::uint32_t prior_outputs_included{};
    std::uint32_t injections_included{};
    bool memories_truncated{};
    bool prior_outputs_truncated{};
    bool injections_truncated{};
};

// Deterministic step prompt: a fixed instruction line, then up to
// `max_director_autonomy_memories` recalled memory contents (best-scored first, as
// `[memory] <content>` blocks), then up to `max_director_autonomy_prior_outputs` most
// recent prior model outputs (in chronological order, taken from `prior_outputs`), then
// every pending injection in ascending seq order whose seq is strictly above
// `after_injection_seq` and at or below `through_injection_seq`. An item that would push
// the text past `max_director_autonomy_prompt_bytes` is skipped together with the rest
// of its section (memory overflow sets memories_truncated and stops memories only;
// prior-output overflow sets prior_outputs_truncated and stops prior outputs only;
// injection overflow sets injections_truncated); bodies are never cut and UTF-8 stays
// valid. Out-of-order, empty or oversized input is rejected.
Result<AutonomyPrompt> build_director_autonomy_prompt(
    std::span<const DirectorInjection> pending_injections,
    std::uint64_t after_injection_seq, std::uint64_t through_injection_seq,
    std::span<const std::string_view> prior_outputs = {},
    std::span<const std::string_view> recalled_memories = {});

} // namespace oly::director
