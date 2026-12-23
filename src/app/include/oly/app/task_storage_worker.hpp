// Assembly-owned fixed blocking-storage lane. This is infrastructure, not a model executor.
#pragma once

#include <oly/cell_svc/task_runner.hpp>
#include <oly/cell_pg/postgres_store.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>

namespace oly::app {

using TaskStoreFactory = std::function<Result<std::unique_ptr<cell::TaskStore>>() >;
// Opens an independent single-slot PostgreSQL store ON the worker lane.
TaskStoreFactory make_task_postgres_store_factory(cell::PostgresStoreOptions options);

struct TaskStorageWorkerOptions {
    cell_svc::TaskRunnerOptions runner;
    bool require_result_journal{true}; // legacy fake stores must opt out explicitly
    std::size_t control_capacity{32}; // cancellation commands; tick/barriers have separate slots
    std::chrono::milliseconds pump_interval{10};
    // Optional non-blocking observer invoked after each storage-lane pump with its wall
    // duration (steady clock). Runs on the storage lane; exceptions are swallowed.
    std::function<void(std::chrono::microseconds)> on_pump;
    // Optional deterministic test clock. Called exclusively on the storage lane.
    std::function<cell::UnixMillis()> clock;
    bool require_install_candidates{}; // opt-in schema-7 readiness; legacy mode remains available
    // Either this or runner.successor_recovery enables schema-10 readiness and requires
    // journal + candidates. Merely exposing the successor ports never enables recovery.
    bool require_successor_recovery{};
    // Explicit opt-in command deadline convergence on the storage lane. When enabled the
    // opened store must implement cell::CommandExpiryStore and the sweep runs on the
    // storage lane at expiry_interval while running (never while quiescing or stopping).
    bool expire_due_commands{false};
    std::int64_t expiry_retention_ms{}; // must be > 0 when enabled
    std::uint32_t max_expiries_per_pump{8}; // 1..64 when enabled
    std::chrono::milliseconds expiry_interval{1000}; // 1..3600000 ms when enabled
};

enum class TaskStorageState { created, starting, running, quiescing, stopped, failed };
enum class TaskStorageAdmission { accepted, coalesced, full, closed };

// Stable operator alert code for a degraded command-expiry sweep outcome, or nullptr
// when the outcome is nominal (including evidence-bearing reconciliation marks, which
// are reported separately through CommandExpiryReport::reconciliation_marked).
const char* task_command_expiry_alert_code(const cell::CommandExpiryOutcome& outcome) noexcept;

enum class PreventedRootState { empty, queued, executing, retained, failed, closed, confirmed };

namespace detail {
// The host shutdown slot owns this object before admission. Only the lane writes
// the handoff, then publishes retained with release ordering. No completion future
// owns the result, and no worker lock is needed for the host's filesystem work.
struct PreventedRootTransfer {
    cell::TaskResultKey key;
    cell::InstallCandidateRef candidate;
    CommandId handoff_id;
    cell_svc::TaskRunnerHandoff handoff;
    std::atomic<PreventedRootState> state{PreventedRootState::empty};
};
} // namespace detail

struct TaskStorageSnapshot {
    TaskStorageState state{TaskStorageState::created};
    bool quiesced{}; // acknowledged by runner, not merely requested
    bool lane_exited{};
    std::size_t queued_controls{};
    std::size_t in_flight{};
    std::size_t pending_results{};
    std::size_t pending_recoveries{};
    std::uint64_t pumps{};
    std::uint64_t ticks_coalesced{};
    std::uint64_t controls_rejected{};
    std::uint64_t completed{};
    std::uint64_t unknown{}; // persisted/observed unknown is NOT successful business completion
    std::uint64_t commands_expired{};
    std::uint64_t command_expiries_marked{};
    std::uint64_t command_expiry_errors{}; // unknown/not-committed outcomes, retried next pump
    bool journal_available{};
    std::size_t retained_outstanding{}; // last journal page, not a global count
    std::uint64_t journal_retained{}, journal_retried{}, retained_scanned{}, revalidated{};
    Error last_error; // diagnostics bounded to 128 code / 256 message bytes
};

struct TaskStorageStopReport {
    TaskStorageSnapshot final;
    bool locally_drained{}; // no local claims/results; says nothing about durable ready/unknown
    bool deadline_reached{};
    std::size_t abandoned_controls{};
    cell_svc::TaskRunnerHandoff handoff;
    cell_svc::TaskResultFlushStats journal_flush;
};

class TaskStorageWorker final {
public:
    using Clock = std::chrono::steady_clock;
    using StopFuture = std::shared_future<TaskStorageStopReport>;

    // Executor must implement TaskExecutor bounded completion/progress/publication
    // contract. Shutdown closes publication and drains <= completion_capacity entries
    // before destroying executor/store on the storage lane.
    // Optional factory runs on the storage lane AFTER the store opens and BEFORE the
    // readiness probe, so a business revalidator can bind to that lane-owned store.
    using TaskRevalidatorFactory = std::function<std::unique_ptr<cell_svc::TaskResultRevalidator>(
        cell::TaskStore&, const cell_svc::TaskRunnerOptions&)>;
    TaskStorageWorker(TaskStorageWorkerOptions options, TaskStoreFactory store_factory,
                      std::unique_ptr<cell_svc::TaskExecutor> executor,
                      std::unique_ptr<cell_svc::TaskResultRevalidator> revalidator = nullptr,
                      TaskRevalidatorFactory revalidator_factory = nullptr);
    // Requests immediate handoff and joins. May wait for the CURRENT blocking store call;
    // per-query timeouts do not bound a transaction, startup, join or overall shutdown.
    // Host MUST consume the owned handoff before destruction: retain stop()'s future,
    // or inspect stop_report_after_join() while the worker is still alive.
    // Final journal flush is bounded by max_in_flight retain attempts, on this lane.
    // Destruction without a retained future is NOT a durable delivery guarantee.
    ~TaskStorageWorker();
    TaskStorageWorker(const TaskStorageWorker&) = delete;
    TaskStorageWorker& operator=(const TaskStorageWorker&) = delete;

    Result<void> start(); // asynchronous startup; observe snapshot for ready/failure
    TaskStorageAdmission tick(cell::UnixMillis now);
    TaskStorageAdmission cancel(cell::StreamKey stream, cell::TaskId task,
                                cell::Generation generation, cell::UnixMillis now);
    bool quiesce(); // prioritized/coalesced barrier; cannot preempt an in-progress pump
    // Monotonic stop; repeated calls may only shorten the deadline. Deadline is checked
    // BETWEEN pumps. At expiry, transfer full known results and claim refs.
    StopFuture stop(Clock::time_point deadline);
    bool wait_until(Clock::time_point deadline) const; // observation only; never destroys state
    void join(); // lane termination only, NOT business completion; may block on storage
    // Nonblocking, allocation-free borrowed access to the published report, or the
    // report retained by the worker if publication failed. Null until join() completes
    // after lane termination (or stop() without start()); joining a created worker
    // alone does not expose a report. Repeated joins are safe. The const report stays
    // valid until worker destruction; copy any needed handoff before then. This does
    // not wait on or change stop()'s shared future, which may remain unready on failure.
    const TaskStorageStopReport* stop_report_after_join() const noexcept;
    TaskStorageSnapshot snapshot() const;

private:
    friend class TaskStorageHost;
    TaskStorageAdmission enqueue_prevented_root(
        const std::shared_ptr<detail::PreventedRootTransfer>& transfer,
        cell::PartitionId partition, cell::OwnerEpoch epoch);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::app
