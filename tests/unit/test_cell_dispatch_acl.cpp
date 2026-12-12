// Dispatch authorization regression tests use isolated tenants and no shared task scans.
#include "support/cell_pg_fixture.hpp"
#include <oly/cell_pg/postgres_store.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <fstream>
#include <iterator>
#include <limits>
#include <variant>

using namespace oly;
using namespace oly::cell;
using namespace oly::test::cell_pg;

namespace {

void apply_dispatch_migrations(PGconn* conn) {
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization"}) {
        Args args;
        args.add(name);
        auto installed = sql(conn,
            "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate = $1", args);
        if (PQntuples(installed) == 1) continue;
        const std::string path = std::string(root && *root ? root : ".") +
                                 "/schema/" + name + ".sql";
        std::ifstream file(path, std::ios::binary);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file),
                                 std::istreambuf_iterator<char>()};
        PgResult result{PQexec(conn, script.c_str())};
        REQUIRE(static_cast<PGresult*>(result) != nullptr);
        INFO(PQresultErrorMessage(result));
        REQUIRE(PQresultStatus(result) == PGRES_COMMAND_OK);
    }
}

struct DispatchWorld {
    std::unique_ptr<PostgresCellStore> store;
    StreamKey stream;
    PrincipalId principal;
    AdmissionRequest admission;
    TaskDispatchIntent intent;
};

DispatchWorld seed_dispatch(Fixture& fixture, bool legacy = false) {
    apply_dispatch_migrations(fixture.conn);
    DispatchWorld world;
    world.stream = {fixture.next_id<TenantId>(), fixture.next_id<StreamId>()};
    world.principal = fixture.next_id<PrincipalId>();
    const auto authority = fixture.seed(world.stream);
    const auto partition = partition_for(world.stream);
    Args scope;
    scope.id(world.stream.tenant);
    scope.id(world.stream.stream);
    scope.integer(partition.value);
    sql(fixture.conn,
        "INSERT INTO oly_cell.stream_heads (tenant_id, stream_id, partition_id, head_seq, "
        "state_revision, policy_revision, acl_revision, lifecycle, state_schema, current_state) "
        "VALUES ($1, $2, $3, 0, 0, 0, 1, 'active', 1, ''::bytea)", scope);
    Args acl;
    acl.id(world.stream.tenant);
    acl.id(world.stream.stream);
    acl.id(world.principal);
    sql(fixture.conn,
        "INSERT INTO oly_cell.acl (tenant_id, stream_id, principal_id, permissions, revision) "
        "VALUES ($1, $2, $3, 7, 1)", acl);
    PostgresStoreOptions options;
    options.connection_string = fixture.dsn;
    auto opened = PostgresCellStore::open(options);
    REQUIRE(opened);
    world.store = std::move(*opened);
    auto& admission = world.admission;
    admission.identity.key = {world.stream, world.principal, "dispatch.custom",
                              fixture.next_id<CommandId>()};
    admission.identity.issuer_generation = Generation{1};
    admission.identity.issued_at = UnixMillis{fixture.now - 1000};
    admission.identity.admission_until = UnixMillis{fixture.now + 60000};
    std::array<std::byte, 32> hash;
    hash.fill(std::byte{0x53});
    admission.identity.authentication = ContentId::from_bytes(hash);
    admission.digest = {1, ContentId::from_bytes(hash)};
    admission.guard = {partition, authority.epoch,
                       {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 6};
    admission.now = UnixMillis{fixture.now};
    // Arbitrary canonical bytes deliberately cannot reveal the original permission mask.
    admission.canonical_input = {std::byte{0xff}};
    auto accepted = world.store->admit(admission);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(accepted));

    if (legacy) {
        // Insert another historical-shaped receipt/inbox with NULL permissions. Never
        // update the admitted mask: migration 0003 forbids even NULL backfills.
        auto command = fixture.next_id<CommandId>();
        Args copy;
        copy.id(world.stream.tenant);
        copy.id(admission.identity.key.command);
        copy.id(command);
        sql(fixture.conn, "BEGIN");
        sql(fixture.conn,
            "INSERT INTO oly_cell.receipts (tenant_id, principal_id, stream_id, action, "
            "command_id, partition_id, identity_version, issuer_generation, issued_at_ms, "
            "admission_until_ms, identity_authentication, digest_version, request_digest, "
            "state, accepted_at_ms) SELECT tenant_id, principal_id, stream_id, action, $3, "
            "partition_id, identity_version, issuer_generation, issued_at_ms, admission_until_ms, "
            "identity_authentication, digest_version, request_digest, state, accepted_at_ms "
            "FROM oly_cell.receipts WHERE tenant_id = $1 AND command_id = $2", copy);
        sql(fixture.conn,
            "INSERT INTO oly_cell.inbox (tenant_id, principal_id, stream_id, action, command_id, "
            "ready_at_ms, input_schema, canonical_input) SELECT tenant_id, principal_id, stream_id, "
            "action, $3, ready_at_ms, input_schema, canonical_input FROM oly_cell.inbox "
            "WHERE tenant_id = $1 AND command_id = $2", copy);
        sql(fixture.conn, "COMMIT");
        admission.identity.key.command = command;
    }
    const auto task = fixture.next_id<TaskId>();
    Args task_args;
    task_args.id(world.stream.tenant);
    task_args.id(task);
    task_args.id(world.stream.stream);
    task_args.integer(partition.value);
    task_args.id(world.principal);
    task_args.add(admission.identity.key.action);
    task_args.id(admission.identity.key.command);
    sql(fixture.conn,
        "INSERT INTO oly_cell.tasks (tenant_id, task_id, stream_id, partition_id, "
        "origin_principal_id, origin_action, origin_command_id, ready_at_ms, input) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, oly_cell.wall_ms(), ''::bytea)", task_args);
    Args claim;
    claim.id(world.stream.tenant);
    claim.id(task);
    sql(fixture.conn,
        "UPDATE oly_cell.tasks SET state = 'claimed', generation = 2, attempt = 1, "
        "claim_until_ms = oly_cell.wall_ms() + 60000 WHERE tenant_id = $1 AND task_id = $2", claim);
    world.intent = {{task, world.stream, authority.epoch, Generation{2}, Attempt{1}},
                    "acl-test", task.str(), true};
    return world;
}

std::string boundary_state(Fixture& fixture, const DispatchWorld& world) {
    Args args;
    args.id(world.stream.tenant);
    args.id(world.intent.claim.task);
    auto row = sql(fixture.conn,
        "SELECT t.state::text, coalesce(a.external_request_state, '') FROM oly_cell.tasks t "
        "LEFT JOIN oly_cell.task_attempts a ON a.tenant_id = t.tenant_id AND a.task_id = t.task_id "
        "AND a.attempt = t.attempt WHERE t.tenant_id = $1 AND t.task_id = $2", args);
    REQUIRE(PQntuples(row) == 1);
    return text(row, 0, 0) + "/" + text(row, 0, 1);
}

} // namespace

TEST_CASE("Dispatch rechecks the full original permission mask", "[cell][pg][dispatch-acl]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    const auto permissions = GENERATE(0, 1, 2, 4, 6, 7);
    const auto phase = GENERATE(0, 1, 2); // before begin, before sent, sent replay
    auto world = seed_dispatch(*fixture);
    if (phase >= 1) {
        REQUIRE(world.store->begin_dispatch(world.intent).observation == TaskBoundaryObservation::confirmed);
    }
    if (phase == 2) {
        REQUIRE(world.store->confirm_dispatch_sent(world.intent).observation == TaskBoundaryObservation::confirmed);
    }
    const auto before = boundary_state(*fixture, world);
    fixture->set_acl(world.stream, world.principal, permissions, 2);
    auto outcome = phase == 0 ? world.store->begin_dispatch(world.intent)
                              : world.store->confirm_dispatch_sent(world.intent);
    if ((permissions & 6) == 6) {
        REQUIRE(outcome.observation == TaskBoundaryObservation::confirmed);
    } else {
        REQUIRE(outcome.observation == TaskBoundaryObservation::not_committed);
        REQUIRE(outcome.error.code == "cell.permission_denied");
        REQUIRE(boundary_state(*fixture, world) == before);
    }
}

TEST_CASE("Dispatch requires an active stream at both boundaries", "[cell][pg][dispatch-acl]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    const auto lifecycle = GENERATE("frozen", "archived");
    const auto phase = GENERATE(0, 1, 2); // include begin replay after intent persisted
    auto world = seed_dispatch(*fixture);
    if (phase != 0) {
        REQUIRE(world.store->begin_dispatch(world.intent).observation == TaskBoundaryObservation::confirmed);
    }
    const auto before = boundary_state(*fixture, world);
    Args args;
    args.id(world.stream.tenant);
    args.id(world.stream.stream);
    args.add(lifecycle);
    sql(fixture->conn,
        "UPDATE oly_cell.stream_heads SET lifecycle = $3::oly_cell.lifecycle, "
        "state_revision = state_revision + 1, policy_revision = policy_revision + 1 "
        "WHERE tenant_id = $1 AND stream_id = $2", args);
    auto outcome = phase == 1 ? world.store->confirm_dispatch_sent(world.intent)
                              : world.store->begin_dispatch(world.intent);
    REQUIRE(outcome.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(outcome.error.code == "cell.lifecycle_denied");
    REQUIRE(boundary_state(*fixture, world) == before);
}

TEST_CASE("Admission mask is persisted and bound to retries", "[cell][pg][dispatch-acl]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto world = seed_dispatch(*fixture);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(world.store->admit(world.admission)));
    world.admission.guard.required_permissions = 2;
    auto retry = world.store->admit(world.admission);
    REQUIRE(std::holds_alternative<NotCommitted>(retry));
    REQUIRE(std::get<NotCommitted>(retry).reason.code == "cell.identity_conflict");
}

TEST_CASE("Historical NULL admission masks preserve receipt replay without backfill", "[cell][pg][dispatch-acl]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    const bool committed = GENERATE(false, true);
    auto world = seed_dispatch(*fixture, true);
    Args receipt;
    receipt.id(world.stream.tenant);
    receipt.id(world.principal);
    receipt.id(world.stream.stream);
    receipt.add(world.admission.identity.key.action);
    receipt.id(world.admission.identity.key.command);
    const char* scope = "tenant_id = $1 AND principal_id = $2 AND stream_id = $3 "
                        "AND action = $4 AND command_id = $5";
    if (committed) {
        sql(fixture->conn, "BEGIN");
        const auto terminal = std::string("UPDATE oly_cell.receipts SET state = 'committed', ") +
            "terminal_at_ms = oly_cell.wall_ms(), retain_until_ms = oly_cell.wall_ms() + 60000 "
            "WHERE " + scope;
        sql(fixture->conn, terminal.c_str(), receipt);
        const auto inbox = std::string("UPDATE oly_cell.inbox SET state = 'committed' WHERE ") + scope;
        sql(fixture->conn, inbox.c_str(), receipt);
        sql(fixture->conn, "COMMIT");
    }
    // NULL remains compatible even when the caller supplies a different valid mask.
    for (const auto permissions : {6u, 2u}) {
        world.admission.guard.required_permissions = permissions;
        const auto replay = world.store->admit(world.admission);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(replay));
        const auto& confirmed = std::get<ConfirmedReceipt>(replay);
        REQUIRE(confirmed.replayed);
        REQUIRE(validate_retry(confirmed.receipt, world.admission.identity, world.admission.digest));
        REQUIRE(confirmed.receipt.digest == world.admission.digest);
        REQUIRE(confirmed.receipt.state == (committed ? CommandState::committed : CommandState::accepted));
    }
    const auto inspect = std::string("SELECT required_permissions IS NULL FROM oly_cell.receipts WHERE ") + scope;
    auto unchanged = sql(fixture->conn, inspect.c_str(), receipt);
    REQUIRE(PQntuples(unchanged) == 1);
    REQUIRE(text(unchanged, 0, 0) == "t");

    const auto backfill = std::string("UPDATE oly_cell.receipts SET required_permissions = 6 WHERE ") + scope;
    PgResult forbidden{PQexecParams(fixture->conn, backfill.c_str(),
        static_cast<int>(receipt.values.size()), nullptr, receipt.values.data(), nullptr, nullptr, 0)};
    REQUIRE(static_cast<PGresult*>(forbidden) != nullptr);
    REQUIRE(PQresultStatus(forbidden) == PGRES_FATAL_ERROR);
    REQUIRE(std::string(PQresultErrorMessage(forbidden)).find("immutable admission permissions") != std::string::npos);
    auto still_null = sql(fixture->conn, inspect.c_str(), receipt);
    REQUIRE(text(still_null, 0, 0) == "t");
    REQUIRE(world.store->begin_dispatch(world.intent).error.code == "cell.permission_denied");
}

TEST_CASE("Recovery ignores future caller time while the database lease is live", "[cell][pg][dispatch-acl][task_recover]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    const auto phase = GENERATE(0, 1, 2); // claimed, intent, sent
    auto world = seed_dispatch(*fixture);
    if (phase >= 1) {
        REQUIRE(world.store->begin_dispatch(world.intent).observation == TaskBoundaryObservation::confirmed);
    }
    if (phase == 2) {
        REQUIRE(world.store->confirm_dispatch_sent(world.intent).observation == TaskBoundaryObservation::confirmed);
    }
    const auto before = boundary_state(*fixture, world);
    Args task;
    task.id(world.stream.tenant);
    task.id(world.stream.stream);
    task.id(world.intent.claim.task);
    const char* snapshot =
        "SELECT generation, attempt, claim_until_ms FROM oly_cell.tasks "
        "WHERE tenant_id = $1 AND stream_id = $2 AND task_id = $3";
    auto lease = sql(fixture->conn, snapshot, task);
    REQUIRE(PQntuples(lease) == 1);
    auto recovered = world.store->recover_claim(world.intent.claim.task, world.stream,
        world.intent.claim.generation, UnixMillis{std::numeric_limits<std::int64_t>::max()});
    REQUIRE_FALSE(recovered);
    REQUIRE(recovered.error().code == "cell.claim_not_expired");
    REQUIRE(boundary_state(*fixture, world) == before);
    auto after = sql(fixture->conn, snapshot, task);
    REQUIRE(PQntuples(after) == 1);
    for (int column = 0; column < 3; ++column) {
        REQUIRE(integer(after, 0, column) == integer(lease, 0, column));
    }
}

TEST_CASE("Dispatch refuses historical receipts without admitted permissions", "[cell][pg][dispatch-acl]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto world = seed_dispatch(*fixture, true);
    auto outcome = world.store->begin_dispatch(world.intent);
    REQUIRE(outcome.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(outcome.error.code == "cell.permission_denied");
    REQUIRE(boundary_state(*fixture, world) == "claimed/");
}
