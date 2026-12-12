// OLY · cell_svc: bounded durable-task runner over the Cell TaskStore.
//
// Concurrency/lifetime:
//  * This class owns no thread and no mutex. All methods must run on one assembly-owned
//    serial lane. Cancellation is a same-lane signal; if it originates elsewhere, the
//    assembly posts it into that lane.
//  * IMPORTANT: TaskStore is a blocking port (libpq). pump() MUST run on a dedicated,
//    fixed-size storage worker/lane provided by assembly, never directly on a reactor,
//    shuttle or other event-loop lane. The pump's own batch sizes and the executor's
//    non-blocking start/poll bound the work, but storage calls may still block that lane.
//    A truly non-blocking runner would require an async store adapter; this slice does not
//    claim one.
//  * The outbound boundary is persisted before executor.start. The executor is expected to
//    hand the request to its own fixed IO domain and return immediately; it must not perform
//    the blocking external call inline.
#pragma once

#include "oly/cell/store.hpp"

#include <cstdint>
#include <optional>
#include <vector>

namespace oly::cell_svc {

namespace cell = oly::cell;

struct TaskPreparation {
    enum class Kind { dispatch, retryable, rejected };
    Kind kind{Kind::retryable};
    cell::TaskDispatchIntent intent;
    // A rejected preparation must carry the complete business result batch so the caller
    // can converge it through install_result (receipt + task terminal in one transaction).
    cell::CommitBatch rejection;
    oly::Error reason;
};

struct TaskCompletion {
    enum class Kind { delivered, rejected, retryable, unknown };
    Kind kind{Kind::unknown};
    cell::TaskId task;
    cell::StreamKey stream;
    cell::Generation generation;
    // Required for delivered/rejected; validated by install_result under its guard.
    cell::CommitBatch result;
    oly::Error reason;
};

class TaskExecutor {
public:
    virtual ~TaskExecutor() = default;
    // Capacity gate checked before the runner claims more work. start() must accept once
    // has_capacity() was observed true on the same serial lane.
    virtual bool has_capacity() const noexcept = 0;
    // Pure/local preparation. No outbound request may occur here.
    virtual TaskPreparation prepare(const cell::TaskClaim& claim) = 0;
    // Non-blocking hand-off. Must not block the caller and must not call out inline.
    virtual void start(const cell::TaskClaim& claim, const cell::TaskDispatchIntent& intent) = 0;
    // Non-blocking drain. Returns at most `limit` completions and never waits.
    virtual std::uint32_t poll(std::vector<TaskCompletion>& out, std::uint32_t limit) = 0;
    virtual void request_cancel(const cell::StreamKey& stream, cell::TaskId task,
                                cell::Generation generation) noexcept = 0;
};

struct TaskRunnerOptions {
    cell::PartitionId partition;
    cell::OwnerEpoch owner_epoch;
    std::uint32_t max_claims_per_pump{8};        // claim_due limit upper bound
    std::uint32_t max_dispatches_per_pump{4};    // local prepare/begin/confirm budget
    std::uint32_t max_completions_per_pump{8};   // executor.poll limit upper bound
    std::uint32_t max_recoveries_per_pump{4};    // lease-expiry recovery budget
    std::uint32_t max_in_flight{4};              // simultaneous started dispatches
    std::uint32_t max_pending_recoveries{8};     // bounded unknown-commit waiters
    std::uint32_t max_idempotent_retries{1};     // same-attempt retry budget
    std::int64_t claim_lease_ms{30000};
    std::int64_t cancel_grace_ms{5000};
    std::int64_t recovery_retry_ms{1000};
};

struct TaskPumpStats {
    std::uint32_t claimed{};
    std::uint32_t started{};
    std::uint32_t completed{};
    std::uint32_t rejected{};
    std::uint32_t retried{};
    std::uint32_t install_retried{};
    std::uint32_t unknown{};
    std::uint32_t recovered{};
    std::uint32_t late_fenced{};
    std::uint32_t cancel_expired{};
    std::uint32_t errors{};
    std::uint32_t overload{};
    oly::Error last_error;
};

class TaskRunner final {
public:
    static Result<TaskRunner> open(TaskRunnerOptions options, cell::TaskStore& store,
                                   TaskExecutor& executor);

    TaskRunner(TaskRunner&&) noexcept = default;
    // Reference members cannot be assigned; this assignment is intentionally unavailable.
    TaskRunner& operator=(TaskRunner&&) noexcept = delete;
    TaskRunner(const TaskRunner&) = delete;
    TaskRunner& operator=(const TaskRunner&) = delete;

    // One bounded scheduler step. It claims at most max_claims_per_pump rows, prepares/
    // begins at most max_dispatches_per_pump, polls at most max_completions_per_pump.
    // Recovery performs at most one indexed scan and max_recoveries_per_pump total
    // recover_claim calls, shared by expired active claims, durable candidates and local
    // waiters. Local active polling and durable discovery alternate priority; active
    // polling rotates past failures and skips known results. A spent budget skips the scan.
    // Thus recovery uses <= 1 + max_recoveries_per_pump store operations per pump.
    // It never waits for external completion; TaskStore calls are blocking and require
    // a dedicated storage worker/lane.
    TaskPumpStats pump(cell::UnixMillis now);

    // Same-lane cancellation of an ACTIVE dispatch, scoped by stream/task/generation.
    // Returns false when that complete identity is not in flight. The signal never blocks;
    // expiry converges to persisted unknown unless a known result is awaiting installation.
    bool request_cancel(const cell::StreamKey& stream, cell::TaskId task,
                        cell::Generation generation, cell::UnixMillis now);

    std::size_t in_flight() const noexcept { return active_.size(); }
    std::size_t pending_recoveries() const noexcept { return pending_recoveries_.size(); }

private:
    struct ActiveDispatch {
        cell::TaskClaim claim;
        cell::TaskDispatchIntent intent;
        std::uint32_t retries{};
        std::optional<cell::UnixMillis> cancel_deadline;
        // A known result whose install_result hit a recoverable NotCommitted/UnknownCommit.
        // It stays in this bounded active slot and is retried by retry_pending_installs()
        // instead of being discarded or converted to an external-effect unknown.
        std::optional<TaskCompletion> pending_result;
    };
    struct PendingRecovery {
        cell::TaskClaimRef claim;
        cell::UnixMillis not_before;
        std::uint32_t attempts{};
    };

    TaskRunner(TaskRunnerOptions options, cell::TaskStore& store, TaskExecutor& executor);

    cell::TaskClaimRef claim_ref(const cell::TaskClaim& claim) const;
    void process_expired_active(cell::UnixMillis now, TaskPumpStats& stats,
                                std::uint32_t& budget);
    void scan_durable_recoveries(cell::UnixMillis now, TaskPumpStats& stats,
                                 std::uint32_t& budget);
    void process_pending_recoveries(cell::UnixMillis now, TaskPumpStats& stats,
                                    std::uint32_t& budget);
    void retry_pending_installs(TaskPumpStats& stats);
    void process_completions(cell::UnixMillis now, TaskPumpStats& stats);
    void process_cancellation_deadlines(cell::UnixMillis now, TaskPumpStats& stats);
    void process_claim(const cell::TaskClaim& claim, cell::UnixMillis now,
                       TaskPumpStats& stats);
    void handle_retry(cell::TaskClaimRef claim, cell::UnixMillis not_before,
                      TaskPumpStats& stats);
    void handle_boundary_unknown(cell::TaskClaimRef claim, cell::UnixMillis not_before,
                                 TaskPumpStats& stats);
    void mark_active_unknown(std::size_t index, cell::UnixMillis now, TaskPumpStats& stats);
    void erase_active(std::size_t index);

    TaskRunnerOptions options_;
    cell::TaskStore& store_;
    TaskExecutor& executor_;
    std::vector<ActiveDispatch> active_;
    std::vector<PendingRecovery> pending_recoveries_;
    std::optional<cell::TaskRecoveryCursor> recovery_cursor_;
    std::size_t active_recovery_index_{};
    bool local_recovery_first_{};
};

} // namespace oly::cell_svc
