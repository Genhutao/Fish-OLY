// OLY · app: F5++++++ bounded autonomy executor worker.
//
// The persisted director control plane (F5+), immutable turn ledger (F5++), consumption
// cursor (F5+++) and the executor run checkpoint together describe what an autonomous
// session should do next; this worker is the runtime that actually closes the loop:
//
//   active session -> director.tick (running only) -> pending turn intent
//     -> submit one pure-text model task for the active step (durable command)
//     -> observe the Cell receipt until terminal
//     -> committed: advance the session timeline to the committed stream head
//     -> next step or director.ack of the consumed turn + injection watermark
//
// Every side effect is idempotent: tick/ack/advance command ids are deterministic per
// logical operation and the step command identity is persisted in an optimistic CAS
// checkpoint before the task is submitted, so retries and restarts reuse the same
// command instead of issuing a second model request. A paused session (any paused
// director mode) never ticks and never executes pending turns until it resumes. Only
// active timeline sessions of one configured world are visited per sweep; sealed
// sessions are skipped by the active filter.
//
// Stream binding and failure semantics:
//   * a lineage session is executed against the Cell stream whose StreamId bytes equal
//     the session id bytes; no stream is created implicitly. Sessions whose stream is
//     missing, not in the configured text-task partition, or not readable/writable by
//     the actor are skipped without side effects and never flap server readiness;
//   * a terminally non-committed model task is retried with a fresh step command up to
//     `max_step_attempts` total attempts. Once exhausted, the checkpoint parks in
//     `failed` and the turn is NOT acked, so pending turns/injections are never silently
//     consumed by a failure; an operator recovers it through retry_director_autonomy_run
//     (HTTP POST .../director/autonomy/retry) which resets it to 'none' under CAS;
//   * each new step prompt carries up to four recent `model.text.completed` outputs from
//     the session stream (best-effort context) plus pending injections up to the turn's
//     injection watermark, and up to `memory_recall_limit` recalled F3 memories from the
//     exact scope (tenant, world, owner=actor, persona=actor, session) (best-effort
//     context: recall errors never block a step and never burn a model attempt);
//   * when a step's model receipt commits, its output is written back as an F3 episode
//     memory in the same exact scope BEFORE the step is finished or the turn is acked
//     (`memory_writeback`, default on). The memory id and command derive deterministically
//     from (tenant, world, session, actor, turn_seq, step_index), so a retry replays the
//     same memory command exactly once. A transient memory error leaves the step
//     `submitted` (no ack, no lost output); an unconfigured memory store skips silently;
//     deterministic rejections count separately and never stall the turn.
//
// The worker never uses the checkpoint as the source of truth for the task outcome (the
// Cell receipt is the authority) and never turns an ambiguous COMMIT into a definite
// failure: unknown observations count separately and are retried on the next sweep.
#pragma once

#include "oly/cell_svc/cell_service.hpp"
#include "oly/core/result.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace oly::app {

enum class AutonomyMemoryVisibility : std::uint8_t {
    exact_session = 1,
    lineage_chain = 2,
    persona_sessions = 3,
};

enum class AutonomyMemoryContextMode : std::uint8_t {
    ephemeral = 1,
    pinned_turn = 2,
};

const char* autonomy_memory_visibility_name(AutonomyMemoryVisibility v) noexcept;
std::optional<AutonomyMemoryVisibility> autonomy_memory_visibility_from_name(
    std::string_view name) noexcept;
const char* autonomy_memory_context_mode_name(AutonomyMemoryContextMode m) noexcept;
std::optional<AutonomyMemoryContextMode> autonomy_memory_context_mode_from_name(
    std::string_view name) noexcept;

struct AutonomyWorkerOptions {
    cell::TenantId tenant;
    world::WorldId world;
    PrincipalId actor;
    std::chrono::milliseconds interval{5000};
    // Quantized beats handed to one director.tick call (1..16). With the minimum
    // Q16.16 rate 0.25 four beats always grant at least one turn.
    std::uint32_t ticks_per_beat{4};
    // Active sessions visited per sweep (1..64); a rotating keyset cursor visits the
    // whole world fairly across sweeps.
    std::uint32_t sessions_per_tick{8};
    // Pending snapshot page bound (1..256); also bounds how many pending injections
    // feed one step prompt.
    std::uint32_t pending_limit{64};
    // Requested per-task output byte ceiling (1..65536); clamped to the service limit.
    std::uint32_t max_output_bytes{2048};
    // Total attempts (1..8, default 3) for one model step before parking in 'failed'.
    std::uint32_t max_step_attempts{3};
    // Recalled F3 memory blocks per step prompt (0..8, default 4). 0 disables memory
    // context; an unconfigured memory store is skipped without counting a failure.
    std::uint32_t memory_recall_limit{4};
    // Write each committed step output back into the exact-scope F3 memory as an episode
    // before the step completes (default on). With no memory store configured the write
    // is skipped silently; transient write errors keep the step pending for retry.
    bool memory_writeback{true};
    // Cross-session / cross-turn recall strategy switches (defaults reproduce the
    // original exact-session lexical ephemeral prompt byte-for-byte).
    AutonomyMemoryVisibility memory_visibility{AutonomyMemoryVisibility::exact_session};
    memory::MemoryRecallMode memory_recall_mode{memory::MemoryRecallMode::lexical};
    memory::MemoryVectorConsistency memory_vector_consistency{
        memory::MemoryVectorConsistency::best_effort};
    // ephemeral: query the live corpus on every step; pinned_turn: materialize/reuse an
    // immutable RMContext ledger snapshot keyed by (session, turn, policy) so retries
    // and fail-over instances on other processes replay the exact same recalled items
    // subject to current forget/expiry/share redaction.
    AutonomyMemoryContextMode memory_context_mode{AutonomyMemoryContextMode::ephemeral};
    std::int64_t memory_context_ttl_ms{15 * 60 * 1000};
    std::function<void(std::chrono::microseconds)> on_tick;
};

struct AutonomyTickResult {
    std::uint32_t sessions_scanned{};
    std::uint32_t beats_issued{};
    std::uint32_t beats_replayed{};
    std::uint32_t steps_submitted{};
    std::uint32_t steps_with_memory{};
    std::uint32_t steps_waiting{};
    std::uint32_t steps_committed{};
    std::uint32_t steps_remembered{};
    std::uint32_t steps_retried{};
    std::uint32_t steps_failed{};
    std::uint32_t turns_acked{};
    std::uint32_t skipped{};
    std::uint32_t unknown{};
    std::uint32_t failed{};
    std::uint32_t recall_failures{};
    std::uint32_t memory_write_failures{};
    std::uint32_t memory_write_rejections{};
    bool scan_failed{};
};

// Low-cardinality operator alert code, or nullptr when the sweep is nominal. Never
// carries session ids, stream ids or payloads.
const char* autonomy_alert_code(const AutonomyTickResult& result) noexcept;

struct AutonomyWorkerDiagnostics {
    std::uint64_t ticks{};
    std::uint64_t sessions_scanned{};
    std::uint64_t beats_issued{};
    std::uint64_t beats_replayed{};
    std::uint64_t steps_submitted{};
    std::uint64_t steps_with_memory{};
    std::uint64_t steps_waiting{};
    std::uint64_t steps_committed{};
    std::uint64_t steps_remembered{};
    std::uint64_t steps_retried{};
    std::uint64_t steps_failed{};
    std::uint64_t turns_acked{};
    std::uint64_t skipped{};
    std::uint64_t unknown{};
    std::uint64_t failed{};
    std::uint64_t recall_failures{};
    std::uint64_t memory_write_failures{};
    std::uint64_t memory_write_rejections{};
    std::uint64_t scan_failures{};
    AutonomyTickResult last;

    bool degraded() const noexcept { return last.scan_failed || last.failed > 0; }
};

Result<void> validate_autonomy_worker_options(const AutonomyWorkerOptions& options);

class AutonomyWorker final {
public:
    AutonomyWorker(std::shared_ptr<cell_svc::CellService> service,
                   AutonomyWorkerOptions options);
    ~AutonomyWorker();
    AutonomyWorker(const AutonomyWorker&) = delete;
    AutonomyWorker& operator=(const AutonomyWorker&) = delete;

    // Starts one background thread that sweeps once immediately and then every interval.
    Result<void> start();
    void stop();
    bool running() const noexcept;

    // One synchronous bounded sweep. Safe without start(); sweeps are serialized.
    AutonomyTickResult run_once();

    // Thread-safe cumulative counters and last-sweep snapshot for readiness probes and
    // operator diagnostics. Never blocks on an in-flight sweep.
    AutonomyWorkerDiagnostics diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::app
