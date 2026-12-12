#include <oly/app/task_storage_host.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::app;
using namespace oly::cell;
using namespace std::chrono_literals;

namespace {
using Spool = TaskHandoffSpool;
using Status = TaskStorageShutdownStatus;
constexpr auto tags = "[app][task_storage_host]";
static_assert(!std::is_copy_constructible_v<TaskStorageShutdownSlot>);
static_assert(!std::is_move_constructible_v<TaskStorageShutdownSlot>);
static_assert(!std::is_copy_constructible_v<TaskStorageHost>);
static_assert(!std::is_move_constructible_v<TaskStorageHost>);
static_assert(std::is_nothrow_destructible_v<TaskStorageHost>);

template <class Id> Id identity(unsigned n) {
    Ulid::Bytes bytes{};
    bytes.back() = static_cast<std::byte>(n);
    return Id::from_bytes(bytes);
}
TaskStorageHandoffIdentity handoff_identity() {
    ContentId store;
    store.bytes.back() = std::byte{7};
    return {store, identity<CommandId>(8),
            partition_for({identity<TenantId>(2), identity<StreamId>(3)}), OwnerEpoch{1}};
}
struct Directory {
    std::filesystem::path path;
    Directory() {
        path = std::filesystem::temp_directory_path() /
               (std::string{"oly-task-host-"} + UlidFactory{}.next().str());
        REQUIRE(std::filesystem::create_directory(path));
    }
    ~Directory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};
struct LaneState {
    std::mutex mutex;
    std::condition_variable changed;
    bool claimed{};
    bool dispatched{};
    bool emit_claim{};
    bool fail_open{};
    bool store_destroyed{};
    bool executor_destroyed{};
    template <class Predicate> bool wait(Predicate predicate) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, 2s, predicate);
    }
};
TaskBoundaryOutcome confirmed() {
    TaskBoundaryOutcome out;
    out.observation = TaskBoundaryObservation::confirmed;
    return out;
}
class Store final : public TaskStore {
public:
    explicit Store(std::shared_ptr<LaneState> state) : state_(std::move(state)) {}
    ~Store() override {
        std::lock_guard lock(state_->mutex);
        state_->store_destroyed = true;
    }
    Result<std::vector<TaskClaim>> claim_due(PartitionId, OwnerEpoch, UnixMillis,
                                           UnixMillis, std::uint32_t) override {
        std::lock_guard lock(state_->mutex);
        std::vector<TaskClaim> out;
        if (state_->emit_claim) {
            TaskClaim claim;
            claim.task.id = identity<TaskId>(4);
            claim.task.stream = {identity<TenantId>(2), identity<StreamId>(3)};
            claim.task.origin = identity<CommandId>(5);
            claim.task.state = TaskState::claimed;
            claim.task.generation = claim.generation = Generation{2};
            claim.task.attempt = Attempt{1};
            claim.claim_until = UnixMillis{100000};
            out.push_back(std::move(claim));
            state_->emit_claim = false;
        }
        state_->claimed = true;
        state_->changed.notify_all();
        return out;
    }
    WriteOutcome install_result(const CommitBatch&, TaskId, Generation) override {
        ConfirmedReceipt receipt;
        return receipt;
    }
    TaskBoundaryOutcome begin_dispatch(const TaskDispatchIntent&) override { return confirmed(); }
    TaskBoundaryOutcome confirm_dispatch_sent(const TaskDispatchIntent&) override { return confirmed(); }
    TaskBoundaryOutcome retry_undispatched(const TaskClaimRef&) override { return confirmed(); }
    TaskBoundaryOutcome mark_dispatch_unknown(const TaskDispatchIntent&) override { return confirmed(); }
    Result<TaskRecoveryPage> scan_expired_claims(PartitionId, OwnerEpoch, std::uint32_t,
        const std::optional<TaskRecoveryCursor>&) override { return TaskRecoveryPage{}; }
    Result<void> recover_claim(const TaskClaimRef&, UnixMillis) override { return {}; }
private:
    std::shared_ptr<LaneState> state_;
};
class Executor final : public cell_svc::TaskExecutor {
public:
    explicit Executor(std::shared_ptr<LaneState> state) : state_(std::move(state)) {}
    ~Executor() override {
        std::lock_guard lock(state_->mutex);
        state_->executor_destroyed = true;
    }
    bool has_capacity() const noexcept override { return true; }
    cell_svc::TaskPreparation prepare(const TaskClaim&) override {
        cell_svc::TaskPreparation out;
        out.kind = cell_svc::TaskPreparation::Kind::dispatch;
        out.intent.supplier = "host-test";
        out.intent.effect_key = "stable-effect";
        return out;
    }
    void start(const TaskClaim&, const TaskDispatchIntent&) override {
        std::lock_guard lock(state_->mutex);
        state_->dispatched = true;
        state_->changed.notify_all();
    }
    std::uint32_t poll(std::vector<cell_svc::TaskCompletion>&, std::uint32_t) override { return 0; }
    void request_cancel(const StreamKey&, TaskId, Generation) noexcept override {}
private:
    std::shared_ptr<LaneState> state_;
};
struct Fixture {
    Directory directory;
    std::shared_ptr<LaneState> lane{std::make_shared<LaneState>()};
    bool fault_enabled{};
    Spool::FaultStage fault_stage{Spool::FaultStage::write};
    unsigned fault_visits{};
    std::unique_ptr<Spool> spool;
    std::unique_ptr<TaskStorageShutdownSlot> slot;

    Fixture() {
        const auto id = handoff_identity();
        Spool::Options spool_options;
        spool_options.directory = directory.path;
        spool_options.store_namespace = id.store_namespace;
        spool_options.partition = id.partition;
        spool_options.fault_hook = [this](auto stage) {
            ++fault_visits;
            return fault_enabled && stage == fault_stage;
        };
        auto opened = Spool::open(std::move(spool_options));
        REQUIRE(opened);
        spool = std::move(*opened);
        TaskStorageWorkerOptions options;
        options.require_result_journal = false;
        options.runner.partition = id.partition;
        options.runner.owner_epoch = id.source_epoch;
        options.pump_interval = 1ms;
        options.clock = [] { return UnixMillis{1}; };
        auto factory = [state = lane]() -> Result<std::unique_ptr<TaskStore>> {
            if (state->fail_open) return unexpected(err("test.host_open_failed"));
            return std::unique_ptr<TaskStore>(std::make_unique<Store>(state));
        };
        slot = std::make_unique<TaskStorageShutdownSlot>(id,
            std::make_unique<TaskStorageWorker>(options, std::move(factory),
                                               std::make_unique<Executor>(lane)));
    }
    ~Fixture() {
        // On assertion unwinding, recover test-owned evidence before the production
        // slot's fail-stop destructor. Never add an abandon escape hatch for tests.
        fault_enabled = false;
        if (slot && slot->status() != Status::confirmed) {
            try {
                TaskStorageHost cleanup(*slot, *spool);
                (void)cleanup.stop_join_publish(TaskStorageWorker::Clock::now());
            } catch (...) {
                std::terminate();
            }
        }
    }
    void start(bool with_claim = false) {
        lane->emit_claim = with_claim;
        REQUIRE(slot->worker()->start());
        REQUIRE(lane->wait([&] { return with_claim ? lane->dispatched : lane->claimed; }));
    }
    void check_one_snapshot(std::size_t unresolved) {
        auto ids = spool->scan(); REQUIRE(ids); REQUIRE(ids->size() == 1);
        CHECK(ids->front() == slot->identity().handoff_id);
        auto snapshot = spool->read(ids->front()); REQUIRE(snapshot);
        CHECK(snapshot->store_namespace == slot->identity().store_namespace);
        CHECK(snapshot->source_epoch == slot->identity().source_epoch);
        CHECK(snapshot->partition == slot->identity().partition);
        CHECK(snapshot->handoff.unresolved_claims.size() == unresolved);
        if (unresolved) {
            CHECK(snapshot->handoff.unresolved_claims.front().task == identity<TaskId>(4));
            CHECK(snapshot->handoff.unresolved_claims.front().generation == Generation{2});
        }
    }
};
} // namespace

TEST_CASE("Task storage host publishes a normal drain once and releases only after confirmation", tags) {
    Fixture f;
    TaskStorageHost host(*f.slot, *f.spool);
    CHECK(f.slot->status() == Status::armed);
    CHECK_FALSE(f.slot->release_after_confirmed());
    f.start();
    auto result = host.stop_join_publish(TaskStorageWorker::Clock::now() + 2s);
    REQUIRE(result); CHECK_FALSE(result->replayed);
    CHECK(f.slot->status() == Status::confirmed);
    REQUIRE(f.slot->future().valid());
    const auto* report = f.slot->stop_report_after_join(); REQUIRE(report);
    CHECK(report == &f.slot->future().get());
    CHECK(report->locally_drained); CHECK_FALSE(report->deadline_reached);
    CHECK(f.lane->store_destroyed); CHECK(f.lane->executor_destroyed);
    f.check_one_snapshot(0);
    const auto visits = f.fault_visits;
    REQUIRE(host.stop_join_publish(TaskStorageWorker::Clock::now()));
    CHECK(f.fault_visits == visits);
    REQUIRE(f.slot->release_after_confirmed());
    CHECK(f.slot->worker() == nullptr); CHECK_FALSE(f.slot->future().valid());
    CHECK(f.slot->stop_report_after_join() == nullptr);
    REQUIRE(f.slot->release_after_confirmed());
    REQUIRE(host.stop_join_publish(TaskStorageWorker::Clock::now()));
    CHECK(f.fault_visits == visits);
}

TEST_CASE("Task storage host deadline preserves unresolved claims through the spool", tags) {
    Fixture f;
    TaskStorageHost host(*f.slot, *f.spool);
    f.start(true);
    REQUIRE(host.stop_join_publish(TaskStorageWorker::Clock::now()));
    const auto* report = f.slot->stop_report_after_join(); REQUIRE(report);
    CHECK(report->deadline_reached); CHECK_FALSE(report->locally_drained);
    REQUIRE(report->handoff.unresolved_claims.size() == 1);
    f.check_one_snapshot(1);
}

TEST_CASE("Task storage host finalizes never-started and startup-failed workers", tags) {
    Fixture f;
    TaskStorageHost host(*f.slot, *f.spool);
    bool startup_failed = false;
    SECTION("never started remains armed until shutdown") {}
    SECTION("asynchronous store open fails") {
        startup_failed = true;
        f.lane->fail_open = true;
        REQUIRE(f.slot->worker()->start());
        REQUIRE(f.slot->worker()->wait_until(TaskStorageWorker::Clock::now() + 2s));
    }
    REQUIRE(host.stop_join_publish(TaskStorageWorker::Clock::now()));
    const auto* report = f.slot->stop_report_after_join(); REQUIRE(report);
    if (startup_failed) {
        CHECK(report->final.state == TaskStorageState::failed);
        CHECK(report->final.last_error.code == "test.host_open_failed");
    } else {
        CHECK(report->final.state == TaskStorageState::stopped);
        CHECK(report->locally_drained);
    }
    f.check_one_snapshot(0);
}

TEST_CASE("Task storage host destructor finalizes early return and exception unwinding", tags) {
    Fixture f;
    bool throw_from_scope = false;
    SECTION("early return") {}
    SECTION("scope unwinds") { throw_from_scope = true; }
    auto scope = [&] {
        TaskStorageHost host(*f.slot, *f.spool);
        f.start(true);
        if (throw_from_scope) throw std::runtime_error("test unwind");
    };
    if (throw_from_scope) CHECK_THROWS_AS(scope(), std::runtime_error);
    else scope();
    CHECK(f.slot->status() == Status::confirmed);
    CHECK_FALSE(f.slot->fallback_exception());
    REQUIRE(f.slot->worker() != nullptr);
    REQUIRE(f.slot->future().valid());
    f.check_one_snapshot(1);
}

TEST_CASE("Task storage host retains exact owners across spool faults and same-ID retries", tags) {
    for (const auto stage : {Spool::FaultStage::write, Spool::FaultStage::file_sync,
                            Spool::FaultStage::close, Spool::FaultStage::publish,
                            Spool::FaultStage::dir_sync}) {
        Fixture f;
        f.fault_enabled = true;
        f.fault_stage = stage;
        auto* worker = f.slot->worker();
        const TaskStorageStopReport* report = nullptr;
        const TaskClaimRef* claims = nullptr;
        {
            TaskStorageHost host(*f.slot, *f.spool);
            f.start(true);
            auto failed = host.stop_join_publish(TaskStorageWorker::Clock::now());
            REQUIRE_FALSE(failed);
            CHECK(f.slot->status() == Status::failed);
            CHECK_FALSE(f.slot->last_error().code.empty());
            CHECK_FALSE(f.slot->release_after_confirmed());
            REQUIRE(f.slot->future().valid());
            report = f.slot->stop_report_after_join(); REQUIRE(report);
            claims = report->handoff.unresolved_claims.data();
        } // destructor retries, still fails, and must leave the external owners intact
        CHECK(f.slot->status() == Status::failed);
        CHECK(f.slot->worker() == worker);
        CHECK(f.slot->stop_report_after_join() == report);
        CHECK(f.slot->future().valid());
        CHECK(report->handoff.unresolved_claims.data() == claims);
        CHECK_FALSE(f.slot->fallback_exception()); // ordinary error, not an exception
        f.fault_enabled = false;
        {
            TaskStorageHost retry(*f.slot, *f.spool);
            auto published = retry.stop_join_publish(TaskStorageWorker::Clock::now());
            REQUIRE(published);
            CHECK(published->replayed == (stage == Spool::FaultStage::dir_sync));
            CHECK(f.slot->stop_report_after_join() == report);
            CHECK(report->handoff.unresolved_claims.data() == claims);
            CHECK(f.slot->last_error().code.empty());
        }
        f.check_one_snapshot(1);
    }
}

TEST_CASE("Task storage host retains ownership on a permanent local scope error", tags) {
    Fixture f;
    Directory other;
    Spool::Options options;
    options.directory = other.path;
    options.store_namespace = handoff_identity().store_namespace;
    options.store_namespace.bytes.back() = std::byte{99};
    options.partition = handoff_identity().partition;
    auto opened = Spool::open(options); REQUIRE(opened);
    auto* worker = f.slot->worker();
    {
        TaskStorageHost wrong_spool(*f.slot, **opened);
        f.start(true);
        auto result = wrong_spool.stop_join_publish(TaskStorageWorker::Clock::now());
        REQUIRE_FALSE(result);
        CHECK(result.error().code == "app.task_handoff_spool.scope");
        CHECK_FALSE(f.slot->release_after_confirmed());
    }
    CHECK(f.slot->status() == Status::failed);
    CHECK(f.slot->worker() == worker);
    CHECK(f.slot->future().valid());
    REQUIRE(f.slot->stop_report_after_join());
    // Correct the external publisher, never mutate/discard the fixed snapshot identity.
    TaskStorageHost corrected(*f.slot, *f.spool);
    REQUIRE(corrected.stop_join_publish(TaskStorageWorker::Clock::now()));
    f.check_one_snapshot(1);
}

TEST_CASE("Task storage host refuses duplicate coordinators and null worker slots", tags) {
    CHECK_THROWS_AS(TaskStorageShutdownSlot(handoff_identity(), nullptr), std::invalid_argument);
    Fixture f;
    TaskStorageHost host(*f.slot, *f.spool);
    CHECK_THROWS_AS(TaskStorageHost(*f.slot, *f.spool), std::logic_error);
    REQUIRE(host.stop_join_publish(TaskStorageWorker::Clock::now()));
}

// Promise-publication failure has no injection seam yet: the coordinator uses the
// worker's joined accessor without touching get()/wait(). The worker-owned fallback
// and allocation-exception flag still need targeted fault injection. Slot destructor
// fail-stop is checked separately by oly.task_host_failstop; no production wiring.
