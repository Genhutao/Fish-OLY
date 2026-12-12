#include <oly/cell_svc/task_runner.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/core/hash.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <stdexcept>
#include <type_traits>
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
    claim.task.origin = scope_id<CommandId>(1);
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
    auto& batch = completion.result;
    batch.identity.key.command = claim.task.origin;
    batch.identity.key.principal = scope_id<PrincipalId>(1);
    batch.identity.key.action = "task.result";
    batch.identity.format = command_identity_version;
    batch.identity.issuer_generation = Generation{1};
    batch.identity.admission_until = UnixMillis{1000};
    batch.identity.authentication = sha256(std::span<const std::byte>{});
    batch.digest.version = request_digest_version;
    batch.digest.hash = batch.identity.authentication;
    batch.guard.partition = partition_for(claim.task.stream);
    batch.guard.epoch = OwnerEpoch{1};
    batch.guard.required_permissions = 1;
    batch.terminal_state = CommandState::committed;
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
        if (throw_install) throw std::runtime_error("test install");
        installs.push_back({result.identity.key.resource, task, generation});
        installed_results.push_back(result.result);
        installed_batches.push_back(result);
        if (install_outcomes.empty()) {
            expired.erase(std::remove_if(expired.begin(), expired.end(), [&](const auto& item) {
                return item.stream == result.identity.key.resource && item.task == task &&
                       item.generation == generation;
            }), expired.end());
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
    Result<TaskRecoveryPage> scan_expired_claims(
        PartitionId partition, OwnerEpoch epoch, std::uint32_t limit,
        const std::optional<TaskRecoveryCursor>& after) override {
        scan_limits.push_back(limit);
        scan_cursors.push_back(after);
        REQUIRE(limit > 0);
        if (scan_error) return unexpected(*scan_error);
        TaskRecoveryPage page;
        for (const auto& claim : expired) {
            REQUIRE(partition_for(claim.stream) == partition);
            REQUIRE(claim.epoch == epoch);
            if (after && (claim.stream.tenant < after->tenant ||
                (claim.stream.tenant == after->tenant && claim.task <= after->task))) continue;
            page.claims.push_back(claim);
            if (page.claims.size() == limit) {
                page.next = TaskRecoveryCursor{UnixMillis{1000}, claim.stream.tenant, claim.task};
                break;
            }
        }
        if (oversized_page && !page.claims.empty()) page.claims.push_back(page.claims.front());
        return page;
    }
    Result<void> recover_claim(const TaskClaimRef& claim, UnixMillis) override {
        ++recoveries;
        recovered_claims.push_back(claim);
        if (recovery_error) return unexpected(*recovery_error);
        expired.erase(std::remove_if(expired.begin(), expired.end(), [&](const auto& item) {
            return item.stream == claim.stream && item.task == claim.task &&
                   item.generation == claim.generation;
        }), expired.end());
        return {};
    }

    bool throw_install{};
    bool oversized_page{};
    std::optional<Error> scan_error;
    std::optional<Error> recovery_error;
    std::vector<TaskClaimRef> expired;
    std::vector<TaskClaimRef> recovered_claims;
    std::vector<std::uint32_t> scan_limits;
    std::vector<std::optional<TaskRecoveryCursor>> scan_cursors;
    bool begin_unknown{};
    std::deque<TaskClaim> due;
    std::deque<WriteOutcome> install_outcomes;
    std::vector<Scope> installs;
    std::vector<std::vector<std::byte>> installed_results;
    std::vector<CommitBatch> installed_batches;
    std::vector<Scope> unknowns;
    std::uint32_t recoveries{};
};

class ScopeExecutor final : public cell_svc::TaskExecutor {
public:
    bool has_capacity() const noexcept override { return true; }
    cell_svc::TaskPreparation prepare(const TaskClaim&) override {
        cell_svc::TaskPreparation preparation;
        preparation.kind = reject ? cell_svc::TaskPreparation::Kind::rejected
                                  : cell_svc::TaskPreparation::Kind::dispatch;
        preparation.rejection = rejection;
        preparation.intent.supplier = "scope-test";
        preparation.intent.supplier_supports_idempotency = idempotent;
        preparation.intent.effect_key = "scope-effect";
        return preparation;
    }
    void start(const TaskClaim& claim, const TaskDispatchIntent&) override {
        started.push_back(scope_of(claim));
    }
    std::uint32_t poll(std::vector<cell_svc::TaskCompletion>& out,
                       std::uint32_t limit) override {
        ++polls;
        std::uint32_t count = 0;
        while (!completions.empty() && count < limit) {
            out.push_back(std::move(completions.front()));
            completions.pop_front();
            ++count;
            if (throw_after_output) throw std::runtime_error("test partial poll");
        }
        return count;
    }
    void request_cancel(const StreamKey& stream, TaskId task,
                        Generation generation) noexcept override {
        cancelled.push_back({stream, task, generation});
    }

    bool reject{};
    bool throw_after_output{};
    unsigned polls{};
    CommitBatch rejection;
    bool idempotent{};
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

class ScopeJournal final : public TaskResultJournal {
public:
    std::deque<TaskBoundaryOutcome> outcomes;
    std::vector<TaskResultRecord> writes;
    TaskResultPage page;
    TaskBoundaryOutcome retain_result(const TaskResultRecord& record) override {
        writes.push_back(record);
        if (outcomes.empty()) return confirmed_boundary();
        auto out = outcomes.front(); outcomes.pop_front(); return out;
    }
    Result<TaskResultPage> scan_retained_results(PartitionId, OwnerEpoch epoch, std::uint32_t limit,
        const std::optional<TaskResultKey>&) override {
        REQUIRE(page.records.size() <= limit);
        auto out = page;
        for (auto& record : out.records) record.claim.epoch = epoch;
        return out;
    }
};
cell_svc::TaskKnownResult journal_known(const TaskClaim& claim) {
    cell_svc::TaskKnownResult known;
    known.claim = claim;
    known.intent.claim = {claim.task.id, claim.task.stream, OwnerEpoch{1},
                          claim.generation, claim.task.attempt};
    known.intent.supplier = "scope-test";
    known.intent.effect_key = "scope-effect";
    known.completion = delivered(claim);
    return known;
}
TaskResultRecord journal_record(const cell_svc::TaskKnownResult& known) {
    auto bytes = cell_svc::encode_task_known_result(known);
    REQUIRE(bytes);
    return {known.intent.claim, cell_svc::task_result_codec_version, *bytes, sha256(*bytes)};
}
class Revalidator final : public cell_svc::TaskResultRevalidator {
public:
    unsigned calls{};
    bool defer{};
    OwnerEpoch current_epoch{2};
    Result<std::optional<CommitBatch>> revalidate(const cell_svc::TaskKnownResult& known) override {
        ++calls;
        REQUIRE(known.intent.claim.epoch == OwnerEpoch{1});
        REQUIRE(known.completion.result.guard.epoch == OwnerEpoch{1});
        if (defer) return std::optional<CommitBatch>{};
        auto fresh = known.completion.result;
        fresh.guard.epoch = current_epoch; // explicit business callback
        fresh.result = {std::byte{0x55}};
        return std::optional<CommitBatch>{std::move(fresh)};
    }
};

} // namespace

TEST_CASE("TaskRunner discovers durable orphans after restart within one recovery budget",
          "[cell_svc][task_runner][recovery]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store;
    store.expired.push_back({claim.task.id, stream, OwnerEpoch{1}, claim.generation,
                             claim.task.attempt});
    ScopeExecutor executor;
    auto options = scope_options(stream);
    options.max_recoveries_per_pump = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pending_recoveries() == 0);
    REQUIRE(runner->pump(UnixMillis{1}).recovered == 1);
    REQUIRE(store.recovered_claims.size() == 1);
    REQUIRE(store.recovered_claims.front().stream == stream);
    REQUIRE(store.recovered_claims.front().epoch == options.owner_epoch);
    REQUIRE(store.scan_limits.front() == 1);
    REQUIRE(executor.started.empty());
}

TEST_CASE("TaskRunner recovery cursor advances past blocked streams and wraps",
          "[cell_svc][task_runner][recovery][scope]") {
    const auto [stream_a, stream_b] = colliding_tenants();
    const auto a = make_claim(stream_a);
    const auto b = make_claim(stream_b);
    ScopeStore store;
    store.expired = {{a.task.id, stream_a, OwnerEpoch{1}, a.generation, a.task.attempt},
                     {b.task.id, stream_b, OwnerEpoch{1}, b.generation, b.task.attempt}};
    store.recovery_error = err("cell.commit_unknown");
    ScopeExecutor executor;
    auto options = scope_options(stream_a);
    options.max_recoveries_per_pump = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pump(UnixMillis{1}).errors == 1);
    REQUIRE(runner->pump(UnixMillis{2}).errors == 1);
    REQUIRE(store.recovered_claims.size() == 2);
    REQUIRE(store.recovered_claims[0].stream == stream_a);
    REQUIRE(store.recovered_claims[1].stream == stream_b);
    REQUIRE(store.scan_cursors[1].has_value());
    REQUIRE(runner->pump(UnixMillis{3}).recovered == 0); // reached end
    store.recovery_error.reset();
    REQUIRE(runner->pump(UnixMillis{4}).recovered == 1); // wrapped, original row still durable
    REQUIRE_FALSE(store.scan_cursors.back().has_value());
    REQUIRE(executor.started.empty());
}

TEST_CASE("TaskRunner shares recovery budget between durable scan and local unknown waiters",
          "[cell_svc][task_runner][recovery]") {
    const auto [stream_a, stream_b] = colliding_tenants();
    const auto a = make_claim(stream_a);
    const auto b = make_claim(stream_b);
    ScopeStore store;
    store.due.push_back(a);
    store.begin_unknown = true;
    ScopeExecutor executor;
    auto options = scope_options(stream_a);
    options.max_recoveries_per_pump = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pump(UnixMillis{1}).unknown == 1);
    store.expired.push_back({b.task.id, stream_b, OwnerEpoch{1}, b.generation, b.task.attempt});
    REQUIRE(runner->pump(UnixMillis{1001}).recovered == 1);
    REQUIRE(store.recoveries == 1);
    REQUIRE(runner->pending_recoveries() == 1);
    REQUIRE(runner->pump(UnixMillis{1002}).recovered == 1);
    REQUIRE(store.recoveries == 2);
    REQUIRE(runner->pending_recoveries() == 0);
    REQUIRE(executor.started.empty());
}

TEST_CASE("TaskRunner retires expired active dispatch and fences its late completion",
          "[cell_svc][task_runner][recovery]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store;
    store.due.push_back(claim);
    ScopeExecutor executor;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream), store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pump(UnixMillis{1}).started == 1);
    store.expired.push_back({claim.task.id, stream, OwnerEpoch{1}, claim.generation,
                             claim.task.attempt});
    REQUIRE(runner->pump(UnixMillis{2}).recovered == 1);
    REQUIRE(runner->in_flight() == 0);
    REQUIRE(executor.cancelled.size() == 1);
    executor.completions.push_back(delivered(claim));
    REQUIRE(runner->pump(UnixMillis{3}).late_fenced == 1);
    REQUIRE(store.installs.empty());
    REQUIRE(executor.started.size() == 1);
}

TEST_CASE("TaskRunner retires active claims already fenced by another recovery",
          "[cell_svc][task_runner][recovery]") {
    for (const auto code : {"cell.stale_generation", "cell.stale_attempt", "cell.task_missing",
                            "cell.claim_not_reclaimable"}) {
        INFO(code);
        const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
        const auto claim = make_claim(stream);
        ScopeStore store;
        store.due.push_back(claim);
        ScopeExecutor executor;
        auto runner = cell_svc::TaskRunner::open(scope_options(stream), store, executor);
        REQUIRE(runner);
        REQUIRE(runner->pump(UnixMillis{1}).started == 1);
        store.expired.push_back({claim.task.id, stream, OwnerEpoch{1}, claim.generation,
                                 claim.task.attempt});
        store.recovery_error = err(code);
        const auto stats = runner->pump(UnixMillis{2});
        REQUIRE(stats.errors == 0);
        REQUIRE(stats.recovered == 0);
        REQUIRE(runner->in_flight() == 0);
        REQUIRE(executor.cancelled.size() == 1);
    }
}

TEST_CASE("TaskRunner releases active claims recovered before scanning without a completion",
          "[cell_svc][task_runner][recovery]") {
    for (const auto code : {"", "cell.claim_not_reclaimable", "cell.stale_generation",
                            "cell.stale_attempt", "cell.task_missing"}) {
        INFO(code);
        const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
        const auto claim = make_claim(stream);
        ScopeStore store;
        store.due.push_back(claim);
        ScopeExecutor executor;
        auto options = scope_options(stream);
        options.max_in_flight = 1;
        options.max_recoveries_per_pump = 1;
        auto runner = cell_svc::TaskRunner::open(options, store, executor);
        REQUIRE(runner);
        REQUIRE(runner->pump(UnixMillis{1}).started == 1);
        REQUIRE(runner->pump(UnixMillis{999}).recovered == 0);
        REQUIRE(store.recoveries == 0);
        REQUIRE(runner->in_flight() == 1);

        // Another actor has already removed this claim from durable discovery.
        // The executor never provides a completion or a cancellation deadline.
        REQUIRE(store.expired.empty());
        if (*code != '\0') store.recovery_error = err(code);
        const auto scans = store.scan_limits.size();
        const auto stats = runner->pump(UnixMillis{1001});
        REQUIRE(stats.errors == 0);
        REQUIRE(stats.recovered == (*code == '\0' ? 1u : 0u));
        REQUIRE(store.scan_limits.size() == scans + 1);
        REQUIRE(store.recoveries == 1);
        REQUIRE(runner->in_flight() == 0);
        REQUIRE(executor.completions.empty());
        REQUIRE(executor.cancelled.size() == 1);
        REQUIRE(executor.cancelled.front() == scope_of(claim));
        REQUIRE(store.recovered_claims.front().stream == stream);
        REQUIRE(store.recovered_claims.front().task == claim.task.id);
        REQUIRE(store.recovered_claims.front().epoch == options.owner_epoch);
        REQUIRE(store.recovered_claims.front().generation == claim.generation);
        REQUIRE(store.recovered_claims.front().attempt == claim.task.attempt);
        REQUIRE(store.unknowns.empty());
        REQUIRE(store.installs.empty());

        auto next = make_claim(stream);
        next.task.id = scope_id<TaskId>(2);
        store.due.push_back(next);
        REQUIRE(runner->pump(UnixMillis{1002}).started == 1);
        REQUIRE(executor.started.size() == 2);
        REQUIRE(executor.started.back() == scope_of(next));
    }
}

TEST_CASE("TaskRunner alternates local and durable recovery and rotates past failing active claims",
          "[cell_svc][task_runner][recovery][scope]") {
    const auto [stream_a, stream_b] = colliding_tenants();
    const auto a = make_claim(stream_a);
    const auto b = make_claim(stream_b);
    auto orphan = make_claim(stream_a);
    orphan.task.id = scope_id<TaskId>(2);
    ScopeStore store;
    store.due = {a, b};
    ScopeExecutor executor;
    auto options = scope_options(stream_a);
    options.max_recoveries_per_pump = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor);
    REQUIRE(runner);
    const auto pump_bounded = [&](std::int64_t now) {
        const auto scans = store.scan_limits.size();
        const auto recoveries = store.recoveries;
        const auto stats = runner->pump(UnixMillis{now});
        REQUIRE(store.scan_limits.size() - scans <= 1);
        REQUIRE(store.recoveries - recoveries <= options.max_recoveries_per_pump);
        REQUIRE(store.scan_limits.size() - scans + store.recoveries - recoveries <=
                1 + options.max_recoveries_per_pump);
        return stats;
    };
    REQUIRE(pump_bounded(1).started == 2);
    store.expired.push_back({orphan.task.id, stream_a, options.owner_epoch,
                             orphan.generation, orphan.task.attempt});
    // A fast caller clock cannot authorize removal while the authoritative store
    // still reports a live lease. Both failing rows must retain their active slots.
    store.recovery_error = err("cell.claim_not_expired");
    const auto scans = store.scan_limits.size();
    REQUIRE(pump_bounded(1001).errors == 1);
    REQUIRE(store.scan_limits.size() == scans); // local work spent the entire budget
    REQUIRE(store.recovered_claims.back().stream == stream_a);
    REQUIRE(store.recovered_claims.back().task == a.task.id);
    REQUIRE(pump_bounded(1002).errors == 1);
    REQUIRE(store.scan_limits.size() == scans + 1);
    REQUIRE(store.recovered_claims.back().task == orphan.task.id);
    REQUIRE(pump_bounded(1003).errors == 1);
    REQUIRE(store.scan_limits.size() == scans + 1);
    REQUIRE(store.recovered_claims.back().stream == stream_b);
    REQUIRE(store.recovered_claims.back().task == b.task.id);
    REQUIRE(runner->in_flight() == 2);
    REQUIRE(executor.cancelled.empty());

    store.recovery_error.reset();
    REQUIRE(pump_bounded(1004).recovered == 1); // scan reaches end, local cursor wraps to A
    REQUIRE(runner->in_flight() == 1);
    REQUIRE(executor.cancelled.back() == scope_of(a));
    REQUIRE(pump_bounded(1005).recovered == 1); // erasing A preserves the next slot, B
    REQUIRE(runner->in_flight() == 0);
    REQUIRE(executor.cancelled.back() == scope_of(b));
    REQUIRE(pump_bounded(1006).recovered == 1); // durable sweep wraps to the orphan
    REQUIRE(store.recovered_claims.back().task == orphan.task.id);
    REQUIRE(store.expired.empty());
    REQUIRE(executor.started.size() == 2);
}

TEST_CASE("TaskRunner local expiry polling preserves a known result absent from durable scan",
          "[cell_svc][task_runner][recovery]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store;
    store.due.push_back(claim);
    SECTION("installation positively did not commit") {
        for (int i = 0; i < 2; ++i) {
            store.install_outcomes.push_back(NotCommitted{err("cell.version_conflict")});
        }
    }
    SECTION("installation commit observation is unknown") {
        for (int i = 0; i < 2; ++i) {
            store.install_outcomes.push_back(UnknownCommit{{}, err("test.commit_unknown")});
        }
    }
    ScopeExecutor executor;
    auto options = scope_options(stream);
    options.max_recoveries_per_pump = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pump(UnixMillis{1}).started == 1);
    executor.completions.push_back(delivered(claim));
    REQUIRE(runner->pump(UnixMillis{1001}).install_retried == 1); // local priority
    REQUIRE(runner->in_flight() == 1);
    REQUIRE(runner->pump(UnixMillis{1002}).install_retried == 1); // durable priority
    REQUIRE(runner->in_flight() == 1);
    REQUIRE(store.expired.empty());
    REQUIRE(store.recoveries == 0);
    REQUIRE(store.scan_limits.size() == 3); // known results do not spend recovery budget
    REQUIRE(executor.cancelled.empty());
    REQUIRE(store.unknowns.empty());
    REQUIRE(runner->pump(UnixMillis{1003}).completed == 1);
    REQUIRE(runner->in_flight() == 0);
    REQUIRE(store.installs.size() == 3);
    for (std::size_t i = 0; i < store.installs.size(); ++i) {
        REQUIRE(store.installs[i] == scope_of(claim));
        REQUIRE(store.installed_results[i] == delivered(claim).result.result);
    }
    REQUIRE(store.recoveries == 0);
    REQUIRE(executor.started.size() == 1);
}

TEST_CASE("TaskRunner rejects an oversized recovery page without mutating claims",
          "[cell_svc][task_runner][recovery]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store;
    store.expired.push_back({claim.task.id, stream, OwnerEpoch{1}, claim.generation,
                             claim.task.attempt});
    store.oversized_page = true;
    ScopeExecutor executor;
    auto options = scope_options(stream);
    options.max_recoveries_per_pump = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor);
    REQUIRE(runner);
    const auto stats = runner->pump(UnixMillis{1});
    REQUIRE(stats.errors == 1);
    REQUIRE(stats.last_error.code == "cell.invalid_recovery_page");
    REQUIRE(store.recoveries == 0);
}

TEST_CASE("TaskRunner stops new claims when recovery scan fences its epoch",
          "[cell_svc][task_runner][recovery]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    ScopeStore store;
    store.due.push_back(make_claim(stream));
    store.scan_error = err("cell.stale_owner");
    ScopeExecutor executor;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream), store, executor);
    REQUIRE(runner);
    const auto stats = runner->pump(UnixMillis{1});
    REQUIRE(stats.errors == 1);
    REQUIRE(stats.last_error.code == "cell.stale_owner");
    REQUIRE(stats.claimed == 0);
    REQUIRE(store.due.size() == 1);
    REQUIRE(executor.started.empty());
}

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

    store.expired.push_back({claim.task.id, stream, OwnerEpoch{1}, claim.generation,
                             claim.task.attempt});
    const auto expired = runner->pump(UnixMillis{1001});
    REQUIRE(expired.install_retried == 1);
    REQUIRE(expired.cancel_expired == 0);
    REQUIRE(store.unknowns.empty());
    REQUIRE(store.recoveries == 0);
    REQUIRE(runner->in_flight() == 1);
    REQUIRE(runner->pending_recoveries() == 0);

    REQUIRE(runner->pump(UnixMillis{1002}).completed == 1);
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

TEST_CASE("TaskRunner quiesce retains known result and transfers full ownership",
          "[cell_svc][task_runner][quiesce]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store;
    store.due.push_back(claim);
    ScopeExecutor executor;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream), store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pump(UnixMillis{1}).started == 1);
    runner->quiesce();
    REQUIRE(runner->quiesced());
    store.due.push_back(claim);
    store.install_outcomes.push_back(NotCommitted{err("cell.version_conflict")});
    executor.completions.push_back(delivered(claim));
    REQUIRE(runner->pump(UnixMillis{2}).claimed == 0);
    REQUIRE(runner->pending_results() == 1);
    REQUIRE_FALSE(runner->locally_drained());
    auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    REQUIRE(handoff.known_results.front().completion.result.result == delivered(claim).result.result);
    REQUIRE(handoff.known_results.front().claim.task.stream == stream);
    REQUIRE(handoff.known_results.front().intent.supplier == "scope-test");
    REQUIRE(handoff.unresolved_claims.size() == 1);
    REQUIRE(runner->locally_drained());
    REQUIRE(store.due.size() == 1);
    REQUIRE(executor.started.size() == 1);
}

TEST_CASE("TaskRunner quiesce forbids idempotent outbound retry",
          "[cell_svc][task_runner][quiesce]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store;
    store.due.push_back(claim);
    ScopeExecutor executor;
    executor.idempotent = true;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream), store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pump(UnixMillis{1}).started == 1);
    runner->quiesce();
    auto completion = delivered(claim);
    completion.kind = cell_svc::TaskCompletion::Kind::retryable;
    executor.completions.push_back(std::move(completion));
    REQUIRE(runner->pump(UnixMillis{2}).unknown == 1);
    REQUIRE(executor.started.size() == 1);
    REQUIRE(runner->locally_drained());
    REQUIRE(store.unknowns.size() == 1);
}

TEST_CASE("TaskRunner takes partial poll ownership before propagating and drains the remainder",
          "[cell_svc][task_runner][handoff][exception]") {
    const auto [stream_a, stream_b] = colliding_tenants();
    const auto a = make_claim(stream_a);
    const auto b = make_claim(stream_b);
    ScopeStore store;
    store.due = {a, b};
    ScopeExecutor executor;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream_a), store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pump(UnixMillis{1}).started == 2);
    executor.completions = {delivered(a), delivered(b)};
    executor.throw_after_output = true;
    REQUIRE_THROWS_AS(runner->pump(UnixMillis{2}), std::runtime_error);
    REQUIRE(runner->quiesced());
    REQUIRE(runner->pending_results() == 1);
    REQUIRE(store.installs.empty());
    auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 2);
    REQUIRE(handoff.known_results[0].completion.result.result == delivered(a).result.result);
    REQUIRE(handoff.known_results[1].completion.stream == stream_b);
    REQUIRE(handoff.collection_error.code == "cell.executor_handoff_poll_failed");
    REQUIRE(executor.completions.empty());
    REQUIRE(runner->locally_drained());
    REQUIRE(runner->take_handoff().known_results.empty());
}

TEST_CASE("TaskRunner install exception retains one result and leaves the next for handoff",
          "[cell_svc][task_runner][handoff][exception]") {
    const auto [stream_a, stream_b] = colliding_tenants();
    const auto a = make_claim(stream_a);
    const auto b = make_claim(stream_b);
    ScopeStore store;
    store.due = {a, b};
    ScopeExecutor executor;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream_a), store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pump(UnixMillis{1}).started == 2);
    executor.completions = {delivered(a), delivered(b)};
    store.throw_install = true;
    REQUIRE_THROWS_AS(runner->pump(UnixMillis{2}), std::runtime_error);
    REQUIRE(runner->pending_results() == 1);
    REQUIRE(executor.completions.size() == 1);
    auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 2);
    REQUIRE(executor.completions.empty());
}

TEST_CASE("TaskRunner bounded final drain reaches current result behind a full stale backlog",
          "[cell_svc][task_runner][handoff]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store;
    store.due = {claim};
    ScopeExecutor executor;
    auto options = scope_options(stream);
    options.max_in_flight = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pump(UnixMillis{1}).started == 1);
    auto stale = delivered(claim);
    stale.generation = Generation{1};
    for (unsigned i = 1; i < cell_svc::TaskExecutor::completion_capacity; ++i)
        executor.completions.push_back(stale);
    executor.completions.push_back(delivered(claim));
    const auto before = executor.polls;
    SECTION("normal drain") {}
    SECTION("every nonempty poll throws after transfer") { executor.throw_after_output = true; }
    // Test the runner member itself: Result::operator-> may throw independently.
    static_assert(noexcept(std::declval<cell_svc::TaskRunner&>().take_handoff()));
    static_assert(std::is_nothrow_move_constructible_v<cell_svc::TaskRunnerHandoff>);
    static_assert(std::is_nothrow_move_constructible_v<cell_svc::TaskKnownResult>);
    auto handoff = runner->take_handoff();
    REQUIRE(executor.polls - before == cell_svc::TaskExecutor::completion_capacity);
    REQUIRE(executor.completions.empty());
    REQUIRE(handoff.known_results.size() == 1);
    REQUIRE(handoff.known_results[0].completion.generation == claim.generation);
    REQUIRE(handoff.known_results[0].intent.supplier == "scope-test");
    REQUIRE(handoff.unresolved_claims.size() == 1);
}

TEST_CASE("TaskRunner retains preparation rejection across lease expiry and recovery scan",
          "[cell_svc][task_runner][recovery][handoff]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store;
    store.due = {claim};
    store.install_outcomes = {NotCommitted{err("cell.version_conflict")},
                              NotCommitted{err("cell.version_conflict")}};
    ScopeExecutor executor;
    executor.reject = true;
    executor.rejection = delivered(claim).result;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream), store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pump(UnixMillis{1}).claimed == 1);
    store.expired.push_back({claim.task.id, stream, OwnerEpoch{1}, claim.generation,
                             claim.task.attempt});
    REQUIRE(runner->pump(UnixMillis{1001}).install_retried == 1);
    REQUIRE(store.recoveries == 0);
    REQUIRE(runner->pending_results() == 1);
    auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    REQUIRE(handoff.known_results[0].completion.kind == cell_svc::TaskCompletion::Kind::rejected);
    REQUIRE(handoff.known_results[0].intent.claim.stream == stream);
    REQUIRE(handoff.known_results[0].intent.claim.task == claim.task.id);
    REQUIRE(handoff.known_results[0].intent.claim.epoch == OwnerEpoch{1});
    REQUIRE(executor.started.empty());
}

TEST_CASE("TaskRunner journals delivered and rejected results before installation", "[cell_svc][task_runner][journal]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store; store.due.push_back(claim);
    ScopeExecutor executor;
    SECTION("delivered") {}
    SECTION("prepare rejection") { executor.reject = true; executor.rejection = delivered(claim).result; }
    ScopeJournal journal;
    TaskBoundaryOutcome unknown; unknown.observation = TaskBoundaryObservation::unknown;
    unknown.error = err("test.journal_unknown");
    TaskBoundaryOutcome failed; failed.observation = TaskBoundaryObservation::not_committed;
    failed.error = err("test.journal_failed");
    journal.outcomes = {unknown, failed, confirmed_boundary()};
    auto runner = cell_svc::TaskRunner::open(scope_options(stream), store, executor, &journal);
    REQUIRE(runner);
    runner->pump(UnixMillis{1});
    if (!executor.reject) {
        executor.completions.push_back(delivered(claim));
        runner->pump(UnixMillis{2});
    }
    REQUIRE(store.installs.empty());
    REQUIRE(runner->pending_results() == 1);
    runner->pump(UnixMillis{1001});
    REQUIRE(store.installs.empty());
    const auto installed = runner->pump(UnixMillis{1002});
    REQUIRE(installed.completed + installed.rejected == 1);
    REQUIRE(journal.writes.size() == 3);
    REQUIRE(journal.writes[0].payload == journal.writes[1].payload);
    REQUIRE(journal.writes[0].payload_digest == journal.writes[2].payload_digest);
    REQUIRE(executor.started.size() == (executor.reject ? 0u : 1u));
    REQUIRE(store.unknowns.empty());
}

TEST_CASE("TaskRunner revalidates original retained evidence under current authority", "[cell_svc][task_runner][journal]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store; ScopeExecutor executor; ScopeJournal journal; Revalidator validator;
    journal.page.records.push_back(journal_record(journal_known(claim)));
    auto opts = scope_options(stream); opts.owner_epoch = OwnerEpoch{2};
    bool callback = true;
    SECTION("explicit business revalidation installs old task generation") {}
    SECTION("no callback keeps outstanding") { callback = false; }
    SECTION("callback defers") { validator.defer = true; }
    auto runner = cell_svc::TaskRunner::open(opts, store, executor, &journal, callback ? &validator : nullptr);
    REQUIRE(runner);
    const auto stats = runner->pump(UnixMillis{1});
    REQUIRE(stats.retained_scanned == 1);
    REQUIRE(validator.calls == (callback ? 1u : 0u));
    if (callback && !validator.defer) {
        REQUIRE(stats.revalidated == 1);
        REQUIRE(store.installs.front() == scope_of(claim));
        REQUIRE(store.installed_results.front() == std::vector<std::byte>{std::byte{0x55}});
    } else { REQUIRE(store.installs.empty()); REQUIRE(stats.retained_outstanding == 1); }
    REQUIRE(executor.started.empty());
}

TEST_CASE("TaskRunner protects retained active slots and owned flush payload", "[cell_svc][task_runner][journal]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store; store.due.push_back(claim);
    ScopeExecutor executor; ScopeJournal journal;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream), store, executor, &journal);
    REQUIRE(runner); runner->pump(UnixMillis{1});
    store.recovery_error = err("cell.result_retained");
    runner->pump(UnixMillis{1001});
    REQUIRE(runner->in_flight() == 1);
    REQUIRE(executor.cancelled.empty());
    executor.completions.push_back(delivered(claim));
    auto handoff = runner->take_handoff();
    REQUIRE(journal.writes.empty());
    TaskBoundaryOutcome unknown; unknown.observation = TaskBoundaryObservation::unknown;
    journal.outcomes.push_back(unknown);
    auto flush = cell_svc::flush_task_result_handoff(handoff, journal, OwnerEpoch{1}, 1);
    REQUIRE(flush.failed == 1); REQUIRE(handoff.known_results.size() == 1);
    REQUIRE_FALSE(handoff.known_results[0].journal_confirmed);
    flush = cell_svc::flush_task_result_handoff(handoff, journal, OwnerEpoch{2}, 1);
    REQUIRE(flush.confirmed == 1);
    REQUIRE(journal.writes[0].payload == journal.writes[1].payload);
    REQUIRE(journal.writes[1].claim.epoch == OwnerEpoch{2});
}

TEST_CASE("TaskRunner retains journal confirmation across unchanged guard conflicts", "[cell_svc][task_runner][journal]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store; store.due.push_back(claim);
    store.install_outcomes = {NotCommitted{err("cell.version_conflict")},
                              NotCommitted{err("cell.result_installation_unproven")}};
    ScopeExecutor executor; ScopeJournal journal;
    auto runner = cell_svc::TaskRunner::open(scope_options(stream), store, executor, &journal);
    REQUIRE(runner); runner->pump(UnixMillis{1});
    executor.completions.push_back(delivered(claim));
    REQUIRE(runner->pump(UnixMillis{2}).install_retried == 1);
    REQUIRE(runner->pump(UnixMillis{1001}).install_retried == 1);
    REQUIRE(runner->pending_results() == 1); REQUIRE(journal.writes.size() == 1);
    auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results[0].journal_confirmed);
    REQUIRE(handoff.known_results[0].completion.result.guard.epoch == OwnerEpoch{1});
    auto flush = cell_svc::flush_task_result_handoff(handoff, journal, OwnerEpoch{1}, 1);
    REQUIRE(flush.attempted == 0); REQUIRE(executor.started.size() == 1);
}

TEST_CASE("TaskRunner revalidates a local journal confirmed version conflict", "[cell_svc][task_runner][journal]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store; store.due.push_back(claim);
    ScopeExecutor executor; ScopeJournal journal; Revalidator validator;
    validator.current_epoch = OwnerEpoch{1};
    auto runner = cell_svc::TaskRunner::open(scope_options(stream), store, executor, &journal, &validator);
    REQUIRE(runner); runner->pump(UnixMillis{1});
    store.install_outcomes.push_back(NotCommitted{err("cell.version_conflict")});
    executor.completions.push_back(delivered(claim));
    runner->pump(UnixMillis{2});
    REQUIRE(runner->pending_results() == 1);
    REQUIRE(journal.writes.size() == 1);
    const auto original_payload = journal.writes.front().payload;
    journal.page.records = {journal.writes.front()};
    store.install_outcomes.push_back(NotCommitted{err("cell.version_conflict")});
    const auto stats = runner->pump(UnixMillis{3});
    REQUIRE(validator.calls == 1); REQUIRE(stats.revalidated == 1);
    REQUIRE(runner->locally_drained()); REQUIRE(executor.started.size() == 1);
    REQUIRE(store.installed_results.back() == std::vector<std::byte>{std::byte{0x55}});
    REQUIRE(journal.writes.size() == 1); REQUIRE(journal.writes.front().payload == original_payload);
}

TEST_CASE("TaskRunner confirms a fresh unknown install after its journal record disappears", "[cell_svc][task_runner][journal]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store; store.due.push_back(claim);
    ScopeExecutor executor; ScopeJournal journal; Revalidator validator;
    auto opts = scope_options(stream); opts.owner_epoch = OwnerEpoch{2};
    auto runner = cell_svc::TaskRunner::open(opts, store, executor, &journal, &validator);
    REQUIRE(runner); runner->pump(UnixMillis{1});
    journal.page.records = {journal_record(journal_known(claim))};
    store.install_outcomes.push_back(UnknownCommit{{}, err("test.fresh_commit_unknown")});
    const auto unknown = runner->pump(UnixMillis{2});
    REQUIRE(unknown.install_retried == 1);
    REQUIRE(unknown.last_error.code == "test.fresh_commit_unknown");
    REQUIRE(runner->pending_results() == 1); REQUIRE(validator.calls == 1);
    journal.page.records.clear(); // transaction committed and removed it from outstanding scan
    SECTION("next pump retries the exact fresh command and clears slot") {
        const auto stats = runner->pump(UnixMillis{1001});
        REQUIRE(stats.revalidated == 1); REQUIRE(runner->locally_drained());
        REQUIRE(store.installed_batches.size() == 2);
        auto first = journal_known(claim); first.completion.result = store.installed_batches[0];
        auto retry = journal_known(claim); retry.completion.result = store.installed_batches[1];
        // Encode with the fresh epoch solely to compare every batch field including identity.
        first.intent.claim.epoch = retry.intent.claim.epoch = OwnerEpoch{2};
        auto a = cell_svc::encode_task_known_result(first);
        auto b = cell_svc::encode_task_known_result(retry);
        REQUIRE(a); REQUIRE(b); REQUIRE(*a == *b);
    }
    SECTION("handoff preserves fresh confirmation separately from original evidence") {
        auto handoff = runner->take_handoff();
        REQUIRE(handoff.known_results.size() == 1);
        const auto& known = handoff.known_results.front();
        REQUIRE(known.pending_install_confirmation.has_value());
        REQUIRE(known.pending_install_confirmation->guard.epoch == OwnerEpoch{2});
        REQUIRE(known.pending_install_confirmation->result == std::vector<std::byte>{std::byte{0x55}});
        REQUIRE(known.completion.result.guard.epoch == OwnerEpoch{1});
        REQUIRE(known.completion.result.result == std::vector<std::byte>{std::byte{0x42}});
        REQUIRE(known.journal_record->payload == journal_record(journal_known(claim)).payload);
    }
    REQUIRE(validator.calls == 1); REQUIRE(executor.started.size() == 1);
    REQUIRE(store.unknowns.empty()); REQUIRE(journal.writes.empty());
}

TEST_CASE("TaskRunner retains a recovered fresh install without a local active slot",
          "[cell_svc][task_runner][journal][recovery]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store; // no due claims: the evidence is discovered only through the journal
    ScopeExecutor executor; ScopeJournal journal; Revalidator validator;
    auto opts = scope_options(stream); opts.owner_epoch = OwnerEpoch{2};
    journal.page.records.push_back(journal_record(journal_known(claim)));
    auto runner = cell_svc::TaskRunner::open(opts, store, executor, &journal, &validator);
    REQUIRE(runner);
    store.install_outcomes.push_back(UnknownCommit{{}, err("test.recovered_unknown")});
    const auto first = runner->pump(UnixMillis{1});
    REQUIRE(first.retained_scanned == 1);
    REQUIRE(first.install_retried == 1);
    REQUIRE(first.last_error.code == "test.recovered_unknown");
    REQUIRE(runner->pending_results() == 1);
    REQUIRE(validator.calls == 1);
    // The transaction may have committed and removed itself from the outstanding scan.
    journal.page.records.clear();
    SECTION("later pump confirms the exact recovered fresh command") {
        const auto stats = runner->pump(UnixMillis{2});
        REQUIRE(stats.revalidated == 1);
        REQUIRE(runner->locally_drained());
        REQUIRE(store.installed_batches.size() == 2);
        auto first_batch = journal_known(claim); first_batch.completion.result = store.installed_batches[0];
        auto retry = journal_known(claim); retry.completion.result = store.installed_batches[1];
        first_batch.intent.claim.epoch = retry.intent.claim.epoch = OwnerEpoch{2};
        auto a = cell_svc::encode_task_known_result(first_batch);
        auto b = cell_svc::encode_task_known_result(retry);
        REQUIRE(a); REQUIRE(b); REQUIRE(*a == *b);
    }
    SECTION("handoff preserves the uncertain recovered command and original evidence") {
        auto handoff = runner->take_handoff();
        REQUIRE(handoff.known_results.size() == 1);
        const auto& known = handoff.known_results.front();
        REQUIRE(known.requires_revalidation);
        REQUIRE(known.journal_confirmed);
        REQUIRE(known.pending_install_confirmation.has_value());
        REQUIRE(known.pending_install_confirmation->guard.epoch == OwnerEpoch{2});
        REQUIRE(known.pending_install_confirmation->result == std::vector<std::byte>{std::byte{0x55}});
        REQUIRE(known.completion.result.guard.epoch == OwnerEpoch{1});
        REQUIRE(known.completion.result.result == delivered(claim).result.result);
        REQUIRE(known.journal_record->payload == journal_record(journal_known(claim)).payload);
    }
    REQUIRE(validator.calls == 1);
    REQUIRE(executor.started.empty()); // recovery never re-enters an external supplier
}

TEST_CASE("TaskRunner keeps a recovered fresh candidate when installation throws",
          "[cell_svc][task_runner][journal][recovery][exception]") {
    const StreamKey stream{scope_id<TenantId>(1), scope_id<StreamId>(1)};
    const auto claim = make_claim(stream);
    ScopeStore store; /* no local claim */ ScopeExecutor executor; ScopeJournal journal;
    Revalidator validator;
    auto opts = scope_options(stream); opts.owner_epoch = OwnerEpoch{2};
    journal.page.records.push_back(journal_record(journal_known(claim)));
    auto runner = cell_svc::TaskRunner::open(opts, store, executor, &journal, &validator);
    REQUIRE(runner);
    store.throw_install = true;
    REQUIRE_THROWS_AS(runner->pump(UnixMillis{1}), std::runtime_error);
    REQUIRE(runner->pending_results() == 1);
    auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    const auto& known = handoff.known_results.front();
    REQUIRE(known.requires_revalidation);
    REQUIRE(known.journal_confirmed);
    REQUIRE(known.pending_install_confirmation.has_value());
    REQUIRE(known.pending_install_confirmation->guard.epoch == OwnerEpoch{2});
    REQUIRE(executor.started.empty());
}

