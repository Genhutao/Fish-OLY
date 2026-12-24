#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <oly/app/task_storage_host.hpp>
#include <oly/app/task_storage_worker.hpp>
#include <oly/app/task_worker_config.hpp>
#include <oly/app/task_worker_ops.hpp>
#include <oly/app/text_task_executor.hpp>
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/cell_svc/text_task_revalidator.hpp>
#include <oly/core/ulid.hpp>
#include <oly/gateway/http_provider.hpp>
#include <oly/obs/metrics.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>

namespace {

namespace task_worker = oly::app::task_worker;

constexpr int invalid_config_exit = 2;
constexpr int runtime_failure_exit = 1;
constexpr auto stop_timeout = std::chrono::seconds{10};
constexpr auto stop_poll_interval = std::chrono::milliseconds{100};

// Only lock-free relaxed stores occur in the signal handler; main observes the flag.
std::atomic<bool> g_stop_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free,
              "signal flag must be lock-free for asynchronous signal handlers");

void on_stop_signal(int) noexcept { g_stop_requested.store(true, std::memory_order_relaxed); }

class ProcessEnvironment final {
public:
    [[nodiscard]] std::optional<std::string_view> get(const std::string_view name) const {
        const std::string key{name};
        const char* const value = std::getenv(key.c_str());
        if (value == nullptr) return std::nullopt;
        return std::string_view{value};
    }
    [[nodiscard]] std::optional<std::string_view> operator()(const std::string_view name) const {
        return get(name);
    }
};

int report_failure(const char* const code, const char* const message) {
    std::cerr << "{\"status\":\"error\",\"code\":\"" << code << "\",\"message\":\""
              << message << "\"}\n";
    return runtime_failure_exit;
}

struct StopOutcome {
    bool have_report{};
    oly::app::TaskStorageState state{oly::app::TaskStorageState::created};
    bool lane_exited{};
    bool locally_drained{};
    bool deadline_reached{};
    bool journal_flush_failed{};
    bool has_handoff{};
    bool collection_error{};
    std::size_t abandoned_controls{};
};

StopOutcome read_stop_outcome(const oly::app::TaskStorageWorker& worker) {
    const auto* const report = worker.stop_report_after_join();
    StopOutcome out;
    if (report == nullptr) return out;
    out.have_report = true;
    out.state = report->final.state;
    out.lane_exited = report->final.lane_exited;
    out.locally_drained = report->locally_drained;
    out.deadline_reached = report->deadline_reached;
    out.journal_flush_failed = report->journal_flush.failed != 0;
    out.has_handoff = !report->handoff.known_results.empty() ||
                      !report->handoff.unresolved_claims.empty();
    out.collection_error = !report->handoff.collection_error.code.empty();
    out.abandoned_controls = report->abandoned_controls;
    return out;
}

// Joins before borrowing the report; every field is copied while the worker owns it.
StopOutcome stop_and_join(oly::app::TaskStorageWorker& worker) {
    const auto retained_future =
        worker.stop(oly::app::TaskStorageWorker::Clock::now() + stop_timeout);
    (void)retained_future;
    worker.join();
    return read_stop_outcome(worker);
}

bool clean_stop(const StopOutcome& outcome, const bool handoff_published) noexcept {
    return outcome.have_report && outcome.state == oly::app::TaskStorageState::stopped &&
           outcome.lane_exited && outcome.locally_drained && !outcome.deadline_reached &&
           !outcome.journal_flush_failed && !outcome.collection_error &&
           (handoff_published || !outcome.has_handoff) &&
           outcome.abandoned_controls == 0;
}

struct OpsStartup {
    std::unique_ptr<oly::app::TaskWorkerOpsServer> server;
    const char* error{nullptr};
};

// Shared between the operations listener and the storage-lane pump observer. The
// histogram handle is owned here so the published raw target is valid for as long as
// the worker options (and therefore the callback) can run.
struct TaskWorkerOpsState {
    oly::obs::MetricRegistry registry{64};
    std::shared_ptr<oly::obs::Histogram> pump_duration;
    std::atomic<oly::obs::Histogram*> pump_target{nullptr};
};

// Optional operations listener: /health/live, /health/ready and /metrics. The handler
// only reads the worker's bounded snapshot and the metrics registry (no DB, no blocking
// IO). Registered observers read the same snapshot; stop flag flips readiness first.
OpsStartup start_ops(oly::app::TaskStorageWorker* worker, const task_worker::Config& config,
                     const std::shared_ptr<TaskWorkerOpsState>& state) {
    OpsStartup out;
    if (!config.ops_enabled()) return out;
    const auto registered = oly::app::register_task_worker_metrics(
        state->registry, [worker] { return worker->snapshot(); },
        [] { return g_stop_requested.load(std::memory_order_relaxed); });
    if (!registered) {
        out.error = "task_worker.ops_metrics_failed";
        return out;
    }
    auto pump = std::make_shared<oly::obs::Histogram>();
    if (auto r = state->registry.add_histogram(
            "oly_task_worker_pump_duration_seconds",
            "Storage lane pump duration in seconds",
            oly::obs::kDefaultLatencyBucketsMicros);
        r) {
        *pump = *r;
        state->pump_duration = std::move(pump);
        state->pump_target.store(state->pump_duration.get(), std::memory_order_release);
    } else {
        out.error = "task_worker.ops_metrics_failed";
        return out;
    }
    oly::app::TaskWorkerOpsOptions options;
    options.host = config.ops_host;
    options.port = *config.ops_port;
    options.allow_non_loopback_plaintext = config.ops_plaintext_allowed;
    auto server = std::make_unique<oly::app::TaskWorkerOpsServer>(
        [worker, state](const oly::app::OpsHttpRequest& request) {
            return oly::app::route_task_worker_ops(
                request, worker->snapshot(),
                g_stop_requested.load(std::memory_order_relaxed), state->registry);
        },
        std::move(options));
    const auto started = server->start();
    if (!started) {
        // Keep the histogram handle alive while the callback may still observe it;
        // clearing the atomic target is enough to stop new observations.
        state->pump_target.store(nullptr, std::memory_order_release);
        out.error = "task_worker.ops_bind_failed";
        return out;
    }
    out.server = std::move(server);
    return out;
}

int run(int argc, char** argv) {
    if (argc < 1) throw task_worker::ConfigError("task_worker.arguments");
    std::array<std::string_view, 2> args{};
    const auto count = static_cast<std::size_t>(argc - 1);
    if (count > args.size()) throw task_worker::ConfigError("task_worker.arguments");
    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) throw task_worker::ConfigError("task_worker.arguments");
        args[static_cast<std::size_t>(i - 1)] = std::string_view{argv[i]};
    }
    const auto command = task_worker::parse_arguments(
        std::span<const std::string_view>{args.data(), count});
    if (command.help) {
        std::cout << "Usage: oly-task-worker [--help]\n"
                     "Production worker for durable pure-text model tasks.\n"
                     "Configuration is read only from environment variables:\n"
                     "  required: OLY_CELL_DSN, OLY_CELL_PARTITION (0..65535),\n"
                     "    OLY_CELL_OWNER_EPOCH (>0), OLY_TEXT_TASK_PROVIDER,\n"
                     "    OLY_TEXT_TASK_MODEL, OLY_TEXT_TASK_CONFIG_VERSION,\n"
                     "    OLY_LLM_HOST\n"
                     "  optional: OLY_LLM_PORT, OLY_LLM_TARGET, OLY_LLM_MODEL, OLY_LLM_KEY,\n"
                     "    OLY_LLM_IO_THREADS (1..8), OLY_TASK_MAX_IN_FLIGHT (1..32),\n"
                     "    OLY_TASK_PUMP_INTERVAL_MS (1..60000),\n"
                     "    OLY_TASK_REQUIRE_INSTALL_CANDIDATES (0|1),\n"
                     "    OLY_TASK_REQUIRE_SUCCESSOR_RECOVERY (0|1),\n"
                     "    OLY_TASK_EXPIRE_DUE_COMMANDS (0|1),\n"
                     "    OLY_CELL_RECEIPT_RETENTION_MS (1..365 days),\n"
                     "    OLY_TASK_EXPIRY_INTERVAL_MS (1..3600000),\n"
                     "    OLY_TASK_MAX_EXPIRIES_PER_PUMP (1..64)\n"
                     "  optional durable stop report group: OLY_TASK_SPOOL_DIR +\n"
                     "    OLY_TASK_STORE_NAMESPACE (64 hex, non-zero); optional\n"
                     "    OLY_TASK_HANDOFF_ID (26-char non-nil ULID; generated when absent).\n"
                     "  optional operations HTTP listener group: OLY_TASK_OPS_PORT (1..65535),\n"
                     "    optional OLY_TASK_OPS_HOST (numeric address, default 127.0.0.1),\n"
                     "    OLY_TASK_OPS_PLAINTEXT_ALLOWED (0|1; required for non-loopback).\n"
                     "Exit: 0 clean shutdown, 2 invalid arguments/configuration, 1 startup/stop failure.\n";
        return 0;
    }

    const auto config = task_worker::parse_config(ProcessEnvironment{});
    auto ops_state = std::make_shared<TaskWorkerOpsState>();

    oly::gateway::HttpLLMProvider::Config llm_config;
    llm_config.host = config.llm_host;
    llm_config.port = std::to_string(config.llm_port);
    llm_config.target = config.llm_target;
    llm_config.model = config.llm_model;
    if (config.llm_key) llm_config.api_key = *config.llm_key;
    llm_config.io_threads = config.llm_io_threads;
    auto created_provider = oly::gateway::HttpLLMProvider::create(std::move(llm_config));
    if (!created_provider) {
        return report_failure("task_worker.start_failed", "Task worker failed to start.");
    }
    auto provider = std::move(*created_provider);

    auto source = std::make_shared<oly::app::HttpTextCompletionSource>(*provider);
    oly::app::TextTaskExecutorOptions executor_options;
    executor_options.max_in_flight = config.max_in_flight;
    executor_options.trusted_provider = config.text_task_provider;
    executor_options.trusted_model = config.text_task_model;
    executor_options.trusted_config_version = config.text_task_config_version;
    auto executor = std::make_unique<oly::app::TextTaskExecutor>(std::move(source),
                                                                 std::move(executor_options));

    oly::cell::PostgresStoreOptions store_options;
    store_options.connection_string = config.cell_dsn;
    store_options.connect_timeout_seconds = 10;
    store_options.statement_timeout_ms = 30000;
    store_options.lock_timeout_ms = 5000;
    store_options.client_query_timeout_ms = 30000;
    store_options.pool_size = 1;
    store_options.pool_acquire_timeout_ms = 5000;
    store_options.verify_schema = true;

    const oly::cell::PartitionId partition{config.cell_partition};
    const oly::cell::OwnerEpoch owner_epoch{config.cell_owner_epoch};
    oly::app::TaskStorageWorkerOptions worker_options;
    worker_options.runner.partition = partition;
    worker_options.runner.owner_epoch = owner_epoch;
    worker_options.runner.max_claims_per_pump = 8;
    worker_options.runner.max_dispatches_per_pump = 4;
    worker_options.runner.max_completions_per_pump = 8;
    worker_options.runner.max_recoveries_per_pump = 4;
    worker_options.runner.max_in_flight = config.max_in_flight;
    worker_options.runner.max_pending_recoveries = 8;
    worker_options.runner.max_retained_results_per_pump = 4;
    worker_options.runner.max_idempotent_retries = 1;
    worker_options.runner.claim_lease_ms = 30000;
    worker_options.runner.cancel_grace_ms = 5000;
    worker_options.runner.recovery_retry_ms = 1000;
    worker_options.runner.journal_required = true;
    worker_options.runner.candidate_required = config.require_install_candidates;
    worker_options.runner.successor_recovery = config.require_successor_recovery;
    worker_options.control_capacity = 32;
    worker_options.require_result_journal = true;
    worker_options.require_install_candidates = config.require_install_candidates;
    worker_options.require_successor_recovery = config.require_successor_recovery;
    worker_options.pump_interval = std::chrono::milliseconds{
        static_cast<std::int64_t>(config.pump_interval_ms)};
    worker_options.expire_due_commands = config.expire_due_commands;
    worker_options.expiry_retention_ms = config.receipt_retention_ms;
    worker_options.max_expiries_per_pump = config.max_expiries_per_pump;
    worker_options.expiry_interval = std::chrono::milliseconds{
        static_cast<std::int64_t>(config.expiry_interval_ms)};
    worker_options.on_pump = [ops_state](std::chrono::microseconds elapsed) {
        auto* histogram = ops_state->pump_target.load(std::memory_order_acquire);
        if (histogram == nullptr) return;
        const auto micros = elapsed.count();
        histogram->observe_micros(micros > 0 ? static_cast<std::uint64_t>(micros)
                                             : std::uint64_t{0});
    };

    auto revalidator_factory =
        [partition, owner_epoch](
            oly::cell::TaskStore& store, const oly::cell_svc::TaskRunnerOptions& runner)
        -> std::unique_ptr<oly::cell_svc::TaskResultRevalidator> {
        auto* const postgres = dynamic_cast<oly::cell::PostgresCellStore*>(&store);
        if (postgres == nullptr || runner.partition != partition ||
            runner.owner_epoch != owner_epoch) {
            return nullptr;
        }
        return std::make_unique<oly::cell_svc::TextTaskRevalidator>(
            *postgres, runner.partition, runner.owner_epoch);
    };

    auto worker = std::make_unique<oly::app::TaskStorageWorker>(
        std::move(worker_options),
        oly::app::make_task_postgres_store_factory(std::move(store_options)),
        std::move(executor), nullptr, std::move(revalidator_factory));

    if (std::signal(SIGINT, on_stop_signal) == SIG_ERR ||
        std::signal(SIGTERM, on_stop_signal) == SIG_ERR
#if defined(SIGBREAK)
        || std::signal(SIGBREAK, on_stop_signal) == SIG_ERR
#endif
    ) {
        worker.reset();
        return report_failure("task_worker.start_failed", "Task worker failed to start.");
    }

    if (config.spool_enabled()) {
        const oly::CommandId handoff_id = config.handoff_id.value_or(
            oly::CommandId::from_bytes(oly::UlidFactory{}.next().bytes()));
        const oly::app::TaskStorageHandoffIdentity identity{
            *config.store_namespace, handoff_id, partition, owner_epoch};
        oly::app::TaskHandoffSpool::Options spool_options;
        spool_options.directory = *config.spool_directory;
        spool_options.store_namespace = *config.store_namespace;
        spool_options.partition = partition;
        auto spool = oly::app::TaskHandoffSpool::open(std::move(spool_options));
        if (!spool) {
            worker.reset();
            return report_failure("task_worker.spool_open_failed",
                                  "Task worker failed to start.");
        }
        oly::app::TaskStorageShutdownSlot slot(identity, std::move(worker));
        {
            oly::app::TaskStorageHost host(slot, **spool);
            const auto started = slot.worker()->start();
            if (!started) {
                (void)host.stop_join_publish(
                    oly::app::TaskStorageWorker::Clock::now() + stop_timeout);
                return report_failure("task_worker.start_failed", "Task worker failed to start.");
            }
            auto ops = start_ops(slot.worker(), config, ops_state);
            if (ops.error != nullptr) {
                (void)host.stop_join_publish(
                    oly::app::TaskStorageWorker::Clock::now() + stop_timeout);
                return report_failure(ops.error, "Task worker failed to start.");
            }
            bool observed_failure = false;
            for (;;) {
                if (g_stop_requested.load(std::memory_order_relaxed)) break;
                const auto snapshot = slot.worker()->snapshot();
                if (snapshot.state == oly::app::TaskStorageState::failed ||
                    snapshot.lane_exited) {
                    observed_failure = true;
                    break;
                }
                std::this_thread::sleep_for(stop_poll_interval);
            }
            const auto published = host.stop_join_publish(
                oly::app::TaskStorageWorker::Clock::now() + stop_timeout);
            if (!published) {
                return report_failure("task_worker.stop_failed",
                                      "Task worker failed to stop cleanly.");
            }
            const auto outcome = read_stop_outcome(*slot.worker());
            if (observed_failure) {
                return report_failure("task_worker.start_failed",
                                      "Task worker failed to start or run.");
            }
            if (!clean_stop(outcome, true)) {
                return report_failure("task_worker.stop_failed",
                                      "Task worker failed to stop cleanly.");
            }
            return 0;
        }
    }

    const auto started = worker->start();
    if (!started) {
        (void)stop_and_join(*worker);
        return report_failure("task_worker.start_failed", "Task worker failed to start.");
    }
    auto ops = start_ops(worker.get(), config, ops_state);
    if (ops.error != nullptr) {
        (void)stop_and_join(*worker);
        return report_failure(ops.error, "Task worker failed to start.");
    }

    bool observed_failure = false;
    for (;;) {
        if (g_stop_requested.load(std::memory_order_relaxed)) break;
        const auto snapshot = worker->snapshot();
        if (snapshot.state == oly::app::TaskStorageState::failed || snapshot.lane_exited) {
            observed_failure = true;
            break;
        }
        std::this_thread::sleep_for(stop_poll_interval);
    }

    const auto outcome = stop_and_join(*worker);
    if (observed_failure) {
        return report_failure("task_worker.start_failed", "Task worker failed to start or run.");
    }
    if (!clean_stop(outcome, false)) {
        return report_failure("task_worker.stop_failed", "Task worker failed to stop cleanly.");
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const task_worker::ConfigError& error) {
        std::cerr << "{\"status\":\"error\",\"code\":\"" << error.code()
                  << "\",\"message\":\"Invalid task worker configuration.\"}\n";
        return invalid_config_exit;
    } catch (const std::exception&) {
        // Never disclose exception text: it may contain DSNs, keys or adapter details.
        std::cerr << "{\"status\":\"error\",\"code\":\"task_worker.internal\","
                     "\"message\":\"Task worker could not complete.\"}\n";
        return runtime_failure_exit;
    } catch (...) {
        std::cerr << "{\"status\":\"error\",\"code\":\"task_worker.internal\","
                     "\"message\":\"Task worker could not complete.\"}\n";
        return runtime_failure_exit;
    }
}
