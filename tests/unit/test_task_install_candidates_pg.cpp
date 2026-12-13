// Real PostgreSQL candidate persistence/install/confirmation coverage.
#include "support/cell_pg_fixture.hpp"
#include "oly/cell/commit_batch_codec.hpp"
#include "oly/cell_pg/postgres_store.hpp"
#include "oly/core/hash.hpp"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <fstream>
#include <future>
#include <iterator>
#include <thread>

using namespace oly;
using namespace oly::cell;
using namespace oly::test::cell_pg;

namespace {
void apply_migrations(Fixture& f, bool prevention = true, bool proposal = false) {
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization",
                             "0006_task_result_journal", "0007_task_install_candidates",
                             "0008_task_candidate_prevention", "0009_task_candidate_successor_proposals"}) {
        if (!prevention && !proposal && std::string{name} == "0008_task_candidate_prevention") break;
        if (!proposal && std::string{name} == "0009_task_candidate_successor_proposals") break;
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

World seed(Fixture& f, bool prevention = false, bool proposal = false) {
    // Existing cases retain their schema-7/8 migration scope; proposals opt in to schema 9.
    apply_migrations(f, prevention, proposal);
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

void require_candidate_lookup(PostgresCellStore& store, const World& w,
                              const InstallCandidateRef& expected, bool installed) {
    TaskInstallCandidateLookup& lookup = store;
    auto found = lookup.lookup_candidate({w.record, w.batch.identity, w.batch.digest});
    REQUIRE(found);
    REQUIRE(found->has_value());
    REQUIRE((**found).candidate == expected);
    REQUIRE((**found).installed == installed);
    REQUIRE((**found).record.claim.epoch == w.record.claim.epoch);
    REQUIRE((**found).record.codec_version == w.record.codec_version);
    REQUIRE((**found).record.payload == w.record.payload);
    REQUIRE((**found).record.payload_digest == w.record.payload_digest);
    REQUIRE((**found).created_epoch == w.batch.guard.epoch);
    auto encoded = encode_commit_batch((**found).batch);
    auto original = encode_commit_batch(w.batch);
    REQUIRE(encoded);
    REQUIRE(original);
    REQUIRE(*encoded == *original);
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

TaskInstallCandidateRequest pending_candidate(World& w) {
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    auto retained = w.store->retain_candidate(w.record, w.batch);
    REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(retained.candidate);
    return {w.record, *retained.candidate};
}

Args candidate_scope(const World& w) {
    Args args;
    args.id(w.record.claim.stream.tenant); args.id(w.record.claim.task);
    return args;
}

// Always release locks before async futures are destroyed, including assertion unwinding.
struct Rollback {
    PGconn* conn;
    ~Rollback() { PgResult ignored{PQexec(conn, "ROLLBACK")}; }
};
using Connection = std::unique_ptr<PGconn, decltype(&PQfinish)>;
Connection connect(const Fixture& f) {
    Connection conn{PQconnectdb(f.dsn.c_str()), &PQfinish};
    REQUIRE(conn);
    REQUIRE(PQstatus(conn.get()) == CONNECTION_OK);
    sql(conn.get(), "SET statement_timeout='10s'");
    sql(conn.get(), "SET lock_timeout='8s'");
    return conn;
}

struct ObservedStore {
    std::unique_ptr<PostgresCellStore> store;
    std::int64_t backend_pid{};
};

ObservedStore observed_store(const Fixture& f) {
    auto before = sql(f.conn, "SELECT pid FROM pg_stat_activity WHERE datname=current_database()");
    std::vector<std::int64_t> existing;
    for (int row = 0; row < PQntuples(before); ++row) existing.push_back(integer(before, row, 0));
    PostgresStoreOptions options;
    options.connection_string = f.dsn;
    options.lock_timeout_ms = 15000;
    options.statement_timeout_ms = 20000;
    auto opened = PostgresCellStore::open(options);
    REQUIRE(opened);
    // The adapter owns application_name. Identify its newly opened single pool slot
    // by the exact backend PID difference while this serial fixture opens no others.
    auto after = sql(f.conn, "SELECT pid FROM pg_stat_activity WHERE datname=current_database()");
    std::vector<std::int64_t> added;
    for (int row = 0; row < PQntuples(after); ++row) {
        const auto pid = integer(after, row, 0);
        if (std::find(existing.begin(), existing.end(), pid) == existing.end()) added.push_back(pid);
    }
    REQUIRE(added.size() == 1);
    return {std::move(*opened), added.front()};
}

bool wait_for_lock(PGconn* observer, std::int64_t backend_pid) {
    Args args; args.integer(backend_pid);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    do {
        auto rows = sql(observer,
            "SELECT 1 FROM pg_stat_activity WHERE datname=current_database() "
            "AND pid=$1 AND state='active' AND wait_event_type='Lock' "
            "AND cardinality(pg_blocking_pids(pid))>0", args);
        if (PQntuples(rows) == 1) return true;
        // Polling cadence only; the observed server lock is the synchronization barrier.
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

void require_sql_rejected(PGconn* conn, const char* statement, const Args& args,
                          const char* expected_state = nullptr) {
    sql(conn, "BEGIN");
    Rollback rollback{conn};
    PgResult changed{PQexecParams(conn, statement, static_cast<int>(args.values.size()),
                                 nullptr, args.values.data(), nullptr, nullptr, 0)};
    REQUIRE(static_cast<PGresult*>(changed) != nullptr);
    if (PQresultStatus(changed) != PGRES_FATAL_ERROR) {
        REQUIRE(PQresultStatus(changed) == PGRES_COMMAND_OK);
        PgResult commit{PQexec(conn, "COMMIT")};
        REQUIRE(static_cast<PGresult*>(commit) != nullptr);
        INFO(PQresultErrorMessage(commit));
        REQUIRE(PQresultStatus(commit) == PGRES_FATAL_ERROR);
        if (expected_state) REQUIRE(std::string{PQresultErrorField(commit, PG_DIAG_SQLSTATE)} == expected_state);
    } else {
        INFO(PQresultErrorMessage(changed));
        if (expected_state) REQUIRE(std::string{PQresultErrorField(changed, PG_DIAG_SQLSTATE)} == expected_state);
    }
}
CommitBatch fresh_proposal(const World& w) {
    auto batch = w.batch;
    batch.result_code = "successor-proposal";
    batch.result.push_back(std::byte{0xc1});
    return batch;
}

void require_successor_lookup(PostgresCellStore& store, const TaskInstallCandidateRequest& root,
                              const InstallCandidateRef& expected, const CommitBatch& saved,
                              OwnerEpoch created_epoch) {
    TaskInstallSuccessorProposalStore& proposals = store;
    auto found = proposals.lookup_successor_proposal(root);
    REQUIRE(found);
    REQUIRE(found->has_value());
    const auto& proposal = **found;
    REQUIRE(proposal.candidate == expected);
    REQUIRE_FALSE(proposal.installed);
    REQUIRE(proposal.created_epoch == created_epoch);
    REQUIRE(proposal.record.claim.epoch == root.record.claim.epoch);
    REQUIRE(proposal.record.claim.stream == root.record.claim.stream);
    REQUIRE(proposal.record.claim.task == root.record.claim.task);
    REQUIRE(proposal.record.claim.generation == root.record.claim.generation);
    REQUIRE(proposal.record.claim.attempt == root.record.claim.attempt);
    REQUIRE(proposal.record.codec_version == root.record.codec_version);
    REQUIRE(proposal.record.payload == root.record.payload);
    REQUIRE(proposal.record.payload_digest == root.record.payload_digest);
    auto actual = encode_commit_batch(proposal.batch);
    auto original = encode_commit_batch(saved);
    REQUIRE(actual);
    REQUIRE(original);
    REQUIRE(*actual == *original);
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
    require_candidate_lookup(*w.store, w, *candidate.candidate, false);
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
    require_candidate_lookup(*w.store, w, *candidate.candidate, true);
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
    require_candidate_lookup(*w.store, w, *candidate.candidate, true);
    auto retained_again = w.store->retain_candidate(w.record, w.batch);
    REQUIRE(retained_again.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(retained_again.candidate == candidate.candidate);
    auto terminal_bypass = w.store->install_result(w.batch, w.record.claim.task, w.record.claim.generation);
    REQUIRE(std::holds_alternative<NotCommitted>(terminal_bypass));
    REQUIRE(std::get<NotCommitted>(terminal_bypass).reason.code == "cell.candidate_required");
}

TEST_CASE("PostgreSQL candidate lookup absence does not reserve a later retain",
          "[integration][cell_pg][task_install_candidates]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    TaskResultInstallationRequest request{w.record, w.batch.identity, w.batch.digest};
    auto absent = w.store->lookup_candidate(request);
    REQUIRE(absent);
    REQUIRE_FALSE(absent->has_value());

    // Another connection wins after the absence snapshot has completed (default pool=1).
    PostgresStoreOptions options; options.connection_string = f->dsn;
    auto second = PostgresCellStore::open(options);
    REQUIRE(second);
    auto retained = (*second)->retain_candidate(w.record, w.batch);
    REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(retained.candidate);
    auto different = w.batch;
    different.result.push_back(std::byte{0x61});
    auto conflict = w.store->retain_candidate(w.record, different);
    REQUIRE(conflict.boundary.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(conflict.boundary.error.code == "cell.candidate_conflict");
    REQUIRE(conflict.candidate);
    REQUIRE(*conflict.candidate != *retained.candidate);
    require_candidate_lookup(*w.store, w, *retained.candidate, false);
    // A read creates no installation, confirmation or permission to dispatch.
    Args scope; scope.id(w.record.claim.stream.tenant); scope.id(w.record.claim.task);
    auto state = sql(f->conn,
        "SELECT t.state::text,c.installed_at_ms IS NULL,c.confirmed_at_ms IS NULL "
        "FROM oly_cell.tasks t JOIN oly_cell.task_install_candidates c "
        "ON c.tenant_id=t.tenant_id AND c.task_id=t.task_id WHERE t.tenant_id=$1 AND t.task_id=$2", scope);
    REQUIRE(PQntuples(state) == 1);
    REQUIRE(text(state, 0, 0) == "claimed");
    REQUIRE(text(state, 0, 1) == "t");
    REQUIRE(text(state, 0, 2) == "t");
    TaskDispatchIntent intent{w.record.claim, "supplier", "effect", true};
    auto dispatch = w.store->begin_dispatch(intent);
    REQUIRE(dispatch.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(dispatch.error.code == "cell.result_retained");
}

TEST_CASE("PostgreSQL candidate lookup authenticates evidence before absent or saved disclosure",
          "[integration][cell_pg][task_install_candidates]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    SECTION("outstanding without candidate") {}
    SECTION("pending candidate") {
        REQUIRE(w.store->retain_candidate(w.record, w.batch).boundary.observation == TaskBoundaryObservation::confirmed);
    }
    SECTION("confirmed candidate") {
        auto retained = w.store->retain_candidate(w.record, w.batch);
        REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
        REQUIRE(retained.candidate);
        TaskInstallCandidateRequest candidate{w.record, *retained.candidate};
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_candidate(candidate)));
        auto confirmed = w.store->confirm_candidate(candidate);
        REQUIRE(confirmed);
        REQUIRE(confirmed->observation == TaskResultInstallationObservation::confirmed);
    }
    const TaskResultInstallationRequest original{w.record, w.batch.identity, w.batch.digest};
    const auto rejected = [&](const TaskResultInstallationRequest& request, const char* code) {
        auto result = w.store->lookup_candidate(request);
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == code);
    };
    auto wrong = original;
    wrong.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x70}});
    rejected(wrong, "cell.identity_conflict");
    wrong = original; ++wrong.identity.issuer_generation.value;
    rejected(wrong, "cell.identity_conflict");
    wrong = original; ++wrong.identity.issued_at.value;
    rejected(wrong, "cell.identity_conflict");
    wrong = original; ++wrong.identity.admission_until.value;
    rejected(wrong, "cell.identity_conflict");
    wrong = original; wrong.identity.key.command = f->next_id<CommandId>();
    rejected(wrong, "cell.identity_conflict");
    wrong = original; wrong.identity.key.principal = f->next_id<PrincipalId>();
    rejected(wrong, "cell.identity_conflict");
    wrong = original; wrong.identity.key.action += ".other";
    rejected(wrong, "cell.identity_conflict");
    wrong = original; wrong.digest.hash = sha256(std::vector<std::byte>{std::byte{0x71}});
    rejected(wrong, "cell.identity_conflict");
    wrong = original; ++wrong.digest.version;
    rejected(wrong, "cell.invalid_command");
    wrong = original; wrong.record.payload.push_back(std::byte{0x72});
    rejected(wrong, "cell.result_digest_mismatch");
    wrong.record.payload_digest = sha256(wrong.record.payload);
    rejected(wrong, "cell.result_conflict");
    wrong = original; ++wrong.record.codec_version;
    rejected(wrong, "cell.result_conflict");
    wrong = original; wrong.identity.key.resource.stream = f->next_id<StreamId>();
    rejected(wrong, "cell.task_scope_mismatch");
    wrong = original; wrong.record.claim.task = f->next_id<TaskId>();
    rejected(wrong, "cell.task_scope_mismatch");
    wrong = original; ++wrong.record.claim.generation.value;
    rejected(wrong, "cell.stale_generation");
    wrong = original; ++wrong.record.claim.attempt.value;
    rejected(wrong, "cell.stale_attempt");
    wrong = original; ++wrong.record.claim.epoch.value;
    rejected(wrong, "cell.stale_owner");
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 0, 2);
    rejected(original, "cell.permission_denied");
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 2, 3);
    rejected(original, "cell.permission_denied");
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 7, 4);
    REQUIRE(w.store->lookup_candidate(original));
    Args stream; stream.id(w.record.claim.stream.tenant); stream.id(w.record.claim.stream.stream);
    sql(f->conn, "UPDATE oly_cell.stream_heads SET lifecycle='frozen',state_revision=state_revision+1,"
        "policy_revision=policy_revision+1 "
        "WHERE tenant_id=$1 AND stream_id=$2", stream);
    rejected(original, "cell.lifecycle_denied");
}

TEST_CASE("PostgreSQL candidate lookup never folds missing journal or installed evidence into absence",
          "[integration][cell_pg][task_install_candidates]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    TaskResultInstallationRequest request{w.record, w.batch.identity, w.batch.digest};
    SECTION("missing journal") {
        auto result = w.store->lookup_candidate(request);
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == "cell.result_journal_missing");
    }
    SECTION("installed through journal-only path") {
        REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(
            w.store->install_result(w.batch, w.record.claim.task, w.record.claim.generation)));
        auto result = w.store->lookup_candidate(request);
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == "cell.result_installation_unproven");
    }
    SECTION("outstanding journal with terminal task") {
        REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
        // A claimed task may terminalize without claiming any journal installation.
        Args task; task.id(w.record.claim.stream.tenant); task.id(w.record.claim.task);
        sql(f->conn, "UPDATE oly_cell.tasks SET state='terminal',result=''::bytea,claim_until_ms=NULL "
            "WHERE tenant_id=$1 AND task_id=$2", task);
        auto result = w.store->lookup_candidate(request);
        REQUIRE_FALSE(result);
        REQUIRE(result.error().code == "cell.task_not_installable");
    }
}

TEST_CASE("PostgreSQL candidate lookup validates saved canonical bytes reference and identity",
          "[integration][cell_pg][task_install_candidates]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    auto batch = w.batch;
    bool malformed = false;
    bool wrong_reference = false;
    SECTION("malformed OLYB with matching byte digest") { malformed = true; }
    SECTION("deterministic reference mismatch") { wrong_reference = true; }
    SECTION("different authenticated identity in canonical batch") {
        batch.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x81}});
    }
    SECTION("different request digest in canonical batch") {
        batch.digest.hash = sha256(std::vector<std::byte>{std::byte{0x82}});
    }
    SECTION("different stream scope in canonical batch") {
        batch.identity.key.resource.stream = f->next_id<StreamId>();
        batch.guard.partition = partition_for(batch.identity.key.resource);
    }
    auto encoded = encode_commit_batch(batch);
    REQUIRE(encoded);
    auto reference = install_candidate_ref(
        TaskResultKey{w.record.claim.stream, w.record.claim.task, w.record.claim.generation, w.record.claim.attempt}, batch);
    REQUIRE(reference);
    if (malformed) {
        *encoded = {std::byte{'X'}};
        reference->batch_digest = sha256(*encoded);
    }
    if (wrong_reference) reference->id = f->next_id<CommandId>();
    const auto bytea = [](const auto& bytes) {
        constexpr char digits[] = "0123456789abcdef";
        std::string value = "\\x";
        for (auto byte : bytes) {
            const auto b = std::to_integer<unsigned>(byte);
            value.push_back(digits[b >> 4]); value.push_back(digits[b & 15]);
        }
        return value;
    };
    // Valid schema evidence with deliberately invalid application-level canonical data.
    // No trigger is disabled: lookup must independently validate stored candidate bytes.
    Args args;
    args.id(w.record.claim.stream.tenant); args.id(w.record.claim.task);
    args.id(w.record.claim.stream.stream); args.integer(partition_for(w.record.claim.stream).value);
    args.integer(w.record.claim.generation.value); args.integer(w.record.claim.attempt.value);
    args.add(bytea(w.record.payload_digest.bytes)); args.id(reference->id);
    args.add(bytea(reference->batch_digest.bytes)); args.add(bytea(*encoded));
    args.integer(w.record.claim.epoch.value);
    sql(f->conn, "INSERT INTO oly_cell.task_install_candidates "
        "(tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,"
        "candidate_id,batch_digest,batch_bytes,created_epoch) VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11)", args);
    auto result = w.store->lookup_candidate({w.record, w.batch.identity, w.batch.digest});
    REQUIRE_FALSE(result);
    if (wrong_reference) REQUIRE(result.error().code == "cell.storage_corrupt");
    else if (!malformed) REQUIRE(result.error().code == "cell.identity_conflict");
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
    auto stale_lookup = w.store->lookup_candidate({w.record, w.batch.identity, w.batch.digest});
    REQUIRE_FALSE(stale_lookup);
    REQUIRE(stale_lookup.error().code == "cell.stale_owner");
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
    TaskResultInstallationRequest current{request.record, w.batch.identity, w.batch.digest};
    auto current_lookup = w.store->lookup_candidate(current);
    REQUIRE(current_lookup);
    REQUIRE(current_lookup->has_value());
    REQUIRE((**current_lookup).candidate == *retained.candidate);
    REQUIRE((**current_lookup).record.claim.epoch == epoch);
    REQUIRE((**current_lookup).created_epoch == w.batch.guard.epoch);
    auto saved = encode_commit_batch((**current_lookup).batch);
    auto original = encode_commit_batch(w.batch);
    REQUIRE(saved);
    REQUIRE(original);
    REQUIRE(*saved == *original);
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 0, 2);
    auto denied = w.store->confirm_candidate(request);
    REQUIRE_FALSE(denied);
    REQUIRE(denied.error().code == "cell.permission_denied");
    auto denied_lookup = w.store->lookup_candidate(current);
    REQUIRE_FALSE(denied_lookup);
    REQUIRE(denied_lookup.error().code == "cell.permission_denied");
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

TEST_CASE("PostgreSQL candidate prevention is durable exact replay under current authority",
          "[integration][cell_pg][task_install_candidates][prevention]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true);
    const auto request = pending_candidate(w);
    TaskInstallCandidatePrevention& prevention = *w.store;
    const auto first = prevention.prevent_candidate(request);
    REQUIRE(first.observation == TaskBoundaryObservation::confirmed);
    REQUIRE_FALSE(first.replayed);
    auto scope = candidate_scope(w);
    auto saved = sql(f->conn, "SELECT prevented_at_ms,prevention_epoch FROM "
        "oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2", scope);
    REQUIRE(PQntuples(saved) == 1);
    const auto prevented_at = integer(saved, 0, 0);
    REQUIRE(integer(saved, 0, 1) == request.record.claim.epoch.value);
    auto replay_request = request;
    SECTION("same exact request") {}
    SECTION("reopen after prevention reply is discarded") {
        w.store.reset();
        PostgresStoreOptions options; options.connection_string = f->dsn;
        auto reopened = PostgresCellStore::open(options);
        REQUIRE(reopened);
        w.store = std::move(*reopened);
    }
    SECTION("current owner may replay original bytes and reference") {
        replay_request.record.claim.epoch = advance_owner(*f, w);
        const auto stale = w.store->prevent_candidate(request);
        REQUIRE(stale.observation == TaskBoundaryObservation::not_committed);
        REQUIRE(stale.error.code == "cell.stale_owner");
    }
    auto replay = w.store->prevent_candidate(replay_request);
    REQUIRE(replay.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(replay.replayed);
    auto unchanged = sql(f->conn, "SELECT prevented_at_ms,prevention_epoch FROM "
        "oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2", scope);
    REQUIRE(integer(unchanged, 0, 0) == prevented_at);
    REQUIRE(integer(unchanged, 0, 1) == request.record.claim.epoch.value);
    auto original = w.store->retain_candidate(replay_request.record, w.batch);
    REQUIRE(original.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(original.candidate == std::optional<InstallCandidateRef>{request.candidate});
    auto changed = w.batch;
    changed.result.push_back(std::byte{0xa1});
    auto conflict = w.store->retain_candidate(replay_request.record, changed);
    REQUIRE(conflict.boundary.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(conflict.boundary.error.code == "cell.candidate_conflict");
}

TEST_CASE("PostgreSQL prevented candidate is never installed or disclosed as absence",
          "[integration][cell_pg][task_install_candidates][prevention]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true);
    const auto request = pending_candidate(w);
    REQUIRE(w.store->prevent_candidate(request).observation == TaskBoundaryObservation::confirmed);
    SECTION("install confirm and lookup preserve permanent prevention") {
        auto installed = w.store->install_candidate(request);
        REQUIRE(std::holds_alternative<NotCommitted>(installed));
        REQUIRE(std::get<NotCommitted>(installed).reason.code == "cell.candidate_never_install");
        auto confirmed = w.store->confirm_candidate(request);
        REQUIRE_FALSE(confirmed);
        REQUIRE(confirmed.error().code == "cell.candidate_never_install");
        auto found = w.store->lookup_candidate({w.record, w.batch.identity, w.batch.digest});
        REQUIRE_FALSE(found);
        REQUIRE(found.error().code == "cell.candidate_never_install");
        auto page = w.store->scan_candidates(partition_for(w.record.claim.stream), w.record.claim.epoch, 64);
        REQUIRE(page);
        REQUIRE(page->candidates.empty());
        REQUIRE_FALSE(page->next);
    }
    SECTION("plain commit and journal-only install still require candidate") {
        for (auto outcome : {w.store->commit(w.batch),
                w.store->install_result(w.batch, w.record.claim.task, w.record.claim.generation)}) {
            REQUIRE(std::holds_alternative<NotCommitted>(outcome));
            REQUIRE(std::get<NotCommitted>(outcome).reason.code == "cell.candidate_required");
        }
    }
    // Prevention records no external failure, task terminalization or receipt result.
    auto scope = candidate_scope(w);
    auto state = sql(f->conn, "SELECT t.state::text,j.installed_at_ms IS NULL,"
        "c.installed_at_ms IS NULL,c.confirmed_at_ms IS NULL,r.terminal_at_ms IS NULL "
        "FROM oly_cell.tasks t JOIN oly_cell.task_result_journal j USING (tenant_id,task_id,generation,attempt) "
        "JOIN oly_cell.task_install_candidates c USING (tenant_id,task_id,generation,attempt) "
        "JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
        "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action "
        "AND r.command_id=t.origin_command_id WHERE t.tenant_id=$1 AND t.task_id=$2", scope);
    REQUIRE(PQntuples(state) == 1);
    REQUIRE(text(state, 0, 0) == "claimed");
    for (int column = 1; column < 5; ++column) REQUIRE(text(state, 0, column) == "t");
}

TEST_CASE("PostgreSQL installed and confirmed candidates cannot be prevented",
          "[integration][cell_pg][task_install_candidates][prevention]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true);
    const auto request = pending_candidate(w);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_candidate(request)));
    SECTION("installed but not confirmed") {}
    SECTION("confirmed installation") {
        auto proof = w.store->confirm_candidate(request);
        REQUIRE(proof);
        REQUIRE(proof->observation == TaskResultInstallationObservation::confirmed);
    }
    auto prevented = w.store->prevent_candidate(request);
    REQUIRE(prevented.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(prevented.error.code == "cell.candidate_already_installed");
    auto proof = w.store->confirm_candidate(request);
    REQUIRE(proof);
    REQUIRE(proof->observation == TaskResultInstallationObservation::confirmed);
    auto scope = candidate_scope(w);
    auto row = sql(f->conn, "SELECT prevented_at_ms IS NULL,prevention_epoch IS NULL FROM "
        "oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2", scope);
    REQUIRE(text(row, 0, 0) == "t");
    REQUIRE(text(row, 0, 1) == "t");
}

TEST_CASE("PostgreSQL prevention authenticates exact evidence and current authority before replay",
          "[integration][cell_pg][task_install_candidates][prevention]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true);
    const auto original = pending_candidate(w);
    SECTION("first prevention validates all evidence") {
        SECTION("exact pending candidate") {}
        SECTION("missing journal is not a prevention") {
            auto absent = seed(*f, true);
            auto ref = install_candidate_ref(TaskResultKey{absent.record.claim.stream,
                absent.record.claim.task, absent.record.claim.generation, absent.record.claim.attempt}, absent.batch);
            REQUIRE(ref);
            auto result = absent.store->prevent_candidate({absent.record, *ref});
            REQUIRE(result.observation == TaskBoundaryObservation::not_committed);
            return;
        }
        SECTION("outstanding journal without candidate is not a prevention") {
            auto absent = seed(*f, true);
            REQUIRE(absent.store->retain_result(absent.record).observation == TaskBoundaryObservation::confirmed);
            auto ref = install_candidate_ref(TaskResultKey{absent.record.claim.stream,
                absent.record.claim.task, absent.record.claim.generation, absent.record.claim.attempt}, absent.batch);
            REQUIRE(ref);
            auto result = absent.store->prevent_candidate({absent.record, *ref});
            REQUIRE(result.observation == TaskBoundaryObservation::not_committed);
            return;
        }
        SECTION("terminal task with outstanding journal is not a prevention") {
            auto scope = candidate_scope(w);
            sql(f->conn, "UPDATE oly_cell.tasks SET state='terminal',result=''::bytea,claim_until_ms=NULL "
                "WHERE tenant_id=$1 AND task_id=$2", scope);
            auto result = w.store->prevent_candidate(original);
            REQUIRE(result.observation == TaskBoundaryObservation::not_committed);
            return;
        }
        SECTION("terminal origin receipt cannot authorize prevention") {
            auto scope = candidate_scope(w);
            sql(f->conn, "BEGIN");
            Rollback rollback{f->conn};
            sql(f->conn, "UPDATE oly_cell.receipts r SET state='failed',terminal_at_ms=oly_cell.wall_ms(),"
                "retain_until_ms=oly_cell.wall_ms()+86400000,result_code='origin-terminal' "
                "FROM oly_cell.tasks t WHERE t.tenant_id=$1 AND t.task_id=$2 "
                "AND r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
                "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action "
                "AND r.command_id=t.origin_command_id", scope);
            sql(f->conn, "UPDATE oly_cell.inbox i SET state='failed' FROM oly_cell.tasks t "
                "WHERE t.tenant_id=$1 AND t.task_id=$2 AND i.tenant_id=t.tenant_id "
                "AND i.stream_id=t.stream_id AND i.principal_id=t.origin_principal_id "
                "AND i.action=t.origin_action AND i.command_id=t.origin_command_id", scope);
            sql(f->conn, "COMMIT");
            auto result = w.store->prevent_candidate(original);
            REQUIRE(result.observation == TaskBoundaryObservation::not_committed);
            REQUIRE(result.error.code == "cell.result_installation_unproven");
            return;
        }
        SECTION("inactive partition cannot authorize first prevention") {
            Args partition; partition.integer(partition_for(w.record.claim.stream).value);
            sql(f->conn, "UPDATE oly_cell.partitions SET phase='sealed' WHERE partition_id=$1", partition);
            auto result = w.store->prevent_candidate(original);
            REQUIRE(result.observation == TaskBoundaryObservation::not_committed);
            REQUIRE(result.error.code == "cell.stale_owner");
            return;
        }
    }
    SECTION("already prevented still validates evidence and authority") {
        REQUIRE(w.store->prevent_candidate(original).observation == TaskBoundaryObservation::confirmed);
    }
    const auto rejected = [&](const TaskInstallCandidateRequest& request, const char* code = nullptr) {
        auto result = w.store->prevent_candidate(request);
        REQUIRE(result.observation == TaskBoundaryObservation::not_committed);
        REQUIRE_FALSE(result.replayed);
        if (code) REQUIRE(result.error.code == code);
    };
    auto wrong = original;
    ++wrong.record.codec_version; rejected(wrong, "cell.result_conflict");
    wrong = original; wrong.record.payload.push_back(std::byte{0xa2});
    rejected(wrong, "cell.invalid_result_record");
    wrong.record.payload_digest = sha256(wrong.record.payload);
    rejected(wrong, "cell.result_conflict");
    wrong = original; wrong.candidate.id = f->next_id<CommandId>(); rejected(wrong);
    wrong = original; wrong.candidate.batch_digest = sha256(std::vector<std::byte>{std::byte{0xa3}});
    rejected(wrong);
    wrong = original; wrong.record.claim.task = f->next_id<TaskId>(); rejected(wrong);
    wrong = original; wrong.record.claim.stream.stream = f->next_id<StreamId>(); rejected(wrong);
    wrong = original; ++wrong.record.claim.generation.value; rejected(wrong, "cell.stale_generation");
    wrong = original; ++wrong.record.claim.attempt.value; rejected(wrong, "cell.stale_attempt");
    wrong = original; ++wrong.record.claim.epoch.value; rejected(wrong, "cell.stale_owner");
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 0, 2);
    rejected(original, "cell.permission_denied");
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 2, 3);
    rejected(original, "cell.permission_denied");
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 7, 4);
    Args stream; stream.id(w.record.claim.stream.tenant); stream.id(w.record.claim.stream.stream);
    sql(f->conn, "UPDATE oly_cell.stream_heads SET lifecycle='frozen',"
        "state_revision=state_revision+1,policy_revision=policy_revision+1 "
        "WHERE tenant_id=$1 AND stream_id=$2", stream);
    rejected(original, "cell.lifecycle_denied");
}

TEST_CASE("PostgreSQL schema8 prevention is one way and cannot leave cross table half states",
          "[integration][cell_pg][task_install_candidates][prevention]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true);
    const auto request = pending_candidate(w);
    auto scope = candidate_scope(w);
    SECTION("both prevention fields are required and epoch is positive") {
        for (const auto* statement : {
                "UPDATE oly_cell.task_install_candidates SET prevented_at_ms=oly_cell.wall_ms() WHERE tenant_id=$1 AND task_id=$2",
                "UPDATE oly_cell.task_install_candidates SET prevention_epoch=1 WHERE tenant_id=$1 AND task_id=$2",
                "UPDATE oly_cell.task_install_candidates SET prevented_at_ms=oly_cell.wall_ms(),prevention_epoch=0 WHERE tenant_id=$1 AND task_id=$2"})
            require_sql_rejected(f->conn, statement, scope);
    }
    SECTION("prevented row cannot clear change delete install or confirm") {
        REQUIRE(w.store->prevent_candidate(request).observation == TaskBoundaryObservation::confirmed);
        for (const auto* statement : {
                "UPDATE oly_cell.task_install_candidates SET prevented_at_ms=NULL,prevention_epoch=NULL WHERE tenant_id=$1 AND task_id=$2",
                "UPDATE oly_cell.task_install_candidates SET prevented_at_ms=prevented_at_ms+1 WHERE tenant_id=$1 AND task_id=$2",
                "UPDATE oly_cell.task_install_candidates SET prevention_epoch=prevention_epoch+1 WHERE tenant_id=$1 AND task_id=$2",
                "UPDATE oly_cell.task_install_candidates SET batch_bytes=batch_bytes || '\\x00'::bytea WHERE tenant_id=$1 AND task_id=$2",
                "UPDATE oly_cell.task_install_candidates SET confirmed_at_ms=oly_cell.wall_ms() WHERE tenant_id=$1 AND task_id=$2",
                "DELETE FROM oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2"})
            require_sql_rejected(f->conn, statement, scope);
        require_sql_rejected(f->conn,
            "UPDATE oly_cell.task_install_candidates c SET installed_at_ms=oly_cell.wall_ms(),"
            "installed_principal_id=t.origin_principal_id,installed_action=t.origin_action,"
            "installed_command_id=t.origin_command_id,installed_request_digest=r.request_digest "
            "FROM oly_cell.tasks t JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id "
            "AND r.stream_id=t.stream_id AND r.principal_id=t.origin_principal_id "
            "AND r.action=t.origin_action AND r.command_id=t.origin_command_id "
            "WHERE c.tenant_id=$1 AND c.task_id=$2 AND t.tenant_id=c.tenant_id AND t.task_id=c.task_id",
            scope, "P0001");
    }
    SECTION("installed link and prevention cannot be written together") {
        require_sql_rejected(f->conn,
            "UPDATE oly_cell.task_install_candidates SET installed_at_ms=oly_cell.wall_ms(),"
            "prevented_at_ms=oly_cell.wall_ms(),prevention_epoch=created_epoch "
            "WHERE tenant_id=$1 AND task_id=$2", scope);
    }
    SECTION("prevention then task terminalization in one transaction is rejected") {
        sql(f->conn, "BEGIN");
        Rollback rollback{f->conn};
        sql(f->conn, "UPDATE oly_cell.task_install_candidates SET prevented_at_ms=oly_cell.wall_ms(),"
            "prevention_epoch=created_epoch WHERE tenant_id=$1 AND task_id=$2", scope);
        PgResult changed{PQexecParams(f->conn,
            "UPDATE oly_cell.tasks SET state='terminal',result=''::bytea,claim_until_ms=NULL "
            "WHERE tenant_id=$1 AND task_id=$2", static_cast<int>(scope.values.size()),
            nullptr, scope.values.data(), nullptr, nullptr, 0)};
        REQUIRE(static_cast<PGresult*>(changed) != nullptr);
        REQUIRE(PQresultStatus(changed) == PGRES_FATAL_ERROR);
        REQUIRE(std::string{PQresultErrorField(changed, PG_DIAG_SQLSTATE)} == "P0001");
        REQUIRE(std::string{PQresultErrorMessage(changed)}.find("cell.candidate_never_install") != std::string::npos);
        sql(f->conn, "ROLLBACK");
    }
    SECTION("later task or receipt half state cannot bypass existing prevention") {
        REQUIRE(w.store->prevent_candidate(request).observation == TaskBoundaryObservation::confirmed);
        require_sql_rejected(f->conn, "UPDATE oly_cell.tasks SET state='terminal',result=''::bytea,"
            "claim_until_ms=NULL WHERE tenant_id=$1 AND task_id=$2", scope, "P0001");
        require_sql_rejected(f->conn,
            "UPDATE oly_cell.receipts r SET state='failed',result_code='direct-sql',result=''::bytea,"
            "terminal_at_ms=oly_cell.wall_ms(),retain_until_ms=oly_cell.wall_ms()+86400000 "
            "FROM oly_cell.tasks t WHERE t.tenant_id=$1 "
            "AND t.task_id=$2 AND r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
            "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action "
            "AND r.command_id=t.origin_command_id", scope);
        require_sql_rejected(f->conn,
            "UPDATE oly_cell.task_result_journal j SET installed_at_ms=oly_cell.wall_ms(),"
            "installed_principal_id=t.origin_principal_id,installed_action=t.origin_action,"
            "installed_command_id=t.origin_command_id,installed_request_digest=r.request_digest "
            "FROM oly_cell.tasks t JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id "
            "AND r.stream_id=t.stream_id AND r.principal_id=t.origin_principal_id "
            "AND r.action=t.origin_action AND r.command_id=t.origin_command_id "
            "WHERE j.tenant_id=$1 AND j.task_id=$2 AND t.tenant_id=j.tenant_id AND t.task_id=j.task_id",
            scope, "P0001");
    }
    auto state = sql(f->conn, "SELECT t.state::text,j.installed_at_ms IS NULL,c.installed_at_ms IS NULL "
        "FROM oly_cell.tasks t JOIN oly_cell.task_result_journal j USING (tenant_id,task_id,generation,attempt) "
        "JOIN oly_cell.task_install_candidates c USING (tenant_id,task_id,generation,attempt) "
        "WHERE t.tenant_id=$1 AND t.task_id=$2", scope);
    REQUIRE(text(state, 0, 0) == "claimed");
    REQUIRE(text(state, 0, 1) == "t");
    REQUIRE(text(state, 0, 2) == "t");
}

TEST_CASE("PostgreSQL stream lock orders both prevention and candidate installation winners",
          "[integration][cell_pg][task_install_candidates][prevention][concurrency]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true);
    const auto request = pending_candidate(w);
    bool prevent_first = false;
    SECTION("pre read candidate batch cannot install after prevention wins") { prevent_first = true; }
    SECTION("installer queued first wins and prevention cannot confirm") {}
    auto preread = w.store->lookup_candidate({w.record, w.batch.identity, w.batch.digest});
    REQUIRE(preread);
    REQUIRE(preread->has_value());
    REQUIRE((**preread).candidate == request.candidate);
    auto encoded = encode_commit_batch((**preread).batch);
    auto expected = encode_commit_batch(w.batch);
    REQUIRE(encoded);
    REQUIRE(expected);
    REQUIRE(*encoded == *expected);
    auto prevention_connection = observed_store(*f);
    auto installation_connection = observed_store(*f);
    auto& preventer = prevention_connection.store;
    auto& installer = installation_connection.store;
    auto observer = connect(*f);
    Args stream; stream.id(w.record.claim.stream.tenant); stream.id(w.record.claim.stream.stream);
    // Futures precede rollback so failure unwinding releases holder before joining workers.
    std::future<TaskBoundaryOutcome> prevention;
    std::future<WriteOutcome> installation;
    sql(f->conn, "BEGIN");
    Rollback rollback{f->conn};
    sql(f->conn, "SELECT 1 FROM oly_cell.stream_heads WHERE tenant_id=$1 AND stream_id=$2 FOR UPDATE", stream);
    if (prevent_first) {
        prevention = std::async(std::launch::async, [&] { return preventer->prevent_candidate(request); });
        REQUIRE(wait_for_lock(observer.get(), prevention_connection.backend_pid));
        installation = std::async(std::launch::async, [&] { return installer->install_candidate(request); });
        REQUIRE(wait_for_lock(observer.get(), installation_connection.backend_pid));
    } else {
        installation = std::async(std::launch::async, [&] { return installer->install_candidate(request); });
        REQUIRE(wait_for_lock(observer.get(), installation_connection.backend_pid));
        prevention = std::async(std::launch::async, [&] { return preventer->prevent_candidate(request); });
        REQUIRE(wait_for_lock(observer.get(), prevention_connection.backend_pid));
    }
    sql(f->conn, "COMMIT");
    auto prevented = prevention.get();
    auto installed = installation.get();
    if (prevent_first) {
        REQUIRE(prevented.observation == TaskBoundaryObservation::confirmed);
        REQUIRE(std::holds_alternative<NotCommitted>(installed));
        REQUIRE(std::get<NotCommitted>(installed).reason.code == "cell.candidate_never_install");
        auto proof = w.store->confirm_candidate(request);
        REQUIRE_FALSE(proof);
        REQUIRE(proof.error().code == "cell.candidate_never_install");
    } else {
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(installed));
        REQUIRE(prevented.observation == TaskBoundaryObservation::not_committed);
        REQUIRE(prevented.error.code == "cell.candidate_already_installed");
        auto proof = w.store->confirm_candidate(request);
        REQUIRE(proof);
        REQUIRE(proof->observation == TaskResultInstallationObservation::confirmed);
    }
}

TEST_CASE("PostgreSQL prevention changes candidate tuple to fence old repeatable read writers",
          "[integration][cell_pg][task_install_candidates][prevention][concurrency]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true);
    SECTION("snapshot before candidate insert cannot terminalize task after prevention") {
        REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
        auto old = connect(*f);
        auto scope = candidate_scope(w);
        sql(old.get(), "BEGIN ISOLATION LEVEL REPEATABLE READ");
        Rollback rollback{old.get()};
        auto absent = sql(old.get(), "SELECT 1 FROM oly_cell.task_install_candidates "
            "WHERE tenant_id=$1 AND task_id=$2", scope);
        REQUIRE(PQntuples(absent) == 0);
        auto retained = w.store->retain_candidate(w.record, w.batch);
        REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
        REQUIRE(retained.candidate);
        const TaskInstallCandidateRequest request{w.record, *retained.candidate};
        REQUIRE(w.store->prevent_candidate(request).observation == TaskBoundaryObservation::confirmed);
        auto still_absent = sql(old.get(), "SELECT 1 FROM oly_cell.task_install_candidates "
            "WHERE tenant_id=$1 AND task_id=$2", scope);
        REQUIRE(PQntuples(still_absent) == 0);
        // This task transition is legal under schema 2; only the new stream version
        // barrier can stop a snapshot that cannot see the candidate at all.
        PgResult terminal{PQexecParams(old.get(), "UPDATE oly_cell.tasks SET state='terminal',"
            "result=''::bytea,claim_until_ms=NULL WHERE tenant_id=$1 AND task_id=$2",
            static_cast<int>(scope.values.size()), nullptr, scope.values.data(), nullptr, nullptr, 0)};
        REQUIRE(static_cast<PGresult*>(terminal) != nullptr);
        REQUIRE(PQresultStatus(terminal) == PGRES_FATAL_ERROR);
        REQUIRE(std::string{PQresultErrorField(terminal, PG_DIAG_SQLSTATE)} == "40001");
        return;
    }
    SECTION("snapshot includes pending candidate") {
    const auto request = pending_candidate(w);
    auto old = connect(*f);
    auto scope = candidate_scope(w);
    sql(old.get(), "BEGIN ISOLATION LEVEL REPEATABLE READ");
    Rollback rollback{old.get()};
    auto snapshot = sql(old.get(), "SELECT prevented_at_ms IS NULL,xmin::text FROM "
        "oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2", scope);
    REQUIRE(PQntuples(snapshot) == 1);
    REQUIRE(text(snapshot, 0, 0) == "t");
    REQUIRE(w.store->prevent_candidate(request).observation == TaskBoundaryObservation::confirmed);
    auto stale = sql(old.get(), "SELECT prevented_at_ms IS NULL,xmin::text FROM "
        "oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2", scope);
    REQUIRE(text(stale, 0, 0) == "t");
    REQUIRE(text(stale, 0, 1) == text(snapshot, 0, 1));
    auto current = sql(f->conn, "SELECT prevented_at_ms IS NOT NULL,xmin::text FROM "
        "oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2", scope);
    REQUIRE(text(current, 0, 0) == "t");
    REQUIRE(text(current, 0, 1) != text(snapshot, 0, 1));
    const char* statement = nullptr;
    SECTION("old SELECT FOR UPDATE must serialize rather than lock stale absence") {
        statement = "SELECT 1 FROM oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2 FOR UPDATE";
    }
    SECTION("old schema7 installed link UPDATE must serialize") {
        statement = "UPDATE oly_cell.task_install_candidates c SET installed_at_ms=oly_cell.wall_ms(),"
            "installed_principal_id=t.origin_principal_id,installed_action=t.origin_action,"
            "installed_command_id=t.origin_command_id,installed_request_digest=r.request_digest "
            "FROM oly_cell.tasks t JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id "
            "AND r.stream_id=t.stream_id AND r.principal_id=t.origin_principal_id "
            "AND r.action=t.origin_action AND r.command_id=t.origin_command_id "
            "WHERE c.tenant_id=$1 AND c.task_id=$2 AND t.tenant_id=c.tenant_id AND t.task_id=c.task_id";
    }
    REQUIRE(statement != nullptr);
    PgResult attempted{PQexecParams(old.get(), statement, static_cast<int>(scope.values.size()),
                                   nullptr, scope.values.data(), nullptr, nullptr, 0)};
    REQUIRE(static_cast<PGresult*>(attempted) != nullptr);
    REQUIRE(PQresultStatus(attempted) == PGRES_FATAL_ERROR);
    REQUIRE(std::string{PQresultErrorField(attempted, PG_DIAG_SQLSTATE)} == "40001");
    sql(old.get(), "ROLLBACK");
    auto replay = w.store->prevent_candidate(request);
    REQUIRE(replay.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(replay.replayed);
    }
}

TEST_CASE("PostgreSQL successor absence requires the exact permanently prevented root",
          "[integration][cell_pg][task_install_candidates][successor_proposal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true, true);
    const auto fresh = fresh_proposal(w);
    TaskInstallSuccessorProposalStore& proposals = *w.store;
    SECTION("missing original journal cannot disclose absence or retain") {
        auto ref = install_candidate_ref(TaskResultKey{w.record.claim.stream, w.record.claim.task,
            w.record.claim.generation, w.record.claim.attempt}, w.batch);
        REQUIRE(ref);
        REQUIRE_FALSE(proposals.lookup_successor_proposal({w.record, *ref}));
        REQUIRE(proposals.retain_successor_proposal(w.record, *ref, fresh).boundary.observation ==
                TaskBoundaryObservation::not_committed);
    }
    SECTION("original journal without root cannot disclose absence or retain") {
        REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
        auto ref = install_candidate_ref(TaskResultKey{w.record.claim.stream, w.record.claim.task,
            w.record.claim.generation, w.record.claim.attempt}, w.batch);
        REQUIRE(ref);
        REQUIRE_FALSE(proposals.lookup_successor_proposal({w.record, *ref}));
        REQUIRE(proposals.retain_successor_proposal(w.record, *ref, fresh).boundary.observation ==
                TaskBoundaryObservation::not_committed);
    }
    SECTION("pending installed and confirmed roots never qualify") {
        const auto root = pending_candidate(w);
        SECTION("pending root") {}
        SECTION("installed root") {
            REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_candidate(root)));
        }
        SECTION("confirmed root") {
            REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_candidate(root)));
            auto confirmed = w.store->confirm_candidate(root);
            REQUIRE(confirmed);
            REQUIRE(confirmed->observation == TaskResultInstallationObservation::confirmed);
        }
        REQUIRE_FALSE(proposals.lookup_successor_proposal(root));
        auto denied = proposals.retain_successor_proposal(w.record, root.candidate, fresh);
        REQUIRE(denied.boundary.observation == TaskBoundaryObservation::not_committed);
    }
    SECTION("only exact prevented root returns absence and absence reserves nothing") {
        const auto root = pending_candidate(w);
        REQUIRE(w.store->prevent_candidate(root).observation == TaskBoundaryObservation::confirmed);
        auto absent = proposals.lookup_successor_proposal(root);
        REQUIRE(absent);
        REQUIRE_FALSE(absent->has_value());
        auto wrong = root;
        wrong.candidate.id = f->next_id<CommandId>();
        REQUIRE_FALSE(proposals.lookup_successor_proposal(wrong));
        wrong = root;
        wrong.candidate.batch_digest = sha256(std::vector<std::byte>{std::byte{0xc2}});
        REQUIRE_FALSE(proposals.lookup_successor_proposal(wrong));
        auto same_root = proposals.retain_successor_proposal(w.record, root.candidate, w.batch);
        REQUIRE(same_root.boundary.observation == TaskBoundaryObservation::not_committed);
        auto other = observed_store(*f);
        auto retained = other.store->retain_successor_proposal(w.record, root.candidate, fresh);
        REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
        REQUIRE(retained.candidate);
        REQUIRE(*retained.candidate != root.candidate);
        require_successor_lookup(*w.store, root, *retained.candidate, fresh, fresh.guard.epoch);
    }
}

TEST_CASE("PostgreSQL successor proposal preserves canonical evidence across replay reopen and ownership",
          "[integration][cell_pg][task_install_candidates][successor_proposal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true, true);
    auto root = pending_candidate(w);
    REQUIRE(w.store->prevent_candidate(root).observation == TaskBoundaryObservation::confirmed);
    // Creation belongs to the current owner, not the epoch that created/prevented the root.
    root.record.claim.epoch = advance_owner(*f, w);
    auto fresh = fresh_proposal(w);
    fresh.guard.epoch = root.record.claim.epoch;
    auto expected = install_candidate_ref(TaskResultKey{root.record.claim.stream, root.record.claim.task,
        root.record.claim.generation, root.record.claim.attempt}, fresh);
    REQUIRE(expected);
    auto first = w.store->retain_successor_proposal(root.record, root.candidate, fresh);
    REQUIRE(first.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE_FALSE(first.boundary.replayed);
    REQUIRE(first.candidate == *expected);
    auto scope = candidate_scope(w);
    auto saved = sql(f->conn, "SELECT created_epoch,created_at_ms FROM oly_cell.task_candidate_successor_proposals "
        "WHERE tenant_id=$1 AND task_id=$2", scope);
    REQUIRE(PQntuples(saved) == 1);
    const auto created_at = integer(saved, 0, 1);
    REQUIRE(integer(saved, 0, 0) == fresh.guard.epoch.value);
    SECTION("identical replay") {}
    SECTION("reopen after first reply was discarded") {
        w.store.reset();
        PostgresStoreOptions options; options.connection_string = f->dsn;
        auto reopened = PostgresCellStore::open(options);
        REQUIRE(reopened);
        w.store = std::move(*reopened);
    }
    SECTION("new owner replays exact saved batch without rewriting old guard") {
        const auto stale_root = root;
        root.record.claim.epoch = advance_owner(*f, w);
        REQUIRE_FALSE(w.store->lookup_successor_proposal(stale_root));
        auto stale = w.store->retain_successor_proposal(stale_root.record, root.candidate, fresh);
        REQUIRE(stale.boundary.observation == TaskBoundaryObservation::not_committed);
        REQUIRE(stale.boundary.error.code == "cell.stale_owner");
        Args stream; stream.id(root.record.claim.stream.tenant); stream.id(root.record.claim.stream.stream);
        sql(f->conn, "UPDATE oly_cell.stream_heads SET state_revision=state_revision+1,"
            "policy_revision=policy_revision+1 WHERE tenant_id=$1 AND stream_id=$2", stream);
    }
    auto replay = w.store->retain_successor_proposal(root.record, root.candidate, fresh);
    REQUIRE(replay.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(replay.boundary.replayed);
    REQUIRE(replay.candidate == *expected);
    require_successor_lookup(*w.store, root, *expected, fresh, fresh.guard.epoch);
    auto unchanged = sql(f->conn, "SELECT created_epoch,created_at_ms FROM oly_cell.task_candidate_successor_proposals "
        "WHERE tenant_id=$1 AND task_id=$2", scope);
    REQUIRE(PQntuples(unchanged) == 1);
    REQUIRE(integer(unchanged, 0, 0) == fresh.guard.epoch.value);
    REQUIRE(integer(unchanged, 0, 1) == created_at);
}

TEST_CASE("PostgreSQL successor proposal serializes competing stores to one immutable winner",
          "[integration][cell_pg][task_install_candidates][successor_proposal][concurrency]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true, true);
    const auto root = pending_candidate(w);
    REQUIRE(w.store->prevent_candidate(root).observation == TaskBoundaryObservation::confirmed);
    const auto fresh = fresh_proposal(w);
    auto different = fresh;
    different.result.push_back(std::byte{0xc3});
    auto first = observed_store(*f);
    auto second = observed_store(*f);
    auto observer = connect(*f);
    std::future<TaskInstallCandidateOutcome> winner;
    std::future<TaskInstallCandidateOutcome> loser;
    Args stream; stream.id(w.record.claim.stream.tenant); stream.id(w.record.claim.stream.stream);
    sql(f->conn, "BEGIN");
    Rollback rollback{f->conn};
    sql(f->conn, "SELECT 1 FROM oly_cell.stream_heads WHERE tenant_id=$1 AND stream_id=$2 FOR UPDATE", stream);
    winner = std::async(std::launch::async, [&] {
        return first.store->retain_successor_proposal(root.record, root.candidate, fresh);
    });
    REQUIRE(wait_for_lock(observer.get(), first.backend_pid));
    loser = std::async(std::launch::async, [&] {
        return second.store->retain_successor_proposal(root.record, root.candidate, different);
    });
    REQUIRE(wait_for_lock(observer.get(), second.backend_pid));
    sql(f->conn, "COMMIT");
    const auto won = winner.get();
    const auto lost = loser.get();
    REQUIRE(won.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(won.candidate);
    REQUIRE(lost.boundary.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(lost.boundary.error.code == "cell.successor_proposal_conflict");
    REQUIRE(lost.candidate);
    REQUIRE(*lost.candidate != *won.candidate);
    auto replay = second.store->retain_successor_proposal(root.record, root.candidate, fresh);
    REQUIRE(replay.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(replay.boundary.replayed);
    REQUIRE(replay.candidate == won.candidate);
    auto conflict = first.store->retain_successor_proposal(root.record, root.candidate, different);
    REQUIRE(conflict.boundary.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(conflict.boundary.error.code == lost.boundary.error.code);
    REQUIRE(conflict.candidate == lost.candidate);
    auto scope = candidate_scope(w);
    auto rows = sql(f->conn, "SELECT count(*) FROM oly_cell.task_candidate_successor_proposals "
        "WHERE tenant_id=$1 AND task_id=$2", scope);
    REQUIRE(integer(rows, 0, 0) == 1);
    require_successor_lookup(*w.store, root, *won.candidate, fresh, fresh.guard.epoch);
}

TEST_CASE("PostgreSQL successor proposal authenticates original root fresh identity and current guards",
          "[integration][cell_pg][task_install_candidates][successor_proposal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true, true);
    const auto root = pending_candidate(w);
    REQUIRE(w.store->prevent_candidate(root).observation == TaskBoundaryObservation::confirmed);
    auto fresh = fresh_proposal(w);
    SECTION("before first proposal") {}
    SECTION("saved proposal never bypasses authentication on replay or lookup") {
        REQUIRE(w.store->retain_successor_proposal(root.record, root.candidate, fresh).boundary.observation ==
                TaskBoundaryObservation::confirmed);
    }
    const auto rejected = [&](const TaskInstallCandidateRequest& request, const CommitBatch& batch,
                              const char* expected_error = nullptr) {
        auto outcome = w.store->retain_successor_proposal(request.record, request.candidate, batch);
        REQUIRE(outcome.boundary.observation == TaskBoundaryObservation::not_committed);
        REQUIRE_FALSE(outcome.boundary.replayed);
        if (expected_error) REQUIRE(outcome.boundary.error.code == expected_error);
    };
    const auto wrong_root = [&](const TaskInstallCandidateRequest& request) {
        rejected(request, fresh);
        REQUIRE_FALSE(w.store->lookup_successor_proposal(request));
    };
    auto wrong = root;
    ++wrong.record.codec_version; wrong_root(wrong);
    wrong = root; wrong.record.payload.push_back(std::byte{0xc4}); wrong_root(wrong);
    wrong.record.payload_digest = sha256(wrong.record.payload); wrong_root(wrong);
    wrong = root; wrong.candidate.id = f->next_id<CommandId>(); wrong_root(wrong);
    wrong = root; wrong.candidate.batch_digest = sha256(std::vector<std::byte>{std::byte{0xc5}}); wrong_root(wrong);
    wrong = root; wrong.record.claim.task = f->next_id<TaskId>(); wrong_root(wrong);
    wrong = root; wrong.record.claim.stream.stream = f->next_id<StreamId>(); wrong_root(wrong);
    wrong = root; wrong.record.claim.stream.tenant = f->next_id<TenantId>(); wrong_root(wrong);
    wrong = root; ++wrong.record.claim.generation.value; wrong_root(wrong);
    wrong = root; ++wrong.record.claim.attempt.value; wrong_root(wrong);
    wrong = root; ++wrong.record.claim.epoch.value; wrong_root(wrong);
    auto batch = fresh;
    ++batch.identity.format; rejected(root, batch);
    batch = fresh;
    batch.identity.authentication = sha256(std::vector<std::byte>{std::byte{0xc6}});
    rejected(root, batch, "cell.identity_conflict");
    batch = fresh; ++batch.identity.issuer_generation.value; rejected(root, batch, "cell.identity_conflict");
    batch = fresh; ++batch.identity.issued_at.value; rejected(root, batch, "cell.identity_conflict");
    batch = fresh; ++batch.identity.admission_until.value; rejected(root, batch, "cell.identity_conflict");
    batch = fresh; batch.identity.key.command = f->next_id<CommandId>(); rejected(root, batch, "cell.identity_conflict");
    batch = fresh; batch.identity.key.principal = f->next_id<PrincipalId>(); rejected(root, batch, "cell.identity_conflict");
    batch = fresh; batch.identity.key.action += ".forged"; rejected(root, batch, "cell.identity_conflict");
    batch = fresh; batch.identity.key.resource.stream = f->next_id<StreamId>(); rejected(root, batch);
    batch = fresh; batch.identity.key.resource.tenant = f->next_id<TenantId>(); rejected(root, batch);
    batch = fresh; ++batch.digest.version; rejected(root, batch, "cell.invalid_command");
    batch = fresh; batch.digest.hash = sha256(std::vector<std::byte>{std::byte{0xc7}});
    rejected(root, batch, "cell.identity_conflict");
    batch = fresh; ++batch.guard.epoch.value; rejected(root, batch);
    batch = fresh; batch.guard.partition = PartitionId{virtual_partition_count}; rejected(root, batch);
    batch = fresh; batch.guard.required_permissions = 0; rejected(root, batch);
    batch = fresh; batch.guard.required_permissions = 2; rejected(root, batch);
    // Each component of the full expected head version must independently fence a new batch.
    batch = fresh; ++batch.guard.expected.head.value; rejected(root, batch);
    batch = fresh; ++batch.guard.expected.state.value; rejected(root, batch);
    batch = fresh; ++batch.guard.expected.policy.value; rejected(root, batch);
    batch = fresh; ++batch.guard.expected.acl.value; rejected(root, batch);
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 0, 2);
    rejected(root, fresh);
    REQUIRE_FALSE(w.store->lookup_successor_proposal(root));
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 2, 3);
    rejected(root, fresh);
    REQUIRE_FALSE(w.store->lookup_successor_proposal(root));
    f->set_acl(w.record.claim.stream, w.batch.identity.key.principal, 7, 4);
    fresh.guard.expected.acl = Revision{4};
    Args stream; stream.id(w.record.claim.stream.tenant); stream.id(w.record.claim.stream.stream);
    sql(f->conn, "UPDATE oly_cell.stream_heads SET lifecycle='frozen',state_revision=state_revision+1,"
        "policy_revision=policy_revision+1 WHERE tenant_id=$1 AND stream_id=$2", stream);
    rejected(root, fresh);
    REQUIRE_FALSE(w.store->lookup_successor_proposal(root));
}

TEST_CASE("PostgreSQL successor proposal is evidence only and cannot install or mutate business state",
          "[integration][cell_pg][task_install_candidates][successor_proposal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true, true);
    const auto root = pending_candidate(w);
    REQUIRE(w.store->prevent_candidate(root).observation == TaskBoundaryObservation::confirmed);
    auto scope = candidate_scope(w);
    const auto snapshot = [&] {
        auto rows = sql(f->conn, "SELECT row_to_json(t)::text,row_to_json(j)::text,row_to_json(c)::text,"
            "row_to_json(r)::text,row_to_json(h)::text,"
            "(SELECT count(*) FROM oly_cell.facts x WHERE x.tenant_id=t.tenant_id AND x.stream_id=t.stream_id),"
            "(SELECT count(*) FROM oly_cell.tasks x WHERE x.tenant_id=t.tenant_id AND x.stream_id=t.stream_id),"
            "(SELECT count(*) FROM oly_cell.receipts x WHERE x.tenant_id=t.tenant_id AND x.stream_id=t.stream_id) "
            "FROM oly_cell.tasks t JOIN oly_cell.task_result_journal j USING (tenant_id,task_id,generation,attempt) "
            "JOIN oly_cell.task_install_candidates c USING (tenant_id,task_id,generation,attempt) "
            "JOIN oly_cell.stream_heads h ON h.tenant_id=t.tenant_id AND h.stream_id=t.stream_id "
            "JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
            "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action "
            "AND r.command_id=t.origin_command_id WHERE t.tenant_id=$1 AND t.task_id=$2", scope);
        REQUIRE(PQntuples(rows) == 1);
        std::vector<std::string> saved;
        for (int column = 0; column < 8; ++column) saved.push_back(text(rows, 0, column));
        return saved;
    };
    const auto before = snapshot();
    auto fresh = fresh_proposal(w);
    fresh.facts.push_back(FactDraft{f->next_id<EventId>(), 1, "successor.evidence",
                                   {std::byte{0xc8}}, std::nullopt});
    TaskRecord child;
    child.id = f->next_id<TaskId>();
    child.stream = w.record.claim.stream;
    child.origin = fresh.identity.key.command;
    child.ready_at = UnixMillis{f->now};
    child.input = {std::byte{0xc9}};
    fresh.tasks.push_back(child);
    auto retained = w.store->retain_successor_proposal(root.record, root.candidate, fresh);
    REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(retained.candidate);
    require_successor_lookup(*w.store, root, *retained.candidate, fresh, fresh.guard.epoch);
    const TaskInstallCandidateRequest proposal{root.record, *retained.candidate};
    auto attempted = w.store->install_candidate(proposal);
    REQUIRE(std::holds_alternative<NotCommitted>(attempted));
    REQUIRE_FALSE(w.store->confirm_candidate(proposal));
    auto original = w.store->install_candidate(root);
    REQUIRE(std::holds_alternative<NotCommitted>(original));
    REQUIRE(std::get<NotCommitted>(original).reason.code == "cell.candidate_never_install");
    for (const auto& batch : {w.batch, fresh}) {
        for (const auto& outcome : {w.store->commit(batch),
                w.store->install_result(batch, w.record.claim.task, w.record.claim.generation)}) {
            REQUIRE(std::holds_alternative<NotCommitted>(outcome));
            REQUIRE(std::get<NotCommitted>(outcome).reason.code == "cell.candidate_required");
        }
    }
    auto page = w.store->scan_candidates(partition_for(w.record.claim.stream), w.record.claim.epoch, 64);
    REQUIRE(page);
    REQUIRE(page->candidates.empty());
    REQUIRE_FALSE(page->next);
    auto dispatch = w.store->begin_dispatch({w.record.claim, "supplier", "effect", true});
    REQUIRE(dispatch.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(dispatch.error.code == "cell.result_retained");
    REQUIRE(snapshot() == before);
    require_successor_lookup(*w.store, root, *retained.candidate, fresh, fresh.guard.epoch);
}

TEST_CASE("PostgreSQL schema9 successor proposals reject SQL mutation deletion and ineligible roots",
          "[integration][cell_pg][task_install_candidates][successor_proposal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, true, true);
    const auto root = pending_candidate(w);
    const auto fresh = fresh_proposal(w);
    const auto reference = install_candidate_ref(TaskResultKey{w.record.claim.stream, w.record.claim.task,
        w.record.claim.generation, w.record.claim.attempt}, fresh);
    REQUIRE(reference);
    auto encoded = encode_commit_batch(fresh);
    REQUIRE(encoded);
    const auto bytea = [](const auto& bytes) {
        constexpr char digits[] = "0123456789abcdef";
        std::string value = "\\x";
        for (auto byte : bytes) {
            const auto b = std::to_integer<unsigned>(byte);
            value.push_back(digits[b >> 4]); value.push_back(digits[b & 15]);
        }
        return value;
    };
    auto scope = candidate_scope(w);
    auto insert_args = candidate_scope(w);
    insert_args.id(reference->id);
    insert_args.add(bytea(reference->batch_digest.bytes));
    insert_args.add(bytea(*encoded));
    insert_args.integer(fresh.guard.epoch.value);
    const std::string insert = "INSERT INTO oly_cell.task_candidate_successor_proposals "
        "(tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,"
        "predecessor_id,predecessor_batch_digest,candidate_id,batch_digest,batch_bytes,created_epoch) SELECT ";
    const std::string source = " FROM oly_cell.task_install_candidates c WHERE c.tenant_id=$1 AND c.task_id=$2"
        " AND octet_length($3::bytea)=16 AND octet_length($4::bytea)=32"
        " AND octet_length($5::bytea)>0 AND $6::bigint>0";
    const std::string exact = "c.tenant_id,c.task_id,c.stream_id,c.partition_id,c.generation,c.attempt,"
        "c.original_payload_digest,c.candidate_id,c.batch_digest,$3::bytea,$4::bytea,$5::bytea,$6::bigint";
    SECTION("direct SQL requires permanent predecessor prevention") {
        require_sql_rejected(f->conn, (insert + exact + source).c_str(), insert_args, "P0001");
        auto rows = sql(f->conn, "SELECT 1 FROM oly_cell.task_candidate_successor_proposals "
            "WHERE tenant_id=$1 AND task_id=$2", scope);
        REQUIRE(PQntuples(rows) == 0);
        return;
    }
    SECTION("cross scope and immutable proposal fields are protected") {
        REQUIRE(w.store->prevent_candidate(root).observation == TaskBoundaryObservation::confirmed);
        // The source always selects this root: malformed INSERTs cannot pass vacuously.
        for (const auto* fields : {
                "'\\x00000000000000000000000000000000'::bytea,c.task_id,c.stream_id,c.partition_id,c.generation,c.attempt,c.original_payload_digest,c.candidate_id,c.batch_digest,$3::bytea,$4::bytea,$5::bytea,$6::bigint",
                "c.tenant_id,c.task_id,'\\x00000000000000000000000000000000'::bytea,c.partition_id,c.generation,c.attempt,c.original_payload_digest,c.candidate_id,c.batch_digest,$3::bytea,$4::bytea,$5::bytea,$6::bigint",
                "c.tenant_id,c.task_id,c.stream_id,(c.partition_id+1)%65536,c.generation,c.attempt,c.original_payload_digest,c.candidate_id,c.batch_digest,$3::bytea,$4::bytea,$5::bytea,$6::bigint",
                "c.tenant_id,c.task_id,c.stream_id,c.partition_id,c.generation+1,c.attempt,c.original_payload_digest,c.candidate_id,c.batch_digest,$3::bytea,$4::bytea,$5::bytea,$6::bigint",
                "c.tenant_id,c.task_id,c.stream_id,c.partition_id,c.generation,c.attempt+1,c.original_payload_digest,c.candidate_id,c.batch_digest,$3::bytea,$4::bytea,$5::bytea,$6::bigint",
                "c.tenant_id,c.task_id,c.stream_id,c.partition_id,c.generation,c.attempt,$4::bytea,c.candidate_id,c.batch_digest,$3::bytea,$4::bytea,$5::bytea,$6::bigint",
                "c.tenant_id,c.task_id,c.stream_id,c.partition_id,c.generation,c.attempt,c.original_payload_digest,$3::bytea,c.batch_digest,$3::bytea,$4::bytea,$5::bytea,$6::bigint",
                "c.tenant_id,c.task_id,c.stream_id,c.partition_id,c.generation,c.attempt,c.original_payload_digest,c.candidate_id,$4::bytea,$3::bytea,$4::bytea,$5::bytea,$6::bigint",
                "c.tenant_id,c.task_id,c.stream_id,c.partition_id,c.generation,c.attempt,c.original_payload_digest,c.candidate_id,c.batch_digest,c.candidate_id,c.batch_digest,c.batch_bytes,$6::bigint",
                "c.tenant_id,c.task_id,c.stream_id,c.partition_id,c.generation,c.attempt,c.original_payload_digest,c.candidate_id,c.batch_digest,$3::bytea,$4::bytea,$5::bytea,$6::bigint+1"}) {
            CAPTURE(fields);
            require_sql_rejected(f->conn, (insert + fields + source).c_str(), insert_args);
        }
        auto absent = w.store->lookup_successor_proposal(root);
        REQUIRE(absent);
        REQUIRE_FALSE(absent->has_value());
        auto retained = w.store->retain_successor_proposal(root.record, root.candidate, fresh);
        REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
        REQUIRE(retained.candidate == *reference);
        auto saved = sql(f->conn, "SELECT row_to_json(p)::text FROM oly_cell.task_candidate_successor_proposals p "
            "WHERE tenant_id=$1 AND task_id=$2", scope);
        REQUIRE(PQntuples(saved) == 1);
        const auto original = text(saved, 0, 0);
        for (const auto* assignment : {
                "tenant_id='\\x00000000000000000000000000000000'::bytea",
                "task_id='\\x00000000000000000000000000000000'::bytea",
                "stream_id='\\x00000000000000000000000000000000'::bytea",
                "partition_id=(partition_id+1)%65536", "generation=generation+1", "attempt=attempt+1",
                "original_payload_digest=batch_digest", "predecessor_id=candidate_id",
                "predecessor_batch_digest=batch_digest", "candidate_id=predecessor_id",
                "batch_digest=predecessor_batch_digest", "batch_bytes=batch_bytes || '\\x00'::bytea",
                "created_epoch=created_epoch+1", "created_at_ms=created_at_ms+1"}) {
            CAPTURE(assignment);
            const auto update = std::string{"UPDATE oly_cell.task_candidate_successor_proposals SET "} +
                assignment + " WHERE tenant_id=$1 AND task_id=$2";
            require_sql_rejected(f->conn, update.c_str(), scope, "P0001");
        }
        require_sql_rejected(f->conn, "DELETE FROM oly_cell.task_candidate_successor_proposals "
            "WHERE tenant_id=$1 AND task_id=$2", scope, "P0001");
        auto unchanged = sql(f->conn, "SELECT row_to_json(p)::text FROM oly_cell.task_candidate_successor_proposals p "
            "WHERE tenant_id=$1 AND task_id=$2", scope);
        REQUIRE(PQntuples(unchanged) == 1);
        REQUIRE(text(unchanged, 0, 0) == original);
        require_successor_lookup(*w.store, root, *reference, fresh, fresh.guard.epoch);
    }
}
