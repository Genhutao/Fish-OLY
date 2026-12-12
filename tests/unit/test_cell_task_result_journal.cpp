// OLY_PG_DSN explicitly opts into a test database; all task data uses isolated tenants.
#include "support/cell_pg_fixture.hpp"
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/core/hash.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <fstream>
#include <iterator>
#include <variant>

using namespace oly;
using namespace oly::cell;
using namespace oly::test::cell_pg;

namespace {
void apply_journal_migrations(PGconn* conn) {
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization",
                             "0006_task_result_journal"}) {
        Args args;
        args.add(name);
        auto installed = sql(conn,
            "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate = $1", args);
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

struct World {
    std::unique_ptr<PostgresCellStore> store;
    AdmissionRequest admission;
    TaskDispatchIntent intent;
    TaskResultRecord record;
};

TaskId add_task(Fixture& f, const World& w) {
    const auto task = f.next_id<TaskId>();
    const auto& key = w.admission.identity.key;
    Args args;
    args.id(key.resource.tenant);
    args.id(task);
    args.id(key.resource.stream);
    args.integer(partition_for(key.resource).value);
    args.id(key.principal);
    args.add(key.action);
    args.id(key.command);
    sql(f.conn,
        "INSERT INTO oly_cell.tasks (tenant_id,task_id,stream_id,partition_id,origin_principal_id,"
        "origin_action,origin_command_id,ready_at_ms,input) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,oly_cell.wall_ms(),''::bytea)", args);
    Args claim;
    claim.id(key.resource.tenant);
    claim.id(task);
    sql(f.conn, "UPDATE oly_cell.tasks SET state='claimed',generation=2,attempt=1,"
        "claim_until_ms=oly_cell.wall_ms()+60000 WHERE tenant_id=$1 AND task_id=$2", claim);
    return task;
}

World seed(Fixture& f) {
    apply_journal_migrations(f.conn);
    World w;
    const StreamKey stream{f.next_id<TenantId>(), f.next_id<StreamId>()};
    const auto authority = f.seed(stream);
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
    PostgresStoreOptions options;
    options.connection_string = f.dsn;
    auto opened = PostgresCellStore::open(options);
    REQUIRE(opened);
    w.store = std::move(*opened);
    auto& admission = w.admission;
    admission.identity.key = {stream, principal, "journal.test", f.next_id<CommandId>()};
    admission.identity.issuer_generation = Generation{1};
    admission.identity.issued_at = UnixMillis{f.now - 1000};
    admission.identity.admission_until = UnixMillis{f.now + 60000};
    admission.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x53}});
    admission.digest = {1, admission.identity.authentication};
    admission.guard = {partition_for(stream), authority.epoch,
                       {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 6};
    admission.now = UnixMillis{f.now};
    admission.canonical_input = {std::byte{1}};
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->admit(admission)));
    w.intent = {{add_task(f, w), stream, authority.epoch, Generation{2}, Attempt{1}},
                "journal-test", "stable-effect", true};
    w.record = {w.intent.claim, 1, {std::byte{0}, std::byte{0xff}, std::byte{7}}, {}};
    w.record.payload_digest = sha256(w.record.payload);
    return w;
}

CommitBatch result_batch(const World& w) {
    CommitBatch batch;
    batch.identity = w.admission.identity;
    batch.digest = w.admission.digest;
    batch.guard = w.admission.guard;
    batch.now = w.admission.now;
    batch.result_code = "ok";
    batch.result = {std::byte{0x81}};
    batch.retain_until = UnixMillis{w.admission.now.value + 86400000};
    return batch;
}

TaskResultPage scan(World& w, std::uint32_t limit = 64,
                    const std::optional<TaskResultKey>& after = std::nullopt) {
    auto page = w.store->scan_retained_results(partition_for(w.intent.claim.stream),
                                               w.intent.claim.epoch, limit, after);
    REQUIRE(page);
    return std::move(*page);
}

void expire(Fixture& f, const World& w) {
    Args args;
    args.id(w.intent.claim.stream.tenant);
    args.id(w.intent.claim.task);
    sql(f.conn, "UPDATE oly_cell.tasks SET claim_until_ms=oly_cell.wall_ms()-1 "
        "WHERE tenant_id=$1 AND task_id=$2", args);
}
} // namespace

TEST_CASE("Task result journal persists opaque evidence across adapter reopen", "[integration][cell_pg][result-journal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    auto retained = w.store->retain_result(w.record);
    REQUIRE(retained.observation == TaskBoundaryObservation::confirmed);
    REQUIRE_FALSE(retained.replayed);
    auto repeat = w.store->retain_result(w.record);
    REQUIRE(repeat.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(repeat.replayed);
    w.store.reset();
    PostgresStoreOptions options;
    options.connection_string = f->dsn;
    auto reopened = PostgresCellStore::open(options);
    REQUIRE(reopened);
    w.store = std::move(*reopened);
    auto page = scan(w);
    REQUIRE(page.records.size() == 1);
    REQUIRE(page.records[0].claim.stream == w.record.claim.stream);
    REQUIRE(page.records[0].claim.task == w.record.claim.task);
    REQUIRE(page.records[0].claim.epoch == w.record.claim.epoch);
    REQUIRE(page.records[0].codec_version == w.record.codec_version);
    REQUIRE(page.records[0].payload == w.record.payload);
    REQUIRE(page.records[0].payload_digest == w.record.payload_digest);
    REQUIRE(page.next);
    REQUIRE(scan(w, 64, page.next).records.empty());
}

TEST_CASE("Task result journal rejects conflicts and computes payload digest locally", "[integration][cell_pg][result-journal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    auto conflict = w.record;
    conflict.payload.push_back(std::byte{4});
    REQUIRE(w.store->retain_result(conflict).error.code == "cell.result_digest_mismatch");
    conflict.payload_digest = sha256(conflict.payload);
    auto outcome = w.store->retain_result(conflict);
    REQUIRE(outcome.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(outcome.error.code == "cell.result_conflict");
    conflict = w.record;
    ++conflict.codec_version;
    REQUIRE(w.store->retain_result(conflict).error.code == "cell.result_conflict");
    REQUIRE(scan(w).records[0].payload == w.record.payload);
}

TEST_CASE("Task result journal fences writer scope and discovery epoch", "[integration][cell_pg][result-journal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    auto invalid = w.record;
    ++invalid.claim.epoch.value;
    REQUIRE(w.store->retain_result(invalid).error.code == "cell.stale_owner");
    auto stale_scan = w.store->scan_retained_results(partition_for(w.intent.claim.stream),
                                                    invalid.claim.epoch, 1);
    REQUIRE_FALSE(stale_scan);
    REQUIRE(stale_scan.error().code == "cell.stale_owner");
    invalid = w.record;
    ++invalid.claim.generation.value;
    REQUIRE(w.store->retain_result(invalid).error.code == "cell.stale_generation");
    invalid = w.record;
    ++invalid.claim.attempt.value;
    REQUIRE(w.store->retain_result(invalid).error.code == "cell.stale_attempt");
    invalid = w.record;
    invalid.claim.stream.stream = f->next_id<StreamId>();
    REQUIRE(w.store->retain_result(invalid).observation == TaskBoundaryObservation::not_committed);
    REQUIRE(scan(w).records.empty());
}

TEST_CASE("Task result retain rechecks current origin ACL including idempotent repeats", "[integration][cell_pg][result-journal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    const bool retained_first = GENERATE(false, true);
    auto w = seed(*f);
    if (retained_first) REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    f->set_acl(w.intent.claim.stream, w.admission.identity.key.principal, 2, 2);
    REQUIRE(w.store->retain_result(w.record).error.code == "cell.permission_denied");
}

TEST_CASE("Known results block retry and expired recovery without losing late evidence", "[integration][cell_pg][result-journal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    const auto phase = GENERATE(0, 1, 2, 3); // no attempt, intent, sent, unknown
    auto w = seed(*f);
    if (phase >= 1) REQUIRE(w.store->begin_dispatch(w.intent).observation == TaskBoundaryObservation::confirmed);
    if (phase >= 2) REQUIRE(w.store->confirm_dispatch_sent(w.intent).observation == TaskBoundaryObservation::confirmed);
    if (phase == 3) REQUIRE(w.store->mark_dispatch_unknown(w.intent).observation == TaskBoundaryObservation::confirmed);
    expire(*f, w);
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    if (phase <= 1) REQUIRE(w.store->retry_undispatched(w.intent.claim).error.code == "cell.result_retained");
    if (phase == 2) REQUIRE(w.store->mark_dispatch_unknown(w.intent).error.code == "cell.result_retained");
    if (phase <= 2) {
        auto recovery = w.store->recover_claim(w.intent.claim, UnixMillis{f->now});
        REQUIRE_FALSE(recovery);
        REQUIRE(recovery.error().code == "cell.result_retained");
    }
    auto page = scan(w);
    REQUIRE(page.records.size() == 1);
    REQUIRE(page.records[0].claim.generation == w.record.claim.generation);
    REQUIRE(page.records[0].payload == w.record.payload);
}

TEST_CASE("Retained results deny dispatch grants including sent replay", "[integration][cell_pg][result-journal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    const auto phase = GENERATE(0, 1, 2); // claimed, intent, sent
    const bool retained = GENERATE(false, true);
    auto w = seed(*f);
    if (phase >= 1) REQUIRE(w.store->begin_dispatch(w.intent).observation == TaskBoundaryObservation::confirmed);
    if (phase == 2) REQUIRE(w.store->confirm_dispatch_sent(w.intent).observation == TaskBoundaryObservation::confirmed);
    if (retained) REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);

    auto begin = w.store->begin_dispatch(w.intent);
    auto sent = w.store->confirm_dispatch_sent(w.intent);
    if (retained) {
        REQUIRE(begin.observation == TaskBoundaryObservation::not_committed);
        REQUIRE(begin.error.code == "cell.result_retained");
        REQUIRE(sent.observation == TaskBoundaryObservation::not_committed);
        REQUIRE(sent.error.code == "cell.result_retained");
        Args args;
        args.id(w.intent.claim.stream.tenant);
        args.id(w.intent.claim.task);
        auto state = sql(f->conn,
            "SELECT t.state::text,coalesce(a.external_request_state,'') FROM oly_cell.tasks t "
            "LEFT JOIN oly_cell.task_attempts a ON a.tenant_id=t.tenant_id AND a.task_id=t.task_id "
            "AND a.attempt=t.attempt WHERE t.tenant_id=$1 AND t.task_id=$2", args);
        REQUIRE(text(state, 0, 0) == (phase == 0 ? "claimed" : "dispatching"));
        REQUIRE(text(state, 0, 1) == (phase == 0 ? "" : phase == 1 ? "intent" : "sent"));
        REQUIRE(scan(w).records.size() == 1);
    } else {
        if (phase <= 1) REQUIRE(begin.observation == TaskBoundaryObservation::confirmed);
        else REQUIRE(begin.error.code == "cell.dispatch_already_sent");
        REQUIRE(sent.observation == TaskBoundaryObservation::confirmed);
        REQUIRE(sent.replayed == (phase == 2));
    }
}

TEST_CASE("Database rejects retained dispatch transitions but allows business installation", "[integration][cell_pg][result-journal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    const auto phase = GENERATE(0, 1, 2); // claimed, intent, sent
    auto w = seed(*f);
    if (phase >= 1) REQUIRE(w.store->begin_dispatch(w.intent).observation == TaskBoundaryObservation::confirmed);
    if (phase == 2) REQUIRE(w.store->confirm_dispatch_sent(w.intent).observation == TaskBoundaryObservation::confirmed);
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    Args args;
    args.id(w.intent.claim.stream.tenant);
    args.id(w.intent.claim.task);
    const auto rejected_sql = [&](const char* query) {
        PgResult result{PQexecParams(f->conn, query, static_cast<int>(args.values.size()),
                                    nullptr, args.values.data(), nullptr, nullptr, 0)};
        REQUIRE(static_cast<PGresult*>(result) != nullptr);
        REQUIRE(PQresultStatus(result) == PGRES_FATAL_ERROR);
        REQUIRE(std::string(PQresultErrorMessage(result)).find("cell.result_retained") != std::string::npos);
    };
    if (phase == 0) {
        rejected_sql("UPDATE oly_cell.tasks SET state='dispatching' WHERE tenant_id=$1 AND task_id=$2");
        rejected_sql("INSERT INTO oly_cell.task_attempts (tenant_id,task_id,attempt,generation,state,"
            "supplier,effect_key,supplier_supports_idempotency,dispatch_intent_at_ms,external_request_state) "
            "VALUES ($1,$2,1,2,'dispatching','journal-test','stable-effect',true,oly_cell.wall_ms(),'intent')");
    } else {
        // Includes sent -> sent: it must not be usable as a fresh dispatch grant.
        rejected_sql("UPDATE oly_cell.task_attempts SET external_request_state='sent' "
                     "WHERE tenant_id=$1 AND task_id=$2 AND attempt=1");
    }
    auto installed = w.store->install_result(result_batch(w), w.intent.claim.task, w.intent.claim.generation);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(installed));
    REQUIRE(scan(w).records.empty());
}

TEST_CASE("Journal installation records its exact receipt in the business transaction", "[integration][cell_pg][result-journal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    auto batch = result_batch(w);
    auto bad = batch;
    ++bad.guard.expected.head.value;
    REQUIRE(std::holds_alternative<NotCommitted>(w.store->install_result(bad, w.intent.claim.task, w.intent.claim.generation)));
    REQUIRE(scan(w).records.size() == 1);
    auto installed = w.store->install_result(batch, w.intent.claim.task, w.intent.claim.generation);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(installed));
    REQUIRE(scan(w).records.empty());
    auto replay = w.store->install_result(batch, w.intent.claim.task, w.intent.claim.generation);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(replay));
    REQUIRE(std::get<ConfirmedReceipt>(replay).replayed);
    Args args;
    args.id(w.record.claim.stream.tenant);
    args.id(w.record.claim.task);
    args.id(batch.identity.key.command);
    auto audit = sql(f->conn,
        "SELECT installed_at_ms IS NOT NULL,installed_command_id=$3::bytea,octet_length(payload) "
        "FROM oly_cell.task_result_journal WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(text(audit, 0, 0) == "t");
    REQUIRE(text(audit, 0, 1) == "t");
    REQUIRE(integer(audit, 0, 2) == static_cast<std::int64_t>(w.record.payload.size()));
}

TEST_CASE("A preexisting terminal receipt cannot acknowledge retained evidence", "[integration][cell_pg][result-journal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    auto batch = result_batch(w);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->commit(batch)));
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    auto replay = w.store->install_result(batch, w.intent.claim.task, w.intent.claim.generation);
    REQUIRE(std::holds_alternative<NotCommitted>(replay));
    REQUIRE(std::get<NotCommitted>(replay).reason.code == "cell.result_installation_unproven");
    REQUIRE(scan(w).records.size() == 1);
}

TEST_CASE("Journal byte budget resumes without skipping large opaque results", "[integration][cell_pg][result-journal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    w.record.payload.assign(9 * 1024 * 1024, std::byte{0xa7});
    w.record.payload_digest = sha256(w.record.payload);
    auto second = w.record;
    second.claim.task = add_task(*f, w);
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    REQUIRE(w.store->retain_result(second).observation == TaskBoundaryObservation::confirmed);
    auto first = scan(w);
    REQUIRE(first.records.size() == 1);
    REQUIRE(first.next);
    auto next = scan(w, 64, first.next);
    REQUIRE(next.records.size() == 1);
    REQUIRE(next.records[0].claim.task != first.records[0].claim.task);
    REQUIRE(next.next);
    REQUIRE(scan(w, 64, next.next).records.empty());
}

TEST_CASE("Journal uses full-key bounded pages and immutable payload rows", "[integration][cell_pg][result-journal]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    auto second = w.record;
    second.claim.task = add_task(*f, w);
    REQUIRE(w.store->retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    REQUIRE(w.store->retain_result(second).observation == TaskBoundaryObservation::confirmed);
    auto first = scan(w, 1);
    REQUIRE(first.records.size() == 1);
    REQUIRE(first.next);
    auto next = scan(w, 1, first.next);
    REQUIRE(next.records.size() == 1);
    REQUIRE(next.records[0].claim.task != first.records[0].claim.task);
    REQUIRE(next.next);
    REQUIRE(scan(w, 1, next.next).records.empty());
    REQUIRE_FALSE(w.store->scan_retained_results(partition_for(w.intent.claim.stream), w.intent.claim.epoch, 65));
    Args args;
    args.id(w.intent.claim.stream.tenant);
    args.id(w.intent.claim.task);
    PgResult forbidden{PQexecParams(f->conn,
        "UPDATE oly_cell.task_result_journal SET payload='changed'::bytea WHERE tenant_id=$1 AND task_id=$2",
        static_cast<int>(args.values.size()), nullptr, args.values.data(), nullptr, nullptr, 0)};
    REQUIRE(static_cast<PGresult*>(forbidden) != nullptr);
    REQUIRE(PQresultStatus(forbidden) == PGRES_FATAL_ERROR);
    REQUIRE(std::string(PQresultErrorMessage(forbidden)).find("cell.result_journal_immutable") != std::string::npos);
}
