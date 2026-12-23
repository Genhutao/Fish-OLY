// OLY · app: bounded background convergence worker for budget TTL leases.
//
// Only explicit lease reservations (expiry_policy=lease) whose deadline has passed are
// swept. Each expiry is an ordinary signed budget.expire command issued through
// CellService, so idempotent receipts, immutable expire entries, UnknownCommit
// semantics and budget permissions stay in one authority. A non-lease/manual
// reservation is never touched, preserving the F4 guarantee that informational expiry
// never releases possibly-consumed upstream work. The scan is bounded and keyset
// ordered by the database clock; failures count and retry on the next interval, and
// permission or option errors fail closed instead of bypassing the ledger.
#pragma once

#include "oly/budget/budget.hpp"
#include "oly/cell_svc/cell_service.hpp"
#include "oly/core/result.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace oly::app {

struct BudgetExpiryWorkerOptions {
    cell::TenantId tenant;
    std::string unit;
    PrincipalId actor;
    std::uint32_t batch_limit{32};
    std::chrono::milliseconds interval{1000};
    // Optional non-blocking observer invoked after each sweep with its wall duration.
    // Exceptions are swallowed so a faulty observer can never break the worker loop.
    std::function<void(std::chrono::microseconds)> on_tick;
};

struct BudgetExpiryTickResult {
    std::uint32_t scanned{};
    std::uint32_t expired{};
    std::uint32_t replayed{};
    std::uint32_t skipped{};
    std::uint32_t unknown{};
    std::uint32_t failed{};
    bool scan_failed{};
};

// Stable operator alert code for a degraded sweep, or nullptr when the sweep is
// nominal. Codes are low-cardinality and never carry identifiers or credentials.
const char* budget_expiry_alert_code(const BudgetExpiryTickResult& result) noexcept;

// Cumulative bounded convergence diagnostics. `degraded()` reflects only the last
// sweep's storage/auth/options failure; pending work is not a failure.
struct BudgetExpiryWorkerDiagnostics {
    std::uint64_t ticks{};
    std::uint64_t scanned{};
    std::uint64_t expired{};
    std::uint64_t replayed{};
    std::uint64_t skipped{};
    std::uint64_t unknown{};
    std::uint64_t failed{};
    std::uint64_t scan_failures{};
    BudgetExpiryTickResult last{};

    bool degraded() const noexcept { return last.scan_failed || last.failed > 0; }
};

Result<void> validate_budget_expiry_worker_options(
    const BudgetExpiryWorkerOptions& options);

class BudgetExpiryWorker final {
public:
    BudgetExpiryWorker(std::shared_ptr<cell_svc::CellService> service,
                       BudgetExpiryWorkerOptions options);
    ~BudgetExpiryWorker();
    BudgetExpiryWorker(const BudgetExpiryWorker&) = delete;
    BudgetExpiryWorker& operator=(const BudgetExpiryWorker&) = delete;

    // Starts one background thread that sweeps once immediately and then every
    // interval. Stop is idempotent and waits for an in-flight sweep to finish.
    Result<void> start();
    void stop();
    bool running() const noexcept;

    // One synchronous bounded sweep. Safe to call without start(); ticks are serialized.
    BudgetExpiryTickResult run_once();

    // Thread-safe cumulative counters and last-sweep snapshot for readiness probes,
    // logs and operational diagnostics. Does not block on an in-flight sweep.
    BudgetExpiryWorkerDiagnostics diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::app
