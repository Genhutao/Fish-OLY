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
    // Bounded completion ownership contract (including stale/duplicate completions):
    // at most completion_capacity results may be queued or become publishable during
    // shutdown. Backpressure must prevent overflow; known results must never be dropped.
    static constexpr std::uint32_t completion_capacity = 64;
    // Non-blocking drain. Returns at most `limit` completions and never waits.
    // Caller supplies an empty out, or reserves at least limit
    // additional slots in a nonempty out. The runner always clears its reserved buffer.
    // Violating this precondition may throw before collection and is excluded from the
    // following progress guarantee.
    // On exception, ownership already appended to out stays with the caller. If any
    // completion remains publishable, an exceptional call MUST transfer at least one
    // completion to out. Empty output (even on exception) proves none remain ready.
    // After publication is closed by cancellation, every retained result is immediately
    // pollable: no hidden/deferred result may survive an empty poll.
    virtual std::uint32_t poll(std::vector<TaskCompletion>& out, std::uint32_t limit) = 0;
    // Cancellation closes publication for this task before returning: preserve every
    // already-known completion for poll/handoff, and prevent later publication. A start
    // publishes at most one completion; a new start reopens that task publication gate.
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
    bool journal_required{}; // optional for direct legacy/test runners
    std::uint32_t max_retained_results_per_pump{4}; // one bounded journal page
    bool candidate_required{}; // opt-in immutable candidate gate; requires journal + schema 7
    // Requires both gates and schema 10. Only explicitly activated successors qualify.
    bool successor_recovery{};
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
    // Candidate mode counts a successfully validated fresh proposal taken into ownership;
    // adopting a saved candidate without calling the revalidator contributes zero.
    std::uint32_t journal_retained{}, journal_retried{}, retained_scanned{}, revalidated{};
    std::uint32_t retained_outstanding{}; // last bounded page; not a total journal count
    oly::Error last_error;
};

// Exact candidate linkage for a saved successor proposal; the original journal and
// successor batch remain owned once by TaskKnownResult's existing evidence fields.
struct TaskInstallSuccessorBinding {
    cell::InstallCandidateRef predecessor;
    cell::InstallCandidateRef successor;

    bool valid() const noexcept {
        return !predecessor.id.is_nil() && !predecessor.batch_digest.is_nil() &&
               !successor.id.is_nil() && !successor.batch_digest.is_nil() &&
               predecessor.id != successor.id && predecessor.batch_digest != successor.batch_digest;
    }
};

// Owned shutdown transfer. Known results must be installed/reconciled by the recipient;
// unresolved claims remain durable and must NEVER be blindly redispatched.
struct TaskKnownResult {
    cell::TaskClaim claim;
    cell::TaskDispatchIntent intent;
    TaskCompletion completion;
    // Runtime metadata excluded from the original-result codec payload.
    std::optional<cell::TaskResultRecord> journal_record;
    bool journal_confirmed{};
    // Exact fresh batch whose install may have committed; retain its complete identity
    // independently of the original external completion and original journal payload.
    std::optional<cell::CommitBatch> pending_install_confirmation;
    // True when completion is recovered evidence whose original CommitGuard must NOT be
    // installed directly. Only an explicit TaskResultRevalidator may produce an installable
    // batch; this flag also survives owned handoff transfer.
    bool requires_revalidation{};
    // Evidence only: exact predecessor reference plus the successor reference derived
    // from journal_record's full result key and pending_install_confirmation.
    std::optional<TaskInstallSuccessorBinding> successor_binding;
};
class TaskResultRevalidator {
public:
    virtual ~TaskResultRevalidator() = default;
    // Read CURRENT authority and complete business state. Nullopt keeps evidence outstanding.
    virtual Result<std::optional<cell::CommitBatch>> revalidate(const TaskKnownResult&) = 0;
};
struct TaskRunnerHandoff {
    oly::Error collection_error; // unresolved refs remain authoritative if final poll failed
    std::vector<TaskKnownResult> known_results;
    std::vector<cell::TaskClaimRef> unresolved_claims;
};

struct TaskResultFlushStats {
    std::uint32_t attempted{}, confirmed{}, failed{};
    oly::Error last_error;
};
// Explicit storage-lane operation; <= limit retain calls. Ownership stays in handoff.
TaskResultFlushStats flush_task_result_handoff(TaskRunnerHandoff&, cell::TaskResultJournal&,
                                              cell::OwnerEpoch, std::uint32_t limit);

class TaskRunner final {
public:
    static Result<TaskRunner> open(TaskRunnerOptions options, cell::TaskStore& store,
                                   TaskExecutor& executor,
                                   cell::TaskResultJournal* journal = nullptr,
                                   TaskResultRevalidator* revalidator = nullptr);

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

    // Same-lane, monotonic barrier: subsequent pumps cannot claim or retry outbound.
    void quiesce() noexcept { quiesced_ = true; }
    bool quiesced() const noexcept { return quiesced_; }
    void cancel_all(cell::UnixMillis now);
    std::size_t pending_results() const noexcept;
    bool locally_drained() const noexcept {
        return active_.empty() && pending_recoveries_.empty() && unprocessed_claims_.empty();
    }
    // Destructive, same-lane transfer; caller owns all returned results thereafter.
    // Requires the executor bounded/progress/publication contract above. No allocation
    // or storage calls: all transfer capacity was reserved by open().
    TaskRunnerHandoff take_handoff() noexcept;

    // Explicit storage-lane transfer of one exact, permanently prevented root.
    // Requires successor recovery and a current authoritative resolution. The caller
    // owns the returned evidence. No installation, fee release or file ack is implied.
    [[nodiscard]] Result<TaskKnownResult> take_prevented_root(
        const cell::TaskResultKey& key, const cell::InstallCandidateRef& expected);

    std::size_t in_flight() const noexcept { return active_.size(); }
    std::size_t pending_recoveries() const noexcept {
        return pending_recoveries_.size() + unprocessed_claims_.size();
    }

private:
    struct ActiveDispatch {
        cell::TaskClaim claim;
        cell::TaskDispatchIntent intent;
        std::uint32_t retries{};
        std::optional<cell::UnixMillis> cancel_deadline;
        // A known result awaiting journal confirmation or install_result reconciliation.
        // It stays in this bounded active slot and is retried by retry_pending_installs()
        // instead of being discarded or converted to an external-effect unknown.
        std::optional<TaskCompletion> pending_result;
        std::optional<cell::TaskResultRecord> journal_record;
        bool journal_confirmed{};
        bool result_retained{}; // recovery evidence prevents resend/free
        std::optional<cell::CommitBatch> pending_install_confirmation;
        bool requires_revalidation{}; // recovered evidence: never install its old guard
        // Reconstructed from the durable candidate scan; omitted from OLYC v1.
        bool candidate_installed{};
        bool candidate_retained{}; // exact saved candidate already observed/retained
        // Only a NEW, unowned prevented journal may enter discovery. A failed read
        // keeps that ownership distinct from a pre-existing root or live dispatch.
        bool discovering_successor{};
        std::optional<TaskInstallSuccessorBinding> successor_binding;
    };
    struct PendingRecovery {
        cell::TaskClaimRef claim;
        cell::UnixMillis not_before;
        std::uint32_t attempts{};
    };

    TaskRunner(TaskRunnerOptions options, cell::TaskStore& store, TaskExecutor& executor,
               cell::TaskResultJournal* journal, TaskResultRevalidator* revalidator);

    cell::TaskClaimRef claim_ref(const cell::TaskClaim& claim) const;
    void process_expired_active(cell::UnixMillis now, TaskPumpStats& stats,
                                std::uint32_t& budget);
    void scan_durable_recoveries(cell::UnixMillis now, TaskPumpStats& stats,
                                 std::uint32_t& budget);
    void process_pending_recoveries(cell::UnixMillis now, TaskPumpStats& stats,
                                    std::uint32_t& budget);
    bool install_pending(std::size_t index, TaskPumpStats& stats,
                         bool fresh_confirmation = false, bool fresh_proposal = false);
    enum class DiscoveryResult { pending, absent, confirmed };
    DiscoveryResult discover_successor(std::size_t index, TaskPumpStats& stats);
    void bind_successor(ActiveDispatch&, cell::TaskInstallSuccessorDiscovery&&) noexcept;
    bool install_successor(std::size_t index, TaskPumpStats& stats);
    static TaskKnownResult move_known_result(ActiveDispatch& item) noexcept;
    void release_candidate(std::size_t index, const cell::TaskClaimRef& ref) noexcept;
    void finish_candidate(std::size_t index, TaskPumpStats& stats);
    void scan_successors(TaskPumpStats& stats);
    void scan_install_candidates(TaskPumpStats& stats);
    void scan_retained_results(TaskPumpStats& stats);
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
    void retain_polled_results() noexcept;

    TaskRunnerOptions options_;
    cell::TaskStore& store_;
    TaskExecutor& executor_;
    cell::TaskResultJournal* journal_{};
    cell::TaskInstallCandidateStore* candidate_store_{};
    cell::TaskInstallCandidateLookup* candidate_lookup_{};
    cell::TaskInstallSuccessorRecoveryReader* successor_reader_{};
    cell::TaskInstallSuccessorStore* successor_store_{};
    std::optional<cell::TaskResultKey> successor_cursor_;
    std::vector<cell::TaskClaimRef> handled_successors_; // full keys for this pump only
    TaskResultRevalidator* revalidator_{};
    std::optional<cell::TaskResultKey> result_cursor_;
    std::optional<cell::TaskResultKey> candidate_cursor_;
    std::vector<ActiveDispatch> active_;
    std::vector<PendingRecovery> pending_recoveries_;
    // Retain the complete claimed batch if preparation/start throws partway through it.
    std::vector<cell::TaskClaim> unprocessed_claims_;
    std::vector<TaskCompletion> completion_buffer_;
    TaskRunnerHandoff handoff_;
    bool handoff_taken_{};
    std::optional<cell::TaskRecoveryCursor> recovery_cursor_;
    std::size_t active_recovery_index_{};
    bool local_recovery_first_{};
    bool quiesced_{};
};

} // namespace oly::cell_svc
