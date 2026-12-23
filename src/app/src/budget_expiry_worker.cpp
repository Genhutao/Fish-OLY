// OLY · app: bounded budget lease expiry convergence worker.
#include "oly/app/budget_expiry_worker.hpp"

#include "oly/core/ulid.hpp"
#include "oly/log/log.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace oly::app {
namespace {

constexpr std::uint32_t max_expiry_batch = 256;
constexpr std::int64_t min_expiry_interval_ms = 1;
constexpr std::int64_t max_expiry_interval_ms = 3600000;

Error invalid_expiry_option(const char* field, const char* detail) {
    return err("budget.invalid_options",
               std::string{"expiry worker "} + field + " " + detail);
}

} // namespace

const char* budget_expiry_alert_code(const BudgetExpiryTickResult& result) noexcept {
    if (result.scan_failed) return "budget.expiry_scan_failed";
    if (result.failed > 0) return "budget.expiry_item_failed";
    if (result.unknown > 0) return "budget.expiry_unknown";
    return nullptr;
}

Result<void> validate_budget_expiry_worker_options(
    const BudgetExpiryWorkerOptions& options) {
    if (options.tenant.is_nil()) {
        return unexpected(invalid_expiry_option("tenant", "must be a non-nil ULID"));
    }
    if (!budget::valid_budget_unit(options.unit)) {
        return unexpected(err("budget.invalid_unit", "invalid budget unit"));
    }
    if (options.actor.is_nil()) {
        return unexpected(invalid_expiry_option("actor", "must be a non-nil principal ULID"));
    }
    if (options.batch_limit == 0 || options.batch_limit > max_expiry_batch) {
        return unexpected(invalid_expiry_option("batch_limit", "must be 1..256"));
    }
    const auto interval_ms = options.interval.count();
    if (interval_ms < min_expiry_interval_ms || interval_ms > max_expiry_interval_ms) {
        return unexpected(invalid_expiry_option("interval", "must be 1..3600000 ms"));
    }
    return {};
}

struct BudgetExpiryWorker::Impl {
    Impl(std::shared_ptr<cell_svc::CellService> value, BudgetExpiryWorkerOptions opts)
        : service(std::move(value)), options(std::move(opts)) {
        const auto valid = validate_budget_expiry_worker_options(options);
        options_valid = valid.has_value();
    }

    std::shared_ptr<cell_svc::CellService> service;
    BudgetExpiryWorkerOptions options;
    bool options_valid{};
    std::mutex tick_mutex;
    UlidFactory command_factory;
    std::mutex lifecycle_mutex;
    std::condition_variable wake;
    std::thread thread;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> running_flag{false};
    // Short critical section isolated from tick_mutex so readiness reads never wait
    // for an in-flight sweep (which may own blocking store calls).
    mutable std::mutex stats_mutex;
    BudgetExpiryWorkerDiagnostics stats;

    void record_stats(const BudgetExpiryTickResult& result) {
        {
            std::lock_guard<std::mutex> lock{stats_mutex};
            ++stats.ticks;
            stats.scanned += result.scanned;
            stats.expired += result.expired;
            stats.replayed += result.replayed;
            stats.skipped += result.skipped;
            stats.unknown += result.unknown;
            stats.failed += result.failed;
            if (result.scan_failed) ++stats.scan_failures;
            stats.last = result;
        }
        if (const char* code = budget_expiry_alert_code(result); code != nullptr) {
            OLY_LOG_WARN_RATE(61, 2, app,
                              "budget expiry degraded code={} scan_failed={} failed={} unknown={}",
                              code, result.scan_failed, result.failed, result.unknown);
        }
    }

    BudgetExpiryWorkerDiagnostics snapshot_stats() const {
        std::lock_guard<std::mutex> lock{stats_mutex};
        return stats;
    }

    BudgetExpiryTickResult tick() {
        BudgetExpiryTickResult result;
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

    BudgetExpiryTickResult sweep() {
        BudgetExpiryTickResult result;
        if (!service || !options_valid) {
            result.scan_failed = true;
            return result;
        }
        cell_svc::ListDueBudgetReservationsQuery query;
        query.tenant = options.tenant;
        query.unit = options.unit;
        query.limit = options.batch_limit;
        query.reader = options.actor;
        auto due = service->list_due_budget_reservations(query);
        if (!due) {
            result.scan_failed = true;
            return result;
        }
        result.scanned = static_cast<std::uint32_t>(due->reservations.size());
        for (const auto& reservation : due->reservations) {
            cell_svc::ExpireBudgetReservationRequest request;
            request.tenant = options.tenant;
            request.unit = reservation.unit;
            request.period_no = reservation.period_no;
            request.reservation = reservation.reservation_id;
            request.actor = options.actor;
            request.command = CommandId::from_bytes(command_factory.next().bytes());
            auto outcome = service->expire_budget_reservation(request);
            if (auto* expired =
                    std::get_if<budget::BudgetReservationResult>(&outcome)) {
                if (expired->replayed) ++result.replayed;
                else ++result.expired;
            } else if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
                if (rejected->reason.code == "budget.reservation_conflict" ||
                    rejected->reason.code == "budget.reservation_not_found" ||
                    rejected->reason.code == "budget.reservation_not_due") {
                    ++result.skipped;
                } else {
                    ++result.failed;
                }
            } else {
                // Unknown COMMIT is not a failure and never retried blindly as a new
                // external effect: the next sweep observes the authoritative state.
                ++result.unknown;
            }
        }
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

BudgetExpiryWorker::BudgetExpiryWorker(std::shared_ptr<cell_svc::CellService> service,
                                       BudgetExpiryWorkerOptions options)
    : impl_(std::make_unique<Impl>(std::move(service), std::move(options))) {}

BudgetExpiryWorker::~BudgetExpiryWorker() { stop(); }

Result<void> BudgetExpiryWorker::start() {
    std::lock_guard<std::mutex> lock{impl_->lifecycle_mutex};
    if (impl_->running_flag.load(std::memory_order_acquire) ||
        impl_->thread.joinable()) {
        return unexpected(err("budget.worker_started",
                              "budget expiry worker is already running"));
    }
    if (!impl_->service) {
        return unexpected(err("budget.worker_unavailable",
                              "budget expiry worker requires a cell service"));
    }
    if (!impl_->options_valid) {
        return unexpected(validate_budget_expiry_worker_options(impl_->options).error());
    }
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->running_flag.store(true, std::memory_order_release);
    try {
        impl_->thread = std::thread([this] { impl_->loop(); });
    } catch (...) {
        impl_->running_flag.store(false, std::memory_order_release);
        return unexpected(err("budget.worker_start_failed",
                              "cannot start budget expiry worker thread"));
    }
    return {};
}

void BudgetExpiryWorker::stop() {
    {
        std::lock_guard<std::mutex> lock{impl_->lifecycle_mutex};
        impl_->stop_requested.store(true, std::memory_order_release);
        impl_->running_flag.store(false, std::memory_order_release);
    }
    impl_->wake.notify_all();
    if (impl_->thread.joinable()) impl_->thread.join();
}

bool BudgetExpiryWorker::running() const noexcept {
    return impl_->running_flag.load(std::memory_order_acquire);
}

BudgetExpiryTickResult BudgetExpiryWorker::run_once() { return impl_->tick(); }

BudgetExpiryWorkerDiagnostics BudgetExpiryWorker::diagnostics() const {
    return impl_->snapshot_stats();
}

} // namespace oly::app
