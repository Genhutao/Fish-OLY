// OLY · N2 task runner: real PostgreSQL dispatch boundary, safe retry, unknown and
// generation fencing. Without OLY_PG_DSN every case SKIPs explicitly.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "support/cell_pg_fixture.hpp"

#include <oly/cell_pg/postgres_store.hpp>
#include <oly/cell_svc/task_runner.hpp>

#include <catch2/catch_test_macros.hpp>

#include <libpq-fe.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::cell;
using oly::test::cell_pg::Args;
using oly::test::cell_pg::Fixture;
using oly::test::cell_pg::integer;
using oly::test::cell_pg::sql;
using oly::test::cell_pg::text;

namespace {

constexpr std::uint64_t write_permission = 1ull << 1;
constexpr std::int64_t day_ms = 24 * 60 * 60 * 1000;

std::string hex_bytes(const std::array<std::byte, 32>& bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text = "\\x";
    text.reserve(2 + bytes.size() * 2);
    for (const auto byte : bytes) {
        const auto value = std::to_integer<unsigned>(byte);
        text.push_back(digits[value >> 4]);
        text.push_back(digits[value & 15]);
    }
    return text;
}

std::int64_t db_now(PGconn* conn) {
    auto result = sql(conn, "SELECT oly_cell.wall_ms()");
    REQUIRE(PQntuples(result) == 1);
    return integer(result, 0, 0);
}

void apply_task_migration(PGconn* conn, int version, const std::string& candidate) {
    Args args;
    args.integer(version);
    auto existing = sql(conn,
        "SELECT candidate FROM oly_cell.schema_migrations WHERE version = $1", args);
    if (PQntuples(existing) == 1) {
        REQUIRE(text(existing, 0, 0) == candidate);
        return;
    }
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    const std::string relative_path = "schema/" + candidate + ".sql";
    const std::string path = root && *root
                                 ? std::string(root) + "/" + relative_path
                                 : relative_path;
    std::ifstream file(path, std::ios::binary);
    INFO("migration file: " << path);
    REQUIRE(file.good());
    const std::string script{std::istreambuf_iterator<char>(file),
                             std::istreambuf_iterator<char>()};
    REQUIRE_FALSE(script.empty());
    oly::test::cell_pg::PgResult result{PQexec(conn, script.c_str())};
    REQUIRE(static_cast<PGresult*>(result) != nullptr);
    INFO("migration: " << PQresultErrorMessage(result));
    REQUIRE(PQresultStatus(result) == PGRES_COMMAND_OK);
    auto applied = sql(conn,
        "SELECT candidate FROM oly_cell.schema_migrations WHERE version = $1", args);
    REQUIRE(PQntuples(applied) == 1);
    REQUIRE(text(applied, 0, 0) == candidate);
}

void apply_task_runner_migration(PGconn* conn) {
    apply_task_migration(conn, 2, "0002_task_runner_dispatch_guard");
}

void apply_dispatch_authorization_migration(PGconn* conn) {
    apply_task_runner_migration(conn);
    apply_task_migration(conn, 3, "0003_dispatch_authorization");
    apply_task_migration(conn, 4, "0004_task_recovery_scan");
}

struct World {
    StreamKey stream;
    PartitionId partition;
    OwnerEpoch epoch;
    PrincipalId writer;
    CommandId command;
    TaskId task;
    CommandIdentity identity;
    RequestDigest digest;
    StreamVersion version{Sequence{0}, Revision{0}, Revision{0}, Revision{1}};
    UnixMillis now;
};

std::int64_t task_count(PGconn* conn, PartitionId partition) {
    Args args;
    args.integer(static_cast<std::int64_t>(partition.value));
    auto result = sql(conn,
        "SELECT count(*) FROM oly_cell.tasks WHERE partition_id = $1", args);
    REQUIRE(PQntuples(result) == 1);
    return integer(result, 0, 0);
}

class SeedTransaction final {
public:
    explicit SeedTransaction(PGconn* conn) : conn_(conn) {
        sql(conn_, "BEGIN");
    }
    SeedTransaction(const SeedTransaction&) = delete;
    SeedTransaction& operator=(const SeedTransaction&) = delete;
    ~SeedTransaction() noexcept {
        if (!committed_) {
            // Catch2 REQUIRE failures unwind this guard too. Cleanup must not assert or
            // throw while propagating the original fixture failure.
            if (PGresult* result = PQexec(conn_, "ROLLBACK")) PQclear(result);
        }
    }
    void commit() {
        sql(conn_, "COMMIT");
        committed_ = true;
    }

private:
    PGconn* conn_;
    bool committed_{};
};

World seed_world(Fixture& fixture) {
    // Dispatch now requires v3 and the original admission permission mask. Apply schema
    // migrations before opening the fixture's data transaction.
    apply_dispatch_authorization_migration(fixture.conn);
    World world;
    bool isolated = false;
    for (int attempt = 0; attempt < 16; ++attempt) {
        world.stream = {fixture.next_id<TenantId>(), fixture.next_id<StreamId>()};
        world.partition = partition_for(world.stream);
        if (task_count(fixture.conn, world.partition) == 0) {
            isolated = true;
            break;
        }
    }
    REQUIRE(isolated);
    SeedTransaction transaction(fixture.conn);
    const auto authority = fixture.seed(world.stream);
    world.epoch = authority.epoch;
    world.writer = fixture.next_id<PrincipalId>();
    world.command = fixture.next_id<CommandId>();
    world.now = UnixMillis{db_now(fixture.conn)};

    world.identity.format = 1;
    world.identity.key = {world.stream, world.writer, "task.run", world.command};
    world.identity.issuer_generation = Generation{1};
    world.identity.issued_at = UnixMillis{world.now.value - 1000};
    world.identity.admission_until = UnixMillis{world.now.value + 60000};
    std::array<std::byte, 32> authentication{};
    authentication.fill(std::byte{0x11});
    world.identity.authentication = ContentId::from_bytes(authentication);
    std::array<std::byte, 32> digest{};
    digest.fill(std::byte{0x22});
    world.digest = RequestDigest{1, ContentId::from_bytes(digest)};

    Args stream;
    stream.id(world.stream.tenant);
    stream.id(world.stream.stream);
    stream.integer(static_cast<std::int64_t>(world.partition.value));
    sql(fixture.conn,
        "INSERT INTO oly_cell.stream_heads "
        "(tenant_id, stream_id, partition_id, head_seq, state_revision, policy_revision, "
        "acl_revision, lifecycle, state_schema, current_state) "
        "VALUES ($1, $2, $3, 0, 0, 0, 1, 'active', 1, ''::bytea)",
        stream);

    Args acl;
    acl.id(world.stream.tenant);
    acl.id(world.stream.stream);
    acl.id(world.writer);
    acl.integer(7); // read|write|manage
    sql(fixture.conn,
        "INSERT INTO oly_cell.acl (tenant_id, stream_id, principal_id, permissions, revision) "
        "VALUES ($1, $2, $3, $4, 1)",
        acl);

    Args receipt;
    receipt.id(world.stream.tenant);
    receipt.id(world.writer);
    receipt.id(world.stream.stream);
    receipt.add(world.identity.key.action);
    receipt.id(world.command);
    receipt.integer(static_cast<std::int64_t>(world.partition.value));
    receipt.integer(world.identity.issued_at.value);
    receipt.integer(world.identity.admission_until.value);
    receipt.add(hex_bytes(authentication));
    receipt.add(hex_bytes(digest));
    receipt.integer(world.now.value);
    receipt.integer(world.now.value + 60000);
    receipt.integer(static_cast<std::int64_t>(write_permission));
    sql(fixture.conn,
        "INSERT INTO oly_cell.receipts "
        "(tenant_id, principal_id, stream_id, action, command_id, partition_id, "
        "identity_version, issuer_generation, issued_at_ms, admission_until_ms, "
        "identity_authentication, digest_version, request_digest, state, accepted_at_ms, "
        "execution_deadline_ms, result_code, required_permissions) "
        "VALUES ($1, $2, $3, $4, $5, $6, 1, 1, $7, $8, $9, 1, $10, 'accepted', $11, $12, '', $13)",
        receipt);

    Args inbox;
    inbox.id(world.stream.tenant);
    inbox.id(world.writer);
    inbox.id(world.stream.stream);
    inbox.add(world.identity.key.action);
    inbox.id(world.command);
    inbox.integer(world.now.value);
    inbox.add("\\x7461736b2d696e707574"); // Same canonical input as the seeded task.
    sql(fixture.conn,
        "INSERT INTO oly_cell.inbox "
        "(tenant_id, principal_id, stream_id, action, command_id, state, ready_at_ms, "
        "input_schema, canonical_input, generation, claim_until_ms) "
        "VALUES ($1, $2, $3, $4, $5, 'accepted', $6, 1, $7, 1, NULL)",
        inbox);

    world.task = fixture.next_id<TaskId>();
    Args task_args;
    task_args.id(world.stream.tenant);
    task_args.id(world.task);
    task_args.id(world.stream.stream);
    task_args.integer(static_cast<std::int64_t>(world.partition.value));
    task_args.id(world.writer);
    task_args.add(world.identity.key.action);
    task_args.id(world.command);
    task_args.integer(world.now.value);
    task_args.integer(world.now.value + 60000);
    task_args.add("\\x7461736b2d696e707574"); // "task-input"
    sql(fixture.conn,
        "INSERT INTO oly_cell.tasks "
        "(tenant_id, task_id, stream_id, partition_id, origin_principal_id, origin_action, "
        "origin_command_id, state, generation, attempt, ready_at_ms, execution_deadline_ms, "
        "claim_until_ms, ticket_id, input_schema, input, result) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, 'ready', 1, 0, $8, $9, NULL, NULL, 1, $10, NULL)",
        task_args);
    world.version = StreamVersion{Sequence{0}, Revision{0}, Revision{0}, Revision{1}};
    transaction.commit();
    return world;
}

std::unique_ptr<PostgresCellStore> open_store(const std::string& dsn) {
    PostgresStoreOptions options;
    options.connection_string = dsn;
    options.connect_timeout_seconds = 10;
    options.statement_timeout_ms = 30000;
    options.lock_timeout_ms = 5000;
    options.verify_schema = true;
    auto store = PostgresCellStore::open(options);
    if (!store) FAIL("PostgresCellStore::open: " << store.error().code << " / "
                                               << store.error().message);
    return std::move(*store);
}

const TaskClaim* find_claim(const std::vector<TaskClaim>& claims, TaskId task) {
    for (const auto& claim : claims) {
        if (claim.task.id == task) return &claim;
    }
    return nullptr;
}

TaskClaim claim_one(PostgresCellStore& store, const World& world, TaskId task,
                    std::int64_t now, std::int64_t lease_ms = 60000) {
    auto claims = store.claim_due(world.partition, world.epoch, UnixMillis{now},
                                  UnixMillis{now + lease_ms}, 64);
    REQUIRE(claims);
    const TaskClaim* claim = find_claim(*claims, task);
    REQUIRE(claim != nullptr);
    return *claim;
}

struct TaskSnapshot {
    std::string state;
    std::int64_t generation{};
    std::int64_t attempt{};
    std::optional<std::int64_t> claim_until;
    std::string result_hex;
};

TaskSnapshot snapshot(PGconn* conn, const World& world, TaskId task) {
    Args args;
    args.id(world.stream.tenant);
    args.id(task);
    auto row = sql(conn,
        "SELECT state::text, generation, attempt, claim_until_ms, "
        "coalesce(encode(result, 'hex'), '') FROM oly_cell.tasks "
        "WHERE tenant_id = $1 AND task_id = $2",
        args);
    REQUIRE(PQntuples(row) == 1);
    TaskSnapshot out;
    out.state = text(row, 0, 0);
    out.generation = integer(row, 0, 1);
    out.attempt = integer(row, 0, 2);
    if (!PQgetisnull(row, 0, 3)) out.claim_until = integer(row, 0, 3);
    out.result_hex = text(row, 0, 4);
    return out;
}

struct AttemptSnapshot {
    std::string state;
    std::string external_request_state;
    std::string supplier;
    std::string effect_key;
    bool idempotent{};
    std::int64_t dispatch_intent_at_ms{};
};

AttemptSnapshot attempt_snapshot(PGconn* conn, const World& world, TaskId task,
                                 std::int64_t attempt) {
    Args args;
    args.id(world.stream.tenant);
    args.id(task);
    args.integer(attempt);
    auto row = sql(conn,
        "SELECT state::text, external_request_state, supplier, effect_key, "
        "supplier_supports_idempotency, dispatch_intent_at_ms FROM oly_cell.task_attempts "
        "WHERE tenant_id = $1 AND task_id = $2 AND attempt = $3",
        args);
    REQUIRE(PQntuples(row) == 1);
    AttemptSnapshot out;
    out.state = text(row, 0, 0);
    out.external_request_state = text(row, 0, 1);
    out.supplier = text(row, 0, 2);
    out.effect_key = text(row, 0, 3);
    const std::string flag = text(row, 0, 4);
    out.idempotent = flag == "t" || flag == "true" || flag == "1";
    out.dispatch_intent_at_ms = integer(row, 0, 5);
    return out;
}

std::optional<std::string> attempt_state(PGconn* conn, const World& world, TaskId task,
                                         std::int64_t attempt) {
    Args args;
    args.id(world.stream.tenant);
    args.id(task);
    args.integer(attempt);
    auto row = sql(conn,
        "SELECT state::text FROM oly_cell.task_attempts "
        "WHERE tenant_id = $1 AND task_id = $2 AND attempt = $3",
        args);
    if (PQntuples(row) == 0) return std::nullopt;
    return text(row, 0, 0);
}

void expire_claim(PGconn* conn, const World& world, TaskId task) {
    Args args;
    args.id(world.stream.tenant);
    args.id(task);
    sql(conn,
        "UPDATE oly_cell.tasks SET claim_until_ms = oly_cell.wall_ms() - 1 "
        "WHERE tenant_id = $1 AND task_id = $2",
        args);
}

CommitBatch result_batch(Fixture& fixture, const World& world, CommandState terminal,
                         std::string_view code, bool with_fact) {
    CommitBatch batch;
    batch.identity = world.identity;
    batch.digest = world.digest;
    batch.guard = {world.partition, world.epoch, world.version, write_permission};
    batch.now = world.now;
    batch.terminal_state = terminal;
    batch.result_code = std::string(code);
    batch.result = {std::byte{'r'}, std::byte{'e'}, std::byte{'s'}};
    batch.retain_until = UnixMillis{world.now.value + day_ms};
    batch.lifecycle = Lifecycle::active;
    if (with_fact) {
        FactDraft fact;
        fact.event = fixture.next_id<EventId>();
        fact.schema_version = 1;
        fact.kind = "task.result";
        fact.payload = {std::byte{'o'}, std::byte{'k'}};
        batch.facts.push_back(std::move(fact));
    }
    return batch;
}

TaskClaimRef claim_ref(const World& world, const TaskClaim& claim) {
    return TaskClaimRef{claim.task.id, claim.task.stream, world.epoch, claim.generation,
                        claim.task.attempt};
}

TaskDispatchIntent dispatch_intent(const World& world, const TaskClaim& claim) {
    TaskDispatchIntent intent;
    intent.claim = claim_ref(world, claim);
    intent.supplier = "fake-supplier";
    intent.effect_key = "effect-key-1";
    intent.supplier_supports_idempotency = true;
    return intent;
}

class FakeExecutor final : public cell_svc::TaskExecutor {
public:
    enum class Mode { dispatch, retryable, rejected };

    bool has_capacity() const noexcept override { return capacity; }

    cell_svc::TaskPreparation prepare(const TaskClaim& claim) override {
        cell_svc::TaskPreparation preparation;
        if (mode == Mode::retryable) {
            preparation.kind = cell_svc::TaskPreparation::Kind::retryable;
            preparation.reason = err("fake.retryable", "local pre-dispatch retry");
            return preparation;
        }
        if (mode == Mode::rejected) {
            preparation.kind = cell_svc::TaskPreparation::Kind::rejected;
            preparation.rejection = rejection_batch;
            preparation.reason = err("fake.rejected", "explicit pre-dispatch rejection");
            return preparation;
        }
        preparation.kind = cell_svc::TaskPreparation::Kind::dispatch;
        preparation.intent.supplier = "fake-supplier";
        preparation.intent.effect_key = "effect-key-" + std::to_string(claim.task.attempt.value);
        preparation.intent.supplier_supports_idempotency = true;
        return preparation;
    }

    void start(const TaskClaim& claim, const TaskDispatchIntent&) override {
        started.push_back(claim);
    }

    std::uint32_t poll(std::vector<cell_svc::TaskCompletion>& out,
                       std::uint32_t limit) override {
        std::uint32_t drained = 0;
        while (drained < limit && !completions.empty()) {
            out.push_back(std::move(completions.front()));
            completions.erase(completions.begin());
            ++drained;
        }
        return drained;
    }

    void request_cancel(const StreamKey& stream, TaskId task, Generation) noexcept override {
        cancelled_streams.push_back(stream);
        cancelled.push_back(task);
    }

    Mode mode{Mode::dispatch};
    bool capacity{true};
    CommitBatch rejection_batch;
    std::vector<TaskClaim> started;
    std::vector<cell_svc::TaskCompletion> completions;
    std::vector<StreamKey> cancelled_streams;
    std::vector<TaskId> cancelled;
};

cell_svc::TaskRunnerOptions runner_options(const World& world) {
    cell_svc::TaskRunnerOptions options;
    options.partition = world.partition;
    options.owner_epoch = world.epoch;
    options.max_claims_per_pump = 1;
    options.max_dispatches_per_pump = 1;
    options.max_completions_per_pump = 1;
    options.max_recoveries_per_pump = 1;
    options.max_in_flight = 1;
    options.max_pending_recoveries = 2;
    options.max_idempotent_retries = 1;
    options.claim_lease_ms = 60000;
    options.cancel_grace_ms = 100;
    options.recovery_retry_ms = 100;
    return options;
}

} // namespace

TEST_CASE("PostgreSQL begin_dispatch persists, replays and conflicts one intent",
          "[integration][cell_pg][task_runner]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_task_runner_migration(fixture->conn);
    auto world = seed_world(*fixture);
    auto store = open_store(fixture->dsn);
    const auto claim = claim_one(*store, world, world.task, world.now.value);

    // seed_world creates exactly one task; find its id by the claimed stream.
    const TaskId task = claim.task.id;
    const auto intent = dispatch_intent(world, claim);

    auto begin = store->begin_dispatch(intent);
    REQUIRE(begin.observation == TaskBoundaryObservation::confirmed);
    REQUIRE_FALSE(begin.replayed);
    REQUIRE_FALSE(begin.evidence.commit_position.empty());
    auto state = snapshot(fixture->conn, world, task);
    REQUIRE(state.state == "dispatching");
    REQUIRE(state.generation == 2);
    REQUIRE(state.attempt == 1);
    auto attempt = attempt_snapshot(fixture->conn, world, task, 1);
    REQUIRE(attempt.state == "dispatching");
    REQUIRE(attempt.external_request_state == "intent");

    auto replay = store->begin_dispatch(intent);
    REQUIRE(replay.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(replay.replayed);

    auto conflict = intent;
    conflict.effect_key = "different-effect";
    auto conflicted = store->begin_dispatch(conflict);
    REQUIRE(conflicted.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(conflicted.error.code == "cell.dispatch_intent_conflict");

    auto sent = store->confirm_dispatch_sent(intent);
    REQUIRE(sent.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(attempt_snapshot(fixture->conn, world, task, 1).external_request_state == "sent");
    auto sent_again = store->confirm_dispatch_sent(intent);
    REQUIRE(sent_again.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(sent_again.replayed);

    auto begin_after_sent = store->begin_dispatch(intent);
    REQUIRE(begin_after_sent.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(begin_after_sent.error.code == "cell.dispatch_already_sent");

    auto unknown = store->mark_dispatch_unknown(intent);
    REQUIRE(unknown.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(snapshot(fixture->conn, world, task).state == "unknown");
    REQUIRE(attempt_snapshot(fixture->conn, world, task, 1).external_request_state == "unknown");
    auto unknown_again = store->mark_dispatch_unknown(intent);
    REQUIRE(unknown_again.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(unknown_again.replayed);

    auto begin_after_unknown = store->begin_dispatch(intent);
    REQUIRE(begin_after_unknown.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(begin_after_unknown.error.code == "cell.dispatch_already_unknown");

    auto claims = store->claim_due(world.partition, world.epoch, UnixMillis{world.now.value},
                                   UnixMillis{world.now.value + 60000}, 64);
    REQUIRE(claims);
    REQUIRE(find_claim(*claims, task) == nullptr);
}

TEST_CASE("0002 migration backfills historical attempts as sent and recovery stays unknown",
          "[integration][cell_pg][task_runner]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);
    auto store = open_store(fixture->dsn);
    const auto claim = claim_one(*store, world, world.task, world.now.value);

    // Simulate a 0001-era dispatch-intent row: insert without external_request_state. If
    // 0002 was already applied, the column default must still be 'sent'; if it was not,
    // the migration backfill must produce the same conservative value.
    Args dispatch;
    dispatch.id(world.stream.tenant);
    dispatch.id(world.task);
    sql(fixture->conn,
        "UPDATE oly_cell.tasks SET state = 'dispatching' "
        "WHERE tenant_id = $1 AND task_id = $2",
        dispatch);
    Args legacy;
    legacy.id(world.stream.tenant);
    legacy.id(world.task);
    legacy.integer(claim.task.attempt.value);
    legacy.integer(claim.generation.value);
    legacy.integer(db_now(fixture->conn));
    sql(fixture->conn,
        "INSERT INTO oly_cell.task_attempts "
        "(tenant_id, task_id, attempt, generation, state, supplier, effect_key, "
        "supplier_supports_idempotency, dispatch_intent_at_ms) "
        "VALUES ($1, $2, $3, $4, 'dispatching', 'legacy-supplier', 'legacy-effect', false, $5)",
        legacy);
    apply_task_runner_migration(fixture->conn);
    REQUIRE(attempt_snapshot(fixture->conn, world, world.task, claim.task.attempt.value)
                .external_request_state == "sent");

    expire_claim(fixture->conn, world, world.task);
    auto recovered = store->recover_claim(claim_ref(world, claim),
                                          UnixMillis{db_now(fixture->conn)});
    REQUIRE(recovered);
    REQUIRE(snapshot(fixture->conn, world, world.task).state == "unknown");
    REQUIRE(attempt_snapshot(fixture->conn, world, world.task, claim.task.attempt.value)
                .external_request_state == "unknown");
}

TEST_CASE("PostgreSQL dispatch boundary validates owner, generation and real lease",
          "[integration][cell_pg][task_runner]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_task_runner_migration(fixture->conn);
    auto world = seed_world(*fixture);
    auto store = open_store(fixture->dsn);
    const auto claim = claim_one(*store, world, world.task, world.now.value);
    const auto intent = dispatch_intent(world, claim);

    auto stale_owner = intent;
    stale_owner.claim.epoch = OwnerEpoch{world.epoch.value + 1};
    auto fenced = store->begin_dispatch(stale_owner);
    REQUIRE(fenced.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(fenced.error.code == "cell.stale_owner");

    auto stale_generation = intent;
    stale_generation.claim.generation = Generation{claim.generation.value + 1};
    auto stale = store->begin_dispatch(stale_generation);
    REQUIRE(stale.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(stale.error.code == "cell.stale_generation");

    expire_claim(fixture->conn, world, claim.task.id);
    auto expired = store->begin_dispatch(intent);
    REQUIRE(expired.observation == TaskBoundaryObservation::not_committed);
    REQUIRE(expired.error.code == "cell.claim_expired");

    // No boundary was committed, so the same claim can return to ready without deleting
    // any attempt audit row (none exists yet).
    auto retry = store->retry_undispatched(intent.claim);
    REQUIRE(retry.observation == TaskBoundaryObservation::confirmed);
    auto state = snapshot(fixture->conn, world, claim.task.id);
    REQUIRE(state.state == "ready");
    REQUIRE(state.generation == claim.generation.value + 1);
    REQUIRE(!attempt_state(fixture->conn, world, claim.task.id, claim.task.attempt.value));
}

TEST_CASE("PostgreSQL safe retry preserves the attempt row and unknown keeps the charge",
          "[integration][cell_pg][task_runner]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_task_runner_migration(fixture->conn);
    auto world = seed_world(*fixture);
    auto store = open_store(fixture->dsn);
    const auto claim = claim_one(*store, world, world.task, world.now.value);
    const auto intent = dispatch_intent(world, claim);

    auto begin = store->begin_dispatch(intent);
    REQUIRE(begin.observation == TaskBoundaryObservation::confirmed);
    auto retry = store->retry_undispatched(intent.claim);
    REQUIRE(retry.observation == TaskBoundaryObservation::confirmed);
    auto state = snapshot(fixture->conn, world, claim.task.id);
    REQUIRE(state.state == "ready");
    REQUIRE(state.generation == claim.generation.value + 1);
    auto attempt = attempt_snapshot(fixture->conn, world, claim.task.id,
                                    claim.task.attempt.value);
    REQUIRE(attempt.state == "dispatching");
    REQUIRE(attempt.external_request_state == "intent");
    REQUIRE(attempt.dispatch_intent_at_ms >= world.now.value);

    // The next claim gets a new attempt and keeps the old audit row.
    const auto next = claim_one(*store, world, claim.task.id, world.now.value + 1);
    REQUIRE(next.task.attempt == Attempt{claim.task.attempt.value + 1});
    auto next_intent = dispatch_intent(world, next);
    next_intent.effect_key = "effect-key-2";
    auto next_begin = store->begin_dispatch(next_intent);
    REQUIRE(next_begin.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(attempt_state(fixture->conn, world, claim.task.id, 1) ==
            std::optional<std::string>{"dispatching"});
    REQUIRE(attempt_state(fixture->conn, world, claim.task.id, 2) ==
            std::optional<std::string>{"dispatching"});

    auto sent = store->confirm_dispatch_sent(next_intent);
    REQUIRE(sent.observation == TaskBoundaryObservation::confirmed);
    auto unknown = store->mark_dispatch_unknown(next_intent);
    REQUIRE(unknown.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(snapshot(fixture->conn, world, claim.task.id).state == "unknown");
    REQUIRE(attempt_snapshot(fixture->conn, world, claim.task.id, 2).external_request_state ==
            "unknown");
}

TEST_CASE("PostgreSQL recover_claim recovers intent-only and marks sent dispatch unknown",
          "[integration][cell_pg][task_runner]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_task_runner_migration(fixture->conn);
    auto world = seed_world(*fixture);
    auto store = open_store(fixture->dsn);

    const auto first = claim_one(*store, world, world.task, world.now.value);
    const auto first_intent = dispatch_intent(world, first);
    REQUIRE(store->begin_dispatch(first_intent).observation ==
            TaskBoundaryObservation::confirmed);
    expire_claim(fixture->conn, world, first.task.id);
    auto recovered = store->recover_claim(first_intent.claim,
                                          UnixMillis{db_now(fixture->conn)});
    REQUIRE(recovered);
    auto first_state = snapshot(fixture->conn, world, first.task.id);
    REQUIRE(first_state.state == "ready");
    REQUIRE(first_state.generation == first.generation.value + 1);
    REQUIRE(attempt_snapshot(fixture->conn, world, first.task.id, 1).external_request_state ==
            "intent");

    const auto second = claim_one(*store, world, first.task.id,
                                  db_now(fixture->conn));
    auto second_intent = dispatch_intent(world, second);
    second_intent.effect_key = "effect-key-recover";
    REQUIRE(store->begin_dispatch(second_intent).observation ==
            TaskBoundaryObservation::confirmed);
    REQUIRE(store->confirm_dispatch_sent(second_intent).observation ==
            TaskBoundaryObservation::confirmed);
    expire_claim(fixture->conn, world, second.task.id);
    auto unknown = store->recover_claim(second_intent.claim,
                                        UnixMillis{db_now(fixture->conn)});
    REQUIRE(unknown);
    auto second_state = snapshot(fixture->conn, world, second.task.id);
    REQUIRE(second_state.state == "unknown");
    REQUIRE(attempt_snapshot(fixture->conn, world, second.task.id, 2).external_request_state ==
            "unknown");
}

TEST_CASE("PostgreSQL recovery scan fences old owners and discovers their durable claims",
          "[integration][cell_pg][task_runner][task_recover]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto world = seed_world(*fixture);
    auto store = open_store(fixture->dsn);
    const auto claim = claim_one(*store, world, world.task, world.now.value);
    const auto old_ref = claim_ref(world, claim);
    auto live = store->scan_expired_claims(world.partition, world.epoch, 1);
    REQUIRE(live);
    REQUIRE(live->claims.empty()); // DB lease, independent of any caller time
    expire_claim(fixture->conn, world, world.task);

    Args owner;
    owner.integer(world.partition.value);
    owner.integer(world.epoch.value + 1);
    sql(fixture->conn,
        "UPDATE oly_cell.partitions SET owner_epoch = $2 WHERE partition_id = $1", owner);
    auto stale_scan = store->scan_expired_claims(world.partition, world.epoch, 1);
    REQUIRE_FALSE(stale_scan);
    REQUIRE(stale_scan.error().code == "cell.stale_owner");
    auto stale_recovery = store->recover_claim(old_ref, world.now);
    REQUIRE_FALSE(stale_recovery);
    REQUIRE(stale_recovery.error().code == "cell.stale_owner");
    REQUIRE(snapshot(fixture->conn, world, world.task).generation == claim.generation.value);

    const OwnerEpoch new_epoch{world.epoch.value + 1};
    auto discovered = store->scan_expired_claims(world.partition, new_epoch, 1);
    REQUIRE(discovered);
    REQUIRE(discovered->claims.size() == 1);
    auto current = discovered->claims.front();
    REQUIRE(current.task == world.task);
    REQUIRE(current.stream == world.stream);
    REQUIRE(current.epoch == new_epoch);
    REQUIRE(current.generation == old_ref.generation);
    REQUIRE(current.attempt == old_ref.attempt);
    auto wrong_attempt = current;
    ++wrong_attempt.attempt.value;
    auto stale_attempt = store->recover_claim(wrong_attempt, world.now);
    REQUIRE_FALSE(stale_attempt);
    REQUIRE(stale_attempt.error().code == "cell.stale_attempt");
    REQUIRE(store->recover_claim(current, UnixMillis{0})); // DB expiry, no fabricated future time
    REQUIRE(snapshot(fixture->conn, world, world.task).state == "ready");
    REQUIRE(snapshot(fixture->conn, world, world.task).generation == claim.generation.value + 1);
    REQUIRE(store->scan_expired_claims(world.partition, new_epoch, 0).error().code ==
            "cell.invalid_recovery_limit");
    REQUIRE(store->scan_expired_claims(world.partition, new_epoch, 65).error().code ==
            "cell.invalid_recovery_limit");
    REQUIRE(store->scan_expired_claims(world.partition, new_epoch, 1,
                TaskRecoveryCursor{UnixMillis{-1}, world.stream.tenant, world.task})
                .error().code == "cell.invalid_recovery_cursor");
}

TEST_CASE("PostgreSQL restarted runner discovers expired claims without redispatching sent effects",
          "[integration][cell_pg][task_runner][task_recover]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto world = seed_world(*fixture);
    auto store = open_store(fixture->dsn);
    const auto claim = claim_one(*store, world, world.task, world.now.value);
    const auto intent = dispatch_intent(world, claim);
    SECTION("unrecorded claim returns to ready") {}
    SECTION("intent-only boundary returns to ready") {
        REQUIRE(store->begin_dispatch(intent).observation == TaskBoundaryObservation::confirmed);
    }
    SECTION("sent boundary becomes unknown without another outbound request") {
        REQUIRE(store->begin_dispatch(intent).observation == TaskBoundaryObservation::confirmed);
        REQUIRE(store->confirm_dispatch_sent(intent).observation == TaskBoundaryObservation::confirmed);
    }
    const auto before = snapshot(fixture->conn, world, world.task);
    const auto attempt = attempt_state(fixture->conn, world, world.task, claim.task.attempt.value);
    const bool sent = attempt && attempt_snapshot(fixture->conn, world, world.task,
        claim.task.attempt.value).external_request_state == "sent";
    expire_claim(fixture->conn, world, world.task);
    store.reset(); // all process-local discovery state is gone
    store = open_store(fixture->dsn);
    FakeExecutor executor;
    // Recover even when the executor has no capacity and no new claims may be taken.
    executor.capacity = false;
    auto options = runner_options(world);
    options.max_recoveries_per_pump = 1;
    auto runner = cell_svc::TaskRunner::open(options, *store, executor);
    REQUIRE(runner);
    REQUIRE(runner->pending_recoveries() == 0);
    const auto stats = runner->pump(UnixMillis{0});
    REQUIRE(stats.recovered == 1);
    REQUIRE(stats.claimed == 0);
    REQUIRE(stats.started == 0);
    REQUIRE(executor.started.empty());
    const auto after = snapshot(fixture->conn, world, world.task);
    REQUIRE(after.state == (sent ? "unknown" : "ready"));
    REQUIRE(after.generation == before.generation + (sent ? 0 : 1));
    if (attempt) {
        REQUIRE(attempt_snapshot(fixture->conn, world, world.task, claim.task.attempt.value)
                    .external_request_state == (sent ? "unknown" : "intent"));
    }
    const auto again = runner->pump(UnixMillis{0});
    REQUIRE(again.recovered == 0);
    REQUIRE(executor.started.empty());
}

TEST_CASE("PostgreSQL expiry scan keyset reaches other streams with tied leases",
          "[integration][cell_pg][task_runner][task_recover]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    auto world = seed_world(*fixture);
    StreamKey other{world.stream.tenant, {}};
    for (std::uint32_t i = 0; i < 1048576; ++i) {
        other.stream = fixture->next_id<StreamId>();
        if (partition_for(other) == world.partition) break;
    }
    REQUIRE(other != world.stream);
    REQUIRE(partition_for(other) == world.partition);
    const auto other_task = fixture->next_id<TaskId>();
    Args clone;
    clone.id(world.stream.tenant);
    clone.id(world.stream.stream);
    clone.id(other.stream);
    clone.id(other_task);
    clone.id(world.task);
    SeedTransaction transaction(fixture->conn);
    sql(fixture->conn,
        "INSERT INTO oly_cell.stream_heads "
        "(tenant_id, stream_id, partition_id, head_seq, state_revision, policy_revision, "
        "acl_revision, lifecycle, state_schema, current_state) "
        "SELECT tenant_id, $3, partition_id, head_seq, state_revision, policy_revision, "
        "acl_revision, lifecycle, state_schema, current_state FROM oly_cell.stream_heads "
        "WHERE tenant_id = $1 AND stream_id = $2 AND $4::bytea IS NOT NULL AND $5::bytea IS NOT NULL",
        clone);
    sql(fixture->conn,
        "INSERT INTO oly_cell.receipts "
        "(tenant_id, principal_id, stream_id, action, command_id, partition_id, "
        "identity_version, issuer_generation, issued_at_ms, admission_until_ms, "
        "identity_authentication, digest_version, request_digest, state, accepted_at_ms, "
        "execution_deadline_ms, result_code, required_permissions) "
        "SELECT tenant_id, principal_id, $3, action, command_id, partition_id, "
        "identity_version, issuer_generation, issued_at_ms, admission_until_ms, "
        "identity_authentication, digest_version, request_digest, state, accepted_at_ms, "
        "execution_deadline_ms, result_code, required_permissions FROM oly_cell.receipts "
        "WHERE tenant_id = $1 AND stream_id = $2 AND $4::bytea IS NOT NULL AND $5::bytea IS NOT NULL",
        clone);
    sql(fixture->conn,
        "INSERT INTO oly_cell.inbox "
        "(tenant_id, principal_id, stream_id, action, command_id, state, ready_at_ms, "
        "input_schema, canonical_input, generation, claim_until_ms) "
        "SELECT tenant_id, principal_id, $3, action, command_id, state, ready_at_ms, "
        "input_schema, canonical_input, generation, claim_until_ms FROM oly_cell.inbox "
        "WHERE tenant_id = $1 AND stream_id = $2 AND $4::bytea IS NOT NULL AND $5::bytea IS NOT NULL",
        clone);
    sql(fixture->conn,
        "INSERT INTO oly_cell.tasks "
        "(tenant_id, task_id, stream_id, partition_id, origin_principal_id, origin_action, "
        "origin_command_id, state, generation, attempt, ready_at_ms, execution_deadline_ms, "
        "claim_until_ms, ticket_id, input_schema, input, result) "
        "SELECT tenant_id, $4, $3, partition_id, origin_principal_id, origin_action, "
        "origin_command_id, state, generation, attempt, ready_at_ms, execution_deadline_ms, "
        "claim_until_ms, ticket_id, input_schema, input, result FROM oly_cell.tasks "
        "WHERE tenant_id = $1 AND stream_id = $2 AND task_id = $5", clone);
    transaction.commit();
    auto store = open_store(fixture->dsn);
    auto claims = store->claim_due(world.partition, world.epoch, world.now,
                                   UnixMillis{world.now.value + 60000}, 2);
    REQUIRE(claims);
    REQUIRE(claims->size() == 2);
    Args partition;
    partition.integer(world.partition.value);
    sql(fixture->conn,
        "UPDATE oly_cell.tasks SET claim_until_ms = 1 WHERE partition_id = $1 "
        "AND state = 'claimed'", partition);
    auto first = store->scan_expired_claims(world.partition, world.epoch, 1);
    REQUIRE(first);
    REQUIRE(first->claims.size() == 1);
    REQUIRE(first->next.has_value());
    auto second = store->scan_expired_claims(world.partition, world.epoch, 1, first->next);
    REQUIRE(second);
    REQUIRE(second->claims.size() == 1);
    REQUIRE(second->next.has_value());
    REQUIRE(second->claims.front().stream != first->claims.front().stream);
    REQUIRE(second->claims.front().task != first->claims.front().task);
    // Leaving the first row unrecovered cannot monopolize the second page.
    auto end = store->scan_expired_claims(world.partition, world.epoch, 1, second->next);
    REQUIRE(end);
    REQUIRE(end->claims.empty());
    REQUIRE_FALSE(end->next);
    auto wrong_stream = first->claims.front();
    wrong_stream.stream = second->claims.front().stream;
    auto mismatch = store->recover_claim(wrong_stream, world.now);
    REQUIRE_FALSE(mismatch);
    REQUIRE(mismatch.error().code == "cell.task_scope_mismatch");
    REQUIRE(store->recover_claim(second->claims.front(), world.now));
}

TEST_CASE("TaskRunner completes a delivered result and fences late generations",
          "[integration][cell_pg][task_runner]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_task_runner_migration(fixture->conn);
    auto world = seed_world(*fixture);
    auto store = open_store(fixture->dsn);
    FakeExecutor executor;
    auto runner = cell_svc::TaskRunner::open(runner_options(world), *store, executor);
    REQUIRE(runner.has_value());

    auto stats = runner->pump(world.now);
    REQUIRE(stats.claimed == 1);
    REQUIRE(stats.started == 1);
    REQUIRE(stats.errors == 0);
    REQUIRE(executor.started.size() == 1);
    const auto& claim = executor.started.front();
    REQUIRE(snapshot(fixture->conn, world, claim.task.id).state == "dispatching");
    REQUIRE(attempt_snapshot(fixture->conn, world, claim.task.id, 1).external_request_state ==
            "sent");

    executor.completions.push_back(
        cell_svc::TaskCompletion{cell_svc::TaskCompletion::Kind::delivered, claim.task.id,
                                 claim.task.stream, claim.generation,
                                 result_batch(*fixture, world, CommandState::committed, "ok",
                                              true),
                                 {}});
    stats = runner->pump(UnixMillis{world.now.value + 1});
    REQUIRE(stats.completed == 1);
    REQUIRE(stats.late_fenced == 0);
    auto state = snapshot(fixture->conn, world, claim.task.id);
    REQUIRE(state.state == "terminal");
    REQUIRE(attempt_state(fixture->conn, world, claim.task.id, 1) ==
            std::optional<std::string>{"terminal"});

    // A completion for a task that is no longer in flight (or for an older generation) is
    // rejected before it can touch the store.
    executor.completions.push_back(
        cell_svc::TaskCompletion{cell_svc::TaskCompletion::Kind::delivered, claim.task.id,
                                 claim.task.stream, Generation{claim.generation.value - 1},
                                 result_batch(*fixture, world, CommandState::committed, "late",
                                              true),
                                 {}});
    stats = runner->pump(UnixMillis{world.now.value + 2});
    REQUIRE(stats.late_fenced == 1);
    REQUIRE(stats.completed == 0);
}

TEST_CASE("TaskRunner classifies retryable, rejected and unknown without redispatch",
          "[integration][cell_pg][task_runner]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_task_runner_migration(fixture->conn);

    SECTION("safe retry before boundary") {
        auto world = seed_world(*fixture);
        auto store = open_store(fixture->dsn);
        FakeExecutor executor;
        executor.mode = FakeExecutor::Mode::retryable;
        auto runner = cell_svc::TaskRunner::open(runner_options(world), *store, executor);
        REQUIRE(runner.has_value());
        auto stats = runner->pump(world.now);
        REQUIRE(stats.claimed == 1);
        REQUIRE(stats.retried == 1);
        REQUIRE(stats.started == 0);
        auto state = snapshot(fixture->conn, world, world.task);
        REQUIRE(state.state == "ready");
        REQUIRE(state.generation == 3);
        REQUIRE(!attempt_state(fixture->conn, world, world.task, 1).has_value());
    }

    SECTION("explicit rejection via install_result") {
        auto world = seed_world(*fixture);
        auto store = open_store(fixture->dsn);
        FakeExecutor executor;
        executor.mode = FakeExecutor::Mode::rejected;
        executor.rejection_batch =
            result_batch(*fixture, world, CommandState::denied, "explicit-rejected", false);
        auto runner = cell_svc::TaskRunner::open(runner_options(world), *store, executor);
        REQUIRE(runner.has_value());
        auto stats = runner->pump(world.now);
        REQUIRE(stats.claimed == 1);
        REQUIRE(stats.rejected == 1);
        REQUIRE(snapshot(fixture->conn, world, world.task).state == "terminal");
        REQUIRE(!attempt_state(fixture->conn, world, world.task, 1).has_value());
    }

    SECTION("unknown completion never redispatches") {
        auto world = seed_world(*fixture);
        auto store = open_store(fixture->dsn);
        FakeExecutor executor;
        auto runner = cell_svc::TaskRunner::open(runner_options(world), *store, executor);
        REQUIRE(runner.has_value());
        auto stats = runner->pump(world.now);
        REQUIRE(stats.started == 1);
        const auto claim = executor.started.front();
        cell_svc::TaskCompletion completion;
        completion.kind = cell_svc::TaskCompletion::Kind::unknown;
        completion.task = claim.task.id;
        completion.stream = claim.task.stream;
        completion.generation = claim.generation;
        completion.reason = err("fake.unknown", "external outcome unknown");
        executor.completions.push_back(std::move(completion));
        stats = runner->pump(UnixMillis{world.now.value + 1});
        REQUIRE(stats.unknown == 1);
        REQUIRE(runner->in_flight() == 0);
        REQUIRE(snapshot(fixture->conn, world, claim.task.id).state == "unknown");
        REQUIRE(attempt_snapshot(fixture->conn, world, claim.task.id, 1).external_request_state ==
                "unknown");
        auto claims = store->claim_due(world.partition, world.epoch,
                                       UnixMillis{world.now.value + 2},
                                       UnixMillis{world.now.value + 60002}, 64);
        REQUIRE(claims);
        REQUIRE(find_claim(*claims, claim.task.id) == nullptr);
    }
}

TEST_CASE("TaskRunner cancellation converges to unknown without blocking",
          "[integration][cell_pg][task_runner]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_task_runner_migration(fixture->conn);
    auto world = seed_world(*fixture);
    auto store = open_store(fixture->dsn);
    FakeExecutor executor;
    auto runner = cell_svc::TaskRunner::open(runner_options(world), *store, executor);
    REQUIRE(runner.has_value());

    auto stats = runner->pump(world.now);
    REQUIRE(stats.started == 1);
    const auto claim = executor.started.front();
    REQUIRE(runner->request_cancel(claim.task.stream, claim.task.id, claim.generation,
                                   world.now));
    REQUIRE(executor.cancelled.size() == 1);
    REQUIRE(executor.cancelled.front() == claim.task.id);
    REQUIRE(executor.cancelled_streams.size() == 1);
    REQUIRE(executor.cancelled_streams.front() == claim.task.stream);

    // No completion is produced. The next pump after the grace deadline must persist
    // unknown and free the in-flight slot instead of waiting for the executor.
    stats = runner->pump(UnixMillis{world.now.value + 101});
    REQUIRE(stats.cancel_expired == 1);
    REQUIRE(stats.unknown >= 1);
    REQUIRE(runner->in_flight() == 0);
    REQUIRE(snapshot(fixture->conn, world, claim.task.id).state == "unknown");
    REQUIRE(attempt_snapshot(fixture->conn, world, claim.task.id, 1).external_request_state ==
            "unknown");
}

TEST_CASE("TaskRunner bounds claim_due by configured batch and in-flight limits",
          "[integration][cell_pg][task_runner]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_task_runner_migration(fixture->conn);
    auto world = seed_world(*fixture);
    auto store = open_store(fixture->dsn);
    FakeExecutor executor;
    cell_svc::TaskRunnerOptions options = runner_options(world);
    options.max_claims_per_pump = 1;
    options.max_in_flight = 1;
    auto runner = cell_svc::TaskRunner::open(options, *store, executor);
    REQUIRE(runner.has_value());
    auto stats = runner->pump(world.now);
    REQUIRE(stats.claimed == 1);
    REQUIRE(stats.started == 1);
    REQUIRE(runner->in_flight() == 1);
    stats = runner->pump(UnixMillis{world.now.value + 1});
    REQUIRE(stats.claimed == 0);
    REQUIRE(runner->in_flight() == 1);
}
