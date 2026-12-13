#include <oly/cell/commit_batch_codec.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/cell_svc/task_runner.hpp>
#include <oly/core/hash.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <deque>
#include <optional>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::cell;

namespace {

template <typename Id>
Id id(std::uint32_t value) {
    Ulid::Bytes bytes{};
    for (std::size_t i = 0; i < 4; ++i) {
        bytes[bytes.size() - 1 - i] = static_cast<std::byte>(value & 0xffu);
        value >>= 8;
    }
    return Id::from_bytes(bytes);
}

TaskBoundaryOutcome confirmed_boundary() {
    TaskBoundaryOutcome outcome;
    outcome.observation = TaskBoundaryObservation::confirmed;
    return outcome;
}
TaskBoundaryOutcome unknown_boundary(const char* code = "test.commit_unknown") {
    TaskBoundaryOutcome outcome;
    outcome.observation = TaskBoundaryObservation::unknown;
    outcome.error = err(code);
    return outcome;
}
TaskBoundaryOutcome not_committed_boundary(const char* code = "test.not_committed") {
    TaskBoundaryOutcome outcome;
    outcome.observation = TaskBoundaryObservation::not_committed;
    outcome.error = err(code);
    return outcome;
}
ConfirmedReceipt confirmed_receipt() {
    ConfirmedReceipt receipt;
    return receipt;
}

TaskClaim claim_for(const StreamKey& stream) {
    TaskClaim claim;
    claim.task.id = id<TaskId>(11);
    claim.task.stream = stream;
    claim.task.origin = id<CommandId>(12);
    claim.task.state = TaskState::claimed;
    claim.task.generation = Generation{2};
    claim.task.attempt = Attempt{1};
    claim.generation = Generation{2};
    claim.claim_until = UnixMillis{1000};
    return claim;
}

CommitBatch batch_for(const TaskClaim& claim) {
    CommitBatch batch;
    batch.identity.key.resource = claim.task.stream;
    batch.identity.key.principal = id<PrincipalId>(13);
    batch.identity.key.action = "task.result";
    batch.identity.key.command = claim.task.origin;
    batch.identity.format = command_identity_version;
    batch.identity.issuer_generation = Generation{1};
    batch.identity.issued_at = UnixMillis{100};
    batch.identity.admission_until = UnixMillis{10000};
    batch.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x21}});
    batch.digest.version = request_digest_version;
    batch.digest.hash = sha256(std::vector<std::byte>{std::byte{0x22}});
    batch.guard.partition = partition_for(claim.task.stream);
    batch.guard.epoch = OwnerEpoch{1};
    batch.guard.expected = {Sequence{0}, Revision{0}, Revision{0}, Revision{1}};
    batch.guard.required_permissions = 1;
    batch.now = UnixMillis{200};
    batch.terminal_state = CommandState::committed;
    batch.result_code = "candidate-test";
    batch.result = {std::byte{0x33}};
    batch.retain_until = UnixMillis{100000};
    return batch;
}

cell_svc::TaskCompletion completion_for(const TaskClaim& claim) {
    cell_svc::TaskCompletion completion;
    completion.kind = cell_svc::TaskCompletion::Kind::delivered;
    completion.task = claim.task.id;
    completion.stream = claim.task.stream;
    completion.generation = claim.generation;
    completion.result = batch_for(claim);
    return completion;
}

cell_svc::TaskKnownResult known_for(const TaskClaim& claim) {
    cell_svc::TaskKnownResult known;
    known.claim = claim;
    known.intent.claim = {claim.task.id, claim.task.stream, OwnerEpoch{1},
                          claim.generation, claim.task.attempt};
    known.intent.supplier = "candidate-test";
    known.intent.effect_key = "effect-11";
    known.intent.supplier_supports_idempotency = true;
    known.completion = completion_for(claim);
    return known;
}

TaskResultRecord record_for(const TaskClaim& claim) {
    auto known = known_for(claim);
    auto payload = cell_svc::encode_task_known_result(known);
    REQUIRE(payload);
    TaskResultRecord record{known.intent.claim, cell_svc::task_result_codec_version,
                            std::move(*payload), {}};
    record.payload_digest = sha256(record.payload);
    return record;
}

TaskResultKey result_key(const TaskResultRecord& record) {
    return {record.claim.stream, record.claim.task, record.claim.generation,
            record.claim.attempt};
}
bool same_key(const TaskResultKey& a, const TaskResultKey& b) {
    return a.stream == b.stream && a.task == b.task &&
           a.generation == b.generation && a.attempt == b.attempt;
}

class TaskStoreStub : public TaskStore {
public:
    Result<std::vector<TaskClaim>> claim_due(PartitionId, OwnerEpoch, UnixMillis,
                                             UnixMillis, std::uint32_t limit) override {
        std::vector<TaskClaim> out;
        while (!due.empty() && out.size() < limit) {
            out.push_back(std::move(due.front()));
            due.pop_front();
        }
        return out;
    }
    WriteOutcome install_result(const CommitBatch&, TaskId, Generation) override {
        ++direct_installs;
        return confirmed_receipt();
    }
    TaskBoundaryOutcome begin_dispatch(const TaskDispatchIntent&) override {
        return confirmed_boundary();
    }
    TaskBoundaryOutcome confirm_dispatch_sent(const TaskDispatchIntent&) override {
        return confirmed_boundary();
    }
    TaskBoundaryOutcome retry_undispatched(const TaskClaimRef&) override {
        return confirmed_boundary();
    }
    TaskBoundaryOutcome mark_dispatch_unknown(const TaskDispatchIntent&) override {
        return confirmed_boundary();
    }
    Result<TaskRecoveryPage> scan_expired_claims(PartitionId, OwnerEpoch, std::uint32_t,
        const std::optional<TaskRecoveryCursor>&) override { return TaskRecoveryPage{}; }
    Result<void> recover_claim(const TaskClaimRef&, UnixMillis) override { return {}; }

    std::deque<TaskClaim> due;
    std::uint32_t direct_installs{};
};

class CandidateFake final : public TaskStoreStub,
                            public TaskResultJournal,
                            public TaskInstallCandidateStore {
public:
    TaskBoundaryOutcome retain_result(const TaskResultRecord& record) override {
        journal_records.push_back(record);
        if (journal_outcomes.empty()) return confirmed_boundary();
        auto outcome = journal_outcomes.front();
        journal_outcomes.pop_front();
        return outcome;
    }
    Result<TaskResultPage> scan_retained_results(PartitionId, OwnerEpoch,
        std::uint32_t, const std::optional<TaskResultKey>&) override {
        ++journal_scans;
        return TaskResultPage{};
    }

    TaskInstallCandidateOutcome retain_candidate(const TaskResultRecord& record,
                                                  const CommitBatch& batch) override {
        ++candidate_retains;
        candidate_records.push_back(record);
        candidate_batches.push_back(batch);
        const auto expected = install_candidate_ref(result_key(record), batch);
        REQUIRE(expected);
        candidate_refs.push_back(*expected);
        TaskInstallCandidateOutcome outcome;
        outcome.candidate = *expected;
        outcome.boundary = confirmed_boundary();
        if (!candidate_retain_outcomes.empty()) {
            outcome.boundary = candidate_retain_outcomes.front();
            candidate_retain_outcomes.pop_front();
        }
        if (outcome.boundary.observation == TaskBoundaryObservation::confirmed) {
            auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto& item) {
                return same_key(result_key(item.record), result_key(record));
            });
            if (found == candidates.end()) {
                candidates.push_back({record, *expected, batch, OwnerEpoch{1}, false});
            } else if (found->candidate == *expected) {
                found->record = record;
                found->batch = batch;
            } else {
                outcome.boundary = not_committed_boundary("cell.candidate_conflict");
            }
        }
        return outcome;
    }
    Result<TaskInstallCandidatePage> scan_candidates(PartitionId, OwnerEpoch,
        std::uint32_t limit, const std::optional<TaskResultKey>& after) override {
        ++candidate_scans;
        TaskInstallCandidatePage page;
        for (const auto& item : candidates) {
            const auto key = result_key(item.record);
            if (after && same_key(key, *after)) continue;
            if (!item.installed && !include_installed) continue;
            page.candidates.push_back(item);
            if (page.candidates.size() == limit) {
                page.next = key;
                break;
            }
        }
        return page;
    }
    WriteOutcome install_candidate(const TaskInstallCandidateRequest& request) override {
        install_requests.push_back(request);
        WriteOutcome outcome = confirmed_receipt();
        if (!install_outcomes.empty()) {
            outcome = install_outcomes.front();
            install_outcomes.pop_front();
        }
        if (std::holds_alternative<ConfirmedReceipt>(outcome)) {
            auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto& item) {
                return same_key(result_key(item.record), result_key(request.record)) &&
                       item.candidate == request.candidate;
            });
            if (found != candidates.end()) found->installed = true;
        }
        return outcome;
    }
    Result<TaskResultInstallation> confirm_candidate(
        const TaskInstallCandidateRequest& request) override {
        confirm_requests.push_back(request);
        auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto& item) {
            return same_key(result_key(item.record), result_key(request.record)) &&
                   item.candidate == request.candidate;
        });
        if (found == candidates.end()) return unexpected(err("test.candidate_missing"));
        TaskResultInstallation result;
        result.observation = TaskResultInstallationObservation::confirmed;
        result.receipt.emplace();
        result.receipt->identity = found->batch.identity;
        result.receipt->digest = found->batch.digest;
        result.receipt->state = found->batch.terminal_state;
        result.receipt->terminal_at = UnixMillis{300};
        result.evidence.emplace();
        candidates.erase(found);
        return result;
    }

    std::deque<TaskBoundaryOutcome> journal_outcomes;
    std::deque<TaskBoundaryOutcome> candidate_retain_outcomes;
    std::deque<WriteOutcome> install_outcomes;
    std::vector<TaskResultRecord> journal_records;
    std::vector<TaskResultRecord> candidate_records;
    std::vector<CommitBatch> candidate_batches;
    std::vector<InstallCandidateRef> candidate_refs;
    std::vector<TaskInstallCandidate> candidates;
    std::vector<TaskInstallCandidateRequest> install_requests;
    std::vector<TaskInstallCandidateRequest> confirm_requests;
    std::uint32_t candidate_retains{};
    std::uint32_t candidate_scans{};
    std::uint32_t journal_scans{};
    bool include_installed{true};
};

class LegacyJournalStore final : public TaskStoreStub, public TaskResultJournal {
public:
    TaskBoundaryOutcome retain_result(const TaskResultRecord&) override {
        return confirmed_boundary();
    }
    Result<TaskResultPage> scan_retained_results(PartitionId, OwnerEpoch,
        std::uint32_t, const std::optional<TaskResultKey>&) override { return TaskResultPage{}; }
};

class RunnerExecutor final : public cell_svc::TaskExecutor {
public:
    bool has_capacity() const noexcept override { return true; }
    cell_svc::TaskPreparation prepare(const TaskClaim&) override {
        cell_svc::TaskPreparation prepared;
        prepared.kind = cell_svc::TaskPreparation::Kind::dispatch;
        prepared.intent.supplier = "candidate-test";
        prepared.intent.effect_key = "effect-11";
        prepared.intent.supplier_supports_idempotency = true;
        return prepared;
    }
    void start(const TaskClaim& claim, const TaskDispatchIntent&) override {
        ++starts;
        completions.push_back(completion_for(claim));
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
    void request_cancel(const StreamKey&, TaskId, Generation) noexcept override {}

    std::uint32_t starts{};
    std::deque<cell_svc::TaskCompletion> completions;
};

class CountingRevalidator final : public cell_svc::TaskResultRevalidator {
public:
    Result<std::optional<CommitBatch>> revalidate(const cell_svc::TaskKnownResult&) override {
        ++calls;
        return std::optional<CommitBatch>{};
    }
    std::uint32_t calls{};
};

cell_svc::TaskRunnerOptions options_for(const StreamKey& stream) {
    cell_svc::TaskRunnerOptions options;
    options.partition = partition_for(stream);
    options.owner_epoch = OwnerEpoch{1};
    options.max_claims_per_pump = 2;
    options.max_dispatches_per_pump = 2;
    options.max_in_flight = 2;
    return options;
}

} // namespace

TEST_CASE("candidate mode retries identical retain and install references",
          "[cell_svc][task_runner][candidate]") {
    const StreamKey stream{id<TenantId>(1), id<StreamId>(2)};
    auto claim = claim_for(stream);
    CandidateFake store;
    store.due.push_back(claim);
    store.candidate_retain_outcomes.push_back(unknown_boundary("test.retain_unknown"));
    store.install_outcomes.push_back(UnknownCommit{
        batch_for(claim).identity.key, err("test.install_unknown")});
    RunnerExecutor executor;
    auto options = options_for(stream);
    options.journal_required = true;
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store);
    REQUIRE(runner);

    runner->pump(UnixMillis{1}); // claim and start
    REQUIRE(executor.starts == 1);
    runner->pump(UnixMillis{2}); // original batch cached; candidate retain is unknown
    REQUIRE(store.journal_records.size() == 1);
    REQUIRE(store.candidate_retains == 1);
    REQUIRE(store.install_requests.empty());
    REQUIRE(runner->pending_results() == 1);

    runner->pump(UnixMillis{3}); // retry same candidate; install is unknown, scan retries same ref
    REQUIRE(store.candidate_retains >= 2);
    REQUIRE(store.candidate_refs.size() == store.candidate_retains);
    for (const auto& ref : store.candidate_refs) REQUIRE(ref == store.candidate_refs.front());
    REQUIRE(store.install_requests.size() == 2);
    REQUIRE(store.install_requests[0].candidate == store.install_requests[1].candidate);
    REQUIRE(store.confirm_requests.size() == 1);
    REQUIRE(store.direct_installs == 0);
    REQUIRE(runner->pending_results() == 0);
}

TEST_CASE("candidate scan confirms installed row without revalidation or executor start",
          "[cell_svc][task_runner][candidate][recovery]") {
    const StreamKey stream{id<TenantId>(3), id<StreamId>(4)};
    const auto claim = claim_for(stream);
    CandidateFake store;
    auto known = known_for(claim);
    auto payload = cell_svc::encode_task_known_result(known);
    REQUIRE(payload);
    TaskResultRecord record{known.intent.claim, cell_svc::task_result_codec_version,
                            std::move(*payload), {}};
    record.payload_digest = sha256(record.payload);
    auto candidate_ref = install_candidate_ref(result_key(record), known.completion.result);
    REQUIRE(candidate_ref);
    store.candidates.push_back({record, *candidate_ref, known.completion.result,
                                OwnerEpoch{1}, true});
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    const auto stats = runner->pump(UnixMillis{1});
    REQUIRE(stats.completed == 1);
    REQUIRE(store.candidate_scans == 1);
    REQUIRE(store.install_requests.empty());
    REQUIRE(store.confirm_requests.size() == 1);
    REQUIRE(revalidator.calls == 0);
    REQUIRE(executor.starts == 0);
    REQUIRE(store.direct_installs == 0);
    REQUIRE(runner->pending_results() == 0);
}

TEST_CASE("candidate option stays opt-in and requires journal plus candidate port",
          "[cell_svc][task_runner][candidate][config]") {
    const StreamKey stream{id<TenantId>(5), id<StreamId>(6)};
    RunnerExecutor executor;
    LegacyJournalStore legacy;
    auto defaults = options_for(stream);
    REQUIRE_FALSE(defaults.candidate_required);
    REQUIRE(cell_svc::TaskRunner::open(defaults, legacy, executor));

    defaults.candidate_required = true;
    auto missing_candidates = cell_svc::TaskRunner::open(defaults, legacy, executor, &legacy);
    REQUIRE_FALSE(missing_candidates);
    REQUIRE(missing_candidates.error().code == "cell.install_candidate_store_required");

    CandidateFake candidates;
    auto missing_journal = cell_svc::TaskRunner::open(defaults, candidates, executor);
    REQUIRE_FALSE(missing_journal);
    REQUIRE(missing_journal.error().code == "cell.result_journal_required");
}

TEST_CASE("candidate recovery rejects same-key batch with different authenticated identity",
          "[cell_svc][task_runner][candidate][scope]") {
    const StreamKey stream{id<TenantId>(7), id<StreamId>(8)};
    const auto claim = claim_for(stream);
    CandidateFake store;
    auto record = record_for(claim);
    auto batch = known_for(claim).completion.result;
    batch.identity.authentication.bytes[0] ^= std::byte{0x01};
    auto candidate_ref = install_candidate_ref(result_key(record), batch);
    REQUIRE(candidate_ref);
    store.candidates.push_back({record, *candidate_ref, batch, OwnerEpoch{1}, false});
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    const auto stats = runner->pump(UnixMillis{1});
    REQUIRE(stats.errors == 1);
    REQUIRE(stats.last_error.code == "cell.result_revalidation_scope");
    REQUIRE(revalidator.calls == 0);
    REQUIRE(executor.starts == 0);
    REQUIRE(store.install_requests.empty());
    REQUIRE(runner->pending_results() == 0);
}

TEST_CASE("candidate scan never replaces a local exact pending batch on conflict",
          "[cell_svc][task_runner][candidate][conflict]") {
    const StreamKey stream{id<TenantId>(9), id<StreamId>(10)};
    auto claim = claim_for(stream);
    CandidateFake store;
    store.due.push_back(claim);
    auto record = record_for(claim);
    auto conflicting = batch_for(claim);
    conflicting.result = {std::byte{0x44}};
    auto candidate_ref = install_candidate_ref(result_key(record), conflicting);
    REQUIRE(candidate_ref);
    RunnerExecutor executor;
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store);
    REQUIRE(runner);

    runner->pump(UnixMillis{1}); // claim and start before a conflicting candidate appears
    store.candidates.push_back({record, *candidate_ref, conflicting, OwnerEpoch{1}, false});
    runner->pump(UnixMillis{2}); // local original batch conflicts with the stored candidate
    REQUIRE(store.install_requests.empty());
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    REQUIRE(handoff.known_results.front().pending_install_confirmation.has_value());
    REQUIRE(handoff.known_results.front().pending_install_confirmation->result ==
            std::vector<std::byte>{std::byte{0x33}});
}
