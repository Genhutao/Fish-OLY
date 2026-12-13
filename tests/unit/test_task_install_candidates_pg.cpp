// Real PostgreSQL candidate persistence/install/confirmation coverage.
#include "support/cell_pg_fixture.hpp"
#include "oly/cell/commit_batch_codec.hpp"
#include "oly/cell_pg/postgres_store.hpp"
#include "oly/core/hash.hpp"
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <iterator>

using namespace oly;
using namespace oly::cell;
using namespace oly::test::cell_pg;

namespace {
void apply_migrations(Fixture& f) {
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization",
                             "0006_task_result_journal", "0007_task_install_candidates"}) {
        Args args;
        args.add(name);
        auto found = sql(f.conn, "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate=$1", args);
        if (PQntuples(found) == 1) continue;
        std::ifstream file(std::string(root && *root ? root : ".") + "/schema/" + name + ".sql",
                           std::ios::binary);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        PgResult result{PQexec(f.conn, script.c_str())};
        REQUIRE(static_cast<PGresult*>(result) != nullptr);
        INFO(PQresultErrorMessage(result));
        REQUIRE(PQresultStatus(result) == PGRES_COMMAND_OK);
    }
}

struct World {
    std::unique_ptr<PostgresCellStore> store;
    TaskResultRecord record;
    CommitBatch batch;
};

World seed(Fixture& f) {
    apply_migrations(f);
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
    PostgresStoreOptions options; options.connection_string = f.dsn;
    auto opened = PostgresCellStore::open(options);
    REQUIRE(opened);
    World w;
    w.store = std::move(*opened);
    AdmissionRequest admission;
    admission.identity.key = {stream, principal, "task.install.candidate", f.next_id<CommandId>()};
    admission.identity.issuer_generation = Generation{1};
    admission.identity.issued_at = UnixMillis{f.now - 1000};
    admission.identity.admission_until = UnixMillis{f.now + 60000};
    admission.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x21}});
    admission.digest = {request_digest_version, sha256(std::vector<std::byte>{std::byte{0x22}})};
    admission.guard = {partition_for(stream), owner.epoch, {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 6};
    admission.now = UnixMillis{f.now};
    admission.canonical_input = {std::byte{0x23}};
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->admit(admission)));
    const auto task = f.next_id<TaskId>();
    Args task_args;
    task_args.id(stream.tenant); task_args.id(task); task_args.id(stream.stream);
    task_args.integer(partition_for(stream).value); task_args.id(principal);
    task_args.add(admission.identity.key.action); task_args.id(admission.identity.key.command);
    sql(f.conn, "INSERT INTO oly_cell.tasks (tenant_id,task_id,stream_id,partition_id,origin_principal_id,"
        "origin_action,origin_command_id,ready_at_ms,input) VALUES ($1,$2,$3,$4,$5,$6,$7,oly_cell.wall_ms(),''::bytea)", task_args);
    Args claim; claim.id(stream.tenant); claim.id(task);
    sql(f.conn, "UPDATE oly_cell.tasks SET state='claimed',generation=2,attempt=1,"
        "claim_until_ms=oly_cell.wall_ms()+60000 WHERE tenant_id=$1 AND task_id=$2", claim);
    w.record = {TaskClaimRef{task, stream, owner.epoch, Generation{2}, Attempt{1}},
                1, {std::byte{0x31}, std::byte{0x32}}, {}};
    w.record.payload_digest = sha256(w.record.payload);
    w.batch.identity = admission.identity;
    w.batch.digest = admission.digest;
    w.batch.guard = admission.guard;
    w.batch.now = admission.now;
    w.batch.result_code = "candidate-ok";
    w.batch.result = {std::byte{0x33}};
    w.batch.retain_until = UnixMillis{f.now + 86400000};
    return w;
}

World second_task(Fixture& f, const World& first) {
    PostgresStoreOptions options; options.connection_string = f.dsn;
    auto opened = PostgresCellStore::open(options);
    REQUIRE(opened);
    World w{std::move(*opened), first.record, first.batch};
    w.record.claim.task = f.next_id<TaskId>();
    w.batch.identity.key.command = f.next_id<CommandId>();
    AdmissionRequest admission;
    admission.identity = w.batch.identity;
    admission.digest = w.batch.digest;
    admission.guard = w.batch.guard;
    admission.now = w.batch.now;
    admission.task = AdmissionRequest::TaskAdmission{w.record.claim.task, UnixMillis{f.now}, std::nullopt, 1, {}};
    auto accepted = w.store->admit(admission);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(accepted));
    Args task; task.id(w.record.claim.stream.tenant); task.id(w.record.claim.task);
    sql(f.conn, "UPDATE oly_cell.tasks SET state='claimed',generation=2,attempt=1,"
        "claim_until_ms=oly_cell.wall_ms()+60000 WHERE tenant_id=$1 AND task_id=$2", task);
    return w;
}

OwnerEpoch advance_owner(Fixture& f, const World& w) {
    Args partition;
    partition.integer(partition_for(w.record.claim.stream).value);
    partition.id(f.next_id<CellId>());
    auto changed = sql(f.conn,
        "UPDATE oly_cell.partitions SET cell_id=$2,owner_epoch=owner_epoch+1 "
        "WHERE partition_id=$1 RETURNING owner_epoch", partition);
    REQUIRE(PQntuples(changed) == 1);
    return OwnerEpoch{integer(changed, 0, 0)};
}
} // namespace

TEST_CASE("PostgreSQL persists one immutable candidate and fences untagged install",
          "[integration][cell_pg][task_install_candidates]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*fixture);
    auto retained = w.store->retain_result(w.record);
    REQUIRE(retained.observation == TaskBoundaryObservation::confirmed);
    auto candidate = w.store->retain_candidate(w.record, w.batch);
    REQUIRE(candidate.candidate);
    REQUIRE(candidate.boundary.observation == TaskBoundaryObservation::confirmed);
    auto replay = w.store->retain_candidate(w.record, w.batch);
    REQUIRE(replay.candidate == candidate.candidate);
    REQUIRE(replay.boundary.observation == TaskBoundaryObservation::confirmed);
    auto conflicting_batch = w.batch;
    conflicting_batch.result = {std::byte{0x44}};
    auto conflict = w.store->retain_candidate(w.record, conflicting_batch);
    REQUIRE(conflict.candidate);
    REQUIRE(conflict.boundary.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(conflict.boundary.error.code == "cell.candidate_conflict");
    auto scan = w.store->scan_candidates(partition_for(w.record.claim.stream), w.record.claim.epoch, 1);
    REQUIRE(scan);
    REQUIRE(scan->candidates.size() == 1);
    REQUIRE(scan->candidates.front().candidate == *candidate.candidate);
    TaskInstallCandidateRequest request{w.record, *candidate.candidate};
    auto outstanding = w.store->confirm_candidate(request);
    REQUIRE(outstanding);
    REQUIRE(outstanding->observation == TaskResultInstallationObservation::unresolved);
    REQUIRE(outstanding->reason.code == "cell.result_outstanding");
    auto tampered = request;
    ++tampered.record.codec_version;
    REQUIRE_FALSE(w.store->confirm_candidate(tampered));
    tampered = request;
    tampered.record.payload.push_back(std::byte{0x77});
    tampered.record.payload_digest = sha256(tampered.record.payload);
    REQUIRE_FALSE(w.store->confirm_candidate(tampered));
    for (const auto& batch : {w.batch, conflicting_batch}) {
        auto bypass = w.store->commit(batch);
        REQUIRE(std::holds_alternative<NotCommitted>(bypass));
        REQUIRE(std::get<NotCommitted>(bypass).reason.code == "cell.candidate_required");
    }
    auto untagged = w.store->install_result(w.batch, w.record.claim.task, w.record.claim.generation);
    REQUIRE(std::holds_alternative<NotCommitted>(untagged));
    REQUIRE(std::get<NotCommitted>(untagged).reason.code == "cell.candidate_required");
    auto state_args = Args{};
    state_args.id(w.record.claim.stream.tenant); state_args.id(w.record.claim.task);
    auto state = sql(fixture->conn,
        "SELECT state::text FROM oly_cell.tasks WHERE tenant_id=$1 AND task_id=$2", state_args);
    REQUIRE(text(state, 0, 0) == "claimed");
    auto installed = w.store->install_candidate(request);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(installed));
    w.store.reset();
    PostgresStoreOptions reopened_options; reopened_options.connection_string = fixture->dsn;
    auto reopened = PostgresCellStore::open(reopened_options);
    REQUIRE(reopened);
    w.store = std::move(*reopened);
    auto installed_scan = w.store->scan_candidates(partition_for(w.record.claim.stream),
                                                    w.record.claim.epoch, 1);
    REQUIRE(installed_scan);
    REQUIRE(installed_scan->candidates.size() == 1);
    REQUIRE(installed_scan->candidates.front().installed);
    REQUIRE(installed_scan->candidates.front().candidate == *candidate.candidate);
    auto confirmed = w.store->confirm_candidate(request);
    REQUIRE(confirmed);
    REQUIRE(confirmed->observation == TaskResultInstallationObservation::confirmed);
    auto repeated = w.store->confirm_candidate(request);
    REQUIRE(repeated);
    REQUIRE(repeated->observation == TaskResultInstallationObservation::confirmed);
    REQUIRE_FALSE(w.store->confirm_candidate(tampered));
    tampered = request;
    ++tampered.record.codec_version;
    REQUIRE_FALSE(w.store->confirm_candidate(tampered));
    auto done = w.store->scan_candidates(partition_for(w.record.claim.stream), w.record.claim.epoch, 64);
    REQUIRE(done);
    REQUIRE(done->candidates.empty());
    REQUIRE_FALSE(done->next);
    auto retained_again = w.store->retain_candidate(w.record, w.batch);
    REQUIRE(retained_again.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(retained_again.candidate == candidate.candidate);
    auto terminal_bypass = w.store->install_result(w.batch, w.record.claim.task, w.record.claim.generation);
    REQUIRE(std::holds_alternative<NotCommitted>(terminal_bypass));
    REQUIRE(std::get<NotCommitted>(terminal_bypass).reason.code == "cell.candidate_required");
}

TEST_CASE("PostgreSQL candidate discovery survives owner advance and enforces current ACL",
          "[integration][cell_pg][task_install_candidates]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    auto retained = w.store->retain_candidate(w.record, w.batch);
    REQUIRE(retained.candidate);
    REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
    TaskInstallCandidateRequest request{w.record, *retained.candidate};
    SECTION("installed reply may be ignored before current owner confirms") {
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_candidate(request)));
    }
    SECTION("uninstalled old guard remains fenced") {}
    const auto epoch = advance_owner(*f, w);
    auto stale = w.store->install_candidate(request);
    REQUIRE(std::holds_alternative<NotCommitted>(stale));
    REQUIRE(std::get<NotCommitted>(stale).reason.code == "cell.stale_owner");
    REQUIRE_FALSE(w.store->scan_candidates(partition_for(w.record.claim.stream), w.record.claim.epoch, 64));
    request.record.claim.epoch = epoch;
    auto found = w.store->scan_candidates(partition_for(w.record.claim.stream), epoch, 64);
    REQUIRE(found);
    REQUIRE(found->candidates.size() == 1);
    REQUIRE(found->candidates.front().record.claim.epoch == epoch);
    REQUIRE(found->candidates.front().batch.guard.epoch == w.batch.guard.epoch);
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 0, 2);
    auto denied = w.store->confirm_candidate(request);
    REQUIRE_FALSE(denied);
    REQUIRE(denied.error().code == "cell.permission_denied");
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 7, 3);
    auto proof = w.store->confirm_candidate(request);
    REQUIRE(proof);
    if (found->candidates.front().installed) {
        REQUIRE(proof->observation == TaskResultInstallationObservation::confirmed);
    } else {
        REQUIRE(proof->observation == TaskResultInstallationObservation::unresolved);
        REQUIRE(proof->reason.code == "cell.result_outstanding");
    }
}

TEST_CASE("PostgreSQL candidate scan preserves byte-limited full-key cursors",
          "[integration][cell_pg][task_install_candidates]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto first = seed(*f);
    auto second = second_task(*f, first);
    for (auto* w : {&first, &second}) {
        w->record.payload.assign(9 * 1024 * 1024, std::byte{0x51});
        w->record.payload_digest = sha256(w->record.payload);
        REQUIRE(w->store->retain_result(w->record).observation == TaskBoundaryObservation::confirmed);
        REQUIRE(w->store->retain_candidate(w->record, w->batch).boundary.observation == TaskBoundaryObservation::confirmed);
    }
    const auto partition = partition_for(first.record.claim.stream);
    auto page = first.store->scan_candidates(partition, first.record.claim.epoch, 64);
    REQUIRE(page);
    REQUIRE(page->candidates.size() == 1);
    REQUIRE(page->next);
    const auto first_id = page->candidates.front().candidate;
    auto next = first.store->scan_candidates(partition, first.record.claim.epoch, 64, page->next);
    REQUIRE(next);
    REQUIRE(next->candidates.size() == 1);
    REQUIRE(next->candidates.front().candidate != first_id);
    REQUIRE(next->next);
    auto end = first.store->scan_candidates(partition, first.record.claim.epoch, 64, next->next);
    REQUIRE(end);
    REQUIRE(end->candidates.empty());
    REQUIRE_FALSE(end->next);
}

TEST_CASE("PostgreSQL rejects installed candidate without atomic business proof at commit",
          "[integration][cell_pg][task_install_candidates]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    auto retained = w.store->retain_candidate(w.record, w.batch);
    REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
    Args args;
    args.id(w.record.claim.stream.tenant); args.id(w.record.claim.task);
    args.id(w.batch.identity.key.principal); args.add(w.batch.identity.key.action);
    args.id(w.batch.identity.key.command);
    sql(f->conn, "BEGIN");
    sql(f->conn,
        "UPDATE oly_cell.task_install_candidates SET installed_at_ms=oly_cell.wall_ms(),"
        "installed_principal_id=$3::bytea,installed_action=$4::text,installed_command_id=$5::bytea,"
        "installed_request_digest=(SELECT request_digest FROM oly_cell.receipts WHERE tenant_id=$1::bytea "
        "AND principal_id=$3::bytea AND action=$4::text AND command_id=$5::bytea) WHERE tenant_id=$1::bytea AND task_id=$2::bytea", args);
    PgResult commit{PQexec(f->conn, "COMMIT")};
    REQUIRE(static_cast<PGresult*>(commit) != nullptr);
    REQUIRE(PQresultStatus(commit) == PGRES_FATAL_ERROR);
    REQUIRE(std::string(PQresultErrorField(commit, PG_DIAG_SQLSTATE)) == "P0001");
    REQUIRE(std::string(PQresultErrorMessage(commit)).find("cell.result_installation_unproven") != std::string::npos);
    auto page = w.store->scan_candidates(partition_for(w.record.claim.stream), w.record.claim.epoch, 64);
    REQUIRE(page);
    REQUIRE(page->candidates.size() == 1);
    REQUIRE_FALSE(page->candidates.front().installed);
}

TEST_CASE("PostgreSQL candidate scan rejects invalid bounds", "[integration][cell_pg][task_install_candidates]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    PostgresStoreOptions options; options.connection_string = fixture->dsn;
    auto store = PostgresCellStore::open(options);
    REQUIRE(store);
    REQUIRE_FALSE((*store)->scan_candidates(PartitionId{virtual_partition_count}, OwnerEpoch{1}, 1));
    REQUIRE_FALSE((*store)->scan_candidates(PartitionId{0}, OwnerEpoch{1}, 65));
}
