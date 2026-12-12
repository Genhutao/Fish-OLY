// Real PostgreSQL restart/revalidation integration for durable known task results.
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
void apply_recovery_migrations(PGconn* conn) {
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

struct RecoveryWorld {
    std::string dsn;
    StreamKey stream;
    PrincipalId principal;
    TaskId task;
    CommandIdentity identity;
    RequestDigest digest;
    TaskClaim claim;
    TaskDispatchIntent intent;
    CommitBatch original_batch;
    std::uint64_t permissions{6};
};

RecoveryWorld seed(Fixture& f) {
    apply_recovery_migrations(f.conn);
    RecoveryWorld w;
    w.dsn = f.dsn;
    w.stream = {f.next_id<TenantId>(), f.next_id<StreamId>()};
    w.principal = f.next_id<PrincipalId>();
    const auto authority = f.seed(w.stream);
    const auto partition = partition_for(w.stream);
    Args head;
    head.id(w.stream.tenant);
    head.id(w.stream.stream);
    head.integer(partition.value);
    sql(f.conn, "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,head_seq,"
        "state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) "
        "VALUES ($1,$2,$3,0,0,0,1,'active',1,''::bytea)", head);
    Args acl;
    acl.id(w.stream.tenant);
    acl.id(w.stream.stream);
    acl.id(w.principal);
    sql(f.conn, "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,revision) "
        "VALUES ($1,$2,$3,7,1)", acl);
    PostgresStoreOptions options;
    options.connection_string = f.dsn;
    auto opened = PostgresCellStore::open(options);
    REQUIRE(opened);
    auto store = std::move(*opened);
    w.identity.key = {w.stream, w.principal, "task.result.recovery", f.next_id<CommandId>()};
    w.identity.issuer_generation = Generation{1};
    w.identity.issued_at = UnixMillis{f.now - 1000};
    w.identity.admission_until = UnixMillis{f.now + 60000};
    w.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x44}});
    w.digest = {1, sha256(std::vector<std::byte>{std::byte{0x45}})};
    AdmissionRequest admission;
    admission.identity = w.identity;
    admission.digest = w.digest;
    admission.guard = {partition, authority.epoch,
                       {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, w.permissions};
    admission.now = UnixMillis{f.now};
    admission.canonical_input = {std::byte{0x46}};
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(store->admit(admission)));

    w.task = f.next_id<TaskId>();
    Args task;
    task.id(w.stream.tenant);
    task.id(w.task);
    task.id(w.stream.stream);
    task.integer(partition.value);
    task.id(w.principal);
    task.add(w.identity.key.action);
    task.id(w.identity.key.command);
    sql(f.conn, "INSERT INTO oly_cell.tasks (tenant_id,task_id,stream_id,partition_id,"
        "origin_principal_id,origin_action,origin_command_id,ready_at_ms,input) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,oly_cell.wall_ms(),''::bytea)", task);
    Args claimed;
    claimed.id(w.stream.tenant);
    claimed.id(w.task);
    sql(f.conn, "UPDATE oly_cell.tasks SET state='claimed',generation=2,attempt=1,"
        "claim_until_ms=oly_cell.wall_ms()+60000 WHERE tenant_id=$1 AND task_id=$2", claimed);

    w.claim.task.id = w.task;
    w.claim.task.stream = w.stream;
    w.claim.task.origin = w.identity.key.command;
    w.claim.task.state = TaskState::claimed;
    w.claim.task.generation = Generation{2};
    w.claim.task.attempt = Attempt{1};
    w.claim.task.ready_at = UnixMillis{f.now};
    w.claim.claim_until = UnixMillis{f.now + 60000};
    w.claim.generation = Generation{2};
    w.intent = {{w.task, w.stream, authority.epoch, Generation{2}, Attempt{1}},
                "recovery-supplier", "recovery-effect", true};

    auto& batch = w.original_batch;
    batch.identity = w.identity;
    batch.digest = w.digest;
    batch.guard = admission.guard;
    batch.now = admission.now;
    batch.terminal_state = CommandState::committed;
    batch.result_code = "external-ok";
    batch.result = {std::byte{0x5a}};
    batch.retain_until = UnixMillis{f.now + 86400000};
    return w;
}

TaskKnownResult known_result(const RecoveryWorld& w) {
    TaskKnownResult known;
    known.claim = w.claim;
    known.intent = w.intent;
    known.completion.kind = TaskCompletion::Kind::delivered;
    known.completion.task = w.task;
    known.completion.stream = w.stream;
    known.completion.generation = w.claim.generation;
    known.completion.result = w.original_batch;
    return known;
}

class Executor final : public TaskExecutor {
public:
    bool has_capacity() const noexcept override { return true; }
    TaskPreparation prepare(const TaskClaim&) override {
        ++prepares;
        TaskDispatchIntent intent{TaskClaimRef{TaskId{}, StreamKey{TenantId{}, StreamId{}},
            OwnerEpoch{0}, Generation{0}, Attempt{0}}, {}, {}, false};
        CommitBatch rejection;
        return TaskPreparation{TaskPreparation::Kind::retryable, std::move(intent),
                               std::move(rejection), {}};
    }
    void start(const TaskClaim&, const TaskDispatchIntent&) override { ++starts; }
    std::uint32_t poll(std::vector<TaskCompletion>&, std::uint32_t) override { return 0; }
    void request_cancel(const StreamKey&, TaskId, Generation) noexcept override { ++cancels; }
    unsigned prepares{}, starts{}, cancels{};
};

class BusinessRevalidator final : public TaskResultRevalidator {
public:
    BusinessRevalidator(PostgresCellStore& store, RecoveryWorld& world,
                        OwnerEpoch current_epoch, bool conflict)
        : store_(store), world_(world), current_epoch_(current_epoch.value), conflict_(conflict) {}
    Result<std::optional<CommitBatch>> revalidate(const TaskKnownResult& known) override {
        ++calls;
        REQUIRE(known.intent.claim.epoch.value < current_epoch_);
        REQUIRE(known.completion.result.guard.epoch == known.intent.claim.epoch);
        auto current = store_.authority(world_.stream, world_.principal, world_.permissions);
        if (!current) return unexpected(current.error());
        auto fresh = known.completion.result;
        fresh.guard.epoch = current->snapshot.owner.epoch;
        fresh.guard.expected = current->snapshot.version;
        fresh.guard.required_permissions = world_.permissions;
        fresh.result = {std::byte{0x7b}};
        if (conflict_) ++fresh.guard.expected.head.value;
        current_epoch_ = fresh.guard.epoch.value;
        return std::optional<CommitBatch>{std::move(fresh)};
    }
    std::int64_t current_epoch_{2};
    unsigned calls{};
private:
    PostgresCellStore& store_;
    RecoveryWorld& world_;
    bool conflict_;
};

TaskRunnerOptions runner_options(const StreamKey& stream, OwnerEpoch epoch) {
    TaskRunnerOptions options;
    options.partition = partition_for(stream);
    options.owner_epoch = epoch;
    options.max_claims_per_pump = 1;
    options.max_dispatches_per_pump = 1;
    options.max_completions_per_pump = 1;
    options.max_recoveries_per_pump = 1;
    options.max_in_flight = 1;
    options.max_pending_recoveries = 1;
    options.journal_required = true;
    options.max_retained_results_per_pump = 4;
    return options;
}

void install_new_owner(Fixture& f, const StreamKey& stream, OwnerEpoch& epoch) {
    Args partition;
    partition.integer(partition_for(stream).value);
    auto owner = sql(f.conn, "SELECT owner_epoch FROM oly_cell.partitions WHERE partition_id=$1", partition);
    REQUIRE(PQntuples(owner) == 1);
    epoch = OwnerEpoch{integer(owner, 0, 0) + 1};
    Args update;
    update.integer(partition_for(stream).value);
    update.id(f.next_id<CellId>());
    update.integer(epoch.value);
    sql(f.conn, "UPDATE oly_cell.partitions SET cell_id=$2,owner_epoch=$3 WHERE partition_id=$1", update);
}

std::unique_ptr<PostgresCellStore> reopen_store(const std::string& dsn) {
    PostgresStoreOptions options;
    options.connection_string = dsn;
    auto opened = PostgresCellStore::open(std::move(options));
    REQUIRE(opened);
    return std::move(*opened);
}

void require_task_terminal(Fixture& f, const RecoveryWorld& w) {
    Args key;
    key.id(w.stream.tenant);
    key.id(w.task);
    auto task = sql(f.conn, "SELECT state::text,generation,attempt FROM oly_cell.tasks "
        "WHERE tenant_id=$1 AND task_id=$2", key);
    REQUIRE(PQntuples(task) == 1);
    REQUIRE(text(task, 0, 0) == "terminal");
    REQUIRE(integer(task, 0, 1) == w.claim.generation.value);
    REQUIRE(integer(task, 0, 2) == w.claim.task.attempt.value);
    Args receipt;
    receipt.id(w.stream.tenant);
    receipt.id(w.principal);
    receipt.id(w.stream.stream);
    receipt.add(w.identity.key.action);
    receipt.id(w.identity.key.command);
    auto result = sql(f.conn, "SELECT state::text,result_code,result FROM oly_cell.receipts "
        "WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 AND action=$4 AND command_id=$5", receipt);
    REQUIRE(PQntuples(result) == 1);
    REQUIRE(text(result, 0, 0) == "committed");
    REQUIRE(text(result, 0, 1) == "external-ok");
    auto installed = sql(f.conn, "SELECT installed_at_ms IS NOT NULL,installed_command_id=$3::bytea "
        "FROM oly_cell.task_result_journal WHERE tenant_id=$1 AND task_id=$2", [&] {
            Args args;
            args.id(w.stream.tenant);
            args.id(w.task);
            args.id(w.identity.key.command);
            return args;
        }());
    REQUIRE(PQntuples(installed) == 1);
    REQUIRE(text(installed, 0, 0) == "t");
    REQUIRE(text(installed, 0, 1) == "t");
}
} // namespace

TEST_CASE("PostgreSQL retained result survives restart and requires explicit business revalidation",
          "[integration][cell_pg][task_result_recovery]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto world = seed(*fixture);
    auto original = known_result(world);
    auto encoded = encode_task_known_result(original);
    REQUIRE(encoded);
    TaskResultRecord record{world.intent.claim, task_result_codec_version, *encoded, sha256(*encoded)};

    // First process persists only opaque original claim/intent/result evidence.
    auto first_store = reopen_store(world.dsn);
    auto retained = first_store->retain_result(record);
    REQUIRE(retained.observation == TaskBoundaryObservation::confirmed);
    first_store.reset(); // Simulate process/runner restart.

    OwnerEpoch current_epoch;
    install_new_owner(*fixture, world.stream, current_epoch);
    auto restarted_store = reopen_store(world.dsn);
    Executor no_network;
    auto options = runner_options(world.stream, current_epoch);

    SECTION("no revalidator leaves evidence outstanding") {
        auto runner = TaskRunner::open(options, *restarted_store, no_network, restarted_store.get());
        REQUIRE(runner);
        auto stats = runner->pump(UnixMillis{fixture->now + 1});
        REQUIRE(stats.retained_scanned == 1);
        REQUIRE(stats.revalidated == 0);
        REQUIRE(stats.retained_outstanding == 1);
        REQUIRE(no_network.starts == 0);
        REQUIRE(no_network.prepares == 0);
        auto page = restarted_store->scan_retained_results(options.partition, current_epoch, 4);
        REQUIRE(page);
        REQUIRE(page->records.size() == 1);
        REQUIRE(page->records[0].payload == *encoded);
        REQUIRE(page->records[0].payload_digest == sha256(*encoded));
    }

    SECTION("fresh authority batch installs and atomically marks the result") {
        BusinessRevalidator revalidator(*restarted_store, world, current_epoch, false);
        auto runner = TaskRunner::open(options, *restarted_store, no_network,
                                       restarted_store.get(), &revalidator);
        REQUIRE(runner);
        auto stats = runner->pump(UnixMillis{fixture->now + 1});
        REQUIRE(stats.retained_scanned == 1);
        REQUIRE(stats.revalidated == 1);
        REQUIRE(stats.retained_outstanding == 0);
        REQUIRE(revalidator.calls == 1);
        REQUIRE(no_network.starts == 0);
        REQUIRE(no_network.prepares == 0);
        require_task_terminal(*fixture, world);
        auto page = restarted_store->scan_retained_results(options.partition, current_epoch, 4);
        REQUIRE(page);
        REQUIRE(page->records.empty());
    }

    SECTION("fresh business check with stale stream version keeps evidence") {
        BusinessRevalidator revalidator(*restarted_store, world, current_epoch, true);
        auto runner = TaskRunner::open(options, *restarted_store, no_network,
                                       restarted_store.get(), &revalidator);
        REQUIRE(runner);
        auto stats = runner->pump(UnixMillis{fixture->now + 1});
        REQUIRE(stats.retained_scanned == 1);
        REQUIRE(stats.revalidated == 0);
        REQUIRE(stats.install_retried == 1);
        REQUIRE(stats.last_error.code == "cell.version_conflict");
        REQUIRE(stats.retained_outstanding == 1);
        REQUIRE(revalidator.calls == 1);
        REQUIRE(no_network.starts == 0);
        REQUIRE(no_network.prepares == 0);
        auto page = restarted_store->scan_retained_results(options.partition, current_epoch, 4);
        REQUIRE(page);
        REQUIRE(page->records.size() == 1);
        REQUIRE(page->records[0].payload == *encoded);
        REQUIRE(page->records[0].payload_digest == sha256(*encoded));
        Args task;
        task.id(world.stream.tenant);
        task.id(world.task);
        auto state = sql(fixture->conn, "SELECT state::text FROM oly_cell.tasks "
            "WHERE tenant_id=$1 AND task_id=$2", task);
        REQUIRE(PQntuples(state) == 1);
        REQUIRE(text(state, 0, 0) == "claimed");
    }
}
