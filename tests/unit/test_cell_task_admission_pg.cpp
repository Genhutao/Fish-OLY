// Real PostgreSQL integration for atomic task admission: receipt + inbox + ready task
// commit in one transaction, and replays resolve the original task by its origin.
#include "support/cell_pg_fixture.hpp"
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/core/hash.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::cell;
using namespace oly::test::cell_pg;

namespace {
void apply_task_migrations(PGconn* conn) {
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization"}) {
        Args args;
        args.add(name);
        auto installed = sql(conn, "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate = $1",
                             args);
        if (PQntuples(installed) == 1) continue;
        std::ifstream file(std::string(root && *root ? root : ".") + "/schema/" + name + ".sql",
                           std::ios::binary);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file),
                                 std::istreambuf_iterator<char>()};
        PgResult result{PQexec(conn, script.c_str())};
        REQUIRE(static_cast<PGresult*>(result) != nullptr);
        INFO(PQresultErrorMessage(result));
        REQUIRE(PQresultStatus(result) == PGRES_COMMAND_OK);
    }
}

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const char c : text) bytes.push_back(static_cast<std::byte>(c));
    return bytes;
}

struct World {
    std::string dsn;
    StreamKey stream;
    PrincipalId principal;
    OwnerEpoch epoch;
    std::uint64_t permissions{7};
    CommandIdentity identity;
    RequestDigest digest;
    AdmissionRequest admission;
};

World seed(Fixture& f, std::string_view action = "task.admit") {
    apply_task_migrations(f.conn);
    World w;
    w.dsn = f.dsn;
    w.stream = {f.next_id<TenantId>(), f.next_id<StreamId>()};
    w.principal = f.next_id<PrincipalId>();
    const auto authority = f.seed(w.stream);
    w.epoch = authority.epoch;
    const auto partition = partition_for(w.stream);

    Args head;
    head.id(w.stream.tenant);
    head.id(w.stream.stream);
    head.integer(partition.value);
    sql(f.conn,
        "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
        "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) "
        "VALUES ($1,$2,$3,0,0,0,1,'active',1,''::bytea)",
        head);
    Args acl;
    acl.id(w.stream.tenant);
    acl.id(w.stream.stream);
    acl.id(w.principal);
    sql(f.conn,
        "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
        "VALUES ($1,$2,$3,7,1)",
        acl);

    w.identity.key = {w.stream, w.principal, std::string(action), f.next_id<CommandId>()};
    w.identity.issuer_generation = Generation{1};
    w.identity.issued_at = UnixMillis{f.now - 1000};
    w.identity.admission_until = UnixMillis{f.now + 60000};
    w.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x44}});
    w.digest = {1, sha256(std::vector<std::byte>{std::byte{0x45}})};

    w.admission.identity = w.identity;
    w.admission.digest = w.digest;
    w.admission.guard = {partition, w.epoch,
                         {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, w.permissions};
    w.admission.now = UnixMillis{f.now};
    w.admission.execution_deadline = UnixMillis{f.now + 30000};
    w.admission.canonical_input = {std::byte{0x46}};
    return w;
}

AdmissionRequest::TaskAdmission task_admission(TaskId task, std::int64_t ready_at,
                                               std::uint32_t schema,
                                               std::vector<std::byte> input,
                                               std::optional<TicketId> ticket = std::nullopt) {
    AdmissionRequest::TaskAdmission admission;
    admission.task = task;
    admission.ready_at = UnixMillis{ready_at};
    admission.ticket = ticket;
    admission.input_schema = schema;
    admission.input = std::move(input);
    return admission;
}

std::unique_ptr<PostgresCellStore> open_store(Fixture& f) {
    PostgresStoreOptions options;
    options.connection_string = f.dsn;
    auto opened = PostgresCellStore::open(std::move(options));
    REQUIRE(opened);
    return std::move(*opened);
}

struct DbTask {
    std::string state;
    std::int64_t generation{};
    std::int64_t attempt{};
    std::int64_t ready_at{};
    std::int64_t deadline{}; // -1 when NULL
    bool ticket_null{};
    std::int64_t input_schema{};
    std::int64_t input_bytes{};
    std::int64_t partition{};
};

DbTask read_task(Fixture& f, const StreamKey& stream, TaskId task) {
    Args args;
    args.id(stream.tenant);
    args.id(task);
    auto row = sql(f.conn,
                   "SELECT state::text, generation, attempt, ready_at_ms, "
                   "COALESCE(execution_deadline_ms, -1), ticket_id IS NULL, input_schema, "
                   "octet_length(input), partition_id FROM oly_cell.tasks "
                   "WHERE tenant_id = $1 AND task_id = $2",
                   args);
    REQUIRE(PQntuples(row) == 1);
    DbTask out;
    out.state = text(row, 0, 0);
    out.generation = integer(row, 0, 1);
    out.attempt = integer(row, 0, 2);
    out.ready_at = integer(row, 0, 3);
    out.deadline = integer(row, 0, 4);
    out.ticket_null = text(row, 0, 5) == "t";
    out.input_schema = integer(row, 0, 6);
    out.input_bytes = integer(row, 0, 7);
    out.partition = integer(row, 0, 8);
    return out;
}

bool task_has_origin(Fixture& f, const CommandIdentity& identity, TaskId task) {
    Args args;
    args.id(identity.key.resource.tenant);
    args.id(task);
    args.id(identity.key.principal);
    args.id(identity.key.resource.stream);
    args.add(identity.key.action);
    args.id(identity.key.command);
    auto row = sql(f.conn,
                   "SELECT origin_principal_id = $3::bytea, stream_id = $4::bytea, "
                   "origin_action = $5, origin_command_id = $6::bytea FROM oly_cell.tasks "
                   "WHERE tenant_id = $1 AND task_id = $2",
                   args);
    REQUIRE(PQntuples(row) == 1);
    return text(row, 0, 0) == "t" && text(row, 0, 1) == "t" && text(row, 0, 2) == "t" &&
           text(row, 0, 3) == "t";
}

std::int64_t count_tasks_for_origin(Fixture& f, const CommandIdentity& identity) {
    Args args;
    args.id(identity.key.resource.tenant);
    args.id(identity.key.principal);
    args.id(identity.key.resource.stream);
    args.add(identity.key.action);
    args.id(identity.key.command);
    auto row = sql(f.conn,
                   "SELECT count(*) FROM oly_cell.tasks WHERE tenant_id = $1 "
                   "AND origin_principal_id = $2 AND stream_id = $3 AND origin_action = $4 "
                   "AND origin_command_id = $5",
                   args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

std::int64_t count_task_id(Fixture& f, TenantId tenant, TaskId task) {
    Args args;
    args.id(tenant);
    args.id(task);
    auto row = sql(f.conn,
                   "SELECT count(*) FROM oly_cell.tasks WHERE tenant_id = $1 AND task_id = $2",
                   args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

std::int64_t count_receipts(Fixture& f, const CommandIdentity& identity) {
    Args args;
    args.id(identity.key.resource.tenant);
    args.id(identity.key.principal);
    args.id(identity.key.resource.stream);
    args.add(identity.key.action);
    args.id(identity.key.command);
    auto row = sql(f.conn,
                   "SELECT count(*) FROM oly_cell.receipts WHERE tenant_id = $1 "
                   "AND principal_id = $2 AND stream_id = $3 AND action = $4 AND command_id = $5",
                   args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

std::int64_t count_inbox(Fixture& f, const CommandIdentity& identity) {
    Args args;
    args.id(identity.key.resource.tenant);
    args.id(identity.key.principal);
    args.id(identity.key.resource.stream);
    args.add(identity.key.action);
    args.id(identity.key.command);
    auto row = sql(f.conn,
                   "SELECT count(*) FROM oly_cell.inbox WHERE tenant_id = $1 "
                   "AND principal_id = $2 AND stream_id = $3 AND action = $4 AND command_id = $5",
                   args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

const TaskClaim* find_claim(std::vector<TaskClaim>& claims, TaskId task) {
    for (const auto& claim : claims) {
        if (claim.task.id == task) return &claim;
    }
    return nullptr;
}

const NotCommitted* not_committed(const WriteOutcome& outcome) {
    return std::get_if<NotCommitted>(&outcome);
}
} // namespace

TEST_CASE("PostgreSQL task admission commits receipt, inbox and a ready task atomically",
          "[integration][cell_pg][task_admission]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed(*fixture);
    auto store = open_store(*fixture);
    const TaskId task = fixture->next_id<TaskId>();
    const auto input = bytes_of("versioned-task-input");

    AdmissionRequest request = world.admission;
    request.task = task_admission(task, fixture->now - 500, 7, input);
    auto outcome = store->admit(request);
    auto confirmed = std::get_if<ConfirmedReceipt>(&outcome);
    REQUIRE(confirmed != nullptr);
    REQUIRE_FALSE(confirmed->replayed);
    REQUIRE(confirmed->receipt.state == CommandState::accepted);
    REQUIRE(confirmed->receipt.digest == world.digest);
    REQUIRE(confirmed->task.has_value());

    const TaskRecord& admitted = *confirmed->task;
    REQUIRE(admitted.id == task);
    REQUIRE(admitted.stream == world.stream);
    REQUIRE(admitted.origin == world.identity.key.command);
    REQUIRE(admitted.state == TaskState::ready);
    REQUIRE(admitted.generation == Generation{1});
    REQUIRE(admitted.attempt == Attempt{0});
    REQUIRE(admitted.ready_at == UnixMillis{fixture->now - 500});
    REQUIRE(admitted.execution_deadline == world.admission.execution_deadline);
    REQUIRE_FALSE(admitted.ticket.has_value());
    REQUIRE(admitted.input == input);

    const auto counted_1 = count_receipts(*fixture, world.identity);
    REQUIRE(counted_1 == 1);
    const auto counted_2 = count_inbox(*fixture, world.identity);
    REQUIRE(counted_2 == 1);
    const auto row = read_task(*fixture, world.stream, task);
    REQUIRE(row.state == "ready");
    REQUIRE(row.generation == 1);
    REQUIRE(row.attempt == 0);
    REQUIRE(row.ready_at == fixture->now - 500);
    REQUIRE(row.deadline == world.admission.execution_deadline->value);
    REQUIRE(row.ticket_null);
    REQUIRE(row.input_schema == 7);
    REQUIRE(row.input_bytes == static_cast<std::int64_t>(input.size()));
    REQUIRE(row.partition == partition_for(world.stream).value);
    REQUIRE(task_has_origin(*fixture, world.identity, task));

    Args receipt;
    receipt.id(world.stream.tenant);
    receipt.id(world.principal);
    receipt.id(world.stream.stream);
    receipt.add(world.identity.key.action);
    receipt.id(world.identity.key.command);
    auto accepted = sql(fixture->conn,
                        "SELECT state::text FROM oly_cell.receipts "
                        "WHERE tenant_id = $1 AND principal_id = $2 AND stream_id = $3 "
                        "AND action = $4 AND command_id = $5",
                        receipt);
    REQUIRE(PQntuples(accepted) == 1);
    REQUIRE(text(accepted, 0, 0) == "accepted");

    auto inbox = sql(fixture->conn,
                     "SELECT state::text FROM oly_cell.inbox "
                     "WHERE tenant_id = $1 AND principal_id = $2 AND stream_id = $3 "
                     "AND action = $4 AND command_id = $5",
                     receipt);
    REQUIRE(PQntuples(inbox) == 1);
    REQUIRE(text(inbox, 0, 0) == "accepted");
}

TEST_CASE("PostgreSQL claim_due immediately leases an admitted ready task",
          "[integration][cell_pg][task_admission]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed(*fixture, "task.admit.claim");
    auto store = open_store(*fixture);
    const TaskId task = fixture->next_id<TaskId>();
    const auto input = bytes_of("claimable-input");

    AdmissionRequest request = world.admission;
    request.task = task_admission(task, fixture->now, 3, input);
    auto outcome = store->admit(request);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(outcome));

    auto claims = store->claim_due(partition_for(world.stream), world.epoch,
                                   UnixMillis{fixture->now}, UnixMillis{fixture->now + 60000}, 64);
    REQUIRE(claims);
    const TaskClaim* claim = find_claim(*claims, task);
    REQUIRE(claim != nullptr);
    REQUIRE(claim->task.id == task);
    REQUIRE(claim->task.stream == world.stream);
    REQUIRE(claim->task.origin == world.identity.key.command);
    REQUIRE(claim->task.state == TaskState::claimed);
    REQUIRE(claim->task.generation == Generation{2});
    REQUIRE(claim->task.attempt == Attempt{1});
    REQUIRE(claim->task.ready_at == UnixMillis{fixture->now});
    REQUIRE(claim->task.execution_deadline == world.admission.execution_deadline);
    REQUIRE_FALSE(claim->task.ticket.has_value());
    REQUIRE(claim->task.input == input);
    REQUIRE(claim->generation == Generation{2});
    REQUIRE(claim->claim_until == UnixMillis{fixture->now + 60000});

    const auto row = read_task(*fixture, world.stream, task);
    REQUIRE(row.state == "claimed");
    REQUIRE(row.generation == 2);
    REQUIRE(row.attempt == 1);

    auto again = store->claim_due(partition_for(world.stream), world.epoch,
                                  UnixMillis{fixture->now}, UnixMillis{fixture->now + 60000}, 64);
    REQUIRE(again);
    REQUIRE((*again).empty());
    REQUIRE(find_claim(*again, task) == nullptr);
}

TEST_CASE("PostgreSQL task admission replay ignores a different task id and keeps one task",
          "[integration][cell_pg][task_admission]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed(*fixture, "task.admit.replay");
    auto store = open_store(*fixture);
    const TaskId original = fixture->next_id<TaskId>();
    const TaskId replay_id = fixture->next_id<TaskId>();
    const auto original_input = bytes_of("original-input");
    const auto replay_input = bytes_of("replay-input");

    AdmissionRequest request = world.admission;
    request.task = task_admission(original, fixture->now - 1000, 2, original_input);
    auto outcome = store->admit(request);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(outcome));
    REQUIRE(std::get<ConfirmedReceipt>(outcome).task->id == original);

    AdmissionRequest replay = world.admission;
    replay.task = task_admission(replay_id, fixture->now - 2000, 9, replay_input);
    auto replayed = store->admit(replay);
    auto confirmed = std::get_if<ConfirmedReceipt>(&replayed);
    REQUIRE(confirmed != nullptr);
    REQUIRE(confirmed->replayed);
    REQUIRE(confirmed->receipt.state == CommandState::accepted);
    REQUIRE(confirmed->task.has_value());
    REQUIRE(confirmed->task->id == original);
    REQUIRE(confirmed->task->stream == world.stream);
    REQUIRE(confirmed->task->origin == world.identity.key.command);
    REQUIRE(confirmed->task->state == TaskState::ready);
    REQUIRE(confirmed->task->generation == Generation{1});
    REQUIRE(confirmed->task->attempt == Attempt{0});
    REQUIRE(confirmed->task->ready_at == UnixMillis{fixture->now - 1000});
    REQUIRE(confirmed->task->execution_deadline == world.admission.execution_deadline);
    REQUIRE_FALSE(confirmed->task->ticket.has_value());
    REQUIRE(confirmed->task->input == original_input);

    const auto counted_3 = count_tasks_for_origin(*fixture, world.identity);
    REQUIRE(counted_3 == 1);
    const auto counted_4 = count_task_id(*fixture, world.stream.tenant, original);
    REQUIRE(counted_4 == 1);
    const auto counted_5 = count_task_id(*fixture, world.stream.tenant, replay_id);
    REQUIRE(counted_5 == 0);
}

TEST_CASE("PostgreSQL task admission replay with a different digest is an identity conflict",
          "[integration][cell_pg][task_admission]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed(*fixture, "task.admit.digest");
    auto store = open_store(*fixture);
    const TaskId original = fixture->next_id<TaskId>();
    const TaskId other = fixture->next_id<TaskId>();

    AdmissionRequest request = world.admission;
    request.task = task_admission(original, fixture->now - 1000, 1, bytes_of("digest-original"));
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(store->admit(request)));

    AdmissionRequest replay = world.admission;
    replay.digest = {1, sha256(std::vector<std::byte>{std::byte{0x99}})};
    replay.task = task_admission(other, fixture->now - 1500, 4, bytes_of("digest-replay"));
    auto outcome = store->admit(replay);
    auto failure = not_committed(outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code == "cell.identity_conflict");

    const auto counted_6 = count_tasks_for_origin(*fixture, world.identity);
    REQUIRE(counted_6 == 1);
    const auto counted_7 = count_task_id(*fixture, world.stream.tenant, other);
    REQUIRE(counted_7 == 0);
}

TEST_CASE("PostgreSQL task-bearing replay of a receipt without a task fails closed",
          "[integration][cell_pg][task_admission]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed(*fixture, "task.admit.missing");
    auto store = open_store(*fixture);
    const TaskId missing = fixture->next_id<TaskId>();

    // The original admission intentionally carried no task.
    auto admitted = store->admit(world.admission);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(admitted));
    REQUIRE_FALSE(std::get<ConfirmedReceipt>(admitted).task.has_value());
    const auto counted_8 = count_tasks_for_origin(*fixture, world.identity);
    REQUIRE(counted_8 == 0);

    AdmissionRequest replay = world.admission;
    replay.task = task_admission(missing, fixture->now, 1, bytes_of("must-not-exist"));
    auto outcome = store->admit(replay);
    auto failure = not_committed(outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code == "cell.task_admission_missing");
    const auto counted_9 = count_tasks_for_origin(*fixture, world.identity);
    REQUIRE(counted_9 == 0);
    const auto counted_10 = count_task_id(*fixture, world.stream.tenant, missing);
    REQUIRE(counted_10 == 0);
    const auto counted_11 = count_receipts(*fixture, world.identity);
    REQUIRE(counted_11 == 1);
    const auto counted_12 = count_inbox(*fixture, world.identity);
    REQUIRE(counted_12 == 1);
}

TEST_CASE("PostgreSQL task id already owned by another origin is a task conflict",
          "[integration][cell_pg][task_admission]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed(*fixture, "task.admit.first");
    auto store = open_store(*fixture);
    const TaskId shared = fixture->next_id<TaskId>();

    AdmissionRequest first = world.admission;
    first.task = task_admission(shared, fixture->now, 1, bytes_of("first-origin"));
    auto admitted = store->admit(first);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(admitted));
    const auto counted_13 = count_tasks_for_origin(*fixture, world.identity);
    REQUIRE(counted_13 == 1);

    CommandIdentity second = world.identity;
    second.key.action = "task.admit.second";
    second.key.command = fixture->next_id<CommandId>();
    AdmissionRequest conflicting = world.admission;
    conflicting.identity = second;
    conflicting.task = task_admission(shared, fixture->now, 1, bytes_of("second-origin"));

    auto outcome = store->admit(conflicting);
    auto failure = not_committed(outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code == "cell.task_conflict");
    // The receipt and inbox inserts were rolled back with the rejected task row.
    const auto counted_14 = count_receipts(*fixture, second);
    REQUIRE(counted_14 == 0);
    const auto counted_15 = count_inbox(*fixture, second);
    REQUIRE(counted_15 == 0);
    const auto counted_16 = count_task_id(*fixture, world.stream.tenant, shared);
    REQUIRE(counted_16 == 1);
    REQUIRE(task_has_origin(*fixture, world.identity, shared));
}

TEST_CASE("PostgreSQL task admission replay rechecks current ACL and lifecycle",
          "[integration][cell_pg][task_admission]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed(*fixture, "task.admit.authority");
    auto store = open_store(*fixture);
    const TaskId original = fixture->next_id<TaskId>();
    AdmissionRequest request = world.admission;
    request.task = task_admission(original, fixture->now, 1, bytes_of("private-task-input"));
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(store->admit(request)));

    std::string expected_error;
    SECTION("revoked ACL rejects task-bearing replay") {
        fixture->set_acl(world.stream, world.principal, 0, 2);
        expected_error = "cell.permission_denied";
    }
    SECTION("remaining membership without all original permissions rejects replay") {
        fixture->set_acl(world.stream, world.principal, 1, 2);
        expected_error = "cell.permission_denied";
    }
    SECTION("frozen lifecycle rejects task-bearing replay") {
        Args freeze;
        freeze.id(world.stream.tenant);
        freeze.id(world.stream.stream);
        sql(fixture->conn, "UPDATE oly_cell.stream_heads SET lifecycle='frozen',"
            "state_revision=state_revision+1,policy_revision=policy_revision+1 "
            "WHERE tenant_id=$1 AND stream_id=$2", freeze);
        expected_error = "cell.lifecycle_denied";
    }

    AdmissionRequest replay = request;
    const TaskId replay_id = fixture->next_id<TaskId>();
    replay.task->task = replay_id;
    auto outcome = store->admit(replay);
    const auto* failure = not_committed(outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code == expected_error);
    const auto origin_tasks = count_tasks_for_origin(*fixture, world.identity);
    REQUIRE(origin_tasks == 1);
    const auto replay_tasks = count_task_id(*fixture, world.stream.tenant, replay_id);
    REQUIRE(replay_tasks == 0);
    const auto task = read_task(*fixture, world.stream, original);
    REQUIRE(task.state == "ready");
    REQUIRE(task.generation == 1);
    REQUIRE(task.attempt == 0);

    // Non-task receipt replay retains its existing behavior after the same authority change.
    replay.task.reset();
    auto receipt_only = store->admit(replay);
    const auto* confirmed = std::get_if<ConfirmedReceipt>(&receipt_only);
    REQUIRE(confirmed != nullptr);
    REQUIRE(confirmed->replayed);
    REQUIRE_FALSE(confirmed->task.has_value());
}

TEST_CASE("PostgreSQL task admission replay rejects multiple tasks for the same origin",
          "[integration][cell_pg][task_admission]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed(*fixture, "task.admit.ambiguous");
    auto store = open_store(*fixture);
    const TaskId original = fixture->next_id<TaskId>();
    AdmissionRequest request = world.admission;
    request.task = task_admission(original, fixture->now, 1, bytes_of("original-task"));
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(store->admit(request)));

    // Deliberately create a second task with the exact same origin and a different ready time.
    // Neither ready time nor task id can identify which task admission should return.
    const TaskId second = fixture->next_id<TaskId>();
    Args extra;
    extra.id(world.stream.tenant);
    extra.id(second);
    extra.id(original);
    sql(fixture->conn,
        "INSERT INTO oly_cell.tasks (tenant_id,task_id,stream_id,partition_id,"
        "origin_principal_id,origin_action,origin_command_id,ready_at_ms,input_schema,input) "
        "SELECT tenant_id,$2,stream_id,partition_id,origin_principal_id,origin_action,"
        "origin_command_id,ready_at_ms+1,input_schema,input FROM oly_cell.tasks "
        "WHERE tenant_id=$1 AND task_id=$3", extra);
    const auto before = count_tasks_for_origin(*fixture, world.identity);
    REQUIRE(before == 2);

    auto outcome = store->admit(request);
    const auto* failure = not_committed(outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code == "cell.task_admission_ambiguous");
    const auto after = count_tasks_for_origin(*fixture, world.identity);
    REQUIRE(after == 2);
}

TEST_CASE("PostgreSQL task admission bounds input schema to a positive signed integer",
          "[integration][cell_pg][task_admission]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed(*fixture, "task.admit.schema");
    auto store = open_store(*fixture);
    const TaskId task = fixture->next_id<TaskId>();
    const auto max_schema = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
    AdmissionRequest request = world.admission;
    request.task = task_admission(task, fixture->now, max_schema + 1, bytes_of("schema-bound"));

    SECTION("INT32_MAX plus one is rejected before narrowing") {}
    SECTION("UINT32_MAX is rejected before narrowing") {
        request.task->input_schema = std::numeric_limits<std::uint32_t>::max();
    }
    SECTION("zero remains invalid") {
        request.task->input_schema = 0;
    }
    auto outcome = store->admit(request);
    const auto* failure = not_committed(outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code == "cell.invalid_task");
    const auto receipts = count_receipts(*fixture, world.identity);
    REQUIRE(receipts == 0);
    const auto inbox = count_inbox(*fixture, world.identity);
    REQUIRE(inbox == 0);
    const auto tasks = count_task_id(*fixture, world.stream.tenant, task);
    REQUIRE(tasks == 0);

    request.task->input_schema = max_schema;
    auto admitted = store->admit(request);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(admitted));
    const auto row = read_task(*fixture, world.stream, task);
    REQUIRE(row.input_schema == std::numeric_limits<std::int32_t>::max());
}

TEST_CASE("PostgreSQL task admission rejects input above the 4 MiB bound",
          "[integration][cell_pg][task_admission]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed(*fixture, "task.admit.too.large");
    auto store = open_store(*fixture);
    const TaskId task = fixture->next_id<TaskId>();
    std::vector<std::byte> oversized(max_task_input_bytes + 1, std::byte{0x01});

    AdmissionRequest request = world.admission;
    request.task = task_admission(task, fixture->now, 1, std::move(oversized));
    auto outcome = store->admit(request);
    auto failure = not_committed(outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code == "cell.task_input_too_large");
    const auto counted_17 = count_receipts(*fixture, world.identity);
    REQUIRE(counted_17 == 0);
    const auto counted_18 = count_inbox(*fixture, world.identity);
    REQUIRE(counted_18 == 0);
    const auto counted_19 = count_task_id(*fixture, world.stream.tenant, task);
    REQUIRE(counted_19 == 0);
}
