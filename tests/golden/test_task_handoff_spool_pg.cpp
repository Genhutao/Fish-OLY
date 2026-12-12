// Real filesystem spool restart + PostgreSQL evidence reconciliation, without dispatch.
#include "support/cell_pg_fixture.hpp"

#include <oly/app/task_handoff_spool.hpp>
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/cell_svc/task_handoff_reconciler.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/core/hash.hpp>
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <variant>

using namespace oly;
using namespace oly::cell;
using namespace oly::cell_svc;
using namespace oly::test::cell_pg;

namespace {
using Spool = oly::app::TaskHandoffSpool;

struct Directory {
    std::filesystem::path path;
    explicit Directory(CommandId id)
        : path(std::filesystem::temp_directory_path() / ("oly-handoff-pg-" + id.str())) {
        REQUIRE(std::filesystem::create_directory(path));
    }
    ~Directory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
};

void migrations(PGconn* conn) {
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization",
                             "0006_task_result_journal"}) {
        Args args;
        args.add(name);
        auto present = sql(conn, "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate=$1", args);
        if (PQntuples(present) == 1) continue;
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

TaskHandoffSnapshot seed(Fixture& f, PostgresCellStore& store) {
    const auto stream = f.next_unassigned_stream();
    const auto owner = f.seed(stream);
    const auto principal = f.next_id<PrincipalId>();
    Args head;
    head.id(stream.tenant); head.id(stream.stream); head.integer(partition_for(stream).value);
    sql(f.conn, "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
        "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) "
        "VALUES ($1,$2,$3,0,0,0,1,'active',1,''::bytea)", head);
    Args acl;
    acl.id(stream.tenant); acl.id(stream.stream); acl.id(principal);
    sql(f.conn, "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
        "VALUES ($1,$2,$3,7,1)", acl);
    AdmissionRequest admission;
    admission.identity.key = {stream, principal, "task.spool.recovery", f.next_id<CommandId>()};
    admission.identity.issuer_generation = Generation{1};
    admission.identity.issued_at = UnixMillis{f.now - 1000};
    admission.identity.admission_until = UnixMillis{f.now + 60000};
    admission.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x41}});
    admission.digest = {request_digest_version, sha256(std::vector<std::byte>{std::byte{0x42}})};
    admission.guard = {partition_for(stream), owner.epoch,
                       {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 6};
    admission.now = UnixMillis{f.now};
    admission.canonical_input = {std::byte{0x43}};
    AdmissionRequest::TaskAdmission task;
    task.task = f.next_id<TaskId>();
    task.ready_at = UnixMillis{f.now};
    task.input = {std::byte{0x44}};
    admission.task = task;
    auto accepted = store.admit(admission);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(accepted));
    REQUIRE(std::get<ConfirmedReceipt>(accepted).task);
    auto claims = store.claim_due(partition_for(stream), owner.epoch, UnixMillis{f.now},
                                   UnixMillis{f.now + 60000}, 1);
    REQUIRE(claims);
    REQUIRE(claims->size() == 1);
    TaskKnownResult known;
    known.claim = claims->front();
    known.intent = {{known.claim.task.id, stream, owner.epoch, known.claim.generation,
                     known.claim.task.attempt}, "spool-test", "immutable-effect", false};
    REQUIRE(store.begin_dispatch(known.intent).observation == TaskBoundaryObservation::confirmed);
    REQUIRE(store.confirm_dispatch_sent(known.intent).observation == TaskBoundaryObservation::confirmed);
    known.completion.kind = TaskCompletion::Kind::delivered;
    known.completion.task = known.claim.task.id;
    known.completion.stream = stream;
    known.completion.generation = known.claim.generation;
    auto& batch = known.completion.result;
    batch.identity = admission.identity;
    batch.digest = admission.digest;
    batch.guard = admission.guard;
    batch.now = admission.now;
    batch.result_code = "spool-original";
    batch.result = {std::byte{0x51}};
    batch.retain_until = UnixMillis{f.now + 86400000};
    known.requires_revalidation = true;
    TaskHandoffSnapshot snapshot;
    snapshot.store_namespace = sha256(std::vector<std::byte>{std::byte{0x61}});
    snapshot.handoff_id = f.next_id<CommandId>();
    snapshot.partition = partition_for(stream);
    snapshot.source_epoch = owner.epoch;
    snapshot.handoff.unresolved_claims.push_back(known.intent.claim);
    snapshot.handoff.known_results.push_back(std::move(known));
    return snapshot;
}

OwnerEpoch advance(Fixture& f, PartitionId partition) {
    Args args;
    args.integer(partition.value);
    auto rows = sql(f.conn, "UPDATE oly_cell.partitions SET owner_epoch=owner_epoch+1 "
                   "WHERE partition_id=$1 RETURNING owner_epoch", args);
    REQUIRE(PQntuples(rows) == 1);
    return OwnerEpoch{integer(rows, 0, 0)};
}

std::unique_ptr<Spool> open_spool(const Directory& directory, const TaskHandoffSnapshot& snapshot) {
    Spool::Options options;
    options.directory = directory.path;
    options.store_namespace = snapshot.store_namespace;
    options.partition = snapshot.partition;
    auto opened = Spool::open(std::move(options));
    INFO("spool open: " << (opened ? "" : opened.error().code));
    REQUIRE(opened);
    return std::move(*opened);
}
} // namespace

TEST_CASE("Filesystem handoff restart reconciles PostgreSQL evidence without installing or dispatching",
          "[integration][cell_pg][task_handoff_spool_pg]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    migrations(f->conn);
    auto store = open_store(*f);
    auto snapshot = seed(*f, *store);
    auto& known = snapshot.handoff.known_results.front();
    bool pending = false;
    bool installed = false;
    bool denied = false;
    SECTION("original result absent from journal is retained after restart") {}
    SECTION("exact fresh installation confirms after two owner advances") { pending = true; installed = true; }
    SECTION("outstanding pending installation is not replaced or installed") { pending = true; }
    SECTION("current ACL denial preserves persisted snapshot") { denied = true; }
    auto epoch = snapshot.source_epoch;
    if (pending) {
        auto payload = encode_task_known_result(known);
        REQUIRE(payload);
        known.journal_record = TaskResultRecord{known.intent.claim, task_result_codec_version,
                                                *payload, sha256(*payload)};
        REQUIRE(store->retain_result(*known.journal_record).observation == TaskBoundaryObservation::confirmed);
        // False runtime flag is intentional: recovery cannot trust process-local claims.
        known.journal_confirmed = false;
        known.pending_install_confirmation = known.completion.result;
        epoch = advance(*f, snapshot.partition);
        auto& fresh = *known.pending_install_confirmation;
        fresh.guard.epoch = epoch;
        fresh.result_code = "spool-fresh";
        fresh.result = {std::byte{0x72}};
        fresh.now = UnixMillis{f->now + 1};
        fresh.retain_until = UnixMillis{f->now + 172800000};
        if (installed) {
            auto outcome = store->install_result(fresh, known.claim.task.id, known.claim.generation);
            REQUIRE(std::holds_alternative<ConfirmedReceipt>(outcome));
        }
    }
    epoch = advance(*f, snapshot.partition);
    if (denied) {
        const auto& key = known.completion.result.identity.key;
        Args args;
        args.id(key.resource.tenant); args.id(key.resource.stream); args.id(key.principal);
        sql(f->conn, "BEGIN");
        Args head;
        head.id(key.resource.tenant); head.id(key.resource.stream);
        sql(f->conn, "UPDATE oly_cell.stream_heads SET acl_revision=acl_revision+1 "
            "WHERE tenant_id=$1 AND stream_id=$2", head);
        sql(f->conn, "UPDATE oly_cell.acl SET permissions=1,revision=revision+1 WHERE tenant_id=$1 AND stream_id=$2 "
            "AND principal_id=$3", args);
        sql(f->conn, "COMMIT");
    }
    auto expected = encode_task_handoff_snapshot(snapshot);
    REQUIRE(expected);
    Directory directory(snapshot.handoff_id);
    {
        auto spool = open_spool(directory, snapshot);
        const TaskHandoffSnapshotView view{snapshot.store_namespace, snapshot.handoff_id,
            snapshot.partition, snapshot.source_epoch, snapshot.handoff};
        auto published = spool->publish(view);
        INFO("publish: " << (published ? "" : published.error().code));
        REQUIRE(published);
        REQUIRE_FALSE(published->replayed);
    }
    store.reset(); // Reopen both resources; no process-local runner state participates.
    store = open_store(*f);
    auto spool = open_spool(directory, snapshot);
    auto ids = spool->scan();
    REQUIRE(ids);
    REQUIRE(*ids == std::vector<CommandId>{snapshot.handoff_id});
    auto recovered = spool->read(snapshot.handoff_id);
    REQUIRE(recovered);
    auto before = encode_task_handoff_snapshot(*recovered);
    REQUIRE(before);
    REQUIRE(*before == *expected);
    TaskHandoffReconcileOptions options;
    options.expected_namespace = snapshot.store_namespace;
    options.expected_partition = snapshot.partition;
    options.current_epoch = epoch;
    auto report = reconcile_task_handoff(*recovered, options, *store, *store);
    REQUIRE(report);
    REQUIRE(report->entries.size() == 1);
    const auto status = report->entries.front().status;
    if (denied) REQUIRE(status == TaskHandoffEntryStatus::error);
    else if (installed) {
        REQUIRE(status == TaskHandoffEntryStatus::installed_confirmed);
        REQUIRE(report->entries.front().installation);
        REQUIRE(report->entries.front().installation->receipt);
        REQUIRE(report->entries.front().installation->receipt->result ==
                known.pending_install_confirmation->result);
    } else if (pending) REQUIRE(status == TaskHandoffEntryStatus::unresolved);
    else REQUIRE(status == TaskHandoffEntryStatus::original_evidence_retained);
    REQUIRE_FALSE(report->permits_retirement);
    REQUIRE_FALSE(report->is_acknowledgment);
    REQUIRE(report->unresolved_claims == 1);
    REQUIRE(report->end_of_known_results);
    auto after = encode_task_handoff_snapshot(*recovered);
    REQUIRE(after);
    REQUIRE(*after == *expected);
    auto persisted = spool->read(snapshot.handoff_id);
    REQUIRE(persisted);
    auto persisted_bytes = encode_task_handoff_snapshot(*persisted);
    REQUIRE(persisted_bytes);
    REQUIRE(*persisted_bytes == *expected);
    auto retry = spool->publish(snapshot);
    REQUIRE(retry);
    REQUIRE(retry->replayed);
    auto retained = store->scan_retained_results(snapshot.partition, epoch, 4);
    REQUIRE(retained);
    REQUIRE(retained->records.size() == ((!installed && !denied) ? 1u : 0u));
    Args args;
    args.id(known.claim.task.stream.tenant); args.id(known.claim.task.id);
    auto tasks = sql(f->conn, "SELECT state FROM oly_cell.tasks WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(PQntuples(tasks) == 1);
    REQUIRE(text(tasks, 0, 0) == (installed ? "terminal" : "dispatching"));
}
