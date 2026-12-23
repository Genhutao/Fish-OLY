// OLY · app: bounded subscription/entitlement translation reconciliation worker.
#include "oly/app/entitlement_reconcile_worker.hpp"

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
    return err("entitlement.invalid_options",
               std::string{"reconcile worker "} + field + " " + detail);
}

} // namespace

const char* entitlement_reconcile_alert_code(
    const EntitlementReconcileTickResult& result) noexcept {
    if (result.failed) return "entitlement.reconcile_failed";
    if (result.blocked > 0) return "entitlement.reconcile_blocked";
    if (result.unknown > 0) return "entitlement.reconcile_unknown";
    return nullptr;
}

Result<void> validate_entitlement_reconcile_worker_options(
    const EntitlementReconcileWorkerOptions& options) {
    if (options.tenant.is_nil()) {
        return unexpected(
            invalid_reconcile_option("tenant", "must be a non-nil ULID"));
    }
    if (options.actor.is_nil()) {
        return unexpected(
            invalid_reconcile_option("actor", "must be a non-nil principal ULID"));
    }
    if (options.batch_limit == 0 ||
        options.batch_limit > entitlement::max_entitlement_translation_batch) {
        return unexpected(invalid_reconcile_option("batch_limit", "must be 1..32"));
    }
    const auto interval_ms = options.interval.count();
    if (interval_ms < min_reconcile_interval_ms ||
        interval_ms > max_reconcile_interval_ms) {
        return unexpected(invalid_reconcile_option("interval", "must be 1..3600000 ms"));
    }
    return {};
}

struct EntitlementReconcileWorker::Impl {
    Impl(std::shared_ptr<cell_svc::CellService> value,
         EntitlementReconcileWorkerOptions opts)
        : service(std::move(value)), options(std::move(opts)) {
        options_valid =
            validate_entitlement_reconcile_worker_options(options).has_value();
    }

    std::shared_ptr<cell_svc::CellService> service;
    EntitlementReconcileWorkerOptions options;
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
    EntitlementReconcileWorkerDiagnostics stats;

    void record_stats(const EntitlementReconcileTickResult& result) {
        {
            std::lock_guard<std::mutex> lock{stats_mutex};
            ++stats.ticks;
            stats.budget_items += result.budget_items;
            stats.role_items += result.role_items;
            stats.applied += result.applied;
            stats.blocked += result.blocked;
            stats.unknown += result.unknown;
            if (result.failed) ++stats.failed;
            if (result.truncated) ++stats.truncated_ticks;
            stats.last = result;
        }
        if (const char* code = entitlement_reconcile_alert_code(result); code != nullptr) {
            OLY_LOG_WARN_RATE(64, 2, app,
                              "entitlement reconcile degraded alert={} reason={} blocked={} "
                              "unknown={} failed={}",
                              code, result.error_code, result.blocked, result.unknown,
                              result.failed);
        }
    }

    EntitlementReconcileWorkerDiagnostics snapshot_stats() const {
        std::lock_guard<std::mutex> lock{stats_mutex};
        return stats;
    }

    EntitlementReconcileTickResult tick() {
        EntitlementReconcileTickResult result;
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

    EntitlementReconcileTickResult sweep() {
        EntitlementReconcileTickResult result;
        if (!service) {
            result.failed = true;
            result.error_code = "entitlement.unavailable";
            return result;
        }
        if (!options_valid) {
            const auto valid = validate_entitlement_reconcile_worker_options(options);
            result.failed = true;
            result.error_code = valid ? std::string{"entitlement.invalid_options"}
                                      : valid.error().code;
            return result;
        }
        cell_svc::ApplyEntitlementTranslationsCommand command;
        command.tenant = options.tenant;
        command.limit = options.batch_limit;
        command.retry_blocked = options.retry_blocked;
        command.actor = options.actor;
        auto applied = service->apply_entitlement_translations(command);
        if (!applied) {
            result.failed = true;
            result.error_code = applied.error().code;
            return result;
        }
        result.budget_items = static_cast<std::uint32_t>(applied->items.size());
        result.role_items = static_cast<std::uint32_t>(applied->role_items.size());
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

EntitlementReconcileWorker::EntitlementReconcileWorker(
    std::shared_ptr<cell_svc::CellService> service,
    EntitlementReconcileWorkerOptions options)
    : impl_(std::make_unique<Impl>(std::move(service), std::move(options))) {}

EntitlementReconcileWorker::~EntitlementReconcileWorker() { stop(); }

Result<void> EntitlementReconcileWorker::start() {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (impl_->running_flag.load(std::memory_order_acquire) ||
        impl_->thread.joinable()) {
        return unexpected(err("entitlement.worker_started",
                              "entitlement reconcile worker is already running"));
    }
    if (!impl_->service) {
        return unexpected(err("entitlement.worker_unavailable",
                              "entitlement reconcile worker requires a cell service"));
    }
    if (!impl_->options_valid) {
        return unexpected(
            validate_entitlement_reconcile_worker_options(impl_->options).error());
    }
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->running_flag.store(true, std::memory_order_release);
    try {
        impl_->thread = std::thread([this] { impl_->loop(); });
    } catch (...) {
        impl_->running_flag.store(false, std::memory_order_release);
        return unexpected(err("entitlement.worker_start_failed",
                              "cannot start entitlement reconcile worker thread"));
    }
    return {};
}

void EntitlementReconcileWorker::stop() {
    {
        std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
        impl_->stop_requested.store(true, std::memory_order_release);
        impl_->running_flag.store(false, std::memory_order_release);
    }
    impl_->wake.notify_all();
    if (impl_->thread.joinable()) impl_->thread.join();
}

bool EntitlementReconcileWorker::running() const noexcept {
    return impl_->running_flag.load(std::memory_order_acquire);
}

EntitlementReconcileTickResult EntitlementReconcileWorker::run_once() {
    return impl_->tick();
}

EntitlementReconcileWorkerDiagnostics EntitlementReconcileWorker::diagnostics() const {
    return impl_->snapshot_stats();
}

} // namespace oly::app
