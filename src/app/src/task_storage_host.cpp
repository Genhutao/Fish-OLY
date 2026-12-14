#include <oly/app/task_storage_host.hpp>

#include <cstdio>
#include <exception>
#include <stdexcept>
#include <utility>

namespace oly::app {

TaskStorageShutdownSlot::TaskStorageShutdownSlot(
    TaskStorageHandoffIdentity identity, std::unique_ptr<TaskStorageWorker> worker)
    : identity_(identity), worker_(std::move(worker)) {
    if (!worker_) throw std::invalid_argument("TaskStorageShutdownSlot requires a worker");
}

TaskStorageShutdownSlot::~TaskStorageShutdownSlot() noexcept {
    if (host_attached_ || status_ != TaskStorageShutdownStatus::confirmed) {
        std::fputs("TaskStorageShutdownSlot destroyed with unresolved ownership or attached host\n",
                   stderr);
        std::terminate();
    }
}

const TaskStorageStopReport*
TaskStorageShutdownSlot::stop_report_after_join() const noexcept {
    return worker_ ? worker_->stop_report_after_join() : nullptr;
}

bool TaskStorageShutdownSlot::release_after_confirmed() noexcept {
    if (status_ != TaskStorageShutdownStatus::confirmed) return false;
    worker_.reset();
    future_ = {};
    return true;
}

TaskStorageHost::TaskStorageHost(TaskStorageShutdownSlot& slot, TaskHandoffSpool& spool)
    : slot_(slot), spool_(spool) {
    if (slot_.host_attached_) throw std::logic_error("TaskStorageShutdownSlot already has a host");
    slot_.host_attached_ = true;
}

TaskStorageHost::~TaskStorageHost() noexcept {
    if (slot_.status_ != TaskStorageShutdownStatus::confirmed) {
        try {
            (void)stop_join_publish(TaskStorageWorker::Clock::now());
        } catch (...) {
            // Do not allocate/log adapter text during unwinding. The slot retains the
            // worker even when promise publication failed and only its report owns data.
            slot_.status_ = TaskStorageShutdownStatus::failed;
            slot_.fallback_exception_ = true;
        }
    }
    slot_.host_attached_ = false;
}

PreventedRootState TaskStorageHost::prevented_root_state() const noexcept {
    return slot_.transfer_ ? slot_.transfer_->state.load(std::memory_order_acquire)
                           : PreventedRootState::empty;
}

TaskStorageAdmission TaskStorageHost::request_prevented_root(
    const cell::TaskResultKey& key, const cell::InstallCandidateRef& candidate, CommandId handoff_id) {
    const auto& id = slot_.identity_;
    if (!slot_.worker_ || slot_.status_ != TaskStorageShutdownStatus::armed ||
        id.store_namespace.is_nil() || id.handoff_id.is_nil() || handoff_id.is_nil() ||
        handoff_id == id.handoff_id || cell::partition_for(key.stream) != id.partition ||
        key.stream.tenant.is_nil() || key.stream.stream.is_nil() || key.task.is_nil() ||
        key.generation.value <= 0 || key.attempt.value <= 0 || candidate.id.is_nil() ||
        candidate.batch_digest.is_nil()) return TaskStorageAdmission::closed;
    const auto state = prevented_root_state();
    if (state == PreventedRootState::queued || state == PreventedRootState::executing ||
        state == PreventedRootState::retained) return TaskStorageAdmission::full;
    if (state == PreventedRootState::confirmed && slot_.transfer_->handoff_id == handoff_id)
        return TaskStorageAdmission::closed;

    auto transfer = std::make_shared<detail::PreventedRootTransfer>();
    transfer->key = key;
    transfer->candidate = candidate;
    transfer->handoff_id = handoff_id;
    transfer->handoff.known_results.reserve(1);
    transfer->handoff.unresolved_claims.reserve(1);
    const auto admission = slot_.worker_->enqueue_prevented_root(transfer, id.partition, id.source_epoch);
    if (admission == TaskStorageAdmission::accepted) slot_.transfer_ = std::move(transfer);
    return admission;
}

Result<TaskHandoffSpool::PublishReport> TaskStorageHost::publish_prevented_root() {
    const auto state = prevented_root_state();
    if (state == PreventedRootState::confirmed) return slot_.transfer_publication_;
    if (state != PreventedRootState::retained)
        return unexpected(err("app.task_storage_host.root_not_retained"));
    auto& transfer = *slot_.transfer_;
    const auto& id = slot_.identity_;
    auto result = spool_.publish(cell_svc::TaskHandoffSnapshotView{
        id.store_namespace, transfer.handoff_id, id.partition, id.source_epoch, transfer.handoff});
    if (!result) return unexpected(result.error());
    slot_.transfer_publication_ = *result;
    transfer.handoff.known_results.clear();
    transfer.handoff.unresolved_claims.clear();
    transfer.state.store(PreventedRootState::confirmed, std::memory_order_release);
    return result;
}

Result<TaskHandoffSpool::PublishReport>
TaskStorageHost::stop_join_publish(TaskStorageWorker::Clock::time_point deadline) {
    if (slot_.status_ == TaskStorageShutdownStatus::confirmed) return slot_.publication_;
    slot_.status_ = TaskStorageShutdownStatus::failed;
    try {
        slot_.future_ = slot_.worker_->stop(deadline);
        slot_.worker_->join();
        const auto* report = slot_.worker_->stop_report_after_join();
        if (!report) {
            slot_.last_error_ = err("app.task_storage_host.missing_stop_report");
            return unexpected(slot_.last_error_);
        }
        // Once joined, the lane cannot move any more evidence out of the runner.
        // Publish that separate snapshot before acknowledging the ordinary report.
        const auto state = prevented_root_state();
        if (state == PreventedRootState::retained) {
            auto transferred = publish_prevented_root();
            if (!transferred) {
                slot_.last_error_ = transferred.error();
                return unexpected(slot_.last_error_);
            }
        } else if (state == PreventedRootState::queued || state == PreventedRootState::executing) {
            slot_.last_error_ = err("app.task_storage_host.root_transfer_incomplete");
            return unexpected(slot_.last_error_);
        }
        const auto& id = slot_.identity_;
        auto published = spool_.publish(cell_svc::TaskHandoffSnapshotView{
            id.store_namespace, id.handoff_id, id.partition, id.source_epoch, report->handoff});
        if (!published) {
            slot_.last_error_ = published.error();
            return unexpected(slot_.last_error_);
        }
        slot_.publication_ = *published;
        slot_.last_error_.code.clear();
        slot_.last_error_.message.clear();
        slot_.status_ = TaskStorageShutdownStatus::confirmed;
        return slot_.publication_;
    } catch (...) {
        slot_.fallback_exception_ = true;
        throw;
    }
}

} // namespace oly::app
