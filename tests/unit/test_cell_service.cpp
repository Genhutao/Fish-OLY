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

    std::unique_ptr<CellService> make_service(std::int64_t now) {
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
        auto service = CellService::open(std::move(options));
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

} // namespace

TEST_CASE("N1 create world is idempotent and append is same-key idempotent",
          "[cell_svc][n1][integration]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set; PostgreSQL integration test skipped");
    const StreamKey stream{fixture->next_id<TenantId>(), fixture->next_id<StreamId>()};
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
    const StreamKey stream{fixture->next_id<TenantId>(), fixture->next_id<StreamId>()};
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
    const StreamKey stream{fixture->next_id<TenantId>(), fixture->next_id<StreamId>()};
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
    const StreamKey stream{fixture->next_id<TenantId>(), fixture->next_id<StreamId>()};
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
    const StreamKey stream{fixture->next_id<TenantId>(), fixture->next_id<StreamId>()};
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
    const StreamKey stream{fixture->next_id<TenantId>(), fixture->next_id<StreamId>()};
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
    const StreamKey stream{fixture->next_id<TenantId>(), fixture->next_id<StreamId>()};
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
    const StreamKey stream{fixture->next_id<TenantId>(), fixture->next_id<StreamId>()};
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
    const auto stream = fixture->next_id<StreamId>();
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
    const auto foreign_stream = fixture->next_id<StreamId>();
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
