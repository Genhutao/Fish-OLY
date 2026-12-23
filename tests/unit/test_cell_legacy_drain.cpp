// Real PostgreSQL legacy backlog drain: bounded, idempotent, evidence-preserving.
#include "support/world_pg_fixture.hpp"

#include <oly/cell_pg/postgres_store.hpp>
#include <oly/core/hash.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::cell;
using namespace oly::test::cell_pg;
namespace wp = oly::test::world_pg;

namespace {

std::unique_ptr<PostgresCellStore> open_fixture_store(const Fixture& fixture) {
    PostgresStoreOptions options;
    options.connection_string = fixture.dsn;
    auto opened = PostgresCellStore::open(std::move(options));
    REQUIRE(opened);
    return std::move(*opened);
}

std::string id_hex(std::span<const std::byte> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        const auto value = std::to_integer<unsigned>(byte);
        out.push_back(digits[value >> 4]);
        out.push_back(digits[value & 15]);
    }
    return out;
}

void seed_stream(Fixture& fixture, const StreamKey& stream, PrincipalId principal) {
    Args head;
    head.id(stream.tenant);
    head.id(stream.stream);
    head.integer(partition_for(stream).value);
    sql(fixture.conn,
        "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
        "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) "
        "VALUES ($1,$2,$3,0,0,0,1,'active',1,''::bytea)", head);
    Args acl;
    acl.id(stream.tenant);
    acl.id(stream.stream);
    acl.id(principal);
    sql(fixture.conn,
        "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
        "VALUES ($1,$2,$3,7,1)", acl);
}

AdmissionRequest make_admission(Fixture& fixture, const StreamKey& stream, OwnerEpoch epoch,
                                PrincipalId principal, bool with_task = false,
                                bool with_deadline = false) {
    AdmissionRequest request;
    request.identity.key = {stream, principal, "drain.admit", fixture.next_id<CommandId>()};
    request.identity.issuer_generation = Generation{1};
    request.identity.issued_at = UnixMillis{fixture.now - 1000};
    request.identity.admission_until = UnixMillis{fixture.now + 600000};
    request.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x41}});
    request.canonical_input = {};
    request.digest = {request_digest_version, sha256(request.canonical_input)};
    request.guard = {partition_for(stream), epoch,
                     {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 2};
    request.now = UnixMillis{fixture.now};
    if (with_deadline) request.execution_deadline = UnixMillis{fixture.now + 60000};
    if (with_task) {
        request.task = AdmissionRequest::TaskAdmission{fixture.next_id<TaskId>(),
                                                       UnixMillis{fixture.now},
                                                       std::nullopt, 1, {std::byte{0x11}}};
    }
    return request;
}

void admit_pending(PostgresCellStore& store, const AdmissionRequest& request) {
    auto outcome = store.admit(request);
    if (const auto* failure = std::get_if<NotCommitted>(&outcome)) FAIL(failure->reason.code);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(outcome));
    REQUIRE_FALSE(std::get<ConfirmedReceipt>(outcome).replayed);
}

std::int64_t db_now(Fixture& fixture) {
    auto rows = sql(fixture.conn, "SELECT oly_cell.wall_ms()");
    REQUIRE(PQntuples(rows) == 1);
    return integer(rows, 0, 0);
}

LegacyBacklogDrainRequest drain_request(Fixture& fixture, const AdmissionRequest& admission,
                                        std::int64_t before_ms, std::uint32_t limit = 8) {
    return LegacyBacklogDrainRequest{admission.identity.key.resource.tenant,
                                     admission.guard.partition,
                                     admission.guard.epoch,
                                     fixture.next_id<CommandId>(), before_ms, 3600000, limit};
}

LegacyBacklogDrainRequest drain_request(Fixture& fixture, TenantId tenant,
                                        PartitionId partition, OwnerEpoch epoch,
                                        std::int64_t before_ms) {
    return LegacyBacklogDrainRequest{tenant, partition, epoch,
                                     fixture.next_id<CommandId>(), before_ms, 3600000, 8};
}

Args command_args(const CommandKey& key) {
    Args args;
    args.id(key.resource.tenant);
    args.id(key.resource.stream);
    args.id(key.principal);
    args.add(key.action);
    args.id(key.command);
    return args;
}

std::string receipt_state(Fixture& fixture, const CommandKey& key) {
    auto rows = sql(fixture.conn,
        "SELECT r.state::text, r.result_code, r.terminal_at_ms IS NOT NULL, "
        "i.state::text FROM oly_cell.receipts r JOIN oly_cell.inbox i "
        "ON i.tenant_id=r.tenant_id AND i.principal_id=r.principal_id "
        "AND i.stream_id=r.stream_id AND i.action=r.action AND i.command_id=r.command_id "
        "WHERE r.tenant_id=$1 AND r.stream_id=$2 AND r.principal_id=$3 AND r.action=$4 "
        "AND r.command_id=$5", command_args(key));
    REQUIRE(PQntuples(rows) == 1);
    return text(rows, 0, 0) + "|" + text(rows, 0, 1) + "|" + text(rows, 0, 2) + "|" +
           text(rows, 0, 3);
}

void require_drain_rejected(const LegacyBacklogDrainOutcome& outcome, std::string_view code) {
    const auto* failure = std::get_if<NotCommitted>(&outcome);
    REQUIRE(failure != nullptr);
    REQUIRE(failure->reason.code == code);
}

LegacyBacklogDrainReport require_drain(const LegacyBacklogDrainOutcome& outcome) {
    if (const auto* failure = std::get_if<NotCommitted>(&outcome)) {
        FAIL(failure->reason.code + ": " + failure->reason.message);
    }
    const auto* report = std::get_if<LegacyBacklogDrainReport>(&outcome);
    REQUIRE(report != nullptr);
    return *report;
}

} // namespace

TEST_CASE("PostgreSQL legacy backlog drain validates scope before touching facts",
          "[integration][cell_pg][legacy_drain]") {
    auto fixture = wp::open_world_fixture();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto store = open_fixture_store(*fixture);
    const auto stream = fixture->next_unassigned_stream();
    const auto authority = fixture->seed(stream);
    const auto principal = fixture->next_id<PrincipalId>();

    const auto request = drain_request(*fixture, stream.tenant,
                                       partition_for(stream), authority.epoch, 1000);
    require_drain_rejected(store->drain_legacy_backlog(
        LegacyBacklogDrainRequest{TenantId{}, request.partition, request.owner_epoch,
                                  request.command, request.before_ms, request.retention_ms,
                                  request.limit}), "cell.invalid_legacy_drain");
    require_drain_rejected(store->drain_legacy_backlog(
        LegacyBacklogDrainRequest{request.tenant, request.partition, request.owner_epoch,
                                  CommandId{}, request.before_ms, request.retention_ms,
                                  request.limit}), "cell.invalid_legacy_drain");
    require_drain_rejected(store->drain_legacy_backlog(
        LegacyBacklogDrainRequest{request.tenant, PartitionId{virtual_partition_count},
                                  request.owner_epoch, request.command, request.before_ms,
                                  request.retention_ms, request.limit}),
        "cell.invalid_legacy_drain");
    require_drain_rejected(store->drain_legacy_backlog(
        LegacyBacklogDrainRequest{request.tenant, request.partition, OwnerEpoch{0},
                                  request.command, request.before_ms, request.retention_ms,
                                  request.limit}), "cell.invalid_legacy_drain");
    require_drain_rejected(store->drain_legacy_backlog(
        LegacyBacklogDrainRequest{request.tenant, request.partition, request.owner_epoch,
                                  request.command, -1, request.retention_ms, request.limit}),
        "cell.invalid_legacy_drain");
    for (const auto retention : {0ll, max_legacy_drain_retention_ms + 1}) {
        require_drain_rejected(store->drain_legacy_backlog(
            LegacyBacklogDrainRequest{request.tenant, request.partition, request.owner_epoch,
                                      request.command, request.before_ms, retention,
                                      request.limit}), "cell.invalid_legacy_drain");
    }
    for (const auto limit : {0u, max_legacy_drain_limit + 1}) {
        require_drain_rejected(store->drain_legacy_backlog(
            LegacyBacklogDrainRequest{request.tenant, request.partition, request.owner_epoch,
                                      request.command, request.before_ms, request.retention_ms,
                                      limit}), "cell.invalid_legacy_drain");
    }

    auto stale = request;
    stale.owner_epoch = OwnerEpoch{request.owner_epoch.value + 1};
    require_drain_rejected(store->drain_legacy_backlog(stale), "cell.stale_owner");

    auto future = request;
    future.before_ms = db_now(*fixture) + 60000;
    require_drain_rejected(store->drain_legacy_backlog(future), "cell.invalid_legacy_drain");

    auto missing = request;
    missing.tenant = stream.tenant;
    missing.partition = partition_for(fixture->next_unassigned_stream());
    require_drain_rejected(store->drain_legacy_backlog(missing), "cell.partition_missing");

    // No receipt was touched and no claim row was left behind.
    auto claims = sql(fixture->conn,
        "SELECT count(*) FROM oly_cell.admission_backlog_drain_commands WHERE tenant_id=$1",
        ([&] {
            Args args;
            args.id(stream.tenant);
            return args;
        })());
    REQUIRE(integer(claims, 0, 0) == 0);
    (void)principal;
}

TEST_CASE("PostgreSQL legacy backlog drain terminalizes evidence-free undated unmetered commands",
          "[integration][cell_pg][legacy_drain]") {
    auto fixture = wp::open_world_fixture();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto store = open_fixture_store(*fixture);
    const auto stream = fixture->next_unassigned_stream();
    const auto authority = fixture->seed(stream);
    const auto principal = fixture->next_id<PrincipalId>();
    seed_stream(*fixture, stream, principal);
    const auto admission = make_admission(*fixture, stream, authority.epoch, principal);
    admit_pending(*store, admission);
    REQUIRE(receipt_state(*fixture, admission.identity.key) == "accepted||f|accepted");

    // Deadline-bearing commands are not legacy drain targets.
    const auto dated_stream = fixture->next_unassigned_stream();
    const auto dated_authority = fixture->seed(dated_stream);
    const auto dated_principal = fixture->next_id<PrincipalId>();
    seed_stream(*fixture, dated_stream, dated_principal);
    const auto dated =
        make_admission(*fixture, dated_stream, dated_authority.epoch, dated_principal,
                       false, true);
    admit_pending(*store, dated);

    // Audit counts the unmetered pending receipt before the drain.
    const auto before_audit =
        store->audit_admission_accounts(stream.tenant, partition_for(stream));
    REQUIRE(before_audit);
    REQUIRE(before_audit->unmetered_pending_receipts == 1);
    REQUIRE(before_audit->unmetered_pending_input_bytes == 0);
    REQUIRE(before_audit->clean());

    auto request = drain_request(*fixture, admission, db_now(*fixture));
    request.limit = 1;
    // before_ms cutoff excludes the receipt accepted later than the boundary.
    auto cutoff = request;
    cutoff.command = fixture->next_id<CommandId>();
    cutoff.before_ms = 0;
    const auto none = require_drain(store->drain_legacy_backlog(cutoff));
    REQUIRE(none.scanned == 0);
    REQUIRE(none.drained == 0);
    REQUIRE_FALSE(none.replayed);
    REQUIRE(receipt_state(*fixture, admission.identity.key) == "accepted||f|accepted");

    const auto report = require_drain(store->drain_legacy_backlog(request));
    REQUIRE_FALSE(report.replayed);
    REQUIRE(report.scanned == 1);
    REQUIRE(report.drained == 1);
    REQUIRE(report.skipped == 0);
    REQUIRE(report.skipped_evidence == 0);
    REQUIRE(report.deferred == 0);
    REQUIRE(receipt_state(*fixture, admission.identity.key) == "failed|legacy_drained|t|failed");
    // The dated control receipt is untouched; no facts were fabricated or deleted.
    REQUIRE(receipt_state(*fixture, dated.identity.key) == "accepted||f|accepted");
    auto facts = sql(fixture->conn,
        "SELECT count(*) FROM oly_cell.facts WHERE tenant_id=$1 AND stream_id=$2",
        ([&] {
            Args args;
            args.id(stream.tenant);
            args.id(stream.stream);
            return args;
        })());
    REQUIRE(integer(facts, 0, 0) == 0);

    // Audit no longer reports the drained receipt as pending.
    const auto after_audit =
        store->audit_admission_accounts(stream.tenant, partition_for(stream));
    REQUIRE(after_audit);
    REQUIRE(after_audit->unmetered_pending_receipts == 0);
    REQUIRE(after_audit->clean());

    // Exact replay returns the stored counts without rescanning or re-draining.
    const auto replay = require_drain(store->drain_legacy_backlog(request));
    REQUIRE(replay.replayed);
    REQUIRE(replay.scanned == report.scanned);
    REQUIRE(replay.drained == report.drained);
    REQUIRE(replay.skipped_evidence == report.skipped_evidence);
    REQUIRE(replay.skipped == report.skipped);
    REQUIRE(replay.deferred == report.deferred);

    // Same command with different parameters is an identity conflict.
    auto conflict = request;
    conflict.limit = 2;
    require_drain_rejected(store->drain_legacy_backlog(conflict), "cell.identity_conflict");

    // The completed claim is immutable evidence: direct UPDATE/DELETE/TRUNCATE are rejected.
    const auto command_hex = id_hex(request.command.bytes());
    const auto scope = "tenant_id=decode('" + id_hex(stream.tenant.bytes()) + "','hex') AND "
                       "partition_id=" + std::to_string(partition_for(stream).value) +
                       " AND command_id=decode('" + command_hex + "','hex')";
    wp::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.admission_backlog_drain_commands SET completed=false WHERE " + scope + ";",
        "cell.admission_drain_immutable");
    wp::expect_sql_error(fixture->conn,
        "DELETE FROM oly_cell.admission_backlog_drain_commands WHERE " + scope + ";",
        "cell.admission_drain_immutable");
    wp::expect_sql_error(fixture->conn,
        "TRUNCATE oly_cell.admission_backlog_drain_commands;",
        "cell.admission_drain_truncate_denied");
}

TEST_CASE("PostgreSQL legacy backlog drain bounds batches and defers remaining work",
          "[integration][cell_pg][legacy_drain]") {
    auto fixture = wp::open_world_fixture();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto store = open_fixture_store(*fixture);
    const auto stream = fixture->next_unassigned_stream();
    const auto authority = fixture->seed(stream);
    const auto principal = fixture->next_id<PrincipalId>();
    seed_stream(*fixture, stream, principal);
    const auto first = make_admission(*fixture, stream, authority.epoch, principal);
    const auto second = make_admission(*fixture, stream, authority.epoch, principal);
    admit_pending(*store, first);
    admit_pending(*store, second);

    auto request = drain_request(*fixture, first, db_now(*fixture), 1);
    const auto one = require_drain(store->drain_legacy_backlog(request));
    REQUIRE(one.scanned == 2);
    REQUIRE(one.drained == 1);
    REQUIRE(one.deferred == 1);
    REQUIRE(one.skipped == 0);
    REQUIRE(one.skipped_evidence == 0);

    // Replaying the same command keeps the remaining eligible receipt untouched.
    const auto replay = require_drain(store->drain_legacy_backlog(request));
    REQUIRE(replay.replayed);
    REQUIRE(replay.drained == 1);
    REQUIRE(replay.deferred == 1);
    auto remaining = sql(fixture->conn,
        "SELECT count(*) FROM oly_cell.receipts WHERE tenant_id=$1 AND stream_id=$2 "
        "AND principal_id=$3 AND action='drain.admit' AND state='accepted'",
        ([&] {
            Args args;
            args.id(stream.tenant);
            args.id(stream.stream);
            args.id(principal);
            return args;
        })());
    REQUIRE(integer(remaining, 0, 0) == 1);

    request.command = fixture->next_id<CommandId>();
    const auto two = require_drain(store->drain_legacy_backlog(request));
    REQUIRE(two.scanned == 1);
    REQUIRE(two.drained == 1);
    REQUIRE(two.deferred == 0);
    REQUIRE(receipt_state(*fixture, first.identity.key) == "failed|legacy_drained|t|failed");
    REQUIRE(receipt_state(*fixture, second.identity.key) == "failed|legacy_drained|t|failed");
}

TEST_CASE("PostgreSQL legacy backlog drain preserves evidence and ignores metered commands",
          "[integration][cell_pg][legacy_drain]") {
    auto fixture = wp::open_world_fixture();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto store = open_fixture_store(*fixture);
    const auto stream = fixture->next_unassigned_stream();
    const auto authority = fixture->seed(stream);
    const auto principal = fixture->next_id<PrincipalId>();
    seed_stream(*fixture, stream, principal);

    // A legacy task admission with an outbox row has in-flight evidence: leave it intact.
    const auto blocked = make_admission(*fixture, stream, authority.epoch, principal, true);
    admit_pending(*store, blocked);
    {
        Args args;
        args.id(stream.tenant);
        args.id(fixture->next_id<OutboxId>());
        args.id(stream.stream);
        args.integer(partition_for(stream).value);
        args.id(principal);
        args.add(blocked.identity.key.action);
        args.id(blocked.identity.key.command);
        args.add("legacy-drain-evidence");
        sql(fixture->conn,
            "INSERT INTO oly_cell.outbox (tenant_id,outbox_id,stream_id,partition_id,"
            "origin_principal_id,origin_action,origin_command_id,generation,state,effect_key,"
            "payload) VALUES ($1,$2,$3,$4,$5,$6,$7,1,'pending',$8,''::bytea)", args);
    }
    // A legacy task admission without evidence is terminalized with its task and inbox.
    const auto drained = make_admission(*fixture, stream, authority.epoch, principal, true);
    admit_pending(*store, drained);

    // Metered commands (even without a deadline) are not part of the legacy backlog.
    {
        Args args;
        args.id(stream.tenant);
        args.integer(partition_for(stream).value);
        args.id(principal);
        sql(fixture->conn,
            "INSERT INTO oly_cell.admission_accounts "
            "(tenant_id,partition_id,principal_id,max_pending) VALUES ($1,$2,$3,4)", args);
    }
    const auto metered = make_admission(*fixture, stream, authority.epoch, principal);
    admit_pending(*store, metered);

    auto request = drain_request(*fixture, blocked, db_now(*fixture), 8);
    const auto report = require_drain(store->drain_legacy_backlog(request));
    REQUIRE(report.scanned == 2);
    REQUIRE(report.drained == 1);
    REQUIRE(report.skipped_evidence == 1);
    REQUIRE(report.skipped == 0);
    REQUIRE(report.deferred == 0);

    REQUIRE(receipt_state(*fixture, blocked.identity.key) == "accepted||f|accepted");
    REQUIRE(receipt_state(*fixture, drained.identity.key) == "failed|legacy_drained|t|failed");
    REQUIRE(receipt_state(*fixture, metered.identity.key) == "accepted||f|accepted");

    // The task without evidence became terminal; the evidence-bearing task and outbox survive.
    auto tasks = sql(fixture->conn,
        "SELECT t.origin_command_id=decode($4,'hex'), t.state::text, t.claim_until_ms IS NULL, "
        "(SELECT count(*) FROM oly_cell.task_attempts a WHERE a.tenant_id=t.tenant_id "
        "AND a.task_id=t.task_id) FROM oly_cell.tasks t WHERE t.tenant_id=$1 "
        "AND t.stream_id=$2 AND t.origin_principal_id=$3 ORDER BY t.origin_command_id",
        ([&] {
            Args args;
            args.id(stream.tenant);
            args.id(stream.stream);
            args.id(principal);
            args.add(id_hex(blocked.identity.key.command.bytes()));
            return args;
        })());
    REQUIRE(PQntuples(tasks) == 2);
    std::int64_t accepted_tasks = 0;
    std::int64_t terminal_tasks = 0;
    for (int row = 0; row < 2; ++row) {
        REQUIRE(integer(tasks, row, 3) == 0);
        const auto blocked_row = text(tasks, row, 0) == "t";
        const auto state = text(tasks, row, 1);
        if (blocked_row) {
            REQUIRE(state == "ready");
        } else {
            REQUIRE(state == "terminal");
            REQUIRE(text(tasks, row, 2) == "t");
            ++terminal_tasks;
        }
        if (state == "ready") ++accepted_tasks;
    }
    REQUIRE(terminal_tasks == 1);
    REQUIRE(accepted_tasks == 1);
    auto outbox = sql(fixture->conn,
        "SELECT count(*) FROM oly_cell.outbox WHERE tenant_id=$1 AND stream_id=$2 "
        "AND origin_principal_id=$3",
        ([&] {
            Args args;
            args.id(stream.tenant);
            args.id(stream.stream);
            args.id(principal);
            return args;
        })());
    REQUIRE(integer(outbox, 0, 0) == 1);

    // A fresh drain command does not re-drain the metered command or the evidence row.
    auto followup = request;
    followup.command = fixture->next_id<CommandId>();
    const auto again = require_drain(store->drain_legacy_backlog(followup));
    REQUIRE(again.scanned == 1);
    REQUIRE(again.drained == 0);
    REQUIRE(again.skipped_evidence == 1);
    REQUIRE(receipt_state(*fixture, blocked.identity.key) == "accepted||f|accepted");
    REQUIRE(receipt_state(*fixture, metered.identity.key) == "accepted||f|accepted");
}
