// OLY · app: bounded director injection -> memory translation reconciliation worker.
#include "oly/app/director_memory_reconcile_worker.hpp"

#include "oly/log/log.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace oly::app {
namespace {

constexpr std::int64_t min_reconcile_interval_ms = 1;
constexpr std::int64_t max_reconcile_interval_ms = 3600000;

Error invalid_reconcile_option(const char* field, const char* detail) {
    return err("director.invalid_options",
               std::string{"director memory reconcile worker "} + field + " " + detail);
}

} // namespace

const char* director_memory_reconcile_alert_code(
    const DirectorMemoryReconcileTickResult& result) noexcept {
    if (result.failed) return "director.memory_reconcile_failed";
    if (result.blocked > 0) return "director.memory_reconcile_blocked";
    if (result.unknown > 0) return "director.memory_reconcile_unknown";
    return nullptr;
}

Result<void> validate_director_memory_reconcile_worker_options(
    const DirectorMemoryReconcileWorkerOptions& options) {
    if (options.tenant.is_nil()) {
        return unexpected(
            invalid_reconcile_option("tenant", "must be a non-nil ULID"));
    }
    if (options.actor.is_nil()) {
        return unexpected(
            invalid_reconcile_option("actor", "must be a non-nil principal ULID"));
    }
    if (options.batch_limit == 0 ||
        options.batch_limit > director::max_director_memory_translation_batch) {
        return unexpected(invalid_reconcile_option("batch_limit", "must be 1..32"));
    }
    const auto interval_ms = options.interval.count();
    if (interval_ms < min_reconcile_interval_ms ||
        interval_ms > max_reconcile_interval_ms) {
        return unexpected(
            invalid_reconcile_option("interval", "must be 1..3600000 ms"));
    }
    return {};
}

struct DirectorMemoryReconcileWorker::Impl {
    Impl(std::shared_ptr<cell_svc::CellService> value,
         DirectorMemoryReconcileWorkerOptions opts)
        : service(std::move(value)), options(std::move(opts)) {
        options_valid =
            validate_director_memory_reconcile_worker_options(options).has_value();
    }

    std::shared_ptr<cell_svc::CellService> service;
    DirectorMemoryReconcileWorkerOptions options;
    bool options_valid{};
    std::mutex tick_mutex;
    std::mutex lifecycle_mutex;
    std::condition_variable wake;
    std::thread thread;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> running_flag{false};
    // Short critical section isolated from tick_mutex so readiness reads never wait
    // for an in-flight tick (which may own blocking store calls).
    mutable std::mutex stats_mutex;
    DirectorMemoryReconcileWorkerDiagnostics stats;

    void record_stats(const DirectorMemoryReconcileTickResult& result) {
        {
            std::lock_guard<std::mutex> lock{stats_mutex};
            ++stats.ticks;
            stats.items += result.items;
            stats.applied += result.applied;
            stats.blocked += result.blocked;
            stats.unknown += result.unknown;
            if (result.failed) ++stats.failed;
            if (result.truncated) ++stats.truncated_ticks;
            stats.last = result;
        }
        if (const char* code = director_memory_reconcile_alert_code(result);
            code != nullptr) {
            OLY_LOG_WARN_RATE(69, 2, app,
                              "director memory reconcile degraded alert={} reason={} "
                              "blocked={} unknown={} failed={}",
                              code, result.error_code, result.blocked, result.unknown,
                              result.failed);
        }
    }

    DirectorMemoryReconcileWorkerDiagnostics snapshot_stats() const {
        std::lock_guard<std::mutex> lock{stats_mutex};
        return stats;
    }

    DirectorMemoryReconcileTickResult tick() {
        DirectorMemoryReconcileTickResult result;
        std::chrono::microseconds elapsed{0};
        {
            std::lock_guard<std::mutex> serial{tick_mutex};
            const auto started = std::chrono::steady_clock::now();
            result = sweep();
            elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started);
            record_stats(result);
        }
        if (options.on_tick) {
            try {
                options.on_tick(elapsed);
            } catch (...) {
            }
        }
        return result;
    }

    DirectorMemoryReconcileTickResult sweep() {
        DirectorMemoryReconcileTickResult result;
        if (!service) {
            result.failed = true;
            result.error_code = "director.unavailable";
            return result;
        }
        if (!options_valid) {
            const auto valid =
                validate_director_memory_reconcile_worker_options(options);
            result.failed = true;
            result.error_code =
                valid ? std::string{"director.invalid_options"} : valid.error().code;
            return result;
        }
        cell_svc::ApplyDirectorMemoryTranslationsCommand command;
        command.tenant = options.tenant;
        command.limit = options.batch_limit;
        command.retry_blocked = options.retry_blocked;
        command.actor = options.actor;
        auto applied = service->apply_director_memory_translations(command);
        if (!applied) {
            result.failed = true;
            result.error_code = applied.error().code;
            return result;
        }
        result.items = static_cast<std::uint32_t>(applied->items.size());
        result.applied = static_cast<std::uint32_t>(applied->applied);
        result.blocked = static_cast<std::uint32_t>(applied->blocked);
        result.unknown = static_cast<std::uint32_t>(applied->unknown);
        result.truncated = applied->truncated;
        return result;
    }

    void loop() {
        for (;;) {
            (void)tick();
            std::unique_lock<std::mutex> lock{lifecycle_mutex};
            if (stop_requested.load(std::memory_order_acquire)) break;
            wake.wait_for(lock, options.interval, [this] {
                return stop_requested.load(std::memory_order_acquire);
            });
            if (stop_requested.load(std::memory_order_acquire)) break;
        }
        running_flag.store(false, std::memory_order_release);
    }
};

DirectorMemoryReconcileWorker::DirectorMemoryReconcileWorker(
    std::shared_ptr<cell_svc::CellService> service,
    DirectorMemoryReconcileWorkerOptions options)
    : impl_(std::make_unique<Impl>(std::move(service), std::move(options))) {}

DirectorMemoryReconcileWorker::~DirectorMemoryReconcileWorker() { stop(); }

Result<void> DirectorMemoryReconcileWorker::start() {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (impl_->running_flag.load(std::memory_order_acquire) ||
        impl_->thread.joinable()) {
        return unexpected(err("director.memory_worker_started",
                              "director memory reconcile worker is already running"));
    }
    if (!impl_->service) {
        return unexpected(
            err("director.memory_worker_unavailable",
                "director memory reconcile worker requires a cell service"));
    }
    if (!impl_->options_valid) {
        return unexpected(
            validate_director_memory_reconcile_worker_options(impl_->options).error());
    }
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->running_flag.store(true, std::memory_order_release);
    try {
        impl_->thread = std::thread([this] { impl_->loop(); });
    } catch (...) {
        impl_->running_flag.store(false, std::memory_order_release);
        return unexpected(
            err("director.memory_worker_start_failed",
                "cannot start director memory reconcile worker thread"));
    }
    return {};
}

void DirectorMemoryReconcileWorker::stop() {
    {
        std::lock_guard<std::mutex> lock{impl_->lifecycle_mutex};
        impl_->stop_requested.store(true, std::memory_order_release);
        impl_->running_flag.store(false, std::memory_order_release);
    }
    impl_->wake.notify_all();
    if (impl_->thread.joinable()) impl_->thread.join();
}

bool DirectorMemoryReconcileWorker::running() const noexcept {
    return impl_->running_flag.load(std::memory_order_acquire);
}

DirectorMemoryReconcileTickResult DirectorMemoryReconcileWorker::run_once() {
    return impl_->tick();
}

DirectorMemoryReconcileWorkerDiagnostics
DirectorMemoryReconcileWorker::diagnostics() const {
    return impl_->snapshot_stats();
}

} // namespace oly::app
