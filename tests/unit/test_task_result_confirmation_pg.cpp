// Authoritative READ of recorded installation; OLY_PG_DSN opts into a real test DB.
#include "support/cell_pg_fixture.hpp"
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/core/hash.hpp>
#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <iterator>
#include <variant>

using namespace oly;
using namespace oly::cell;
using namespace oly::cell_svc;
using namespace oly::test::cell_pg;

namespace {
void apply_confirmation_migrations(PGconn* conn) {
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization",
                             "0006_task_result_journal"}) {
        Args args;
        args.add(name);
        auto installed = sql(conn, "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate=$1", args);
        if (PQntuples(installed) == 1) continue;
        std::ifstream file(std::string(root && *root ? root : ".") + "/schema/" + name + ".sql",
                           std::ios::binary);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        PgResult result{PQexec(conn, script.c_str())};
        REQUIRE(static_cast<PGresult*>(result) != nullptr);
        INFO(PQresultErrorMessage(result));
        REQUIRE(PQresultStatus(result) == PGRES_COMMAND_OK);
    }
}

std::unique_ptr<PostgresCellStore> open_store(const Fixture& f) {
    PostgresStoreOptions options;
    options.connection_string = f.dsn;
    auto opened = PostgresCellStore::open(options);
    REQUIRE(opened);
    return std::move(*opened);
}

struct World {
    std::unique_ptr<PostgresCellStore> store;
    AdmissionRequest admission;
    TaskResultRecord record;
    CommitBatch pending;
};

World seed(Fixture& f) {
    apply_confirmation_migrations(f.conn);
    World w;
    const auto stream = f.next_unassigned_stream();
    const auto owner = f.seed(stream);
    const auto principal = f.next_id<PrincipalId>();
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
    w.store = open_store(f);
    auto& admission = w.admission;
    admission.identity.key = {stream, principal, "task.result.confirmation", f.next_id<CommandId>()};
    admission.identity.issuer_generation = Generation{1};
    admission.identity.issued_at = UnixMillis{f.now - 1000};
    admission.identity.admission_until = UnixMillis{f.now + 60000};
    admission.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x44}});
    admission.digest = {request_digest_version, sha256(std::vector<std::byte>{std::byte{0x45}})};
    admission.guard = {partition_for(stream), owner.epoch,
                       {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 6};
    admission.now = UnixMillis{f.now};
    admission.canonical_input = {std::byte{0x46}};
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->admit(admission)));
    const auto task = f.next_id<TaskId>();
    Args args;
    args.id(stream.tenant);
    args.id(task);
    args.id(stream.stream);
    args.integer(partition_for(stream).value);
    args.id(principal);
    args.add(admission.identity.key.action);
    args.id(admission.identity.key.command);
    sql(f.conn, "INSERT INTO oly_cell.tasks (tenant_id,task_id,stream_id,partition_id,"
        "origin_principal_id,origin_action,origin_command_id,ready_at_ms,input) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,oly_cell.wall_ms(),''::bytea)", args);
    Args claim;
    claim.id(stream.tenant);
    claim.id(task);
    sql(f.conn, "UPDATE oly_cell.tasks SET state='claimed',generation=2,attempt=1,"
        "claim_until_ms=oly_cell.wall_ms()+60000 WHERE tenant_id=$1 AND task_id=$2", claim);
    auto& batch = w.pending;
    batch.identity = admission.identity;
    batch.digest = admission.digest;
    batch.guard = admission.guard;
    batch.now = admission.now;
    batch.result_code = "external-ok";
    batch.result = {std::byte{0x5a}};
    batch.retain_until = UnixMillis{f.now + 86400000};

    TaskKnownResult known;
    known.claim.task.id = task;
    known.claim.task.stream = stream;
    known.claim.task.origin = admission.identity.key.command;
    known.claim.task.state = TaskState::claimed;
    known.claim.task.generation = Generation{2};
    known.claim.task.attempt = Attempt{1};
    known.claim.task.ready_at = UnixMillis{f.now};
    known.claim.generation = Generation{2};
    known.claim.claim_until = UnixMillis{f.now + 60000};
    known.intent = {{task, stream, owner.epoch, Generation{2}, Attempt{1}},
                    "confirmation-supplier", "confirmation-effect", true};
    known.completion.kind = TaskCompletion::Kind::delivered;
    known.completion.task = task;
    known.completion.stream = stream;
    known.completion.generation = Generation{2};
    known.completion.result = batch;
    auto encoded = encode_task_known_result(known);
    REQUIRE(encoded);
    w.record = {known.intent.claim, task_result_codec_version, *encoded, sha256(*encoded)};
    return w;
}

OwnerEpoch advance_owner(Fixture& f, const World& w) {
    // Only a partition allocated by next_unassigned_stream; preserve all DB guards.
    Args args;
    args.integer(partition_for(w.record.claim.stream).value);
    args.id(f.next_id<CellId>());
    auto owner = sql(f.conn, "UPDATE oly_cell.partitions SET cell_id=$2,owner_epoch=owner_epoch+1 "
        "WHERE partition_id=$1 RETURNING owner_epoch", args);
    REQUIRE(PQntuples(owner) == 1);
    return OwnerEpoch{integer(owner, 0, 0)};
}

void retain(World& w) {
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
}

void install(World& w) {
    auto outcome = w.store->install_result(w.pending, w.record.claim.task, w.record.claim.generation);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(outcome));
}

TaskResultInstallationRequest request_for(const World& w, OwnerEpoch epoch) {
    TaskResultInstallationRequest request{w.record, w.pending.identity, w.pending.digest};
    request.record.claim.epoch = epoch;
    return request;
}

void require_unresolved(const Result<TaskResultInstallation>& result, const char* code) {
    REQUIRE(result);
    REQUIRE(result->observation == TaskResultInstallationObservation::unresolved);
    REQUIRE(result->reason.code == code);
    REQUIRE_FALSE(result->receipt);
    REQUIRE_FALSE(result->evidence);
}

void require_error(const Result<TaskResultInstallation>& result, const char* code) {
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == code);
}

std::string durable_state(Fixture& f, const World& w) {
    Args args;
    args.id(w.record.claim.stream.tenant);
    args.id(w.record.claim.task);
    auto rows = sql(f.conn, "SELECT row_to_json(t)::text, row_to_json(j)::text, row_to_json(r)::text "
        "FROM oly_cell.tasks t LEFT JOIN oly_cell.task_result_journal j "
        "ON j.tenant_id=t.tenant_id AND j.task_id=t.task_id "
        "JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
        "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action "
        "AND r.command_id=t.origin_command_id WHERE t.tenant_id=$1 AND t.task_id=$2", args);
    REQUIRE(PQntuples(rows) == 1);
    return text(rows, 0, 0) + (PQgetisnull(rows, 0, 1) ? "null" : text(rows, 0, 1)) + text(rows, 0, 2);
}
} // namespace

TEST_CASE("Current owner confirms exact recorded installation after pending epoch becomes stale",
          "[integration][cell_pg][task_result_confirmation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    SECTION("current service codec") {}
    SECTION("opaque positive codec needs no service decoder in PG") { w.record.codec_version = 77; }
    retain(w);
    const auto original = w.record;
    // Business revalidation already produced this exact pending batch at epoch 2.
    w.pending.guard.epoch = advance_owner(*f, w);
    w.pending.result = {std::byte{0x7b}};
    install(w);
    const auto saved_pending = w.pending;
    const auto current_epoch = advance_owner(*f, w);
    w.store.reset();
    w.store = open_store(*f);
    auto old_write = w.store->install_result(saved_pending, w.record.claim.task, w.record.claim.generation);
    REQUIRE(std::holds_alternative<NotCommitted>(old_write));
    REQUIRE(std::get<NotCommitted>(old_write).reason.code == "cell.stale_owner");
    auto scan = w.store->scan_retained_results(partition_for(w.record.claim.stream), current_epoch, 4);
    REQUIRE(scan);
    REQUIRE(scan->records.empty()); // Outstanding discovery cannot close the lost-reply gap.
    const auto before = durable_state(*f, w);
    TaskResultInstallationReader& reader = *w.store;
    const auto request = request_for(w, current_epoch);
    auto confirmed = reader.confirm_result_installation(request);
    REQUIRE(confirmed);
    REQUIRE(confirmed->observation == TaskResultInstallationObservation::confirmed);
    REQUIRE(confirmed->receipt);
    REQUIRE(validate_retry(*confirmed->receipt, saved_pending.identity, saved_pending.digest));
    REQUIRE(confirmed->receipt->result == saved_pending.result);
    REQUIRE(confirmed->receipt->result_code == saved_pending.result_code);
    REQUIRE(confirmed->evidence);
    REQUIRE(confirmed->evidence->level == Durability::local_flush);
    REQUIRE(confirmed->evidence->role_generation.value == current_epoch.value);
    REQUIRE_FALSE(confirmed->evidence->commit_position.empty());
    REQUIRE(confirmed->reason.code.empty());
    REQUIRE(durable_state(*f, w) == before);
    REQUIRE(w.record.claim.epoch == original.claim.epoch);
    REQUIRE(request.record.payload == original.payload);
    REQUIRE(request.record.payload_digest == original.payload_digest);
    REQUIRE(w.pending.guard.epoch == saved_pending.guard.epoch);
    auto decoded = decode_task_known_result(request.record.payload);
    REQUIRE(decoded);
    REQUIRE(decoded->intent.claim.epoch == original.claim.epoch);
    REQUIRE(decoded->completion.result.result != confirmed->receipt->result);
    require_error(reader.confirm_result_installation(request_for(w, saved_pending.guard.epoch)),
                  "cell.stale_owner");
}

TEST_CASE("Missing and outstanding journal never acknowledge even a matching terminal receipt",
          "[integration][cell_pg][task_result_confirmation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    const char* expected = "cell.result_journal_missing";
    SECTION("terminal task and receipt without journal") { install(w); }
    SECTION("outstanding result with live task") {
        retain(w);
        expected = "cell.result_outstanding";
    }
    SECTION("outstanding result and matching terminal receipt cannot be attached by replay") {
        retain(w);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->commit(w.pending)));
        auto replay = w.store->install_result(w.pending, w.record.claim.task, w.record.claim.generation);
        REQUIRE(std::holds_alternative<NotCommitted>(replay));
        REQUIRE(std::get<NotCommitted>(replay).reason.code == "cell.result_installation_unproven");
        expected = "cell.result_outstanding";
    }
    const auto epoch = advance_owner(*f, w);
    const auto before = durable_state(*f, w);
    require_unresolved(w.store->confirm_result_installation(request_for(w, epoch)), expected);
    REQUIRE(durable_state(*f, w) == before);
}

TEST_CASE("Installation confirmation validates exact evidence codec payload and claim scope",
          "[integration][cell_pg][task_result_confirmation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    retain(w);
    install(w);
    auto request = request_for(w, advance_owner(*f, w));
    const auto before = durable_state(*f, w);
    const char* code = "cell.result_conflict";
    SECTION("payload digest must verify locally") {
        request.record.payload.push_back(std::byte{9});
        code = "cell.result_digest_mismatch";
    }
    SECTION("different self-consistent payload still conflicts") {
        request.record.payload.push_back(std::byte{9});
        request.record.payload_digest = sha256(request.record.payload);
    }
    SECTION("codec must match exactly") { ++request.record.codec_version; }
    SECTION("zero codec is invalid") {
        request.record.codec_version = 0;
        code = "cell.invalid_result_record";
    }
    SECTION("unsupported request digest version is rejected") {
        ++request.digest.version;
        code = "cell.invalid_command";
    }
    SECTION("unsupported identity format is rejected") {
        ++request.identity.format;
        code = "cell.invalid_command";
    }
    SECTION("generation must match") {
        ++request.record.claim.generation.value;
        code = "cell.stale_generation";
    }
    SECTION("attempt must match") {
        ++request.record.claim.attempt.value;
        code = "cell.stale_attempt";
    }
    SECTION("command stream must match evidence scope") {
        request.identity.key.resource.stream = f->next_id<StreamId>();
        code = "cell.task_scope_mismatch";
    }
    SECTION("another task does not borrow installation") {
        request.record.claim.task = f->next_id<TaskId>();
        code = "cell.task_scope_mismatch";
    }
    require_error(w.store->confirm_result_installation(request), code);
    REQUIRE(durable_state(*f, w) == before);
}

TEST_CASE("Installation confirmation binds installed command digest and full receipt identity",
          "[integration][cell_pg][task_result_confirmation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    retain(w);
    install(w);
    auto request = request_for(w, advance_owner(*f, w));
    const auto before = durable_state(*f, w);
    bool identity_conflict = false;
    SECTION("wrong principal") { request.identity.key.principal = f->next_id<PrincipalId>(); }
    SECTION("wrong action") { request.identity.key.action = "another.action"; }
    SECTION("wrong command") { request.identity.key.command = f->next_id<CommandId>(); }
    SECTION("wrong request hash") {
        request.digest.hash = sha256(std::vector<std::byte>{std::byte{0x99}});
    }
    SECTION("authentication cannot be substituted") {
        request.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x98}});
        identity_conflict = true;
    }
    SECTION("issuer generation cannot be rebound") {
        ++request.identity.issuer_generation.value;
        identity_conflict = true;
    }
    SECTION("issued time cannot be rebound") {
        --request.identity.issued_at.value;
        identity_conflict = true;
    }
    SECTION("admission deadline cannot be extended") {
        ++request.identity.admission_until.value;
        identity_conflict = true;
    }
    auto result = w.store->confirm_result_installation(request);
    if (identity_conflict) require_error(result, "cell.identity_conflict");
    else require_unresolved(result, "cell.result_installation_unproven");
    REQUIRE(durable_state(*f, w) == before);
}

TEST_CASE("An unrelated terminal receipt is not the installed receipt for original pending command",
          "[integration][cell_pg][task_result_confirmation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    retain(w);
    const auto original_pending = w.pending;
    // Both receipts will be terminal, but only the second is the journal's installation.
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->commit(original_pending)));
    auto other = w.admission;
    other.identity.key.command = f->next_id<CommandId>();
    other.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x97}});
    other.digest.hash = sha256(std::vector<std::byte>{std::byte{0x96}});
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->admit(other)));
    // Existing install contract records this exact identity, not the task origin key.
    w.pending.identity = other.identity;
    w.pending.digest = other.digest;
    install(w);
    const auto epoch = advance_owner(*f, w);
    const auto before = durable_state(*f, w);
    auto request = request_for(w, epoch);
    request.identity = original_pending.identity;
    request.digest = original_pending.digest;
    require_unresolved(w.store->confirm_result_installation(request), "cell.result_installation_unproven");
    auto actual = w.store->confirm_result_installation(request_for(w, epoch));
    REQUIRE(actual);
    REQUIRE(actual->observation == TaskResultInstallationObservation::confirmed);
    REQUIRE(actual->receipt);
    REQUIRE(actual->receipt->identity.key.command == other.identity.key.command);
    REQUIRE(durable_state(*f, w) == before);
}

TEST_CASE("Confirmation retains uncertainty when current authority or receipt is unavailable",
          "[integration][cell_pg][task_result_confirmation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    retain(w);
    install(w);
    const auto epoch = advance_owner(*f, w);
    auto request = request_for(w, epoch);
    const auto& key = w.pending.identity.key;
    const char* code = "cell.stale_owner";
    bool unresolved = false;
    SECTION("stale reader epoch") { request.record.claim.epoch = w.record.claim.epoch; }
    SECTION("inactive partition") {
        Args args;
        args.integer(partition_for(w.record.claim.stream).value);
        sql(f->conn, "UPDATE oly_cell.partitions SET phase='sealed' WHERE partition_id=$1", args);
    }
    SECTION("origin ACL denied even though result is already installed") {
        f->set_acl(key.resource, key.principal, 2, 2);
        code = "cell.permission_denied";
    }
    SECTION("frozen lifecycle even though result is already installed") {
        Args args;
        args.id(key.resource.tenant);
        args.id(key.resource.stream);
        sql(f->conn, "UPDATE oly_cell.stream_heads SET lifecycle='frozen',"
            "state_revision=state_revision+1,policy_revision=policy_revision+1 "
            "WHERE tenant_id=$1 AND stream_id=$2", args);
        code = "cell.lifecycle_denied";
    }
    SECTION("receipt marked for reconciliation remains unresolved") {
        Args args;
        args.id(key.resource.tenant);
        args.id(key.principal);
        args.id(key.resource.stream);
        args.add(key.action);
        args.id(key.command);
        sql(f->conn, "UPDATE oly_cell.receipts SET reconciliation_pending=true WHERE tenant_id=$1 "
            "AND principal_id=$2 AND stream_id=$3 AND action=$4 AND command_id=$5", args);
        unresolved = true;
        code = "cell.result_installation_unproven";
    }
    const auto before = durable_state(*f, w);
    auto result = w.store->confirm_result_installation(request);
    if (unresolved) require_unresolved(result, code);
    else require_error(result, code);
    REQUIRE(durable_state(*f, w) == before);
}
