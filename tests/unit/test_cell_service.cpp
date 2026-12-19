// OLY · cell_svc N1 vertical-slice integration tests. Real PostgreSQL only; without
// OLY_PG_DSN every integration case SKIPs explicitly. OLY_PG_SCHEMA_FILE locates the
// 0001 schema when the target database is fresh; cwd is an isolated test work dir.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <oly/cell_svc/cell_service.hpp>
#include <oly/core/ulid.hpp>

#include <catch2/catch_test_macros.hpp>

#include <libpq-fe.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::cell;
using namespace oly::cell_svc;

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

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.resize(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) bytes[i] = static_cast<std::byte>(text[i]);
    return bytes;
}

std::vector<std::byte> decode_hex_bytea(std::string_view text) {
    if (text.size() < 2 || text[0] != '\\' || (text[1] != 'x' && text[1] != 'X')) return {};
    const auto hex_digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<std::byte> bytes;
    bytes.reserve((text.size() - 2) / 2);
    for (std::size_t i = 2; i + 1 < text.size(); i += 2) {
        const int high = hex_digit(text[i]);
        const int low = hex_digit(text[i + 1]);
        REQUIRE(high >= 0);
        REQUIRE(low >= 0);
        bytes.push_back(static_cast<std::byte>((high << 4) | low));
    }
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

    auto schema = run_sql(conn, "SELECT 1 FROM pg_namespace WHERE nspname = 'oly_cell'");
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
        fixture->ids = std::make_unique<UlidFactory>();
        return fixture;
    }

    ~Fixture() {
        if (conn) PQfinish(conn);
    }

    template <typename Id>
    Id next_id() {
        return Id::from_bytes(ids->next().bytes());
    }

    // 分区所有权是跨租户全局的；重复运行的测试套件会在共享库里留下 active 甚至
    // sealed 分区。测试必须只拿未分配分区，不能依赖另一轮运行留下的生命周期阶段。
    StreamKey next_unassigned_stream() {
        for (int attempt = 0; attempt < 128; ++attempt) {
            const StreamKey candidate{next_id<TenantId>(), next_id<StreamId>()};
            Args query;
            query.add_i32(static_cast<std::int32_t>(partition_for(candidate).value));
            auto existing = run_params(
                conn, "SELECT 1 FROM oly_cell.partitions WHERE partition_id = $1", query);
            if (PQntuples(existing) == 0) return candidate;
        }
        FAIL("no unassigned test partition found");
        return StreamKey{};
    }

    CellServiceOptions service_options(std::int64_t now,
                                      std::optional<FixedPricingPolicy> pricing = std::nullopt) {
        CellServiceOptions options;
        options.store.connection_string = dsn;
        options.store.connect_timeout_seconds = 10;
        options.store.statement_timeout_ms = 30000;
        options.store.lock_timeout_ms = 5000;
        options.store.verify_schema = true;
        options.signing_key.generation = Generation{1};
        options.signing_key.secret.fill(std::byte{0x5a});
        options.signing_key.issue_from = UnixMillis{now - 86400000};
        options.signing_key.issue_until = UnixMillis{now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        options.fixed_pricing = std::move(pricing);
        return options;
    }

    std::unique_ptr<CellService> make_service(
        std::int64_t now, std::optional<FixedPricingPolicy> pricing = std::nullopt) {
        auto service = CellService::open(service_options(now, std::move(pricing)));
        if (!service) {
            FAIL("CellService::open failed: " << service.error().code << " / "
                                                << service.error().message);
        }
        return std::move(*service);
    }

    PGconn* conn{};
    std::string dsn;
    std::unique_ptr<UlidFactory> ids;
};

struct AuthoritySeed {
    CellId cell;
    OwnerEpoch epoch;
    std::int64_t now_ms{};
};

AuthoritySeed seed_authority(Fixture& fixture, const StreamKey& stream) {
    AuthoritySeed seed;
    seed.now_ms = db_now(fixture.conn);
    const PartitionId partition = partition_for(stream);

    Args query;
    query.add_i32(static_cast<std::int32_t>(partition.value));
    auto existing = run_params(
        fixture.conn,
        "SELECT cell_id, owner_epoch, phase::text FROM oly_cell.partitions "
        "WHERE partition_id = $1",
        query);
    if (PQntuples(existing) == 1) {
        auto decoded = decode_hex_bytea(text_at(existing, 0, 0));
        REQUIRE(decoded.size() == 16);
        Ulid::Bytes cell_bytes{};
        std::copy(decoded.begin(), decoded.end(), cell_bytes.begin());
        seed.cell = CellId::from_bytes(cell_bytes);
        seed.epoch = OwnerEpoch{i64_at(existing, 0, 1)};
        REQUIRE(text_at(existing, 0, 2) == "active");
    } else {
        seed.cell = fixture.next_id<CellId>();
        seed.epoch = OwnerEpoch{1};
        Args insert;
        insert.add_i32(static_cast<std::int32_t>(partition.value));
        insert.add_id(seed.cell);
        insert.add_i64(seed.epoch.value);
        run_params(fixture.conn,
                   "INSERT INTO oly_cell.partitions "
                   "(partition_id, mapping_version, hash_algorithm, partition_count, cell_id, "
                   "owner_epoch, phase) VALUES ($1, 1, 'fnv1a64-tenant-stream-v1', 65536, $2, $3, "
                   "'active')",
                   insert);
    }

    Args issuer;
    issuer.add_id(stream.tenant);
    issuer.add_i64(seed.now_ms - 86400000);
    issuer.add_i64(seed.now_ms + 86400000);
    run_params(fixture.conn,
               "INSERT INTO oly_cell.identity_issuers "
               "(tenant_id, generation, key_reference, issue_from_ms, issue_until_ms, "
               "max_window_ms, issuance_enabled) "
               "VALUES ($1, 1, 'test-key', $2, $3, 172800000, true)",
               issuer);
    return seed;
}

CreateStreamRequest make_create_request(Fixture& fixture, const AuthoritySeed& seed,
                                        const StreamKey& stream, PrincipalId creator,
                                        PrincipalId reader, PrincipalId revoked) {
    CreateStreamRequest request;
    request.stream = stream;
    request.creator = creator;
    request.owner_cell = seed.cell;
    request.owner_epoch = seed.epoch;
    request.initial_acl = {{creator, 255}, {reader, 1}, {revoked, 0}};
    request.command = fixture.next_id<CommandId>();
    request.current_state = bytes_of("world-state-0");
    request.state_schema = 1;
    request.genesis_kind = "world.created";
    request.genesis_payload = bytes_of("genesis");
    request.canonical_input = bytes_of("genesis");
    return request;
}

AppendMessageRequest make_append_request(Fixture& fixture, const StreamKey& stream,
                                         PrincipalId sender, std::string_view payload) {
    AppendMessageRequest request;
    request.stream = stream;
    request.sender = sender;
    request.command = fixture.next_id<CommandId>();
    request.required_permissions = write_permission;
    request.action = "message.send";
    request.kind = "message.sent";
    request.payload = bytes_of(payload);
    request.canonical_input = request.payload;
    return request;
}

ChangeMemberRequest make_member_request(Fixture& fixture, const StreamKey& stream,
                                         PrincipalId actor, PrincipalId member,
                                         std::uint64_t permissions) {
    ChangeMemberRequest request;
    request.stream = stream;
    request.actor = actor;
    request.member = member;
    request.permissions = permissions;
    request.command = fixture.next_id<CommandId>();
    return request;
}

std::int64_t head_field(PGconn* conn, const StreamKey& stream, const char* column) {
    Args args;
    args.add_id(stream.tenant);
    args.add_id(stream.stream);
    const std::string sql =
        "SELECT " + std::string(column) +
        " FROM oly_cell.stream_heads WHERE tenant_id = $1 AND stream_id = $2";
    auto result = run_params(conn, sql.c_str(), args);
    REQUIRE(PQntuples(result) == 1);
    return i64_at(result, 0, 0);
}

void require_member_commit(Fixture& fixture, const ChangeMemberRequest& request,
                           const AppendResult& committed) {
    Args args;
    args.add_id(request.stream.tenant);
    args.add_id(request.stream.stream);
    args.add_id(request.actor);
    args.add_id(request.command);
    args.add_id(request.member);
    auto rows = run_params(
        fixture.conn,
        "SELECT a.permissions, a.revision, h.head_seq, h.acl_revision, f.seq, "
        "r.result_head_seq, r.result_acl_revision, r.state::text, i.state::text, "
        "f.payload = r.result, f.payload = i.canonical_input, "
        "h.current_state, f.event_id "
        "FROM oly_cell.stream_heads h "
        "JOIN oly_cell.acl a USING (tenant_id, stream_id) "
        "JOIN oly_cell.facts f USING (tenant_id, stream_id) "
        "JOIN oly_cell.receipts r ON r.tenant_id = f.tenant_id AND r.stream_id = f.stream_id "
        "AND r.principal_id = f.origin_principal_id AND r.command_id = f.origin_command_id "
        "AND r.action = f.origin_action "
        "JOIN oly_cell.inbox i ON i.tenant_id = r.tenant_id AND i.stream_id = r.stream_id "
        "AND i.principal_id = r.principal_id AND i.command_id = r.command_id AND i.action = r.action "
        "WHERE h.tenant_id = $1 AND h.stream_id = $2 AND r.principal_id = $3 "
        "AND r.command_id = $4 AND a.principal_id = $5 "
        "AND r.action = 'member.change' AND f.kind = 'member.changed'",
        args);
    REQUIRE(PQntuples(rows) == 1);
    REQUIRE(i64_at(rows, 0, 0) == static_cast<std::int64_t>(request.permissions));
    REQUIRE(i64_at(rows, 0, 1) == committed.version.acl.value);
    REQUIRE(i64_at(rows, 0, 2) == committed.version.head.value);
    REQUIRE(i64_at(rows, 0, 3) == committed.version.acl.value);
    REQUIRE(i64_at(rows, 0, 4) == committed.version.head.value);
    REQUIRE(i64_at(rows, 0, 5) == committed.version.head.value);
    REQUIRE(i64_at(rows, 0, 6) == committed.version.acl.value);
    REQUIRE(text_at(rows, 0, 7) == "committed");
    REQUIRE(text_at(rows, 0, 8) == "committed");
    REQUIRE(text_at(rows, 0, 9) == "t");
    REQUIRE(text_at(rows, 0, 10) == "t");
    REQUIRE(decode_hex_bytea(text_at(rows, 0, 11)) == bytes_of("world-state-0"));
    REQUIRE(decode_hex_bytea(text_at(rows, 0, 12)) ==
            std::vector<std::byte>(request.command.bytes().begin(), request.command.bytes().end()));
    REQUIRE(committed.receipt.identity.key.command == request.command);
    REQUIRE(committed.receipt.identity.issued_at.value ==
            static_cast<std::int64_t>(Ulid::from_bytes(request.command.bytes()).timestamp_ms()));
    REQUIRE(committed.receipt.identity.admission_until.value ==
            committed.receipt.identity.issued_at.value + 60000);
    require_evidence(committed.evidence);
}

struct DeferredTrigger {
    PGconn* conn{};
    const char* name{};
    const char* function{};
    ~DeferredTrigger() {
        if (!conn) return;
        const std::string drop_trigger =
            "DROP TRIGGER IF EXISTS " + std::string(name) + " ON oly_cell.facts";
        PGresult* trigger = PQexec(conn, drop_trigger.c_str());
        if (trigger) PQclear(trigger);
        const std::string drop_function =
            "DROP FUNCTION IF EXISTS oly_cell." + std::string(function) + "()";
        PGresult* fn = PQexec(conn, drop_function.c_str());
        if (fn) PQclear(fn);
    }
};

void install_sleep_trigger(Fixture& fixture, DeferredTrigger& cleanup, double seconds) {
    run_sql(fixture.conn,
            ("CREATE OR REPLACE FUNCTION oly_cell." + std::string(cleanup.function) +
             "() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN PERFORM pg_sleep(" +
             std::to_string(seconds) + "); RETURN NULL; END $$")
                .c_str());
    run_sql(fixture.conn,
            ("CREATE CONSTRAINT TRIGGER " + std::string(cleanup.name) +
             " AFTER INSERT ON oly_cell.facts DEFERRABLE INITIALLY DEFERRED FOR EACH ROW "
             "EXECUTE FUNCTION oly_cell." + std::string(cleanup.function) + "()")
                .c_str());
}

FixedPricingPolicy fixed_policy(std::int64_t now) {
    return {{{UnixMillis{now - 86400000}, UnixMillis{now + 86400000},
              {"message.v1", "credit", 3}, {"member.v1", "credit", 5}}}};
}

void apply_admission_quota_schema(PGconn* conn) {
    const char* schema_file = std::getenv("OLY_PG_SCHEMA_FILE");
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    std::string directory = std::string(root && *root ? root : ".") + "/schema/";
    if (schema_file && *schema_file) {
        const std::string path = schema_file;
        directory = path.substr(0, path.find_last_of("/\\") + 1);
    }
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization",
                             "0006_task_result_journal", "0007_task_install_candidates",
                             "0008_task_candidate_prevention", "0009_task_candidate_successor_proposals",
                             "0010_task_candidate_successor_installation",
                             "0011_task_successor_recovery_index", "0012_admission_quota"}) {
        Args args;
        args.add(name);
        auto installed = run_params(conn, "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate=$1",
                                    args);
        if (PQntuples(installed) == 1) continue;
        const auto path = directory + name + ".sql";
        INFO("required migration: " << path);
        std::ifstream file(path, std::ios::binary);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        run_sql(conn, script.c_str());
    }
}

void seed_quota(Fixture& fixture, const StreamKey& stream, PrincipalId payer,
                std::int64_t limit) {
    Args args;
    args.add_id(stream.tenant);
    args.add_i32(static_cast<std::int32_t>(partition_for(stream).value));
    args.add_id(payer);
    args.add_i64(limit);
    run_params(fixture.conn,
               "INSERT INTO oly_cell.quota_accounts "
               "(tenant_id, partition_id, principal_id, unit, limit_amount) "
               "VALUES ($1, $2, $3, 'credit', $4)", args);
}

void require_quota(Fixture& fixture, const StreamKey& stream, PrincipalId payer,
                   std::int64_t used) {
    Args args;
    args.add_id(stream.tenant);
    args.add_i32(static_cast<std::int32_t>(partition_for(stream).value));
    args.add_id(payer);
    auto rows = run_params(fixture.conn,
                          "SELECT used_amount, reserved_amount FROM oly_cell.quota_accounts "
                          "WHERE tenant_id=$1 AND partition_id=$2 AND principal_id=$3 "
                          "AND unit='credit'", args);
    REQUIRE(PQntuples(rows) == 1);
    REQUIRE(i64_at(rows, 0, 0) == used);
    REQUIRE(i64_at(rows, 0, 1) == 0);
}

void require_charge_count(Fixture& fixture, const StreamKey& stream, std::int64_t count) {
    Args args;
    args.add_id(stream.tenant);
    args.add_id(stream.stream);
    auto rows = run_params(fixture.conn,
                          "SELECT count(*), count(*) FILTER (WHERE state='reserved') "
                          "FROM oly_cell.charge_reservations WHERE tenant_id=$1 AND stream_id=$2",
                          args);
    REQUIRE(i64_at(rows, 0, 0) == count);
    REQUIRE(i64_at(rows, 0, 1) == 0);
}

std::string require_fixed_charge(Fixture& fixture, const Receipt& receipt, std::int64_t cost) {
    const auto& key = receipt.identity.key;
    Args args;
    args.add_id(key.resource.tenant);
    args.add_id(key.resource.stream);
    args.add_id(key.principal);
    args.add(key.action);
    args.add_id(key.command);
    auto rows = run_params(fixture.conn,
                          "SELECT ticket_id, principal_id, unit, reserved_amount, actual_amount, "
                          "state::text, partition_id FROM oly_cell.charge_reservations "
                          "WHERE tenant_id=$1 AND stream_id=$2 AND origin_principal_id=$3 "
                          "AND origin_action=$4 AND origin_command_id=$5", args);
    REQUIRE(PQntuples(rows) == 1);
    REQUIRE(decode_hex_bytea(text_at(rows, 0, 1)) ==
            std::vector<std::byte>(key.principal.bytes().begin(), key.principal.bytes().end()));
    REQUIRE(text_at(rows, 0, 2) == "credit");
    REQUIRE(i64_at(rows, 0, 3) == cost);
    REQUIRE(i64_at(rows, 0, 4) == cost);
    REQUIRE(text_at(rows, 0, 5) == "settled");
    REQUIRE(i64_at(rows, 0, 6) == partition_for(key.resource).value);
    REQUIRE(decode_hex_bytea(text_at(rows, 0, 0)) !=
            std::vector<std::byte>(key.command.bytes().begin(), key.command.bytes().end()));
    return text_at(rows, 0, 0);
}

} // namespace

TEST_CASE("N1 fixed pricing rejects incomplete or mutable schedules before connecting",
          "[cell_svc][n1][pricing]") {
    Fixture fixture;
    constexpr std::int64_t now = 172800000;
    auto options = fixture.service_options(now, fixed_policy(now));
    options.store.connection_string = "not a valid DSN";
    auto& schedule = options.fixed_pricing->schedule;
    SECTION("explicit empty policy") { schedule.clear(); }
    SECTION("uncovered start") { ++schedule.front().from.value; }
    SECTION("uncovered exclusive end") { --schedule.back().until.value; }
    SECTION("negative start") { schedule.front().from.value = -1; }
    SECTION("empty window") { schedule.front().until = schedule.front().from; }
    SECTION("gap") {
        auto next = schedule.front();
        schedule.front().until = UnixMillis{now};
        next.from = UnixMillis{now + 1};
        schedule.push_back(next);
    }
    SECTION("overlap") {
        auto next = schedule.front();
        schedule.front().until = UnixMillis{now};
        next.from = UnixMillis{now - 1};
        schedule.push_back(next);
    }
    SECTION("missing operation rule") { schedule.front().change_member = {}; }
    SECTION("empty version") { schedule.front().append_message.version.clear(); }
    SECTION("zero cost") { schedule.front().append_message.cost = 0; }
    SECTION("negative cost") { schedule.front().change_member.cost = -1; }
    SECTION("empty unit") { schedule.front().append_message.unit.clear(); }
    SECTION("oversize unit") { schedule.front().append_message.unit.assign(65, 'x'); }
    SECTION("unit contains whitespace") { schedule.front().append_message.unit = "credit "; }
    SECTION("unit contains NUL") {
        schedule.front().append_message.unit = std::string("cr\0edit", 7);
    }
    SECTION("same version across operations has different price") {
        schedule.front().change_member.version = schedule.front().append_message.version;
    }
    SECTION("same version across operations has different unit") {
        schedule.front().change_member = schedule.front().append_message;
        schedule.front().change_member.unit = "other";
    }
    SECTION("historical version repriced in later window") {
        auto next = schedule.front();
        schedule.front().until = UnixMillis{now};
        next.from = UnixMillis{now};
        ++next.append_message.cost;
        schedule.push_back(next);
    }
    auto service = CellService::open(std::move(options));
    REQUIRE_FALSE(service);
    REQUIRE(service.error().code == "cell.invalid_pricing");
}

TEST_CASE("N1 fixed charges settle once and historical schedules survive reopen",
          "[cell_svc][n1][pricing][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto member = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto policy = fixed_policy(seed.now_ms);
    auto service = fixture->make_service(seed.now_ms, policy);
    auto create = make_create_request(*fixture, seed, stream, creator, reader, member);
    REQUIRE(std::holds_alternative<StreamGenesis>(service->create_stream(create)));
    require_charge_count(*fixture, stream, 0); // Genesis deliberately has no pricing rule.
    seed_quota(*fixture, stream, creator, 100);
    auto message = make_append_request(*fixture, stream, creator, "priced");
    auto member_change = make_member_request(*fixture, stream, creator, member, 3);
    auto appended = service->append_message(message);
    REQUIRE(std::holds_alternative<AppendResult>(appended));
    auto changed = service->change_member(member_change);
    REQUIRE(std::holds_alternative<AppendResult>(changed));
    const auto message_receipt = std::get<AppendResult>(appended).receipt;
    const auto member_receipt = std::get<AppendResult>(changed).receipt;
    const auto ticket = require_fixed_charge(*fixture, message_receipt, 3);
    REQUIRE(require_fixed_charge(*fixture, member_receipt, 5) != ticket);
    require_quota(*fixture, stream, creator, 8);
    CanonicalRequest legacy{1, {{"kind", bytes_of(message.kind)}, {"payload", message.payload}}};
    auto legacy_digest = digest_request(message_receipt.identity.key, legacy);
    REQUIRE(legacy_digest);
    REQUIRE(message_receipt.digest != *legacy_digest);

    auto same = service->append_message(message);
    REQUIRE(std::holds_alternative<AppendResult>(same));
    REQUIRE(std::get<AppendResult>(same).replayed);
    // Add a new immutable future window, preserving all historical rule material.
    const auto boundary = std::max(
        Ulid::from_bytes(message.command.bytes()).timestamp_ms(),
        Ulid::from_bytes(member_change.command.bytes()).timestamp_ms()) + 1000;
    auto future = policy.schedule.front();
    policy.schedule.front().until = UnixMillis{static_cast<std::int64_t>(boundary)};
    future.from = policy.schedule.front().until;
    future.append_message = {"message.v2", "credit", 7};
    future.change_member = {"member.v2", "credit", 11};
    policy.schedule.push_back(future);
    service.reset();
    service = fixture->make_service(seed.now_ms, policy);
    auto replay = service->append_message(message);
    REQUIRE(std::holds_alternative<AppendResult>(replay));
    REQUIRE(std::get<AppendResult>(replay).replayed);
    REQUIRE(std::get<AppendResult>(replay).receipt.digest == message_receipt.digest);
    REQUIRE(std::get<AppendResult>(replay).receipt.identity.authentication ==
            message_receipt.identity.authentication);
    REQUIRE(require_fixed_charge(*fixture, message_receipt, 3) == ticket);
    auto member_replay = service->change_member(member_change);
    REQUIRE(std::holds_alternative<AppendResult>(member_replay));
    REQUIRE(std::get<AppendResult>(member_replay).replayed);
    require_quota(*fixture, stream, creator, 8);

    // This intentionally violates trusted publication discipline across restarts. Persisted
    // fee intent still rejects the old key, even if a publisher reused a version identifier.
    for (int mutation = 0; mutation < 4; ++mutation) {
        auto changed_policy = policy;
        if (mutation == 0) ++changed_policy.schedule.front().append_message.cost;
        if (mutation == 1) changed_policy.schedule.front().append_message.unit = "other";
        if (mutation == 2) changed_policy.schedule.front().append_message.version = "message.repriced";
        std::optional<FixedPricingPolicy> config = changed_policy;
        if (mutation == 3) config.reset();
        auto repriced = fixture->make_service(seed.now_ms, config);
        auto conflict = repriced->append_message(message);
        REQUIRE(std::holds_alternative<NotCommitted>(conflict));
        REQUIRE(std::get<NotCommitted>(conflict).reason.code == "cell.identity_conflict");
    }
    require_quota(*fixture, stream, creator, 8);
    require_charge_count(*fixture, stream, 2);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 3);
}

TEST_CASE("N1 quota failures roll back message and member business commits",
          "[cell_svc][n1][pricing][atomic][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto member = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service = fixture->make_service(seed.now_ms, fixed_policy(seed.now_ms));
    auto create = make_create_request(*fixture, seed, stream, creator, reader, member);
    REQUIRE(std::holds_alternative<StreamGenesis>(service->create_stream(create)));
    bool missing = false;
    SECTION("quota missing") { missing = true; }
    SECTION("quota insufficient") {}
    const auto initial_acl = head_field(fixture->conn, stream, "acl_revision");
    if (!missing) seed_quota(*fixture, stream, creator, 2);
    auto message = make_append_request(*fixture, stream, creator, "cannot afford");
    auto member_change = make_member_request(*fixture, stream, creator, member, 3);
    for (const auto& outcome : {service->append_message(message), service->change_member(member_change)}) {
        REQUIRE(std::holds_alternative<NotCommitted>(outcome));
        REQUIRE(std::get<NotCommitted>(outcome).reason.code == "cell.quota_exhausted");
    }
    require_charge_count(*fixture, stream, 0);
    if (!missing) require_quota(*fixture, stream, creator, 0);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 1);
    REQUIRE(head_field(fixture->conn, stream, "acl_revision") == initial_acl);
    Args args;
    args.add_id(stream.tenant);
    args.add_id(stream.stream);
    args.add_id(member);
    auto state = run_params(fixture->conn,
        "SELECT (SELECT count(*) FROM oly_cell.facts WHERE tenant_id=$1 AND stream_id=$2), "
        "(SELECT count(*) FROM oly_cell.receipts WHERE tenant_id=$1 AND stream_id=$2 AND state='accepted'), "
        "(SELECT count(*) FROM oly_cell.inbox WHERE tenant_id=$1 AND stream_id=$2 AND state='accepted'), "
        "(SELECT permissions FROM oly_cell.acl WHERE tenant_id=$1 AND stream_id=$2 AND principal_id=$3), "
        "(SELECT current_state FROM oly_cell.stream_heads WHERE tenant_id=$1 AND stream_id=$2)", args);
    REQUIRE(i64_at(state, 0, 0) == 1);
    REQUIRE(i64_at(state, 0, 1) == 2);
    REQUIRE(i64_at(state, 0, 2) == 2);
    REQUIRE(i64_at(state, 0, 3) == 0);
    REQUIRE(decode_hex_bytea(text_at(state, 0, 4)) == create.current_state);
    // Admission has no quota promise; accepted work can commit after trusted funding.
    if (missing) {
        seed_quota(*fixture, stream, creator, 100);
    } else {
        Args fund;
        fund.add_id(stream.tenant);
        run_params(fixture->conn,
                   "UPDATE oly_cell.quota_accounts SET limit_amount=100 WHERE tenant_id=$1", fund);
    }
    REQUIRE(std::holds_alternative<AppendResult>(service->append_message(message)));
    REQUIRE(std::holds_alternative<AppendResult>(service->change_member(member_change)));
    require_quota(*fixture, stream, creator, 8);
    require_charge_count(*fixture, stream, 2);
}

TEST_CASE("N1 fixed charge failure holds admission until the funded command commits once",
          "[cell_svc][n1][pricing][admission_quota][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_admission_quota_schema(fixture->conn);
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto member = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service = fixture->make_service(seed.now_ms, fixed_policy(seed.now_ms));
    auto create = make_create_request(*fixture, seed, stream, creator, reader, member);
    REQUIRE(std::holds_alternative<StreamGenesis>(service->create_stream(create)));
    seed_quota(*fixture, stream, creator, 2); // A message costs 3 credits.
    Args account;
    account.add_id(stream.tenant);
    account.add_i32(static_cast<std::int32_t>(partition_for(stream).value));
    account.add_id(creator);
    auto inserted = run_params(fixture->conn,
        "INSERT INTO oly_cell.admission_accounts (tenant_id, partition_id, principal_id, max_pending) "
        "VALUES ($1, $2, $3, 1) RETURNING pending", account);
    REQUIRE(PQntuples(inserted) == 1);
    REQUIRE(i64_at(inserted, 0, 0) == 0);

    const auto message = make_append_request(*fixture, stream, creator, "fund later");
    const auto other = make_append_request(*fixture, stream, creator, "new command");
    Args commands;
    commands.add_id(stream.tenant);
    commands.add_id(stream.stream);
    commands.add_id(creator);
    commands.add_id(message.command);
    commands.add_id(other.command);
    const auto require_admission = [&](const char* state, std::int64_t pending) {
        auto rows = run_params(fixture->conn,
            "SELECT a.pending, r.admission_metered, r.state::text, i.state::text, "
            "(SELECT count(*) FROM oly_cell.receipts WHERE tenant_id=$1 AND stream_id=$2 AND command_id=$5), "
            "(SELECT count(*) FROM oly_cell.inbox WHERE tenant_id=$1 AND stream_id=$2 AND command_id=$5) "
            "FROM oly_cell.receipts r JOIN oly_cell.inbox i "
            "USING (tenant_id, stream_id, principal_id, action, command_id) "
            "JOIN oly_cell.admission_accounts a USING (tenant_id, partition_id, principal_id) "
            "WHERE r.tenant_id=$1 AND r.stream_id=$2 AND r.principal_id=$3 "
            "AND r.action='message.send' AND r.command_id=$4", commands);
        REQUIRE(PQntuples(rows) == 1);
        REQUIRE(i64_at(rows, 0, 0) == pending);
        REQUIRE(text_at(rows, 0, 1) == "t");
        REQUIRE(text_at(rows, 0, 2) == state);
        REQUIRE(text_at(rows, 0, 3) == state);
        REQUIRE(i64_at(rows, 0, 4) == 0);
        REQUIRE(i64_at(rows, 0, 5) == 0);
    };

    auto failed = service->append_message(message);
    REQUIRE(std::holds_alternative<NotCommitted>(failed));
    REQUIRE(std::get<NotCommitted>(failed).reason.code == "cell.quota_exhausted");
    require_admission("accepted", 1);
    require_quota(*fixture, stream, creator, 0);
    require_charge_count(*fixture, stream, 0);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 1);

    // Fund both messages so only the occupied admission slot can block the new key.
    run_params(fixture->conn,
        "UPDATE oly_cell.quota_accounts SET limit_amount=100 "
        "WHERE tenant_id=$1 AND partition_id=$2 AND principal_id=$3 AND unit='credit'", account);
    auto denied = service->append_message(other);
    REQUIRE(std::holds_alternative<NotCommitted>(denied));
    REQUIRE(std::get<NotCommitted>(denied).reason.code == "cell.admission_quota_exhausted");
    require_admission("accepted", 1);
    require_quota(*fixture, stream, creator, 0);
    require_charge_count(*fixture, stream, 0);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 1);

    auto retried = service->append_message(message);
    REQUIRE(std::holds_alternative<AppendResult>(retried));
    const auto& committed = std::get<AppendResult>(retried);
    REQUIRE(committed.receipt.identity.key.command == message.command);
    REQUIRE(committed.receipt.state == CommandState::committed);
    const auto ticket = require_fixed_charge(*fixture, committed.receipt, 3);
    require_admission("committed", 0);
    require_quota(*fixture, stream, creator, 3);
    require_charge_count(*fixture, stream, 1);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 2);

    auto replay = service->append_message(message);
    REQUIRE(std::holds_alternative<AppendResult>(replay));
    const auto& repeated = std::get<AppendResult>(replay);
    REQUIRE(repeated.replayed);
    REQUIRE(require_fixed_charge(*fixture, repeated.receipt, 3) == ticket);
    require_admission("committed", 0);
    require_quota(*fixture, stream, creator, 3);
    require_charge_count(*fixture, stream, 1);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 2);
}

TEST_CASE("N1 priced actions and current ACL cannot bypass or incur unauthorized fees",
          "[cell_svc][n1][pricing][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto member = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service = fixture->make_service(seed.now_ms, fixed_policy(seed.now_ms));
    auto create = make_create_request(*fixture, seed, stream, creator, reader, member);
    REQUIRE(std::holds_alternative<StreamGenesis>(service->create_stream(create)));
    seed_quota(*fixture, stream, creator, 100);
    seed_quota(*fixture, stream, reader, 100);
    auto message = make_append_request(*fixture, stream, creator, "action bypass");
    for (const auto* action : {"stream.genesis", "member.change", "free.action"}) {
        message.action = action;
        auto denied = service->append_message(message);
        REQUIRE(std::holds_alternative<NotCommitted>(denied));
        REQUIRE(std::get<NotCommitted>(denied).reason.code == "cell.invalid_action");
    }
    message.action = message_send_action;
    message.sender = reader;
    auto denied_message = service->append_message(message);
    auto denied_member = service->change_member(make_member_request(*fixture, stream, reader, member, 3));
    for (const auto& denied : {denied_message, denied_member}) {
        REQUIRE(std::holds_alternative<NotCommitted>(denied));
        REQUIRE(std::get<NotCommitted>(denied).reason.code == "cell.permission_denied");
    }
    require_quota(*fixture, stream, creator, 0);
    require_quota(*fixture, stream, reader, 0);
    require_charge_count(*fixture, stream, 0);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 1);
    Args args;
    args.add_id(stream.tenant);
    auto receipts = run_params(fixture->conn,
        "SELECT count(*) FROM oly_cell.receipts WHERE tenant_id=$1", args);
    REQUIRE(i64_at(receipts, 0, 0) == 1);
    message.sender = creator;
    auto success = service->append_message(message);
    REQUIRE(std::holds_alternative<AppendResult>(success));
    require_fixed_charge(*fixture, std::get<AppendResult>(success).receipt, 3);
    require_quota(*fixture, stream, creator, 3);
    require_quota(*fixture, stream, reader, 0);
}

TEST_CASE("N1 independent services cannot spend the last quota twice",
          "[cell_svc][n1][pricing][concurrent][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto member = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    const auto policy = fixed_policy(seed.now_ms);
    auto service_a = fixture->make_service(seed.now_ms, policy);
    auto service_b = fixture->make_service(seed.now_ms, policy);
    REQUIRE(std::holds_alternative<StreamGenesis>(service_a->create_stream(
        make_create_request(*fixture, seed, stream, creator, reader, member))));
    seed_quota(*fixture, stream, creator, 3);
    auto request_a = make_append_request(*fixture, stream, creator, "last credit a");
    auto request_b = make_append_request(*fixture, stream, creator, "last credit b");
    AppendOutcome outcome_a = NotCommitted{err("test.unset")};
    AppendOutcome outcome_b = NotCommitted{err("test.unset")};
    std::atomic<int> ready{0};
    std::atomic<bool> start{false};
    std::thread writer_a([&] {
        ++ready;
        while (!start.load()) std::this_thread::yield();
        outcome_a = service_a->append_message(request_a);
    });
    std::thread writer_b([&] {
        ++ready;
        while (!start.load()) std::this_thread::yield();
        outcome_b = service_b->append_message(request_b);
    });
    while (ready.load() != 2) std::this_thread::yield();
    start = true;
    writer_a.join();
    writer_b.join();
    REQUIRE(static_cast<int>(std::holds_alternative<AppendResult>(outcome_a)) +
            static_cast<int>(std::holds_alternative<AppendResult>(outcome_b)) == 1);
    const auto& failed = std::holds_alternative<NotCommitted>(outcome_a) ? outcome_a : outcome_b;
    REQUIRE(std::holds_alternative<NotCommitted>(failed));
    REQUIRE(std::get<NotCommitted>(failed).reason.code == "cell.quota_exhausted");
    require_quota(*fixture, stream, creator, 3);
    require_charge_count(*fixture, stream, 1);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 2);
    const auto& winner = std::holds_alternative<AppendResult>(outcome_a) ? request_a : request_b;
    auto replay = service_b->append_message(winner);
    REQUIRE(std::holds_alternative<AppendResult>(replay));
    REQUIRE(std::get<AppendResult>(replay).replayed);
    require_quota(*fixture, stream, creator, 3);
}

TEST_CASE("N1 fixed pricing selects ULID window boundaries and scopes tickets beyond command",
          "[cell_svc][n1][pricing][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const auto command = fixture->next_id<CommandId>();
    const auto boundary = static_cast<std::int64_t>(Ulid::from_bytes(command.bytes()).timestamp_ms());
    std::string first_ticket;
    for (int scope = 0; scope < 2; ++scope) {
        // The exact command ULID is deliberately reused across different authenticated scopes.
        const StreamKey stream = fixture->next_unassigned_stream();
        const auto creator = fixture->next_id<PrincipalId>();
        const auto reader = fixture->next_id<PrincipalId>();
        const auto member = fixture->next_id<PrincipalId>();
        const auto seed = seed_authority(*fixture, stream);
        auto policy = fixed_policy(seed.now_ms);
        auto later = policy.schedule.front();
        policy.schedule.front().until = UnixMillis{boundary};
        later.from = UnixMillis{boundary};
        later.append_message = {"message.v2", "credit", 7};
        policy.schedule.push_back(later);
        auto service = fixture->make_service(seed.now_ms, policy);
        REQUIRE(std::holds_alternative<StreamGenesis>(service->create_stream(
            make_create_request(*fixture, seed, stream, creator, reader, member))));
        seed_quota(*fixture, stream, creator, 100);
        auto message = make_append_request(*fixture, stream, creator, "boundary");
        message.command = command;
        auto at_boundary = service->append_message(message);
        REQUIRE(std::holds_alternative<AppendResult>(at_boundary));
        const auto ticket = require_fixed_charge(*fixture, std::get<AppendResult>(at_boundary).receipt, 7);
        if (scope == 0) first_ticket = ticket;
        else REQUIRE(ticket != first_ticket);
        // One millisecond before the same boundary selects the historical rule even though
        // the service was opened with the later rule already present.
        auto older_bytes = command.bytes();
        const auto older_time = static_cast<std::uint64_t>(boundary - 1);
        for (std::size_t i = 0; i < 6; ++i) {
            older_bytes[i] = static_cast<std::byte>((older_time >> ((5 - i) * 8)) & 0xffu);
        }
        message.command = CommandId::from_bytes(older_bytes);
        auto older = service->append_message(message);
        REQUIRE(std::holds_alternative<AppendResult>(older));
        require_fixed_charge(*fixture, std::get<AppendResult>(older).receipt, 3);
        require_quota(*fixture, stream, creator, 10);
        require_charge_count(*fixture, stream, 2);
    }
}

TEST_CASE("N1 disabled pricing preserves legacy digest and enabling refuses an old key",
          "[cell_svc][n1][pricing][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto member = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service = fixture->make_service(seed.now_ms);
    REQUIRE(std::holds_alternative<StreamGenesis>(service->create_stream(
        make_create_request(*fixture, seed, stream, creator, reader, member))));
    auto message = make_append_request(*fixture, stream, creator, "legacy digest");
    auto original = service->append_message(message);
    REQUIRE(std::holds_alternative<AppendResult>(original));
    const auto receipt = std::get<AppendResult>(original).receipt;
    CanonicalRequest legacy{1, {{"kind", bytes_of(message.kind)}, {"payload", message.payload}}};
    auto digest = digest_request(receipt.identity.key, legacy);
    REQUIRE(digest);
    REQUIRE(receipt.digest == *digest);
    service.reset();
    service = fixture->make_service(seed.now_ms, fixed_policy(seed.now_ms));
    auto conflict = service->append_message(message);
    REQUIRE(std::holds_alternative<NotCommitted>(conflict));
    REQUIRE(std::get<NotCommitted>(conflict).reason.code == "cell.identity_conflict");
    require_charge_count(*fixture, stream, 0);
    service.reset();
    service = fixture->make_service(seed.now_ms);
    message.command = fixture->next_id<CommandId>();
    message.action = "legacy.custom";
    REQUIRE(std::holds_alternative<AppendResult>(service->append_message(message)));
    require_charge_count(*fixture, stream, 0);
}

TEST_CASE("N1 create world is idempotent and append is same-key idempotent",
          "[cell_svc][n1][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const PrincipalId creator = fixture->next_id<PrincipalId>();
    const PrincipalId reader = fixture->next_id<PrincipalId>();
    const PrincipalId revoked = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service = fixture->make_service(seed.now_ms);

    auto create = make_create_request(*fixture, seed, stream, creator, reader, revoked);
    auto genesis = service->create_stream(create);
    REQUIRE(std::holds_alternative<StreamGenesis>(genesis));
    const auto& world = std::get<StreamGenesis>(genesis);
    REQUIRE_FALSE(world.replayed);
    REQUIRE(world.version.head == Sequence{1});
    REQUIRE(world.version.state == Revision{1});
    REQUIRE(world.version.policy == Revision{0});
    REQUIRE(world.version.acl == Revision{1});
    REQUIRE(world.receipt.state == CommandState::committed);
    REQUIRE(world.receipt.result_version);
    REQUIRE(*world.receipt.result_version == world.version);
    require_evidence(world.evidence);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 1);

    auto replay = service->create_stream(create);
    REQUIRE(std::holds_alternative<StreamGenesis>(replay));
    REQUIRE(std::get<StreamGenesis>(replay).replayed);
    REQUIRE(std::get<StreamGenesis>(replay).version == world.version);

    auto other_create = create;
    other_create.command = fixture->next_id<CommandId>();
    auto overwrite = service->create_stream(other_create);
    REQUIRE(std::holds_alternative<NotCommitted>(overwrite));
    REQUIRE(std::get<NotCommitted>(overwrite).reason.code == "cell.stream_exists");
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 1);

    auto first_append = make_append_request(*fixture, stream, creator, "hello-1");
    auto appended = service->append_message(first_append);
    REQUIRE(std::holds_alternative<AppendResult>(appended));
    const auto& message = std::get<AppendResult>(appended);
    REQUIRE(message.receipt.state == CommandState::committed);
    REQUIRE(message.version.head == Sequence{2});
    REQUIRE(message.version.state == Revision{1});
    REQUIRE(message.version.policy == Revision{0});
    REQUIRE(message.version.acl == Revision{1});
    REQUIRE(message.attempts == 1);
    REQUIRE_FALSE(message.replayed);
    require_evidence(message.evidence);

    auto duplicate = service->append_message(first_append);
    REQUIRE(std::holds_alternative<AppendResult>(duplicate));
    const auto& replayed = std::get<AppendResult>(duplicate);
    REQUIRE(replayed.replayed);
    REQUIRE(replayed.version == message.version);
    REQUIRE(replayed.receipt.terminal_at == message.receipt.terminal_at);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 2);

    auto second_append = make_append_request(*fixture, stream, creator, "hello-2");
    auto second = service->append_message(second_append);
    REQUIRE(std::holds_alternative<AppendResult>(second));
    REQUIRE(std::get<AppendResult>(second).version.head == Sequence{3});

    auto receipt = service->get_receipt(message.receipt.identity, reader);
    REQUIRE(receipt);
    REQUIRE(receipt->observation == ReceiptObservation::found);
    REQUIRE(receipt->receipt);
    REQUIRE(receipt->receipt->state == CommandState::committed);
    REQUIRE(receipt->evidence);
    require_evidence(*receipt->evidence);

    // 写权限属于 creator；reader 只有读位（ACL=1），不能要求 write_permission。
    auto authority = service->authority(stream, creator, write_permission);
    REQUIRE(authority);
    REQUIRE(authority->snapshot.version.head == Sequence{3});

    HistoryPageRequest history;
    history.stream = stream;
    history.reader = reader;
    history.after = Sequence{0};
    history.max_events = 2;
    history.max_bytes = 4096;
    history.required = Durability::local_flush;
    auto first_page = service->get_history(history);
    REQUIRE(first_page);
    REQUIRE(first_page->facts.size() == 2);
    REQUIRE(first_page->upper_bound == Sequence{3});
    REQUIRE(first_page->more);
    REQUIRE(first_page->facts[0].sequence == Sequence{1});
    REQUIRE(first_page->facts[0].data.kind == "world.created");
    REQUIRE(first_page->facts[1].sequence == Sequence{2});
    REQUIRE(first_page->facts[1].data.kind == "message.sent");
    require_evidence(first_page->evidence);

    HistoryPageRequest next_page = history;
    next_page.after = first_page->facts.back().sequence;
    next_page.through = first_page->upper_bound;
    auto second_page = service->get_history(next_page);
    REQUIRE(second_page);
    REQUIRE(second_page->facts.size() == 1);
    REQUIRE(second_page->facts[0].sequence == Sequence{3});
    REQUIRE_FALSE(second_page->more);
    REQUIRE(second_page->upper_bound == Sequence{3});
}

TEST_CASE("N1 current ACL revocation denies history, receipts and new appends",
          "[cell_svc][n1][acl][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const PrincipalId creator = fixture->next_id<PrincipalId>();
    const PrincipalId reader = fixture->next_id<PrincipalId>();
    const PrincipalId revoked = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service = fixture->make_service(seed.now_ms);
    auto create = make_create_request(*fixture, seed, stream, creator, reader, revoked);
    auto genesis = service->create_stream(create);
    REQUIRE(std::holds_alternative<StreamGenesis>(genesis));

    auto append = make_append_request(*fixture, stream, creator, "before-revoke");
    auto appended = service->append_message(append);
    REQUIRE(std::holds_alternative<AppendResult>(appended));
    const auto& message = std::get<AppendResult>(appended);

    auto revoke_reader = service->change_member(
        make_member_request(*fixture, stream, creator, reader, 0));
    REQUIRE(std::holds_alternative<AppendResult>(revoke_reader));
    REQUIRE(std::get<AppendResult>(revoke_reader).version.acl == Revision{2});
    HistoryPageRequest history;
    history.stream = stream;
    history.reader = reader;
    history.after = Sequence{0};
    history.max_events = 8;
    history.max_bytes = 4096;
    auto denied_history = service->get_history(history);
    REQUIRE_FALSE(denied_history);
    REQUIRE(denied_history.error().code == "cell.permission_denied");

    auto denied_receipt = service->get_receipt(message.receipt.identity, reader);
    REQUIRE_FALSE(denied_receipt);
    REQUIRE(denied_receipt.error().code == "cell.permission_denied");

    auto revoke_creator = service->change_member(
        make_member_request(*fixture, stream, creator, creator, 0));
    REQUIRE(std::holds_alternative<AppendResult>(revoke_creator));
    REQUIRE(std::get<AppendResult>(revoke_creator).version.acl == Revision{3});
    auto denied_append =
        service->append_message(make_append_request(*fixture, stream, creator, "after-revoke"));
    REQUIRE(std::holds_alternative<NotCommitted>(denied_append));
    REQUIRE(std::get<NotCommitted>(denied_append).reason.code == "cell.permission_denied");
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 4);

    auto denied_replay = service->append_message(append);
    REQUIRE(std::holds_alternative<NotCommitted>(denied_replay));
    REQUIRE(std::get<NotCommitted>(denied_replay).reason.code == "cell.permission_denied");
    auto denied_change = service->change_member(
        make_member_request(*fixture, stream, creator, creator, 255));
    REQUIRE(std::holds_alternative<NotCommitted>(denied_change));
    REQUIRE(std::get<NotCommitted>(denied_change).reason.code == "cell.permission_denied");

    // The creator can still read its own old receipt; the read path is ACL-based, not
    // historical membership, so after the revoke this is also refused.
    auto self_receipt = service->get_receipt(message.receipt.identity, creator);
    REQUIRE_FALSE(self_receipt);
    REQUIRE(self_receipt.error().code == "cell.permission_denied");
}

TEST_CASE("N1 member changes atomically persist ACL fact and receipt with same-key replay",
          "[cell_svc][n1][member][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto member = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service = fixture->make_service(seed.now_ms);
    auto create = make_create_request(*fixture, seed, stream, creator, reader, member);
    REQUIRE(std::holds_alternative<StreamGenesis>(service->create_stream(create)));

    const auto grant = make_member_request(*fixture, stream, creator, member, 3);
    auto changed = service->change_member(grant);
    REQUIRE(std::holds_alternative<AppendResult>(changed));
    const auto committed = std::get<AppendResult>(changed);
    REQUIRE_FALSE(committed.replayed);
    REQUIRE(committed.version.head == Sequence{2});
    REQUIRE(committed.version.acl == Revision{2});
    REQUIRE(committed.version.state == Revision{1});
    REQUIRE(committed.version.policy == Revision{0});
    require_member_commit(*fixture, grant, committed);
    REQUIRE(service->authority(stream, member, write_permission));

    // Reopening keeps the command identity, original window and result stable.
    service = fixture->make_service(seed.now_ms);
    auto replay = service->change_member(grant);
    REQUIRE(std::holds_alternative<AppendResult>(replay));
    const auto& original = std::get<AppendResult>(replay);
    REQUIRE(original.replayed);
    REQUIRE(original.version == committed.version);
    REQUIRE(original.receipt.identity.authentication == committed.receipt.identity.authentication);
    REQUIRE(original.receipt.terminal_at == committed.receipt.terminal_at);
    REQUIRE(original.receipt.digest == committed.receipt.digest);

    auto conflicting = grant;
    conflicting.permissions = 1;
    auto conflict = service->change_member(conflicting);
    REQUIRE(std::holds_alternative<NotCommitted>(conflict));
    REQUIRE(std::get<NotCommitted>(conflict).reason.code == "cell.identity_conflict");
    conflicting = grant;
    conflicting.member = reader;
    conflict = service->change_member(conflicting);
    REQUIRE(std::holds_alternative<NotCommitted>(conflict));
    REQUIRE(std::get<NotCommitted>(conflict).reason.code == "cell.identity_conflict");
    require_member_commit(*fixture, grant, committed);

    auto written = service->append_message(make_append_request(*fixture, stream, member, "allowed"));
    REQUIRE(std::holds_alternative<AppendResult>(written));
    const auto revoke = make_member_request(*fixture, stream, creator, member, 0);
    auto revoked = service->change_member(revoke);
    REQUIRE(std::holds_alternative<AppendResult>(revoked));
    require_member_commit(*fixture, revoke, std::get<AppendResult>(revoked));
    auto denied_write = service->append_message(make_append_request(*fixture, stream, member, "denied"));
    REQUIRE(std::holds_alternative<NotCommitted>(denied_write));
    REQUIRE(std::get<NotCommitted>(denied_write).reason.code == "cell.permission_denied");
    HistoryPageRequest history;
    history.stream = stream;
    history.reader = member;
    history.max_events = 8;
    history.max_bytes = 4096;
    auto denied_history = service->get_history(history);
    REQUIRE_FALSE(denied_history);
    REQUIRE(denied_history.error().code == "cell.permission_denied");
    auto denied_receipt = service->get_receipt(committed.receipt.identity, member);
    REQUIRE_FALSE(denied_receipt);
    REQUIRE(denied_receipt.error().code == "cell.permission_denied");
}

TEST_CASE("N1 member authority cannot be self-granted or lowered by service callers",
          "[cell_svc][n1][member][acl][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto member = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service = fixture->make_service(seed.now_ms);
    auto create = make_create_request(*fixture, seed, stream, creator, reader, member);
    create.initial_acl = {{creator, member_manage_permission}, {reader, 1}, {member, 3}};
    REQUIRE(std::holds_alternative<StreamGenesis>(service->create_stream(create)));

    for (const auto actor : {reader, member}) {
        auto self_grant = service->change_member(
            make_member_request(*fixture, stream, actor, actor, 255));
        REQUIRE(std::holds_alternative<NotCommitted>(self_grant));
        REQUIRE(std::get<NotCommitted>(self_grant).reason.code == "cell.permission_denied");
    }
    auto lowered_write = make_append_request(*fixture, stream, reader, "cannot lower write mask");
    lowered_write.required_permissions = 1;
    auto denied = service->append_message(lowered_write);
    REQUIRE(std::holds_alternative<NotCommitted>(denied));
    REQUIRE(std::get<NotCommitted>(denied).reason.code == "cell.permission_denied");
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 1);

    auto invalid = make_member_request(*fixture, stream, creator, member, 3);
    invalid.command = CommandId{};
    REQUIRE(std::holds_alternative<NotCommitted>(service->change_member(invalid)));
    invalid.command = fixture->next_id<CommandId>();
    invalid.permissions = 1ull << 63;
    REQUIRE(std::holds_alternative<NotCommitted>(service->change_member(invalid)));

    // A manager with mask 4 needs no message-write bit to change members.
    const auto grant = make_member_request(*fixture, stream, creator, member, 7);
    auto granted = service->change_member(grant);
    REQUIRE(std::holds_alternative<AppendResult>(granted));
    const auto revocation = make_member_request(*fixture, stream, creator, creator, 1);
    REQUIRE(std::holds_alternative<AppendResult>(service->change_member(revocation)));
    // Still readable, but the current management authority is gone, even for an old key.
    auto denied_replay = service->change_member(grant);
    REQUIRE(std::holds_alternative<NotCommitted>(denied_replay));
    REQUIRE(std::get<NotCommitted>(denied_replay).reason.code == "cell.permission_denied");
    auto denied_manage = service->change_member(
        make_member_request(*fixture, stream, creator, creator, 255));
    REQUIRE(std::holds_alternative<NotCommitted>(denied_manage));
    REQUIRE(std::get<NotCommitted>(denied_manage).reason.code == "cell.permission_denied");
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 3);
    REQUIRE(head_field(fixture->conn, stream, "acl_revision") == 3);
}

TEST_CASE("N1 history and receipts require read bit independently of write and management",
          "[cell_svc][n1][member][acl][read_bit][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    REQUIRE(read_permission == 1);
    REQUIRE(message_write_permission == 2);
    REQUIRE(member_manage_permission == 4);
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto member = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service = fixture->make_service(seed.now_ms);
    auto create = make_create_request(*fixture, seed, stream, creator, reader, member);
    create.initial_acl = {{creator, 255}, {reader, 0}, {member, 0}};
    REQUIRE(std::holds_alternative<StreamGenesis>(service->create_stream(create)));
    const auto message = make_append_request(*fixture, stream, creator, "read-bit-protected");
    auto appended = service->append_message(message);
    REQUIRE(std::holds_alternative<AppendResult>(appended));
    const auto identity = std::get<AppendResult>(appended).receipt.identity;
    HistoryPageRequest history;
    history.stream = stream;
    history.reader = reader;
    history.after = Sequence{0};
    history.max_events = 32;
    history.max_bytes = 16384;

    for (const auto permissions : {message_write_permission, member_manage_permission}) {
        CAPTURE(permissions);
        REQUIRE(std::holds_alternative<AppendResult>(service->change_member(
            make_member_request(*fixture, stream, creator, reader, permissions))));
        auto authority = service->authority(stream, reader, permissions);
        REQUIRE(authority);
        REQUIRE(authority->snapshot.permissions == permissions);
        auto denied_read_authority = service->authority(stream, reader, read_permission);
        REQUIRE_FALSE(denied_read_authority);
        REQUIRE(denied_read_authority.error().code == "cell.permission_denied");

        const auto require_reads_denied = [&] {
            auto denied_history = service->get_history(history);
            REQUIRE_FALSE(denied_history);
            REQUIRE(denied_history.error().code == "cell.permission_denied");
            auto denied_receipt = service->get_receipt(identity, reader);
            REQUIRE_FALSE(denied_receipt);
            REQUIRE(denied_receipt.error().code == "cell.permission_denied");
        };
        require_reads_denied();
        if (permissions == message_write_permission) {
            auto written = service->append_message(
                make_append_request(*fixture, stream, reader, "write without read"));
            REQUIRE(std::holds_alternative<AppendResult>(written));
        } else {
            auto managed = service->change_member(
                make_member_request(*fixture, stream, reader, member, read_permission));
            REQUIRE(std::holds_alternative<AppendResult>(managed));
            REQUIRE(service->authority(stream, member, read_permission));
        }
        // Performing an authorized mutation does not implicitly grant read access.
        require_reads_denied();
        REQUIRE(std::holds_alternative<AppendResult>(service->change_member(
            make_member_request(*fixture, stream, creator, reader, read_permission))));
        auto readable = service->authority(stream, reader, read_permission);
        REQUIRE(readable);
        REQUIRE(readable->snapshot.permissions == read_permission);
        auto page = service->get_history(history);
        REQUIRE(page);
        REQUIRE(page->facts.size() >= 2);
        REQUIRE(page->facts[1].data.payload == message.payload);
        auto receipt = service->get_receipt(identity, reader);
        REQUIRE(receipt);
        REQUIRE(receipt->observation == ReceiptObservation::found);
        REQUIRE(receipt->receipt);
        REQUIRE(receipt->receipt->identity.key == identity.key);
        REQUIRE(receipt->receipt->state == CommandState::committed);
    }
}

TEST_CASE("N1 append and member change retry stale versions with a concurrent writer",
          "[cell_svc][n1][member][retry][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const PrincipalId creator = fixture->next_id<PrincipalId>();
    const PrincipalId reader = fixture->next_id<PrincipalId>();
    const PrincipalId revoked = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service_a = fixture->make_service(seed.now_ms);
    auto service_b = fixture->make_service(seed.now_ms);
    auto create = make_create_request(*fixture, seed, stream, creator, reader, revoked);
    auto genesis = service_a->create_stream(create);
    REQUIRE(std::holds_alternative<StreamGenesis>(genesis));

    DeferredTrigger cleanup{fixture->conn, "test_append_sleep", "test_append_sleep"};
    install_sleep_trigger(*fixture, cleanup, 1.0);

    bool member_change = false;
    SECTION("concurrent message append") {}
    SECTION("concurrent member change") { member_change = true; }
    auto request_a = make_append_request(*fixture, stream, creator, "concurrent-a");
    auto request_b = make_member_request(*fixture, stream, creator, revoked, 3);
    auto message_b = make_append_request(*fixture, stream, creator, "concurrent-b");
    std::variant<AppendResult, NotCommitted, UnknownCommit> outcome_a =
        NotCommitted{err("cell.test_unset", "outcome not set")};

    std::thread writer([&] { outcome_a = service_a->append_message(request_a); });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    auto outcome_b = member_change ? service_b->change_member(request_b) :
                                     service_b->append_message(message_b);
    writer.join();

    REQUIRE(std::holds_alternative<AppendResult>(outcome_a));
    REQUIRE(std::holds_alternative<AppendResult>(outcome_b));
    const auto& appended_a = std::get<AppendResult>(outcome_a);
    const auto& appended_b = std::get<AppendResult>(outcome_b);
    REQUIRE(appended_a.receipt.state == CommandState::committed);
    REQUIRE(appended_b.receipt.state == CommandState::committed);
    REQUIRE(appended_a.attempts <= 3);
    REQUIRE(appended_b.attempts <= 3);
    const bool retried = appended_a.attempts >= 2 || appended_b.attempts >= 2;
    REQUIRE(retried);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 3);

    HistoryPageRequest history;
    history.stream = stream;
    history.reader = reader;
    history.after = Sequence{0};
    history.max_events = 8;
    history.max_bytes = 4096;
    auto page = service_a->get_history(history);
    REQUIRE(page);
    REQUIRE(page->facts.size() == 3);
    const bool saw_a = page->facts[1].data.payload == request_a.payload ||
                       page->facts[2].data.payload == request_a.payload;
    const bool saw_b = member_change ?
        (page->facts[1].data.kind == default_member_changed_kind ||
         page->facts[2].data.kind == default_member_changed_kind) :
        (page->facts[1].data.payload == message_b.payload ||
         page->facts[2].data.payload == message_b.payload);
    REQUIRE(saw_a);
    REQUIRE(saw_b);
    if (member_change) {
        REQUIRE(appended_b.attempts >= 2);
        require_member_commit(*fixture, request_b, appended_b);
        auto replay = service_b->change_member(request_b);
        REQUIRE(std::holds_alternative<AppendResult>(replay));
        REQUIRE(std::get<AppendResult>(replay).replayed);
        REQUIRE(std::get<AppendResult>(replay).receipt.identity.authentication ==
                appended_b.receipt.identity.authentication);
    }
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 3);
}

TEST_CASE("N1 member commit failure leaves no partial fact ACL head or terminal receipt",
          "[cell_svc][n1][member][atomic][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto member = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service = fixture->make_service(seed.now_ms);
    auto create = make_create_request(*fixture, seed, stream, creator, reader, member);
    REQUIRE(std::holds_alternative<StreamGenesis>(service->create_stream(create)));
    const auto request = make_member_request(*fixture, stream, creator, member, 3);
    {
        DeferredTrigger cleanup{fixture->conn, "test_member_abort", "test_member_abort"};
        run_sql(fixture->conn,
                "CREATE OR REPLACE FUNCTION oly_cell.test_member_abort() RETURNS trigger "
                "LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'test member rollback'; END $$");
        run_sql(fixture->conn,
                "CREATE CONSTRAINT TRIGGER test_member_abort AFTER INSERT ON oly_cell.facts "
                "DEFERRABLE INITIALLY DEFERRED FOR EACH ROW "
                "EXECUTE FUNCTION oly_cell.test_member_abort()");
        auto failed = service->change_member(request);
        REQUIRE(std::holds_alternative<NotCommitted>(failed));
        REQUIRE(head_field(fixture->conn, stream, "head_seq") == 1);
        REQUIRE(head_field(fixture->conn, stream, "acl_revision") == 1);
        auto denied = service->authority(stream, member, write_permission);
        REQUIRE_FALSE(denied);
        REQUIRE(denied.error().code == "cell.permission_denied");
        Args args;
        args.add_id(stream.tenant);
        args.add_id(stream.stream);
        args.add_id(request.command);
        args.add_id(member);
        auto rows = run_params(
            fixture->conn,
            "SELECT r.state::text, r.result_head_seq IS NULL, "
            "(SELECT count(*) FROM oly_cell.facts f WHERE f.tenant_id = $1 AND f.stream_id = $2), "
            "(SELECT permissions FROM oly_cell.acl a WHERE a.tenant_id = r.tenant_id "
            "AND a.stream_id = r.stream_id AND a.principal_id = $4) "
            "FROM oly_cell.receipts r WHERE tenant_id = $1 AND stream_id = $2 AND command_id = $3",
            args);
        REQUIRE(PQntuples(rows) == 1);
        REQUIRE(text_at(rows, 0, 0) == "accepted");
        REQUIRE(text_at(rows, 0, 1) == "t");
        REQUIRE(i64_at(rows, 0, 2) == 1);
        REQUIRE(i64_at(rows, 0, 3) == 0);
    }
    auto retried = service->change_member(request);
    REQUIRE(std::holds_alternative<AppendResult>(retried));
    REQUIRE(std::get<AppendResult>(retried).replayed);
    require_member_commit(*fixture, request, std::get<AppendResult>(retried));
}

TEST_CASE("N1 append and member unknown commits retain identity for same-key reconciliation",
          "[cell_svc][n1][member][unknown][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream = fixture->next_unassigned_stream();
    const PrincipalId creator = fixture->next_id<PrincipalId>();
    const PrincipalId reader = fixture->next_id<PrincipalId>();
    const PrincipalId revoked = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto service = fixture->make_service(seed.now_ms);
    auto create = make_create_request(*fixture, seed, stream, creator, reader, revoked);
    auto genesis = service->create_stream(create);
    REQUIRE(std::holds_alternative<StreamGenesis>(genesis));

    bool member_change = false;
    SECTION("message append") {}
    SECTION("member change") { member_change = true; }
    auto request = make_append_request(*fixture, stream, creator, "unknown-effect");
    const auto member_request = make_member_request(*fixture, stream, creator, revoked, 3);
    const auto execute = [&] {
        return member_change ? service->change_member(member_request) : service->append_message(request);
    };
    DeferredTrigger cleanup{fixture->conn, "test_service_disconnect",
                            "test_service_disconnect"};
    run_sql(fixture->conn,
            "CREATE OR REPLACE FUNCTION oly_cell.test_service_disconnect() RETURNS trigger "
            "LANGUAGE plpgsql AS $$ BEGIN PERFORM pg_terminate_backend(pg_backend_pid()); "
            "RETURN NULL; END $$");
    run_sql(fixture->conn,
            "CREATE CONSTRAINT TRIGGER test_service_disconnect AFTER INSERT ON oly_cell.facts "
            "DEFERRABLE INITIALLY DEFERRED FOR EACH ROW "
            "EXECUTE FUNCTION oly_cell.test_service_disconnect()");

    auto uncertain = execute();
    REQUIRE(std::holds_alternative<UnknownCommit>(uncertain));
    const auto& unknown = std::get<UnknownCommit>(uncertain);
    REQUIRE(unknown.observation_error.code == "cell.commit_unknown");

    {
        PGresult* drop_trigger =
            PQexec(fixture->conn, "DROP TRIGGER IF EXISTS test_service_disconnect ON oly_cell.facts");
        REQUIRE(drop_trigger);
        PQclear(drop_trigger);
        PGresult* drop_function =
            PQexec(fixture->conn, "DROP FUNCTION IF EXISTS oly_cell.test_service_disconnect()");
        REQUIRE(drop_function);
        PQclear(drop_function);
    }
    cleanup.conn = nullptr;

    auto retry = execute();
    REQUIRE(std::holds_alternative<AppendResult>(retry));
    const auto& recovered = std::get<AppendResult>(retry);
    REQUIRE(recovered.receipt.state == CommandState::committed);
    REQUIRE(recovered.receipt.identity.key == unknown.key);
    if (member_change) require_member_commit(*fixture, member_request, recovered);
    auto receipt = service->get_receipt(recovered.receipt.identity, reader);
    REQUIRE(receipt);
    REQUIRE(receipt->observation == ReceiptObservation::found);
    REQUIRE(receipt->receipt->state == CommandState::committed);
    REQUIRE(head_field(fixture->conn, stream, "head_seq") == 2);
}

TEST_CASE("CellService bootstrap ensures partition/issuer and refuses foreign ownership",
          "[integration][cell_service][bootstrap]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const auto now = db_now(fixture->conn);
    const auto tenant = fixture->next_id<TenantId>();
    // Partition ownership is global, even across isolated tenants. Repeated suites leave
    // valid owners behind; bootstrap requires an unassigned partition, never overwrites one.
    const auto unassigned_stream = [&] {
        for (int attempt = 0; attempt < 128; ++attempt) {
            const auto candidate = fixture->next_id<StreamId>();
            Args args;
            args.add_i32(static_cast<std::int32_t>(partition_for(StreamKey{tenant, candidate}).value));
            auto existing = run_params(fixture->conn,
                "SELECT 1 FROM oly_cell.partitions WHERE partition_id = $1", args);
            if (PQntuples(existing) == 0) return candidate;
        }
        FAIL("no unassigned test partition found for explicit bootstrap");
        return StreamId{};
    };
    const auto stream = unassigned_stream();
    const auto cell = fixture->next_id<CellId>();
    const auto creator = fixture->next_id<PrincipalId>();

    CellServiceOptions options;
    options.store.connection_string = fixture->dsn;
    options.store.connect_timeout_seconds = 10;
    options.store.statement_timeout_ms = 30000;
    options.store.lock_timeout_ms = 5000;
    options.signing_key.generation = Generation{1};
    options.signing_key.secret.fill(std::byte{0x5a});
    options.signing_key.issue_from = UnixMillis{now - 86400000};
    options.signing_key.issue_until = UnixMillis{now + 86400000};
    options.signing_key.max_window_ms = 172800000;
    options.identity_window_ms = 60000;
    options.receipt_retention_ms = 86400000;
    options.bootstrap_authority = true;
    options.issuer_key_reference = "test-key";
    auto service = CellService::open(std::move(options));
    REQUIRE(service.has_value());
    auto svc = std::move(*service);

    CreateStreamRequest request;
    request.stream = StreamKey{tenant, stream};
    request.creator = creator;
    request.owner_cell = cell;
    request.owner_epoch = OwnerEpoch{1};
    request.initial_acl = {{creator, 255}};
    request.command = fixture->next_id<CommandId>();
    request.current_state = bytes_of("boot-state");
    request.genesis_kind = "world.created";
    request.genesis_payload = bytes_of("boot");
    request.canonical_input = bytes_of("boot");
    auto created = svc->create_stream(request);
    if (const auto* refused = std::get_if<NotCommitted>(&created)) {
        INFO(refused->reason.code << ": " << refused->reason.message);
        REQUIRE(std::holds_alternative<StreamGenesis>(created));
    }
    REQUIRE(std::holds_alternative<StreamGenesis>(created));
    const auto& genesis = std::get<StreamGenesis>(created);
    REQUIRE(genesis.version.head == Sequence{1});

    Args partition_args;
    partition_args.add_i32(static_cast<std::int32_t>(partition_for(request.stream).value));
    auto partition = run_params(
        fixture->conn,
        "SELECT cell_id, owner_epoch, phase::text FROM oly_cell.partitions WHERE partition_id = $1",
        partition_args);
    REQUIRE(PQntuples(partition) == 1);
    auto stored = decode_hex_bytea(text_at(partition, 0, 0));
    REQUIRE(stored.size() == 16);
    REQUIRE(CellId::from_bytes(Ulid::Bytes{stored[0], stored[1], stored[2], stored[3],
                                           stored[4], stored[5], stored[6], stored[7],
                                           stored[8], stored[9], stored[10], stored[11],
                                           stored[12], stored[13], stored[14], stored[15]}) == cell);
    REQUIRE(i64_at(partition, 0, 1) == 1);
    REQUIRE(text_at(partition, 0, 2) == "active");

    Args issuer_args;
    issuer_args.add_id(tenant);
    issuer_args.add_i64(1);
    auto issuer = run_params(
        fixture->conn,
        "SELECT key_reference, issuance_enabled FROM oly_cell.identity_issuers "
        "WHERE tenant_id = $1 AND generation = $2",
        issuer_args);
    REQUIRE(PQntuples(issuer) == 1);
    REQUIRE(text_at(issuer, 0, 0) == "test-key");
    REQUIRE(text_at(issuer, 0, 1) == "t");

    // A foreign owner already present on another stream's partition must not be overwritten.
    const auto foreign_stream = unassigned_stream();
    const auto foreign_cell = fixture->next_id<CellId>();
    Args foreign_args;
    foreign_args.add_i32(static_cast<std::int32_t>(partition_for(StreamKey{tenant, foreign_stream}).value));
    foreign_args.add_id(foreign_cell);
    foreign_args.add_i64(1);
    run_params(fixture->conn,
               "INSERT INTO oly_cell.partitions (partition_id, cell_id, owner_epoch, phase) "
               "VALUES ($1, $2, $3, 'active')",
               foreign_args);
    CreateStreamRequest conflicting;
    conflicting.stream = StreamKey{tenant, foreign_stream};
    conflicting.creator = creator;
    conflicting.owner_cell = cell;
    conflicting.owner_epoch = OwnerEpoch{1};
    conflicting.initial_acl = {{creator, 255}};
    conflicting.command = fixture->next_id<CommandId>();
    conflicting.genesis_payload = bytes_of("boot");
    auto refused = svc->create_stream(conflicting);
    REQUIRE(std::holds_alternative<NotCommitted>(refused));
    REQUIRE(std::get<NotCommitted>(refused).reason.code == "cell.stale_owner");
}

TEST_CASE("CellService cancels a pending text task before dispatch and replays the terminal result",
          "[cell_svc][cancel][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_admission_quota_schema(fixture->conn);
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto revoked = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);
    auto options = fixture->service_options(seed.now_ms);
    options.text_task_provider = "test-provider";
    options.text_task_model = "test-model";
    options.text_task_config_version = "cfg-v1";
    options.max_output_bytes_limit = 64;
    auto service = CellService::open(options);
    REQUIRE(service.has_value());
    auto create = make_create_request(*fixture, seed, stream, creator, reader, revoked);
    REQUIRE(std::holds_alternative<StreamGenesis>((*service)->create_stream(create)));

    SubmitTextTaskRequest submit;
    submit.stream = stream;
    submit.principal = creator;
    submit.command = fixture->next_id<CommandId>();
    submit.prompt = "cancel before dispatch";
    submit.max_output_bytes = 32;
    auto submitted = (*service)->submit_text_task(submit);
    REQUIRE(std::holds_alternative<SubmitTaskResult>(submitted));
    auto accepted = std::get<SubmitTaskResult>(submitted);
    REQUIRE(accepted.receipt.state == CommandState::accepted);
    REQUIRE(accepted.task);
    REQUIRE(accepted.task->state == TaskState::ready);

    CancelTextTaskRequest cancel;
    cancel.stream = stream;
    cancel.principal = creator;
    cancel.command = submit.command;
    auto outcome = (*service)->cancel_text_task(cancel);
    REQUIRE(std::holds_alternative<CancelTextTaskResult>(outcome));
    const auto cancelled = std::get<CancelTextTaskResult>(outcome);
    REQUIRE(cancelled.receipt.state == CommandState::cancelled);
    REQUIRE_FALSE(cancelled.replayed);
    REQUIRE(cancelled.receipt.terminal_at);
    REQUIRE(cancelled.receipt.retain_until);
    REQUIRE(*cancelled.receipt.retain_until >= *cancelled.receipt.terminal_at);
    REQUIRE(cancelled.evidence.level == Durability::local_flush);

    auto replay = (*service)->cancel_text_task(cancel);
    REQUIRE(std::holds_alternative<CancelTextTaskResult>(replay));
    const auto& repeated = std::get<CancelTextTaskResult>(replay);
    REQUIRE(repeated.replayed);
    REQUIRE(repeated.receipt.terminal_at == cancelled.receipt.terminal_at);
    REQUIRE(repeated.receipt.retain_until == cancelled.receipt.retain_until);

    Args args;
    args.add_id(stream.tenant);
    args.add_id(creator);
    args.add_id(stream.stream);
    args.add(model_text_action);
    args.add_id(submit.command);
    auto rows = run_params(fixture->conn,
        "SELECT r.state::text, i.state::text, t.state::text, "
        "r.terminal_at_ms IS NOT NULL, r.retain_until_ms >= r.terminal_at_ms "
        "FROM oly_cell.receipts r JOIN oly_cell.inbox i ON i.tenant_id=r.tenant_id "
        "AND i.principal_id=r.principal_id AND i.stream_id=r.stream_id AND i.action=r.action "
        "AND i.command_id=r.command_id JOIN oly_cell.tasks t ON t.tenant_id=r.tenant_id "
        "AND t.stream_id=r.stream_id AND t.origin_principal_id=r.principal_id "
        "AND t.origin_action=r.action AND t.origin_command_id=r.command_id "
        "WHERE r.tenant_id=$1 AND r.principal_id=$2 AND r.stream_id=$3 AND r.action=$4 "
        "AND r.command_id=$5", args);
    REQUIRE(PQntuples(rows) == 1);
    REQUIRE(text_at(rows, 0, 0) == "cancelled");
    REQUIRE(text_at(rows, 0, 1) == "cancelled");
    REQUIRE(text_at(rows, 0, 2) == "terminal");
    REQUIRE(text_at(rows, 0, 3) == "t");
    REQUIRE(text_at(rows, 0, 4) == "t");

    // Re-submitting the same command returns the cancelled receipt instead of executing again.
    auto resubmitted = (*service)->submit_text_task(submit);
    REQUIRE(std::holds_alternative<SubmitTaskResult>(resubmitted));
    const auto& replay_receipt = std::get<SubmitTaskResult>(resubmitted);
    REQUIRE(replay_receipt.replayed);
    REQUIRE(replay_receipt.receipt.state == CommandState::cancelled);
    REQUIRE(replay_receipt.task);
    REQUIRE(replay_receipt.task->state == TaskState::terminal);

    auto revoke = make_member_request(*fixture, stream, creator, creator, 0);
    REQUIRE(std::holds_alternative<AppendResult>((*service)->change_member(revoke)));
    auto denied = (*service)->cancel_text_task(cancel);
    REQUIRE(std::holds_alternative<NotCommitted>(denied));
    REQUIRE(std::get<NotCommitted>(denied).reason.code == "cell.permission_denied");
}

TEST_CASE("CellService binds a fixed text task fee into admission and releases it on cancel",
          "[cell_svc][task_fee][pricing][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    apply_admission_quota_schema(fixture->conn);
    const StreamKey stream = fixture->next_unassigned_stream();
    const auto creator = fixture->next_id<PrincipalId>();
    const auto reader = fixture->next_id<PrincipalId>();
    const auto revoked = fixture->next_id<PrincipalId>();
    const auto seed = seed_authority(*fixture, stream);

    auto policy = fixed_policy(seed.now_ms);
    policy.schedule.front().text_task = FixedChargeRule{"task.v1", "credit", 7};
    const auto configure = [&](const FixedPricingPolicy& pricing) {
        auto options = fixture->service_options(seed.now_ms, pricing);
        options.text_task_provider = "test-provider";
        options.text_task_model = "test-model";
        options.text_task_config_version = "cfg-v1";
        options.max_output_bytes_limit = 64;
        auto opened = CellService::open(std::move(options));
        REQUIRE(opened.has_value());
        return std::move(*opened);
    };
    auto service = configure(policy);
    auto create = make_create_request(*fixture, seed, stream, creator, reader, revoked);
    REQUIRE(std::holds_alternative<StreamGenesis>(service->create_stream(create)));
    seed_quota(*fixture, stream, creator, 100);

    SubmitTextTaskRequest submit;
    submit.stream = stream;
    submit.principal = creator;
    submit.command = fixture->next_id<CommandId>();
    submit.prompt = "priced text task";
    submit.max_output_bytes = 32;
    auto submitted = service->submit_text_task(submit);
    REQUIRE(std::holds_alternative<SubmitTaskResult>(submitted));
    auto accepted = std::get<SubmitTaskResult>(submitted);
    REQUIRE(accepted.receipt.state == CommandState::accepted);
    REQUIRE(accepted.task);
    REQUIRE(accepted.task->ticket.has_value());
    const TicketId ticket = *accepted.task->ticket;

    Args charge_args;
    charge_args.add_id(stream.tenant);
    charge_args.add_id(stream.stream);
    charge_args.add_id(creator);
    charge_args.add(model_text_action);
    charge_args.add_id(submit.command);
    charge_args.add_id(ticket);
    auto charge = run_params(fixture->conn,
        "SELECT ticket_id = $6::bytea, unit, reserved_amount, actual_amount IS NULL, state::text "
        "FROM oly_cell.charge_reservations WHERE tenant_id=$1 AND stream_id=$2 "
        "AND origin_principal_id=$3 AND origin_action=$4 AND origin_command_id=$5", charge_args);
    REQUIRE(PQntuples(charge) == 1);
    REQUIRE(text_at(charge, 0, 0) == "t");
    REQUIRE(text_at(charge, 0, 1) == "credit");
    REQUIRE(i64_at(charge, 0, 2) == 7);
    REQUIRE(text_at(charge, 0, 3) == "t");
    REQUIRE(text_at(charge, 0, 4) == "reserved");
    Args quota_args;
    quota_args.add_id(stream.tenant);
    quota_args.add_i32(static_cast<std::int32_t>(partition_for(stream).value));
    quota_args.add_id(creator);
    auto quota = run_params(fixture->conn,
        "SELECT used_amount, reserved_amount, limit_amount FROM oly_cell.quota_accounts "
        "WHERE tenant_id=$1 AND partition_id=$2 AND principal_id=$3 AND unit='credit'",
        quota_args);
    REQUIRE(PQntuples(quota) == 1);
    REQUIRE(i64_at(quota, 0, 0) == 0);
    REQUIRE(i64_at(quota, 0, 1) == 7);
    REQUIRE(i64_at(quota, 0, 2) == 100);

    // Exact retry returns the original task/ticket without a second reservation.
    auto replay = service->submit_text_task(submit);
    REQUIRE(std::holds_alternative<SubmitTaskResult>(replay));
    const auto& repeated = std::get<SubmitTaskResult>(replay);
    REQUIRE(repeated.replayed);
    REQUIRE(repeated.task);
    REQUIRE(repeated.task->id == accepted.task->id);
    REQUIRE(repeated.task->ticket.has_value());
    REQUIRE(*repeated.task->ticket == ticket);
    auto charge_count = run_params(fixture->conn,
        "SELECT count(*) FROM oly_cell.charge_reservations WHERE tenant_id=$1 AND stream_id=$2 "
        "AND origin_principal_id=$3 AND origin_action=$4 AND origin_command_id=$5 "
        "AND ticket_id=$6::bytea", charge_args);
    REQUIRE(i64_at(charge_count, 0, 0) == 1);
    quota = run_params(fixture->conn,
        "SELECT used_amount, reserved_amount FROM oly_cell.quota_accounts "
        "WHERE tenant_id=$1 AND partition_id=$2 AND principal_id=$3 AND unit='credit'",
        quota_args);
    REQUIRE(i64_at(quota, 0, 0) == 0);
    REQUIRE(i64_at(quota, 0, 1) == 7);

    // Repricing the same rule after acceptance changes the digest and is never a new charge.
    auto repriced = policy;
    repriced.schedule.front().text_task->cost = 9;
    auto changed_service = configure(repriced);
    auto conflict = changed_service->submit_text_task(submit);
    REQUIRE(std::holds_alternative<NotCommitted>(conflict));
    REQUIRE(std::get<NotCommitted>(conflict).reason.code == "cell.identity_conflict");

    CancelTextTaskRequest cancel;
    cancel.stream = stream;
    cancel.principal = creator;
    cancel.command = submit.command;
    auto cancelled = service->cancel_text_task(cancel);
    REQUIRE(std::holds_alternative<CancelTextTaskResult>(cancelled));
    REQUIRE(std::get<CancelTextTaskResult>(cancelled).receipt.state == CommandState::cancelled);
    charge = run_params(fixture->conn,
        "SELECT ticket_id = $6::bytea, reserved_amount, actual_amount IS NULL, state::text "
        "FROM oly_cell.charge_reservations WHERE tenant_id=$1 AND stream_id=$2 "
        "AND origin_principal_id=$3 AND origin_action=$4 AND origin_command_id=$5", charge_args);
    REQUIRE(PQntuples(charge) == 1);
    REQUIRE(text_at(charge, 0, 0) == "t");
    REQUIRE(i64_at(charge, 0, 1) == 7);
    REQUIRE(text_at(charge, 0, 2) == "t");
    REQUIRE(text_at(charge, 0, 3) == "released");
    quota = run_params(fixture->conn,
        "SELECT used_amount, reserved_amount FROM oly_cell.quota_accounts "
        "WHERE tenant_id=$1 AND partition_id=$2 AND principal_id=$3 AND unit='credit'",
        quota_args);
    REQUIRE(i64_at(quota, 0, 0) == 0);
    REQUIRE(i64_at(quota, 0, 1) == 0);
}
