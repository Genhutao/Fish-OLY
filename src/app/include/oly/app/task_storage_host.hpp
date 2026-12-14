// App-owned shutdown coordination; publication is recovery evidence, not installation.
#pragma once

#include <oly/app/task_handoff_spool.hpp>
#include <oly/app/task_storage_worker.hpp>

#include <memory>

namespace oly::app {

struct TaskStorageHandoffIdentity {
    ContentId store_namespace;
    CommandId handoff_id;
    cell::PartitionId partition;
    cell::OwnerEpoch source_epoch;
};

enum class TaskStorageShutdownStatus { armed, failed, confirmed };

// Construct BEFORE starting the worker. This slot owns both possible report owners:
// the future's shared state and the worker's fallback report. Identity never changes.
// Single host-thread use only; neither the slot nor coordinator is movable/copyable.
// The slot must outlive its coordinator, including exception unwinding. On failure
// it must survive for explicit retry; retention provides NO durability on process loss.
class TaskStorageShutdownSlot final {
public:
    // Null workers throw invalid_argument. Invalid identity is retained and rejected
    // by publication, never treated as permission to discard caller evidence.
    TaskStorageShutdownSlot(TaskStorageHandoffIdentity identity,
                            std::unique_ptr<TaskStorageWorker> worker);
    // Fail-stop contract: unresolved ownership or a still-attached host terminates,
    // in release builds too. There is intentionally no abandon/disarm operation.
    ~TaskStorageShutdownSlot() noexcept;
    TaskStorageShutdownSlot(const TaskStorageShutdownSlot&) = delete;
    TaskStorageShutdownSlot& operator=(const TaskStorageShutdownSlot&) = delete;

    TaskStorageWorker* worker() const noexcept { return worker_.get(); }
    const TaskStorageWorker::StopFuture& future() const noexcept { return future_; }
    const TaskStorageHandoffIdentity& identity() const noexcept { return identity_; }
    TaskStorageShutdownStatus status() const noexcept { return status_; }
    const Error& last_error() const noexcept { return last_error_; }
    // Sticky, allocation-free diagnostic when an exception prevented completion
    // (including allocating an Error). Consult status() for current publication state.
    bool fallback_exception() const noexcept { return fallback_exception_; }
    const TaskStorageStopReport* stop_report_after_join() const noexcept;
    // False leaves ALL ownership intact. True invalidates borrowed report pointers;
    // confirmed spool evidence remains. Repeated release after confirmation is safe.
    bool release_after_confirmed() noexcept;

private:
    friend class TaskStorageHost;
    const TaskStorageHandoffIdentity identity_;
    std::unique_ptr<TaskStorageWorker> worker_;
    TaskStorageWorker::StopFuture future_;
    std::shared_ptr<detail::PreventedRootTransfer> transfer_;
    TaskHandoffSpool::PublishReport transfer_publication_;
    TaskStorageShutdownStatus status_{TaskStorageShutdownStatus::armed};
    TaskHandoffSpool::PublishReport publication_;
    Error last_error_;
    bool fallback_exception_{};
    bool host_attached_{};
};

class TaskStorageHost final {
public:
    // Both references must outlive this host. A second attached host throws logic_error.
    // Starting through slot.worker() is safe only after the slot has been constructed.
    TaskStorageHost(TaskStorageShutdownSlot& slot, TaskHandoffSpool& spool);
    // If unconfirmed, attempts immediate stop/join/publication; catches all exceptions
    // and leaves ownership/status in the external slot. May block on a current store
    // call. A failed explicit call may be retried here, using the SAME identity/report.
    ~TaskStorageHost() noexcept;
    TaskStorageHost(const TaskStorageHost&) = delete;
    TaskStorageHost& operator=(const TaskStorageHost&) = delete;

    // One outstanding transfer. Supply a fresh, unique ID distinct from shutdown.
    // Admission does not imply prevention, publication, or business completion.
    TaskStorageAdmission request_prevented_root(const cell::TaskResultKey& key,
        const cell::InstallCandidateRef& candidate, CommandId handoff_id);
    PreventedRootState prevented_root_state() const noexcept;
    // Blocking host thread. Errors keep the exact ID and bytes for retry, including
    // across host destruction. Shutdown also publishes any retained transfer first.
    Result<TaskHandoffSpool::PublishReport> publish_prevented_root();

    // Join before borrowing the report; never waits/gets a possibly unready future.
    // Every error retains ownership, even invalid input and other permanent errors.
    // Exceptions also retain ownership, set fallback_exception(), and propagate.
    // Confirmed calls return the cached report without publishing again, even after
    // release_after_confirmed(). Success carries only the spool's local guarantees.
    Result<TaskHandoffSpool::PublishReport>
    stop_join_publish(TaskStorageWorker::Clock::time_point deadline);

private:
    TaskStorageShutdownSlot& slot_;
    TaskHandoffSpool& spool_;
};

} // namespace oly::app
