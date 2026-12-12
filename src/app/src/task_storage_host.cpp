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
