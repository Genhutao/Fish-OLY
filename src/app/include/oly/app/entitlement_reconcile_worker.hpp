// OLY · app: bounded background reconciliation worker for subscription/entitlement
// translation ledgers.
//
// Every tick reconciles the tenant's pending budget and world-role translations through
// CellService::apply_entitlement_translations, which reuses the ordinary deterministic
// budget command and world grant/revoke authority. Each batch is bounded (1..32) and
// failures are counted without bypassing permissions; blocked rows are only retried when
// retry_blocked is explicitly enabled, so a misconfigured deployment never loops on
// permanent rejections. Unknown COMMITs stay pending for the next tick instead of being
// treated as failures or blind re-issues.
#pragma once

#include "oly/cell_svc/cell_service.hpp"
#include "oly/core/result.hpp"
#include "oly/entitlement/entitlement.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace oly::app {

struct EntitlementReconcileWorkerOptions {
    cell::TenantId tenant;
    PrincipalId actor;
    std::uint32_t batch_limit{entitlement::default_entitlement_translation_batch};
    std::chrono::milliseconds interval{1000};
    // When true, blocked translations are reset to pending and retried each tick.
    bool retry_blocked{};
    // Optional non-blocking observer invoked after each tick with its wall duration.
    // Exceptions are swallowed so a faulty observer can never break the worker loop.
    std::function<void(std::chrono::microseconds)> on_tick;
};

struct EntitlementReconcileTickResult {
    std::uint32_t budget_items{};
    std::uint32_t role_items{};
    std::uint32_t applied{};
    std::uint32_t blocked{};
    std::uint32_t unknown{};
    bool truncated{};
    // True when the batch could not be prepared or applied at all (missing service,
    // invalid options, unauthorized actor or storage failure); error_code explains why.
    bool failed{};
    std::string error_code;
};

// Stable operator alert code for a degraded tick, or nullptr when the tick is
// nominal. Blocked translations and pending work are alerted separately from hard
// failures but are not themselves readiness failures.
const char* entitlement_reconcile_alert_code(
    const EntitlementReconcileTickResult& result) noexcept;

// Cumulative bounded reconciliation diagnostics. `degraded()` reflects only the
// last tick's preparation/apply failure.
struct EntitlementReconcileWorkerDiagnostics {
    std::uint64_t ticks{};
    std::uint64_t budget_items{};
    std::uint64_t role_items{};
    std::uint64_t applied{};
    std::uint64_t blocked{};
    std::uint64_t unknown{};
    std::uint64_t failed{};
    std::uint64_t truncated_ticks{};
    EntitlementReconcileTickResult last{};

    bool degraded() const noexcept { return last.failed; }
};

Result<void> validate_entitlement_reconcile_worker_options(
    const EntitlementReconcileWorkerOptions& options);

class EntitlementReconcileWorker final {
public:
    EntitlementReconcileWorker(std::shared_ptr<cell_svc::CellService> service,
                               EntitlementReconcileWorkerOptions options);
    ~EntitlementReconcileWorker();
    EntitlementReconcileWorker(const EntitlementReconcileWorker&) = delete;
    EntitlementReconcileWorker& operator=(const EntitlementReconcileWorker&) = delete;

    // Starts one background thread that reconciles once immediately and then every
    // interval. Stop is idempotent and waits for an in-flight tick to finish.
    Result<void> start();
    void stop();
    bool running() const noexcept;

    // One synchronous bounded reconciliation. Safe to call without start(); ticks are
    // serialized so the same worker never runs two batches concurrently.
    EntitlementReconcileTickResult run_once();

    // Thread-safe cumulative counters and last-tick snapshot for readiness probes,
    // logs and operational diagnostics. Does not block on an in-flight tick.
    EntitlementReconcileWorkerDiagnostics diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::app
