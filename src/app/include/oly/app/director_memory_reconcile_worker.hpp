// OLY · app: bounded background reconciliation worker for F5++++ director injection ->
// memory translation ledgers.
//
// Every tick reconciles the tenant's pending injection translations through
// CellService::apply_director_memory_translations, which materializes each committed
// injection as an episode candidate revision of the injecting principal through the F3
// memory authority using deterministic memory commands. Each batch is bounded (1..32)
// and authorization stays inside the prepare query (active world + perm_director), so a
// worker actor without director authority simply sees no work instead of bypassing
// permissions. Blocked rows are only retried when retry_blocked is explicitly enabled,
// and ambiguous memory COMMITs stay pending for the next tick without blind re-issues.
#pragma once

#include "oly/cell_svc/cell_service.hpp"
#include "oly/core/result.hpp"
#include "oly/director/director.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace oly::app {

inline constexpr std::uint32_t default_director_memory_reconcile_batch = 8;

struct DirectorMemoryReconcileWorkerOptions {
    cell::TenantId tenant;
    PrincipalId actor;
    std::uint32_t batch_limit{default_director_memory_reconcile_batch};
    std::chrono::milliseconds interval{1000};
    // When true, blocked translations are reset to pending and retried each tick.
    bool retry_blocked{};
    // Optional non-blocking observer invoked after each tick with its wall duration.
    // Exceptions are swallowed so a faulty observer can never break the worker loop.
    std::function<void(std::chrono::microseconds)> on_tick;
};

struct DirectorMemoryReconcileTickResult {
    std::uint32_t items{};
    std::uint32_t applied{};
    std::uint32_t blocked{};
    std::uint32_t unknown{};
    bool truncated{};
    // True when the batch could not be prepared or applied at all (missing service,
    // invalid options or storage failure); error_code explains why.
    bool failed{};
    std::string error_code;
};

// Stable operator alert code for a degraded tick, or nullptr when the tick is nominal.
// Blocked translations and ambiguous pending rows are alerted separately from hard
// failures but are not themselves readiness failures.
const char* director_memory_reconcile_alert_code(
    const DirectorMemoryReconcileTickResult& result) noexcept;

// Cumulative bounded reconciliation diagnostics. `degraded()` reflects only the last
// tick's preparation/apply failure.
struct DirectorMemoryReconcileWorkerDiagnostics {
    std::uint64_t ticks{};
    std::uint64_t items{};
    std::uint64_t applied{};
    std::uint64_t blocked{};
    std::uint64_t unknown{};
    std::uint64_t failed{};
    std::uint64_t truncated_ticks{};
    DirectorMemoryReconcileTickResult last{};

    bool degraded() const noexcept { return last.failed; }
};

Result<void> validate_director_memory_reconcile_worker_options(
    const DirectorMemoryReconcileWorkerOptions& options);

class DirectorMemoryReconcileWorker final {
public:
    DirectorMemoryReconcileWorker(std::shared_ptr<cell_svc::CellService> service,
                                  DirectorMemoryReconcileWorkerOptions options);
    ~DirectorMemoryReconcileWorker();
    DirectorMemoryReconcileWorker(const DirectorMemoryReconcileWorker&) = delete;
    DirectorMemoryReconcileWorker& operator=(const DirectorMemoryReconcileWorker&) =
        delete;

    // Starts one background thread that reconciles once immediately and then every
    // interval. Stop is idempotent and waits for an in-flight tick to finish.
    Result<void> start();
    void stop();
    bool running() const noexcept;

    // One synchronous bounded reconciliation. Safe to call without start(); ticks are
    // serialized so the same worker never runs two batches concurrently.
    DirectorMemoryReconcileTickResult run_once();

    // Thread-safe cumulative counters and last-tick snapshot for readiness probes,
    // logs and operational diagnostics. Does not block on an in-flight tick.
    DirectorMemoryReconcileWorkerDiagnostics diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::app
