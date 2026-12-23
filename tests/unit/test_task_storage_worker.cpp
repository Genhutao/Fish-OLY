#include <oly/app/task_storage_host.hpp>
#include <oly/app/task_storage_worker.hpp>
#include <oly/cell/commit_batch_codec.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/core/hash.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::cell;
using namespace oly::app;
using namespace std::chrono_literals;

namespace {
enum class RootScenario { queued, executing, resolution_error, resolution_exception };
struct Harness {
    std::mutex mutex;
    std::condition_variable changed;
    bool block_claim{};
    bool claim_entered{};
    bool release{};
    bool emit_claim{true};
    bool conflict{};
    bool journal_mode{};
    bool journal_fail{};
    bool journal_probe_fail{};
    bool candidate_mode{};
    bool candidate_probe_fail{};
    bool candidate_probe_scoped{};
    bool candidate_probe_before_claim{};
    unsigned candidate_scans{};
    unsigned candidate_writes{};
    std::thread::id candidate_lane;
    bool successor_probe_fail{};
    bool successor_probe_scoped{};
    bool successor_probe_ordered{};
    unsigned successor_scans{};
    RootScenario scenario{};
    TaskInstallCandidate root;
    bool root_loaded{};
    bool root_retried{};
    bool resolution_matched{};
    unsigned resolutions{};
    bool gate_timed_out{};
    bool replay_retained{};
    std::optional<TaskResultRecord> retained_record;
    unsigned fresh_installs{};
    unsigned retains{};
    unsigned journal_scans{};
    bool throw_install{};
    bool unknown_completion{};
    bool throw_poll_after_output{};
    bool stale_backlog{};
    unsigned polls{};
    unsigned pending_at_destruction{};
    bool lane_violation{};
    bool store_destroyed{};
    bool executor_destroyed{};
    unsigned starts{};
    unsigned installs{};
    unsigned unknowns{};
    bool expiry_mode{};
    unsigned expiries{};
    unsigned expiry_unknown{};
    unsigned expiry_not_committed{};
    std::uint32_t expiry_expired{};
    std::uint32_t expiry_marked{};
    std::vector<CommandExpiryRequest> expiry_requests;
    std::thread::id lane;
    TaskClaim claim;

    Harness() {
        claim.task.state = TaskState::claimed;
        claim.task.generation = Generation{2};
        claim.task.attempt = Attempt{1};
        claim.generation = Generation{2};
        claim.claim_until = UnixMillis{10000};
    }
    void check_lane() { lane_violation |= lane != std::this_thread::get_id(); }
    template<class Predicate> bool wait(Predicate predicate) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, 2s, predicate);
    }
    void unblock() {
        std::lock_guard lock(mutex);
        release = true;
        changed.notify_all();
    }
};
struct Unblock {
    std::shared_ptr<Harness> h;
    ~Unblock() { h->unblock(); }
};
TaskBoundaryOutcome confirmed() {
    TaskBoundaryOutcome out;
    out.observation = TaskBoundaryObservation::confirmed;
    return out;
}
class FakeStore : public TaskStore {
public:
    explicit FakeStore(std::shared_ptr<Harness> value) : h(std::move(value)) {}
    ~FakeStore() override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        h->store_destroyed = true;
    }
    Result<std::vector<TaskClaim>> claim_due(PartitionId, OwnerEpoch, UnixMillis,
                                             UnixMillis, std::uint32_t) override {
        std::unique_lock lock(h->mutex);
        h->check_lane();
        h->claim_entered = true;
        h->changed.notify_all();
        if (h->block_claim) h->changed.wait(lock, [&] { return h->release; });
        std::vector<TaskClaim> out;
        if (h->emit_claim) { out.push_back(h->claim); h->emit_claim = false; }
        return out;
    }
    WriteOutcome install_result(const CommitBatch& batch, TaskId, Generation) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        ++h->installs;
        if (h->replay_retained && batch.result_code == "fresh-batch") {
            ++h->fresh_installs;
            h->changed.notify_all();
            return UnknownCommit{batch.identity.key, err("test.fresh_commit_unknown")};
        }
        h->changed.notify_all();
        if (h->throw_install) throw std::runtime_error("test-only");
        if (h->conflict) return NotCommitted{err("cell.version_conflict")};
        ConfirmedReceipt receipt;
        return receipt;
    }
    TaskBoundaryOutcome begin_dispatch(const TaskDispatchIntent&) override { return boundary(); }
    TaskBoundaryOutcome confirm_dispatch_sent(const TaskDispatchIntent&) override { return boundary(); }
    TaskBoundaryOutcome retry_undispatched(const TaskClaimRef&) override { return boundary(); }
    TaskBoundaryOutcome mark_dispatch_unknown(const TaskDispatchIntent&) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        ++h->unknowns;
        h->changed.notify_all();
        return confirmed();
    }
    Result<TaskRecoveryPage> scan_expired_claims(PartitionId, OwnerEpoch, std::uint32_t,
        const std::optional<TaskRecoveryCursor>&) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        return TaskRecoveryPage{};
    }
    Result<void> recover_claim(const TaskClaimRef&, UnixMillis) override { return {}; }
private:
    TaskBoundaryOutcome boundary() {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        return confirmed();
    }
    std::shared_ptr<Harness> h;
};
class FakeExecutor final : public cell_svc::TaskExecutor {
public:
    explicit FakeExecutor(std::shared_ptr<Harness> value) : h(std::move(value)) {}
    ~FakeExecutor() override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        h->executor_destroyed = true;
        h->pending_at_destruction = static_cast<unsigned>(completions.size());
    }
    bool has_capacity() const noexcept override { return true; }
    cell_svc::TaskPreparation prepare(const TaskClaim&) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        cell_svc::TaskPreparation out;
        out.kind = cell_svc::TaskPreparation::Kind::dispatch;
        out.intent.supplier = "fake-only";
        out.intent.effect_key = "stable-key";
        out.intent.supplier_supports_idempotency = true;
        return out;
    }
    cell_svc::TaskCompletion completion_for(const TaskClaim& claim) const {
        cell_svc::TaskCompletion out;
        out.kind = h->unknown_completion ? cell_svc::TaskCompletion::Kind::unknown
                                        : cell_svc::TaskCompletion::Kind::delivered;
        out.task = claim.task.id;
        out.stream = claim.task.stream;
        out.generation = claim.generation;
        out.result.result = {std::byte{0x42}};
        if (h->journal_mode) {
            auto& b = out.result;
            b.identity.key = {claim.task.stream, PrincipalId::from_bytes(claim.task.id.bytes()),
                              "task.result", claim.task.origin};
            b.identity.format = command_identity_version;
            b.identity.issuer_generation = Generation{1};
            b.identity.admission_until = UnixMillis{1000};
            b.identity.authentication = sha256(std::span<const std::byte>{});
            b.digest.version = request_digest_version;
            b.digest.hash = b.identity.authentication;
            b.guard.partition = partition_for(claim.task.stream);
            b.guard.epoch = OwnerEpoch{1};
            b.guard.required_permissions = 1;
            b.terminal_state = CommandState::committed;
        }
        return out;
    }
    void start(const TaskClaim& claim, const TaskDispatchIntent&) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        ++h->starts;
        auto out = completion_for(claim);
        if (h->stale_backlog) {
            auto stale = out;
            stale.generation = Generation{1};
            for (unsigned i = 1; i < completion_capacity; ++i)
                completions.push_back(stale);
        }
        completions.push_back(std::move(out));
    }
    std::uint32_t poll(std::vector<cell_svc::TaskCompletion>& out, std::uint32_t limit) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        ++h->polls;
        std::uint32_t count = 0;
        while (!completions.empty() && count < limit) {
            out.push_back(std::move(completions.front()));
            completions.pop_front();
            ++count;
            if (h->throw_poll_after_output) throw std::runtime_error("test partial poll");
        }
        return count;
    }
    void request_cancel(const StreamKey&, TaskId, Generation) noexcept override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
    }
private:
    std::shared_ptr<Harness> h;
    std::deque<cell_svc::TaskCompletion> completions;
};
class DummyRevalidator final : public cell_svc::TaskResultRevalidator {
public:
    Result<std::optional<CommitBatch>> revalidate(const cell_svc::TaskKnownResult&) override {
        return std::optional<CommitBatch>{};
    }
};
class FreshRevalidator final : public cell_svc::TaskResultRevalidator {
public:
    Result<std::optional<CommitBatch>> revalidate(const cell_svc::TaskKnownResult& known) override {
        auto batch = known.completion.result; // preserve the full authenticated identity
        batch.guard.expected = StreamVersion{Sequence{7}, Revision{8}, Revision{9}, Revision{10}};
        batch.now = UnixMillis{123};
        batch.result_code = "fresh-batch";
        batch.result = {std::byte{0x99}};
        batch.current_state = {std::byte{0x77}};
        batch.retain_until = UnixMillis{9999};
        return std::optional<CommitBatch>{std::move(batch)};
    }
};
class JournalStore : public FakeStore, public TaskResultJournal {
public:
    explicit JournalStore(std::shared_ptr<Harness> value) : FakeStore(value), h(std::move(value)) {}
    TaskBoundaryOutcome retain_result(const TaskResultRecord& record) override {
        std::lock_guard lock(h->mutex);
        h->check_lane(); ++h->retains; h->changed.notify_all();
        if (h->replay_retained) h->retained_record = record;
        if (!h->journal_fail) return confirmed();
        TaskBoundaryOutcome out; out.observation = TaskBoundaryObservation::unknown;
        out.error = err("test.journal_unknown"); return out;
    }
    Result<TaskResultPage> scan_retained_results(PartitionId, OwnerEpoch, std::uint32_t,
        const std::optional<TaskResultKey>&) override {
        std::lock_guard lock(h->mutex);
        h->check_lane(); ++h->journal_scans;
        if (h->journal_probe_fail) return unexpected(err("test.journal_schema_missing"));
        TaskResultPage page;
        if (h->replay_retained && h->retained_record) page.records.push_back(*h->retained_record);
        return page;
    }
private:
    std::shared_ptr<Harness> h;
};
class ExpiryStore : public FakeStore, public CommandExpiryStore {
public:
    explicit ExpiryStore(std::shared_ptr<Harness> value)
        : FakeStore(value), h(std::move(value)) {}
    CommandExpiryOutcome expire_due_commands(const CommandExpiryRequest& request) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        ++h->expiries;
        h->expiry_requests.push_back(request);
        h->changed.notify_all();
        if (h->expiry_unknown > 0) {
            --h->expiry_unknown;
            return CommandExpiryUnknown{request.partition, request.owner_epoch,
                                        err("test.expiry_unknown")};
        }
        if (h->expiry_not_committed > 0) {
            --h->expiry_not_committed;
            return NotCommitted{err("test.expiry_not_committed")};
        }
        CommandExpiryReport report;
        report.expired = h->expiry_expired;
        report.reconciliation_marked = h->expiry_marked;
        return report;
    }
private:
    std::shared_ptr<Harness> h;
};
class CandidateStore : public JournalStore, public TaskInstallCandidateStore {
public:
    explicit CandidateStore(std::shared_ptr<Harness> value)
        : JournalStore(value), h(std::move(value)) {}
    TaskInstallCandidateOutcome retain_candidate(const TaskResultRecord&, const CommitBatch&) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        ++h->candidate_writes;
        TaskInstallCandidateOutcome out;
        out.boundary.observation = TaskBoundaryObservation::not_committed;
        out.boundary.error = err("test.unexpected_candidate_retain");
        return out;
    }
    Result<TaskInstallCandidatePage> scan_candidates(PartitionId partition, OwnerEpoch epoch,
        std::uint32_t limit, const std::optional<TaskResultKey>& after) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        if (h->candidate_scans == 0) {
            h->candidate_lane = std::this_thread::get_id();
            h->candidate_probe_scoped = partition == partition_for(h->claim.task.stream) &&
                epoch == OwnerEpoch{1} && limit == 1 && !after.has_value();
            h->candidate_probe_before_claim = !h->claim_entered;
        }
        ++h->candidate_scans;
        h->changed.notify_all();
        if (h->candidate_probe_fail) return unexpected(err("test.candidate_schema_missing"));
        TaskInstallCandidatePage page;
        return page;
    }
    WriteOutcome install_candidate(const TaskInstallCandidateRequest&) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        ++h->candidate_writes;
        NotCommitted out;
        out.reason = err("test.unexpected_candidate_install");
        return out;
    }
    Result<TaskResultInstallation> confirm_candidate(const TaskInstallCandidateRequest&) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        ++h->candidate_writes;
        return unexpected(err("test.unexpected_candidate_confirm"));
    }
protected:
    std::shared_ptr<Harness> h;
};

// The readiness scan is the only successor operation permitted with an empty store.
class ReaderStore : public CandidateStore, public TaskInstallSuccessorRecoveryReader {
public:
    using CandidateStore::CandidateStore;
    Result<std::optional<TaskInstallSuccessorDiscovery>> discover_successor_activation(
        const TaskResultInstallationRequest&) override {
        throw std::logic_error("unexpected successor discovery");
    }
    Result<TaskInstallSuccessorPage> scan_successor_activations(PartitionId partition,
        OwnerEpoch epoch, std::uint32_t limit, const std::optional<TaskResultKey>& after) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        if (h->successor_scans++ == 0) {
            h->successor_probe_scoped = partition == partition_for(h->claim.task.stream) &&
                epoch == OwnerEpoch{1} && limit == 1 && !after;
            h->successor_probe_ordered = h->journal_scans == 1 && h->candidate_scans == 1 &&
                !h->claim_entered && h->polls == 0;
        }
        if (h->successor_probe_fail)
            return unexpected(err("cell.schema_upgrade_required", "successors require migration 0010"));
        return TaskInstallSuccessorPage{};
    }
};
struct LookupPort : TaskInstallCandidateLookup {
    Result<std::optional<TaskInstallCandidate>> lookup_candidate(
        const TaskResultInstallationRequest&) override {
        throw std::logic_error("unexpected candidate lookup");
    }
};
struct SuccessorPort : TaskInstallSuccessorStore {
    TaskBoundaryOutcome activate_successor(const TaskInstallSuccessorRequest&) override {
        throw std::logic_error("unexpected successor activation");
    }
    Result<std::optional<TaskInstallSuccessorActivation>> lookup_successor_activation(
        const TaskInstallSuccessorRequest&) override {
        throw std::logic_error("unexpected successor lookup");
    }
    WriteOutcome install_successor(const TaskInstallSuccessorRequest&) override {
        throw std::logic_error("unexpected successor installation");
    }
    Result<TaskResultInstallation> confirm_successor(const TaskInstallSuccessorRequest&) override {
        throw std::logic_error("unexpected successor confirmation");
    }
};
template<class Base, class... Ports>
struct WithPorts final : Base, Ports... {
    using Base::Base;
};
using RecoveryStore = WithPorts<ReaderStore, LookupPort, SuccessorPort>;

class RootStore final : public ReaderStore, public LookupPort, public SuccessorPort,
                        public TaskInstallCandidateResolutionReader {
public:
    using ReaderStore::ReaderStore;
    Result<TaskInstallCandidatePage> scan_candidates(PartitionId, OwnerEpoch, std::uint32_t,
        const std::optional<TaskResultKey>& after) override {
        std::lock_guard lock(h->mutex);
        h->check_lane();
        TaskInstallCandidatePage page;
        if (!after && !h->root_loaded) page.candidates.push_back(h->root);
        return page;
    }
    Result<TaskResultInstallation> confirm_candidate(const TaskInstallCandidateRequest& request) override {
        std::unique_lock lock(h->mutex);
        h->check_lane();
        if (request.candidate != h->root.candidate) return unexpected(err("test.wrong_root"));
        // Only a real pump, never the readiness probe, owns the historical root here.
        h->root_loaded = true;
        h->root_retried = h->resolutions != 0;
        h->changed.notify_all();
        if (h->scenario == RootScenario::queued) wait_for_release(lock);
        return TaskResultInstallation{}; // unresolved under the historical guard
    }
    Result<TaskInstallCandidateResolution> resolve_candidate(
        const TaskResultInstallationRequest& request, const InstallCandidateRef& ref) override {
        std::unique_lock lock(h->mutex);
        h->check_lane();
        ++h->resolutions;
        h->changed.notify_all();
        h->resolution_matched = ref == h->root.candidate &&
            request.record.payload == h->root.record.payload &&
            request.record.claim.epoch == h->root.record.claim.epoch;
        if (!h->resolution_matched) return unexpected(err("test.wrong_evidence"));
        if (h->scenario == RootScenario::resolution_exception)
            throw std::runtime_error("test resolution exception");
        if (h->scenario == RootScenario::resolution_error)
            return unexpected(err("test.resolution_failed"));
        if (h->scenario == RootScenario::executing) wait_for_release(lock);
        return TaskInstallCandidateResolution{TaskInstallCandidateResolutionKind::root_prevented,
                                              ref, std::nullopt};
    }
private:
    void wait_for_release(std::unique_lock<std::mutex>& lock) {
        if (!h->changed.wait_for(lock, 5s, [&] { return h->release; })) h->gate_timed_out = true;
    }
};

template<class Store = CandidateStore>
TaskStoreFactory factory(const std::shared_ptr<Harness>& h) {
    return [h]() -> Result<std::unique_ptr<TaskStore>> {
        {
            std::lock_guard lock(h->mutex);
            h->lane = std::this_thread::get_id();
        }
        if (h->expiry_mode) return std::unique_ptr<TaskStore>(std::make_unique<ExpiryStore>(h));
        if (h->candidate_mode) return std::unique_ptr<TaskStore>(std::make_unique<Store>(h));
        if (h->journal_mode) return std::unique_ptr<TaskStore>(std::make_unique<JournalStore>(h));
        return std::unique_ptr<TaskStore>(std::make_unique<FakeStore>(h));
    };
}
unsigned expiry_calls(const std::shared_ptr<Harness>& h) {
    std::lock_guard lock(h->mutex);
    return h->expiries;
}
TaskStorageWorkerOptions options(const Harness& h) {
    TaskStorageWorkerOptions out;
    out.require_result_journal = false;
    out.runner.partition = partition_for(h.claim.task.stream);
    out.runner.owner_epoch = OwnerEpoch{1};
    out.control_capacity = 1;
    out.pump_interval = 1ms;
    out.expiry_interval = 1ms;
    out.clock = [] { return UnixMillis{1}; };
    return out;
}

struct WorkerSpoolDirectory {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        (std::string{"oly-worker-root-"} + UlidFactory{}.next().str());
    WorkerSpoolDirectory() { REQUIRE(std::filesystem::create_directory(path)); }
    ~WorkerSpoolDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

TaskResultKey seed_root(Harness& h, const FakeExecutor& executor, OwnerEpoch current) {
    h.emit_claim = false;
    h.journal_mode = h.candidate_mode = true;
    Ulid::Bytes bytes{};
    bytes.back() = std::byte{1};
    auto& task = h.claim.task;
    task.id = TaskId::from_bytes(bytes);
    task.origin = CommandId::from_bytes(bytes);
    task.stream = {TenantId::from_bytes(bytes), StreamId::from_bytes(bytes)};
    const TaskResultKey key{task.stream, task.id, task.generation, task.attempt};
    cell_svc::TaskKnownResult original;
    original.claim = h.claim;
    original.intent.claim = {task.id, task.stream, OwnerEpoch{1}, task.generation, task.attempt};
    original.intent.supplier = "fake-only";
    original.intent.effect_key = "stable-key";
    original.completion = executor.completion_for(h.claim);
    auto payload = cell_svc::encode_task_known_result(original);
    REQUIRE(payload);
    auto& root = h.root;
    root.record = {original.intent.claim, cell_svc::task_result_codec_version, std::move(*payload), {}};
    root.record.claim.epoch = current;
    root.record.payload_digest = sha256(root.record.payload);
    root.batch = original.completion.result;
    root.batch.result_code = "saved-root";
    root.created_epoch = root.batch.guard.epoch;
    auto ref = install_candidate_ref(key, root.batch);
    REQUIRE(ref);
    root.candidate = *ref;
    return key;
}

void check_root_evidence(const cell_svc::TaskRunnerHandoff& handoff, const TaskResultKey& key,
                         const TaskInstallCandidate& root) {
    REQUIRE(handoff.known_results.size() == 1);
    const auto& known = handoff.known_results.front();
    REQUIRE(known.journal_confirmed);
    REQUIRE(known.requires_revalidation);
    REQUIRE_FALSE(known.successor_binding);
    REQUIRE(known.journal_record);
    CHECK(known.journal_record->payload == root.record.payload);
    CHECK(known.journal_record->payload_digest == root.record.payload_digest);
    CHECK(known.journal_record->claim.epoch == root.record.claim.epoch);
    CHECK(known.intent.claim.epoch == OwnerEpoch{1});
    auto original = cell_svc::encode_task_known_result(known);
    REQUIRE(original);
    CHECK(*original == root.record.payload);
    REQUIRE(known.pending_install_confirmation);
    auto ref = install_candidate_ref(key, *known.pending_install_confirmation);
    REQUIRE(ref);
    CHECK(*ref == root.candidate);
    REQUIRE(handoff.unresolved_claims.size() == 1);
    const auto& claim = handoff.unresolved_claims.front();
    CHECK(claim.stream == key.stream);
    CHECK(claim.task == key.task);
    CHECK(claim.generation == key.generation);
    CHECK(claim.attempt == key.attempt);
    CHECK(claim.epoch == root.record.claim.epoch);
}
} // namespace

TEST_CASE("TaskStorageWorker preserves prevented root evidence through host shutdown",
          "[app][task_storage_worker][prevented_host]") {
    auto h = std::make_shared<Harness>();
    SECTION("stop cancels a queued request before resolution") { h->scenario = RootScenario::queued; }
    SECTION("stop waits for executing resolution and the host publishes separately") {
        h->scenario = RootScenario::executing;
    }
    SECTION("a resolution error leaves the root for ordinary shutdown") {
        h->scenario = RootScenario::resolution_error;
    }
    SECTION("a throwing resolution leaves the root for ordinary shutdown") {
        h->scenario = RootScenario::resolution_exception;
    }
    auto executor = std::make_unique<FakeExecutor>(h);
    const OwnerEpoch current{7};
    const auto key = seed_root(*h, *executor, current);
    auto opts = options(*h);
    opts.runner.owner_epoch = current;
    opts.require_successor_recovery = true;
    WorkerSpoolDirectory directory;
    TaskHandoffSpool::Options spool_options;
    spool_options.directory = directory.path;
    spool_options.partition = opts.runner.partition;
    spool_options.store_namespace.bytes.back() = std::byte{7};
    Ulid::Bytes bytes{};
    bytes.back() = std::byte{2};
    const TaskStorageHandoffIdentity id{spool_options.store_namespace, CommandId::from_bytes(bytes),
                                        opts.runner.partition, current};
    bytes.back() = std::byte{3};
    const auto root_id = CommandId::from_bytes(bytes);
    auto spool = TaskHandoffSpool::open(std::move(spool_options));
    REQUIRE(spool);
    TaskStorageShutdownSlot slot(id, std::make_unique<TaskStorageWorker>(
        opts, factory<RootStore>(h), std::move(executor)));
    TaskStorageHost host(slot, **spool);
    Unblock cleanup{h}; // Unwind before host joins, then detach the host before slot destruction.
    auto& worker = *slot.worker();
    REQUIRE(worker.start());
    REQUIRE(h->wait([&] { return h->root_loaded; }));
    REQUIRE(host.request_prevented_root(key, h->root.candidate, root_id) == TaskStorageAdmission::accepted);

    const bool queued = h->scenario == RootScenario::queued;
    const bool executing = h->scenario == RootScenario::executing;
    if (queued || executing) {
        if (executing) REQUIRE(h->wait([&] { return h->resolutions == 1; }));
        REQUIRE(host.prevented_root_state() == (queued ? PreventedRootState::queued
                                                       : PreventedRootState::executing));
        auto stopped = worker.stop(TaskStorageWorker::Clock::now());
        CHECK(host.prevented_root_state() == (queued ? PreventedRootState::closed
                                                    : PreventedRootState::executing));
        CHECK(stopped.wait_for(0s) == std::future_status::timeout);
        CHECK_FALSE(slot.release_after_confirmed());
        h->unblock();
        REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
        CHECK(host.prevented_root_state() == (queued ? PreventedRootState::closed
                                                    : PreventedRootState::retained));
    } else {
        // The next candidate retry proves that the lane finished the failed request.
        REQUIRE(h->wait([&] { return h->root_retried; }));
        CHECK(host.prevented_root_state() == PreventedRootState::failed);
        CHECK(worker.snapshot().state == TaskStorageState::running);
    }
    auto before = (*spool)->scan();
    REQUIRE(before);
    CHECK(before->empty());
    REQUIRE(host.stop_join_publish(TaskStorageWorker::Clock::now()));
    REQUIRE(slot.status() == TaskStorageShutdownStatus::confirmed);
    const auto* report = slot.stop_report_after_join();
    REQUIRE(report);
    CHECK(report->final.state == TaskStorageState::stopped);
    CHECK(report->final.lane_exited);
    CHECK(report->locally_drained == executing);
    CHECK_FALSE(h->gate_timed_out);
    CHECK_FALSE(h->lane_violation);
    CHECK(h->resolutions == (queued ? 0u : 1u));
    CHECK(h->resolution_matched == !queued);
    CHECK(h->starts == 0);
    CHECK(h->candidate_writes == 0);
    CHECK(h->installs == 0);
    auto ids = (*spool)->scan();
    REQUIRE(ids);
    auto ordinary = (*spool)->read(id.handoff_id);
    REQUIRE(ordinary);
    if (executing) {
        CHECK(host.prevented_root_state() == PreventedRootState::confirmed);
        CHECK(ids->size() == 2);
        CHECK(report->handoff.known_results.empty());
        CHECK(report->handoff.unresolved_claims.empty());
        CHECK(ordinary->handoff.known_results.empty());
        CHECK(ordinary->handoff.unresolved_claims.empty());
        auto separate = (*spool)->read(root_id);
        REQUIRE(separate);
        CHECK(separate->source_epoch == current);
        check_root_evidence(separate->handoff, key, h->root);
    } else {
        CHECK(host.prevented_root_state() == (queued ? PreventedRootState::closed
                                                    : PreventedRootState::failed));
        REQUIRE(ids->size() == 1);
        CHECK(ids->front() == id.handoff_id);
        check_root_evidence(report->handoff, key, h->root);
        check_root_evidence(ordinary->handoff, key, h->root);
    }
    REQUIRE(slot.release_after_confirmed());
}

TEST_CASE("TaskStorageWorker isolates blocking storage, bounds controls and coalesces ticks",
          "[app][task_storage_worker]") {
    auto h = std::make_shared<Harness>();
    h->block_claim = true;
    TaskStorageWorker worker(options(*h), factory(h), std::make_unique<FakeExecutor>(h));
    Unblock cleanup{h}; // releases the fake DB before worker destruction on assertion failure
    REQUIRE(worker.stop_report_after_join() == nullptr);
    worker.join(); // a pre-start no-op must not expose later lane writes
    REQUIRE(worker.stop_report_after_join() == nullptr);
    REQUIRE(worker.start());
    REQUIRE(h->wait([&] { return h->claim_entered; }));
    REQUIRE(worker.stop_report_after_join() == nullptr);
    REQUIRE(h->lane != std::this_thread::get_id());
    REQUIRE(worker.tick(UnixMillis{2}) == TaskStorageAdmission::accepted);
    REQUIRE(worker.tick(UnixMillis{3}) == TaskStorageAdmission::coalesced);
    REQUIRE(worker.cancel({}, {}, Generation{2}, UnixMillis{3}) == TaskStorageAdmission::accepted);
    REQUIRE(worker.cancel({}, {}, Generation{2}, UnixMillis{3}) == TaskStorageAdmission::full);
    REQUIRE(worker.quiesce());
    auto stopped = worker.stop(TaskStorageWorker::Clock::now());
    REQUIRE_FALSE(worker.wait_until(TaskStorageWorker::Clock::now()));
    REQUIRE(worker.stop_report_after_join() == nullptr);
    REQUIRE(worker.tick(UnixMillis{4}) == TaskStorageAdmission::closed);
    h->unblock();
    REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
    const auto& report = stopped.get();
    REQUIRE(worker.stop_report_after_join() == nullptr); // ready is not joined
    worker.join();
    REQUIRE(worker.stop_report_after_join() == &report);
    worker.join(); // nonjoinable after a completed join still exposes the same owner
    REQUIRE(worker.stop_report_after_join() == &report);
    REQUIRE(report.deadline_reached);
    REQUIRE_FALSE(report.locally_drained);
    REQUIRE(report.handoff.unresolved_claims.size() == 1);
    REQUIRE(report.abandoned_controls == 1);
    REQUIRE(report.final.ticks_coalesced == 1);
    REQUIRE(report.final.controls_rejected == 1);
    REQUIRE(h->store_destroyed);
    REQUIRE(h->executor_destroyed);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker reports pump durations and isolates observer failures",
          "[app][task_storage_worker]") {
    auto h = std::make_shared<Harness>();
    h->block_claim = true;
    auto opts = options(*h);
    std::atomic<std::size_t> observed{0};
    std::atomic<std::int64_t> last{-1};
    opts.on_pump = [&](std::chrono::microseconds elapsed) {
        last.store(elapsed.count(), std::memory_order_relaxed);
        observed.fetch_add(1, std::memory_order_relaxed);
        throw std::runtime_error("pump observer failed");
    };
    TaskStorageWorker worker(std::move(opts), factory(h), std::make_unique<FakeExecutor>(h));
    Unblock cleanup{h};
    REQUIRE(worker.start());
    REQUIRE(h->wait([&] { return h->claim_entered; }));
    h->unblock();
    const auto deadline = TaskStorageWorker::Clock::now() + 2s;
    while (observed.load(std::memory_order_relaxed) == 0 &&
           TaskStorageWorker::Clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(observed.load(std::memory_order_relaxed) >= 1);
    CHECK(last.load(std::memory_order_relaxed) >= 0);
    CHECK(worker.snapshot().pumps >= 1);
    auto stopped = worker.stop(TaskStorageWorker::Clock::now() + 2s);
    REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
    worker.join();
}

TEST_CASE("TaskStorageWorker builds a revalidator factory on the storage lane after store open",
          "[app][task_storage_worker][factory]") {
    auto h = std::make_shared<Harness>();
    h->emit_claim = false;
    h->journal_mode = true;
    bool expect_null = false;
    SECTION("valid factory produces a running worker") {}
    SECTION("null factory fails startup") {
        h->journal_mode = false;
        expect_null = true;
    }
    std::mutex observed_mutex;
    std::condition_variable observed_changed;
    bool factory_called = false;
    std::thread::id factory_lane{};
    TaskStorageWorker::StopFuture stopped;
    {
        TaskStorageWorker worker(options(*h), factory(h), std::make_unique<FakeExecutor>(h), nullptr,
            [&](TaskStore& store, const cell_svc::TaskRunnerOptions& runner)
                -> std::unique_ptr<cell_svc::TaskResultRevalidator> {
                std::lock_guard lock(observed_mutex);
                factory_called = true;
                factory_lane = std::this_thread::get_id();
                REQUIRE(runner.partition == partition_for(h->claim.task.stream));
                observed_changed.notify_all();
                if (dynamic_cast<TaskResultJournal*>(&store) == nullptr) return nullptr;
                return std::make_unique<DummyRevalidator>();
            });
        REQUIRE(worker.start());
        {
            std::unique_lock lock(observed_mutex);
            REQUIRE(observed_changed.wait_for(lock, 2s, [&] { return factory_called; }));
        }
        REQUIRE(factory_lane == h->lane);
        REQUIRE(factory_lane != std::this_thread::get_id());
        const auto expected = expect_null ? TaskStorageState::failed : TaskStorageState::running;
        const auto deadline = TaskStorageWorker::Clock::now() + 2s;
        while (worker.snapshot().state != expected &&
               TaskStorageWorker::Clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(worker.snapshot().state == expected);
        if (expect_null) {
            REQUIRE(worker.snapshot().last_error.code == "app.task_revalidator_null");
        }
        stopped = worker.stop(TaskStorageWorker::Clock::now());
    }
    REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
    REQUIRE(stopped.get().final.lane_exited);
}

TEST_CASE("TaskStorageWorker transfers known result on deadline or storage exception",
          "[app][task_storage_worker]") {
    auto h = std::make_shared<Harness>();
    h->conflict = true;
    SECTION("deadline ends repeated version conflicts") {}
    SECTION("exception after poll retains completion") { h->throw_install = true; }
    TaskStorageWorker::StopFuture stopped;
    {
        TaskStorageWorker worker(options(*h), factory(h), std::make_unique<FakeExecutor>(h));
        REQUIRE(worker.start());
        REQUIRE(h->wait([&] { return h->installs > 0; }));
        stopped = worker.stop(TaskStorageWorker::Clock::now());
        REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
        REQUIRE(worker.stop_report_after_join() == nullptr);
        worker.join();
        const auto* joined = worker.stop_report_after_join();
        REQUIRE(joined == &stopped.get());
        REQUIRE(joined->handoff.known_results.size() == 1);
        REQUIRE(joined->handoff.known_results.front().completion.result.result ==
                std::vector<std::byte>{std::byte{0x42}});
    }
    const auto& report = stopped.get(); // owned handoff outlives the worker
    REQUIRE_FALSE(report.locally_drained);
    REQUIRE(report.handoff.known_results.size() == 1);
    const auto& known = report.handoff.known_results.front();
    REQUIRE(known.completion.result.result == std::vector<std::byte>{std::byte{0x42}});
    REQUIRE(known.claim.generation == Generation{2});
    REQUIRE(known.intent.supplier == "fake-only");
    REQUIRE(known.intent.effect_key == "stable-key");
    REQUIRE(report.handoff.unresolved_claims.size() == 1);
    REQUIRE(h->starts == 1);
    REQUIRE_FALSE(h->lane_violation);
    if (h->throw_install) REQUIRE(report.final.state == TaskStorageState::failed);
}

TEST_CASE("TaskStorageWorker command expiry is explicit opt-in and validates options",
          "[app][task_storage_worker][expiry]") {
    auto h = std::make_shared<Harness>();
    h->expiry_mode = true;
    h->emit_claim = false;
    auto opts = options(*h);
    REQUIRE_FALSE(opts.expire_due_commands);
    REQUIRE(opts.max_expiries_per_pump == 8);
    REQUIRE(opts.expiry_retention_ms == 0);

    SECTION("default disabled never calls expire_due_commands") {
        TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
        REQUIRE(worker.start());
        REQUIRE(h->wait([&] { return h->claim_entered; }));
        auto stopped = worker.stop(TaskStorageWorker::Clock::now() + 1s);
        REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
        worker.join();
        REQUIRE(expiry_calls(h) == 0);
        REQUIRE(stopped.get().final.state == TaskStorageState::stopped);
        REQUIRE(stopped.get().final.commands_expired == 0);
        REQUIRE(stopped.get().final.command_expiries_marked == 0);
        REQUIRE(stopped.get().final.command_expiry_errors == 0);
    }
    SECTION("enabled requires positive retention") {
        opts.expire_due_commands = true;
        opts.expiry_retention_ms = 0;
    }
    SECTION("enabled rejects negative retention") {
        opts.expire_due_commands = true;
        opts.expiry_retention_ms = -5;
    }
    SECTION("enabled rejects zero limit") {
        opts.expire_due_commands = true;
        opts.expiry_retention_ms = 1000;
        opts.max_expiries_per_pump = 0;
    }
    SECTION("enabled rejects limit above 64") {
        opts.expire_due_commands = true;
        opts.expiry_retention_ms = 1000;
        opts.max_expiries_per_pump = 65;
    }
    SECTION("enabled rejects nonpositive expiry interval") {
        opts.expire_due_commands = true;
        opts.expiry_retention_ms = 1000;
        opts.expiry_interval = std::chrono::milliseconds{0};
    }
    SECTION("enabled rejects expiry interval above one hour") {
        opts.expire_due_commands = true;
        opts.expiry_retention_ms = 1000;
        opts.expiry_interval = std::chrono::milliseconds{3600001};
    }
    if (opts.expire_due_commands) {
        TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
        auto started = worker.start();
        REQUIRE_FALSE(started);
        REQUIRE(started.error().code == "app.invalid_task_worker_options");
        REQUIRE(expiry_calls(h) == 0);
    }
}

TEST_CASE("TaskStorageWorker fails startup when enabled command expiry port is missing",
          "[app][task_storage_worker][expiry]") {
    auto h = std::make_shared<Harness>();
    h->emit_claim = false;
    auto opts = options(*h);
    opts.expire_due_commands = true;
    opts.expiry_retention_ms = 60000;
    opts.max_expiries_per_pump = 4;
    TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
    REQUIRE(worker.start());
    REQUIRE(worker.wait_until(TaskStorageWorker::Clock::now() + 2s));
    worker.join();
    const auto* report = worker.stop_report_after_join();
    REQUIRE(report != nullptr);
    REQUIRE(report->final.state == TaskStorageState::failed);
    REQUIRE(report->final.last_error.code == "app.command_expiry_missing");
    REQUIRE(report->final.pumps == 0);
    REQUIRE_FALSE(h->claim_entered);
    REQUIRE(h->expiries == 0);
    REQUIRE(h->store_destroyed);
    REQUIRE(h->executor_destroyed);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker classifies command expiry operator alerts",
          "[app][task_storage_worker][expiry]") {
    CommandExpiryReport report;
    report.expired = 1;
    report.reconciliation_marked = 2;
    CHECK(task_command_expiry_alert_code(report) == nullptr);

    const CommandExpiryOutcome rejected =
        NotCommitted{err("cell.rejected", "rejected")};
    CHECK(std::string_view{task_command_expiry_alert_code(rejected)} ==
          "cell.command_expiry_rejected");
    const CommandExpiryOutcome unknown = CommandExpiryUnknown{
        PartitionId{0}, OwnerEpoch{1}, err("test.unknown", "unknown")};
    CHECK(std::string_view{task_command_expiry_alert_code(unknown)} ==
          "cell.command_expiry_unknown");
}

TEST_CASE("TaskStorageWorker command expiry passes bounded request and counts confirmed results",
          "[app][task_storage_worker][expiry]") {
    auto h = std::make_shared<Harness>();
    h->expiry_mode = true;
    h->emit_claim = false;
    h->expiry_expired = 2;
    h->expiry_marked = 3;
    auto opts = options(*h);
    opts.expire_due_commands = true;
    opts.expiry_retention_ms = 45000;
    opts.max_expiries_per_pump = 17;
    TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
    REQUIRE(worker.start());
    REQUIRE(h->wait([&] { return h->expiries >= 2; }));
    auto stopped = worker.stop(TaskStorageWorker::Clock::now() + 1s);
    REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
    worker.join();
    const auto& report = stopped.get();
    const auto calls = h->expiries;
    REQUIRE(calls >= 2);
    REQUIRE(report.final.state == TaskStorageState::stopped);
    REQUIRE(report.final.last_error.code.empty());
    REQUIRE(report.final.command_expiry_errors == 0);
    REQUIRE(h->expiry_requests.size() == calls);
    for (const auto& request : h->expiry_requests) {
        REQUIRE(request.partition == opts.runner.partition);
        REQUIRE(request.owner_epoch == opts.runner.owner_epoch);
        REQUIRE(request.retention_ms == 45000);
        REQUIRE(request.limit == 17);
    }
    REQUIRE(report.final.commands_expired == 2u * calls);
    REQUIRE(report.final.command_expiries_marked == 3u * calls);
    REQUIRE(report.final.pumps >= calls);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker keeps running and retries failed command expiry outcomes",
          "[app][task_storage_worker][expiry]") {
    auto h = std::make_shared<Harness>();
    h->expiry_mode = true;
    h->emit_claim = false;
    h->expiry_expired = 1;
    h->expiry_marked = 2;
    const char* expected_error = "";
    SECTION("unknown outcome is retried on the next pump") {
        h->expiry_unknown = 1;
        expected_error = "test.expiry_unknown";
    }
    SECTION("not committed outcome is retried on the next pump") {
        h->expiry_not_committed = 1;
        expected_error = "test.expiry_not_committed";
    }
    auto opts = options(*h);
    opts.expire_due_commands = true;
    opts.expiry_retention_ms = 60000;
    opts.max_expiries_per_pump = 8;
    TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
    REQUIRE(worker.start());
    REQUIRE(h->wait([&] { return h->expiries >= 2; }));
    REQUIRE(worker.snapshot().state == TaskStorageState::running);
    REQUIRE(worker.snapshot().command_expiry_errors == 1);
    REQUIRE(worker.snapshot().last_error.code == expected_error);
    auto stopped = worker.stop(TaskStorageWorker::Clock::now() + 1s);
    REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
    worker.join();
    const auto& report = stopped.get();
    const auto calls = h->expiries;
    REQUIRE(calls >= 2);
    REQUIRE(report.final.state == TaskStorageState::stopped);
    REQUIRE(report.final.last_error.code == expected_error);
    REQUIRE(report.final.command_expiry_errors == 1);
    REQUIRE(report.final.commands_expired == calls - 1);
    REQUIRE(report.final.command_expiries_marked == 2u * (calls - 1));
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker suppresses command expiry during quiesce and stop",
          "[app][task_storage_worker][expiry]") {
    auto h = std::make_shared<Harness>();
    h->expiry_mode = true;
    h->emit_claim = false;
    h->expiry_expired = 1;
    h->expiry_marked = 1;
    auto opts = options(*h);
    opts.expire_due_commands = true;
    opts.expiry_retention_ms = 60000;
    opts.max_expiries_per_pump = 8;
    SECTION("quiesce suppresses expiry while the lane keeps pumping") {
        TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
        REQUIRE(worker.start());
        REQUIRE(h->wait([&] { return h->expiries >= 1; }));
        REQUIRE(worker.quiesce());
        const auto quiesce_deadline = TaskStorageWorker::Clock::now() + 2s;
        while (worker.snapshot().state != TaskStorageState::quiescing &&
               TaskStorageWorker::Clock::now() < quiesce_deadline) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(worker.snapshot().state == TaskStorageState::quiescing);
        REQUIRE(worker.snapshot().quiesced);
        const auto calls = expiry_calls(h);
        const auto pumps = worker.snapshot().pumps;
        const auto pump_deadline = TaskStorageWorker::Clock::now() + 2s;
        while (worker.snapshot().pumps < pumps + 2 &&
               TaskStorageWorker::Clock::now() < pump_deadline) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(worker.snapshot().pumps >= pumps + 2);
        REQUIRE(expiry_calls(h) == calls);
        auto stopped = worker.stop(TaskStorageWorker::Clock::now() + 1s);
        REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
        worker.join();
        REQUIRE(stopped.get().final.state == TaskStorageState::stopped);
        REQUIRE(stopped.get().final.command_expiry_errors == 0);
        REQUIRE(stopped.get().final.commands_expired == calls);
    }
    SECTION("stop suppresses expiry while the lane keeps draining") {
        h->emit_claim = true;
        h->conflict = true;
        TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
        REQUIRE(worker.start());
        REQUIRE(h->wait([&] { return h->installs > 0 && h->expiries >= 1; }));
        auto stopped = worker.stop(TaskStorageWorker::Clock::now() + 2s);
        const auto quiesce_deadline = TaskStorageWorker::Clock::now() + 2s;
        while (!worker.snapshot().quiesced && TaskStorageWorker::Clock::now() < quiesce_deadline) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(worker.snapshot().quiesced);
        const auto calls = expiry_calls(h);
        const auto pumps = worker.snapshot().pumps;
        const auto pump_deadline = TaskStorageWorker::Clock::now() + 2s;
        while (worker.snapshot().pumps < pumps + 2 &&
               TaskStorageWorker::Clock::now() < pump_deadline) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(worker.snapshot().pumps >= pumps + 2);
        REQUIRE(expiry_calls(h) == calls);
        auto shortened = worker.stop(TaskStorageWorker::Clock::now());
        REQUIRE(shortened.wait_for(2s) == std::future_status::ready);
        worker.join();
        REQUIRE(stopped.get().final.state == TaskStorageState::stopped);
        REQUIRE(stopped.get().final.command_expiry_errors == 0);
        REQUIRE(stopped.get().final.commands_expired == calls);
    }
}

TEST_CASE("TaskStorageWorker reports unknown without resending or claiming business completion",
          "[app][task_storage_worker]") {
    auto h = std::make_shared<Harness>();
    h->unknown_completion = true;
    TaskStorageWorker worker(options(*h), factory(h), std::make_unique<FakeExecutor>(h));
    REQUIRE(worker.start());
    REQUIRE(h->wait([&] { return h->unknowns == 1; }));
    auto stopped = worker.stop(TaskStorageWorker::Clock::now() + 1s);
    REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
    worker.join();
    REQUIRE(stopped.get().locally_drained);
    REQUIRE(stopped.get().final.unknown == 1);
    REQUIRE(stopped.get().handoff.known_results.empty());
    REQUIRE(h->starts == 1);
    REQUIRE(h->installs == 0);
}

TEST_CASE("TaskStorageWorker startup failure closes admission and remains joinable",
          "[app][task_storage_worker]") {
    auto h = std::make_shared<Harness>();
    auto failing = [h]() -> Result<std::unique_ptr<TaskStore>> {
        { std::lock_guard lock(h->mutex); h->lane = std::this_thread::get_id(); }
        return unexpected(err("test.open_failed"));
    };
    TaskStorageWorker worker(options(*h), failing, std::make_unique<FakeExecutor>(h));
    REQUIRE(worker.start());
    REQUIRE(worker.wait_until(TaskStorageWorker::Clock::now() + 2s));
    REQUIRE(worker.stop_report_after_join() == nullptr);
    worker.join();
    const auto* joined = worker.stop_report_after_join();
    REQUIRE(joined != nullptr); // no stop() call is needed after failed startup
    REQUIRE(joined->final.state == TaskStorageState::failed);
    REQUIRE(joined->final.last_error.code == "test.open_failed");
    worker.join();
    REQUIRE(worker.stop_report_after_join() == joined);
    auto stopped = worker.stop(TaskStorageWorker::Clock::now());
    REQUIRE(joined == &stopped.get());
    REQUIRE(stopped.get().final.state == TaskStorageState::failed);
    REQUIRE(stopped.get().final.last_error.code == "test.open_failed");
    REQUIRE(worker.tick(UnixMillis{1}) == TaskStorageAdmission::closed);
    REQUIRE_FALSE(worker.start());
    REQUIRE(h->executor_destroyed);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker catches partial poll exceptions and completes owned stop report",
          "[app][task_storage_worker][exception]") {
    auto h = std::make_shared<Harness>();
    h->throw_poll_after_output = true;
    SECTION("current result transferred by throwing pump poll") {}
    SECTION("throwing stale output leaves current result for final bounded drain") {
        h->stale_backlog = true;
    }
    auto opts = options(*h);
    opts.runner.max_in_flight = 1;
    TaskStorageWorker::StopFuture stopped;
    {
        TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
        REQUIRE(worker.start());
        REQUIRE(worker.wait_until(TaskStorageWorker::Clock::now() + 2s));
        stopped = worker.stop(TaskStorageWorker::Clock::now());
        worker.join();
    }
    const auto& report = stopped.get();
    REQUIRE(report.final.state == TaskStorageState::failed);
    REQUIRE(report.final.lane_exited);
    REQUIRE_FALSE(report.locally_drained);
    REQUIRE(report.handoff.known_results.size() == 1);
    REQUIRE(report.handoff.known_results[0].completion.result.result ==
            std::vector<std::byte>{std::byte{0x42}});
    REQUIRE(report.handoff.unresolved_claims.size() == 1);
    REQUIRE(h->pending_at_destruction == 0);
    REQUIRE(h->store_destroyed);
    REQUIRE(h->executor_destroyed);
    REQUIRE_FALSE(h->lane_violation);
    REQUIRE(h->polls <= cell_svc::TaskExecutor::completion_capacity + 3);
}

TEST_CASE("TaskStorageWorker startup exception fulfills failed report on its lane",
          "[app][task_storage_worker][exception]") {
    auto h = std::make_shared<Harness>();
    auto failing = [h]() -> Result<std::unique_ptr<TaskStore>> {
        { std::lock_guard lock(h->mutex); h->lane = std::this_thread::get_id(); }
        throw std::runtime_error("adapter-private-text");
    };
    TaskStorageWorker worker(options(*h), failing, std::make_unique<FakeExecutor>(h));
    REQUIRE(worker.start());
    REQUIRE(worker.wait_until(TaskStorageWorker::Clock::now() + 2s));
    auto stopped = worker.stop(TaskStorageWorker::Clock::now());
    REQUIRE(worker.stop_report_after_join() == nullptr);
    worker.join();
    REQUIRE(worker.stop_report_after_join() == &stopped.get());
    REQUIRE(stopped.get().final.state == TaskStorageState::failed);
    REQUIRE(stopped.get().final.last_error.code == "app.task_worker_exception");
    REQUIRE(stopped.get().final.last_error.message.empty());
    REQUIRE(h->executor_destroyed);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker deadline drains a bounded stale backlog before lane destruction",
          "[app][task_storage_worker][handoff]") {
    auto h = std::make_shared<Harness>();
    h->block_claim = true;
    h->stale_backlog = true;
    auto opts = options(*h);
    opts.runner.max_in_flight = 1;
    TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
    Unblock cleanup{h};
    REQUIRE(worker.start());
    REQUIRE(h->wait([&] { return h->claim_entered; }));
    auto stopped = worker.stop(TaskStorageWorker::Clock::now());
    h->unblock();
    REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
    worker.join();
    const auto& report = stopped.get();
    REQUIRE(report.deadline_reached);
    REQUIRE(report.handoff.known_results.size() == 1);
    REQUIRE(report.handoff.known_results[0].completion.generation == Generation{2});
    REQUIRE(report.handoff.unresolved_claims.size() == 1);
    REQUIRE(h->pending_at_destruction == 0);
    REQUIRE(h->polls == cell_svc::TaskExecutor::completion_capacity + 1);
    REQUIRE(h->executor_destroyed);
    REQUIRE(h->store_destroyed);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker fails closed when required journal is missing or unavailable", "[app][task_storage_worker][journal]") {
    auto h = std::make_shared<Harness>();
    SECTION("missing port") {}
    SECTION("schema probe fails") { h->journal_mode = true; h->journal_probe_fail = true; }
    auto opts = options(*h); opts.require_result_journal = true;
    TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
    REQUIRE(worker.start());
    REQUIRE(worker.wait_until(TaskStorageWorker::Clock::now() + 2s));
    const auto report = worker.stop(TaskStorageWorker::Clock::now()); worker.join();
    REQUIRE(report.get().final.state == TaskStorageState::failed);
    REQUIRE(report.get().final.last_error.code == (h->journal_mode
        ? "test.journal_schema_missing" : "cell.result_journal_required"));
    REQUIRE(h->starts == 0); REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker fails startup when required candidate port is missing",
          "[app][task_storage_worker][candidates]") {
    std::shared_ptr<Harness> h = std::make_shared<Harness>();
    h->journal_mode = true;
    h->emit_claim = false;
    TaskStorageWorkerOptions opts = options(*h);
    SECTION("worker option requires the candidate port") { opts.require_install_candidates = true; }
    SECTION("runner option requires the candidate port") { opts.runner.candidate_required = true; }
    TaskStorageWorker::StopFuture stopped;
    {
        TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
        REQUIRE(worker.start());
        REQUIRE(worker.wait_until(TaskStorageWorker::Clock::now() + 2s));
        stopped = worker.stop(TaskStorageWorker::Clock::now());
        REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
        REQUIRE(worker.stop_report_after_join() == nullptr);
        worker.join();
        REQUIRE(worker.stop_report_after_join() == &stopped.get());
        REQUIRE(worker.tick(UnixMillis{2}) == TaskStorageAdmission::closed);
    }
    const TaskStorageStopReport& report = stopped.get();
    REQUIRE(report.final.state == TaskStorageState::failed);
    REQUIRE(report.final.last_error.code == "app.task_candidates_missing");
    REQUIRE(report.final.lane_exited);
    REQUIRE(report.handoff.known_results.empty());
    REQUIRE(report.handoff.unresolved_claims.empty());
    REQUIRE_FALSE(h->claim_entered);
    REQUIRE(h->starts == 0);
    REQUIRE(h->installs == 0);
    REQUIRE(h->store_destroyed);
    REQUIRE(h->executor_destroyed);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker fails startup when the candidate scan probe fails",
          "[app][task_storage_worker][candidates]") {
    std::shared_ptr<Harness> h = std::make_shared<Harness>();
    h->candidate_mode = true;
    h->candidate_probe_fail = true;
    h->emit_claim = false;
    TaskStorageWorkerOptions opts = options(*h);
    opts.require_install_candidates = true;
    TaskStorageWorker::StopFuture stopped;
    {
        TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
        REQUIRE(worker.start());
        REQUIRE(worker.wait_until(TaskStorageWorker::Clock::now() + 2s));
        stopped = worker.stop(TaskStorageWorker::Clock::now());
        REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
        REQUIRE(worker.stop_report_after_join() == nullptr);
        worker.join();
        REQUIRE(worker.stop_report_after_join() == &stopped.get());
        REQUIRE(worker.tick(UnixMillis{2}) == TaskStorageAdmission::closed);
    }
    const TaskStorageStopReport& report = stopped.get();
    REQUIRE(report.final.state == TaskStorageState::failed);
    REQUIRE(report.final.last_error.code == "test.candidate_schema_missing");
    REQUIRE(report.final.lane_exited);
    REQUIRE(report.handoff.known_results.empty());
    REQUIRE(report.handoff.unresolved_claims.empty());
    REQUIRE(h->candidate_scans == 1);
    REQUIRE(h->candidate_probe_scoped);
    REQUIRE(h->candidate_probe_before_claim);
    REQUIRE(h->candidate_lane == h->lane);
    REQUIRE(h->candidate_lane != std::this_thread::get_id());
    REQUIRE_FALSE(h->claim_entered);
    REQUIRE(h->starts == 0);
    REQUIRE(h->installs == 0);
    REQUIRE(h->candidate_writes == 0);
    REQUIRE(h->store_destroyed);
    REQUIRE(h->executor_destroyed);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker candidate readiness is opt-in and probes on the storage lane",
          "[app][task_storage_worker][candidates]") {
    std::shared_ptr<Harness> h = std::make_shared<Harness>();
    h->candidate_mode = true;
    h->emit_claim = false; // Readiness coverage must never produce a completion or candidate write.
    TaskStorageWorkerOptions opts = options(*h);
    REQUIRE_FALSE(opts.require_install_candidates);
    SECTION("default legacy mode skips even an unavailable optional candidate port") {
        h->candidate_probe_fail = true;
    }
    SECTION("required available candidate port reaches running") {
        opts.require_install_candidates = true;
    }
    TaskStorageWorker::StopFuture stopped;
    {
        TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
        REQUIRE(worker.start());
        const TaskStorageWorker::Clock::time_point deadline = TaskStorageWorker::Clock::now() + 2s;
        while (worker.snapshot().state == TaskStorageState::starting &&
               TaskStorageWorker::Clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(worker.snapshot().state == TaskStorageState::running);
        REQUIRE(worker.snapshot().journal_available);
        stopped = worker.stop(TaskStorageWorker::Clock::now() + 1s);
        REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
        REQUIRE(worker.stop_report_after_join() == nullptr);
        worker.join();
        REQUIRE(worker.stop_report_after_join() == &stopped.get());
    }
    const TaskStorageStopReport& report = stopped.get();
    REQUIRE(report.final.state == TaskStorageState::stopped);
    REQUIRE(report.final.last_error.code.empty());
    REQUIRE(report.final.lane_exited);
    REQUIRE(report.locally_drained);
    REQUIRE_FALSE(report.deadline_reached);
    REQUIRE(report.handoff.known_results.empty());
    REQUIRE(report.handoff.unresolved_claims.empty());
    if (opts.require_install_candidates) {
        REQUIRE(h->candidate_scans >= 1);
        REQUIRE(h->candidate_probe_scoped);
        REQUIRE(h->candidate_probe_before_claim);
        REQUIRE(h->candidate_lane == h->lane);
        REQUIRE(h->candidate_lane != std::this_thread::get_id());
    } else {
        REQUIRE(h->candidate_scans == 0);
    }
    REQUIRE(h->starts == 0);
    REQUIRE(h->installs == 0);
    REQUIRE(h->candidate_writes == 0);
    REQUIRE(h->store_destroyed);
    REQUIRE(h->executor_destroyed);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker rejects incomplete successor recovery before the first pump",
          "[app][task_storage_worker][successor_recovery]") {
    auto h = std::make_shared<Harness>();
    h->candidate_mode = true;
    auto opts = options(*h);
    opts.require_successor_recovery = true;
    auto make = factory<RecoveryStore>(h);
    const char* expected = "";
    SECTION("journal is required even when the worker journal flag is off") {
        h->candidate_mode = false;
        expected = "cell.result_journal_required";
    }
    SECTION("journal probe failure stops the remaining probes") {
        h->journal_probe_fail = true;
        expected = "test.journal_schema_missing";
    }
    SECTION("candidate store is required") {
        h->candidate_mode = false;
        h->journal_mode = true;
        expected = "app.task_candidates_missing";
    }
    SECTION("candidate probe failure stops successor readiness") {
        h->candidate_probe_fail = true;
        expected = "test.candidate_schema_missing";
    }
    SECTION("candidate lookup is required") {
        make = factory<WithPorts<ReaderStore, SuccessorPort>>(h);
        expected = "app.task_candidate_lookup_missing";
    }
    SECTION("successor recovery reader is required") {
        make = factory<WithPorts<CandidateStore, LookupPort, SuccessorPort>>(h);
        expected = "app.task_successor_reader_missing";
    }
    SECTION("successor store is required even for an empty scan") {
        make = factory<WithPorts<ReaderStore, LookupPort>>(h);
        expected = "app.task_successor_store_missing";
    }
    SECTION("old schema fails explicitly without falling back to candidates") {
        opts.require_successor_recovery = false;
        opts.runner.successor_recovery = true;
        h->successor_probe_fail = true;
        expected = "cell.schema_upgrade_required";
    }
    TaskStorageWorker worker(opts, make, std::make_unique<FakeExecutor>(h));
    REQUIRE(worker.start());
    REQUIRE(worker.wait_until(TaskStorageWorker::Clock::now() + 2s));
    worker.join();
    const auto* report = worker.stop_report_after_join();
    REQUIRE(report != nullptr);
    REQUIRE(report->final.state == TaskStorageState::failed);
    REQUIRE(report->final.last_error.code == expected);
    REQUIRE(report->final.pumps == 0);
    REQUIRE(worker.tick(UnixMillis{2}) == TaskStorageAdmission::closed);
    REQUIRE(h->successor_scans == (h->successor_probe_fail ? 1u : 0u));
    if (h->successor_probe_fail) {
        REQUIRE(report->final.last_error.message == "successors require migration 0010");
        REQUIRE(h->successor_probe_scoped);
        REQUIRE(h->successor_probe_ordered);
    }
    if (h->journal_probe_fail) REQUIRE(h->candidate_scans == 0);
    REQUIRE_FALSE(h->claim_entered);
    REQUIRE(h->starts == 0);
    REQUIRE(h->candidate_writes == 0);
    REQUIRE(h->store_destroyed);
    REQUIRE(h->executor_destroyed);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker probes successor readiness only on explicit opt-in",
          "[app][task_storage_worker][successor_recovery]") {
    auto h = std::make_shared<Harness>();
    h->candidate_mode = true;
    h->emit_claim = false;
    auto opts = options(*h);
    REQUIRE_FALSE(opts.require_successor_recovery);
    REQUIRE_FALSE(opts.runner.successor_recovery);
    SECTION("legacy mode ignores optional successor ports") { h->successor_probe_fail = true; }
    SECTION("candidate mode remains compatible with pre-0010 schemas") {
        opts.require_install_candidates = true;
        h->successor_probe_fail = true;
    }
    SECTION("worker opt-in implies candidate and journal readiness") {
        opts.require_successor_recovery = true;
    }
    SECTION("runner opt-in implies candidate and journal readiness") {
        opts.runner.successor_recovery = true;
    }
    const bool enabled = opts.require_successor_recovery || opts.runner.successor_recovery;
    cell_svc::TaskRunnerOptions observed;
    TaskStorageWorker worker(opts, factory<RecoveryStore>(h), std::make_unique<FakeExecutor>(h),
        nullptr, [&](TaskStore&, const cell_svc::TaskRunnerOptions& config) {
            observed = config;
            return std::make_unique<DummyRevalidator>();
        });
    REQUIRE(worker.start());
    REQUIRE(h->wait([&] { return h->claim_entered; }));
    REQUIRE(worker.snapshot().state == TaskStorageState::running);
    auto stopped = worker.stop(TaskStorageWorker::Clock::now() + 1s);
    REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
    worker.join();
    REQUIRE(stopped.get().final.state == TaskStorageState::stopped);
    REQUIRE(stopped.get().final.last_error.code.empty());
    REQUIRE(observed.successor_recovery == enabled);
    if (enabled) {
        REQUIRE(observed.journal_required);
        REQUIRE(observed.candidate_required);
        REQUIRE(h->candidate_probe_scoped);
        REQUIRE(h->successor_scans >= 1);
        REQUIRE(h->successor_probe_scoped);
        REQUIRE(h->successor_probe_ordered);
        REQUIRE(h->lane != std::this_thread::get_id());
    } else {
        REQUIRE(h->successor_scans == 0);
    }
    REQUIRE(h->starts == 0);
    REQUIRE(h->candidate_writes == 0);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker exposes a never-started stop report only after join",
          "[app][task_storage_worker][handoff]") {
    auto h = std::make_shared<Harness>();
    TaskStorageWorker worker(options(*h), factory(h), std::make_unique<FakeExecutor>(h));
    REQUIRE(worker.stop_report_after_join() == nullptr);
    worker.join();
    REQUIRE(worker.stop_report_after_join() == nullptr);
    auto stopped = worker.stop(TaskStorageWorker::Clock::now());
    REQUIRE(stopped.wait_for(0s) == std::future_status::ready);
    REQUIRE(worker.stop_report_after_join() == nullptr);
    worker.join(); // no lane was ever joinable
    const auto* joined = worker.stop_report_after_join();
    REQUIRE(joined == &stopped.get());
    REQUIRE(joined->final.state == TaskStorageState::stopped);
    REQUIRE(joined->final.lane_exited);
    REQUIRE(joined->locally_drained);
    REQUIRE_FALSE(joined->deadline_reached);
    REQUIRE(joined->handoff.known_results.empty());
    REQUIRE(joined->handoff.unresolved_claims.empty());
    worker.join();
    auto again = worker.stop(TaskStorageWorker::Clock::now());
    REQUIRE(worker.stop_report_after_join() == joined);
    REQUIRE(&again.get() == joined);
    REQUIRE_FALSE(worker.start());
}

TEST_CASE("TaskStorageWorker post-join report preserves original evidence and exact fresh batch",
          "[app][task_storage_worker][handoff][journal]") {
    auto h = std::make_shared<Harness>();
    h->journal_mode = true;
    h->replay_retained = true;
    h->conflict = true; // retain the original result until revalidation
    Ulid::Bytes bytes{};
    bytes.back() = std::byte{1};
    h->claim.task.id = TaskId::from_bytes(bytes);
    h->claim.task.origin = CommandId::from_bytes(bytes);
    h->claim.task.stream = {TenantId::from_bytes(bytes), StreamId::from_bytes(bytes)};
    auto opts = options(*h);
    opts.require_result_journal = true;
    TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h),
                             std::make_unique<FreshRevalidator>());
    REQUIRE(worker.start());
    REQUIRE(h->wait([&] { return h->fresh_installs > 0; }));
    auto stopped = worker.stop(TaskStorageWorker::Clock::now());
    REQUIRE(stopped.wait_for(2s) == std::future_status::ready);
    REQUIRE(worker.stop_report_after_join() == nullptr);
    worker.join();
    const auto* joined = worker.stop_report_after_join();
    REQUIRE(joined == &stopped.get()); // the complete owned report, no reconstruction
    REQUIRE(joined->deadline_reached);
    REQUIRE_FALSE(joined->locally_drained);
    REQUIRE(joined->handoff.known_results.size() == 1);
    REQUIRE(joined->handoff.unresolved_claims.size() == 1);
    const auto& known = joined->handoff.known_results.front();
    REQUIRE(known.completion.result.result == std::vector<std::byte>{std::byte{0x42}});
    REQUIRE(known.claim.generation == Generation{2});
    REQUIRE(known.intent.effect_key == "stable-key");
    REQUIRE(known.journal_record.has_value());
    REQUIRE(known.journal_confirmed);
    REQUIRE(known.pending_install_confirmation.has_value());
    const auto& fresh = *known.pending_install_confirmation;
    const auto& original = known.completion.result;
    REQUIRE(fresh.identity.format == original.identity.format);
    REQUIRE(fresh.identity.key == original.identity.key);
    REQUIRE(fresh.identity.issuer_generation == original.identity.issuer_generation);
    REQUIRE(fresh.identity.issued_at == original.identity.issued_at);
    REQUIRE(fresh.identity.admission_until == original.identity.admission_until);
    REQUIRE(fresh.identity.authentication == original.identity.authentication);
    REQUIRE(fresh.digest == original.digest);
    REQUIRE(fresh.guard.expected ==
            StreamVersion{Sequence{7}, Revision{8}, Revision{9}, Revision{10}});
    REQUIRE(fresh.guard.expected != original.guard.expected);
    REQUIRE(fresh.guard.partition == opts.runner.partition);
    REQUIRE(fresh.guard.epoch == opts.runner.owner_epoch);
    REQUIRE(fresh.guard.required_permissions == original.guard.required_permissions);
    REQUIRE(fresh.now == UnixMillis{123});
    REQUIRE(fresh.result_code == "fresh-batch");
    REQUIRE(fresh.result == std::vector<std::byte>{std::byte{0x99}});
    REQUIRE(fresh.current_state == std::vector<std::byte>{std::byte{0x77}});
    REQUIRE(fresh.retain_until == UnixMillis{9999});
    REQUIRE(h->starts == 1);
    REQUIRE_FALSE(h->lane_violation);
}

TEST_CASE("TaskStorageWorker final journal flush preserves failed owned results", "[app][task_storage_worker][journal]") {
    auto h = std::make_shared<Harness>();
    h->journal_mode = true; h->journal_fail = true;
    Ulid::Bytes bytes{}; bytes.back() = std::byte{1};
    h->claim.task.id = TaskId::from_bytes(bytes);
    h->claim.task.origin = CommandId::from_bytes(bytes);
    h->claim.task.stream = {TenantId::from_bytes(bytes), StreamId::from_bytes(bytes)};
    auto opts = options(*h); opts.require_result_journal = true;
    TaskStorageWorker worker(opts, factory(h), std::make_unique<FakeExecutor>(h));
    REQUIRE(worker.start()); REQUIRE(h->wait([&] { return h->retains > 0; }));
    auto stopped = worker.stop(TaskStorageWorker::Clock::now());
    REQUIRE(stopped.wait_for(2s) == std::future_status::ready); worker.join();
    const auto& report = stopped.get();
    REQUIRE(report.journal_flush.attempted == 1); REQUIRE(report.journal_flush.failed == 1);
    REQUIRE(report.handoff.known_results.size() == 1);
    REQUIRE(report.handoff.known_results[0].journal_record.has_value());
    REQUIRE_FALSE(report.handoff.known_results[0].journal_confirmed);
    REQUIRE(report.final.journal_available); REQUIRE(h->installs == 0);
    REQUIRE(h->starts == 1); REQUIRE_FALSE(h->lane_violation);
}
