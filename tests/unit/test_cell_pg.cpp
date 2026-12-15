// OLY · cell_pg integration tests. Real PostgreSQL only: without OLY_PG_DSN every
// integration case SKIPs explicitly. The schema is applied to a fresh database by the
// caller/CI; this fixture applies schema/0001 itself only when the schema is absent.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS // getenv is intentional for test-environment discovery.
#endif

#include <oly/cell_pg/postgres_store.hpp>
#include <oly/core/ulid.hpp>

#include <catch2/catch_test_macros.hpp>

#include <libpq-fe.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::cell;

namespace {

constexpr std::uint64_t write_permission = 1ull << 1;

class PgResult {
public:
    explicit PgResult(PGresult* result = nullptr) noexcept : result_(result) {}
    PgResult(PgResult&& other) noexcept : result_(other.result_) { other.result_ = nullptr; }
    PgResult& operator=(PgResult&& other) noexcept {
        if (this != &other) {
            if (result_) PQclear(result_);
            result_ = other.result_;
            other.result_ = nullptr;
        }
        return *this;
    }
    PgResult(const PgResult&) = delete;
    PgResult& operator=(const PgResult&) = delete;
    ~PgResult() {
        if (result_) PQclear(result_);
    }
    PGresult* get() const noexcept { return result_; }
    operator PGresult*() const noexcept { return result_; }

private:
    PGresult* result_{};
};

struct Args {
    void add(std::string value) {
        owned_.push_back(std::move(value));
        values_.push_back(owned_.back().c_str());
    }
    void add_i64(std::int64_t value) { add(std::to_string(value)); }
    void add_i32(std::int32_t value) { add(std::to_string(value)); }
    void add_null() { values_.push_back(nullptr); }
    void add_bytea(const std::byte* data, std::size_t size) {
        static constexpr char digits[] = "0123456789abcdef";
        std::string text;
        text.reserve(2 + size * 2);
        text += "\\x";
        for (std::size_t i = 0; i < size; ++i) {
            const auto value = std::to_integer<std::uint8_t>(data[i]);
            text.push_back(digits[value >> 4]);
            text.push_back(digits[value & 0x0f]);
        }
        add(std::move(text));
    }
    template <typename Id>
    void add_id(const Id& id) {
        add_bytea(id.bytes().data(), id.bytes().size());
    }
    void add_content(const ContentId& content) {
        add_bytea(content.bytes.data(), content.bytes.size());
    }
    void add_bytes(const std::vector<std::byte>& bytes) {
        add_bytea(bytes.data(), bytes.size());
    }
    int size() const { return static_cast<int>(values_.size()); }
    const char* const* data() const { return values_.data(); }

private:
    std::deque<std::string> owned_;
    std::vector<const char*> values_;
};

PgResult run_sql(PGconn* conn, const char* sql) {
    PGresult* raw = PQexec(conn, sql);
    if (!raw) FAIL("PQexec returned no result: " << PQerrorMessage(conn));
    PgResult result(raw);
    const auto status = PQresultStatus(raw);
    if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK) {
        FAIL("SQL failed: " << PQresultErrorMessage(raw) << " | sql=" << sql);
    }
    return result;
}

PgResult run_params(PGconn* conn, const char* sql, const Args& args) {
    PGresult* raw = PQexecParams(conn, sql, args.size(), nullptr, args.data(), nullptr, nullptr, 0);
    if (!raw) FAIL("PQexecParams returned no result: " << PQerrorMessage(conn));
    PgResult result(raw);
    const auto status = PQresultStatus(raw);
    if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK) {
        FAIL("SQL failed: " << PQresultErrorMessage(raw) << " | sql=" << sql);
    }
    return result;
}

std::string text_at(const PGresult* result, int row, int column) {
    return std::string(PQgetvalue(result, row, column),
                       static_cast<std::size_t>(PQgetlength(result, row, column)));
}

std::int64_t i64_at(const PGresult* result, int row, int column) {
    REQUIRE(!PQgetisnull(result, row, column));
    const std::string text = text_at(result, row, column);
    std::int64_t value = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto parsed = std::from_chars(begin, end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end) FAIL("invalid bigint result: " << text);
    return value;
}

std::string hex_of(const std::vector<std::byte>& bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        const auto value = std::to_integer<std::uint8_t>(byte);
        text.push_back(digits[value >> 4]);
        text.push_back(digits[value & 0x0f]);
    }
    return text;
}

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.resize(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) bytes[i] = static_cast<std::byte>(text[i]);
    return bytes;
}

std::int64_t db_now(PGconn* conn) {
    auto result = run_sql(conn, "SELECT oly_cell.wall_ms()");
    REQUIRE(PQntuples(result) == 1);
    return i64_at(result, 0, 0);
}

void require_evidence(const CommitEvidence& evidence) {
    REQUIRE(evidence.level == Durability::local_flush);
    REQUIRE(evidence.level != Durability::approved_replica_flush);
    REQUIRE(!evidence.database_instance.empty());
    const bool known_identifier =
        evidence.database_instance.rfind("degraded/", 0) == 0 ||
        evidence.database_instance.rfind("cluster_name/", 0) == 0 ||
        evidence.database_instance.rfind("system_identifier/", 0) == 0;
    REQUIRE(known_identifier);
    REQUIRE(!evidence.commit_position.empty());
}

void apply_schema_if_absent(PGconn* conn) {
    bool candidate_ok = false;
    {
        PGresult* raw =
            PQexec(conn, "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 1");
        if (raw && PQresultStatus(raw) == PGRES_TUPLES_OK && PQntuples(raw) == 1) {
            REQUIRE(text_at(raw, 0, 0) == cell_schema_candidate);
            candidate_ok = true;
        }
        if (raw) PQclear(raw);
    }
    if (candidate_ok) return;

    auto schema = run_sql(conn,
        "SELECT 1 FROM pg_namespace WHERE nspname = 'oly_cell'");
    if (PQntuples(schema) != 0) {
        FAIL("oly_cell schema exists without schema_migrations row 1; refusing to guess");
    }

    const char* env_path = std::getenv("OLY_PG_SCHEMA_FILE");
    const std::string path = env_path && *env_path ? env_path : "schema/0001_cell_kernel_v1.sql";
    std::ifstream file(path, std::ios::binary);
    if (!file) FAIL("schema file not found: " << path);
    const std::string sql{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    if (sql.empty()) FAIL("schema file is empty: " << path);

    run_sql(conn, sql.c_str());
    auto version = run_sql(conn, "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 1");
    REQUIRE(PQntuples(version) == 1);
    REQUIRE(text_at(version, 0, 0) == cell_schema_candidate);
}

struct Fixture {
    static std::unique_ptr<Fixture> open() {
        const char* dsn = std::getenv("OLY_PG_DSN");
        if (!dsn || !*dsn) return nullptr;
        auto fixture = std::make_unique<Fixture>();
        fixture->dsn = dsn;
        fixture->conn = PQconnectdb(fixture->dsn.c_str());
        if (!fixture->conn || PQstatus(fixture->conn) != CONNECTION_OK) {
            const std::string error =
                fixture->conn ? PQerrorMessage(fixture->conn) : "PQconnectdb returned null";
            if (fixture->conn) PQfinish(fixture->conn);
            fixture->conn = nullptr;
            FAIL("PostgreSQL connect failed: " << error);
        }
        apply_schema_if_absent(fixture->conn);

        PostgresStoreOptions options;
        options.connection_string = fixture->dsn;
        options.connect_timeout_seconds = 10;
        options.statement_timeout_ms = 30000;
        options.lock_timeout_ms = 5000;
        options.verify_schema = true;
        auto store = PostgresCellStore::open(options);
        if (!store) {
            FAIL("PostgresCellStore::open failed: " << store.error().code << " / "
                                                     << store.error().message);
        }
        fixture->store = std::move(*store);
        fixture->ids = std::make_unique<UlidFactory>();
        return fixture;
    }

    ~Fixture() {
        store.reset();
        if (conn) PQfinish(conn);
    }

    template <typename Id>
    Id next_id() {
        return Id::from_bytes(ids->next().bytes());
    }

    PGconn* conn{};
    std::string dsn;
    std::unique_ptr<PostgresCellStore> store;
    std::unique_ptr<UlidFactory> ids;
};

struct World {
    StreamKey stream;
    PartitionId partition;
    OwnerEpoch epoch;
    StreamVersion version{Sequence{0}, Revision{0}, Revision{0}, Revision{1}};
    PrincipalId writer;
    PrincipalId reader;
    PrincipalId revoked;
    std::int64_t now_ms{};
    std::array<std::byte, 32> secret{};
};

IdentitySigningKey signer_for(const World& world) {
    IdentitySigningKey signer;
    signer.generation = Generation{1};
    signer.secret = world.secret;
    signer.issue_from = UnixMillis{world.now_ms - 3600000};
    signer.issue_until = UnixMillis{world.now_ms + 3600000};
    signer.max_window_ms = 7200000;
    return signer;
}

World seed_world(Fixture& fixture, std::optional<StreamKey> stream = std::nullopt) {
    World world;
    world.writer = fixture.next_id<PrincipalId>();
    world.reader = fixture.next_id<PrincipalId>();
    world.revoked = fixture.next_id<PrincipalId>();
    world.now_ms = db_now(fixture.conn);
    world.secret.fill(std::byte{0x5a});

    const auto insert_partition = [&] {
        Args partition_insert;
        partition_insert.add_i32(static_cast<std::int32_t>(world.partition.value));
        partition_insert.add_id(fixture.next_id<CellId>());
        partition_insert.add_i64(world.epoch.value);
        run_params(fixture.conn,
                   "INSERT INTO oly_cell.partitions "
                   "(partition_id, mapping_version, hash_algorithm, partition_count, cell_id, "
                   "owner_epoch, phase) VALUES ($1, 1, 'fnv1a64-tenant-stream-v1', 65536, $2, $3, "
                   "'active')",
                   partition_insert);
    };
    if (stream) {
        world.stream = *stream;
        world.partition = partition_for(world.stream);
        Args partition_query;
        partition_query.add_i32(static_cast<std::int32_t>(world.partition.value));
        auto existing = run_params(
            fixture.conn,
            "SELECT owner_epoch, phase::text FROM oly_cell.partitions WHERE partition_id = $1",
            partition_query);
        if (PQntuples(existing) == 1) {
            world.epoch = OwnerEpoch{i64_at(existing, 0, 0)};
            REQUIRE(text_at(existing, 0, 1) == "active");
        } else {
            world.epoch = OwnerEpoch{1};
            insert_partition();
        }
    } else {
        // Historical fixtures leave sealed/retired partitions in the shared test
        // database. Allocate only a partition not owned by any earlier test.
        bool allocated = false;
        for (unsigned attempt = 0; attempt < 128 && !allocated; ++attempt) {
            const StreamKey candidate{fixture.next_id<TenantId>(), fixture.next_id<StreamId>()};
            const auto partition = partition_for(candidate);
            Args partition_query;
            partition_query.add_i32(static_cast<std::int32_t>(partition.value));
            auto existing = run_params(
                fixture.conn,
                "SELECT 1 FROM oly_cell.partitions WHERE partition_id = $1", partition_query);
            if (PQntuples(existing) == 0) {
                world.stream = candidate;
                world.partition = partition;
                world.epoch = OwnerEpoch{1};
                allocated = true;
            }
        }
        REQUIRE(allocated);
        insert_partition();
    }

    run_sql(fixture.conn, "BEGIN");
    Args stream_insert;
    stream_insert.add_id(world.stream.tenant);
    stream_insert.add_id(world.stream.stream);
    stream_insert.add_i32(static_cast<std::int32_t>(world.partition.value));
    run_params(fixture.conn,
               "INSERT INTO oly_cell.stream_heads "
               "(tenant_id, stream_id, partition_id, head_seq, state_revision, policy_revision, "
               "acl_revision, lifecycle, state_schema, current_state) "
               "VALUES ($1, $2, $3, 0, 0, 0, 1, 'active', 1, ''::bytea)",
               stream_insert);

    const auto add_acl = [&](const PrincipalId& principal, std::int64_t permissions) {
        Args acl;
        acl.add_id(world.stream.tenant);
        acl.add_id(world.stream.stream);
        acl.add_id(principal);
        acl.add_i64(permissions);
        run_params(fixture.conn,
                   "INSERT INTO oly_cell.acl "
                   "(tenant_id, stream_id, principal_id, permissions, revision) "
                   "VALUES ($1, $2, $3, $4, 1)",
                   acl);
    };
    add_acl(world.writer, 255);
    add_acl(world.reader, 1);
    add_acl(world.revoked, 0);

    Args quota;
    quota.add_id(world.stream.tenant);
    quota.add_i32(static_cast<std::int32_t>(world.partition.value));
    quota.add_id(world.writer);
    run_params(fixture.conn,
               "INSERT INTO oly_cell.quota_accounts "
               "(tenant_id, partition_id, principal_id, unit, limit_amount, used_amount, "
               "reserved_amount) VALUES ($1, $2, $3, 'credit', 1000, 0, 0)",
               quota);

    Args issuer;
    issuer.add_id(world.stream.tenant);
    issuer.add_i64(world.now_ms - 3600000);
    issuer.add_i64(world.now_ms + 3600000);
    run_params(fixture.conn,
               "INSERT INTO oly_cell.identity_issuers "
               "(tenant_id, generation, key_reference, issue_from_ms, issue_until_ms, "
               "max_window_ms, issuance_enabled) "
               "VALUES ($1, 1, 'test-key', $2, $3, 7200000, true) "
               "ON CONFLICT (tenant_id, generation) DO NOTHING",
               issuer);
    run_sql(fixture.conn, "COMMIT");
    return world;
}

struct Command {
    CommandIdentity identity;
    RequestDigest digest;
    std::vector<std::byte> input;
};

// Keeps key generation explicit so digest-conflict tests can reuse the exact same command
// identity while changing only the canonical request.
Command make_command_with_key(const World& world, CommandKey key, std::int64_t issued_at,
                              std::int64_t admission_until, std::string_view text) {
    Command command;
    auto identity = issue_identity(key, UnixMillis{issued_at}, UnixMillis{admission_until},
                                   signer_for(world));
    REQUIRE(identity);
    command.identity = identity.value();
    CanonicalRequest request{1, {{"text", bytes_of(text)}}};
    auto digest = digest_request(key, request);
    REQUIRE(digest);
    command.digest = digest.value();
    command.input = bytes_of(text);
    return command;
}

Command new_command(Fixture& fixture, const World& world, std::int64_t issued_at,
                    std::int64_t admission_until, std::string_view text) {
    const CommandKey key{world.stream, world.writer, "message.send", fixture.next_id<CommandId>()};
    return make_command_with_key(world, key, issued_at, admission_until, text);
}

AdmissionRequest admission_for(const World& world, const Command& command,
                               const StreamVersion& expected, std::int64_t now) {
    AdmissionRequest request;
    request.identity = command.identity;
    request.digest = command.digest;
    request.guard = {world.partition, world.epoch, expected, write_permission};
    request.now = UnixMillis{now};
    request.execution_deadline = UnixMillis{now + 30000};
    request.canonical_input = command.input;
    return request;
}

struct BatchOptions {
    bool full{};
    std::size_t facts{1};
    std::string_view state{};
    std::optional<ChargeReservation> reservation;
    std::optional<ChargeSettlement> settlement;
    bool acl_change{};
};

CommitBatch make_batch(Fixture& fixture, const World& world, const Command& command,
                       const StreamVersion& expected, std::int64_t now, const BatchOptions& options) {
    CommitBatch batch;
    batch.identity = command.identity;
    batch.digest = command.digest;
    batch.guard = {world.partition, world.epoch, expected, write_permission};
    batch.now = UnixMillis{now};
    batch.terminal_state = CommandState::committed;
    batch.result_code = "ok";
    batch.result = bytes_of("result-payload");
    batch.retain_until = UnixMillis{now + 86400000};
    batch.lifecycle = Lifecycle::active;
    batch.current_state = bytes_of(options.state);

    for (std::size_t i = 0; i < options.facts; ++i) {
        FactDraft fact;
        fact.event = fixture.next_id<EventId>();
        fact.schema_version = 1;
        fact.kind = "message.sent";
        fact.payload = bytes_of("payload-" + std::to_string(i));
        batch.facts.push_back(std::move(fact));
    }

    if (options.acl_change) {
        batch.acl.push_back({world.reader, 3});
    }
    if (options.reservation) batch.reservations.push_back(*options.reservation);
    if (options.settlement) batch.settlements.push_back(*options.settlement);

    if (options.full) {
        const TicketId ticket = options.reservation ? options.reservation->ticket
                                                     : fixture.next_id<TicketId>();
        TaskRecord task;
        task.id = fixture.next_id<TaskId>();
        task.stream = world.stream;
        task.origin = command.identity.key.command;
        task.state = TaskState::ready;
        task.generation = Generation{1};
        task.attempt = Attempt{0};
        task.ready_at = UnixMillis{now};
        task.execution_deadline = UnixMillis{now + 60000};
        task.ticket = ticket;
        task.input = bytes_of("task-input");
        batch.tasks.push_back(task);

        OutboxRecord outbox;
        outbox.id = fixture.next_id<OutboxId>();
        outbox.stream = world.stream;
        outbox.origin = command.identity.key.command;
        outbox.state = OutboxState::pending;
        outbox.task = task.id;
        outbox.generation = Generation{1};
        outbox.effect_key = "effect'--; DROP TABLE oly_cell.acl; --";
        outbox.payload = bytes_of("outbox-payload");
        batch.outbox.push_back(outbox);
    }
    return batch;
}

std::int64_t head_field(PGconn* conn, const World& world, const char* column) {
    Args args;
    args.add_id(world.stream.tenant);
    args.add_id(world.stream.stream);
    const std::string sql =
        "SELECT " + std::string(column) +
        " FROM oly_cell.stream_heads WHERE tenant_id = $1 AND stream_id = $2";
    auto result = run_params(conn, sql.c_str(), args);
    REQUIRE(PQntuples(result) == 1);
    return i64_at(result, 0, 0);
}

std::string receipt_state(PGconn* conn, const Command& command) {
    Args args;
    args.add_id(command.identity.key.resource.tenant);
    args.add_id(command.identity.key.principal);
    args.add_id(command.identity.key.resource.stream);
    args.add(command.identity.key.action);
    args.add_id(command.identity.key.command);
    auto result = run_params(conn,
        "SELECT state::text FROM oly_cell.receipts WHERE tenant_id = $1 AND principal_id = $2 "
        "AND stream_id = $3 AND action = $4 AND command_id = $5",
        args);
    REQUIRE(PQntuples(result) == 1);
    return text_at(result, 0, 0);
}

void set_writer_acl(Fixture& fixture, const World& world, std::int64_t permissions,
                    std::int64_t revision) {
    run_sql(fixture.conn, "BEGIN");
    Args head;
    head.add_id(world.stream.tenant);
    head.add_id(world.stream.stream);
    head.add_i64(revision);
    run_params(fixture.conn,
               "UPDATE oly_cell.stream_heads SET acl_revision = $3 "
               "WHERE tenant_id = $1 AND stream_id = $2",
               head);
    Args acl;
    acl.add_id(world.stream.tenant);
    acl.add_id(world.stream.stream);
    acl.add_id(world.writer);
    acl.add_i64(permissions);
    acl.add_i64(revision);
    run_params(fixture.conn,
               "UPDATE oly_cell.acl SET permissions = $4, revision = $5 "
               "WHERE tenant_id = $1 AND stream_id = $2 AND principal_id = $3",
               acl);
    run_sql(fixture.conn, "COMMIT");
}

void set_lifecycle(Fixture& fixture, const World& world, const char* lifecycle,
                   std::int64_t policy_revision) {
    Args args;
    args.add_id(world.stream.tenant);
    args.add_id(world.stream.stream);
    args.add(lifecycle);
    args.add_i64(policy_revision);
    run_params(fixture.conn,
               "UPDATE oly_cell.stream_heads SET lifecycle = $3::oly_cell.lifecycle, "
               "policy_revision = $4, state_revision = state_revision + 1 "
               "WHERE tenant_id = $1 AND stream_id = $2",
               args);
}

struct TaskSeed {
    Command command;
    TaskId task;
    TicketId ticket;
    StreamVersion version;
};

// Creates one durable task (plus its outbox and charge reservation) through the ordinary
// admit/commit path so the claim tests start from a real ready row.
TaskSeed seed_task(Fixture& fixture, const World& world, std::string_view text) {
    auto command = new_command(fixture, world, world.now_ms, world.now_ms + 60000, text);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(
        fixture.store->admit(admission_for(world, command, world.version, world.now_ms))));

    ChargeReservation reservation;
    reservation.ticket = fixture.next_id<TicketId>();
    reservation.principal = world.writer;
    reservation.unit = "credit";
    reservation.amount = 10;

    BatchOptions options;
    options.full = true;
    options.facts = 0;
    options.reservation = reservation;
    auto batch = make_batch(fixture, world, command, world.version, world.now_ms, options);
    auto outcome = fixture.store->commit(batch);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(outcome));
    const auto& confirmed = std::get<ConfirmedReceipt>(outcome);
    REQUIRE(confirmed.receipt.result_version);

    TaskSeed seed;
    seed.command = command;
    seed.task = batch.tasks[0].id;
    seed.ticket = reservation.ticket;
    seed.version = *confirmed.receipt.result_version;
    return seed;
}

struct TaskSnapshot {
    std::string state;
    std::int64_t generation{};
    std::int64_t attempt{};
    std::int64_t partition_id{};
    std::optional<std::int64_t> claim_until;
    std::string result_hex;
};

TaskSnapshot task_snapshot(PGconn* conn, const World& world, TaskId task) {
    Args args;
    args.add_id(world.stream.tenant);
    args.add_id(task);
    auto row = run_params(conn,
        "SELECT state::text, generation, attempt, partition_id, claim_until_ms, "
        "coalesce(encode(result, 'hex'), '') FROM oly_cell.tasks "
        "WHERE tenant_id = $1 AND task_id = $2",
        args);
    REQUIRE(PQntuples(row) == 1);
    TaskSnapshot out;
    out.state = text_at(row, 0, 0);
    out.generation = i64_at(row, 0, 1);
    out.attempt = i64_at(row, 0, 2);
    out.partition_id = i64_at(row, 0, 3);
    if (!PQgetisnull(row, 0, 4)) out.claim_until = i64_at(row, 0, 4);
    out.result_hex = text_at(row, 0, 5);
    return out;
}

void expire_task_claim(PGconn* conn, const World& world, TaskId task) {
    Args args;
    args.add_id(world.stream.tenant);
    args.add_id(world.stream.stream);
    args.add_id(task);
    auto expired = run_params(conn,
        "UPDATE oly_cell.tasks SET claim_until_ms = oly_cell.wall_ms() - 1 "
        "WHERE tenant_id = $1 AND stream_id = $2 AND task_id = $3 RETURNING 1", args);
    REQUIRE(PQntuples(expired) == 1);
}

std::optional<std::string> attempt_state(PGconn* conn, const World& world, TaskId task,
                                         std::int64_t attempt) {
    Args args;
    args.add_id(world.stream.tenant);
    args.add_id(task);
    args.add_i64(attempt);
    auto row = run_params(conn,
        "SELECT state::text FROM oly_cell.task_attempts "
        "WHERE tenant_id = $1 AND task_id = $2 AND attempt = $3",
        args);
    if (PQntuples(row) == 0) return std::nullopt;
    REQUIRE(PQntuples(row) == 1);
    return text_at(row, 0, 0);
}

const TaskClaim* find_claim(const std::vector<TaskClaim>& claims, TaskId task) {
    for (const auto& claim : claims) {
        if (claim.task.id == task) return &claim;
    }
    return nullptr;
}

void insert_dispatch_intent(PGconn* conn, const World& world, TaskId task, std::int64_t generation,
                            std::int64_t attempt, std::int64_t intent_at) {
    Args args;
    args.add_id(world.stream.tenant);
    args.add_id(task);
    args.add_i64(attempt);
    args.add_i64(generation);
    args.add_i64(intent_at);
    run_params(conn,
        "INSERT INTO oly_cell.task_attempts "
        "(tenant_id, task_id, attempt, generation, state, supplier, effect_key, "
        "supplier_supports_idempotency, dispatch_intent_at_ms) "
        "VALUES ($1, $2, $3, $4, 'dispatching', 'test-supplier', 'effect-key', false, $5)",
        args);
}

} // namespace

TEST_CASE("PostgreSQL COMMIT classification distinguishes rollback from uncertainty",
          "[integration][cell_pg][commit][unit]") {
    using Reply = PgCommitReplyKind;
    using Observation = PgCommitObservation;
    REQUIRE(classify_pg_commit_reply(Reply::command_ok, true, true, "00000") ==
            Observation::confirmed);
    REQUIRE(classify_pg_commit_reply(Reply::server_error, true, true, "40001") ==
            Observation::not_committed);
    REQUIRE(classify_pg_commit_reply(Reply::server_error, true, true, "23505") ==
            Observation::not_committed);
    REQUIRE(classify_pg_commit_reply(Reply::server_error, true, true, "57014") ==
            Observation::unknown);
    REQUIRE(classify_pg_commit_reply(Reply::server_error, true, true, "08006") ==
            Observation::unknown);
    REQUIRE(classify_pg_commit_reply(Reply::server_error, false, true, "40001") ==
            Observation::unknown);
    REQUIRE(classify_pg_commit_reply(Reply::server_error, true, false, "40001") ==
            Observation::unknown);
    REQUIRE(classify_pg_commit_reply(Reply::server_error, true, true, "") ==
            Observation::unknown);
    REQUIRE(classify_pg_commit_reply(Reply::no_reply, true, true, "") == Observation::unknown);
    REQUIRE(classify_pg_commit_reply(Reply::unexpected_status, true, true, "") ==
            Observation::unknown);
}

TEST_CASE("PostgreSQL authority is transactional and requires current ACL",
          "[integration][cell_pg][authority][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);

    auto authority = fixture->store->authority(world.stream, world.writer, write_permission);
    REQUIRE(authority);
    REQUIRE(authority->snapshot.owner.partition == world.partition);
    REQUIRE(authority->snapshot.owner.epoch == world.epoch);
    REQUIRE(authority->snapshot.owner.phase == PartitionPhase::active);
    REQUIRE(authority->snapshot.version == world.version);
    REQUIRE(authority->snapshot.lifecycle == Lifecycle::active);
    REQUIRE(authority->snapshot.permissions == 255);
    require_evidence(authority->evidence);

    auto denied = fixture->store->authority(world.stream, world.revoked, write_permission);
    REQUIRE_FALSE(denied);
    REQUIRE(denied.error().code == "cell.permission_denied");

    Args seal;
    seal.add_i32(static_cast<std::int32_t>(world.partition.value));
    run_params(fixture->conn,
               "UPDATE oly_cell.partitions SET phase = 'sealed' WHERE partition_id = $1",
               seal);
    auto sealed = fixture->store->authority(world.stream, world.writer, write_permission);
    REQUIRE_FALSE(sealed);
    REQUIRE(sealed.error().code == "cell.stale_owner");

    // Restore ACTIVE with an advanced epoch so other random streams that hash to this
    // virtual partition are not poisoned by this test.
    Args restore;
    restore.add_i32(static_cast<std::int32_t>(world.partition.value));
    run_params(fixture->conn,
               "UPDATE oly_cell.partitions SET phase = 'active', owner_epoch = owner_epoch + 1 "
               "WHERE partition_id = $1",
               restore);
}

TEST_CASE("PostgreSQL admit is durable, DB-clocked and idempotent",
          "[integration][cell_pg][admission][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);
    auto command = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "hello");

    auto request = admission_for(world, command, world.version, world.now_ms);
    auto first = fixture->store->admit(request);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(first));
    const auto& confirmed = std::get<ConfirmedReceipt>(first);
    REQUIRE_FALSE(confirmed.replayed);
    REQUIRE(confirmed.receipt.state == CommandState::accepted);
    REQUIRE(confirmed.receipt.accepted_at.value >= world.now_ms);
    REQUIRE(confirmed.receipt.accepted_at.value < command.identity.admission_until.value);
    require_evidence(confirmed.evidence);

    Args inbox;
    inbox.add_id(world.stream.tenant);
    inbox.add_id(world.stream.stream);
    inbox.add_id(world.writer);
    inbox.add(command.identity.key.action);
    inbox.add_id(command.identity.key.command);
    auto inbox_row = run_params(fixture->conn,
        "SELECT state::text, octet_length(canonical_input) FROM oly_cell.inbox "
        "WHERE tenant_id = $1 AND stream_id = $2 AND principal_id = $3 "
        "AND action = $4 AND command_id = $5",
        inbox);
    REQUIRE(PQntuples(inbox_row) == 1);
    REQUIRE(text_at(inbox_row, 0, 0) == "accepted");

    auto replay = fixture->store->admit(request);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(replay));
    const auto& replayed = std::get<ConfirmedReceipt>(replay);
    REQUIRE(replayed.replayed);
    REQUIRE(replayed.receipt.accepted_at == confirmed.receipt.accepted_at);
    REQUIRE(replayed.receipt.state == CommandState::accepted);

    CanonicalRequest other_request{1, {{"text", bytes_of("different")}}};
    auto other_digest = digest_request(command.identity.key, other_request);
    REQUIRE(other_digest);
    auto conflicting_request = request;
    conflicting_request.digest = other_digest.value();
    auto conflict = fixture->store->admit(conflicting_request);
    REQUIRE(std::holds_alternative<NotCommitted>(conflict));
    REQUIRE(std::get<NotCommitted>(conflict).reason.code == "cell.identity_conflict");

    auto lookup = fixture->store->lookup(command.identity, world.reader);
    REQUIRE(lookup);
    REQUIRE(lookup->observation == ReceiptObservation::found);
    REQUIRE(lookup->receipt);
    REQUIRE(lookup->receipt->state == CommandState::accepted);
    REQUIRE(lookup->receipt->accepted_at == confirmed.receipt.accepted_at);
    REQUIRE(lookup->evidence);
    require_evidence(*lookup->evidence);

    auto revoked_lookup = fixture->store->lookup(command.identity, world.revoked);
    REQUIRE_FALSE(revoked_lookup);
    REQUIRE(revoked_lookup.error().code == "cell.permission_denied");

    auto never_admitted =
        new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "never");
    auto absent = fixture->store->lookup(never_admitted.identity, world.reader);
    REQUIRE(absent);
    REQUIRE(absent->observation == ReceiptObservation::absent);
    REQUIRE(!absent->receipt);
    REQUIRE(absent->evidence);

    auto expired = new_command(*fixture, world, world.now_ms - 300000, world.now_ms - 60000,
                               "expired");
    auto expired_lookup = fixture->store->lookup(expired.identity, world.reader);
    REQUIRE(expired_lookup);
    REQUIRE(expired_lookup->observation == ReceiptObservation::expired);

    auto expired_admission = admission_for(world, expired, world.version, world.now_ms);
    auto rejected = fixture->store->admit(expired_admission);
    REQUIRE(std::holds_alternative<NotCommitted>(rejected));
    REQUIRE(std::get<NotCommitted>(rejected).reason.code == "cell.identity_expired");
}

TEST_CASE("PostgreSQL commit atomically writes facts, head, ACL, receipt, inbox and work",
          "[integration][cell_pg][commit][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);
    auto command = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "full");

    auto request = admission_for(world, command, world.version, world.now_ms);
    auto admitted = fixture->store->admit(request);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(admitted));

    BatchOptions options;
    options.full = true;
    options.facts = 2;
    options.state = "state-v1";
    options.acl_change = true;
    ChargeReservation reservation;
    reservation.ticket = fixture->next_id<TicketId>();
    reservation.principal = world.writer;
    reservation.unit = "credit";
    reservation.amount = 10;
    options.reservation = reservation;

    auto batch = make_batch(*fixture, world, command, world.version, world.now_ms, options);
    auto outcome = fixture->store->commit(batch);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(outcome));
    const auto& confirmed = std::get<ConfirmedReceipt>(outcome);
    REQUIRE_FALSE(confirmed.replayed);
    REQUIRE(confirmed.receipt.state == CommandState::committed);
    REQUIRE(confirmed.receipt.terminal_at);
    REQUIRE(confirmed.receipt.terminal_at->value >= confirmed.receipt.accepted_at.value);
    REQUIRE(confirmed.receipt.retain_until);
    REQUIRE(confirmed.receipt.result_version);
    REQUIRE(confirmed.receipt.result_version->head == Sequence{2});
    REQUIRE(confirmed.receipt.result_version->state == Revision{1});
    REQUIRE(confirmed.receipt.result_version->policy == Revision{0});
    REQUIRE(confirmed.receipt.result_version->acl == Revision{2});
    REQUIRE(confirmed.receipt.result_code == "ok");
    REQUIRE(confirmed.receipt.result == batch.result);
    require_evidence(confirmed.evidence);

    REQUIRE(head_field(fixture->conn, world, "head_seq") == 2);
    REQUIRE(head_field(fixture->conn, world, "state_revision") == 1);
    REQUIRE(head_field(fixture->conn, world, "policy_revision") == 0);
    REQUIRE(head_field(fixture->conn, world, "acl_revision") == 2);

    Args facts_query;
    facts_query.add_id(world.stream.tenant);
    facts_query.add_id(world.stream.stream);
    auto facts = run_params(fixture->conn,
        "SELECT seq, encode(event_id, 'hex'), kind, encode(payload, 'hex') FROM oly_cell.facts "
        "WHERE tenant_id = $1 AND stream_id = $2 ORDER BY seq",
        facts_query);
    REQUIRE(PQntuples(facts) == 2);
    for (int row = 0; row < 2; ++row) {
        REQUIRE(i64_at(facts, row, 0) == row + 1);
        REQUIRE(text_at(facts, row, 1) == hex_of(std::vector<std::byte>(
                                     batch.facts[static_cast<std::size_t>(row)].event.bytes().begin(),
                                     batch.facts[static_cast<std::size_t>(row)].event.bytes().end())));
        REQUIRE(text_at(facts, row, 2) == "message.sent");
        REQUIRE(text_at(facts, row, 3) ==
                hex_of(batch.facts[static_cast<std::size_t>(row)].payload));
    }

    Args state_query;
    state_query.add_id(world.stream.tenant);
    state_query.add_id(world.stream.stream);
    auto state = run_params(fixture->conn,
        "SELECT encode(current_state, 'hex') FROM oly_cell.stream_heads "
        "WHERE tenant_id = $1 AND stream_id = $2",
        state_query);
    REQUIRE(text_at(state, 0, 0) == hex_of(batch.current_state));

    REQUIRE(receipt_state(fixture->conn, command) == "committed");
    Args receipt_query;
    receipt_query.add_id(world.stream.tenant);
    receipt_query.add_id(world.writer);
    receipt_query.add_id(world.stream.stream);
    receipt_query.add(command.identity.key.action);
    receipt_query.add_id(command.identity.key.command);
    auto receipt = run_params(fixture->conn,
        "SELECT result_code, encode(result, 'hex'), result_head_seq, result_state_revision, "
        "result_policy_revision, result_acl_revision FROM oly_cell.receipts "
        "WHERE tenant_id = $1 AND principal_id = $2 AND stream_id = $3 "
        "AND action = $4 AND command_id = $5",
        receipt_query);
    REQUIRE(text_at(receipt, 0, 0) == "ok");
    REQUIRE(text_at(receipt, 0, 1) == hex_of(batch.result));
    REQUIRE(i64_at(receipt, 0, 2) == 2);
    REQUIRE(i64_at(receipt, 0, 3) == 1);
    REQUIRE(i64_at(receipt, 0, 4) == 0);
    REQUIRE(i64_at(receipt, 0, 5) == 2);

    Args inbox_query;
    inbox_query.add_id(world.stream.tenant);
    inbox_query.add_id(world.stream.stream);
    inbox_query.add_id(world.writer);
    inbox_query.add(command.identity.key.action);
    inbox_query.add_id(command.identity.key.command);
    auto inbox = run_params(fixture->conn,
        "SELECT state::text FROM oly_cell.inbox WHERE tenant_id = $1 AND stream_id = $2 "
        "AND principal_id = $3 AND action = $4 AND command_id = $5",
        inbox_query);
    REQUIRE(text_at(inbox, 0, 0) == "committed");

    Args acl_query;
    acl_query.add_id(world.stream.tenant);
    acl_query.add_id(world.stream.stream);
    acl_query.add_id(world.reader);
    auto acl = run_params(fixture->conn,
        "SELECT permissions, revision FROM oly_cell.acl "
        "WHERE tenant_id = $1 AND stream_id = $2 AND principal_id = $3",
        acl_query);
    REQUIRE(i64_at(acl, 0, 0) == 3);
    REQUIRE(i64_at(acl, 0, 1) == 2);

    auto task = run_params(fixture->conn,
        "SELECT state::text, generation, attempt, ticket_id = $3::bytea FROM oly_cell.tasks "
        "WHERE tenant_id = $1 AND task_id = $2",
        [&] {
            Args args;
            args.add_id(world.stream.tenant);
            args.add_id(batch.tasks[0].id);
            args.add_id(*batch.tasks[0].ticket);
            return args;
        }());
    REQUIRE(text_at(task, 0, 0) == "ready");
    REQUIRE(i64_at(task, 0, 1) == 1);
    REQUIRE(i64_at(task, 0, 2) == 0);

    auto outbox = run_params(fixture->conn,
        "SELECT state::text, effect_key, octet_length(payload), task_id = $3::bytea "
        "FROM oly_cell.outbox WHERE tenant_id = $1 AND outbox_id = $2",
        [&] {
            Args args;
            args.add_id(world.stream.tenant);
            args.add_id(batch.outbox[0].id);
            args.add_id(*batch.outbox[0].task);
            return args;
        }());
    REQUIRE(text_at(outbox, 0, 0) == "pending");
    REQUIRE(text_at(outbox, 0, 1) == batch.outbox[0].effect_key);

    Args quota_query;
    quota_query.add_id(world.stream.tenant);
    quota_query.add_i32(static_cast<std::int32_t>(world.partition.value));
    quota_query.add_id(world.writer);
    auto quota = run_params(fixture->conn,
        "SELECT reserved_amount, used_amount FROM oly_cell.quota_accounts "
        "WHERE tenant_id = $1 AND partition_id = $2 AND principal_id = $3 AND unit = 'credit'",
        quota_query);
    REQUIRE(i64_at(quota, 0, 0) == 10);
    REQUIRE(i64_at(quota, 0, 1) == 0);

    auto replay = fixture->store->commit(batch);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(replay));
    const auto& replayed = std::get<ConfirmedReceipt>(replay);
    REQUIRE(replayed.replayed);
    REQUIRE(replayed.receipt.state == CommandState::committed);
    REQUIRE(replayed.receipt.result_version->head == Sequence{2});
    REQUIRE(head_field(fixture->conn, world, "head_seq") == 2);

    auto conflict_batch = batch;
    CanonicalRequest other_request{1, {{"text", bytes_of("other")}}};
    auto other_digest = digest_request(command.identity.key, other_request);
    REQUIRE(other_digest);
    conflict_batch.digest = other_digest.value();
    auto conflict = fixture->store->commit(conflict_batch);
    REQUIRE(std::holds_alternative<NotCommitted>(conflict));
    REQUIRE(std::get<NotCommitted>(conflict).reason.code == "cell.identity_conflict");
}

TEST_CASE("PostgreSQL commit rejects stale version/epoch and revoked ACL after admit recheck",
          "[integration][cell_pg][commit][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");

    SECTION("stale stream version") {
        auto world = seed_world(*fixture);
        auto first = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "first");
        auto second = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "second");
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(
            fixture->store->admit(admission_for(world, first, world.version, world.now_ms))));
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(
            fixture->store->admit(admission_for(world, second, world.version, world.now_ms))));

        BatchOptions options;
        options.facts = 1;
        options.state = "state-a";
        auto first_batch = make_batch(*fixture, world, first, world.version, world.now_ms, options);
        auto first_outcome = fixture->store->commit(first_batch);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(first_outcome));

        auto second_batch = make_batch(*fixture, world, second, world.version, world.now_ms, options);
        auto stale = fixture->store->commit(second_batch);
        REQUIRE(std::holds_alternative<NotCommitted>(stale));
        REQUIRE(std::get<NotCommitted>(stale).reason.code == "cell.version_conflict");
        REQUIRE(receipt_state(fixture->conn, second) == "accepted");
        REQUIRE(head_field(fixture->conn, world, "head_seq") == 1);
    }

    SECTION("ACL revoked after admission, rechecked under transaction") {
        auto world = seed_world(*fixture);
        auto command = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "acl");
        auto admitted = fixture->store->admit(admission_for(world, command, world.version,
                                                            world.now_ms));
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(admitted));

        set_writer_acl(*fixture, world, 0, 2);
        StreamVersion revoked_version{Sequence{0}, Revision{0}, Revision{0}, Revision{2}};
        BatchOptions options;
        options.facts = 1;
        auto batch = make_batch(*fixture, world, command, revoked_version, world.now_ms, options);
        auto denied = fixture->store->commit(batch);
        REQUIRE(std::holds_alternative<NotCommitted>(denied));
        REQUIRE(std::get<NotCommitted>(denied).reason.code == "cell.permission_denied");
        REQUIRE(receipt_state(fixture->conn, command) == "accepted");
        REQUIRE(head_field(fixture->conn, world, "head_seq") == 0);
    }

    SECTION("lifecycle frozen after admission") {
        auto world = seed_world(*fixture);
        auto command = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "frozen");
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(
            fixture->store->admit(admission_for(world, command, world.version, world.now_ms))));

        set_lifecycle(*fixture, world, "frozen", 1);
        StreamVersion frozen_version{Sequence{0}, Revision{1}, Revision{1}, Revision{1}};
        BatchOptions options;
        options.facts = 1;
        auto batch = make_batch(*fixture, world, command, frozen_version, world.now_ms, options);
        auto denied = fixture->store->commit(batch);
        REQUIRE(std::holds_alternative<NotCommitted>(denied));
        REQUIRE(std::get<NotCommitted>(denied).reason.code == "cell.lifecycle_denied");
        REQUIRE(receipt_state(fixture->conn, command) == "accepted");
    }

    SECTION("stale owner epoch") {
        auto world = seed_world(*fixture);
        auto command = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "epoch");
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(
            fixture->store->admit(admission_for(world, command, world.version, world.now_ms))));

        run_params(fixture->conn,
                   "UPDATE oly_cell.partitions "
                   "SET owner_epoch = owner_epoch + 1, cell_id = $2 "
                   "WHERE partition_id = $1",
                   [&] {
                       Args args;
                       args.add_i32(static_cast<std::int32_t>(world.partition.value));
                       args.add_id(fixture->next_id<CellId>());
                       return args;
                   }());
        BatchOptions options;
        options.facts = 1;
        auto batch = make_batch(*fixture, world, command, world.version, world.now_ms, options);
        auto stale = fixture->store->commit(batch);
        REQUIRE(std::holds_alternative<NotCommitted>(stale));
        REQUIRE(std::get<NotCommitted>(stale).reason.code == "cell.stale_owner");
        REQUIRE(receipt_state(fixture->conn, command) == "accepted");
        REQUIRE(head_field(fixture->conn, world, "head_seq") == 0);
    }

    SECTION("constraint diagnostics are preserved") {
        auto world = seed_world(*fixture);
        auto first = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "dup-1");
        auto second = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "dup-2");
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(
            fixture->store->admit(admission_for(world, first, world.version, world.now_ms))));
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(
            fixture->store->admit(admission_for(world, second, world.version, world.now_ms))));

        EventId shared_event = fixture->next_id<EventId>();
        BatchOptions options;
        options.facts = 0;
        auto first_batch = make_batch(*fixture, world, first, world.version, world.now_ms, options);
        FactDraft fact;
        fact.event = shared_event;
        fact.kind = "message.sent";
        fact.payload = bytes_of("shared");
        first_batch.facts.push_back(fact);
        auto committed = fixture->store->commit(first_batch);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(committed));

        StreamVersion next{Sequence{1}, Revision{0}, Revision{0}, Revision{1}};
        auto second_batch = make_batch(*fixture, world, second, next, world.now_ms, options);
        second_batch.facts.push_back(fact);
        auto duplicate = fixture->store->commit(second_batch);
        REQUIRE(std::holds_alternative<NotCommitted>(duplicate));
        const auto& error = std::get<NotCommitted>(duplicate).reason;
        REQUIRE(error.code == "cell.constraint_violation");
        REQUIRE(error.message.find("constraint=") != std::string::npos);
        REQUIRE(receipt_state(fixture->conn, second) == "accepted");
    }
}

TEST_CASE("PostgreSQL quota reservation and settlement stay in one transaction",
          "[integration][cell_pg][quota][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);
    auto command = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "quota");
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(
        fixture->store->admit(admission_for(world, command, world.version, world.now_ms))));

    ChargeReservation too_large;
    too_large.ticket = fixture->next_id<TicketId>();
    too_large.principal = world.writer;
    too_large.unit = "credit";
    too_large.amount = 1500;
    BatchOptions over;
    over.facts = 0;
    over.reservation = too_large;
    auto rejected =
        fixture->store->commit(make_batch(*fixture, world, command, world.version, world.now_ms, over));
    REQUIRE(std::holds_alternative<NotCommitted>(rejected));
    REQUIRE(std::get<NotCommitted>(rejected).reason.code == "cell.quota_exhausted");
    REQUIRE(receipt_state(fixture->conn, command) == "accepted");
    REQUIRE(head_field(fixture->conn, world, "head_seq") == 0);

    ChargeReservation valid;
    valid.ticket = fixture->next_id<TicketId>();
    valid.principal = world.writer;
    valid.unit = "credit";
    valid.amount = 100;
    SECTION("command principal pays") {}
    SECTION("another principal pays for asynchronous work") {
        valid.principal = world.reader;
        Args payer;
        payer.add_id(world.stream.tenant);
        payer.add_i32(static_cast<std::int32_t>(world.partition.value));
        payer.add_id(valid.principal);
        run_params(fixture->conn,
            "INSERT INTO oly_cell.quota_accounts "
            "(tenant_id, partition_id, principal_id, unit, limit_amount) "
            "VALUES ($1, $2, $3, 'credit', 1000)", payer);
    }
    BatchOptions reserve;
    reserve.facts = 0;
    reserve.reservation = valid;
    auto reserved =
        fixture->store->commit(make_batch(*fixture, world, command, world.version, world.now_ms, reserve));
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(reserved));

    auto settle_command =
        new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "settle");
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(
        fixture->store->admit(admission_for(world, settle_command, world.version, world.now_ms))));
    ChargeSettlement settlement;
    settlement.ticket = valid.ticket;
    settlement.state = ReservationState::settled;
    settlement.actual = 40;
    BatchOptions settle;
    settle.facts = 0;
    settle.settlement = settlement;
    auto settled = fixture->store->commit(
        make_batch(*fixture, world, settle_command, world.version, world.now_ms, settle));
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(settled));

    Args quota_query;
    quota_query.add_id(world.stream.tenant);
    quota_query.add_i32(static_cast<std::int32_t>(world.partition.value));
    quota_query.add_id(valid.principal);
    auto quota = run_params(fixture->conn,
        "SELECT reserved_amount, used_amount FROM oly_cell.quota_accounts "
        "WHERE tenant_id = $1 AND partition_id = $2 AND principal_id = $3 AND unit = 'credit'",
        quota_query);
    REQUIRE(i64_at(quota, 0, 0) == 0);
    REQUIRE(i64_at(quota, 0, 1) == 40);

    Args charge;
    charge.add_id(world.stream.tenant);
    charge.add_id(valid.ticket);
    charge.add_i32(static_cast<std::int32_t>(world.partition.value));
    charge.add_id(valid.principal);
    charge.add_id(world.writer);
    charge.add_id(world.stream.stream);
    charge.add(command.identity.key.action);
    charge.add_id(command.identity.key.command);
    auto row = run_params(fixture->conn,
        "SELECT state::text, actual_amount, "
        "partition_id = $3 AND principal_id = $4 AND origin_principal_id = $5 "
        "AND stream_id = $6 AND origin_action = $7 AND origin_command_id = $8 "
        "FROM oly_cell.charge_reservations "
        "WHERE tenant_id = $1 AND ticket_id = $2",
        charge);
    REQUIRE(text_at(row, 0, 0) == "settled");
    REQUIRE(i64_at(row, 0, 1) == 40);
    REQUIRE(text_at(row, 0, 2) == "t");
}

TEST_CASE("PostgreSQL quota settlement rejects tickets from another resource atomically",
          "[integration][cell_pg][quota]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto source = seed_world(*fixture);
    StreamKey target_stream{source.stream.tenant, source.stream.stream};
    bool same_partition = false;
    SECTION("another stream in the same partition") { same_partition = true; }
    SECTION("another stream in a different partition") { same_partition = false; }
    // Find a real hash collision rather than bypassing the partition constraints.
    bool found = false;
    for (std::size_t i = 0; i < 1048576; ++i) {
        target_stream.stream = fixture->next_id<StreamId>();
        if (target_stream.stream != source.stream.stream &&
            (partition_for(target_stream) == source.partition) == same_partition) {
            found = true;
            break;
        }
    }
    REQUIRE(found);
    auto target = seed_world(*fixture, target_stream);
    REQUIRE(target.stream.tenant == source.stream.tenant);
    REQUIRE(target.stream.stream != source.stream.stream);
    REQUIRE((target.partition == source.partition) == same_partition);

    auto reserve_command = new_command(*fixture, source, source.now_ms,
                                       source.now_ms + 60000, "reserve-source");
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(fixture->store->admit(
        admission_for(source, reserve_command, source.version, source.now_ms))));
    ChargeReservation original;
    original.ticket = fixture->next_id<TicketId>();
    original.principal = source.writer;
    original.unit = "credit";
    original.amount = 100;
    BatchOptions reserve;
    reserve.facts = 0;
    reserve.reservation = original;
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(fixture->store->commit(
        make_batch(*fixture, source, reserve_command, source.version, source.now_ms, reserve))));

    auto command = new_command(*fixture, target, target.now_ms,
                               target.now_ms + 60000, "settle-foreign-ticket");
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(fixture->store->admit(
        admission_for(target, command, target.version, target.now_ms))));
    // Compare complete tenant rows, including both payers and both stream heads.
    const auto snapshot = [&] {
        std::vector<std::string> rows;
        Args tenant;
        tenant.add_id(source.stream.tenant);
        for (const char* table : {"quota_accounts", "charge_reservations", "receipts",
                                  "inbox", "stream_heads", "facts", "acl", "tasks", "outbox"}) {
            const std::string sql =
                "SELECT COALESCE(jsonb_agg(to_jsonb(t) ORDER BY to_jsonb(t)::text), "
                "'[]'::jsonb)::text FROM oly_cell." + std::string(table) +
                " t WHERE tenant_id = $1";
            auto result = run_params(fixture->conn, sql.c_str(), tenant);
            REQUIRE(PQntuples(result) == 1);
            rows.push_back(text_at(result, 0, 0));
        }
        return rows;
    };
    const auto before = snapshot();
    for (const auto state : {ReservationState::settled, ReservationState::released}) {
        CAPTURE(same_partition, state == ReservationState::settled);
        ChargeSettlement settlement;
        settlement.ticket = original.ticket;
        settlement.state = state;
        if (state == ReservationState::settled) settlement.actual = 40;
        ChargeReservation local;
        local.ticket = fixture->next_id<TicketId>();
        local.principal = target.writer;
        local.unit = "credit";
        local.amount = 7;
        BatchOptions options;
        options.full = true;
        options.state = "must-roll-back";
        options.acl_change = true;
        options.reservation = local;
        options.settlement = settlement;
        auto rejected = fixture->store->commit(
            make_batch(*fixture, target, command, target.version, target.now_ms, options));
        REQUIRE(std::holds_alternative<NotCommitted>(rejected));
        REQUIRE(std::get<NotCommitted>(rejected).reason.code == "cell.invalid_settlement");
        REQUIRE(receipt_state(fixture->conn, command) == "accepted");
        REQUIRE(snapshot() == before);
    }
}

TEST_CASE("PostgreSQL COMMIT disconnect after send is UnknownCommit and reconcilable",
          "[integration][cell_pg][commit][unknown][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);
    auto command = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "slow-commit");
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(
        fixture->store->admit(admission_for(world, command, world.version, world.now_ms))));

    // A deferred trigger that terminates its own backend at COMMIT gives a real
    // "connection lost while COMMIT is in flight" event. The adapter must report
    // UnknownCommit, not failure.
    run_sql(fixture->conn,
            "CREATE OR REPLACE FUNCTION oly_cell.test_commit_disconnect() RETURNS trigger "
            "LANGUAGE plpgsql AS $$ BEGIN PERFORM pg_terminate_backend(pg_backend_pid()); "
            "RETURN NULL; END $$");
    run_sql(fixture->conn,
            "CREATE CONSTRAINT TRIGGER test_commit_disconnect AFTER INSERT ON oly_cell.facts "
            "DEFERRABLE INITIALLY DEFERRED FOR EACH ROW "
            "EXECUTE FUNCTION oly_cell.test_commit_disconnect()");

    struct Cleanup {
        PGconn* conn{};
        ~Cleanup() {
            if (!conn) return;
            PGresult* drop_trigger = PQexec(
                conn, "DROP TRIGGER IF EXISTS test_commit_disconnect ON oly_cell.facts");
            if (drop_trigger) PQclear(drop_trigger);
            PGresult* drop_function = PQexec(
                conn, "DROP FUNCTION IF EXISTS oly_cell.test_commit_disconnect()");
            if (drop_function) PQclear(drop_function);
        }
    } cleanup{fixture->conn};

    PostgresStoreOptions fast_options;
    fast_options.connection_string = fixture->dsn;
    fast_options.connect_timeout_seconds = 10;
    fast_options.statement_timeout_ms = 30000;
    fast_options.lock_timeout_ms = 5000;
    fast_options.verify_schema = true;
    auto fast_store = PostgresCellStore::open(fast_options);
    REQUIRE(fast_store);

    BatchOptions options;
    options.facts = 1;
    auto batch = make_batch(*fixture, world, command, world.version, world.now_ms, options);
    auto uncertain = (*fast_store)->commit(batch);
    REQUIRE(std::holds_alternative<UnknownCommit>(uncertain));
    const auto& unknown = std::get<UnknownCommit>(uncertain);
    REQUIRE(unknown.key == command.identity.key);
    REQUIRE(unknown.observation_error.code == "cell.commit_unknown");
    REQUIRE(!unknown.observation_error.message.empty());

    {
        PGresult* drop_trigger =
            PQexec(fixture->conn, "DROP TRIGGER IF EXISTS test_commit_disconnect ON oly_cell.facts");
        REQUIRE(drop_trigger);
        PQclear(drop_trigger);
        PGresult* drop_function =
            PQexec(fixture->conn, "DROP FUNCTION IF EXISTS oly_cell.test_commit_disconnect()");
        REQUIRE(drop_function);
        PQclear(drop_function);
    }
    cleanup.conn = nullptr; // manual cleanup succeeded; disable the destructor retry

    // Positive reconciliation: the receipt is still accepted; the identity is queryable and
    // the same batch can be committed again without minting a new command.
    auto lookup = fixture->store->lookup(command.identity, world.reader);
    REQUIRE(lookup);
    REQUIRE(lookup->observation == ReceiptObservation::found);
    REQUIRE(lookup->receipt);
    REQUIRE(lookup->receipt->state == CommandState::accepted);
    REQUIRE(head_field(fixture->conn, world, "head_seq") == 0);

    auto retry = fixture->store->commit(batch);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(retry));
    const auto& confirmed = std::get<ConfirmedReceipt>(retry);
    REQUIRE_FALSE(confirmed.replayed);
    REQUIRE(confirmed.receipt.state == CommandState::committed);
    REQUIRE(head_field(fixture->conn, world, "head_seq") == 1);
}

TEST_CASE("PostgreSQL history pagination is ACL-checked, bounded and fixed at an upper bound",
          "[integration][cell_pg][history][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);

    auto first = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "h1");
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(
        fixture->store->admit(admission_for(world, first, world.version, world.now_ms))));
    BatchOptions one;
    one.facts = 2;
    one.state = "state-h1";
    auto first_batch = make_batch(*fixture, world, first, world.version, world.now_ms, one);
    auto first_outcome = fixture->store->commit(first_batch);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(first_outcome));

    StreamVersion second_version{Sequence{2}, Revision{1}, Revision{0}, Revision{1}};
    auto second = new_command(*fixture, world, world.now_ms, world.now_ms + 60000, "h2");
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(
        fixture->store->admit(admission_for(world, second, second_version, world.now_ms))));
    BatchOptions two;
    two.facts = 2;
    two.state = "state-h2";
    auto second_batch = make_batch(*fixture, world, second, second_version, world.now_ms, two);
    auto second_outcome = fixture->store->commit(second_batch);
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(second_outcome));

    HistoryPageRequest request;
    request.stream = world.stream;
    request.reader = world.reader;
    request.after = Sequence{0};
    request.max_events = 1;
    request.max_bytes = 1024;
    request.required = Durability::local_flush;

    Sequence cursor{0};
    std::vector<Sequence> seen;
    std::optional<Sequence> fixed_upper;
    for (std::uint32_t page_index = 0; page_index < 4; ++page_index) {
        auto page = fixture->store->history(request);
        REQUIRE(page);
        REQUIRE(page->facts.size() == 1);
        REQUIRE(page->upper_bound == Sequence{4});
        if (fixed_upper) REQUIRE(page->upper_bound == *fixed_upper);
        else fixed_upper = page->upper_bound;
        REQUIRE(page->facts[0].sequence > cursor);
        seen.push_back(page->facts[0].sequence);
        cursor = page->facts[0].sequence;
        REQUIRE(page->scanned_through == cursor);
        REQUIRE(page->more == (page_index < 3));
        require_evidence(page->evidence);
        request.after = cursor;
        request.through = fixed_upper;
    }
    REQUIRE(seen.size() == 4);
    REQUIRE(seen[0] == Sequence{1});
    REQUIRE(seen[3] == Sequence{4});

    // Byte bound: each fact costs payload + kind + 128; one fact fits, the second does not.
    HistoryPageRequest byte_page = request;
    byte_page.after = Sequence{0};
    byte_page.through.reset();
    byte_page.max_events = 4;
    byte_page.max_bytes = 200;
    auto bounded = fixture->store->history(byte_page);
    REQUIRE(bounded);
    REQUIRE(bounded->facts.size() == 1);
    REQUIRE(bounded->more);
    REQUIRE(bounded->upper_bound == Sequence{4});

    HistoryPageRequest item_too_large = byte_page;
    item_too_large.max_bytes = 64;
    auto too_large = fixture->store->history(item_too_large);
    REQUIRE_FALSE(too_large);
    REQUIRE(too_large.error().code == "cell.history_item_too_large");

    HistoryPageRequest revoked = byte_page;
    revoked.reader = world.revoked;
    auto denied = fixture->store->history(revoked);
    REQUIRE_FALSE(denied);
    REQUIRE(denied.error().code == "cell.permission_denied");

    HistoryPageRequest stale_upper = byte_page;
    stale_upper.through = Sequence{5};
    auto stale = fixture->store->history(stale_upper);
    REQUIRE_FALSE(stale);
    REQUIRE(stale.error().code == "cell.history_upper_bound_stale");

    HistoryPageRequest replica = byte_page;
    replica.required = Durability::approved_replica_flush;
    auto unavailable = fixture->store->history(replica);
    REQUIRE_FALSE(unavailable);
    REQUIRE(unavailable.error().code == "cell.durability_unavailable");

    HistoryPageRequest invalid = byte_page;
    invalid.max_events = 0;
    auto invalid_page = fixture->store->history(invalid);
    REQUIRE_FALSE(invalid_page);
    REQUIRE(invalid_page.error().code == "cell.history_bound_invalid");
}

TEST_CASE("PostgreSQL claim_due leases a due task with fresh generation and attempt",
          "[integration][cell_pg][task_claim][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);
    auto seed = seed_task(*fixture, world, "claim-due");
    const std::int64_t now = world.now_ms;
    const std::int64_t until = now + 60000;

    auto claims = fixture->store->claim_due(world.partition, world.epoch, UnixMillis{now},
                                            UnixMillis{until}, 64);
    REQUIRE(claims);
    const TaskClaim* claim = find_claim(*claims, seed.task);
    REQUIRE(claim != nullptr);
    REQUIRE(claim->generation == Generation{2});
    REQUIRE(claim->claim_until == UnixMillis{until});
    REQUIRE(claim->task.id == seed.task);
    REQUIRE(claim->task.stream == world.stream);
    REQUIRE(claim->task.state == TaskState::claimed);
    REQUIRE(claim->task.generation == Generation{2});
    REQUIRE(claim->task.attempt == Attempt{1});
    REQUIRE(claim->task.ready_at == UnixMillis{now});
    REQUIRE(claim->task.ticket == seed.ticket);
    REQUIRE(claim->task.input == bytes_of("task-input"));
    require_evidence(claim->evidence);
    REQUIRE(claim->evidence.role_generation == Generation{world.epoch.value});

    auto snapshot = task_snapshot(fixture->conn, world, seed.task);
    REQUIRE(snapshot.state == "claimed");
    REQUIRE(snapshot.generation == 2);
    REQUIRE(snapshot.attempt == 1);
    REQUIRE(snapshot.claim_until == until);
    REQUIRE(snapshot.result_hex.empty());

    // A subsequent claim cannot return the leased row again.
    auto again = fixture->store->claim_due(world.partition, world.epoch, UnixMillis{now},
                                           UnixMillis{until}, 64);
    REQUIRE(again);
    REQUIRE(find_claim(*again, seed.task) == nullptr);
}

TEST_CASE("PostgreSQL claim_due fences a stale partition epoch",
          "[integration][cell_pg][task_claim][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);
    auto seed = seed_task(*fixture, world, "claim-fence");
    const std::int64_t now = world.now_ms;
    const std::int64_t until = now + 60000;

    auto fenced = fixture->store->claim_due(world.partition,
                                            OwnerEpoch{world.epoch.value + 1}, UnixMillis{now},
                                            UnixMillis{until}, 8);
    REQUIRE_FALSE(fenced);
    REQUIRE(fenced.error().code == "cell.stale_owner");

    auto snapshot = task_snapshot(fixture->conn, world, seed.task);
    REQUIRE(snapshot.state == "ready");
    REQUIRE(snapshot.generation == 1);
    REQUIRE(snapshot.attempt == 0);
    REQUIRE(!snapshot.claim_until);

    auto claims = fixture->store->claim_due(world.partition, world.epoch, UnixMillis{now},
                                            UnixMillis{until}, 8);
    REQUIRE(claims);
    REQUIRE(find_claim(*claims, seed.task) != nullptr);
}

TEST_CASE("PostgreSQL concurrent claim_due never double-claims a task",
          "[integration][cell_pg][task_claim][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);
    auto seed = seed_task(*fixture, world, "claim-concurrent");
    const std::int64_t now = world.now_ms;
    const std::int64_t until = now + 60000;

    PostgresStoreOptions options;
    options.connection_string = fixture->dsn;
    options.connect_timeout_seconds = 10;
    options.statement_timeout_ms = 30000;
    options.lock_timeout_ms = 5000;
    options.verify_schema = true;
    auto other_store = PostgresCellStore::open(options);
    REQUIRE(other_store);
    PostgresCellStore& second = *(*other_store);

    const auto claim = [&](PostgresCellStore& store) {
        return store.claim_due(world.partition, world.epoch, UnixMillis{now}, UnixMillis{until},
                               64);
    };
    auto first_future = std::async(std::launch::async, [&] { return claim(*fixture->store); });
    auto second_future = std::async(std::launch::async, [&] { return claim(second); });
    auto first = first_future.get();
    auto second_result = second_future.get();
    REQUIRE(first);
    REQUIRE(second_result);

    const TaskClaim* left = find_claim(*first, seed.task);
    const TaskClaim* right = find_claim(*second_result, seed.task);
    REQUIRE((left == nullptr) != (right == nullptr));
    const TaskClaim& winner = left ? *left : *right;
    REQUIRE(winner.generation == Generation{2});
    REQUIRE(winner.task.attempt == Attempt{1});
    REQUIRE(winner.task.state == TaskState::claimed);

    auto snapshot = task_snapshot(fixture->conn, world, seed.task);
    REQUIRE(snapshot.state == "claimed");
    REQUIRE(snapshot.generation == 2);
    REQUIRE(snapshot.attempt == 1);
}

TEST_CASE("PostgreSQL recover_claim returns an unrecorded attempt to ready",
          "[integration][cell_pg][task_recover][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);
    auto seed = seed_task(*fixture, world, "recover-ready");
    const std::int64_t now = world.now_ms;
    const std::int64_t until = now + 60000;

    auto claims = fixture->store->claim_due(world.partition, world.epoch, UnixMillis{now},
                                            UnixMillis{until}, 64);
    REQUIRE(claims);
    const TaskClaim* claim = find_claim(*claims, seed.task);
    REQUIRE(claim != nullptr);
    REQUIRE(claim->generation == Generation{2});

    auto stale = fixture->store->recover_claim(TaskClaimRef{seed.task, world.stream, world.epoch, Generation{1}, Attempt{1}},
                                               UnixMillis{now});
    REQUIRE_FALSE(stale);
    REQUIRE(stale.error().code == "cell.stale_generation");

    auto early = fixture->store->recover_claim(TaskClaimRef{seed.task, world.stream, world.epoch, Generation{2}, Attempt{1}},
                                               UnixMillis{now});
    REQUIRE_FALSE(early);
    REQUIRE(early.error().code == "cell.claim_not_expired");

    expire_task_claim(fixture->conn, world, seed.task);
    auto recovered = fixture->store->recover_claim(TaskClaimRef{seed.task, world.stream, world.epoch, Generation{2}, Attempt{1}},
                                                   UnixMillis{now});
    REQUIRE(recovered);
    REQUIRE(!attempt_state(fixture->conn, world, seed.task, 1).has_value());

    auto snapshot = task_snapshot(fixture->conn, world, seed.task);
    REQUIRE(snapshot.state == "ready");
    REQUIRE(snapshot.generation == 3);
    REQUIRE(snapshot.attempt == 1);
    REQUIRE(!snapshot.claim_until);

    // The safe ready row can be claimed again with another generation/attempt bump.
    auto reclaimed = fixture->store->claim_due(world.partition, world.epoch,
                                               UnixMillis{now + 1}, UnixMillis{until + 60000},
                                               64);
    REQUIRE(reclaimed);
    const TaskClaim* next = find_claim(*reclaimed, seed.task);
    REQUIRE(next != nullptr);
    REQUIRE(next->generation == Generation{4});
    REQUIRE(next->task.attempt == Attempt{2});
}

TEST_CASE("PostgreSQL recover_claim marks a dispatched attempt unknown and keeps the charge",
          "[integration][cell_pg][task_recover][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);
    auto seed = seed_task(*fixture, world, "recover-unknown");
    const std::int64_t now = world.now_ms;
    const std::int64_t until = now + 60000;

    auto claims = fixture->store->claim_due(world.partition, world.epoch, UnixMillis{now},
                                            UnixMillis{until}, 64);
    REQUIRE(claims);
    const TaskClaim* claim = find_claim(*claims, seed.task);
    REQUIRE(claim != nullptr);
    REQUIRE(claim->generation == Generation{2});

    // A dispatch-intent row recorded before the external call makes expiry ambiguous.
    insert_dispatch_intent(fixture->conn, world, seed.task, 2, 1, now);

    expire_task_claim(fixture->conn, world, seed.task);
    auto recovered = fixture->store->recover_claim(TaskClaimRef{seed.task, world.stream, world.epoch, Generation{2}, Attempt{1}},
                                                   UnixMillis{now});
    REQUIRE(recovered);

    auto snapshot = task_snapshot(fixture->conn, world, seed.task);
    REQUIRE(snapshot.state == "unknown");
    REQUIRE(snapshot.generation == 2);
    REQUIRE(snapshot.attempt == 1);
    REQUIRE(attempt_state(fixture->conn, world, seed.task, 1) ==
            std::optional<std::string>{"dispatching"});

    Args charge;
    charge.add_id(world.stream.tenant);
    charge.add_id(seed.ticket);
    auto charge_row = run_params(fixture->conn,
        "SELECT state::text, actual_amount, settled_at_ms FROM oly_cell.charge_reservations "
        "WHERE tenant_id = $1 AND ticket_id = $2",
        charge);
    REQUIRE(PQntuples(charge_row) == 1);
    REQUIRE(text_at(charge_row, 0, 0) == "reserved");
    REQUIRE(PQgetisnull(charge_row, 0, 1));
    REQUIRE(PQgetisnull(charge_row, 0, 2));

    Args quota;
    quota.add_id(world.stream.tenant);
    quota.add_i32(static_cast<std::int32_t>(world.partition.value));
    quota.add_id(world.writer);
    auto quota_row = run_params(fixture->conn,
        "SELECT reserved_amount, used_amount FROM oly_cell.quota_accounts "
        "WHERE tenant_id = $1 AND partition_id = $2 AND principal_id = $3 AND unit = 'credit'",
        quota);
    REQUIRE(PQntuples(quota_row) == 1);
    REQUIRE(i64_at(quota_row, 0, 0) == 10);
    REQUIRE(i64_at(quota_row, 0, 1) == 0);

    auto again = fixture->store->recover_claim(TaskClaimRef{seed.task, world.stream, world.epoch, Generation{2}, Attempt{1}},
                                               UnixMillis{now});
    REQUIRE_FALSE(again);
    REQUIRE(again.error().code == "cell.claim_not_reclaimable");
}

TEST_CASE("PostgreSQL install_result commits receipt, facts and terminal task together",
          "[integration][cell_pg][task_result][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    auto world = seed_world(*fixture);
    auto seed = seed_task(*fixture, world, "install-result");
    const std::int64_t now = world.now_ms;
    const std::int64_t until = now + 60000;

    auto claims = fixture->store->claim_due(world.partition, world.epoch, UnixMillis{now},
                                            UnixMillis{until}, 64);
    REQUIRE(claims);
    const TaskClaim* claim = find_claim(*claims, seed.task);
    REQUIRE(claim != nullptr);
    REQUIRE(claim->generation == Generation{2});

    // Persisted dispatch boundary before the external call.
    insert_dispatch_intent(fixture->conn, world, seed.task, 2, 1, now);
    Args dispatch;
    dispatch.add_id(world.stream.tenant);
    dispatch.add_id(seed.task);
    run_params(fixture->conn,
               "UPDATE oly_cell.tasks SET state = 'dispatching' "
               "WHERE tenant_id = $1 AND task_id = $2",
               dispatch);
    REQUIRE(task_snapshot(fixture->conn, world, seed.task).state == "dispatching");

    auto result_command = new_command(*fixture, world, now, now + 60000, "install-result-cmd");
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(
        fixture->store->admit(admission_for(world, result_command, seed.version, now))));

    BatchOptions options;
    options.facts = 1;
    options.state = "state-after-task";
    auto batch = make_batch(*fixture, world, result_command, seed.version, now, options);

    // A stale stream version rolls back the task terminalization in the same transaction.
    auto stale = batch;
    stale.guard.expected.state = Revision{99};
    auto rejected = fixture->store->install_result(stale, seed.task, Generation{2});
    REQUIRE(std::holds_alternative<NotCommitted>(rejected));
    REQUIRE(std::get<NotCommitted>(rejected).reason.code == "cell.version_conflict");
    REQUIRE(task_snapshot(fixture->conn, world, seed.task).state == "dispatching");
    REQUIRE(receipt_state(fixture->conn, result_command) == "accepted");
    REQUIRE(head_field(fixture->conn, world, "head_seq") == seed.version.head.value);

    auto outcome = fixture->store->install_result(batch, seed.task, Generation{2});
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(outcome));
    const auto& confirmed = std::get<ConfirmedReceipt>(outcome);
    REQUIRE_FALSE(confirmed.replayed);
    REQUIRE(confirmed.receipt.state == CommandState::committed);
    REQUIRE(confirmed.receipt.result_version);
    REQUIRE(confirmed.receipt.result_version->head ==
            Sequence{seed.version.head.value + 1});
    require_evidence(confirmed.evidence);

    auto snapshot = task_snapshot(fixture->conn, world, seed.task);
    REQUIRE(snapshot.state == "terminal");
    REQUIRE(snapshot.generation == 2);
    REQUIRE(snapshot.attempt == 1);
    REQUIRE(!snapshot.claim_until);
    REQUIRE(snapshot.result_hex == hex_of(batch.result));
    REQUIRE(attempt_state(fixture->conn, world, seed.task, 1) ==
            std::optional<std::string>{"terminal"});
    REQUIRE(receipt_state(fixture->conn, result_command) == "committed");
    REQUIRE(head_field(fixture->conn, world, "head_seq") ==
            seed.version.head.value + 1);

    Args facts;
    facts.add_id(world.stream.tenant);
    facts.add_id(world.stream.stream);
    auto fact_row = run_params(fixture->conn,
        "SELECT count(*), min(seq), max(seq) FROM oly_cell.facts "
        "WHERE tenant_id = $1 AND stream_id = $2",
        facts);
    REQUIRE(i64_at(fact_row, 0, 0) == 1);
    REQUIRE(i64_at(fact_row, 0, 1) == seed.version.head.value + 1);
    REQUIRE(i64_at(fact_row, 0, 2) == seed.version.head.value + 1);

    // Replaying the same receipt is idempotent, while a stale generation is fenced.
    auto replay = fixture->store->install_result(batch, seed.task, Generation{2});
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(replay));
    REQUIRE(std::get<ConfirmedReceipt>(replay).replayed);

    auto stale_generation = fixture->store->install_result(batch, seed.task, Generation{1});
    REQUIRE(std::holds_alternative<NotCommitted>(stale_generation));
    REQUIRE(std::get<NotCommitted>(stale_generation).reason.code == "cell.stale_generation");
}
