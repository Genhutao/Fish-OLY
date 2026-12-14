#include <oly/cell_svc/task_handoff_reconciler.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/cell/commit_batch_codec.hpp>
#include <oly/core/hash.hpp>

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <stdexcept>
#include <utility>

using namespace oly;
using namespace oly::cell;
using namespace oly::cell_svc;

namespace {
template <class Id> Id id(unsigned n) {
    Ulid::Bytes bytes{};
    bytes[14] = static_cast<std::byte>((n >> 8) & 255u);
    bytes[15] = static_cast<std::byte>(n & 255u);
    return Id::from_bytes(bytes);
}
ContentId hash(unsigned n) {
    ContentId value;
    value.bytes[31] = static_cast<std::byte>(n);
    return value;
}
TaskKnownResult known() {
    TaskKnownResult value;
    auto& task = value.claim.task;
    task.id = id<TaskId>(1);
    task.stream = {id<TenantId>(2), id<StreamId>(3)};
    task.origin = id<CommandId>(4);
    task.state = TaskState::dispatching;
    task.generation = Generation{5};
    task.attempt = Attempt{6};
    task.ready_at = UnixMillis{100};
    task.execution_deadline = UnixMillis{900};
    task.ticket = id<TicketId>(7);
    task.input = {std::byte{0}, std::byte{255}};
    value.claim.generation = task.generation;
    value.claim.claim_until = UnixMillis{800};
    value.claim.evidence = {Durability::approved_replica_flush, "db", Generation{8}, "0/12"};
    value.intent = {{task.id, task.stream, OwnerEpoch{11}, task.generation, task.attempt},
                    "supplier", "effect", true};
    auto& completion = value.completion;
    completion.kind = TaskCompletion::Kind::delivered;
    completion.task = task.id;
    completion.stream = task.stream;
    completion.generation = task.generation;
    completion.reason = {"original-reason", std::string("x\0y", 3)};
    auto& batch = completion.result;
    batch.identity.key = {task.stream, id<PrincipalId>(9), "task.complete", task.origin};
    batch.identity.issuer_generation = Generation{12};
    batch.identity.issued_at = UnixMillis{101};
    batch.identity.admission_until = UnixMillis{200};
    batch.identity.authentication = hash(13);
    batch.digest.hash = hash(14);
    batch.guard.partition = partition_for(task.stream);
    batch.guard.epoch = value.intent.claim.epoch;
    batch.guard.expected = {Sequence{15}, Revision{16}, Revision{17}, Revision{18}};
    batch.guard.required_permissions = 19;
    batch.now = UnixMillis{300};
    batch.retain_until = UnixMillis{400};
    batch.result_code = "original";
    batch.result = {std::byte{20}};
    batch.current_state = {std::byte{21}};
    batch.facts = {{id<EventId>(22), 1, "fact", {std::byte{23}}, id<EventId>(24)}};
    batch.acl = {{id<PrincipalId>(25), 26}};
    auto child = task;
    child.id = id<TaskId>(27);
    child.state = TaskState::ready;
    child.generation = Generation{1};
    child.attempt = Attempt{0};
    batch.tasks = {child};
    batch.outbox = {{id<OutboxId>(28), task.stream, task.origin, OutboxState::pending,
                     task.id, Generation{1}, "effect", {std::byte{29}}}};
    batch.reservations = {{id<TicketId>(30), id<PrincipalId>(31), "unit", 32}};
    batch.settlements = {{id<TicketId>(33), ReservationState::settled, 34}};
    return value;
}
void add_journal(TaskKnownResult& value) {
    auto bytes = encode_task_known_result(value);
    REQUIRE(bytes);
    value.journal_record = TaskResultRecord{value.intent.claim, task_result_codec_version,
                                           *bytes, sha256(*bytes)};
    value.journal_record->claim.epoch = OwnerEpoch{22};
    value.journal_confirmed = true;
}
void add_pending(TaskKnownResult& value) {
    value.pending_install_confirmation = value.completion.result;
    auto& pending = *value.pending_install_confirmation;
    pending.guard.epoch = OwnerEpoch{33};
    pending.guard.expected.head = Sequence{99};
    pending.now = UnixMillis{700};
    pending.retain_until = UnixMillis{800};
    pending.result_code = "fresh";
    pending.result = {std::byte{42}};
    pending.current_state = {std::byte{43}};
    pending.facts[0].payload = {std::byte{44}};
    value.requires_revalidation = true;
}
void add_successor(TaskKnownResult& value) {
    add_journal(value);
    add_pending(value);
    const auto& claim = value.journal_record->claim;
    const auto successor = install_candidate_ref(
        TaskResultKey{claim.stream, claim.task, claim.generation, claim.attempt},
        *value.pending_install_confirmation);
    REQUIRE(successor);
    value.successor_binding = TaskInstallSuccessorBinding{
        {id<CommandId>(901), hash(90)}, *successor};
}
TaskHandoffSnapshot snapshot() {
    TaskHandoffSnapshot value;
    value.store_namespace = hash(61);
    value.handoff_id = id<CommandId>(62);
    value.partition = partition_for({id<TenantId>(2), id<StreamId>(3)});
    value.source_epoch = OwnerEpoch{77};
    value.handoff.known_results.push_back(known());
    return value;
}
TaskHandoffReconcileOptions options(const TaskHandoffSnapshot& value) {
    return {value.store_namespace, value.partition, OwnerEpoch{88}, 0, 1};
}
class Journal final : public TaskResultJournal {
public:
    TaskBoundaryOutcome retain_result(const TaskResultRecord& record) override {
        ++calls;
        last = record;
        if (throws) throw std::runtime_error("SECRET adapter exception");
        TaskBoundaryOutcome outcome;
        outcome.observation = observation;
        outcome.error = err("SECRET adapter code", "SECRET adapter message");
        return outcome;
    }
    Result<TaskResultPage> scan_retained_results(PartitionId, OwnerEpoch, std::uint32_t,
                                                const std::optional<TaskResultKey>&) override {
        FAIL("Reconciler must not scan journal");
        return unexpected(err("unexpected_scan"));
    }
    unsigned calls{};
    bool throws{};
    TaskBoundaryObservation observation{TaskBoundaryObservation::confirmed};
    std::optional<TaskResultRecord> last;
};
class Reader final : public TaskResultInstallationReader {
public:
    Result<TaskResultInstallation> confirm_result_installation(
        const TaskResultInstallationRequest& request) override {
        ++calls;
        last = request;
        if (throws) throw std::runtime_error("SECRET adapter exception");
        if (fails) return unexpected(err("SECRET adapter code", "SECRET adapter message"));
        TaskResultInstallation outcome;
        outcome.observation = observation;
        outcome.reason = err("SECRET adapter code", "SECRET adapter message");
        if (observation == TaskResultInstallationObservation::confirmed && !missing_proof) {
            Receipt receipt;
            receipt.identity = request.identity;
            receipt.digest = request.digest;
            receipt.state = CommandState::committed;
            receipt.result_code = "recorded-fresh-result";
            receipt.result = {std::byte{50}};
            if (bad_identity) receipt.identity.authentication = hash(99);
            outcome.receipt = std::move(receipt);
            outcome.evidence = CommitEvidence{Durability::local_flush, "recorded-db", Generation{88}, "0/CAFE"};
        }
        return outcome;
    }
    unsigned calls{};
    bool throws{}, fails{}, missing_proof{}, bad_identity{};
    TaskResultInstallationObservation observation{TaskResultInstallationObservation::confirmed};
    std::optional<TaskResultInstallationRequest> last;
};
class SuccessorReader final : public TaskInstallSuccessorInstallationReader {
public:
    Result<TaskResultInstallation> confirm_successor_installation(
        const TaskInstallSuccessorRequest& request) override {
        ++calls;
        last = request;
        if (throws) throw std::runtime_error("SECRET successor exception");
        if (fails) return unexpected(err("SECRET successor code", "SECRET successor message"));
        auto result = outcome;
        result.reason = err("SECRET successor code", "SECRET successor message");
        return result;
    }
    void confirm(const CommitBatch& pending) {
        outcome.observation = TaskResultInstallationObservation::confirmed;
        Receipt receipt;
        receipt.identity = pending.identity;
        receipt.digest = pending.digest;
        receipt.state = pending.terminal_state;
        receipt.result_code = pending.result_code;
        receipt.result = pending.result;
        outcome.receipt = std::move(receipt);
        outcome.evidence = CommitEvidence{Durability::local_flush, "successor-db", Generation{88}, "0/BEEF"};
    }
    unsigned calls{};
    bool throws{}, fails{};
    TaskResultInstallation outcome;
    std::optional<TaskInstallSuccessorRequest> last;
};
class RootReader final : public TaskInstallCandidateResolutionReader {
public:
    Result<TaskInstallCandidateResolution> resolve_candidate(
        const TaskResultInstallationRequest& request, const InstallCandidateRef& candidate) override {
        ++calls;
        last = request;
        requested = candidate;
        if (throws) throw std::runtime_error("SECRET resolution exception");
        if (fails) return unexpected(err("SECRET resolution code", "SECRET resolution message"));
        return outcome;
    }
    void installed(const TaskKnownResult& value) {
        const auto& pending = *value.pending_install_confirmation;
        const auto& claim = value.intent.claim;
        const auto root = install_candidate_ref(
            {claim.stream, claim.task, claim.generation, claim.attempt}, pending);
        REQUIRE(root);
        outcome.kind = TaskInstallCandidateResolutionKind::root_installed;
        outcome.candidate = *root;
        auto& proof = outcome.installation.emplace();
        proof.observation = TaskResultInstallationObservation::confirmed;
        proof.evidence = CommitEvidence{Durability::local_flush, "root-db", Generation{88}, "0/BEAD"};
        proof.reason = err("SECRET reason", "SECRET message");
        auto& receipt = proof.receipt.emplace();
        receipt.identity = pending.identity;
        receipt.digest = pending.digest;
        receipt.state = pending.terminal_state;
        receipt.accepted_at = UnixMillis{150};
        receipt.terminal_at = UnixMillis{710};
        receipt.retain_until = pending.retain_until;
        receipt.result_version = StreamVersion{Sequence{100}, Revision{17}, Revision{17}, Revision{19}};
        receipt.result_code = pending.result_code;
        receipt.result = pending.result;
    }
    unsigned calls{};
    bool throws{}, fails{};
    TaskInstallCandidateResolution outcome;
    std::optional<TaskResultInstallationRequest> last;
    InstallCandidateRef requested;
};
void same_record(const TaskResultRecord& actual, const TaskResultRecord& expected, OwnerEpoch epoch) {
    CHECK(actual.claim.task == expected.claim.task);
    CHECK(actual.claim.stream == expected.claim.stream);
    CHECK(actual.claim.generation == expected.claim.generation);
    CHECK(actual.claim.attempt == expected.claim.attempt);
    CHECK(actual.claim.epoch == epoch);
    CHECK(actual.codec_version == expected.codec_version);
    CHECK(actual.payload == expected.payload);
    CHECK(actual.payload_digest == expected.payload_digest);
}
void not_ack(const TaskHandoffReconcileReport& report) {
    CHECK_FALSE(report.is_acknowledgment);
    CHECK_FALSE(report.permits_retirement);
}
} // namespace

TEST_CASE("Handoff checkpoint confirms exact pending identity with current reader authority",
          "[cell_svc][task_handoff_reconciler]") {
    auto value = snapshot();
    auto& result = value.handoff.known_results[0];
    SECTION("saved original journal") { add_journal(result); }
    SECTION("absent journal reconstructed from canonical original") {}
    add_pending(result);
    const auto before = encode_task_handoff_snapshot(value);
    REQUIRE(before);
    const auto canonical = encode_task_known_result(result);
    REQUIRE(canonical);
    Journal journal;
    Reader reader;
    const auto config = options(value);
    const auto report = reconcile_task_handoff(value, config, journal, reader);
    REQUIRE(report);
    REQUIRE(report->entries.size() == 1);
    CHECK(report->entries[0].index == 0);
    CHECK(report->entries[0].status == TaskHandoffEntryStatus::installed_confirmed);
    REQUIRE(report->entries[0].installation);
    REQUIRE(report->entries[0].installation->receipt);
    CHECK(report->entries[0].installation->receipt->result_code == "recorded-fresh-result");
    CHECK(report->entries[0].installation->receipt->result != result.completion.result.result);
    CHECK(report->entries[0].installation->reason.code.empty());
    CHECK(report->entries[0].error.code.empty());
    CHECK(journal.calls == 0);
    CHECK(reader.calls == 1);
    REQUIRE(reader.last);
    const auto& pending = *result.pending_install_confirmation;
    CHECK(validate_retry(*report->entries[0].installation->receipt, pending.identity, pending.digest));
    CHECK(reader.last->identity.authentication == pending.identity.authentication);
    CHECK(reader.last->identity.issued_at == pending.identity.issued_at);
    CHECK(reader.last->identity.admission_until == pending.identity.admission_until);
    CHECK(reader.last->digest == pending.digest);
    CHECK(reader.last->record.payload == *canonical);
    CHECK(reader.last->record.payload_digest == sha256(*canonical));
    CHECK(reader.last->record.claim.epoch == config.current_epoch);
    CHECK(report->next_cursor == 1);
    CHECK(report->end_of_known_results);
    not_ack(*report);
    const auto after = encode_task_handoff_snapshot(value);
    REQUIRE(after);
    CHECK(*after == *before);
}

TEST_CASE("Pending ambiguity never falls through to retention or modifies saved evidence",
          "[cell_svc][task_handoff_reconciler]") {
    auto value = snapshot();
    add_journal(value.handoff.known_results[0]);
    add_pending(value.handoff.known_results[0]);
    const auto before = encode_task_handoff_snapshot(value);
    REQUIRE(before);
    Journal journal;
    Reader reader;
    auto expected = TaskHandoffEntryStatus::error;
    const char* code = "cell_svc.task_handoff_confirmation_failed";
    SECTION("unresolved") {
        reader.observation = TaskResultInstallationObservation::unresolved;
        expected = TaskHandoffEntryStatus::unresolved;
        code = "cell_svc.task_handoff_installation_unresolved";
    }
    SECTION("Result error") { reader.fails = true; }
    SECTION("throw") { reader.throws = true; code = "cell_svc.task_handoff_reconcile_exception"; }
    SECTION("confirmed missing proof") { reader.missing_proof = true; code = "cell_svc.task_handoff_invalid_confirmation"; }
    SECTION("confirmed mismatched identity") { reader.bad_identity = true; code = "cell_svc.task_handoff_invalid_confirmation"; }
    const auto report = reconcile_task_handoff(value, options(value), journal, reader);
    REQUIRE(report);
    REQUIRE(report->entries.size() == 1);
    CHECK(report->entries[0].status == expected);
    CHECK(report->entries[0].error.code == code);
    CHECK(report->entries[0].error.message.empty());
    CHECK_FALSE(report->entries[0].installation);
    CHECK(reader.calls == 1);
    CHECK(journal.calls == 0);
    not_ack(*report);
    const auto after = encode_task_handoff_snapshot(value);
    REQUIRE(after);
    CHECK(*after == *before);
}

TEST_CASE("Original evidence is retained under current epoch even when runtime flag says confirmed",
          "[cell_svc][task_handoff_reconciler]") {
    auto value = snapshot();
    auto& result = value.handoff.known_results[0];
    SECTION("cached canonical journal") { add_journal(result); }
    SECTION("reconstruct canonical original") { result.journal_confirmed = true; }
    const auto before = encode_task_handoff_snapshot(value);
    REQUIRE(before);
    const auto original = encode_task_known_result(result);
    REQUIRE(original);
    Journal journal;
    Reader reader;
    const auto config = options(value);
    const auto report = reconcile_task_handoff(value, config, journal, reader);
    REQUIRE(report);
    REQUIRE(report->entries.size() == 1);
    CHECK(report->entries[0].status == TaskHandoffEntryStatus::original_evidence_retained);
    CHECK_FALSE(report->entries[0].installation);
    CHECK(journal.calls == 1);
    CHECK(reader.calls == 0);
    REQUIRE(journal.last);
    const TaskResultRecord expected{result.intent.claim, task_result_codec_version, *original, sha256(*original)};
    same_record(*journal.last, expected, config.current_epoch);
    not_ack(*report);
    const auto after = encode_task_handoff_snapshot(value);
    REQUIRE(after);
    CHECK(*after == *before);
}

TEST_CASE("Unconfirmed original retention preserves ownership and exposes only stable errors",
          "[cell_svc][task_handoff_reconciler]") {
    auto value = snapshot();
    add_journal(value.handoff.known_results[0]);
    const auto before = encode_task_handoff_snapshot(value);
    REQUIRE(before);
    Journal journal;
    Reader reader;
    auto status = TaskHandoffEntryStatus::error;
    const char* code = "cell_svc.task_handoff_retention_failed";
    SECTION("unknown") {
        journal.observation = TaskBoundaryObservation::unknown;
        status = TaskHandoffEntryStatus::unresolved;
        code = "cell_svc.task_handoff_retention_unresolved";
    }
    SECTION("not committed") { journal.observation = TaskBoundaryObservation::not_committed; }
    SECTION("exception") { journal.throws = true; code = "cell_svc.task_handoff_reconcile_exception"; }
    const auto report = reconcile_task_handoff(value, options(value), journal, reader);
    REQUIRE(report);
    REQUIRE(report->entries.size() == 1);
    CHECK(report->entries[0].status == status);
    CHECK(report->entries[0].error.code == code);
    CHECK(report->entries[0].error.message.empty());
    CHECK(journal.calls == 1);
    CHECK(reader.calls == 0);
    not_ack(*report);
    const auto after = encode_task_handoff_snapshot(value);
    REQUIRE(after);
    CHECK(*after == *before);
}

TEST_CASE("Malformed result full identity journal and original shape fail before effects",
          "[cell_svc][task_handoff_reconciler]") {
    auto value = snapshot();
    auto& result = value.handoff.known_results[0];
    add_journal(result);
    add_pending(result);
    SECTION("pending authentication") { result.pending_install_confirmation->identity.authentication = hash(99); }
    SECTION("pending issuer") { ++result.pending_install_confirmation->identity.issuer_generation.value; }
    SECTION("pending issued time") { ++result.pending_install_confirmation->identity.issued_at.value; }
    SECTION("pending admission window") { ++result.pending_install_confirmation->identity.admission_until.value; }
    SECTION("pending command") { result.pending_install_confirmation->identity.key.command = id<CommandId>(99); }
    SECTION("pending digest") { result.pending_install_confirmation->digest.hash = hash(99); }
    SECTION("pending invalid business batch") { result.pending_install_confirmation->retain_until = UnixMillis{1}; }
    SECTION("journal digest") { result.journal_record->payload_digest = hash(99); }
    SECTION("self consistent but noncanonical journal") {
        auto other = result;
        other.completion.result.result = {std::byte{99}};
        auto bytes = encode_task_known_result(other);
        REQUIRE(bytes);
        result.journal_record->payload = *bytes;
        result.journal_record->payload_digest = sha256(*bytes);
    }
    SECTION("journal scope") { ++result.journal_record->claim.attempt.value; }
    SECTION("original completion scope") { result.completion.task = id<TaskId>(99); }
    SECTION("original batch structure") { result.completion.result.identity.authentication = {}; }
    SECTION("snapshot entry partition") {
        result.completion.result.guard.partition.value = (value.partition.value + 1) % virtual_partition_count;
    }
    Journal journal;
    Reader reader;
    const auto report = reconcile_task_handoff(value, options(value), journal, reader);
    REQUIRE(report);
    REQUIRE(report->entries.size() == 1);
    CHECK(report->entries[0].status == TaskHandoffEntryStatus::error);
    CHECK(report->entries[0].error.code == "cell_svc.task_handoff_invalid_record");
    CHECK(report->next_cursor == 1);
    CHECK(journal.calls == 0);
    CHECK(reader.calls == 0);
    REQUIRE(result.pending_install_confirmation);
    REQUIRE(result.journal_record);
    not_ack(*report);
}

TEST_CASE("Configuration and snapshot header shape errors have no storage effects",
          "[cell_svc][task_handoff_reconciler]") {
    auto value = snapshot();
    auto config = options(value);
    SECTION("zero limit") { config.max_entries = 0; }
    SECTION("over limit") { config.max_entries = 65; }
    SECTION("cursor out of bounds") { config.cursor = 2; }
    SECTION("invalid current epoch") { config.current_epoch = OwnerEpoch{0}; }
    SECTION("nil expected namespace") { config.expected_namespace = {}; }
    SECTION("wrong namespace") { config.expected_namespace = hash(99); }
    SECTION("wrong partition") { config.expected_partition.value = (value.partition.value + 1) % virtual_partition_count; }
    SECTION("invalid expected partition") { config.expected_partition.value = virtual_partition_count; }
    SECTION("nil handoff ID") { value.handoff_id = {}; }
    SECTION("invalid source epoch") { value.source_epoch = OwnerEpoch{0}; }
    SECTION("too many known") { value.handoff.known_results.resize(65); }
    SECTION("too many refs") { value.handoff.unresolved_claims.resize(193); }
    SECTION("oversize collection error") { value.handoff.collection_error.message.resize(1025); }
    SECTION("malformed unresolved reference") { value.handoff.unresolved_claims.emplace_back(); }
    Journal journal;
    Reader reader;
    const auto report = reconcile_task_handoff(value, config, journal, reader);
    CHECK_FALSE(report);
    CHECK(journal.calls == 0);
    CHECK(reader.calls == 0);
}

TEST_CASE("Cursor advances across a malformed entry and never acknowledges refs or collection error",
          "[cell_svc][task_handoff_reconciler]") {
    auto value = snapshot();
    value.handoff.known_results.push_back(known());
    value.handoff.known_results[0].completion.task = id<TaskId>(99);
    value.handoff.unresolved_claims.assign(2, value.handoff.known_results[1].intent.claim);
    value.handoff.collection_error.message = "collection failed without a code";
    Journal journal;
    Reader reader;
    auto config = options(value);
    auto first = reconcile_task_handoff(value, config, journal, reader);
    REQUIRE(first);
    REQUIRE(first->entries.size() == 1);
    CHECK(first->entries[0].status == TaskHandoffEntryStatus::error);
    CHECK(first->next_cursor == 1);
    CHECK_FALSE(first->end_of_known_results);
    CHECK(journal.calls == 0);
    config.cursor = first->next_cursor;
    auto second = reconcile_task_handoff(value, config, journal, reader);
    REQUIRE(second);
    REQUIRE(second->entries.size() == 1);
    CHECK(second->entries[0].index == 1);
    CHECK(second->entries[0].status == TaskHandoffEntryStatus::original_evidence_retained);
    CHECK(second->next_cursor == 2);
    CHECK(second->end_of_known_results);
    CHECK(second->unresolved_claims == 2);
    CHECK(second->collection_error_present);
    CHECK(journal.calls == 1);
    CHECK(value.handoff.unresolved_claims.size() == 2);
    CHECK(value.handoff.unresolved_claims[0].epoch == OwnerEpoch{11});
    CHECK(value.handoff.collection_error.message == "collection failed without a code");
    not_ack(*first);
    not_ack(*second);
    config.cursor = second->next_cursor;
    const auto end = reconcile_task_handoff(value, config, journal, reader);
    REQUIRE(end);
    CHECK(end->entries.empty());
    CHECK(end->end_of_known_results);
    CHECK(journal.calls == 1);
    not_ack(*end);
}

TEST_CASE("A storage exception does not prevent later entries from being classified",
          "[cell_svc][task_handoff_reconciler]") {
    auto value = snapshot();
    add_pending(value.handoff.known_results[0]);
    value.handoff.known_results.push_back(known());
    const auto before = encode_task_handoff_snapshot(value);
    REQUIRE(before);
    Journal journal;
    Reader reader;
    reader.throws = true;
    auto config = options(value);
    config.max_entries = 2;
    const auto report = reconcile_task_handoff(value, config, journal, reader);
    REQUIRE(report);
    REQUIRE(report->entries.size() == 2);
    CHECK(report->entries[0].status == TaskHandoffEntryStatus::error);
    CHECK(report->entries[0].error.code == "cell_svc.task_handoff_reconcile_exception");
    CHECK(report->entries[1].status == TaskHandoffEntryStatus::original_evidence_retained);
    CHECK(report->next_cursor == 2);
    CHECK(reader.calls == 1);
    CHECK(journal.calls == 1);
    not_ack(*report);
    const auto after = encode_task_handoff_snapshot(value);
    REQUIRE(after);
    CHECK(*after == *before);
}

TEST_CASE("Successor handoff entries require the independent exact read-only confirmation port",
          "[cell_svc][task_handoff_reconciler][successor_recovery]") {
    auto value = snapshot();
    auto& result = value.handoff.known_results[0];
    add_successor(result);
    const auto before = encode_task_handoff_snapshot(value);
    REQUIRE(before);
    const auto canonical = encode_task_known_result(result);
    REQUIRE(canonical);
    Journal journal;
    Reader reader;
    SuccessorReader successor;
    successor.confirm(*result.pending_install_confirmation);
    auto status = TaskHandoffEntryStatus::installed_confirmed;
    const char* code = "";
    bool provide_reader = true;
    SECTION("exact successor confirmation") {}
    SECTION("missing successor port is a stable unsupported error with no storage call") {
        provide_reader = false;
        status = TaskHandoffEntryStatus::error;
        code = "cell_svc.task_handoff_successor_confirmation_unsupported";
    }
    SECTION("unresolved successor proof never falls back") {
        successor.outcome.observation = TaskResultInstallationObservation::unresolved;
        status = TaskHandoffEntryStatus::unresolved;
        code = "cell_svc.task_handoff_installation_unresolved";
    }
    SECTION("successor adapter error is not retried through the general reader") {
        successor.fails = true;
        status = TaskHandoffEntryStatus::error;
        code = "cell_svc.task_handoff_confirmation_failed";
    }
    SECTION("successor adapter exception is isolated to this entry") {
        successor.throws = true;
        status = TaskHandoffEntryStatus::error;
        code = "cell_svc.task_handoff_reconcile_exception";
    }
    SECTION("successor receipt result mismatch is not accepted as exact") {
        successor.outcome.receipt->result = {std::byte{99}};
        status = TaskHandoffEntryStatus::error;
        code = "cell_svc.task_handoff_invalid_confirmation";
    }
    SECTION("successor receipt state mismatch is not accepted as exact") {
        successor.outcome.receipt->state = CommandState::denied;
        status = TaskHandoffEntryStatus::error;
        code = "cell_svc.task_handoff_invalid_confirmation";
    }
    SECTION("successor receipt code mismatch is not accepted as exact") {
        successor.outcome.receipt->result_code = "not-the-saved-code";
        status = TaskHandoffEntryStatus::error;
        code = "cell_svc.task_handoff_invalid_confirmation";
    }
    const auto config = options(value);
    const auto report = reconcile_task_handoff(
        value, config, journal, reader, provide_reader ? &successor : nullptr);
    REQUIRE(report);
    REQUIRE(report->entries.size() == 1);
    CHECK(report->entries[0].status == status);
    CHECK(report->entries[0].error.code == code);
    CHECK(report->entries[0].error.message.empty());
    CHECK(journal.calls == 0u);
    CHECK(reader.calls == 0u);
    CHECK(successor.calls == (provide_reader ? 1u : 0u));
    if (provide_reader && !successor.fails && !successor.throws &&
        status == TaskHandoffEntryStatus::installed_confirmed) {
        REQUIRE(successor.last);
        REQUIRE(result.successor_binding);
        CHECK(successor.last->predecessor == result.successor_binding->predecessor);
        CHECK(successor.last->successor == result.successor_binding->successor);
        CHECK(successor.last->record.claim.epoch == config.current_epoch);
        CHECK(successor.last->record.payload == *canonical);
        CHECK(successor.last->record.payload_digest == sha256(*canonical));
        REQUIRE(report->entries[0].installation);
        CHECK(report->entries[0].installation->reason.code.empty());
    } else {
        CHECK_FALSE(report->entries[0].installation);
    }
    not_ack(*report);
    const auto after = encode_task_handoff_snapshot(value);
    REQUIRE(after);
    CHECK(*after == *before);
}

TEST_CASE("Exact root resolution uses original evidence and the complete pending candidate",
          "[cell_svc][task_handoff_reconciler][candidate_resolution]") {
    auto value = snapshot();
    auto& result = value.handoff.known_results[0];
    add_pending(result);
    RootReader root;
    root.installed(result);
    SECTION("permanent prevention reports only the exact root") {
        add_journal(result);
        root.outcome.kind = TaskInstallCandidateResolutionKind::root_prevented;
        root.outcome.installation.reset();
    }
    SECTION("installed with saved journal") { add_journal(result); }
    SECTION("installed with reconstructed original and unchanged state bytes") {
        root.outcome.installation->receipt->result_version->state = Revision{16};
    }
    const auto before = encode_task_handoff_snapshot(value);
    REQUIRE(before);
    const auto original = encode_task_known_result(result);
    REQUIRE(original);
    const auto& pending = *result.pending_install_confirmation;
    const auto& task = result.claim.task;
    const auto expected = install_candidate_ref({task.stream, task.id, task.generation, task.attempt}, pending);
    REQUIRE(expected);
    Journal journal;
    Reader reader;
    SuccessorReader successor;
    auto config = options(value);
    config.exact_root_required = true;
    const auto report = reconcile_task_handoff(value, config, journal, reader, &successor, &root);
    REQUIRE(report);
    REQUIRE(report->entries.size() == 1);
    CHECK(journal.calls == 0);
    CHECK(reader.calls == 0);
    CHECK(successor.calls == 0);
    CHECK(root.calls == 1);
    REQUIRE(root.last);
    CHECK(root.requested == *expected);
    same_record(root.last->record, {result.intent.claim, task_result_codec_version, *original, sha256(*original)},
                config.current_epoch);
    CHECK(root.last->identity.key == pending.identity.key);
    CHECK(root.last->identity.format == pending.identity.format);
    CHECK(root.last->identity.issuer_generation == pending.identity.issuer_generation);
    CHECK(root.last->identity.issued_at == pending.identity.issued_at);
    CHECK(root.last->identity.admission_until == pending.identity.admission_until);
    CHECK(root.last->identity.authentication == pending.identity.authentication);
    CHECK(root.last->digest == pending.digest);
    const auto& entry = report->entries[0];
    CHECK(entry.error.code.empty());
    if (root.outcome.kind == TaskInstallCandidateResolutionKind::root_prevented) {
        CHECK(entry.status == TaskHandoffEntryStatus::root_prevented);
        REQUIRE(entry.prevented_root);
        CHECK(*entry.prevented_root == *expected);
        CHECK_FALSE(entry.installation);
    } else {
        CHECK(entry.status == TaskHandoffEntryStatus::installed_confirmed);
        CHECK_FALSE(entry.prevented_root);
        REQUIRE(entry.installation);
        REQUIRE(entry.installation->receipt);
        CHECK(entry.installation->receipt->result == pending.result);
        CHECK(entry.installation->receipt->result_version == root.outcome.installation->receipt->result_version);
        REQUIRE(entry.installation->evidence);
        CHECK(entry.installation->evidence->database_instance == "root-db");
        CHECK(entry.installation->reason.code.empty());
        CHECK(entry.installation->reason.message.empty());
    }
    not_ack(*report);
    const auto after = encode_task_handoff_snapshot(value);
    REQUIRE(after);
    CHECK(*after == *before);
}

TEST_CASE("Exact root uncertainty and contradictory proofs never fall back or release evidence",
          "[cell_svc][task_handoff_reconciler][candidate_resolution]") {
    using Kind = TaskInstallCandidateResolutionKind;
    auto value = snapshot();
    auto& result = value.handoff.known_results[0];
    add_journal(result);
    add_pending(result);
    const auto before = encode_task_handoff_snapshot(value);
    REQUIRE(before);
    Journal journal;
    Reader reader;
    SuccessorReader successor;
    successor.confirm(*result.pending_install_confirmation);
    RootReader root;
    root.installed(result);
    auto& resolution = root.outcome;
    auto& proof = *resolution.installation;
    auto& receipt = *proof.receipt;
    auto status = TaskHandoffEntryStatus::error;
    const char* code = "cell_svc.task_handoff_invalid_confirmation";
    bool provide_reader = true;
    SECTION("missing port") {
        provide_reader = false;
        code = "cell_svc.task_handoff_root_resolution_unsupported";
    }
    SECTION("adapter error") { root.fails = true; code = "cell_svc.task_handoff_confirmation_failed"; }
    SECTION("exception") { root.throws = true; code = "cell_svc.task_handoff_reconcile_exception"; }
    SECTION("unresolved") {
        resolution.kind = Kind::unresolved;
        resolution.installation.reset();
        status = TaskHandoffEntryStatus::unresolved;
        code = "cell_svc.task_handoff_installation_unresolved";
    }
    SECTION("unresolved with proof") { resolution.kind = Kind::unresolved; }
    SECTION("prevention with proof") { resolution.kind = Kind::root_prevented; }
    SECTION("prevention for a different candidate id") {
        resolution.kind = Kind::root_prevented;
        resolution.installation.reset();
        resolution.candidate.id = id<CommandId>(902);
    }
    SECTION("installed with a different candidate digest") { resolution.candidate.batch_digest = hash(90); }
    SECTION("successor with identical command, digest and terminal result cannot stand in for root") {
        auto other = *result.pending_install_confirmation;
        other.facts[0].payload = {std::byte{99}};
        const auto& claim = result.intent.claim;
        const auto ref = install_candidate_ref({claim.stream, claim.task, claim.generation, claim.attempt}, other);
        REQUIRE(ref);
        REQUIRE(*ref != resolution.candidate);
        resolution.candidate = *ref;
    }
    SECTION("missing installation") { resolution.installation.reset(); }
    SECTION("unconfirmed installation") { proof.observation = TaskResultInstallationObservation::unresolved; }
    SECTION("missing receipt") { proof.receipt.reset(); }
    SECTION("missing evidence") { proof.evidence.reset(); }
    SECTION("identity changed") { receipt.identity.authentication = hash(99); }
    SECTION("digest changed") { receipt.digest.hash = hash(99); }
    SECTION("not terminal") { receipt.state = CommandState::running; }
    SECTION("different terminal state") { receipt.state = CommandState::denied; }
    SECTION("different result code") { receipt.result_code = "other"; }
    SECTION("different result bytes") { receipt.result = {std::byte{99}}; }
    SECTION("pending reconciliation") { receipt.reconciliation_pending = true; }
    SECTION("missing terminal time") { receipt.terminal_at.reset(); }
    SECTION("terminal before acceptance") { receipt.terminal_at = UnixMillis{149}; }
    SECTION("missing retention") { receipt.retain_until.reset(); }
    SECTION("retention before terminal") { receipt.terminal_at = UnixMillis{801}; }
    SECTION("different retention") { receipt.retain_until = UnixMillis{801}; }
    SECTION("missing result version") { receipt.result_version.reset(); }
    SECTION("wrong head") { --receipt.result_version->head.value; }
    SECTION("impossible state revision") { ++receipt.result_version->state.value; }
    SECTION("wrong policy revision") { ++receipt.result_version->policy.value; }
    SECTION("wrong ACL revision") { --receipt.result_version->acl.value; }
    auto config = options(value);
    config.exact_root_required = true;
    const auto report = reconcile_task_handoff(value, config, journal, reader, &successor,
                                               provide_reader ? &root : nullptr);
    REQUIRE(report);
    REQUIRE(report->entries.size() == 1);
    const auto& entry = report->entries[0];
    CHECK(entry.status == status);
    CHECK(entry.error.code == code);
    CHECK(entry.error.message.empty());
    CHECK_FALSE(entry.installation);
    CHECK_FALSE(entry.prevented_root);
    CHECK(root.calls == (provide_reader ? 1u : 0u));
    CHECK(journal.calls == 0);
    CHECK(reader.calls == 0);
    CHECK(successor.calls == 0);
    CHECK(report->next_cursor == 1);
    not_ack(*report);
    const auto after = encode_task_handoff_snapshot(value);
    REQUIRE(after);
    CHECK(*after == *before);
}

TEST_CASE("Root resolution is opt-in and preserves successor and retention routing",
          "[cell_svc][task_handoff_reconciler][candidate_resolution]") {
    auto value = snapshot();
    auto& results = value.handoff.known_results;
    results.resize(3, known());
    add_pending(results[0]);
    add_successor(results[1]);
    Journal journal;
    Reader reader;
    SuccessorReader successor;
    successor.confirm(*results[1].pending_install_confirmation);
    RootReader root;
    root.throws = true;
    auto config = options(value);
    config.max_entries = 3;
    bool provide_successor = true;
    SECTION("legacy mode ignores the supplied root port") { CHECK_FALSE(config.exact_root_required); }
    SECTION("strict mode continues past a root error") { config.exact_root_required = true; }
    SECTION("strict mode cannot use root resolution for a missing successor port") {
        config.exact_root_required = true;
        provide_successor = false;
    }
    const auto report = reconcile_task_handoff(value, config, journal, reader,
                                               provide_successor ? &successor : nullptr, &root);
    REQUIRE(report);
    REQUIRE(report->entries.size() == 3);
    CHECK(report->entries[0].status == (config.exact_root_required ? TaskHandoffEntryStatus::error
                                                                 : TaskHandoffEntryStatus::installed_confirmed));
    if (provide_successor) {
        CHECK(report->entries[1].status == TaskHandoffEntryStatus::installed_confirmed);
    } else {
        CHECK(report->entries[1].status == TaskHandoffEntryStatus::error);
        CHECK(report->entries[1].error.code == "cell_svc.task_handoff_successor_confirmation_unsupported");
    }
    CHECK(report->entries[2].status == TaskHandoffEntryStatus::original_evidence_retained);
    CHECK(root.calls == (config.exact_root_required ? 1u : 0u));
    CHECK(reader.calls == (config.exact_root_required ? 0u : 1u));
    CHECK(successor.calls == (provide_successor ? 1u : 0u));
    CHECK(journal.calls == 1);
    CHECK(report->next_cursor == 3);
    CHECK(report->end_of_known_results);
    not_ack(*report);
}

TEST_CASE("A 64 entry sweep is bounded and an empty snapshot is still not an ack",
          "[cell_svc][task_handoff_reconciler]") {
    auto value = snapshot();
    auto config = options(value);
    Journal journal;
    Reader reader;
    SECTION("maximum valid limit") {
        value.handoff.known_results.assign(64, known());
        config.max_entries = 64;
        const auto report = reconcile_task_handoff(value, config, journal, reader);
        REQUIRE(report);
        CHECK(report->entries.size() == 64);
        CHECK(report->next_cursor == 64);
        CHECK(report->end_of_known_results);
        CHECK(journal.calls == 64);
        CHECK(reader.calls == 0);
        not_ack(*report);
    }
    SECTION("empty") {
        value.handoff.known_results.clear();
        const auto report = reconcile_task_handoff(value, config, journal, reader);
        REQUIRE(report);
        CHECK(report->entries.empty());
        CHECK(report->next_cursor == 0);
        CHECK(report->end_of_known_results);
        CHECK(journal.calls == 0);
        not_ack(*report);
    }
}
