#include <oly/cell/commit_batch_codec.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/cell_svc/task_runner.hpp>
#include <oly/core/hash.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cstddef>
#include <deque>
#include <optional>
#include <stdexcept>
#include <tuple>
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
bool key_before(const TaskResultKey& a, const TaskResultKey& b) {
    return std::tie(a.stream, a.task, a.generation, a.attempt) <
           std::tie(b.stream, b.task, b.generation, b.attempt);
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

class CandidateFake : public TaskStoreStub,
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
    Result<TaskResultPage> scan_retained_results(PartitionId partition, OwnerEpoch epoch,
        std::uint32_t limit, const std::optional<TaskResultKey>& after) override {
        ++journal_scans;
        journal_limits.push_back(limit);
        journal_cursors.push_back(after);
        std::vector<const TaskResultRecord*> ordered;
        for (const auto& record : outstanding) {
            if (partition_for(record.claim.stream) != partition ||
                (after && !key_before(*after, result_key(record)))) continue;
            ordered.push_back(&record);
        }
        std::sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) {
            return key_before(result_key(*a), result_key(*b));
        });
        TaskResultPage page;
        for (const auto* record : ordered) {
            page.records.push_back(*record);
            page.records.back().claim.epoch = epoch;
            if (page.records.size() == limit) {
                page.next = result_key(page.records.back());
                break;
            }
        }
        return page;
    }

    TaskInstallCandidateOutcome retain_candidate(const TaskResultRecord& record,
                                                  const CommitBatch& batch) override {
        ++candidate_retains;
        candidate_records.push_back(record);
        candidate_batches.push_back(batch);
        const auto expected = install_candidate_ref(result_key(record), batch);
        REQUIRE(expected);
        candidate_refs.push_back(*expected);
        if (race_winner) {
            candidates.push_back(std::move(*race_winner));
            race_winner.reset();
        }
        if (throw_retain) throw std::runtime_error("retain exception");
        TaskInstallCandidateOutcome outcome;
        outcome.candidate = *expected;
        outcome.boundary = confirmed_boundary();
        if (!candidate_retain_outcomes.empty()) {
            outcome.boundary = candidate_retain_outcomes.front();
            candidate_retain_outcomes.pop_front();
        }
        if (outcome.boundary.observation == TaskBoundaryObservation::confirmed ||
            (retain_unknown_writes &&
             outcome.boundary.observation == TaskBoundaryObservation::unknown)) {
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
        if (hide_candidates) return page;
        for (const auto& item : candidates) {
            if (std::find(confirmed_refs.begin(), confirmed_refs.end(), item.candidate) !=
                confirmed_refs.end()) continue;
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
        if (throw_install) throw std::runtime_error("install exception");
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
        confirmed_refs.push_back(found->candidate);
        outstanding.erase(std::remove_if(outstanding.begin(), outstanding.end(), [&](const auto& row) {
            return same_key(result_key(row), result_key(request.record));
        }), outstanding.end());
        return result;
    }

    std::deque<TaskBoundaryOutcome> journal_outcomes;
    std::deque<TaskBoundaryOutcome> candidate_retain_outcomes;
    std::deque<WriteOutcome> install_outcomes;
    std::vector<TaskResultRecord> journal_records;
    std::vector<TaskResultRecord> outstanding;
    std::vector<InstallCandidateRef> confirmed_refs;
    std::optional<TaskInstallCandidate> race_winner;
    bool retain_unknown_writes{};
    bool throw_retain{};
    bool throw_install{};
    bool hide_candidates{};
    std::vector<TaskResultRecord> candidate_records;
    std::vector<CommitBatch> candidate_batches;
    std::vector<InstallCandidateRef> candidate_refs;
    std::vector<TaskInstallCandidate> candidates;
    std::vector<TaskInstallCandidateRequest> install_requests;
    std::vector<TaskInstallCandidateRequest> confirm_requests;
    std::uint32_t candidate_retains{};
    std::uint32_t candidate_scans{};
    std::uint32_t journal_scans{};
    std::vector<std::uint32_t> journal_limits;
    std::vector<std::optional<TaskResultKey>> journal_cursors;
    bool include_installed{true};
};

class LookupCandidateFake final : public CandidateFake, public TaskInstallCandidateLookup {
public:
    Result<std::optional<TaskInstallCandidate>> lookup_candidate(
        const TaskResultInstallationRequest& request) override {
        lookup_requests.push_back(request);
        if (std::any_of(never_install_keys.begin(), never_install_keys.end(),
            [&](const auto& key) { return same_key(key, result_key(request.record)); }))
            return unexpected(err("cell.candidate_never_install"));
        if (lookup_error) return unexpected(*lookup_error);
        if (throw_lookup) throw std::runtime_error("lookup exception");
        if (force_absence) return std::optional<TaskInstallCandidate>{};
        auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto& item) {
            return same_key(result_key(item.record), result_key(request.record));
        });
        if (found == candidates.end()) return std::optional<TaskInstallCandidate>{};
        auto candidate = *found;
        candidate.record.claim.epoch = request.record.claim.epoch;
        return std::optional<TaskInstallCandidate>{std::move(candidate)};
    }
    std::vector<TaskResultInstallationRequest> lookup_requests;
    std::vector<TaskResultKey> never_install_keys;
    std::optional<Error> lookup_error;
    bool force_absence{};
    bool throw_lookup{};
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
    Result<std::optional<CommitBatch>> revalidate(const cell_svc::TaskKnownResult& known) override {
        ++calls;
        tasks.push_back(known.claim.task.id);
        if (throw_revalidate) throw std::runtime_error("revalidation exception");
        return batch;
    }
    std::uint32_t calls{};
    std::vector<TaskId> tasks;
    std::optional<CommitBatch> batch;
    bool throw_revalidate{};
};

CommitBatch fresh_for(const TaskClaim& claim) {
    auto batch = batch_for(claim);
    batch.guard.expected.head = Sequence{7};
    batch.now = UnixMillis{400};
    batch.result = {std::byte{0x55}, std::byte{0x66}};
    return batch;
}

TaskInstallCandidate candidate_for(const TaskResultRecord& record, const CommitBatch& batch,
                                   bool installed = false) {
    auto ref = install_candidate_ref(result_key(record), batch);
    REQUIRE(ref);
    return {record, *ref, batch, OwnerEpoch{1}, installed};
}

void require_same_batch(const CommitBatch& a, const CommitBatch& b) {
    const auto first = encode_commit_batch(a);
    const auto second = encode_commit_batch(b);
    REQUIRE(first);
    REQUIRE(second);
    REQUIRE(*first == *second);
}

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

TEST_CASE("candidate journal recovery creates and installs a fresh bounded proposal",
          "[cell_svc][task_runner][candidate][journal]") {
    const StreamKey stream{id<TenantId>(21), id<StreamId>(22)};
    const auto claim = claim_for(stream);
    LookupCandidateFake store;
    store.outstanding.push_back(record_for(claim));
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(claim);
    auto options = options_for(stream);
    options.candidate_required = true;
    options.max_retained_results_per_pump = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    const auto stats = runner->pump(UnixMillis{1});
    REQUIRE(stats.completed == 1);
    REQUIRE(stats.revalidated == 1);
    REQUIRE(revalidator.calls == 1);
    REQUIRE(store.lookup_requests.size() == 1);
    REQUIRE(store.lookup_requests.front().record.payload == record_for(claim).payload);
    REQUIRE(store.lookup_requests.front().identity.authentication ==
            batch_for(claim).identity.authentication);
    REQUIRE(store.lookup_requests.front().digest == batch_for(claim).digest);
    REQUIRE(store.candidate_batches.size() == 1);
    require_same_batch(store.candidate_batches.front(), *revalidator.batch);
    REQUIRE(store.install_requests.size() == 1);
    REQUIRE(store.confirm_requests.size() == 1);
    REQUIRE(store.outstanding.empty());
    REQUIRE(store.candidates.size() == 1); // confirmed rows remain lookup-visible
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
    REQUIRE(runner->locally_drained());
}

TEST_CASE("candidate journal lookup adopts saved and confirmed rows without revalidation",
          "[cell_svc][task_runner][candidate][lookup]") {
    const StreamKey stream{id<TenantId>(23), id<StreamId>(24)};
    const auto claim = claim_for(stream);
    const bool installed = GENERATE(false, true);
    LookupCandidateFake store;
    store.hide_candidates = true;
    const auto record = record_for(claim);
    store.outstanding.push_back(record);
    auto saved = fresh_for(claim);
    saved.guard.epoch = OwnerEpoch{7}; // preserved saved authority, never rewritten
    store.candidates.push_back(candidate_for(record, saved, installed));
    if (installed) store.confirmed_refs.push_back(store.candidates.front().candidate);
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    const auto stats = runner->pump(UnixMillis{1});
    REQUIRE(stats.completed == 1);
    REQUIRE(stats.revalidated == 0);
    REQUIRE(revalidator.calls == 0);
    REQUIRE(store.candidate_retains == 0);
    REQUIRE(store.install_requests.size() == (installed ? 0 : 1));
    REQUIRE(store.confirm_requests.size() == 1);
    REQUIRE(store.confirm_requests.front().candidate == store.candidates.front().candidate);
    require_same_batch(store.candidates.front().batch, saved);
    REQUIRE(executor.starts == 0);
    REQUIRE(store.direct_installs == 0);
}

TEST_CASE("candidate first fresh retain conflict authoritatively adopts the winner",
          "[cell_svc][task_runner][candidate][race]") {
    const StreamKey stream{id<TenantId>(25), id<StreamId>(26)};
    const auto claim = claim_for(stream);
    const auto record = record_for(claim);
    LookupCandidateFake store;
    store.hide_candidates = true;
    store.outstanding.push_back(record);
    auto winner = fresh_for(claim);
    winner.result_code = "concurrent-winner";
    store.race_winner = candidate_for(record, winner);
    const auto winner_ref = store.race_winner->candidate;
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(claim);
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    REQUIRE(runner->pump(UnixMillis{1}).completed == 1);
    REQUIRE(store.lookup_requests.size() == 2);
    REQUIRE(revalidator.calls == 1);
    REQUIRE(store.candidate_refs.size() == 1);
    REQUIRE(store.candidate_refs.front() != winner_ref); // retain returned proposal ref
    REQUIRE(store.install_requests.size() == 1);
    REQUIRE(store.install_requests.front().candidate == winner_ref);
    REQUIRE(store.confirm_requests.front().candidate == winner_ref);
    REQUIRE(executor.starts == 0);
    REQUIRE(store.direct_installs == 0);
}

TEST_CASE("candidate retain unknown fixes every fresh batch byte whether written or not",
          "[cell_svc][task_runner][candidate][unknown]") {
    const StreamKey stream{id<TenantId>(29), id<StreamId>(30)};
    const auto claim = claim_for(stream);
    LookupCandidateFake store;
    store.hide_candidates = true;
    store.retain_unknown_writes = GENERATE(false, true);
    store.outstanding.push_back(record_for(claim));
    store.candidate_retain_outcomes.push_back(unknown_boundary());
    store.candidate_retain_outcomes.push_back(unknown_boundary());
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(claim);
    const auto original_fresh = *revalidator.batch;
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    runner->pump(UnixMillis{1});
    revalidator.batch->result_code = "must-never-revalidate";
    store.force_absence = true; // even authoritative absence cannot release fixed ownership
    runner->pump(UnixMillis{2});
    REQUIRE(revalidator.calls == 1);
    REQUIRE(store.lookup_requests.size() == 1);
    REQUIRE(store.candidate_batches.size() == 2);
    for (const auto& batch : store.candidate_batches) require_same_batch(batch, original_fresh);
    REQUIRE(store.candidate_refs[0] == store.candidate_refs[1]);
    REQUIRE(store.install_requests.empty());
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    REQUIRE(handoff.known_results.front().requires_revalidation);
    REQUIRE(handoff.known_results.front().pending_install_confirmation);
    require_same_batch(*handoff.known_results.front().pending_install_confirmation, original_fresh);
    REQUIRE(handoff.known_results.front().journal_record->payload == record_for(claim).payload);
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
}

TEST_CASE("candidate install unknown keeps saved fresh bytes and exact retry ref",
          "[cell_svc][task_runner][candidate][unknown]") {
    const StreamKey stream{id<TenantId>(31), id<StreamId>(32)};
    const auto claim = claim_for(stream);
    LookupCandidateFake store;
    store.hide_candidates = true;
    store.outstanding.push_back(record_for(claim));
    store.install_outcomes.push_back(UnknownCommit{batch_for(claim).identity.key, err("test.unknown")});
    store.install_outcomes.push_back(UnknownCommit{batch_for(claim).identity.key, err("test.unknown")});
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(claim);
    const auto fresh = *revalidator.batch;
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    runner->pump(UnixMillis{1});
    store.force_absence = true;
    revalidator.batch->now = UnixMillis{900};
    runner->pump(UnixMillis{2});
    REQUIRE(revalidator.calls == 1);
    REQUIRE(store.lookup_requests.size() == 1);
    REQUIRE(store.candidate_batches.size() == 1);
    require_same_batch(store.candidate_batches.front(), fresh);
    REQUIRE(store.install_requests.size() == 2);
    REQUIRE(store.install_requests[0].candidate == store.install_requests[1].candidate);
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    REQUIRE(handoff.known_results.front().pending_install_confirmation);
    require_same_batch(*handoff.known_results.front().pending_install_confirmation, fresh);
    REQUIRE(store.confirm_requests.empty());
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
}

TEST_CASE("candidate exceptions fix fresh ownership and later conflict cannot adopt winner",
          "[cell_svc][task_runner][candidate][exception][handoff]") {
    const StreamKey stream{id<TenantId>(33), id<StreamId>(34)};
    const auto claim = claim_for(stream);
    const bool at_install = GENERATE(false, true);
    LookupCandidateFake store;
    store.hide_candidates = true;
    store.outstanding.push_back(record_for(claim));
    store.throw_retain = !at_install;
    store.throw_install = at_install;
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(claim);
    const auto fresh = *revalidator.batch;
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    REQUIRE_THROWS_AS(runner->pump(UnixMillis{1}), std::runtime_error);
    store.throw_retain = false;
    store.throw_install = false;
    auto winner = fresh;
    winner.result_code = "forbidden-replacement";
    store.candidates.clear();
    store.candidates.push_back(candidate_for(record_for(claim), winner));
    store.candidate_retain_outcomes.push_back(not_committed_boundary("cell.candidate_conflict"));
    store.install_outcomes.push_back(NotCommitted{err("cell.candidate_conflict")});
    runner->pump(UnixMillis{2});
    REQUIRE(store.lookup_requests.size() == 1);
    REQUIRE(revalidator.calls == 1);
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    REQUIRE(handoff.known_results.front().pending_install_confirmation);
    require_same_batch(*handoff.known_results.front().pending_install_confirmation, fresh);
    REQUIRE(handoff.known_results.front().journal_record->payload == record_for(claim).payload);
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
}

TEST_CASE("candidate revalidation rejects all changed identity fields digest and current guard",
          "[cell_svc][task_runner][candidate][scope]") {
    const StreamKey stream{id<TenantId>(35), id<StreamId>(36)};
    const auto claim = claim_for(stream);
    const auto field = GENERATE(0, 1, 2, 3, 4, 5, 6, 7);
    LookupCandidateFake store;
    store.outstanding.push_back(record_for(claim));
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(claim);
    auto& batch = *revalidator.batch;
    switch (field) {
    case 0: ++batch.identity.format; break;
    case 1: batch.identity.issuer_generation = Generation{9}; break;
    case 2: batch.identity.issued_at = UnixMillis{99}; break;
    case 3: batch.identity.admission_until = UnixMillis{9999}; break;
    case 4: batch.identity.authentication.bytes[0] ^= std::byte{1}; break;
    case 5: batch.digest.hash.bytes[0] ^= std::byte{1}; break;
    case 6: batch.guard.epoch = OwnerEpoch{9}; break;
    case 7: batch.guard.partition = PartitionId{(batch.guard.partition.value + 1) % virtual_partition_count}; break;
    }
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    REQUIRE(runner->pump(UnixMillis{1}).last_error.code == "cell.result_revalidation_scope");
    REQUIRE(store.candidate_retains == 0);
    REQUIRE(store.install_requests.empty());
    REQUIRE(store.outstanding.size() == 1);
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    REQUIRE_FALSE(handoff.known_results.front().pending_install_confirmation);
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
}

TEST_CASE("candidate journal recovery without lookup remains blocked for legacy fakes",
          "[cell_svc][task_runner][candidate][compatibility]") {
    const StreamKey stream{id<TenantId>(37), id<StreamId>(38)};
    const auto claim = claim_for(stream);
    CandidateFake store;
    store.outstanding.push_back(record_for(claim));
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(claim);
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    runner->pump(UnixMillis{1});
    REQUIRE(store.journal_scans == 0);
    REQUIRE(revalidator.calls == 0);
    REQUIRE(store.candidate_retains == 0);
    REQUIRE(store.install_requests.empty());
    REQUIRE(store.outstanding.size() == 1);
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
}

TEST_CASE("candidate fixed unknown proposal rejects later conflict and scan replacement",
          "[cell_svc][task_runner][candidate][conflict][unknown]") {
    const StreamKey stream{id<TenantId>(39), id<StreamId>(40)};
    const auto claim = claim_for(stream);
    LookupCandidateFake store;
    store.outstanding.push_back(record_for(claim));
    store.candidate_retain_outcomes.push_back(unknown_boundary());
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(claim);
    const auto fresh = *revalidator.batch;
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);
    runner->pump(UnixMillis{1});

    auto winner = fresh;
    winner.result_code = "late-winner";
    store.candidates.push_back(candidate_for(record_for(claim), winner));
    runner->pump(UnixMillis{2});
    REQUIRE(store.lookup_requests.size() == 1);
    REQUIRE(revalidator.calls == 1);
    REQUIRE(store.install_requests.empty());
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    require_same_batch(*handoff.known_results.front().pending_install_confirmation, fresh);
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
}

TEST_CASE("candidate journal lookup validates saved reference original evidence and identity",
          "[cell_svc][task_runner][candidate][lookup][scope]") {
    const StreamKey stream{id<TenantId>(41), id<StreamId>(42)};
    const auto claim = claim_for(stream);
    const auto corruption = GENERATE(0, 1, 2);
    LookupCandidateFake store;
    store.hide_candidates = true;
    const auto record = record_for(claim);
    store.outstanding.push_back(record);
    auto saved = fresh_for(claim);
    if (corruption == 2) saved.identity.authentication.bytes[0] ^= std::byte{1};
    store.candidates.push_back(candidate_for(record, saved));
    if (corruption == 0) store.candidates.front().candidate.batch_digest.bytes[0] ^= std::byte{1};
    if (corruption == 1) {
        auto altered = known_for(claim);
        altered.intent.effect_key = "different-original-evidence";
        auto payload = cell_svc::encode_task_known_result(altered);
        REQUIRE(payload);
        store.candidates.front().record.payload = std::move(*payload);
        store.candidates.front().record.payload_digest = sha256(store.candidates.front().record.payload);
    }
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    REQUIRE(runner->pump(UnixMillis{1}).errors == 1);
    REQUIRE(revalidator.calls == 0);
    REQUIRE(store.candidate_retains == 0);
    REQUIRE(store.install_requests.empty());
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    REQUIRE(handoff.known_results.front().journal_record->payload == record.payload);
    REQUIRE_FALSE(handoff.known_results.front().pending_install_confirmation);
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
}

TEST_CASE("candidate journal recovery bounds ownership before callbacks and writes",
          "[cell_svc][task_runner][candidate][bounds]") {
    const StreamKey stream{id<TenantId>(43), id<StreamId>(44)};
    auto first = claim_for(stream);
    auto second = first;
    second.task.id = id<TaskId>(99);
    LookupCandidateFake store;
    store.outstanding.push_back(record_for(first));
    store.outstanding.push_back(record_for(second));
    store.candidate_retain_outcomes.push_back(unknown_boundary());
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(first);
    auto options = options_for(stream);
    options.candidate_required = true;
    options.max_in_flight = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    REQUIRE(runner->pump(UnixMillis{1}).overload == 1);
    REQUIRE(revalidator.calls == 1);
    REQUIRE(store.lookup_requests.size() == 1);
    REQUIRE(store.candidate_retains == 1);
    REQUIRE(runner->in_flight() == 1);
    REQUIRE(store.outstanding.size() == 2);
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    require_same_batch(*handoff.known_results.front().pending_install_confirmation,
                       *revalidator.batch);
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
}

TEST_CASE("candidate lookup errors preserve evidence and never become absence",
          "[cell_svc][task_runner][candidate][lookup][error]") {
    const StreamKey stream{id<TenantId>(27), id<StreamId>(28)};
    const auto claim = claim_for(stream);
    LookupCandidateFake store;
    store.outstanding.push_back(record_for(claim));
    store.lookup_error = err("test.lookup_io");
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(claim);
    auto options = options_for(stream);
    options.candidate_required = true;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    REQUIRE(runner->pump(UnixMillis{1}).last_error.code == "test.lookup_io");
    REQUIRE(runner->pump(UnixMillis{2}).last_error.code == "test.lookup_io");
    REQUIRE(revalidator.calls == 0);
    REQUIRE(store.candidate_retains == 0);
    REQUIRE(store.install_requests.empty());
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.size() == 1);
    REQUIRE(handoff.known_results.front().journal_confirmed);
    REQUIRE(handoff.known_results.front().journal_record->payload == record_for(claim).payload);
    REQUIRE_FALSE(handoff.known_results.front().pending_install_confirmation);
    REQUIRE(executor.starts == 0);
    REQUIRE(store.direct_installs == 0);
}

TEST_CASE("unowned never-install journal leaves the only slot for the next result",
          "[cell_svc][task_runner][candidate][liveness]") {
    const StreamKey stream{id<TenantId>(45), id<StreamId>(46)};
    const auto first = claim_for(stream);
    auto second = first;
    second.task.id = id<TaskId>(99);
    const auto page_limit = GENERATE(1u, 2u);
    LookupCandidateFake store;
    const auto prevented = record_for(first);
    store.outstanding = {prevented, record_for(second)};
    store.never_install_keys.push_back(result_key(prevented));
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(second);
    auto options = options_for(stream);
    options.candidate_required = true;
    options.max_in_flight = 1;
    options.max_retained_results_per_pump = page_limit;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    const auto first_stats = runner->pump(UnixMillis{1});
    REQUIRE(first_stats.errors == 1);
    REQUIRE(first_stats.last_error.code == "cell.candidate_never_install");
    REQUIRE(first_stats.overload == 0);
    REQUIRE(first_stats.retained_scanned == page_limit);
    REQUIRE(first_stats.completed == (page_limit == 2 ? 1u : 0u));
    REQUIRE(runner->in_flight() == 0);
    if (page_limit == 1) {
        REQUIRE(revalidator.calls == 0);
        REQUIRE(store.install_requests.empty());
        const auto second_stats = runner->pump(UnixMillis{2});
        REQUIRE(second_stats.completed == 1);
        REQUIRE(second_stats.errors == 0);
    }
    REQUIRE(revalidator.tasks == std::vector<TaskId>{second.task.id});
    REQUIRE(store.lookup_requests.size() == 2);
    REQUIRE(store.candidate_records.size() == 1);
    REQUIRE(store.candidate_records.front().claim.task == second.task.id);
    REQUIRE(store.install_requests.size() == 1);
    REQUIRE(store.install_requests.front().record.claim.task == second.task.id);
    REQUIRE(store.confirm_requests.size() == 1);
    REQUIRE(store.outstanding.size() == 1);
    REQUIRE(store.outstanding.front().payload == prevented.payload);
    REQUIRE(store.outstanding.front().payload_digest == prevented.payload_digest);
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
    REQUIRE(runner->locally_drained());
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.known_results.empty());
    REQUIRE(handoff.unresolved_claims.empty());
}

TEST_CASE("never-install does not evict an existing active or its exact pending batch",
          "[cell_svc][task_runner][candidate][liveness][handoff]") {
    const StreamKey stream{id<TenantId>(47), id<StreamId>(48)};
    const auto first = claim_for(stream);
    auto second = first;
    second.task.id = id<TaskId>(99);
    const auto owned_state = GENERATE(0, 1, 2); // running, journal only, fixed proposal
    LookupCandidateFake store;
    store.hide_candidates = true;
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    const auto fresh = fresh_for(first);
    if (owned_state == 0) {
        store.due.push_back(first);
    } else {
        store.outstanding.push_back(record_for(first));
        if (owned_state == 2) {
            revalidator.batch = fresh;
            store.candidate_retain_outcomes.push_back(unknown_boundary());
            store.candidate_retain_outcomes.push_back(unknown_boundary());
        }
    }
    auto options = options_for(stream);
    options.candidate_required = true;
    options.max_in_flight = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);
    runner->pump(UnixMillis{1});
    REQUIRE(runner->in_flight() == 1);
    if (owned_state == 0) {
        executor.completions.clear(); // still running, with no local pending result
        store.outstanding.push_back(record_for(first));
    }
    store.outstanding.push_back(record_for(second));
    store.never_install_keys.push_back(result_key(record_for(first)));
    const auto lookups_before = store.lookup_requests.size();
    const auto callbacks_before = revalidator.calls;

    const auto stats = runner->pump(UnixMillis{2});
    REQUIRE(stats.overload == 1);
    REQUIRE(store.lookup_requests.size() == lookups_before + (owned_state == 2 ? 0 : 1));
    REQUIRE(revalidator.calls == callbacks_before);
    REQUIRE(runner->in_flight() == 1);
    REQUIRE(store.outstanding.size() == 2);
    REQUIRE(store.install_requests.empty());
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == (owned_state == 0 ? 1u : 0u));
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.unresolved_claims.size() == 1);
    REQUIRE(handoff.unresolved_claims.front().task == first.task.id);
    REQUIRE(handoff.known_results.size() == 1);
    const auto& known = handoff.known_results.front();
    REQUIRE(known.journal_confirmed);
    REQUIRE(known.journal_record->payload == record_for(first).payload);
    REQUIRE(known.pending_install_confirmation.has_value() == (owned_state == 2));
    if (owned_state == 2) {
        require_same_batch(*known.pending_install_confirmation, fresh);
        REQUIRE(store.candidate_batches.size() == 2);
        for (const auto& batch : store.candidate_batches) require_same_batch(batch, fresh);
    }
}

TEST_CASE("other lookup errors and exceptions still take bounded journal ownership",
          "[cell_svc][task_runner][candidate][liveness][error]") {
    const StreamKey stream{id<TenantId>(49), id<StreamId>(50)};
    const auto first = claim_for(stream);
    auto second = first;
    second.task.id = id<TaskId>(99);
    const auto failure = GENERATE(0, 1, 2, 3);
    const char* code = failure == 0 ? "cell.timeout" :
                       failure == 1 ? "cell.stale_owner" : "cell.stale_generation";
    LookupCandidateFake store;
    store.outstanding = {record_for(first), record_for(second)};
    if (failure == 3) store.throw_lookup = true;
    else store.lookup_error = err(code);
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(first);
    auto options = options_for(stream);
    options.candidate_required = true;
    options.max_in_flight = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    if (failure == 3) {
        REQUIRE_THROWS_AS(runner->pump(UnixMillis{1}), std::runtime_error);
    } else {
        const auto stats = runner->pump(UnixMillis{1});
        REQUIRE(stats.errors == 1);
        REQUIRE(stats.last_error.code == code);
        REQUIRE(stats.overload == (failure == 1 ? 0u : 1u));
    }
    REQUIRE(runner->in_flight() == 1);
    REQUIRE(store.lookup_requests.size() == 1);
    REQUIRE(revalidator.calls == 0);
    REQUIRE(store.candidate_retains == 0);
    REQUIRE(store.install_requests.empty());
    REQUIRE(store.outstanding.size() == 2);
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
    const auto handoff = runner->take_handoff();
    REQUIRE(handoff.unresolved_claims.size() == 1);
    REQUIRE(handoff.unresolved_claims.front().task == first.task.id);
    REQUIRE(handoff.known_results.size() == 1);
    REQUIRE(handoff.known_results.front().journal_confirmed);
    REQUIRE(handoff.known_results.front().journal_record->payload == record_for(first).payload);
    REQUIRE_FALSE(handoff.known_results.front().pending_install_confirmation);
}

TEST_CASE("never-install journal cursor wraps to new work with bounded partition pages",
          "[cell_svc][task_runner][candidate][liveness][cursor]") {
    const StreamKey stream{id<TenantId>(51), id<StreamId>(52)};
    const StreamKey other_stream{id<TenantId>(53), id<StreamId>(54)};
    REQUIRE(partition_for(stream) != partition_for(other_stream));
    const auto first = claim_for(stream);
    auto second = first;
    second.task.id = id<TaskId>(99);
    auto later = first;
    later.task.id = id<TaskId>(50); // inserted behind the cursor after the first sweep
    LookupCandidateFake store;
    const auto prevented = record_for(first);
    const auto foreign = record_for(claim_for(other_stream));
    store.outstanding = {record_for(second), foreign, prevented}; // deliberately unsorted
    store.never_install_keys.push_back(result_key(prevented));
    RunnerExecutor executor;
    CountingRevalidator revalidator;
    revalidator.batch = fresh_for(second);
    auto options = options_for(stream);
    options.candidate_required = true;
    options.max_in_flight = 1;
    options.max_retained_results_per_pump = 1;
    auto runner = cell_svc::TaskRunner::open(options, store, executor, &store, &revalidator);
    REQUIRE(runner);

    REQUIRE(runner->pump(UnixMillis{1}).retained_scanned == 1);
    REQUIRE(runner->in_flight() == 0);
    REQUIRE(runner->pump(UnixMillis{2}).completed == 1);
    REQUIRE(runner->pump(UnixMillis{3}).retained_scanned == 0); // empty page wraps
    store.outstanding.push_back(record_for(later));
    revalidator.batch = fresh_for(later);
    REQUIRE(runner->pump(UnixMillis{4}).last_error.code == "cell.candidate_never_install");
    REQUIRE(runner->pump(UnixMillis{5}).completed == 1);
    REQUIRE(store.journal_scans == 5);
    REQUIRE(store.journal_limits == std::vector<std::uint32_t>{1, 1, 1, 1, 1});
    REQUIRE(store.journal_cursors.size() == 5);
    REQUIRE_FALSE(store.journal_cursors[0]);
    REQUIRE(store.journal_cursors[1]);
    REQUIRE(same_key(*store.journal_cursors[1], result_key(prevented)));
    REQUIRE(store.journal_cursors[2]);
    REQUIRE(same_key(*store.journal_cursors[2], result_key(record_for(second))));
    REQUIRE_FALSE(store.journal_cursors[3]);
    REQUIRE(store.journal_cursors[4]);
    REQUIRE(same_key(*store.journal_cursors[4], result_key(prevented)));
    REQUIRE(store.lookup_requests.size() == 4);
    for (const auto& request : store.lookup_requests)
        REQUIRE(request.record.claim.stream == stream);
    REQUIRE(revalidator.tasks == std::vector<TaskId>{second.task.id, later.task.id});
    REQUIRE(store.install_requests.size() == 2);
    REQUIRE(store.install_requests[0].record.claim.task == second.task.id);
    REQUIRE(store.install_requests[1].record.claim.task == later.task.id);
    REQUIRE(store.confirm_requests.size() == 2);
    REQUIRE(store.outstanding.size() == 2);
    REQUIRE(std::any_of(store.outstanding.begin(), store.outstanding.end(), [&](const auto& row) {
        return same_key(result_key(row), result_key(prevented)) && row.payload == prevented.payload;
    }));
    REQUIRE(std::any_of(store.outstanding.begin(), store.outstanding.end(), [&](const auto& row) {
        return same_key(result_key(row), result_key(foreign)) && row.payload == foreign.payload;
    }));
    REQUIRE(store.direct_installs == 0);
    REQUIRE(executor.starts == 0);
    REQUIRE(runner->locally_drained());
}
