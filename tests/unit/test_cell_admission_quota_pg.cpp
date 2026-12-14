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
                             "0011_task_successor_recovery_index", "0012_admission_quota"}) {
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

AdmissionRequest seed(Fixture& f) {
    const auto stream = f.next_unassigned_stream();
    const auto owner = f.seed(stream);
    const auto principal = f.next_id<PrincipalId>();
    seed_stream(f, stream, principal);
    AdmissionRequest request;
    request.identity.key = {stream, principal, "quota.admit", f.next_id<CommandId>()};
    request.identity.issuer_generation = Generation{1};
    request.identity.issued_at = UnixMillis{f.now - 1000};
    request.identity.admission_until = UnixMillis{f.now + 60000};
    request.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x41}});
    request.canonical_input = {std::byte{0x42}};
    request.digest = {request_digest_version, sha256(request.canonical_input)};
    request.guard = {partition_for(stream), owner.epoch,
                     {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 2};
    request.now = UnixMillis{f.now};
    return request;
}

AdmissionRequest next_command(Fixture& f, AdmissionRequest request) {
    request.identity.key.command = f.next_id<CommandId>();
    return request;
}

Args account_key(const AdmissionRequest& request) {
    Args args;
    args.id(request.identity.key.resource.tenant);
    args.integer(request.guard.partition.value);
    args.id(request.identity.key.principal);
    return args;
}

void require_pending(Fixture& f, const AdmissionRequest& request, std::int64_t expected) {
    auto row = sql(f.conn, "SELECT pending FROM oly_cell.admission_accounts WHERE tenant_id=$1 "
                   "AND partition_id=$2 AND principal_id=$3", account_key(request));
    REQUIRE(PQntuples(row) == 1);
    REQUIRE(integer(row, 0, 0) == expected);
}

void configure(Fixture& f, const AdmissionRequest& request, std::int64_t capacity = 1) {
    auto args = account_key(request);
    args.integer(capacity);
    sql(f.conn, "INSERT INTO oly_cell.admission_accounts "
        "(tenant_id,partition_id,principal_id,max_pending) VALUES ($1,$2,$3,$4)", args);
    require_pending(f, request, 0);
}

// nullopt means no admission rows should have survived the transaction.
void require_rows(Fixture& f, const AdmissionRequest& request, std::optional<bool> metered) {
    const auto& key = request.identity.key;
    Args args;
    args.id(key.resource.tenant);
    args.id(key.resource.stream);
    args.id(key.principal);
    args.add(key.action);
    args.id(key.command);
    auto rows = sql(f.conn,
        "SELECT (SELECT admission_metered FROM oly_cell.receipts WHERE tenant_id=$1 "
        "AND stream_id=$2 AND principal_id=$3 AND action=$4 AND command_id=$5), "
        "(SELECT count(*) FROM oly_cell.inbox WHERE tenant_id=$1 AND stream_id=$2 "
        "AND principal_id=$3 AND action=$4 AND command_id=$5), "
        "(SELECT count(*) FROM oly_cell.tasks WHERE tenant_id=$1 AND stream_id=$2 "
        "AND origin_principal_id=$3 AND origin_action=$4 AND origin_command_id=$5)", args);
    REQUIRE(PQntuples(rows) == 1);
    if (metered.has_value()) {
        REQUIRE(text(rows, 0, 0) == (*metered ? "t" : "f"));
    } else {
        REQUIRE(PQgetisnull(rows, 0, 0));
    }
    REQUIRE(integer(rows, 0, 1) == (metered.has_value() ? 1 : 0));
    REQUIRE(integer(rows, 0, 2) == (metered.has_value() && request.task ? 1 : 0));
}

void require_error(const WriteOutcome& outcome, std::string_view code) {
    const auto* failure = std::get_if<NotCommitted>(&outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code == code);
}

void require_receipt(const WriteOutcome& outcome, bool replayed,
                     CommandState state = CommandState::accepted) {
    if (const auto* failure = std::get_if<NotCommitted>(&outcome)) FAIL(failure->reason.code);
    const auto* confirmed = std::get_if<ConfirmedReceipt>(&outcome);
    REQUIRE(confirmed != nullptr);
    REQUIRE(confirmed->replayed == replayed);
    REQUIRE(confirmed->receipt.state == state);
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

TEST_CASE("PostgreSQL admission quota preserves replay and conflict precedence at capacity one",
          "[integration][cell_pg][admission_quota]") {
    auto f = open_fixture();
    const auto first = seed(*f);
    configure(*f, first);
    auto store = open_store(*f, true);
    require_receipt(store->admit(first), false);
    require_rows(*f, first, true);
    require_pending(*f, first, 1);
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
    require_pending(*f, first, 1);
}

TEST_CASE("PostgreSQL admission quota keeps pre-account receipts unmetered through completion",
          "[integration][cell_pg][admission_quota]") {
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
    require_pending(*f, current, 1);
    require_receipt(store->admit(old), true);
    require_receipt(store->commit(terminal(old, CommandState::committed)), false, CommandState::committed);
    require_rows(*f, old, false);
    require_pending(*f, current, 1);
    require_error(store->admit(next_command(*f, old)), "cell.admission_quota_exhausted");
}

TEST_CASE("PostgreSQL admission quota serializes the last slot across streams in one partition",
          "[integration][cell_pg][admission_quota]") {
    auto f = open_fixture();
    const auto first = seed(*f);
    auto second = next_command(*f, first);
    auto& other = second.identity.key.resource;
    // Find a real partition collision without changing the tenant, principal or owner.
    for (std::size_t i = 0; i < 1048576; ++i) {
        other.stream = f->next_id<StreamId>();
        if (other.stream != first.identity.key.resource.stream &&
            partition_for(other) == first.guard.partition) break;
    }
    REQUIRE(other.stream != first.identity.key.resource.stream);
    REQUIRE(partition_for(other) == first.guard.partition);
    seed_stream(*f, other, second.identity.key.principal);
    configure(*f, first);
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
    require_pending(*f, first, 1);
}

TEST_CASE("PostgreSQL admission quota rolls back the entire admission on task ID conflict",
          "[integration][cell_pg][admission_quota]") {
    auto f = open_fixture();
    auto first = seed(*f);
    first.task = AdmissionRequest::TaskAdmission{f->next_id<TaskId>(), first.now, std::nullopt, 1, {}};
    configure(*f, first, 2);
    auto store = open_store(*f, true);
    require_receipt(store->admit(first), false);
    require_pending(*f, first, 1);
    auto second = next_command(*f, first);
    require_error(store->admit(second), "cell.task_conflict");
    require_rows(*f, second, std::nullopt);
    require_rows(*f, first, true);
    require_pending(*f, first, 1);

    second.task->task = f->next_id<TaskId>();
    require_receipt(store->admit(second), false);
    require_rows(*f, second, true);
    require_pending(*f, first, 2);
}

TEST_CASE("PostgreSQL admission quota releases exactly once for each terminal state",
          "[integration][cell_pg][admission_quota]") {
    auto f = open_fixture();
    const auto first = seed(*f);
    configure(*f, first);
    auto store = open_store(*f, true);
    require_receipt(store->admit(first), false);
    require_pending(*f, first, 1);
    CommandState state = CommandState::committed;
    SECTION("committed") { state = CommandState::committed; }
    SECTION("denied") { state = CommandState::denied; }
    SECTION("cancelled") { state = CommandState::cancelled; }
    SECTION("failed") { state = CommandState::failed; }
    const auto batch = terminal(first, state);
    require_receipt(store->commit(batch), false, state);
    require_pending(*f, first, 0);
    require_rows(*f, first, true);

    // Refill before replay so even a decrement clamped at zero would be observable.
    const auto second = next_command(*f, first);
    require_receipt(store->admit(second), false);
    require_pending(*f, second, 1);
    require_receipt(store->commit(batch), true, state);
    require_receipt(store->admit(first), true, state);
    require_pending(*f, second, 1);
    require_error(store->admit(next_command(*f, first)), "cell.admission_quota_exhausted");
}
