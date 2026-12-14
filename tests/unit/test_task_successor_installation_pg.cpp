// Schema-10 successor activation/install protocol on an explicitly opted-in real PG fixture.
#include "support/cell_pg_fixture.hpp"
#include "oly/cell/commit_batch_codec.hpp"
#include "oly/cell_pg/postgres_store.hpp"
#include "oly/core/hash.hpp"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <future>
#include <initializer_list>
#include <iterator>
#include <thread>

using namespace oly;
using namespace oly::cell;
using namespace oly::test::cell_pg;

namespace {
void apply_successor_schema(Fixture& f) {
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization",
            "0006_task_result_journal", "0007_task_install_candidates",
            "0008_task_candidate_prevention", "0009_task_candidate_successor_proposals",
            "0010_task_candidate_successor_installation"}) {
        Args args; args.add(name);
        auto found = sql(f.conn, "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate=$1", args);
        if (PQntuples(found) == 1) continue;
        std::ifstream file(std::string(root && *root ? root : ".") + "/schema/" + name + ".sql",
                           std::ios::binary);
        INFO("required opt-in migration: " << name);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        PgResult applied{PQexec(f.conn, script.c_str())};
        REQUIRE(static_cast<PGresult*>(applied) != nullptr);
        INFO(PQresultErrorMessage(applied));
        REQUIRE(PQresultStatus(applied) == PGRES_COMMAND_OK);
    }
}

struct SeededTask {
    TaskResultRecord record;
    CommitBatch original;
    CommitBatch proposal;
    TaskInstallSuccessorRequest request;
    TaskId child;
    EventId event;
};

struct World : SeededTask {
    std::unique_ptr<PostgresCellStore> store;
};

enum class SeedStage { root, prevented, proposal };

SeededTask seed_task(Fixture& f, PostgresCellStore& store, const StreamKey& stream,
                     PrincipalId principal, OwnerEpoch epoch, SeedStage stage,
                     std::size_t payload_bytes = 2) {
    SeededTask w;
    AdmissionRequest admission;
    admission.identity.key = {stream, principal, "task.successor.install", f.next_id<CommandId>()};
    admission.identity.issuer_generation = Generation{1};
    admission.identity.issued_at = UnixMillis{f.now - 1000};
    admission.identity.admission_until = UnixMillis{f.now + 60000};
    admission.identity.authentication = sha256(std::vector<std::byte>{std::byte{0xd1}});
    admission.digest = {request_digest_version, sha256(std::vector<std::byte>{std::byte{0xd2}})};
    admission.guard = {partition_for(stream), epoch,
                       {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 6};
    admission.now = UnixMillis{f.now};
    admission.canonical_input = {std::byte{0xd3}};
    const auto task = f.next_id<TaskId>();
    admission.task = AdmissionRequest::TaskAdmission{task, UnixMillis{f.now}, std::nullopt, 1, {}};
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(store.admit(admission)));
    Args scope; scope.id(stream.tenant); scope.id(task);
    auto claimed = sql(f.conn, "UPDATE oly_cell.tasks SET state='claimed',generation=2,attempt=1,"
        "claim_until_ms=oly_cell.wall_ms()+60000 WHERE tenant_id=$1 AND task_id=$2 RETURNING 1", scope);
    REQUIRE(PQntuples(claimed) == 1);
    w.record = {TaskClaimRef{task, stream, epoch, Generation{2}, Attempt{1}},
                1, {std::byte{0xd4}, std::byte{0xd5}}, {}};
    w.record.payload.resize(payload_bytes, std::byte{0xd5});
    w.record.payload_digest = sha256(w.record.payload);
    w.original.identity = admission.identity;
    w.original.digest = admission.digest;
    w.original.guard = admission.guard;
    w.original.now = admission.now;
    w.original.result_code = "original-never-installed";
    w.original.result = {std::byte{0xd6}};
    w.original.retain_until = UnixMillis{f.now + 86400000};
    REQUIRE(store.retain_result(w.record).observation == TaskBoundaryObservation::confirmed);
    auto root = store.retain_candidate(w.record, w.original);
    REQUIRE(root.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(root.candidate);
    if (stage != SeedStage::root) {
        REQUIRE(store.prevent_candidate({w.record, *root.candidate}).observation ==
                TaskBoundaryObservation::confirmed);
    }
    w.proposal = w.original;
    w.proposal.result_code = "successor-installed";
    w.proposal.result = {std::byte{0xd7}, std::byte{0xd8}};
    w.child = f.next_id<TaskId>();
    w.event = f.next_id<EventId>();
    w.proposal.facts.push_back(FactDraft{w.event, 1, "task.successor.fact",
                                        {std::byte{0xd9}}, std::nullopt});
    TaskRecord child;
    child.id = w.child;
    child.stream = stream;
    child.origin = w.proposal.identity.key.command;
    child.ready_at = UnixMillis{f.now};
    child.input = {std::byte{0xda}};
    w.proposal.tasks.push_back(child);
    // Full authenticated admitted identity and canonical OLYB bytes precede activation.
    auto successor = install_candidate_ref(TaskResultKey{stream, task, Generation{2}, Attempt{1}}, w.proposal);
    REQUIRE(successor);
    w.request = {w.record, *root.candidate, *successor};
    if (stage == SeedStage::proposal) {
        auto retained = store.retain_successor_proposal(w.record, *root.candidate, w.proposal);
        REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
        REQUIRE(retained.candidate == *successor);
    }
    return w;
}

World seed(Fixture& f, SeedStage stage = SeedStage::proposal,
           std::optional<PrincipalId> other_principal = std::nullopt) {
    apply_successor_schema(f);
    const auto stream = f.next_unassigned_stream();
    const auto owner = f.seed(stream);
    const auto principal = f.next_id<PrincipalId>();
    Args head; head.id(stream.tenant); head.id(stream.stream);
    head.integer(partition_for(stream).value);
    sql(f.conn, "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
        "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) "
        "VALUES ($1,$2,$3,0,0,0,1,'active',1,''::bytea)", head);
    const auto grant = [&](PrincipalId id) {
        Args acl; acl.id(stream.tenant); acl.id(stream.stream); acl.id(id);
        sql(f.conn, "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
            "VALUES ($1,$2,$3,7,1)", acl);
    };
    grant(principal);
    if (other_principal) grant(*other_principal);
    PostgresStoreOptions options; options.connection_string = f.dsn;
    auto opened = PostgresCellStore::open(options);
    REQUIRE(opened);
    World w{seed_task(f, **opened, stream, principal, owner.epoch, stage), std::move(*opened)};
    if (stage == SeedStage::proposal) {
        auto saved = w.store->lookup_successor_proposal({w.record, w.request.predecessor});
        REQUIRE(saved);
        REQUIRE(saved->has_value());
        auto bytes = encode_commit_batch(w.proposal);
        REQUIRE(bytes);
        auto canonical = encode_commit_batch((**saved).batch);
        REQUIRE(canonical);
        REQUIRE(*canonical == *bytes);
    }
    return w;
}

SeededTask sibling(Fixture& f, World& first, std::size_t payload_bytes = 2) {
    return seed_task(f, *first.store, first.record.claim.stream, first.original.identity.key.principal,
                     first.record.claim.epoch, SeedStage::proposal, payload_bytes);
}

std::optional<TaskResultKey> require_scan(
    World& w, OwnerEpoch epoch, std::uint32_t limit, const std::optional<TaskResultKey>& after,
    std::initializer_list<const SeededTask*> expected, const SeededTask* installed = nullptr) {
    auto page = w.store->scan_successor_activations(partition_for(w.record.claim.stream), epoch, limit, after);
    REQUIRE(page);
    REQUIRE(page->activations.size() == expected.size());
    if (expected.size() == 0) {
        REQUIRE_FALSE(page->next);
        return std::nullopt;
    }
    REQUIRE(page->next);
    std::size_t index = 0;
    for (const auto* task : expected) {
        CAPTURE(index);
        const auto& row = page->activations[index++];
        const auto& activation = row.activation;
        const auto& candidate = activation.candidate;
        const auto& claim = task->record.claim;
        REQUIRE(row.predecessor == task->request.predecessor);
        REQUIRE(candidate.candidate == task->request.successor);
        REQUIRE(candidate.record.claim.stream == claim.stream);
        REQUIRE(candidate.record.claim.task == claim.task);
        REQUIRE(candidate.record.claim.generation == claim.generation);
        REQUIRE(candidate.record.claim.attempt == claim.attempt);
        REQUIRE(candidate.record.claim.epoch == epoch);
        REQUIRE(candidate.record.codec_version == task->record.codec_version);
        REQUIRE(candidate.record.payload.size() == task->record.payload.size());
        REQUIRE(std::equal(candidate.record.payload.begin(), candidate.record.payload.end(),
                           task->record.payload.begin()));
        REQUIRE(candidate.record.payload_digest == task->record.payload_digest);
        REQUIRE(candidate.created_epoch == claim.epoch);
        REQUIRE(candidate.batch.guard.epoch == task->proposal.guard.epoch);
        const auto actual = encode_commit_batch(candidate.batch);
        const auto saved = encode_commit_batch(task->proposal);
        REQUIRE(actual);
        REQUIRE(saved);
        REQUIRE(*actual == *saved);
        REQUIRE(activation.activation_epoch == claim.epoch);
        REQUIRE(candidate.installed == (task == installed));
        REQUIRE(activation.installed_at.has_value() == (task == installed));
        REQUIRE(activation.installed_epoch.has_value() == (task == installed));
        if (task == installed) REQUIRE(*activation.installed_epoch == claim.epoch);
        REQUIRE_FALSE(activation.confirmed_at);
        if (index == expected.size()) {
            REQUIRE(page->next->stream == claim.stream);
            REQUIRE(page->next->task == claim.task);
            REQUIRE(page->next->generation == claim.generation);
            REQUIRE(page->next->attempt == claim.attempt);
        }
    }
    return page->next;
}

Args scope(const World& w) {
    Args args; args.id(w.record.claim.stream.tenant); args.id(w.record.claim.task);
    return args;
}
Args stream_scope(const World& w) {
    Args args; args.id(w.record.claim.stream.tenant); args.id(w.record.claim.stream.stream);
    return args;
}
void advance_head(Fixture& f, World& w) {
    auto batch = w.original;
    batch.identity.key.command = f.next_id<CommandId>();
    batch.result_code = "independent-head-advance";
    batch.facts.push_back(FactDraft{f.next_id<EventId>(), 1, "independent.guard.advance",
                                    {std::byte{0xdf}}, std::nullopt});
    AdmissionRequest admission;
    admission.identity = batch.identity;
    admission.digest = batch.digest;
    admission.guard = batch.guard;
    admission.now = batch.now;
    admission.canonical_input = {std::byte{0xe0}};
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->admit(admission)));
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->commit(batch)));
}
OwnerEpoch advance_owner(Fixture& f, const World& w) {
    Args args; args.integer(partition_for(w.record.claim.stream).value); args.id(f.next_id<CellId>());
    auto rows = sql(f.conn, "UPDATE oly_cell.partitions SET cell_id=$2,owner_epoch=owner_epoch+1 "
        "WHERE partition_id=$1 RETURNING owner_epoch", args);
    REQUIRE(PQntuples(rows) == 1);
    return OwnerEpoch{integer(rows, 0, 0)};
}
void not_committed(const WriteOutcome& outcome, const char* code = nullptr) {
    REQUIRE(std::holds_alternative<NotCommitted>(outcome));
    if (code) REQUIRE(std::get<NotCommitted>(outcome).reason.code == code);
}
void boundary_rejected(const TaskBoundaryOutcome& outcome, const char* code = nullptr) {
    REQUIRE(outcome.observation == TaskBoundaryObservation::not_committed);
    REQUIRE_FALSE(outcome.replayed);
    if (code) REQUIRE(outcome.error.code == code);
}
void require_root_never_installs(World& w) {
    const TaskInstallCandidateRequest root{w.request.record, w.request.predecessor};
    not_committed(w.store->install_candidate(root),
        w.request.record.claim.epoch == w.original.guard.epoch
            ? "cell.candidate_never_install" : "cell.stale_owner");
    auto proof = w.store->confirm_candidate(root);
    REQUIRE_FALSE(proof);
    REQUIRE(proof.error().code == "cell.candidate_never_install");
}
std::vector<std::string> business_snapshot(Fixture& f, const World& w) {
    auto args = scope(w);
    auto rows = sql(f.conn, "SELECT row_to_json(t)::text,row_to_json(j)::text,row_to_json(c)::text,"
        "row_to_json(r)::text,row_to_json(h)::text,"
        "(SELECT count(*) FROM oly_cell.facts x WHERE x.tenant_id=t.tenant_id AND x.stream_id=t.stream_id),"
        "(SELECT count(*) FROM oly_cell.tasks x WHERE x.tenant_id=t.tenant_id AND x.stream_id=t.stream_id),"
        "(SELECT count(*) FROM oly_cell.receipts x WHERE x.tenant_id=t.tenant_id AND x.stream_id=t.stream_id) "
        "FROM oly_cell.tasks t JOIN oly_cell.task_result_journal j USING (tenant_id,task_id,generation,attempt) "
        "JOIN oly_cell.task_install_candidates c USING (tenant_id,task_id,generation,attempt) "
        "JOIN oly_cell.stream_heads h ON h.tenant_id=t.tenant_id AND h.stream_id=t.stream_id "
        "JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
        "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action "
        "AND r.command_id=t.origin_command_id WHERE t.tenant_id=$1 AND t.task_id=$2", args);
    REQUIRE(PQntuples(rows) == 1);
    std::vector<std::string> snapshot;
    for (int col = 0; col < 8; ++col) snapshot.push_back(text(rows, 0, col));
    return snapshot;
}
// Include row versions so even a no-op UPDATE on either confirmation path is visible.
auto resolve_read_only(Fixture& f, World& w, const TaskResultInstallationRequest& request,
                       const InstallCandidateRef& candidate) {
    const auto snapshot = [&] {
        auto state = business_snapshot(f, w);
        auto rows = sql(f.conn, "SELECT c.confirmed_at_ms IS NULL,"
            "json_build_array(c.xmin,p.xmin,a.xmin,a.confirmed_at_ms)::text "
            "FROM oly_cell.task_install_candidates c "
            "LEFT JOIN oly_cell.task_candidate_successor_proposals p USING (tenant_id,task_id,generation,attempt) "
            "LEFT JOIN oly_cell.task_candidate_successor_activations a USING (tenant_id,task_id,generation,attempt) "
            "WHERE c.tenant_id=$1 AND c.task_id=$2", scope(w));
        REQUIRE(PQntuples(rows) == 1);
        REQUIRE(text(rows, 0, 0) == "t");
        state.push_back(text(rows, 0, 1));
        return state;
    };
    const auto before = snapshot();
    auto resolved = w.store->resolve_candidate(request, candidate);
    REQUIRE(snapshot() == before);
    return resolved;
}

void require_activation(World& w, bool installed, bool confirmed = false) {
    auto found = w.store->lookup_successor_activation(w.request);
    REQUIRE(found);
    REQUIRE(found->has_value());
    const auto& activation = **found;
    REQUIRE(activation.candidate.candidate == w.request.successor);
    REQUIRE(activation.candidate.record.claim.epoch == w.request.record.claim.epoch);
    REQUIRE(activation.candidate.record.payload == w.record.payload);
    REQUIRE(activation.candidate.record.payload_digest == w.record.payload_digest);
    REQUIRE(activation.candidate.record.codec_version == w.record.codec_version);
    REQUIRE(activation.candidate.installed == installed);
    REQUIRE(activation.installed_epoch.has_value() == installed);
    REQUIRE(activation.installed_at.has_value() == installed);
    REQUIRE(activation.confirmed_at.has_value() == confirmed);
    auto actual = encode_commit_batch(activation.candidate.batch);
    auto expected = encode_commit_batch(w.proposal);
    REQUIRE(actual);
    REQUIRE(expected);
    REQUIRE(*actual == *expected);
}
void require_installed(Fixture& f, World& w, bool confirmed = false) {
    require_activation(w, true, confirmed);
    auto args = scope(w);
    auto rows = sql(f.conn, "SELECT t.state::text,t.result=r.result,j.installed_at_ms IS NOT NULL,"
        "j.installed_principal_id=a.installed_principal_id,j.installed_action=a.installed_action,"
        "j.installed_command_id=a.installed_command_id,j.installed_request_digest=a.installed_request_digest,"
        "c.prevented_at_ms IS NOT NULL,c.installed_at_ms IS NULL,c.confirmed_at_ms IS NULL,"
        "a.installed_principal_id=r.principal_id,a.installed_action=r.action,"
        "a.installed_command_id=r.command_id,a.installed_request_digest=r.request_digest,r.state::text "
        "FROM oly_cell.tasks t JOIN oly_cell.task_result_journal j USING (tenant_id,task_id,generation,attempt) "
        "JOIN oly_cell.task_install_candidates c USING (tenant_id,task_id,generation,attempt) "
        "JOIN oly_cell.task_candidate_successor_activations a USING (tenant_id,task_id,generation,attempt) "
        "JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
        "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action "
        "AND r.command_id=t.origin_command_id WHERE t.tenant_id=$1 AND t.task_id=$2", args);
    REQUIRE(PQntuples(rows) == 1);
    REQUIRE(text(rows, 0, 0) == "terminal");
    for (int col = 1; col < 14; ++col) REQUIRE(text(rows, 0, col) == "t");
    REQUIRE(text(rows, 0, 14) == "committed");
    Args child; child.id(w.record.claim.stream.tenant); child.id(w.child);
    auto children = sql(f.conn, "SELECT input FROM oly_cell.tasks WHERE tenant_id=$1 AND task_id=$2", child);
    REQUIRE(PQntuples(children) == 1);
    auto stream = stream_scope(w);
    auto counts = sql(f.conn, "SELECT (SELECT count(*) FROM oly_cell.facts WHERE tenant_id=$1 AND stream_id=$2),"
        "(SELECT count(*) FROM oly_cell.tasks WHERE tenant_id=$1 AND stream_id=$2),head_seq "
        "FROM oly_cell.stream_heads WHERE tenant_id=$1 AND stream_id=$2", stream);
    REQUIRE(PQntuples(counts) == 1);
    REQUIRE(integer(counts, 0, 0) == 1);
    REQUIRE(integer(counts, 0, 1) == 2);
    REQUIRE(integer(counts, 0, 2) == 1);
    require_root_never_installs(w);
}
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
    std::int64_t pid{};
};
ObservedStore observed_store(const Fixture& f) {
    auto before = sql(f.conn, "SELECT pid FROM pg_stat_activity WHERE datname=current_database()");
    std::vector<std::int64_t> existing;
    for (int row = 0; row < PQntuples(before); ++row) existing.push_back(integer(before, row, 0));
    PostgresStoreOptions options; options.connection_string = f.dsn;
    options.lock_timeout_ms = 15000; options.statement_timeout_ms = 20000;
    auto opened = PostgresCellStore::open(options);
    REQUIRE(opened);
    auto after = sql(f.conn, "SELECT pid FROM pg_stat_activity WHERE datname=current_database()");
    std::vector<std::int64_t> added;
    for (int row = 0; row < PQntuples(after); ++row) {
        const auto pid = integer(after, row, 0);
        if (std::find(existing.begin(), existing.end(), pid) == existing.end()) added.push_back(pid);
    }
    REQUIRE(added.size() == 1);
    return {std::move(*opened), added.front()};
}
bool wait_for_lock(PGconn* observer, std::int64_t pid) {
    Args args; args.integer(pid);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    do {
        auto rows = sql(observer, "SELECT 1 FROM pg_stat_activity WHERE datname=current_database() "
            "AND pid=$1 AND state='active' AND wait_event_type='Lock' "
            "AND cardinality(pg_blocking_pids(pid))>0", args);
        if (PQntuples(rows) == 1) return true;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
void require_error(PGresult* result, const char* state = nullptr) {
    REQUIRE(result != nullptr);
    INFO(PQresultErrorMessage(result));
    REQUIRE(PQresultStatus(result) == PGRES_FATAL_ERROR);
    if (state) {
        REQUIRE(PQresultErrorField(result, PG_DIAG_SQLSTATE) != nullptr);
        REQUIRE(std::string{PQresultErrorField(result, PG_DIAG_SQLSTATE)} == state);
    }
}
void require_sql_rejected(PGconn* conn, const std::string& statement, const Args& args,
                          const char* state = nullptr, bool immediate = false) {
    sql(conn, "BEGIN");
    Rollback rollback{conn};
    if (immediate) sql(conn, "SET CONSTRAINTS ALL IMMEDIATE");
    PgResult changed{PQexecParams(conn, statement.c_str(), static_cast<int>(args.values.size()),
                                 nullptr, args.values.data(), nullptr, nullptr, 0)};
    REQUIRE(static_cast<PGresult*>(changed) != nullptr);
    if (PQresultStatus(changed) == PGRES_FATAL_ERROR) require_error(changed, state);
    else {
        REQUIRE((PQresultStatus(changed) == PGRES_COMMAND_OK || PQresultStatus(changed) == PGRES_TUPLES_OK));
        REQUIRE(std::string{PQcmdTuples(changed)} == "1");
        PgResult committed{PQexec(conn, "COMMIT")};
        require_error(committed, state);
    }
}
} // namespace

TEST_CASE("PostgreSQL schema10 activation absence requires the exact saved successor proposal",
          "[integration][cell_pg][successor_installation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    bool saved = true;
    SECTION("exact proposal returns unreserved absence") {}
    SECTION("missing proposal never discloses activation absence") { saved = false; }
    auto w = seed(*f, saved ? SeedStage::proposal : SeedStage::prevented);
    auto absent = w.store->lookup_successor_activation(w.request);
    if (!saved) {
        REQUIRE_FALSE(absent);
        boundary_rejected(w.store->activate_successor(w.request));
        not_committed(w.store->install_successor(w.request));
        return;
    }
    REQUIRE(absent);
    REQUIRE_FALSE(absent->has_value());
    auto other = observed_store(*f);
    auto activated = other.store->activate_successor(w.request);
    REQUIRE(activated.observation == TaskBoundaryObservation::confirmed);
    REQUIRE_FALSE(activated.replayed);
    require_activation(w, false);
    require_root_never_installs(w);
}

TEST_CASE("PostgreSQL schema10 activation replays preserve canonical bytes and activation authority",
          "[integration][cell_pg][successor_installation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    const auto before = business_snapshot(*f, w);
    auto first = w.store->activate_successor(w.request);
    REQUIRE(first.observation == TaskBoundaryObservation::confirmed);
    REQUIRE_FALSE(first.replayed);
    auto original = w.store->lookup_successor_activation(w.request);
    REQUIRE(original);
    REQUIRE(original->has_value());
    const auto epoch = (**original).activation_epoch;
    const auto at = (**original).activated_at;
    SECTION("same owner") {}
    SECTION("reopen after discarded first activation reply") {
        w.store.reset();
        PostgresStoreOptions options; options.connection_string = f->dsn;
        auto opened = PostgresCellStore::open(options);
        REQUIRE(opened);
        w.store = std::move(*opened);
    }
    SECTION("new owner with changed saved head guard") {
        const auto old = w.request;
        w.request.record.claim.epoch = advance_owner(*f, w);
        boundary_rejected(w.store->activate_successor(old), "cell.stale_owner");
        REQUIRE_FALSE(w.store->lookup_successor_activation(old));
        auto stream = stream_scope(w);
        sql(f->conn, "UPDATE oly_cell.stream_heads SET state_revision=state_revision+1,"
            "policy_revision=policy_revision+1 WHERE tenant_id=$1 AND stream_id=$2", stream);
    }
    auto replay = w.store->activate_successor(w.request);
    REQUIRE(replay.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(replay.replayed);
    require_activation(w, false);
    auto after = w.store->lookup_successor_activation(w.request);
    REQUIRE(after);
    REQUIRE(after->has_value());
    REQUIRE((**after).activation_epoch == epoch);
    REQUIRE((**after).activated_at == at);
    // In the unchanged-head sections activation is evidence only, including its replay.
    if (w.request.record.claim.epoch == w.record.claim.epoch)
        REQUIRE(business_snapshot(*f, w) == before);
}

TEST_CASE("PostgreSQL schema10 first activation checks all four saved guards and current ACL",
          "[integration][cell_pg][successor_installation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    auto stream = stream_scope(w);
    bool installing = false;
    SECTION("activated install rechecks head sequence") {
        REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
        installing = true;
        advance_head(*f, w);
    }
    SECTION("activated install rechecks state revision") {
        REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
        installing = true;
        sql(f->conn, "UPDATE oly_cell.stream_heads SET state_revision=state_revision+1 WHERE tenant_id=$1 AND stream_id=$2", stream);
    }
    SECTION("activated install rechecks policy revision") {
        REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
        installing = true;
        sql(f->conn, "UPDATE oly_cell.stream_heads SET policy_revision=policy_revision+1 WHERE tenant_id=$1 AND stream_id=$2", stream);
    }
    SECTION("activated install rechecks ACL revision") {
        REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
        installing = true;
        f->set_acl(w.record.claim.stream, w.original.identity.key.principal, 7, 2);
    }
    SECTION("head sequence") {
        advance_head(*f, w);
    }
    SECTION("state revision") {
        sql(f->conn, "UPDATE oly_cell.stream_heads SET state_revision=state_revision+1 WHERE tenant_id=$1 AND stream_id=$2", stream);
    }
    SECTION("policy revision") {
        sql(f->conn, "UPDATE oly_cell.stream_heads SET policy_revision=policy_revision+1 WHERE tenant_id=$1 AND stream_id=$2", stream);
    }
    SECTION("ACL revision") {
        f->set_acl(w.record.claim.stream, w.original.identity.key.principal, 7, 2);
    }
    SECTION("read denied") {
        f->set_acl(w.record.claim.stream, w.original.identity.key.principal, 0, 2);
    }
    SECTION("write denied") {
        f->set_acl(w.record.claim.stream, w.original.identity.key.principal, 2, 2);
    }
    SECTION("new owner cannot first activate an old proposal guard") {
        w.request.record.claim.epoch = advance_owner(*f, w);
    }
    SECTION("sealed partition") {
        Args partition; partition.integer(partition_for(w.record.claim.stream).value);
        sql(f->conn, "UPDATE oly_cell.partitions SET phase='sealed' WHERE partition_id=$1", partition);
    }
    SECTION("frozen stream") {
        sql(f->conn, "UPDATE oly_cell.stream_heads SET lifecycle='frozen',state_revision=state_revision+1,policy_revision=policy_revision+1 "
            "WHERE tenant_id=$1 AND stream_id=$2", stream);
    }
    if (installing) {
        const auto before = business_snapshot(*f, w);
        not_committed(w.store->install_successor(w.request));
        REQUIRE(business_snapshot(*f, w) == before);
        require_activation(w, false);
        return;
    }
    boundary_rejected(w.store->activate_successor(w.request));
    auto args = scope(w);
    auto rows = sql(f->conn, "SELECT count(*) FROM oly_cell.task_candidate_successor_activations "
        "WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(PQntuples(rows) == 1);
    REQUIRE(integer(rows, 0, 0) == 0);
}

TEST_CASE("PostgreSQL schema10 successor prerequisites bind full authenticated canonical proposal",
          "[integration][cell_pg][successor_installation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, SeedStage::prevented);
    const auto rejected = [&](const CommitBatch& batch) {
        auto saved = w.store->retain_successor_proposal(w.record, w.request.predecessor, batch);
        boundary_rejected(saved.boundary);
        auto found = w.store->lookup_successor_proposal({w.record, w.request.predecessor});
        REQUIRE(found);
        REQUIRE_FALSE(found->has_value());
    };
    auto wrong = w.proposal;
    ++wrong.identity.format; rejected(wrong);
    wrong = w.proposal; ++wrong.identity.issuer_generation.value; rejected(wrong);
    wrong = w.proposal; ++wrong.identity.issued_at.value; rejected(wrong);
    wrong = w.proposal; ++wrong.identity.admission_until.value; rejected(wrong);
    wrong = w.proposal;
    wrong.identity.authentication = sha256(std::vector<std::byte>{std::byte{0xdb}}); rejected(wrong);
    wrong = w.proposal; wrong.identity.key.command = f->next_id<CommandId>(); rejected(wrong);
    wrong = w.proposal; wrong.identity.key.principal = f->next_id<PrincipalId>(); rejected(wrong);
    wrong = w.proposal; wrong.identity.key.action += ".forged"; rejected(wrong);
    wrong = w.proposal; wrong.identity.key.resource.stream = f->next_id<StreamId>(); rejected(wrong);
    wrong = w.proposal; wrong.identity.key.resource.tenant = f->next_id<TenantId>(); rejected(wrong);
    wrong = w.proposal; ++wrong.digest.version; rejected(wrong);
    wrong = w.proposal; wrong.digest.hash = sha256(std::vector<std::byte>{std::byte{0xdc}}); rejected(wrong);
    wrong = w.proposal; wrong.guard.required_permissions = 0; rejected(wrong);
    wrong = w.proposal; wrong.guard.required_permissions = 2; rejected(wrong);
    auto retained = w.store->retain_successor_proposal(w.record, w.request.predecessor, w.proposal);
    REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(retained.candidate == w.request.successor);
    REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
    require_activation(w, false);
}

TEST_CASE("PostgreSQL schema10 authenticates complete request and current authority before replay",
          "[integration][cell_pg][successor_installation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    SECTION("before activation") {}
    SECTION("activation replay") {
        REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
    }
    SECTION("installed and positively confirmed") {
        REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_successor(w.request)));
        auto proof = w.store->confirm_successor(w.request);
        REQUIRE(proof);
        REQUIRE(proof->observation == TaskResultInstallationObservation::confirmed);
    }
    const auto reject = [&](const TaskInstallSuccessorRequest& request) {
        boundary_rejected(w.store->activate_successor(request));
        REQUIRE_FALSE(w.store->lookup_successor_activation(request));
        not_committed(w.store->install_successor(request));
        REQUIRE_FALSE(w.store->confirm_successor(request));
    };
    auto wrong = w.request;
    ++wrong.record.codec_version; reject(wrong);
    wrong = w.request; wrong.record.payload.push_back(std::byte{0xdd}); reject(wrong);
    wrong.record.payload_digest = sha256(wrong.record.payload); reject(wrong);
    wrong = w.request; wrong.record.payload_digest = sha256(std::vector<std::byte>{std::byte{0xde}}); reject(wrong);
    wrong = w.request; wrong.record.claim.task = f->next_id<TaskId>(); reject(wrong);
    wrong = w.request; wrong.record.claim.stream.stream = f->next_id<StreamId>(); reject(wrong);
    wrong = w.request; wrong.record.claim.stream.tenant = f->next_id<TenantId>(); reject(wrong);
    wrong = w.request; ++wrong.record.claim.generation.value; reject(wrong);
    wrong = w.request; ++wrong.record.claim.attempt.value; reject(wrong);
    wrong = w.request; ++wrong.record.claim.epoch.value; reject(wrong);
    wrong = w.request; wrong.predecessor.id = f->next_id<CommandId>(); reject(wrong);
    wrong = w.request; wrong.predecessor.batch_digest = w.request.successor.batch_digest; reject(wrong);
    wrong = w.request; wrong.successor.id = f->next_id<CommandId>(); reject(wrong);
    wrong = w.request; wrong.successor.batch_digest = w.request.predecessor.batch_digest; reject(wrong);
    wrong = w.request; std::swap(wrong.predecessor, wrong.successor); reject(wrong);
    f->set_acl(w.record.claim.stream, w.original.identity.key.principal, 0, 2); reject(w.request);
    f->set_acl(w.record.claim.stream, w.original.identity.key.principal, 2, 3); reject(w.request);
    f->set_acl(w.record.claim.stream, w.original.identity.key.principal, 7, 4);
    auto stream = stream_scope(w);
    sql(f->conn, "UPDATE oly_cell.stream_heads SET lifecycle='frozen',state_revision=state_revision+1,policy_revision=policy_revision+1 "
        "WHERE tenant_id=$1 AND stream_id=$2", stream);
    reject(w.request);
}

TEST_CASE("PostgreSQL schema10 proposal and activation cannot bypass tagged successor installation",
          "[integration][cell_pg][successor_installation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    const auto before = business_snapshot(*f, w);
    const char* unresolved_reason = "cell.successor_activation_required";
    SECTION("proposal only") {
        not_committed(w.store->install_successor(w.request), "cell.successor_activation_required");
    }
    SECTION("activated only") {
        REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
        require_activation(w, false);
        unresolved_reason = "cell.successor_installation_unproven";
    }
    for (const auto& batch : {w.original, w.proposal}) {
        not_committed(w.store->commit(batch), "cell.candidate_required");
        not_committed(w.store->install_result(batch, w.record.claim.task, w.record.claim.generation),
                      "cell.candidate_required");
    }
    not_committed(w.store->install_candidate({w.record, w.request.successor}));
    require_root_never_installs(w);
    auto proof = w.store->confirm_successor(w.request);
    REQUIRE(proof);
    REQUIRE(proof->observation == TaskResultInstallationObservation::unresolved);
    REQUIRE(proof->reason.code == unresolved_reason);
    REQUIRE_FALSE(proof->receipt);
    REQUIRE_FALSE(proof->evidence);
    auto dispatch = w.store->begin_dispatch({w.record.claim, "supplier", "effect", true});
    boundary_rejected(dispatch, "cell.result_retained");
    REQUIRE(business_snapshot(*f, w) == before);
}

TEST_CASE("PostgreSQL schema10 successor atomically installs business task journal receipt and activation",
          "[integration][cell_pg][successor_installation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
    SECTION("a business constraint failure rolls back facts task journal receipt and activation link") {
        auto args = scope(w);
        args.id(w.child);
        sql(f->conn, "INSERT INTO oly_cell.tasks (tenant_id,task_id,stream_id,partition_id,origin_principal_id,"
            "origin_action,origin_command_id,ready_at_ms,input) SELECT tenant_id,$3,stream_id,partition_id,"
            "origin_principal_id,origin_action,origin_command_id,oly_cell.wall_ms(),''::bytea "
            "FROM oly_cell.tasks WHERE tenant_id=$1 AND task_id=$2", args);
        const auto before = business_snapshot(*f, w);
        not_committed(w.store->install_successor(w.request));
        REQUIRE(business_snapshot(*f, w) == before);
        require_activation(w, false);
        require_root_never_installs(w);
        return;
    }
    SECTION("successful atomic install and exact repeats") {}
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_successor(w.request)));
    require_installed(*f, w);
    const auto installed = business_snapshot(*f, w);
    auto args = scope(w);
    auto marker = sql(f->conn, "SELECT row_to_json(a)::text FROM oly_cell.task_candidate_successor_activations a "
        "WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(PQntuples(marker) == 1);
    const auto original_marker = text(marker, 0, 0);
    SECTION("identical install repeat") {}
    SECTION("reopen after discarded successful install reply") {
        w.store.reset();
        PostgresStoreOptions options; options.connection_string = f->dsn;
        auto opened = PostgresCellStore::open(options);
        REQUIRE(opened);
        w.store = std::move(*opened);
    }
    auto replayed_install = w.store->install_successor(w.request);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(replayed_install));
    REQUIRE(std::get<ConfirmedReceipt>(replayed_install).replayed);
    REQUIRE(business_snapshot(*f, w) == installed);
    auto replay_marker = sql(f->conn, "SELECT row_to_json(a)::text FROM oly_cell.task_candidate_successor_activations a "
        "WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(PQntuples(replay_marker) == 1);
    REQUIRE(text(replay_marker, 0, 0) == original_marker);
    auto proof = w.store->confirm_successor(w.request);
    REQUIRE(proof);
    REQUIRE(proof->observation == TaskResultInstallationObservation::confirmed);
    REQUIRE(proof->receipt);
    REQUIRE(proof->evidence);
    REQUIRE(proof->receipt->result == w.proposal.result);
    REQUIRE(proof->receipt->result_code == w.proposal.result_code);
    REQUIRE(validate_retry(*proof->receipt, w.proposal.identity, w.proposal.digest));
    auto repeated = w.store->confirm_successor(w.request);
    REQUIRE(repeated);
    REQUIRE(repeated->observation == TaskResultInstallationObservation::confirmed);
    require_installed(*f, w, true);
    REQUIRE(business_snapshot(*f, w) == installed);
}

TEST_CASE("PostgreSQL schema10 new owner positively confirms exact installed successor with old guards",
          "[integration][cell_pg][successor_installation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_successor(w.request)));
    const auto stale = w.request;
    w.request.record.claim.epoch = advance_owner(*f, w);
    REQUIRE_FALSE(w.store->confirm_successor(stale));
    auto stream = stream_scope(w);
    sql(f->conn, "UPDATE oly_cell.stream_heads SET state_revision=state_revision+1,"
        "policy_revision=policy_revision+1 WHERE tenant_id=$1 AND stream_id=$2", stream);
    auto activated = w.store->activate_successor(w.request);
    REQUIRE(activated.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(activated.replayed);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_successor(w.request)));
    auto proof = w.store->confirm_successor(w.request);
    REQUIRE(proof);
    REQUIRE(proof->observation == TaskResultInstallationObservation::confirmed);
    require_installed(*f, w, true);
    auto activation = w.store->lookup_successor_activation(w.request);
    REQUIRE(activation);
    REQUIRE(activation->has_value());
    REQUIRE((**activation).activation_epoch == w.record.claim.epoch);
    REQUIRE((**activation).installed_epoch == w.record.claim.epoch);
    REQUIRE((**activation).candidate.batch.guard.epoch == w.proposal.guard.epoch);
}

TEST_CASE("PostgreSQL schema10 SQL activation bindings and immutable fields cannot be forged",
          "[integration][cell_pg][successor_installation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    auto args = scope(w);
    SECTION("INSERT must bind the entire saved proposal") {
        const std::string prefix = "INSERT INTO oly_cell.task_candidate_successor_activations "
            "(tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,"
            "predecessor_id,predecessor_batch_digest,candidate_id,batch_digest,activation_epoch) SELECT ";
        const std::string source = " FROM oly_cell.task_candidate_successor_proposals p "
            "WHERE p.tenant_id=$1 AND p.task_id=$2";
        const std::vector<std::string> exact{
            "p.tenant_id", "p.task_id", "p.stream_id", "p.partition_id", "p.generation", "p.attempt",
            "p.original_payload_digest", "p.predecessor_id", "p.predecessor_batch_digest",
            "p.candidate_id", "p.batch_digest", "p.created_epoch"};
        const std::vector<std::string> forged{
            "'\\x00000000000000000000000000000000'::bytea",
            "'\\x00000000000000000000000000000000'::bytea",
            "'\\x00000000000000000000000000000000'::bytea", "(p.partition_id+1)%65536",
            "p.generation+1", "p.attempt+1", "p.batch_digest", "p.candidate_id", "p.batch_digest",
            "p.predecessor_id", "p.predecessor_batch_digest", "p.created_epoch+1"};
        for (std::size_t field = 0; field < exact.size(); ++field) {
            CAPTURE(field);
            std::string fields;
            for (std::size_t i = 0; i < exact.size(); ++i) {
                if (i) fields += ',';
                fields += i == field ? forged[i] : exact[i];
            }
            require_sql_rejected(f->conn, prefix + fields + source, args);
        }
        auto absent = w.store->lookup_successor_activation(w.request);
        REQUIRE(absent);
        REQUIRE_FALSE(absent->has_value());
    }
    SECTION("saved activation identity timestamps and scope are immutable") {
        REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
        auto saved = sql(f->conn, "SELECT row_to_json(a)::text FROM oly_cell.task_candidate_successor_activations a "
            "WHERE tenant_id=$1 AND task_id=$2", args);
        REQUIRE(PQntuples(saved) == 1);
        const auto original = text(saved, 0, 0);
        for (const auto* assignment : {
                "tenant_id='\\x01010101010101010101010101010101'::bytea",
                "task_id='\\x01010101010101010101010101010101'::bytea",
                "stream_id='\\x01010101010101010101010101010101'::bytea",
                "partition_id=(partition_id+1)%65536", "generation=generation+1", "attempt=attempt+1",
                "original_payload_digest=batch_digest", "predecessor_id=candidate_id",
                "predecessor_batch_digest=batch_digest", "candidate_id=predecessor_id",
                "batch_digest=predecessor_batch_digest", "activation_epoch=activation_epoch+1",
                "activated_at_ms=activated_at_ms+1", "confirmed_at_ms=oly_cell.wall_ms()"}) {
            CAPTURE(assignment);
            require_sql_rejected(f->conn, std::string{"UPDATE oly_cell.task_candidate_successor_activations SET "} +
                assignment + " WHERE tenant_id=$1 AND task_id=$2", args, "P0001");
        }
        require_sql_rejected(f->conn, "DELETE FROM oly_cell.task_candidate_successor_activations "
            "WHERE tenant_id=$1 AND task_id=$2", args, "P0001");
        auto unchanged = sql(f->conn, "SELECT row_to_json(a)::text FROM oly_cell.task_candidate_successor_activations a "
            "WHERE tenant_id=$1 AND task_id=$2", args);
        REQUIRE(PQntuples(unchanged) == 1);
        REQUIRE(text(unchanged, 0, 0) == original);
    }
}

TEST_CASE("PostgreSQL schema10 SQL half installation and later dependency corruption cannot commit",
          "[integration][cell_pg][successor_installation]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
    auto args = scope(w);
    SECTION("installation pair and binding fields cannot stand alone") {
        const auto before = business_snapshot(*f, w);
        for (const auto* assignment : {
                "installed_epoch=activation_epoch", "installed_at_ms=oly_cell.wall_ms()",
                "installed_principal_id=tenant_id", "installed_action='forged'",
                "installed_command_id=candidate_id", "installed_request_digest=batch_digest",
                "confirmed_at_ms=oly_cell.wall_ms()"}) {
            CAPTURE(assignment);
            require_sql_rejected(f->conn, std::string{"UPDATE oly_cell.task_candidate_successor_activations SET "} +
                assignment + " WHERE tenant_id=$1 AND task_id=$2", args);
        }
        // This complete, correctly bound link passes the BEFORE guard and must be
        // rejected by the deferred proof when task/journal/receipt remain outstanding.
        sql(f->conn, "BEGIN");
        Rollback rollback{f->conn};
        auto linked = sql(f->conn, "UPDATE oly_cell.task_candidate_successor_activations a "
            "SET installed_epoch=a.activation_epoch,installed_at_ms=oly_cell.wall_ms(),"
            "installed_principal_id=r.principal_id,installed_action=r.action,"
            "installed_command_id=r.command_id,installed_request_digest=r.request_digest "
            "FROM oly_cell.tasks t JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id "
            "AND r.stream_id=t.stream_id AND r.principal_id=t.origin_principal_id "
            "AND r.action=t.origin_action AND r.command_id=t.origin_command_id "
            "WHERE a.tenant_id=$1 AND a.task_id=$2 AND t.tenant_id=a.tenant_id AND t.task_id=a.task_id", args);
        REQUIRE(std::string{PQcmdTuples(linked)} == "1");
        PgResult commit{PQexec(f->conn, "COMMIT")};
        require_error(commit, "P0001");
        sql(f->conn, "ROLLBACK");
        REQUIRE(business_snapshot(*f, w) == before);
        require_activation(w, false);
    }
    SECTION("terminal receipt without any result version cannot prove an otherwise complete installation") {
        const auto before = business_snapshot(*f, w);
        sql(f->conn, "BEGIN");
        Rollback rollback{f->conn};
        sql(f->conn, "UPDATE oly_cell.task_candidate_successor_activations a SET installed_epoch=a.activation_epoch,"
            "installed_at_ms=oly_cell.wall_ms(),installed_principal_id=r.principal_id,installed_action=r.action,"
            "installed_command_id=r.command_id,installed_request_digest=r.request_digest "
            "FROM oly_cell.tasks t JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
            "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action AND r.command_id=t.origin_command_id "
            "WHERE a.tenant_id=$1 AND a.task_id=$2 AND t.tenant_id=a.tenant_id AND t.task_id=a.task_id", args);
        sql(f->conn, "UPDATE oly_cell.receipts r SET state='committed',terminal_at_ms=oly_cell.wall_ms(),"
            "retain_until_ms=oly_cell.wall_ms()+86400000,result='\\xd7d8'::bytea,result_code='missing-version',"
            "result_head_seq=NULL,result_state_revision=NULL,result_policy_revision=NULL,result_acl_revision=NULL "
            "FROM oly_cell.tasks t WHERE t.tenant_id=$1 AND t.task_id=$2 AND r.tenant_id=t.tenant_id "
            "AND r.stream_id=t.stream_id AND r.principal_id=t.origin_principal_id "
            "AND r.action=t.origin_action AND r.command_id=t.origin_command_id", args);
        sql(f->conn, "UPDATE oly_cell.tasks SET state='terminal',result='\\xd7d8'::bytea,claim_until_ms=NULL "
            "WHERE tenant_id=$1 AND task_id=$2", args);
        sql(f->conn, "UPDATE oly_cell.task_result_journal j SET installed_at_ms=oly_cell.wall_ms(),"
            "installed_principal_id=r.principal_id,installed_action=r.action,installed_command_id=r.command_id,"
            "installed_request_digest=r.request_digest FROM oly_cell.tasks t JOIN oly_cell.receipts r "
            "ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id AND r.principal_id=t.origin_principal_id "
            "AND r.action=t.origin_action AND r.command_id=t.origin_command_id "
            "WHERE j.tenant_id=$1 AND j.task_id=$2 AND t.tenant_id=j.tenant_id AND t.task_id=j.task_id", args);
        sql(f->conn, "UPDATE oly_cell.inbox i SET state='committed' FROM oly_cell.tasks t "
            "WHERE t.tenant_id=$1 AND t.task_id=$2 AND i.tenant_id=t.tenant_id AND i.stream_id=t.stream_id "
            "AND i.principal_id=t.origin_principal_id AND i.action=t.origin_action AND i.command_id=t.origin_command_id", args);
        PgResult committed{PQexec(f->conn, "COMMIT")};
        require_error(committed, "P0001");
        REQUIRE(std::string{PQresultErrorMessage(committed)}.find("cell.successor_installation_unproven") != std::string::npos);
        sql(f->conn, "ROLLBACK");
        REQUIRE(business_snapshot(*f, w) == before);
        require_activation(w, false);
    }
    SECTION("every dependency is rechecked deferred and after SET CONSTRAINTS IMMEDIATE") {
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_successor(w.request)));
        const auto before = business_snapshot(*f, w);
        for (const auto* assignment : {
                "installed_epoch=installed_epoch+1", "installed_at_ms=installed_at_ms+1",
                "installed_principal_id=tenant_id", "installed_action=installed_action || '.forged'",
                "installed_command_id=candidate_id", "installed_request_digest=batch_digest",
                "installed_epoch=NULL,installed_at_ms=NULL,installed_principal_id=NULL,installed_action=NULL,"
                    "installed_command_id=NULL,installed_request_digest=NULL"}) {
            CAPTURE(assignment);
            require_sql_rejected(f->conn, std::string{"UPDATE oly_cell.task_candidate_successor_activations SET "} +
                assignment + " WHERE tenant_id=$1 AND task_id=$2", args, "P0001");
        }
        const std::vector<std::string> corruptions{
            "UPDATE oly_cell.tasks SET result=result || '\\x01'::bytea WHERE tenant_id=$1 AND task_id=$2",
            "UPDATE oly_cell.tasks SET generation=generation+1 WHERE tenant_id=$1 AND task_id=$2",
            "UPDATE oly_cell.tasks SET origin_action=origin_action || '.forged' WHERE tenant_id=$1 AND task_id=$2",
            "DELETE FROM oly_cell.tasks WHERE tenant_id=$1 AND task_id=$2",
            "UPDATE oly_cell.task_result_journal SET installed_request_digest=payload_digest WHERE tenant_id=$1 AND task_id=$2",
            "UPDATE oly_cell.task_result_journal SET installed_at_ms=NULL,installed_principal_id=NULL,installed_action=NULL,"
                "installed_command_id=NULL,installed_request_digest=NULL WHERE tenant_id=$1 AND task_id=$2",
            "UPDATE oly_cell.task_result_journal SET payload=payload || '\\x01'::bytea WHERE tenant_id=$1 AND task_id=$2",
            "DELETE FROM oly_cell.task_result_journal WHERE tenant_id=$1 AND task_id=$2",
            "UPDATE oly_cell.receipts r SET result=r.result || '\\x01'::bytea FROM oly_cell.tasks t "
                "WHERE t.tenant_id=$1 AND t.task_id=$2 AND r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
                "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action AND r.command_id=t.origin_command_id",
            "UPDATE oly_cell.receipts r SET result_head_seq=NULL,result_state_revision=NULL,"
                "result_policy_revision=NULL,result_acl_revision=NULL FROM oly_cell.tasks t "
                "WHERE t.tenant_id=$1 AND t.task_id=$2 AND r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
                "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action AND r.command_id=t.origin_command_id",
            "UPDATE oly_cell.receipts r SET reconciliation_pending=true FROM oly_cell.tasks t "
                "WHERE t.tenant_id=$1 AND t.task_id=$2 AND r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
                "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action AND r.command_id=t.origin_command_id",
            "UPDATE oly_cell.receipts r SET identity_authentication=decode(repeat('00',32),'hex') FROM oly_cell.tasks t "
                "WHERE t.tenant_id=$1 AND t.task_id=$2 AND r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
                "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action AND r.command_id=t.origin_command_id"};
        for (const auto& statement : corruptions) {
            CAPTURE(statement);
            require_sql_rejected(f->conn, statement, args);
            // Queue and positively evaluate a valid dependency event first. A later
            // mutation must inspect current tables, not reuse the earlier NEW tuple.
            sql(f->conn, "BEGIN");
            Rollback rollback{f->conn};
            sql(f->conn, "UPDATE oly_cell.tasks SET result=result WHERE tenant_id=$1 AND task_id=$2", args);
            sql(f->conn, "SET CONSTRAINTS ALL IMMEDIATE");
            PgResult changed{PQexecParams(f->conn, statement.c_str(), static_cast<int>(args.values.size()),
                                         nullptr, args.values.data(), nullptr, nullptr, 0)};
            require_error(changed);
            sql(f->conn, "ROLLBACK");
            REQUIRE(business_snapshot(*f, w) == before);
        }
        require_installed(*f, w);
    }
}

TEST_CASE("PostgreSQL schema10 PID lock barriers order activation and installer in either winner order",
          "[integration][cell_pg][successor_installation][concurrency]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    bool activate_first = true;
    SECTION("activation queued first allows installation") {}
    SECTION("installer queued first cannot borrow later activation") { activate_first = false; }
    auto activator = observed_store(*f);
    auto installer = observed_store(*f);
    auto observer = connect(*f);
    auto stream = stream_scope(w);
    // Futures must precede rollback: release holder before joining on assertion unwind.
    std::future<TaskBoundaryOutcome> activation;
    std::future<WriteOutcome> installation;
    sql(f->conn, "BEGIN");
    Rollback rollback{f->conn};
    sql(f->conn, "SELECT 1 FROM oly_cell.stream_heads WHERE tenant_id=$1 AND stream_id=$2 FOR UPDATE", stream);
    if (activate_first) {
        activation = std::async(std::launch::async, [&] { return activator.store->activate_successor(w.request); });
        REQUIRE(wait_for_lock(observer.get(), activator.pid));
        installation = std::async(std::launch::async, [&] { return installer.store->install_successor(w.request); });
        REQUIRE(wait_for_lock(observer.get(), installer.pid));
    } else {
        installation = std::async(std::launch::async, [&] { return installer.store->install_successor(w.request); });
        REQUIRE(wait_for_lock(observer.get(), installer.pid));
        activation = std::async(std::launch::async, [&] { return activator.store->activate_successor(w.request); });
        REQUIRE(wait_for_lock(observer.get(), activator.pid));
    }
    sql(f->conn, "COMMIT");
    const auto activated = activation.get();
    const auto installed = installation.get();
    REQUIRE(activated.observation == TaskBoundaryObservation::confirmed);
    if (activate_first) {
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(installed));
        require_installed(*f, w);
    } else {
        not_committed(installed, "cell.successor_activation_required");
        require_activation(w, false);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(installer.store->install_successor(w.request)));
        require_installed(*f, w);
    }
}

TEST_CASE("PostgreSQL schema10 old repeatable read snapshots hit activation and installed barriers 40001",
          "[integration][cell_pg][successor_installation][concurrency]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    bool before_activation = true;
    SECTION("snapshot predates activation INSERT") {}
    SECTION("snapshot sees activation before its installed barrier") { before_activation = false; }
    if (!before_activation)
        REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
    auto old = connect(*f);
    auto args = scope(w);
    auto stream = stream_scope(w);
    sql(old.get(), "BEGIN ISOLATION LEVEL REPEATABLE READ");
    Rollback rollback{old.get()};
    auto snapshot = sql(old.get(), "SELECT installed_at_ms IS NULL FROM oly_cell.task_candidate_successor_activations "
        "WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(PQntuples(snapshot) == (before_activation ? 0 : 1));
    auto barrier = sql(old.get(), "SELECT xmin::text FROM oly_cell.stream_heads WHERE tenant_id=$1 AND stream_id=$2", stream);
    REQUIRE(PQntuples(barrier) == 1);
    const auto old_xmin = text(barrier, 0, 0);
    if (before_activation)
        REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
    else
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_successor(w.request)));
    auto invisible = sql(old.get(), "SELECT installed_at_ms IS NULL FROM oly_cell.task_candidate_successor_activations "
        "WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(PQntuples(invisible) == (before_activation ? 0 : 1));
    if (!before_activation) REQUIRE(text(invisible, 0, 0) == "t");
    auto published = sql(f->conn, "SELECT xmin::text FROM oly_cell.stream_heads WHERE tenant_id=$1 AND stream_id=$2", stream);
    REQUIRE(PQntuples(published) == 1);
    REQUIRE(text(published, 0, 0) != old_xmin);
    // A mutable-state no-op is intentional: every dependency UPDATE must acquire
    // the full-scope stream barrier even when an old snapshot sees no activation.
    PgResult attempted{PQexecParams(old.get(), "UPDATE oly_cell.tasks SET result=result "
        "WHERE tenant_id=$1 AND task_id=$2", static_cast<int>(args.values.size()),
        nullptr, args.values.data(), nullptr, nullptr, 0)};
    require_error(attempted, "40001");
    sql(old.get(), "ROLLBACK");
    if (before_activation) require_activation(w, false);
    else require_installed(*f, w);
}

TEST_CASE("PostgreSQL resolves an outstanding then installed root without confirming it",
          "[integration][cell_pg][successor_installation][candidate_resolution]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, SeedStage::root);
    const auto& root = w.request.predecessor;
    const TaskResultInstallationRequest request{w.record, w.original.identity, w.original.digest};
    auto pending = resolve_read_only(*f, w, request, root);
    REQUIRE(pending);
    CHECK(pending->kind == TaskInstallCandidateResolutionKind::unresolved);
    CHECK(pending->candidate == root);
    CHECK_FALSE(pending->installation);

    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_candidate({w.record, root})));
    auto installed = resolve_read_only(*f, w, request, root);
    REQUIRE(installed);
    CHECK(installed->kind == TaskInstallCandidateResolutionKind::root_installed);
    CHECK(installed->candidate == root);
    REQUIRE(installed->installation);
    const auto& proof = *installed->installation;
    REQUIRE(proof.observation == TaskResultInstallationObservation::confirmed);
    REQUIRE(proof.receipt);
    REQUIRE(proof.evidence);
    CHECK(validate_retry(*proof.receipt, request.identity, request.digest));
    CHECK(proof.receipt->result == w.original.result);
    CHECK(proof.receipt->result_code == w.original.result_code);
}

TEST_CASE("PostgreSQL keeps a prevented root distinct through successor confirmation",
          "[integration][cell_pg][successor_installation][candidate_resolution]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f, SeedStage::prevented);
    const auto& root = w.request.predecessor;
    const TaskResultInstallationRequest request{w.record, w.original.identity, w.original.digest};
    const auto prevented = [&](const char* stage) {
        CAPTURE(stage);
        auto resolved = resolve_read_only(*f, w, request, root);
        REQUIRE(resolved);
        CHECK(resolved->kind == TaskInstallCandidateResolutionKind::root_prevented);
        CHECK(resolved->candidate == root);
        CHECK_FALSE(resolved->installation);
    };
    prevented("no proposal");
    auto saved = w.store->retain_successor_proposal(w.record, root, w.proposal);
    REQUIRE(saved.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(saved.candidate == w.request.successor);
    prevented("proposal only");
    REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
    prevented("activated");
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_successor(w.request)));
    prevented("installed");
    require_activation(w, true, false);
    auto proof = w.store->confirm_successor(w.request);
    REQUIRE(proof);
    REQUIRE(proof->observation == TaskResultInstallationObservation::confirmed);
    REQUIRE(proof->receipt);
    REQUIRE(validate_retry(*proof->receipt, request.identity, request.digest));
    REQUIRE(proof->receipt->result == w.proposal.result);
    prevented("confirmed");
    require_activation(w, true, true);
    REQUIRE_FALSE(resolve_read_only(*f, w, request, w.request.successor));
}

TEST_CASE("PostgreSQL root resolution requires the exact reference, evidence and current authority",
          "[integration][cell_pg][successor_installation][candidate_resolution]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto expected = TaskInstallCandidateResolutionKind::unresolved;
    SECTION("outstanding root") {}
    SECTION("installed root") { expected = TaskInstallCandidateResolutionKind::root_installed; }
    SECTION("prevented root with an installed successor") {
        expected = TaskInstallCandidateResolutionKind::root_prevented;
    }
    auto w = seed(*f, expected == TaskInstallCandidateResolutionKind::root_prevented
                          ? SeedStage::proposal : SeedStage::root);
    const auto& root = w.request.predecessor;
    if (expected == TaskInstallCandidateResolutionKind::root_installed) {
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_candidate({w.record, root})));
    } else if (expected == TaskInstallCandidateResolutionKind::root_prevented) {
        REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_successor(w.request)));
    }
    TaskResultInstallationRequest request{w.record, w.original.identity, w.original.digest};
    auto ref = root;
    ref.id = f->next_id<CommandId>();
    REQUIRE_FALSE(resolve_read_only(*f, w, request, ref));
    ref = root;
    ref.batch_digest = w.request.successor.batch_digest;
    REQUIRE_FALSE(resolve_read_only(*f, w, request, ref));
    auto wrong = request;
    wrong.identity.authentication = sha256(std::vector<std::byte>{std::byte{0xdb}});
    REQUIRE_FALSE(resolve_read_only(*f, w, wrong, root));
    wrong = request;
    wrong.identity.key.command = f->next_id<CommandId>();
    REQUIRE_FALSE(resolve_read_only(*f, w, wrong, root));
    wrong = request;
    wrong.digest.hash = sha256(std::vector<std::byte>{std::byte{0xdc}});
    REQUIRE_FALSE(resolve_read_only(*f, w, wrong, root));
    wrong = request;
    wrong.record.payload.push_back(std::byte{0xdd});
    wrong.record.payload_digest = sha256(wrong.record.payload);
    REQUIRE_FALSE(resolve_read_only(*f, w, wrong, root));

    f->set_acl(w.record.claim.stream, request.identity.key.principal, 0, 2);
    REQUIRE_FALSE(resolve_read_only(*f, w, request, root));
    f->set_acl(w.record.claim.stream, request.identity.key.principal, 2, 3);
    REQUIRE_FALSE(resolve_read_only(*f, w, request, root));
    f->set_acl(w.record.claim.stream, request.identity.key.principal, 7, 4);
    const auto current = advance_owner(*f, w);
    auto stale = resolve_read_only(*f, w, request, root);
    REQUIRE_FALSE(stale);
    CHECK(stale.error().code == "cell.stale_owner");
    request.record.claim.epoch = current;
    auto resolved = resolve_read_only(*f, w, request, root);
    REQUIRE(resolved);
    CHECK(resolved->kind == expected);
    CHECK(resolved->candidate == root);
    CHECK(resolved->installation.has_value() == (expected == TaskInstallCandidateResolutionKind::root_installed));
}

TEST_CASE("PostgreSQL successor recovery discovers exact activation only under current authority",
          "[integration][cell_pg][successor_installation][successor_recovery]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    const TaskResultInstallationRequest discovery{w.record, w.proposal.identity, w.proposal.digest};
    auto absent = w.store->discover_successor_activation(discovery);
    REQUIRE(absent);
    REQUIRE_FALSE(absent->has_value()); // Proposal-only is not activation authority.
    bool installed = false;
    bool confirmed = false;
    SECTION("activated but not installed") {}
    SECTION("installed but unconfirmed") { installed = true; }
    SECTION("positively confirmed") { installed = true; confirmed = true; }
    REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
    if (installed) {
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_successor(w.request)));
        require_installed(*f, w);
    }
    if (confirmed) {
        REQUIRE(w.store->confirm_successor(w.request));
        require_installed(*f, w, true);
    }
    auto found = w.store->discover_successor_activation(discovery);
    REQUIRE(found);
    REQUIRE(found->has_value());
    CHECK((**found).predecessor == w.request.predecessor);
    CHECK((**found).activation.candidate.candidate == w.request.successor);
    CHECK((**found).activation.candidate.installed == installed);
    CHECK((**found).activation.installed_epoch.has_value() == installed);
    CHECK((**found).activation.installed_at.has_value() == installed);
    CHECK((**found).activation.confirmed_at.has_value() == confirmed);
    auto wrong = discovery;
    wrong.identity.authentication = sha256(std::vector<std::byte>{std::byte{0xdb}});
    REQUIRE_FALSE(w.store->discover_successor_activation(wrong));
    wrong = discovery;
    wrong.digest.hash = sha256(std::vector<std::byte>{std::byte{0xdc}});
    REQUIRE_FALSE(w.store->discover_successor_activation(wrong));
    w.record.payload.push_back(std::byte{0xdd});
    w.record.payload_digest = sha256(w.record.payload);
    REQUIRE_FALSE(w.store->discover_successor_activation({w.record, w.proposal.identity, w.proposal.digest}));
    f->set_acl(w.record.claim.stream, w.proposal.identity.key.principal, 0, 2);
    REQUIRE_FALSE(w.store->discover_successor_activation(discovery));
}

TEST_CASE("PostgreSQL successor read-only confirmation never writes confirmed_at",
          "[integration][cell_pg][successor_installation][successor_recovery]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    auto activation_row = [&] {
        auto args = scope(w);
        auto row = sql(f->conn, "SELECT COALESCE(row_to_json(a)::text,'null'),COALESCE(xmin::text,'none') "
            "FROM oly_cell.task_candidate_successor_activations a WHERE tenant_id=$1 AND task_id=$2", args);
        REQUIRE(PQntuples(row) == 1);
        return std::array<std::string, 2>{text(row, 0, 0), text(row, 0, 1)};
    };
    auto outcome = w.store->confirm_successor_installation(w.request);
    REQUIRE(outcome);
    REQUIRE(outcome->observation == TaskResultInstallationObservation::unresolved);
    CHECK(outcome->reason.code == "cell.successor_activation_required");
    CHECK_FALSE(outcome->receipt);
    CHECK_FALSE(outcome->evidence);
    REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
    const auto before_uninstalled = activation_row();
    outcome = w.store->confirm_successor_installation(w.request);
    REQUIRE(outcome);
    REQUIRE(outcome->observation == TaskResultInstallationObservation::unresolved);
    CHECK(outcome->reason.code == "cell.successor_installation_unproven");
    CHECK_FALSE(outcome->receipt);
    CHECK(activation_row() == before_uninstalled);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_successor(w.request)));
    require_installed(*f, w);
    const auto before_readonly = activation_row();
    outcome = w.store->confirm_successor_installation(w.request);
    REQUIRE(outcome);
    REQUIRE(outcome->observation == TaskResultInstallationObservation::confirmed);
    REQUIRE(outcome->receipt);
    REQUIRE(outcome->evidence);
    CHECK(outcome->receipt->result == w.proposal.result);
    CHECK(outcome->receipt->result_code == w.proposal.result_code);
    CHECK(activation_row() == before_readonly); // No confirmed_at UPDATE on the read path.
    REQUIRE(w.store->confirm_successor(w.request));
    CHECK(activation_row() != before_readonly); // The writing port, not the reader, records confirmation.
    require_installed(*f, w, true);
}

TEST_CASE("PostgreSQL successor keyset pages survive owner changes and skip confirmed keys",
          "[integration][cell_pg][successor_installation][successor_recovery]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto first = seed(*f);
    auto middle = sibling(*f, first);
    auto last = sibling(*f, first);
    REQUIRE(first.record.claim.task < middle.record.claim.task);
    REQUIRE(middle.record.claim.task < last.record.claim.task);
    const auto partition = partition_for(first.record.claim.stream);
    const auto old = first.record.claim.epoch;
    auto& store = *first.store;
    // Activate out of key order. Install only after every proposal has passed its head guard.
    for (const auto* request : {&last.request, &middle.request, &first.request})
        REQUIRE(store.activate_successor(*request).observation == TaskBoundaryObservation::confirmed);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(store.install_successor(middle.request)));
    const auto cursor = require_scan(first, old, 2, std::nullopt, {&first, &middle}, &middle);
    const auto current = advance_owner(*f, first);
    auto stale = store.scan_successor_activations(partition, old, 2, cursor);
    REQUIRE_FALSE(stale);
    REQUIRE(stale.error().code == "cell.stale_owner");
    const auto end = require_scan(first, current, 2, cursor, {&last});
    require_scan(first, current, 2, end, {});

    const auto start = require_scan(first, current, 1, std::nullopt, {&first});
    require_scan(first, current, 2, start, {&middle, &last}, &middle);
    middle.request.record.claim.epoch = current;
    auto proof = store.confirm_successor(middle.request);
    REQUIRE(proof);
    REQUIRE(proof->observation == TaskResultInstallationObservation::confirmed);
    // Filtering must precede LIMIT, and a cursor remains valid after its row is confirmed.
    require_scan(first, current, 2, std::nullopt, {&first, &last});
    require_scan(first, current, 1, start, {&last});
    require_scan(first, current, 2, cursor, {&last});
}

TEST_CASE("PostgreSQL successor scan rejects the whole page when a later principal loses access",
          "[integration][cell_pg][successor_installation][successor_recovery]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    const auto other = f->next_id<PrincipalId>();
    auto first = seed(*f, SeedStage::proposal, other);
    const auto& stream = first.record.claim.stream;
    const auto epoch = first.record.claim.epoch;
    auto& store = *first.store;
    auto middle = sibling(*f, first);
    auto last = seed_task(*f, store, stream, other, epoch, SeedStage::proposal);
    REQUIRE(first.record.claim.task < middle.record.claim.task);
    REQUIRE(middle.record.claim.task < last.record.claim.task);
    for (const auto* request : {&first.request, &middle.request, &last.request})
        REQUIRE(store.activate_successor(*request).observation == TaskBoundaryObservation::confirmed);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(store.install_successor(middle.request)));
    const auto cursor = require_scan(first, epoch, 1, std::nullopt, {&first});

    f->set_acl(stream, other, 0, 2);
    // The installed, unconfirmed prefix is still readable under the new ACL revision.
    require_scan(first, epoch, 1, cursor, {&middle}, &middle);
    const auto snapshot = [&] {
        // Include the cursor row and both page rows. xmin also catches no-op writes.
        auto rows = sql(f->conn, "SELECT json_build_array(a.task_id,a.xmin,a.confirmed_at_ms,"
            "p.xmin,c.xmin,j.xmin,t.xmin,r.xmin,h.xmin)::text "
            "FROM oly_cell.task_candidate_successor_activations a "
            "JOIN oly_cell.task_candidate_successor_proposals p USING (tenant_id,task_id,generation,attempt) "
            "JOIN oly_cell.task_install_candidates c USING (tenant_id,task_id,generation,attempt) "
            "JOIN oly_cell.task_result_journal j USING (tenant_id,task_id,generation,attempt) "
            "JOIN oly_cell.tasks t USING (tenant_id,task_id,generation,attempt) "
            "JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id "
            "AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action "
            "AND r.command_id=t.origin_command_id "
            "JOIN oly_cell.stream_heads h ON h.tenant_id=t.tenant_id AND h.stream_id=t.stream_id "
            "WHERE a.tenant_id=$1 AND a.stream_id=$2 ORDER BY a.task_id", stream_scope(first));
        REQUIRE(PQntuples(rows) == 3);
        return std::array<std::string, 3>{text(rows, 0, 0), text(rows, 1, 0), text(rows, 2, 0)};
    };
    const auto before = snapshot();
    const auto denied = store.scan_successor_activations(partition_for(stream), epoch, 2, cursor);
    REQUIRE_FALSE(denied);
    REQUIRE(denied.error().code == "cell.permission_denied");
    REQUIRE(snapshot() == before);

    f->set_acl(stream, other, 7, 3);
    const auto end = require_scan(first, epoch, 2, cursor, {&middle, &last}, &middle);
    require_scan(first, epoch, 2, end, {});
}

TEST_CASE("PostgreSQL successor scan truncates before an oversized row and returns it alone on resume",
          "[integration][cell_pg][successor_installation][successor_recovery]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto first = seed(*f);
    constexpr std::size_t budget = 16 * 1024 * 1024;
    // Just one large journal. Both payloads together fit exactly without the canonical batches.
    auto large = sibling(*f, first, budget - first.record.payload.size());
    auto last = sibling(*f, first);
    REQUIRE(first.record.claim.task < large.record.claim.task);
    REQUIRE(large.record.claim.task < last.record.claim.task);
    auto bytes = encode_commit_batch(large.proposal);
    REQUIRE(bytes);
    REQUIRE(large.record.payload.size() + bytes->size() > budget);
    for (const auto* request : {&first.request, &large.request, &last.request})
        REQUIRE(first.store->activate_successor(*request).observation == TaskBoundaryObservation::confirmed);
    const auto epoch = first.record.claim.epoch;
    const auto before = require_scan(first, epoch, 64, std::nullopt, {&first});
    const auto alone = require_scan(first, epoch, 64, before, {&large});
    const auto end = require_scan(first, epoch, 64, alone, {&last});
    require_scan(first, epoch, 64, end, {});
}

TEST_CASE("PostgreSQL successor activation scan pages current proof and excludes confirmed rows",
          "[integration][cell_pg][successor_installation][successor_recovery]") {
    auto f = Fixture::open();
    if (!f) SKIP("OLY_PG_DSN is not set");
    auto w = seed(*f);
    const auto partition = partition_for(w.record.claim.stream);
    const auto epoch = w.record.claim.epoch;
    REQUIRE(w.store->activate_successor(w.request).observation == TaskBoundaryObservation::confirmed);
    auto page = w.store->scan_successor_activations(partition, epoch, 64);
    REQUIRE(page);
    REQUIRE(page->activations.size() == 1);
    REQUIRE(page->next);
    CHECK(page->activations[0].predecessor == w.request.predecessor);
    CHECK(page->activations[0].activation.candidate.candidate == w.request.successor);
    CHECK_FALSE(page->activations[0].activation.candidate.installed);
    auto after = w.store->scan_successor_activations(partition, epoch, 64, *page->next);
    REQUIRE(after);
    CHECK(after->activations.empty());
    CHECK_FALSE(after->next);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(w.store->install_successor(w.request)));
    require_installed(*f, w);
    page = w.store->scan_successor_activations(partition, epoch, 64);
    REQUIRE(page);
    REQUIRE(page->activations.size() == 1);
    CHECK(page->activations[0].activation.candidate.installed);
    CHECK(page->activations[0].activation.installed_epoch.has_value());
    CHECK(page->activations[0].activation.installed_at.has_value());
    REQUIRE(w.store->confirm_successor(w.request));
    require_installed(*f, w, true);
    page = w.store->scan_successor_activations(partition, epoch, 64);
    REQUIRE(page);
    CHECK(page->activations.empty());
    CHECK_FALSE(page->next);
    REQUIRE_FALSE(w.store->scan_successor_activations(partition, epoch, 0));
    REQUIRE_FALSE(w.store->scan_successor_activations(partition, epoch, 65));
    auto other_stream = f->next_unassigned_stream();
    while (partition_for(other_stream) == partition) other_stream.stream = f->next_id<StreamId>();
    auto cursor = TaskResultKey{other_stream, w.record.claim.task, w.record.claim.generation,
                                w.record.claim.attempt};
    REQUIRE_FALSE(w.store->scan_successor_activations(partition, epoch, 64, cursor));
}
