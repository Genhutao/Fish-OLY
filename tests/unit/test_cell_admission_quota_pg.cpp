// Real PostgreSQL admission accounting, including transaction rollback and receipt replay.
#include "support/cell_pg_fixture.hpp"
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/core/hash.hpp>
#include <catch2/catch_test_macros.hpp>

#include <barrier>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::cell;
using namespace oly::test::cell_pg;

namespace {
std::unique_ptr<Fixture> open_fixture() {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");

    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization",
                             "0004_task_recovery_scan", "0005_authority_provision",
                             "0006_task_result_journal", "0007_task_install_candidates",
                             "0008_task_candidate_prevention", "0009_task_candidate_successor_proposals",
                             "0010_task_candidate_successor_installation",
                             "0011_task_successor_recovery_index", "0012_admission_quota",
                             "0013_synchronous_genesis", "0014_admission_bytes"}) {
        Args args;
        args.add(name);
        auto found = sql(f->conn, "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate=$1", args);
        if (PQntuples(found) == 1) continue;
        INFO("required migration: " << name);
        std::ifstream file(std::string(root && *root ? root : ".") + "/schema/" + name + ".sql",
                           std::ios::binary);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        PgResult applied{PQexec(f->conn, script.c_str())};
        REQUIRE(static_cast<PGresult*>(applied) != nullptr);
        INFO(PQresultErrorMessage(applied));
        REQUIRE(PQresultStatus(applied) == PGRES_COMMAND_OK);
    }
    return f;
}

std::unique_ptr<PostgresCellStore> open_store(const Fixture& f, bool strict = false) {
    PostgresStoreOptions options;
    options.connection_string = f.dsn;
    if (strict) options.require_admission_quota = true;
    auto opened = PostgresCellStore::open(std::move(options));
    REQUIRE(opened);
    return std::move(*opened);
}

void seed_stream(Fixture& f, const StreamKey& stream, PrincipalId principal) {
    Args head;
    head.id(stream.tenant);
    head.id(stream.stream);
    head.integer(partition_for(stream).value);
    sql(f.conn, "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
        "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) "
        "VALUES ($1,$2,$3,0,0,0,1,'active',1,''::bytea)", head);
    Args acl;
    acl.id(stream.tenant);
    acl.id(stream.stream);
    acl.id(principal);
    sql(f.conn, "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
        "VALUES ($1,$2,$3,7,1)", acl);
}

AdmissionRequest make_admission(Fixture& f, const StreamKey& stream, OwnerEpoch epoch,
                                PrincipalId principal) {
    AdmissionRequest request;
    request.identity.key = {stream, principal, "quota.admit", f.next_id<CommandId>()};
    request.identity.issuer_generation = Generation{1};
    request.identity.issued_at = UnixMillis{f.now - 1000};
    request.identity.admission_until = UnixMillis{f.now + 60000};
    request.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x41}});
    request.canonical_input = {std::byte{0x42}};
    request.digest = {request_digest_version, sha256(request.canonical_input)};
    request.guard = {partition_for(stream), epoch,
                     {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 2};
    request.now = UnixMillis{f.now};
    return request;
}

AdmissionRequest seed(Fixture& f) {
    const auto stream = f.next_unassigned_stream();
    const auto owner = f.seed(stream);
    const auto principal = f.next_id<PrincipalId>();
    seed_stream(f, stream, principal);
    return make_admission(f, stream, owner.epoch, principal);
}

AdmissionRequest next_command(Fixture& f, AdmissionRequest request) {
    request.identity.key.command = f.next_id<CommandId>();
    return request;
}

StreamKey other_stream_in_partition(Fixture& f, const StreamKey& stream) {
    const auto partition = partition_for(stream);
    for (std::size_t i = 0; i < 1048576; ++i) {
        const StreamKey other{stream.tenant, f.next_id<StreamId>()};
        if (other != stream && partition_for(other) == partition) return other;
    }
    FAIL("cannot find a second stream in the same partition");
    return {};
}

Args account_key(const AdmissionRequest& request) {
    Args args;
    args.id(request.identity.key.resource.tenant);
    args.integer(request.guard.partition.value);
    args.id(request.identity.key.principal);
    return args;
}

void require_pending(Fixture& f, const AdmissionRequest& request, std::int64_t expected,
                     std::int64_t expected_bytes) {
    auto row = sql(f.conn, "SELECT pending,pending_bytes FROM oly_cell.admission_accounts WHERE tenant_id=$1 "
                   "AND partition_id=$2 AND principal_id=$3", account_key(request));
    REQUIRE(PQntuples(row) == 1);
    REQUIRE(integer(row, 0, 0) == expected);
    REQUIRE(integer(row, 0, 1) == expected_bytes);
}

void configure(Fixture& f, const AdmissionRequest& request, std::int64_t capacity = 1,
               std::optional<std::int64_t> byte_limit = std::nullopt) {
    auto args = account_key(request);
    args.integer(capacity);
    if (byte_limit) args.integer(*byte_limit);
    else args.values.push_back(nullptr);
    sql(f.conn, "INSERT INTO oly_cell.admission_accounts "
        "(tenant_id,partition_id,principal_id,max_pending,max_pending_bytes) VALUES ($1,$2,$3,$4,$5)", args);
    require_pending(f, request, 0, 0);
}

Args command_key(const CommandKey& key) {
    Args args;
    args.id(key.resource.tenant);
    args.id(key.resource.stream);
    args.id(key.principal);
    args.add(key.action);
    args.id(key.command);
    return args;
}

// nullopt means no admission rows should have survived the transaction.
void require_rows(Fixture& f, const AdmissionRequest& request, std::optional<bool> metered) {
    const auto args = command_key(request.identity.key);
    auto rows = sql(f.conn,
        "SELECT (SELECT admission_metered FROM oly_cell.receipts WHERE tenant_id=$1 "
        "AND stream_id=$2 AND principal_id=$3 AND action=$4 AND command_id=$5), "
        "(SELECT count(*) FROM oly_cell.inbox WHERE tenant_id=$1 AND stream_id=$2 "
        "AND principal_id=$3 AND action=$4 AND command_id=$5), "
        "(SELECT count(*) FROM oly_cell.tasks WHERE tenant_id=$1 AND stream_id=$2 "
        "AND origin_principal_id=$3 AND origin_action=$4 AND origin_command_id=$5), "
        "(SELECT admission_bytes FROM oly_cell.receipts WHERE tenant_id=$1 "
        "AND stream_id=$2 AND principal_id=$3 AND action=$4 AND command_id=$5)", args);
    REQUIRE(PQntuples(rows) == 1);
    if (metered.has_value()) {
        REQUIRE(text(rows, 0, 0) == (*metered ? "t" : "f"));
    } else {
        REQUIRE(PQgetisnull(rows, 0, 0));
    }
    REQUIRE(integer(rows, 0, 1) == (metered.has_value() ? 1 : 0));
    REQUIRE(integer(rows, 0, 2) == (metered.has_value() && request.task ? 1 : 0));
    if (metered.value_or(false)) {
        const auto bytes = request.canonical_input.size() + (request.task ? request.task->input.size() : 0);
        REQUIRE(integer(rows, 0, 3) == static_cast<std::int64_t>(bytes));
    } else {
        REQUIRE(PQgetisnull(rows, 0, 3));
    }
}

void require_error(const WriteOutcome& outcome, std::string_view code) {
    const auto* failure = std::get_if<NotCommitted>(&outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code == code);
}

void require_expiry_error(const CommandExpiryOutcome& outcome, std::string_view code) {
    const auto* failure = std::get_if<NotCommitted>(&outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code == code);
}

CommandExpiryReport require_expiry(const CommandExpiryOutcome& outcome) {
    const auto* report = std::get_if<CommandExpiryReport>(&outcome);
    REQUIRE(report != nullptr);
    return *report;
}

void require_receipt(const WriteOutcome& outcome, bool replayed,
                     CommandState state = CommandState::accepted) {
    if (const auto* failure = std::get_if<NotCommitted>(&outcome)) FAIL(failure->reason.code);
    const auto* confirmed = std::get_if<ConfirmedReceipt>(&outcome);
    REQUIRE(confirmed != nullptr);
    REQUIRE(confirmed->replayed == replayed);
    REQUIRE(confirmed->receipt.state == state);
}

UnixMillis require_genesis(Fixture& f, const GenesisRequest& request,
                           const GenesisOutcome& outcome, bool replayed) {
    if (const auto* failure = std::get_if<NotCommitted>(&outcome)) FAIL(failure->reason.code);
    const auto* created = std::get_if<StreamGenesis>(&outcome);
    REQUIRE(created != nullptr);
    REQUIRE(created->replayed == replayed);
    REQUIRE(created->stream == request.stream);
    const StreamVersion expected{Sequence{1}, Revision{0}, Revision{0}, Revision{1}};
    REQUIRE(created->version == expected);
    const auto& receipt = created->receipt;
    REQUIRE(receipt.identity.key == request.identity.key);
    REQUIRE(receipt.digest == request.digest);
    REQUIRE(receipt.state == CommandState::committed);
    REQUIRE(receipt.result_code == "stream.created");
    REQUIRE(receipt.result_version == expected);
    REQUIRE(receipt.terminal_at == receipt.accepted_at);
    REQUIRE(receipt.retain_until == request.retain_until);

    auto rows = sql(f.conn,
        "SELECT r.state, i.state, r.result_code, r.accepted_at_ms, r.terminal_at_ms, "
        "r.admission_metered, h.head_seq, (SELECT count(*) FROM oly_cell.facts "
        "WHERE tenant_id=$1 AND stream_id=$2), r.admission_bytes FROM oly_cell.receipts r "
        "JOIN oly_cell.inbox i USING (tenant_id,stream_id,principal_id,action,command_id) "
        "JOIN oly_cell.stream_heads h USING (tenant_id,stream_id) "
        "WHERE r.tenant_id=$1 AND r.stream_id=$2 AND r.principal_id=$3 "
        "AND r.action=$4 AND r.command_id=$5", command_key(request.identity.key));
    REQUIRE(PQntuples(rows) == 1);
    REQUIRE(text(rows, 0, 0) == "committed");
    REQUIRE(text(rows, 0, 1) == "committed");
    REQUIRE(text(rows, 0, 2) == "stream.created");
    REQUIRE(integer(rows, 0, 3) == receipt.accepted_at.value);
    REQUIRE(integer(rows, 0, 4) == receipt.accepted_at.value);
    REQUIRE(text(rows, 0, 5) == "f");
    REQUIRE(integer(rows, 0, 6) == 1);
    REQUIRE(integer(rows, 0, 7) == 1);
    REQUIRE(PQgetisnull(rows, 0, 8));
    return receipt.accepted_at;
}

CommitBatch terminal(const AdmissionRequest& request, CommandState state) {
    CommitBatch batch;
    batch.identity = request.identity;
    batch.digest = request.digest;
    batch.guard = request.guard;
    batch.now = request.now;
    batch.terminal_state = state;
    batch.result_code = "done";
    batch.retain_until = UnixMillis{request.now.value + 86400000};
    return batch;
}
} // namespace

TEST_CASE("PostgreSQL synchronous genesis leaves exhausted admission quota untouched",
          "[integration][cell_pg][admission_quota][admission_bytes][synchronous_genesis]") {
    auto f = open_fixture();
    const auto stream = f->next_unassigned_stream();
    const auto owner = f->seed(stream);
    const auto principal = f->next_id<PrincipalId>();
    auto command = make_admission(*f, stream, owner.epoch, principal);
    command.identity.key.action = cell_svc::stream_genesis_action;
    auto store = open_store(*f, true);
    std::int64_t pending = 0;
    SECTION("zero capacity") {
        configure(*f, command, 0);
    }
    SECTION("zero byte capacity with a free slot") {
        configure(*f, command, 1, 0);
    }
    SECTION("the only slot is occupied on another stream") {
        configure(*f, command, 1);
        const auto other = other_stream_in_partition(*f, stream);
        seed_stream(*f, other, principal);
        const auto blocker = make_admission(*f, other, owner.epoch, principal);
        require_receipt(store->admit(blocker), false);
        require_rows(*f, blocker, true);
        pending = 1;
    }
    require_pending(*f, command, pending, pending);

    GenesisRequest genesis;
    genesis.identity = command.identity;
    genesis.digest = command.digest;
    genesis.stream = stream;
    genesis.owner_cell = owner.owner;
    genesis.owner_epoch = owner.epoch;
    genesis.initial_acl = {{principal, 7}};
    genesis.genesis_fact.event = f->next_id<EventId>();
    genesis.genesis_fact.kind = cell_svc::default_genesis_kind;
    genesis.genesis_fact.payload = command.canonical_input;
    genesis.canonical_input = command.canonical_input;
    genesis.retain_until = UnixMillis{f->now + 86400000};
    const auto accepted = require_genesis(*f, genesis, store->create_stream(genesis), false);
    require_pending(*f, command, pending, pending);

    store.reset();
    store = open_store(*f, true);
    const auto replayed = require_genesis(*f, genesis, store->create_stream(genesis), true);
    REQUIRE(replayed == accepted);
    require_pending(*f, command, pending, pending);

    // The same action on a fresh command still goes through ordinary admission.
    auto ordinary = next_command(*f, command);
    ordinary.guard.expected.head = Sequence{1};
    require_error(store->admit(ordinary), "cell.admission_quota_exhausted");
    require_rows(*f, ordinary, std::nullopt);
    require_pending(*f, command, pending, pending);
}

TEST_CASE("PostgreSQL admission quota preserves replay and conflict precedence at capacity one",
          "[integration][cell_pg][admission_quota][admission_bytes]") {
    auto f = open_fixture();
    const auto first = seed(*f);
    configure(*f, first);
    auto store = open_store(*f, true);
    require_receipt(store->admit(first), false);
    require_rows(*f, first, true);
    require_pending(*f, first, 1, 1);
    require_receipt(store->admit(first), true);
    store.reset();
    store = open_store(*f, true);
    require_receipt(store->admit(first), true);

    auto conflict = first;
    conflict.canonical_input.push_back(std::byte{0x43});
    conflict.digest.hash = sha256(conflict.canonical_input);
    require_error(store->admit(conflict), "cell.identity_conflict");
    const auto second = next_command(*f, first);
    require_error(store->admit(second), "cell.admission_quota_exhausted");
    require_rows(*f, second, std::nullopt);
    require_rows(*f, first, true);
    require_pending(*f, first, 1, 1);
}

TEST_CASE("PostgreSQL admission quota keeps pre-account receipts unmetered through completion",
          "[integration][cell_pg][admission_quota][admission_bytes]") {
    auto f = open_fixture();
    const auto old = seed(*f);
    auto strict = open_store(*f, true);
    require_error(strict->admit(old), "cell.admission_quota_missing");
    require_rows(*f, old, std::nullopt);

    auto store = open_store(*f);
    require_receipt(store->admit(old), false);
    require_rows(*f, old, false);
    configure(*f, old);
    const auto current = next_command(*f, old);
    require_receipt(store->admit(current), false);
    require_rows(*f, current, true);
    require_pending(*f, current, 1, 1);
    require_receipt(store->admit(old), true);
    require_receipt(store->commit(terminal(old, CommandState::committed)), false, CommandState::committed);
    require_rows(*f, old, false);
    require_pending(*f, current, 1, 1);
    require_error(store->admit(next_command(*f, old)), "cell.admission_quota_exhausted");
}

TEST_CASE("PostgreSQL admission quota serializes the last slot across streams in one partition",
          "[integration][cell_pg][admission_quota][admission_bytes]") {
    auto f = open_fixture();
    const auto first = seed(*f);
    auto second = next_command(*f, first);
    auto& other = second.identity.key.resource;
    // Find a real partition collision without changing the tenant, principal or owner.
    other = other_stream_in_partition(*f, first.identity.key.resource);
    REQUIRE(other.stream != first.identity.key.resource.stream);
    REQUIRE(partition_for(other) == first.guard.partition);
    seed_stream(*f, other, second.identity.key.principal);
    SECTION("last command slot") { configure(*f, first); }
    SECTION("last byte with two command slots") { configure(*f, first, 2, 1); }
    auto a = open_store(*f, true);
    auto b = open_store(*f, true);
    std::barrier start{2};
    auto worker = std::async(std::launch::async, [&] {
        start.arrive_and_wait();
        return a->admit(first);
    });
    start.arrive_and_wait();
    const auto right = b->admit(second);
    const auto left = worker.get();
    const bool first_won = std::holds_alternative<ConfirmedReceipt>(left);
    require_receipt(first_won ? left : right, false);
    require_error(first_won ? right : left, "cell.admission_quota_exhausted");
    require_rows(*f, first_won ? first : second, true);
    require_rows(*f, first_won ? second : first, std::nullopt);
    require_pending(*f, first, 1, 1);
}

TEST_CASE("PostgreSQL admission quota rolls back the entire admission on task ID conflict",
          "[integration][cell_pg][admission_quota][admission_bytes]") {
    auto f = open_fixture();
    auto first = seed(*f);
    first.task = AdmissionRequest::TaskAdmission{f->next_id<TaskId>(), first.now, std::nullopt, 1,
                                                 {std::byte{0}, std::byte{0xff}}};
    configure(*f, first, 2); // NULL byte limit still meters both inputs.
    auto store = open_store(*f, true);
    require_receipt(store->admit(first), false);
    require_pending(*f, first, 1, 3);
    auto second = next_command(*f, first);
    require_error(store->admit(second), "cell.task_conflict");
    require_rows(*f, second, std::nullopt);
    require_rows(*f, first, true);
    require_pending(*f, first, 1, 3);

    second.task->task = f->next_id<TaskId>();
    require_receipt(store->admit(second), false);
    require_rows(*f, second, true);
    require_pending(*f, first, 2, 6);
}

TEST_CASE("PostgreSQL admission bytes roll back task overflow and allow an exact fit",
          "[integration][cell_pg][admission_quota][admission_bytes]") {
    auto f = open_fixture();
    const auto first = seed(*f);
    configure(*f, first, 3, 6);
    auto store = open_store(*f, true);
    require_receipt(store->admit(first), false);
    require_pending(*f, first, 1, 1);

    // Two inbox bytes fit; the four task bytes put the account one byte over.
    auto request = next_command(*f, first);
    request.canonical_input.push_back(std::byte{0});
    request.digest.hash = sha256(request.canonical_input);
    request.task = AdmissionRequest::TaskAdmission{f->next_id<TaskId>(), request.now, std::nullopt, 1,
        {std::byte{0}, std::byte{0x80}, std::byte{0xff}, std::byte{1}}};
    require_error(store->admit(request), "cell.admission_quota_exhausted");
    require_rows(*f, request, std::nullopt);
    require_rows(*f, first, true);
    require_pending(*f, first, 1, 1);

    // Retry the identical command and task IDs after freeing exactly one byte.
    require_receipt(store->commit(terminal(first, CommandState::committed)), false, CommandState::committed);
    require_pending(*f, first, 0, 0);
    require_receipt(store->admit(request), false);
    require_rows(*f, request, true);
    require_pending(*f, request, 1, 6);
    store.reset();
    store = open_store(*f, true);
    require_receipt(store->admit(request), true);
    auto conflict = request;
    conflict.canonical_input.push_back(std::byte{1});
    conflict.digest.hash = sha256(conflict.canonical_input);
    require_error(store->admit(conflict), "cell.identity_conflict");
    const auto extra = next_command(*f, first);
    require_error(store->admit(extra), "cell.admission_quota_exhausted");
    require_rows(*f, extra, std::nullopt);
    require_rows(*f, request, true);
    require_pending(*f, request, 1, 6);
}

TEST_CASE("PostgreSQL admission quota releases exactly once for each terminal state",
          "[integration][cell_pg][admission_quota][admission_bytes]") {
    auto f = open_fixture();
    auto first = seed(*f);
    first.canonical_input = {std::byte{0}, std::byte{0x80}, std::byte{0xff}};
    first.digest.hash = sha256(first.canonical_input);
    configure(*f, first);
    auto store = open_store(*f, true);
    require_receipt(store->admit(first), false);
    require_rows(*f, first, true);
    require_pending(*f, first, 1, 3);
    CommandState state = CommandState::committed;
    SECTION("committed") { state = CommandState::committed; }
    SECTION("denied") { state = CommandState::denied; }
    SECTION("cancelled") { state = CommandState::cancelled; }
    SECTION("failed") { state = CommandState::failed; }
    const auto batch = terminal(first, state);
    require_receipt(store->commit(batch), false, state);
    require_pending(*f, first, 0, 0);
    require_rows(*f, first, true);

    // Refill before replay so even a decrement clamped at zero would be observable.
    const auto second = next_command(*f, first);
    require_receipt(store->admit(second), false);
    require_pending(*f, second, 1, 3);
    require_receipt(store->commit(batch), true, state);
    require_receipt(store->admit(first), true, state);
    require_pending(*f, second, 1, 3);
    require_error(store->admit(next_command(*f, first)), "cell.admission_quota_exhausted");
}

TEST_CASE("PostgreSQL command cancellation releases admission quotas and rejects in-flight tasks",
          "[integration][cell_pg][admission_quota][admission_bytes][cancel]") {
    auto f = open_fixture();
    auto first = seed(*f);
    first.task = AdmissionRequest::TaskAdmission{f->next_id<TaskId>(), first.now, std::nullopt, 1,
                                                 {std::byte{0}, std::byte{0xff}}};
    configure(*f, first, 1, 3);
    auto store = open_store(*f, true);
    require_receipt(store->admit(first), false);
    require_rows(*f, first, true);
    require_pending(*f, first, 1, 3);

    CancelCommandRequest cancel;
    cancel.key = first.identity.key;
    cancel.actor = first.identity.key.principal;
    cancel.owner_epoch = first.guard.epoch;
    cancel.required_permissions = 2;
    cancel.retention_ms = 86400000;
    auto outcome = store->cancel_command(cancel);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(outcome));
    const auto& cancelled = std::get<ConfirmedReceipt>(outcome);
    REQUIRE_FALSE(cancelled.replayed);
    REQUIRE(cancelled.receipt.state == CommandState::cancelled);
    REQUIRE(cancelled.receipt.terminal_at);
    REQUIRE(cancelled.receipt.retain_until);
    REQUIRE(*cancelled.receipt.retain_until >= *cancelled.receipt.terminal_at);
    require_pending(*f, first, 0, 0);

    auto replay = store->cancel_command(cancel);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(replay));
    const auto& repeated = std::get<ConfirmedReceipt>(replay);
    REQUIRE(repeated.replayed);
    REQUIRE(repeated.receipt.state == CommandState::cancelled);
    REQUIRE(repeated.receipt.terminal_at == cancelled.receipt.terminal_at);
    REQUIRE(repeated.receipt.retain_until == cancelled.receipt.retain_until);
    require_pending(*f, first, 0, 0);
    // A later service retention configuration does not change terminal replay.
    auto changed_retention = cancel;
    changed_retention.retention_ms = 1;
    auto replayed_retention = store->cancel_command(changed_retention);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(replayed_retention));
    REQUIRE(std::get<ConfirmedReceipt>(replayed_retention).replayed);
    REQUIRE(std::get<ConfirmedReceipt>(replayed_retention).receipt.retain_until ==
            cancelled.receipt.retain_until);
    require_pending(*f, first, 0, 0);

    // A late result batch cannot confirm a task cancelled without any installed result.
    CommitBatch late_batch;
    late_batch.identity = first.identity;
    late_batch.digest = first.digest;
    late_batch.guard = first.guard;
    late_batch.now = first.now;
    late_batch.terminal_state = CommandState::committed;
    late_batch.result_code = "late";
    late_batch.result = {std::byte{0x55}};
    late_batch.retain_until = UnixMillis{first.now.value + 86400000};
    require_error(store->install_result(late_batch, first.task->task, Generation{1}),
                  "cell.task_not_installable");
    require_pending(*f, first, 0, 0);

    const auto args = command_key(first.identity.key);
    auto rows = sql(f->conn,
        "SELECT r.state::text, i.state::text, t.state::text, "
        "(SELECT count(*) FROM oly_cell.task_attempts a WHERE a.tenant_id=t.tenant_id "
        "AND a.task_id=t.task_id), (SELECT count(*) FROM oly_cell.facts f WHERE f.tenant_id=r.tenant_id "
        "AND f.stream_id=r.stream_id) FROM oly_cell.receipts r JOIN oly_cell.inbox i "
        "ON i.tenant_id=r.tenant_id AND i.principal_id=r.principal_id AND i.stream_id=r.stream_id "
        "AND i.action=r.action AND i.command_id=r.command_id JOIN oly_cell.tasks t "
        "ON t.tenant_id=r.tenant_id AND t.stream_id=r.stream_id AND t.origin_principal_id=r.principal_id "
        "AND t.origin_action=r.action AND t.origin_command_id=r.command_id WHERE r.tenant_id=$1 "
        "AND r.stream_id=$2 AND r.principal_id=$3 AND r.action=$4 AND r.command_id=$5", args);
    REQUIRE(PQntuples(rows) == 1);
    REQUIRE(text(rows, 0, 0) == "cancelled");
    REQUIRE(text(rows, 0, 1) == "cancelled");
    REQUIRE(text(rows, 0, 2) == "terminal");
    REQUIRE(integer(rows, 0, 3) == 0);
    REQUIRE(integer(rows, 0, 4) == 0);

    auto second = next_command(*f, first);
    second.task = AdmissionRequest::TaskAdmission{f->next_id<TaskId>(), second.now, std::nullopt, 1,
                                                 {std::byte{0}, std::byte{0xff}}};
    require_receipt(store->admit(second), false);
    require_pending(*f, second, 1, 3);
    auto claims = store->claim_due(first.guard.partition, first.guard.epoch,
                                   UnixMillis{f->now + 1000},
                                   UnixMillis{f->now + 61000}, 64);
    REQUIRE(claims);
    const TaskClaim* claimed = nullptr;
    for (const auto& claim : *claims)
        if (claim.task.id == second.task->task && claim.task.stream == second.identity.key.resource)
            claimed = &claim;
    REQUIRE(claimed != nullptr);
    TaskDispatchIntent intent;
    intent.claim = {claimed->task.id, claimed->task.stream, first.guard.epoch,
                    claimed->generation, claimed->task.attempt};
    intent.supplier = "cancel-test";
    intent.effect_key = "cancel-effect";
    intent.supplier_supports_idempotency = true;
    const auto dispatched = store->begin_dispatch(intent);
    REQUIRE(dispatched.observation == TaskBoundaryObservation::confirmed);

    CancelCommandRequest second_cancel = cancel;
    second_cancel.key = second.identity.key;
    require_error(store->cancel_command(second_cancel), "cell.command_in_flight");
    require_pending(*f, second, 1, 3);
    auto denied = second_cancel;
    denied.required_permissions = 8;
    require_error(store->cancel_command(denied), "cell.permission_denied");
    auto stale = second_cancel;
    stale.owner_epoch = OwnerEpoch{first.guard.epoch.value + 1};
    require_error(store->cancel_command(stale), "cell.stale_owner");
    auto untouched = sql(f->conn,
        "SELECT r.state::text, t.state::text, (SELECT count(*) FROM oly_cell.task_attempts a "
        "WHERE a.tenant_id=t.tenant_id AND a.task_id=t.task_id) FROM oly_cell.receipts r JOIN "
        "oly_cell.tasks t ON t.tenant_id=r.tenant_id AND t.stream_id=r.stream_id "
        "AND t.origin_principal_id=r.principal_id AND t.origin_action=r.action "
        "AND t.origin_command_id=r.command_id WHERE r.tenant_id=$1 AND r.stream_id=$2 "
        "AND r.principal_id=$3 AND r.action=$4 AND r.command_id=$5", command_key(second.identity.key));
    REQUIRE(PQntuples(untouched) == 1);
    REQUIRE(text(untouched, 0, 0) == "accepted");
    REQUIRE(text(untouched, 0, 1) == "dispatching");
    REQUIRE(integer(untouched, 0, 2) == 1);
}

TEST_CASE("PostgreSQL task result installation replays denied and failed terminal results",
          "[integration][cell_pg][task_result_installation][cancel]") {
    auto f = open_fixture();
    auto request = seed(*f);
    request.task = AdmissionRequest::TaskAdmission{f->next_id<TaskId>(), request.now, std::nullopt, 1,
                                                   {std::byte{0xff}}};
    configure(*f, request, 2, 100);
    auto store = open_store(*f, true);
    require_receipt(store->admit(request), false);
    auto claims = store->claim_due(request.guard.partition, request.guard.epoch,
                                   UnixMillis{f->now + 1000},
                                   UnixMillis{f->now + 61000}, 64);
    REQUIRE(claims);
    const TaskClaim* claimed = nullptr;
    for (const auto& claim : *claims)
        if (claim.task.id == request.task->task &&
            claim.task.stream == request.identity.key.resource)
            claimed = &claim;
    REQUIRE(claimed != nullptr);
    CommandState state = CommandState::denied;
    SECTION("denied") { state = CommandState::denied; }
    SECTION("failed") { state = CommandState::failed; }
    CommitBatch batch;
    batch.identity = request.identity;
    batch.digest = request.digest;
    batch.guard = request.guard;
    batch.now = request.now;
    batch.terminal_state = state;
    batch.result_code = "rejected";
    batch.result = {std::byte{0x55}, std::byte{0x00}};
    batch.retain_until = UnixMillis{request.now.value + 86400000};
    const auto installed = store->install_result(batch, request.task->task, claimed->generation);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(installed));
    const auto& first = std::get<ConfirmedReceipt>(installed);
    REQUIRE_FALSE(first.replayed);
    REQUIRE(first.receipt.state == state);
    REQUIRE(first.receipt.result == batch.result);
    require_pending(*f, request, 0, 0);

    const auto replay = store->install_result(batch, request.task->task, claimed->generation);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(replay));
    const auto& repeated = std::get<ConfirmedReceipt>(replay);
    REQUIRE(repeated.replayed);
    REQUIRE(repeated.receipt.state == state);
    REQUIRE(repeated.receipt.terminal_at == first.receipt.terminal_at);
    REQUIRE(repeated.receipt.result == batch.result);

    // Replay binds the command identity and digest; reconstructed batch fields are
    // not compared against the caller's copy.
    auto other = batch;
    other.result = {std::byte{0x99}};
    const auto reconstructed = store->install_result(other, request.task->task, claimed->generation);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(reconstructed));
    REQUIRE(std::get<ConfirmedReceipt>(reconstructed).replayed);
    REQUIRE(std::get<ConfirmedReceipt>(reconstructed).receipt.result == batch.result);
    REQUIRE(std::get<ConfirmedReceipt>(reconstructed).receipt.state == state);
}

TEST_CASE("PostgreSQL deadline expiry terminalizes undispatched work and marks effects",
          "[integration][cell_pg][admission_quota][expiry]") {
    auto f = open_fixture();

    SECTION("undispatched command expires once and remains failed on replay") {
        auto request = seed(*f);
        request.task = AdmissionRequest::TaskAdmission{f->next_id<TaskId>(), request.now,
                                                       std::nullopt, 1,
                                                       {std::byte{0xff}, std::byte{0xee}}};
        configure(*f, request, 1, 3);
        request.execution_deadline = UnixMillis{f->now - 1000};
        auto store = open_store(*f, true);
        require_receipt(store->admit(request), false);
        require_rows(*f, request, true);
        require_pending(*f, request, 1, 3);

        CommandExpiryRequest expiry{request.guard.partition, request.guard.epoch, 3600000, 8};
        for (const auto& invalid : {
                 CommandExpiryRequest{request.guard.partition, request.guard.epoch, 0, 8},
                 CommandExpiryRequest{request.guard.partition, request.guard.epoch, 3600000, 0},
                 CommandExpiryRequest{request.guard.partition, request.guard.epoch, 3600000, 65},
                 CommandExpiryRequest{PartitionId{virtual_partition_count}, request.guard.epoch,
                                      3600000, 8}}) {
            require_expiry_error(store->expire_due_commands(invalid), "cell.invalid_expiry");
        }
        auto stale = expiry;
        stale.owner_epoch = OwnerEpoch{expiry.owner_epoch.value + 1};
        require_expiry_error(store->expire_due_commands(stale), "cell.stale_owner");
        require_pending(*f, request, 1, 3);

        const auto report = require_expiry(store->expire_due_commands(expiry));
        REQUIRE(report.expired == 1);
        REQUIRE(report.reconciliation_marked == 0);
        REQUIRE(report.skipped == 0);
        require_pending(*f, request, 0, 0);

        auto rows = sql(f->conn,
            "SELECT r.state::text, r.result_code, r.terminal_at_ms IS NOT NULL, "
            "r.retain_until_ms, i.state::text, t.state::text, t.claim_until_ms IS NULL, "
            "(SELECT count(*) FROM oly_cell.task_attempts a WHERE a.tenant_id=t.tenant_id "
            "AND a.task_id=t.task_id), (SELECT count(*) FROM oly_cell.facts f2 "
            "WHERE f2.tenant_id=r.tenant_id AND f2.stream_id=r.stream_id) "
            "FROM oly_cell.receipts r JOIN oly_cell.inbox i "
            "ON i.tenant_id=r.tenant_id AND i.principal_id=r.principal_id "
            "AND i.stream_id=r.stream_id AND i.action=r.action AND i.command_id=r.command_id "
            "JOIN oly_cell.tasks t ON t.tenant_id=r.tenant_id AND t.stream_id=r.stream_id "
            "AND t.origin_principal_id=r.principal_id AND t.origin_action=r.action "
            "AND t.origin_command_id=r.command_id WHERE r.tenant_id=$1 AND r.stream_id=$2 "
            "AND r.principal_id=$3 AND r.action=$4 AND r.command_id=$5",
            command_key(request.identity.key));
        REQUIRE(PQntuples(rows) == 1);
        REQUIRE(text(rows, 0, 0) == "failed");
        REQUIRE(text(rows, 0, 1) == "deadline_exceeded");
        REQUIRE(text(rows, 0, 2) == "t");
        REQUIRE(integer(rows, 0, 3) > 0);
        REQUIRE(text(rows, 0, 4) == "failed");
        REQUIRE(text(rows, 0, 5) == "terminal");
        REQUIRE(text(rows, 0, 6) == "t");
        REQUIRE(integer(rows, 0, 7) == 0);
        REQUIRE(integer(rows, 0, 8) == 0);

        require_receipt(store->admit(request), true, CommandState::failed);
        require_pending(*f, request, 0, 0);
        const auto again = require_expiry(store->expire_due_commands(expiry));
        REQUIRE(again.expired == 0);
        REQUIRE(again.reconciliation_marked == 0);
    }

    SECTION("future episode scan skips commands until the database clock reaches their deadline") {
        auto request = seed(*f);
        request.task = AdmissionRequest::TaskAdmission{f->next_id<TaskId>(), request.now,
                                                       std::nullopt, 1, {std::byte{0xff}}};
        configure(*f, request, 1, 2);
        request.execution_deadline = UnixMillis{f->now + 60000};
        auto store = open_store(*f, true);
        require_receipt(store->admit(request), false);
        CommandExpiryRequest expiry{request.guard.partition, request.guard.epoch, 3600000, 8};
        const auto early = require_expiry(store->expire_due_commands(expiry));
        REQUIRE(early.expired == 0);
        REQUIRE(early.reconciliation_marked == 0);
        require_pending(*f, request, 1, 2);

        // Advance only the receipt's persisted deadline past the database clock;
        // execution_deadline_ms is mutable metadata, unlike identity/digest fields.
        auto args = command_key(request.identity.key);
        sql(f->conn, "UPDATE oly_cell.receipts SET execution_deadline_ms=oly_cell.wall_ms()-1 "
            "WHERE tenant_id=$1 AND stream_id=$2 AND principal_id=$3 AND action=$4 AND command_id=$5",
            args);
        const auto due = require_expiry(store->expire_due_commands(expiry));
        REQUIRE(due.expired == 1);
        require_pending(*f, request, 0, 0);
    }

    SECTION("attempt evidence marks reconciliation and retains occupancy") {
        auto request = seed(*f);
        request.task = AdmissionRequest::TaskAdmission{f->next_id<TaskId>(), request.now,
                                                       std::nullopt, 1,
                                                       {std::byte{0xcc}, std::byte{0xdd}}};
        configure(*f, request, 1, 3);
        request.execution_deadline = UnixMillis{f->now + 60000};
        auto store = open_store(*f, true);
        require_receipt(store->admit(request), false);
        require_pending(*f, request, 1, 3);
        auto claims = store->claim_due(request.guard.partition, request.guard.epoch,
                                       UnixMillis{f->now + 1000},
                                       UnixMillis{f->now + 61000}, 64);
        REQUIRE(claims);
        const TaskClaim* claimed = nullptr;
        for (const auto& claim : *claims)
            if (claim.task.id == request.task->task &&
                claim.task.stream == request.identity.key.resource) claimed = &claim;
        REQUIRE(claimed != nullptr);
        TaskDispatchIntent intent;
        intent.claim = {claimed->task.id, claimed->task.stream, request.guard.epoch,
                        claimed->generation, claimed->task.attempt};
        intent.supplier = "expiry-test";
        intent.effect_key = "expiry-effect";
        intent.supplier_supports_idempotency = true;
        const auto dispatched = store->begin_dispatch(intent);
        REQUIRE(dispatched.observation == TaskBoundaryObservation::confirmed);
        auto args = command_key(request.identity.key);
        sql(f->conn, "UPDATE oly_cell.receipts SET execution_deadline_ms=oly_cell.wall_ms()-1 "
            "WHERE tenant_id=$1 AND stream_id=$2 AND principal_id=$3 AND action=$4 AND command_id=$5",
            args);

        CommandExpiryRequest expiry{request.guard.partition, request.guard.epoch, 3600000, 8};
        const auto report = require_expiry(store->expire_due_commands(expiry));
        REQUIRE(report.expired == 0);
        REQUIRE(report.reconciliation_marked == 1);
        REQUIRE(report.skipped == 0);
        require_pending(*f, request, 1, 3);
        auto row = sql(f->conn,
            "SELECT r.state::text, r.reconciliation_pending, t.state::text, "
            "(SELECT count(*) FROM oly_cell.task_attempts a WHERE a.tenant_id=t.tenant_id "
            "AND a.task_id=t.task_id) FROM oly_cell.receipts r JOIN oly_cell.tasks t "
            "ON t.tenant_id=r.tenant_id AND t.stream_id=r.stream_id "
            "AND t.origin_principal_id=r.principal_id AND t.origin_action=r.action "
            "AND t.origin_command_id=r.command_id WHERE r.tenant_id=$1 AND r.stream_id=$2 "
            "AND r.principal_id=$3 AND r.action=$4 AND r.command_id=$5", args);
        REQUIRE(PQntuples(row) == 1);
        REQUIRE(text(row, 0, 0) == "accepted");
        REQUIRE(text(row, 0, 1) == "t");
        REQUIRE(text(row, 0, 2) == "dispatching");
        REQUIRE(integer(row, 0, 3) == 1);
        const auto again = require_expiry(store->expire_due_commands(expiry));
        REQUIRE(again.expired == 0);
        REQUIRE(again.reconciliation_marked == 0);
        require_pending(*f, request, 1, 3);

        CancelCommandRequest cancel;
        cancel.key = request.identity.key;
        cancel.actor = request.identity.key.principal;
        cancel.owner_epoch = request.guard.epoch;
        cancel.required_permissions = 2;
        cancel.retention_ms = 3600000;
        require_error(store->cancel_command(cancel), "cell.command_hold");
    }

    SECTION("bounded scans make progress one command per call") {
        auto first = seed(*f);
        first.task = AdmissionRequest::TaskAdmission{f->next_id<TaskId>(), first.now,
                                                     std::nullopt, 1, {std::byte{0xaa}}};
        configure(*f, first, 2, 4);
        first.execution_deadline = UnixMillis{f->now - 2000};
        auto second = next_command(*f, first);
        second.task = AdmissionRequest::TaskAdmission{f->next_id<TaskId>(), second.now,
                                                      std::nullopt, 1, {std::byte{0xbb}}};
        second.execution_deadline = UnixMillis{f->now - 1000};
        auto store = open_store(*f, true);
        require_receipt(store->admit(first), false);
        require_receipt(store->admit(second), false);
        require_pending(*f, first, 2, 4);
        CommandExpiryRequest expiry{first.guard.partition, first.guard.epoch, 3600000, 1};
        const auto one = require_expiry(store->expire_due_commands(expiry));
        REQUIRE(one.expired == 1);
        require_pending(*f, first, 1, 2);
        const auto two = require_expiry(store->expire_due_commands(expiry));
        REQUIRE(two.expired == 1);
        require_pending(*f, first, 0, 0);
        const auto done = require_expiry(store->expire_due_commands(expiry));
        REQUIRE(done.expired == 0);
    }
}
