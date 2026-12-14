#include <oly/app/task_storage_host.hpp>
#include <oly/cell/commit_batch_codec.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/core/hash.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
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
using Admission = TaskStorageAdmission;
using RootState = PreventedRootState;
constexpr auto tags = "[app][task_storage_host]";
constexpr auto prevented_tags = "[app][task_storage_host][prevented_host]";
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
TaskClaim host_claim(unsigned task = 4) {
    TaskClaim claim;
    claim.task.id = identity<TaskId>(task);
    claim.task.stream = {identity<TenantId>(2), identity<StreamId>(3)};
    claim.task.origin = identity<CommandId>(5);
    claim.task.state = TaskState::claimed;
    claim.task.generation = claim.generation = Generation{2};
    claim.task.attempt = Attempt{1};
    claim.claim_until = UnixMillis{100000};
    return claim;
}
TaskResultKey result_key(const TaskClaimRef& claim) {
    return {claim.stream, claim.task, claim.generation, claim.attempt};
}
TaskInstallCandidate historical_root(OwnerEpoch current) {
    cell_svc::TaskKnownResult known;
    known.claim = host_claim(11);
    const auto& task = known.claim.task;
    known.intent.claim = {task.id, task.stream, OwnerEpoch{1}, task.generation, task.attempt};
    known.intent.supplier = "host-test";
    known.intent.effect_key = "root-effect";
    auto& completion = known.completion;
    completion.kind = cell_svc::TaskCompletion::Kind::delivered;
    completion.task = task.id;
    completion.stream = task.stream;
    completion.generation = task.generation;
    auto& batch = completion.result;
    batch.identity.key = {task.stream, identity<PrincipalId>(13), "task.result", task.origin};
    batch.identity.format = command_identity_version;
    batch.identity.issuer_generation = Generation{1};
    batch.identity.admission_until = UnixMillis{1000};
    batch.identity.authentication = sha256(std::vector<std::byte>{std::byte{1}});
    batch.digest.version = request_digest_version;
    batch.digest.hash = batch.identity.authentication;
    batch.guard.partition = partition_for(task.stream);
    batch.guard.epoch = known.intent.claim.epoch;
    batch.guard.required_permissions = 1;
    batch.terminal_state = CommandState::committed;
    batch.result = {std::byte{0x42}};
    auto bytes = cell_svc::encode_task_known_result(known); REQUIRE(bytes);
    TaskResultRecord record{known.intent.claim, cell_svc::task_result_codec_version,
                            std::move(*bytes), {}};
    record.claim.epoch = current;
    record.payload_digest = sha256(record.payload);
    batch.result_code = "saved-root"; // distinct from the original completion
    auto ref = install_candidate_ref(result_key(record.claim), batch); REQUIRE(ref);
    return {std::move(record), *ref, batch, batch.guard.epoch, false};
}
struct LaneState {
    std::mutex mutex;
    std::condition_variable changed;
    std::optional<TaskInstallCandidate> root;
    bool root_loaded{};
    bool prevented{};
    unsigned resolutions{};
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
class Store : public TaskStore {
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
            out.push_back(host_claim());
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
protected:
    std::shared_ptr<LaneState> state_;
};
class RecoveryStore final : public Store, public TaskResultJournal, public TaskInstallCandidateStore,
                            public TaskInstallCandidateLookup, public TaskInstallCandidateResolutionReader,
                            public TaskInstallSuccessorRecoveryReader, public TaskInstallSuccessorStore {
public:
    using Store::Store;
    Result<TaskInstallCandidatePage> scan_candidates(PartitionId, OwnerEpoch, std::uint32_t,
        const std::optional<TaskResultKey>& after) override {
        std::lock_guard lock(state_->mutex);
        TaskInstallCandidatePage page;
        if (!after && !state_->prevented) page.candidates.push_back(*state_->root);
        return page;
    }
    Result<TaskResultInstallation> confirm_candidate(const TaskInstallCandidateRequest& request) override {
        // Unlike the startup scan, confirmation runs only after the runner owns the root.
        std::lock_guard lock(state_->mutex);
        state_->root_loaded = request.candidate == state_->root->candidate;
        state_->changed.notify_all();
        TaskResultInstallation result;
        result.observation = TaskResultInstallationObservation::unresolved;
        return result;
    }
    Result<TaskInstallCandidateResolution> resolve_candidate(const TaskResultInstallationRequest& request,
        const InstallCandidateRef& ref) override {
        std::lock_guard lock(state_->mutex);
        ++state_->resolutions;
        const auto& root = *state_->root;
        if (!state_->prevented || ref != root.candidate || request.record.payload != root.record.payload ||
            request.record.claim.epoch != root.record.claim.epoch)
            return unexpected(err("test.unexpected_resolution"));
        return TaskInstallCandidateResolution{TaskInstallCandidateResolutionKind::root_prevented,
                                              root.candidate, std::nullopt};
    }
    Result<TaskResultPage> scan_retained_results(PartitionId, OwnerEpoch, std::uint32_t,
        const std::optional<TaskResultKey>&) override { return TaskResultPage{}; }
    Result<TaskInstallSuccessorPage> scan_successor_activations(PartitionId, OwnerEpoch, std::uint32_t,
        const std::optional<TaskResultKey>&) override { return TaskInstallSuccessorPage{}; }
    TaskBoundaryOutcome retain_result(const TaskResultRecord&) override { throw std::logic_error("retain"); }
    TaskInstallCandidateOutcome retain_candidate(const TaskResultRecord&, const CommitBatch&) override {
        throw std::logic_error("retain candidate");
    }
    WriteOutcome install_candidate(const TaskInstallCandidateRequest&) override {
        throw std::logic_error("install historical root");
    }
    Result<std::optional<TaskInstallCandidate>> lookup_candidate(
        const TaskResultInstallationRequest&) override { throw std::logic_error("lookup candidate"); }
    Result<std::optional<TaskInstallSuccessorDiscovery>> discover_successor_activation(
        const TaskResultInstallationRequest&) override { throw std::logic_error("discover successor"); }
    TaskBoundaryOutcome activate_successor(const TaskInstallSuccessorRequest&) override {
        throw std::logic_error("activate successor");
    }
    Result<std::optional<TaskInstallSuccessorActivation>> lookup_successor_activation(
        const TaskInstallSuccessorRequest&) override { throw std::logic_error("lookup successor"); }
    WriteOutcome install_successor(const TaskInstallSuccessorRequest&) override {
        throw std::logic_error("install successor");
    }
    Result<TaskResultInstallation> confirm_successor(const TaskInstallSuccessorRequest&) override {
        throw std::logic_error("confirm successor");
    }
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
    unsigned directory_syncs{};
    std::unique_ptr<Spool> spool;
    std::unique_ptr<TaskStorageShutdownSlot> slot;

    explicit Fixture(bool successor_recovery = false) {
        auto id = handoff_identity();
        if (successor_recovery) {
            id.source_epoch = OwnerEpoch{7};
            lane->root = historical_root(id.source_epoch);
        }
        Spool::Options spool_options;
        spool_options.directory = directory.path;
        spool_options.store_namespace = id.store_namespace;
        spool_options.partition = id.partition;
        spool_options.fault_hook = [this](auto stage) {
            ++fault_visits;
            if (stage == Spool::FaultStage::dir_sync) ++directory_syncs;
            return fault_enabled && stage == fault_stage;
        };
        auto opened = Spool::open(std::move(spool_options));
        REQUIRE(opened);
        spool = std::move(*opened);
        TaskStorageWorkerOptions options;
        options.require_result_journal = successor_recovery;
        options.runner.successor_recovery = successor_recovery;
        options.runner.partition = id.partition;
        options.runner.owner_epoch = id.source_epoch;
        options.pump_interval = 1ms;
        options.clock = [] { return UnixMillis{1}; };
        auto factory = [state = lane]() -> Result<std::unique_ptr<TaskStore>> {
            if (state->fail_open) return unexpected(err("test.host_open_failed"));
            if (state->root) return std::unique_ptr<TaskStore>(std::make_unique<RecoveryStore>(state));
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
        check_stop_snapshot(unresolved);
    }
    void check_stop_snapshot(std::size_t unresolved) {
        auto snapshot = spool->read(slot->identity().handoff_id); REQUIRE(snapshot);
        CHECK(snapshot->handoff.known_results.empty());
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
struct RootFixture : Fixture {
    RootFixture() : Fixture(true) {}
    const TaskInstallCandidate& root = *lane->root;
    const TaskResultKey key = result_key(root.record.claim);
    const CommandId root_id = identity<CommandId>(9);

    void load_and_prevent() {
        start(true); // Keep an unrelated dispatch in the ordinary stop report.
        REQUIRE(lane->wait([&] { return lane->root_loaded; }));
        std::lock_guard lock(lane->mutex);
        lane->prevented = true;
    }
    void retain(TaskStorageHost& host) {
        load_and_prevent();
        REQUIRE(host.request_prevented_root(key, root.candidate, root_id) == Admission::accepted);
        // The slot is occupied from admission, even if the lane has already finished.
        REQUIRE(host.request_prevented_root(key, root.candidate, root_id) == Admission::full);
        const auto deadline = TaskStorageWorker::Clock::now() + 2s;
        while (host.prevented_root_state() != RootState::retained &&
               TaskStorageWorker::Clock::now() < deadline) std::this_thread::sleep_for(1ms);
        REQUIRE(host.prevented_root_state() == RootState::retained);
        CHECK(slot->worker()->snapshot().state == TaskStorageState::running);
        CHECK_FALSE(slot->release_after_confirmed());
        auto ids = spool->scan(); REQUIRE(ids); CHECK(ids->empty());
    }
    void check_root_only() {
        auto ids = spool->scan(); REQUIRE(ids); REQUIRE(ids->size() == 1);
        CHECK(ids->front() == root_id);
        auto snapshot = spool->read(root_id); REQUIRE(snapshot);
        CHECK(snapshot->handoff_id == root_id);
        CHECK(snapshot->source_epoch == slot->identity().source_epoch);
        const auto& handoff = snapshot->handoff;
        REQUIRE(handoff.known_results.size() == 1);
        const auto& known = handoff.known_results.front();
        CHECK(known.requires_revalidation);
        CHECK(known.journal_confirmed);
        REQUIRE(known.journal_record);
        CHECK(known.journal_record->payload == root.record.payload);
        CHECK(known.journal_record->claim.epoch == snapshot->source_epoch);
        CHECK(known.intent.claim.epoch == OwnerEpoch{1});
        REQUIRE(known.pending_install_confirmation);
        auto ref = install_candidate_ref(key, *known.pending_install_confirmation); REQUIRE(ref);
        CHECK(*ref == root.candidate);
        CHECK_FALSE(known.successor_binding);
        REQUIRE(handoff.unresolved_claims.size() == 1);
        const auto& claim = handoff.unresolved_claims.front();
        CHECK(claim.stream == key.stream);
        CHECK(claim.task == key.task);
        CHECK(claim.generation == key.generation);
        CHECK(claim.attempt == key.attempt);
        CHECK(claim.epoch == slot->identity().source_epoch);
    }
    void check_both() {
        auto ids = spool->scan(); REQUIRE(ids); CHECK(ids->size() == 2);
        REQUIRE(spool->read(root_id));
        check_stop_snapshot(1);
        CHECK(lane->resolutions == 1);
        CHECK(slot->status() == Status::confirmed);
        REQUIRE(slot->release_after_confirmed());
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
    REQUIRE(f.slot->future().wait_for(2s) == std::future_status::ready);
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

TEST_CASE("Prevented root requests require a running recovery worker and a separate ID", prevented_tags) {
    SECTION("successor recovery disabled") {
        Fixture f;
        TaskStorageHost host(*f.slot, *f.spool);
        const auto root = historical_root(OwnerEpoch{7});
        f.start();
        REQUIRE(f.slot->worker()->snapshot().state == TaskStorageState::running);
        CHECK(host.request_prevented_root(result_key(root.record.claim), root.candidate,
                                          identity<CommandId>(9)) == Admission::closed);
        REQUIRE(host.stop_join_publish(TaskStorageWorker::Clock::now()));
        f.check_one_snapshot(0);
    }
    SECTION("rejected requests do not consume the transfer slot") {
        RootFixture f;
        TaskStorageHost host(*f.slot, *f.spool);
        CHECK(host.request_prevented_root(f.key, f.root.candidate, f.root_id) == Admission::closed);
        f.load_and_prevent();
        REQUIRE(host.request_prevented_root(f.key, f.root.candidate,
                                             f.slot->identity().handoff_id) == Admission::closed);
        CHECK(host.prevented_root_state() == RootState::empty);
        REQUIRE(host.request_prevented_root(f.key, f.root.candidate, f.root_id) == Admission::accepted);
    }
}

TEST_CASE("Running host retains one prevented root until explicit spool confirmation", prevented_tags) {
    RootFixture f;
    TaskStorageHost host(*f.slot, *f.spool);
    f.retain(host);
    CHECK(host.request_prevented_root(f.key, f.root.candidate, identity<CommandId>(10)) == Admission::full);
    bool retry = false;
    SECTION("first publication") {}
    SECTION("directory sync lost confirmation, retry the same ID and bytes") {
        f.fault_stage = Spool::FaultStage::dir_sync;
        f.fault_enabled = true;
        auto failed = host.publish_prevented_root(); REQUIRE_FALSE(failed);
        CHECK(failed.error().code == "app.task_handoff_spool.publication_unknown");
        REQUIRE(host.prevented_root_state() == RootState::retained);
        CHECK(host.request_prevented_root(f.key, f.root.candidate, identity<CommandId>(10)) == Admission::full);
        CHECK_FALSE(f.slot->release_after_confirmed());
        f.check_root_only();
        f.fault_enabled = false;
        retry = true;
    }
    auto published = host.publish_prevented_root(); REQUIRE(published);
    CHECK(published->replayed == retry);
    CHECK(host.prevented_root_state() == RootState::confirmed);
    CHECK(host.request_prevented_root(f.key, f.root.candidate, f.root_id) == Admission::closed);
    CHECK_FALSE(f.slot->release_after_confirmed());
    REQUIRE(f.slot->worker());
    CHECK(f.slot->worker()->snapshot().state == TaskStorageState::running);
    f.check_root_only();
    REQUIRE(host.stop_join_publish(TaskStorageWorker::Clock::now()));
    CHECK(host.request_prevented_root(f.key, f.root.candidate, identity<CommandId>(10)) == Admission::closed);
    f.check_both();
}

TEST_CASE("Shutdown confirms the retained root before publishing the original stop report", prevented_tags) {
    RootFixture f;
    TaskStorageHost host(*f.slot, *f.spool);
    f.retain(host);
    auto* worker = f.slot->worker();
    f.fault_stage = Spool::FaultStage::dir_sync;
    f.fault_enabled = true;
    auto unknown = host.stop_join_publish(TaskStorageWorker::Clock::now()); REQUIRE_FALSE(unknown);
    CHECK(unknown.error().code == "app.task_handoff_spool.publication_unknown");
    CHECK(host.prevented_root_state() == RootState::retained);
    CHECK(f.slot->status() == Status::failed);
    REQUIRE_FALSE(f.slot->release_after_confirmed());
    CHECK(f.slot->worker() == worker);
    f.check_root_only();

    // Exact replay needs no write. Fail the first new write, for the ordinary stop ID.
    f.fault_stage = Spool::FaultStage::write;
    auto failed = host.stop_join_publish(TaskStorageWorker::Clock::now()); REQUIRE_FALSE(failed);
    CHECK(failed.error().code == "app.task_handoff_spool.injected");
    REQUIRE(host.prevented_root_state() == RootState::confirmed);
    CHECK(f.slot->status() == Status::failed);
    REQUIRE_FALSE(f.slot->release_after_confirmed());
    REQUIRE(f.slot->future().valid());
    const auto* report = f.slot->stop_report_after_join(); REQUIRE(report);
    CHECK(report->handoff.known_results.empty());
    REQUIRE(report->handoff.unresolved_claims.size() == 1);
    CHECK(report->handoff.unresolved_claims.front().task == identity<TaskId>(4));
    f.check_root_only();

    f.fault_enabled = false;
    const auto syncs = f.directory_syncs;
    auto published = host.stop_join_publish(TaskStorageWorker::Clock::now()); REQUIRE(published);
    CHECK_FALSE(published->replayed);
    CHECK(f.directory_syncs == syncs + 1); // Only the ordinary snapshot needs publication.
    CHECK(f.slot->stop_report_after_join() == report);
    f.check_both();
}

TEST_CASE("A replacement host resumes the retained root after destructor publication fails", prevented_tags) {
    RootFixture f;
    auto* worker = f.slot->worker();
    {
        TaskStorageHost host(*f.slot, *f.spool);
        f.retain(host);
        f.fault_stage = Spool::FaultStage::dir_sync;
        f.fault_enabled = true;
    } // Destructor joins and loses confirmation of the root, before the ordinary snapshot.
    REQUIRE(f.slot->status() == Status::failed);
    CHECK(f.slot->last_error().code == "app.task_handoff_spool.publication_unknown");
    CHECK_FALSE(f.slot->fallback_exception());
    REQUIRE_FALSE(f.slot->release_after_confirmed());
    CHECK(f.slot->worker() == worker);
    REQUIRE(f.slot->future().valid());
    const auto* report = f.slot->stop_report_after_join(); REQUIRE(report);
    f.check_root_only();

    f.fault_enabled = false;
    TaskStorageHost retry(*f.slot, *f.spool);
    REQUIRE(retry.prevented_root_state() == RootState::retained);
    auto root = retry.publish_prevented_root(); REQUIRE(root);
    CHECK(root->replayed);
    CHECK(retry.prevented_root_state() == RootState::confirmed);
    REQUIRE_FALSE(f.slot->release_after_confirmed());
    f.check_root_only();
    auto stop = retry.stop_join_publish(TaskStorageWorker::Clock::now()); REQUIRE(stop);
    CHECK_FALSE(stop->replayed);
    CHECK(f.slot->stop_report_after_join() == report);
    CHECK(f.slot->last_error().code.empty());
    f.check_both();
}

// Promise-publication failure has no injection seam yet: the coordinator uses the
// worker's joined accessor without touching get()/wait(). The worker-owned fallback
// and allocation-exception flag still need targeted fault injection. Slot destructor
// fail-stop is checked separately by oly.task_host_failstop; no production wiring.
