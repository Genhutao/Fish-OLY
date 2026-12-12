#include <oly/cell_svc/task_runner.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::cell;

namespace {

template <typename Id>
Id scope_id(std::uint32_t value) {
    Ulid::Bytes bytes{};
    for (std::size_t i = 0; i < 4; ++i) {
        bytes[bytes.size() - 1 - i] = static_cast<std::byte>(value & 0xffu);
        value >>= 8;
    }
    return Id::from_bytes(bytes);
}

std::pair<StreamKey, StreamKey> colliding_tenants() {
    // Pigeonhole search is deterministic and bounded; both streams really map to the
    // same partition, while sharing the stream ID makes tenant scoping essential.
    std::vector<std::optional<StreamKey>> seen(virtual_partition_count);
    for (std::uint32_t tenant = 1; tenant <= virtual_partition_count + 1; ++tenant) {
        StreamKey stream{scope_id<TenantId>(tenant), scope_id<StreamId>(1)};
        auto& previous = seen[partition_for(stream).value];
        if (previous) return {*previous, stream};
        previous = stream;
    }
    REQUIRE(false);
    return {};
}

struct Scope {
    StreamKey stream;
    TaskId task;
    Generation generation;
    friend bool operator==(const Scope&, const Scope&) = default;
};

Scope scope_of(const TaskClaim& claim) {
    return {claim.task.stream, claim.task.id, claim.generation};
}

TaskClaim make_claim(const StreamKey& stream) {
    TaskClaim claim;
    claim.task.stream = stream;
    claim.task.id = scope_id<TaskId>(1);
    claim.task.state = TaskState::claimed;
    claim.task.generation = Generation{2};
    claim.task.attempt = Attempt{1};
    claim.generation = Generation{2};
    claim.claim_until = UnixMillis{1000};
    return claim;
}

cell_svc::TaskCompletion delivered(const TaskClaim& claim) {
    cell_svc::TaskCompletion completion;
    completion.kind = cell_svc::TaskCompletion::Kind::delivered;
    completion.stream = claim.task.stream;
    completion.task = claim.task.id;
    completion.generation = claim.generation;
    completion.result.identity.key.resource = claim.task.stream;
    completion.result.result = {std::byte{0x42}};
    return completion;
}

TaskBoundaryOutcome confirmed_boundary() {
    TaskBoundaryOutcome outcome;
    outcome.observation = TaskBoundaryObservation::confirmed;
    return outcome;
}

class ScopeStore final : public TaskStore {
public:
    Result<std::vector<TaskClaim>> claim_due(PartitionId partition, OwnerEpoch,
                                            UnixMillis, UnixMillis,
                                            std::uint32_t limit) override {
        std::vector<TaskClaim> claims;
        while (!due.empty() && claims.size() < limit) {
            REQUIRE(partition_for(due.front().task.stream) == partition);
            claims.push_back(std::move(due.front()));
            due.pop_front();
        }
        return claims;
    }

    WriteOutcome install_result(const CommitBatch& result, TaskId task,
                                Generation generation) override {
        installs.push_back({result.identity.key.resource, task, generation});
        installed_results.push_back(result.result);
        if (install_outcomes.empty()) {
            ConfirmedReceipt confirmed;
            return confirmed;
        }
        auto outcome = std::move(install_outcomes.front());
        install_outcomes.pop_front();
        return outcome;
    }

    TaskBoundaryOutcome begin_dispatch(const TaskDispatchIntent&) override {
        if (begin_unknown) {
            TaskBoundaryOutcome outcome;
            outcome.observation = TaskBoundaryObservation::unknown;
            outcome.error = err("test.commit_unknown");
            return outcome;
        }
        return confirmed_boundary();
    }
    TaskBoundaryOutcome confirm_dispatch_sent(const TaskDispatchIntent&) override {
        return confirmed_boundary();
    }
    TaskBoundaryOutcome retry_undispatched(const TaskClaimRef&) override {
        return confirmed_boundary();
    }
    TaskBoundaryOutcome mark_dispatch_unknown(const TaskDispatchIntent& intent) override {
        unknowns.push_back({intent.claim.stream, intent.claim.task, intent.claim.generation});
        return confirmed_boundary();
    }
    Result<void> recover_claim(TaskId, const StreamKey&, Generation, UnixMillis) override {
        ++recoveries;
        return {};
    }

    bool begin_unknown{};
    std::deque<TaskClaim> due;
    std::deque<WriteOutcome> install_outcomes;
    std::vector<Scope> installs;
    std::vector<std::vector<std::byte>> installed_results;
    std::vector<Scope> unknowns;
    std::uint32_t recoveries{};
};

class ScopeExecutor final : public cell_svc::TaskExecutor {
public:
    bool has_capacity() const noexcept override { return true; }
    cell_svc::TaskPreparation prepare(const TaskClaim&) override {
        cell_svc::TaskPreparation preparation;
        preparation.kind = cell_svc::TaskPreparation::Kind::dispatch;
        preparation.intent.supplier = "scope-test";
        preparation.intent.effect_key = "scope-effect";
        return preparation;
    }
    void start(const TaskClaim& claim, const TaskDispatchIntent&) override {
        started.push_back(scope_of(claim));
    }
    std::uint32_t poll(std::vector<cell_svc::TaskCompletion>& out,
                       std::uint32_t limit) override {
        std::uint32_t count = 0;
        while (!completions.empty() && count < limit) {
            out.push_back(std::move(completions.front()));
            completions.pop_front();
            ++count;
        }
        return count;
    }
    void request_cancel(const StreamKey& stream, TaskId task,
                        Generation generation) noexcept override {
        cancelled.push_back({stream, task, generation});
    }

    std::vector<Scope> started;
    std::vector<Scope> cancelled;
    std::deque<cell_svc::TaskCompletion> completions;
};

cell_svc::TaskRunnerOptions scope_options(const StreamKey& stream) {
    cell_svc::TaskRunnerOptions options;
    options.partition = partition_for(stream);
    options.owner_epoch = OwnerEpoch{1};
    options.max_claims_per_pump = 2;
    options.max_dispatches_per_pump = 2;
    options.max_in_flight = 2;
    options.cancel_grace_ms = 10;
    return options;
}

} // namespace

TEST_CASE("TaskRunner recovery backlog keeps tenant scope and reserves capacity",
          "[cell_svc][task_runner][scope]") {
    const auto [stream_a, stream_b] = colliding_tenants();
    ScopeStore store;
    store.begin_unknown = true;
    store.due = {make_claim(stream_a), make_claim(stream_b)};
    ScopeExecutor executor;
    auto options = scope_options(stream_a);
    SECTION("colliding task IDs have independent recovery slots") {
        options.max_pending_recoveries = 2;
        auto runner = cell_svc::TaskRunner::open(options, store, executor);
        REQUIRE(runner.has_value());
        REQUIRE(runner->pump(UnixMillis{100}).claimed == 2);
        REQUIRE(runner->pending_recoveries() == 2);
        REQUIRE(runner->pump(UnixMillis{1001}).recovered == 2);
        REQUIRE(store.recoveries == 2);
    }
    SECTION("active dispatches reserve future recovery capacity") {
        options.max_pending_recoveries = 1;
        store.begin_unknown = false;
        auto runner = cell_svc::TaskRunner::open(options, store, executor);
        REQUIRE(runner.has_value());
        REQUIRE(runner->pump(UnixMillis{100}).started == 1);
        REQUIRE(runner->pump(UnixMillis{101}).claimed == 0);
        REQUIRE(store.due.size() == 1);
        REQUIRE(runner->in_flight() == 1);
    }
    SECTION("claim batch fits remaining recovery capacity") {
        options.max_pending_recoveries = 1;
        auto runner = cell_svc::TaskRunner::open(options, store, executor);
        REQUIRE(runner.has_value());
        const auto first = runner->pump(UnixMillis{100});
        REQUIRE(first.claimed == 1);
        REQUIRE(first.overload == 0);
        REQUIRE(store.due.size() == 1);
        REQUIRE(runner->pending_recoveries() == 1);
        REQUIRE(runner->pump(UnixMillis{101}).claimed == 0);
        REQUIRE(store.due.size() == 1);
        const auto recovered = runner->pump(UnixMillis{1001});
        REQUIRE(recovered.recovered == 1);
        REQUIRE(recovered.claimed == 1);
        REQUIRE(recovered.overload == 0);
    }
    REQUIRE(executor.started.size() == (store.begin_unknown ? 0u : 1u));
}

TEST_CASE("TaskRunner matches colliding tenant completions by complete task scope",
          "[cell_svc][task_runner][scope]") {
    const auto [stream_a, stream_b] = colliding_tenants();
    REQUIRE(stream_a.tenant != stream_b.tenant);
    REQUIRE(partition_for(stream_a) == partition_for(stream_b));
    const auto claim_a = make_claim(stream_a);
    const auto claim_b = make_claim(stream_b);
    ScopeStore store;
    store.due = {claim_a, claim_b};
    ScopeExecutor executor;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream_a), store, executor);
    REQUIRE(runner.has_value());
    REQUIRE(runner->pump(UnixMillis{100}).started == 2);
    REQUIRE(runner->in_flight() == 2);

    // B must be found past A despite their identical task ID and generation.
    auto stale_b = delivered(claim_b);
    stale_b.generation = Generation{1};
    executor.completions.push_back(std::move(stale_b));
    executor.completions.push_back(delivered(claim_b));
    const auto stats = runner->pump(UnixMillis{101});
    REQUIRE(stats.late_fenced == 1);
    REQUIRE(stats.completed == 1);
    REQUIRE(store.installs.size() == 1);
    REQUIRE(store.installs.front() == scope_of(claim_b));
    REQUIRE(runner->in_flight() == 1);

    executor.completions.push_back(delivered(claim_a));
    REQUIRE(runner->pump(UnixMillis{102}).completed == 1);
    REQUIRE(store.installs.size() == 2);
    REQUIRE(store.installs.back() == scope_of(claim_a));
    REQUIRE(runner->in_flight() == 0);
}

TEST_CASE("TaskRunner cancellation scopes colliding tenant tasks through the executor",
          "[cell_svc][task_runner][scope]") {
    const auto [stream_a, stream_b] = colliding_tenants();
    const auto claim_a = make_claim(stream_a);
    const auto claim_b = make_claim(stream_b);
    ScopeStore store;
    store.due = {claim_a, claim_b};
    ScopeExecutor executor;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream_a), store, executor);
    REQUIRE(runner.has_value());
    REQUIRE(runner->pump(UnixMillis{100}).started == 2);
    REQUIRE_FALSE(runner->request_cancel(stream_b, claim_b.task.id, Generation{1},
                                         UnixMillis{100}));
    REQUIRE(runner->request_cancel(stream_b, claim_b.task.id, claim_b.generation,
                                   UnixMillis{100}));
    REQUIRE(executor.cancelled.size() == 1);
    REQUIRE(executor.cancelled.front() == scope_of(claim_b));

    REQUIRE(runner->pump(UnixMillis{111}).cancel_expired == 1);
    REQUIRE(store.unknowns.size() == 1);
    REQUIRE(store.unknowns.front() == scope_of(claim_b));
    REQUIRE(runner->in_flight() == 1);

    executor.completions.push_back(delivered(claim_b));
    executor.completions.push_back(delivered(claim_a));
    const auto stats = runner->pump(UnixMillis{112});
    REQUIRE(stats.late_fenced == 1);
    REQUIRE(stats.completed == 1);
    REQUIRE(store.installs.size() == 1);
    REQUIRE(store.installs.front() == scope_of(claim_a));
    REQUIRE(runner->in_flight() == 0);
}

TEST_CASE("TaskRunner retains a known pending result past cancellation expiry",
          "[cell_svc][task_runner][scope]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store;
    store.due.push_back(claim);
    SECTION("installation positively did not commit") {
        store.install_outcomes.push_back(NotCommitted{err("cell.version_conflict")});
        store.install_outcomes.push_back(NotCommitted{err("cell.version_conflict")});
    }
    SECTION("installation commit observation is unknown") {
        store.install_outcomes.push_back(UnknownCommit{{}, err("test.commit_unknown")});
        store.install_outcomes.push_back(UnknownCommit{{}, err("test.commit_unknown")});
    }
    ScopeExecutor executor;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream), store, executor);
    REQUIRE(runner.has_value());
    REQUIRE(runner->pump(UnixMillis{100}).started == 1);
    REQUIRE(runner->request_cancel(stream, claim.task.id, claim.generation, UnixMillis{100}));
    executor.completions.push_back(delivered(claim));
    REQUIRE(runner->pump(UnixMillis{101}).install_retried == 1);
    REQUIRE(runner->in_flight() == 1);

    const auto expired = runner->pump(UnixMillis{111});
    REQUIRE(expired.install_retried == 1);
    REQUIRE(expired.cancel_expired == 0);
    REQUIRE(store.unknowns.empty());
    REQUIRE(runner->in_flight() == 1);
    REQUIRE(runner->pending_recoveries() == 0);

    REQUIRE(runner->pump(UnixMillis{112}).completed == 1);
    REQUIRE(runner->in_flight() == 0);
    REQUIRE(store.installs.size() == 3);
    for (std::size_t i = 0; i < store.installs.size(); ++i) {
        REQUIRE(store.installs[i] == scope_of(claim));
        REQUIRE(store.installed_results[i] == delivered(claim).result.result);
    }
    REQUIRE(store.unknowns.empty());
    REQUIRE(store.recoveries == 0);
    REQUIRE(executor.started.size() == 1);
}
