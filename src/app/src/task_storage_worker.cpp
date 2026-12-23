#include <oly/app/task_storage_worker.hpp>

#include <oly/log/log.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>

namespace oly::app {

const char* task_command_expiry_alert_code(const cell::CommandExpiryOutcome& outcome) noexcept {
    if (std::holds_alternative<cell::CommandExpiryReport>(outcome)) return nullptr;
    if (std::holds_alternative<cell::NotCommitted>(outcome)) {
        return "cell.command_expiry_rejected";
    }
    return "cell.command_expiry_unknown";
}

TaskStoreFactory make_task_postgres_store_factory(cell::PostgresStoreOptions options) {
    options.pool_size = 1;
    return [options = std::move(options)]() -> Result<std::unique_ptr<cell::TaskStore>> {
        auto opened = cell::PostgresCellStore::open(options);
        if (!opened) return unexpected(opened.error());
        if (!dynamic_cast<cell::TaskResultJournal*>(opened->get()))
            return unexpected(err("cell.result_journal_required"));
        return std::unique_ptr<cell::TaskStore>(std::move(*opened));
    };
}

struct TaskStorageWorker::Impl {
    struct Cancel {
        cell::StreamKey stream;
        cell::TaskId task;
        cell::Generation generation;
        cell::UnixMillis now;
    };
    TaskStorageWorkerOptions options;
    TaskStoreFactory factory;
    std::unique_ptr<cell_svc::TaskExecutor> executor;
    std::unique_ptr<cell_svc::TaskResultRevalidator> revalidator;
    TaskStorageWorker::TaskRevalidatorFactory revalidator_factory;
    mutable std::mutex mutex;
    mutable std::condition_variable changed;
    std::thread lane;
    std::mutex join_mutex;
    std::deque<Cancel> controls;
    std::shared_ptr<detail::PreventedRootTransfer> queued_transfer;
    std::optional<cell::UnixMillis> pending_tick;
    bool quiesce_requested{};
    bool stop_requested{};
    Clock::time_point stop_deadline{Clock::time_point::max()};
    TaskStorageSnapshot view;
    // Reserve diagnostics/report before launching the lane; shutdown does no deep copy.
    TaskStorageStopReport report;
    Error exception_error{err("app.task_worker_exception")};
    std::promise<TaskStorageStopReport> finished;
    StopFuture future{finished.get_future().share()};
    bool report_published{}; // set only after set_value succeeds
    // Only join() exposes an immutable owner, after all lane writes have ended.
    std::atomic<const TaskStorageStopReport*> joined_report{nullptr};

    Impl(TaskStorageWorkerOptions value, TaskStoreFactory make,
         std::unique_ptr<cell_svc::TaskExecutor> execute,
         std::unique_ptr<cell_svc::TaskResultRevalidator> validate,
         TaskStorageWorker::TaskRevalidatorFactory make_validator)
        : options(std::move(value)), factory(std::move(make)), executor(std::move(execute)),
          revalidator(std::move(validate)), revalidator_factory(std::move(make_validator)) {
        view.last_error.code.reserve(128);
        view.last_error.message.reserve(256);
        report.final.last_error.code.reserve(128);
        report.final.last_error.message.reserve(256);
        static_assert(std::is_nothrow_move_constructible_v<TaskStorageStopReport>);
        static_assert(std::is_nothrow_move_assignable_v<cell_svc::TaskRunnerHandoff>);
    }

    // Diagnostic text is bounded so even an allocation failure can finish shutdown.
    static void copy_error(Error& target, const Error& source) noexcept {
        const auto copy = [](std::string& to, const std::string& from) {
            const auto size = std::min(to.capacity(), from.size());
            to.resize(size);
            std::copy_n(from.begin(), size, to.begin());
        };
        copy(target.code, source.code);
        copy(target.message, source.message);
    }

    void mark_exception() {
        std::lock_guard lock(mutex);
        view.state = TaskStorageState::failed;
        copy_error(view.last_error, exception_error);
    }

    void close_transfer_locked() noexcept {
        if (queued_transfer) {
            queued_transfer->state.store(PreventedRootState::closed, std::memory_order_release);
            queued_transfer.reset();
        }
    }

    static void transfer_root(cell_svc::TaskRunner& runner, detail::PreventedRootTransfer& request) {
        try {
            auto result = runner.take_prevented_root(request.key, request.candidate);
            if (!result) {
                request.state.store(PreventedRootState::failed, std::memory_order_release);
                return;
            }
            // Both single-entry vectors were reserved before enqueue. No throwing
            // operation may intervene between extracting ownership and publication.
            static_assert(std::is_nothrow_move_constructible_v<cell_svc::TaskKnownResult>);
            static_assert(std::is_nothrow_copy_constructible_v<cell::TaskClaimRef>);
            request.handoff.unresolved_claims.push_back(result->journal_record->claim);
            request.handoff.known_results.push_back(std::move(*result));
            request.state.store(PreventedRootState::retained, std::memory_order_release);
        } catch (...) {
            request.state.store(PreventedRootState::failed, std::memory_order_release);
            throw;
        }
    }

    void publish_report() {
        std::lock_guard lock(mutex);
        close_transfer_locked();
        report.abandoned_controls = controls.size();
        controls.clear();
        pending_tick.reset();
        if (view.state != TaskStorageState::failed) view.state = TaskStorageState::stopped;
        view.lane_exited = true;
        // Copy scalars and bounded diagnostics without allocating after handoff.
        report.final.state = view.state;
        report.final.quiesced = view.quiesced;
        report.final.lane_exited = view.lane_exited;
        report.final.queued_controls = view.queued_controls;
        report.final.in_flight = view.in_flight;
        report.final.pending_results = view.pending_results;
        report.final.pending_recoveries = view.pending_recoveries;
        report.final.pumps = view.pumps;
        report.final.ticks_coalesced = view.ticks_coalesced;
        report.final.controls_rejected = view.controls_rejected;
        report.final.completed = view.completed;
        report.final.unknown = view.unknown;
        report.final.commands_expired = view.commands_expired;
        report.final.command_expiries_marked = view.command_expiries_marked;
        report.final.command_expiry_errors = view.command_expiry_errors;
        report.final.journal_available = view.journal_available;
        report.final.retained_outstanding = view.retained_outstanding;
        report.final.journal_retained = view.journal_retained;
        report.final.journal_retried = view.journal_retried;
        report.final.retained_scanned = view.retained_scanned;
        report.final.revalidated = view.revalidated;
        copy_error(report.final.last_error, view.last_error);
        finished.set_value(std::move(report));
        report_published = true;
        changed.notify_all();
    }

    cell::UnixMillis now() const {
        if (options.clock) return options.clock();
        return cell::UnixMillis{std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()};
    }

    // Probe reads only, on the storage lane before opening the runner or claiming work.
    Result<void> probe_storage(cell::TaskStore& store, cell::TaskResultJournal* journal) const {
        const auto& config = options.runner;
        if (options.expire_due_commands &&
            dynamic_cast<cell::CommandExpiryStore*>(&store) == nullptr)
            return unexpected(err("app.command_expiry_missing"));
        if (journal) {
            auto page = journal->scan_retained_results(config.partition, config.owner_epoch, 1);
            if (!page) return unexpected(page.error());
        } else if (config.successor_recovery) {
            return unexpected(err("cell.result_journal_required"));
        }
        if (config.candidate_required) {
            auto* candidates = dynamic_cast<cell::TaskInstallCandidateStore*>(&store);
            if (!candidates) return unexpected(err("app.task_candidates_missing"));
            auto page = candidates->scan_candidates(config.partition, config.owner_epoch, 1);
            if (!page) return unexpected(page.error());
        }
        if (config.successor_recovery) {
            if (!dynamic_cast<cell::TaskInstallCandidateLookup*>(&store))
                return unexpected(err("app.task_candidate_lookup_missing"));
            auto* reader = dynamic_cast<cell::TaskInstallSuccessorRecoveryReader*>(&store);
            if (!reader) return unexpected(err("app.task_successor_reader_missing"));
            if (!dynamic_cast<cell::TaskInstallSuccessorStore*>(&store))
                return unexpected(err("app.task_successor_store_missing"));
            // PostgreSQL checks migration 0010 even for an empty partition.
            auto page = reader->scan_successor_activations(config.partition, config.owner_epoch, 1);
            if (!page) return unexpected(page.error());
        }
        return {};
    }

    void record_expiry_outcome(const cell::CommandExpiryOutcome& outcome) {
        if (const auto* expiry_report = std::get_if<cell::CommandExpiryReport>(&outcome)) {
            {
                std::lock_guard lock(mutex);
                view.commands_expired += expiry_report->expired;
                view.command_expiries_marked += expiry_report->reconciliation_marked;
            }
            // Evidence-bearing due commands are parked for explicit reconciliation; an
            // operator must see them without scraping the raw stop report.
            if (expiry_report->reconciliation_marked > 0) {
                OLY_LOG_WARN_RATE(62, 4, app,
                                  "command expiry reconciliation pending marked={} expired={}",
                                  expiry_report->reconciliation_marked, expiry_report->expired);
            } else if (expiry_report->expired > 0) {
                OLY_LOG_DEBUG(app, "command expiry swept expired={}", expiry_report->expired);
            }
            return;
        }
        Error error;
        if (const auto* not_committed = std::get_if<cell::NotCommitted>(&outcome)) {
            error = not_committed->reason;
            if (error.code.empty()) error.code = "cell.command_expiry_not_committed";
        } else if (const auto* unknown = std::get_if<cell::CommandExpiryUnknown>(&outcome)) {
            error = unknown->observation_error;
            if (error.code.empty()) error.code = "cell.command_expiry_unknown";
        } else {
            error.code = "cell.command_expiry_unknown";
        }
        std::uint64_t errors = 0;
        {
            std::lock_guard lock(mutex);
            ++view.command_expiry_errors;
            errors = view.command_expiry_errors;
            copy_error(view.last_error, error);
        }
        const char* alert = task_command_expiry_alert_code(outcome);
        OLY_LOG_WARN_RATE(63, 4, app,
                          "command expiry degraded alert={} code={} errors={}",
                          alert != nullptr ? alert : "cell.command_expiry_unknown",
                          error.code, errors);
    }

    void run() noexcept {
        // Construction, all access, and destruction of opened resources occur on this lane.
        auto local_executor = std::move(executor);
        auto local_revalidator = std::move(revalidator);
        std::unique_ptr<cell::TaskStore> store;
        std::optional<cell_svc::TaskRunner> runner;
        cell::CommandExpiryStore* expiry_store = nullptr;
        bool handoff_transferred = false;
        try {
            auto opened = factory();
            if (!opened) {
                std::lock_guard lock(mutex);
                view.state = TaskStorageState::failed;
                copy_error(view.last_error, opened.error());
            } else if (!*opened) {
                std::lock_guard lock(mutex);
                view.state = TaskStorageState::failed;
                view.last_error = err("app.task_store_null");
            } else {
                store = std::move(*opened);
                if (options.require_successor_recovery || options.runner.successor_recovery) {
                    options.runner.successor_recovery = true;
                    options.runner.candidate_required = true;
                    options.runner.journal_required = true;
                }
                // A business revalidator must bind to the store opened on this lane, after
                // open and before the readiness probe. A throwing/null factory fails startup.
                if (revalidator_factory) {
                    local_revalidator = revalidator_factory(*store, options.runner);
                }
                const bool validator_ready = !revalidator_factory || local_revalidator;
                if (!validator_ready) {
                    std::lock_guard lock(mutex);
                    view.state = TaskStorageState::failed;
                    view.last_error = err("app.task_revalidator_null");
                } else {
                    auto* journal = dynamic_cast<cell::TaskResultJournal*>(store.get());
                    options.runner.journal_required = options.runner.journal_required || options.require_result_journal;
                    options.runner.candidate_required = options.runner.candidate_required || options.require_install_candidates;
                    options.runner.journal_required = options.runner.journal_required || options.runner.candidate_required;
                    auto probe = probe_storage(*store, journal);
                    auto created = (!probe)
                        ? Result<cell_svc::TaskRunner>(unexpected(probe.error()))
                        : cell_svc::TaskRunner::open(options.runner, *store, *local_executor,
                                                     journal, local_revalidator.get());
                    if (!created) {
                        std::lock_guard lock(mutex);
                        view.state = TaskStorageState::failed;
                        copy_error(view.last_error, created.error());
                    } else {
                        runner.emplace(std::move(*created));
                        expiry_store = options.expire_due_commands
                            ? dynamic_cast<cell::CommandExpiryStore*>(store.get()) : nullptr;
                        {
                            std::lock_guard lock(mutex);
                            view.state = TaskStorageState::running;
                            view.journal_available = journal != nullptr;
                        }
                        changed.notify_all();
                        bool stop_seen = false;
                        auto next = Clock::now();
                        auto next_expiry = Clock::now();
                        for (;;) {
                            std::optional<Cancel> command;
                            std::shared_ptr<detail::PreventedRootTransfer> transfer;
                            std::optional<cell::UnixMillis> tick_time;
                            bool barrier;
                            bool stopping;
                            bool expired;
                            {
                                std::unique_lock lock(mutex);
                                changed.wait_until(lock, std::min(next, stop_deadline), [&] {
                                    return queued_transfer || !controls.empty() || pending_tick ||
                                        (quiesce_requested && !runner->quiesced()) ||
                                        (stop_requested && !stop_seen);
                                });
                                barrier = quiesce_requested;
                                stopping = stop_requested;
                                expired = stopping && Clock::now() >= stop_deadline;
                                if (queued_transfer && !barrier && !stopping) {
                                    transfer = std::move(queued_transfer);
                                    transfer->state.store(PreventedRootState::executing, std::memory_order_release);
                                }
                                if (!controls.empty() && !expired) {
                                    command = std::move(controls.front());
                                    controls.pop_front();
                                }
                                tick_time = pending_tick;
                                pending_tick.reset();
                            }
                            if (transfer) {
                                transfer_root(*runner, *transfer);
                                // A blocking proof may span a stop or quiesce request.
                                // Respect it before another pump can claim any work.
                                std::lock_guard lock(mutex);
                                barrier = quiesce_requested;
                                stopping = stop_requested;
                                expired = stopping && Clock::now() >= stop_deadline;
                            }
                            if (barrier) runner->quiesce();
                            if (expired || (stopping && runner->locally_drained())) {
                                report.deadline_reached = expired;
                                break;
                            }
                            if (stopping && !stop_seen) {
                                stop_seen = true;
                                runner->cancel_all(now());
                            }
                            if (command) runner->request_cancel(command->stream, command->task,
                                                               command->generation, command->now);
                            const auto pump_started = std::chrono::steady_clock::now();
                            const auto stats = runner->pump(tick_time ? *tick_time : now());
                            const auto pump_elapsed =
                                std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - pump_started);
                            const auto loop_now = Clock::now();
                            bool expire_now = false;
                            {
                                std::lock_guard lock(mutex);
                                view.state = runner->quiesced() ? TaskStorageState::quiescing
                                                               : TaskStorageState::running;
                                view.quiesced = runner->quiesced();
                                view.in_flight = runner->in_flight();
                                view.pending_results = runner->pending_results();
                                view.pending_recoveries = runner->pending_recoveries();
                                ++view.pumps;
                                view.completed += stats.completed + stats.rejected;
                                view.unknown += stats.unknown;
                                view.journal_retained += stats.journal_retained;
                                view.journal_retried += stats.journal_retried;
                                view.retained_scanned += stats.retained_scanned;
                                if (!runner->quiesced()) view.retained_outstanding = stats.retained_outstanding;
                                view.revalidated += stats.revalidated;
                                if (!stats.last_error.code.empty()) copy_error(view.last_error, stats.last_error);
                                expire_now = options.expire_due_commands && expiry_store != nullptr &&
                                    !quiesce_requested && !stop_requested && !runner->quiesced() &&
                                    loop_now >= next_expiry;
                            }
                            if (options.on_pump) {
                                try {
                                    options.on_pump(pump_elapsed);
                                } catch (...) {
                                }
                            }
                            if (expire_now) {
                                const auto outcome = expiry_store->expire_due_commands(
                                    cell::CommandExpiryRequest{options.runner.partition,
                                        options.runner.owner_epoch, options.expiry_retention_ms,
                                        options.max_expiries_per_pump});
                                next_expiry = Clock::now() + options.expiry_interval;
                                record_expiry_outcome(outcome);
                            }
                            changed.notify_all();
                            next = Clock::now() + options.pump_interval;
                        }
                    }
                }
            }
        } catch (...) {
            // Never expose adapter exception text (it may contain credentials).
            try { mark_exception(); } catch (...) {}
        }
        try {
            if (runner) {
                runner->quiesce();
                report.locally_drained = runner->locally_drained();
                {
                    std::lock_guard lock(mutex);
                    view.quiesced = true;
                    view.in_flight = runner->in_flight();
                    view.pending_results = runner->pending_results();
                    view.pending_recoveries = runner->pending_recoveries();
                }
                report.handoff = runner->take_handoff();
                handoff_transferred = true;
                if (auto* journal = dynamic_cast<cell::TaskResultJournal*>(store.get())) {
                    report.journal_flush = cell_svc::flush_task_result_handoff(report.handoff,
                        *journal, options.runner.owner_epoch, options.runner.max_in_flight);
                    std::lock_guard lock(mutex);
                    view.journal_retained += report.journal_flush.confirmed;
                    view.journal_retried += report.journal_flush.failed;
                    if (report.journal_flush.failed) {
                        view.state = TaskStorageState::failed;
                        copy_error(view.last_error, report.journal_flush.last_error);
                    }
                }
                {
                    std::lock_guard lock(mutex);
                    view.pending_results = report.handoff.known_results.size();
                    if (!report.handoff.collection_error.code.empty()) {
                        view.state = TaskStorageState::failed;
                        copy_error(view.last_error, report.handoff.collection_error);
                    }
                }
            }
            runner.reset();
            local_revalidator.reset();
            local_executor.reset();
            store.reset();
            publish_report();
        } catch (...) {
            // Includes the entire finalization path. Handoff itself is preallocated
            // and noexcept; a later reporting exception must not destroy its ownership.
            try {
                try { mark_exception(); } catch (...) {}
                if (runner && !handoff_transferred) {
                    report.locally_drained = runner->locally_drained();
                    report.handoff = runner->take_handoff();
                }
                runner.reset();
                local_revalidator.reset();
                local_executor.reset();
                store.reset();
                publish_report();
            } catch (...) {
                // Keep the report owned by Impl for the host even if OS synchronization
                // or promise publication fails. No adapter exception escapes the lane.
                changed.notify_all();
            }
        }
    }
};

TaskStorageWorker::TaskStorageWorker(TaskStorageWorkerOptions options,
                                   TaskStoreFactory store_factory,
                                   std::unique_ptr<cell_svc::TaskExecutor> executor,
                                   std::unique_ptr<cell_svc::TaskResultRevalidator> revalidator,
                                   TaskRevalidatorFactory revalidator_factory)
    : impl_(std::make_unique<Impl>(std::move(options), std::move(store_factory),
                                 std::move(executor), std::move(revalidator),
                                 std::move(revalidator_factory))) {}

TaskStorageWorker::~TaskStorageWorker() {
    stop(Clock::now());
    join();
}

Result<void> TaskStorageWorker::start() {
    std::lock_guard lock(impl_->mutex);
    if (impl_->view.state != TaskStorageState::created) {
        return unexpected(err("app.task_worker_already_started"));
    }
    if (!impl_->factory || !impl_->executor || impl_->options.control_capacity == 0 ||
        impl_->options.control_capacity > 1024 || impl_->options.pump_interval.count() <= 0) {
        return unexpected(err("app.invalid_task_worker_options"));
    }
    if (impl_->options.expire_due_commands &&
        (impl_->options.expiry_retention_ms <= 0 ||
         impl_->options.expiry_interval.count() <= 0 ||
         impl_->options.expiry_interval.count() > 3600000 ||
         impl_->options.max_expiries_per_pump == 0 ||
         impl_->options.max_expiries_per_pump > 64)) {
        return unexpected(err("app.invalid_task_worker_options"));
    }
    impl_->view.state = TaskStorageState::starting;
    try {
        impl_->lane = std::thread([state = impl_.get()] { state->run(); });
    } catch (...) {
        impl_->view.state = TaskStorageState::failed;
        impl_->view.lane_exited = true;
        impl_->view.last_error = err("app.task_worker_thread_start");
        impl_->report.final = impl_->view;
        impl_->finished.set_value(std::move(impl_->report));
        impl_->report_published = true;
        return unexpected(impl_->view.last_error);
    }
    return {};
}

TaskStorageAdmission TaskStorageWorker::tick(cell::UnixMillis now) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->stop_requested || impl_->view.state == TaskStorageState::created ||
        impl_->view.lane_exited) return TaskStorageAdmission::closed;
    const bool merged = impl_->pending_tick.has_value();
    impl_->pending_tick = now;
    if (merged) ++impl_->view.ticks_coalesced;
    impl_->changed.notify_all();
    return merged ? TaskStorageAdmission::coalesced : TaskStorageAdmission::accepted;
}

TaskStorageAdmission TaskStorageWorker::cancel(cell::StreamKey stream, cell::TaskId task,
                                              cell::Generation generation, cell::UnixMillis now) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->stop_requested || impl_->view.state == TaskStorageState::created ||
        impl_->view.lane_exited) return TaskStorageAdmission::closed;
    if (impl_->controls.size() == impl_->options.control_capacity) {
        ++impl_->view.controls_rejected;
        return TaskStorageAdmission::full;
    }
    impl_->controls.push_back({stream, task, generation, now});
    impl_->changed.notify_all();
    return TaskStorageAdmission::accepted;
}

TaskStorageAdmission TaskStorageWorker::enqueue_prevented_root(
    const std::shared_ptr<detail::PreventedRootTransfer>& transfer,
    cell::PartitionId partition, cell::OwnerEpoch epoch) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->view.state != TaskStorageState::running || impl_->quiesce_requested ||
        impl_->stop_requested || !impl_->options.runner.successor_recovery ||
        impl_->options.runner.partition != partition || impl_->options.runner.owner_epoch != epoch)
        return TaskStorageAdmission::closed;
    if (impl_->queued_transfer) return TaskStorageAdmission::full;
    impl_->queued_transfer = transfer;
    transfer->state.store(PreventedRootState::queued, std::memory_order_release);
    impl_->changed.notify_all();
    return TaskStorageAdmission::accepted;
}

bool TaskStorageWorker::quiesce() {
    std::lock_guard lock(impl_->mutex);
    if (impl_->view.state == TaskStorageState::created || impl_->view.lane_exited) return false;
    impl_->quiesce_requested = true;
    impl_->close_transfer_locked();
    impl_->changed.notify_all();
    return true;
}

TaskStorageWorker::StopFuture TaskStorageWorker::stop(Clock::time_point deadline) {
    std::lock_guard lock(impl_->mutex);
    impl_->stop_requested = true;
    impl_->quiesce_requested = true;
    impl_->close_transfer_locked();
    impl_->stop_deadline = std::min(impl_->stop_deadline, deadline);
    if (impl_->view.state == TaskStorageState::created) {
        impl_->view.state = TaskStorageState::stopped;
        impl_->view.lane_exited = true;
        impl_->report.final = impl_->view;
        impl_->report.locally_drained = true;
        impl_->finished.set_value(std::move(impl_->report));
        impl_->report_published = true;
    }
    impl_->changed.notify_all();
    return impl_->future;
}

bool TaskStorageWorker::wait_until(Clock::time_point deadline) const {
    return impl_->future.wait_until(deadline) == std::future_status::ready;
}

void TaskStorageWorker::join() {
    std::lock_guard join_lock(impl_->join_mutex);
    std::unique_lock lock(impl_->mutex);
    if (impl_->lane.joinable()) {
        lock.unlock(); // the lane needs mutex to finish; never join while holding it
        impl_->lane.join();
        lock.lock();
    } else if (!impl_->view.lane_exited) {
        return; // no terminal report yet; a later start() is still possible
    }
    // get() cannot wait: this flag is set only after successful value publication.
    // Never return the moved-from Impl report when the future owns the handoff.
    const auto* report = impl_->report_published ? &impl_->future.get() : &impl_->report;
    impl_->joined_report.store(report, std::memory_order_release);
}

const TaskStorageStopReport* TaskStorageWorker::stop_report_after_join() const noexcept {
    return impl_->joined_report.load(std::memory_order_acquire);
}

TaskStorageSnapshot TaskStorageWorker::snapshot() const {
    std::lock_guard lock(impl_->mutex);
    auto view = impl_->view;
    view.queued_controls = impl_->controls.size();
    return view;
}

} // namespace oly::app
