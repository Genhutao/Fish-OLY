// Real-PG API test support. OLY_PG_DSN is explicit test-database opt-in.
// Never clears shared tables, changes an existing partition owner, or installs triggers.
#pragma once

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <oly/cell_svc/cell_service.hpp>
#include <oly/core/ulid.hpp>
#include <catch2/catch_test_macros.hpp>
#include <libpq-fe.h>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace oly::test::cell_pg {

class PgResult {
public:
    explicit PgResult(PGresult* result) : result_(result) {}
    PgResult(const PgResult&) = delete;
    PgResult& operator=(const PgResult&) = delete;
    PgResult(PgResult&& other) noexcept : result_(std::exchange(other.result_, nullptr)) {}
    ~PgResult() { if (result_) PQclear(result_); }
    operator PGresult*() const noexcept { return result_; }
private:
    PGresult* result_;
};

struct Args {
    void add(std::string value) {
        owned.push_back(std::move(value));
        values.push_back(owned.back().c_str());
    }
    void integer(std::int64_t value) { add(std::to_string(value)); }
    template<class Id> void id(const Id& value) {
        static constexpr char digits[] = "0123456789abcdef";
        std::string text = "\\x";
        for (const auto byte : value.bytes()) {
            const auto b = std::to_integer<unsigned>(byte);
            text.push_back(digits[b >> 4]);
            text.push_back(digits[b & 15]);
        }
        add(std::move(text));
    }
    std::deque<std::string> owned;
    std::vector<const char*> values;
};

inline PgResult sql(PGconn* conn, const char* statement, const Args& args = {}) {
    PgResult result{PQexecParams(conn, statement, static_cast<int>(args.values.size()),
                                nullptr, args.values.data(), nullptr, nullptr, 0)};
    REQUIRE(static_cast<PGresult*>(result) != nullptr);
    const auto status = PQresultStatus(result);
    INFO("PG fixture SQL: " << statement << " / " << PQresultErrorMessage(result));
    REQUIRE((status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK));
    return result;
}

inline std::string text(PGresult* result, int row, int column) {
    REQUIRE_FALSE(PQgetisnull(result, row, column));
    return {PQgetvalue(result, row, column),
            static_cast<std::size_t>(PQgetlength(result, row, column))};
}

inline std::int64_t integer(PGresult* result, int row, int column) {
    const auto value = text(result, row, column);
    std::int64_t parsed{};
    const auto outcome = std::from_chars(value.data(), value.data() + value.size(), parsed);
    REQUIRE(outcome.ec == std::errc{});
    REQUIRE(outcome.ptr == value.data() + value.size());
    return parsed;
}

struct Authority {
    cell::CellId owner;
    cell::OwnerEpoch epoch;
};

struct Fixture {
    static std::unique_ptr<Fixture> open() {
        const char* dsn = std::getenv("OLY_PG_DSN");
        if (!dsn || !*dsn) return nullptr;
        auto fixture = std::make_unique<Fixture>();
        fixture->dsn = dsn;
        fixture->conn = PQconnectdb(dsn);
        REQUIRE(fixture->conn != nullptr);
        INFO("PostgreSQL connect: " << PQerrorMessage(fixture->conn));
        REQUIRE(PQstatus(fixture->conn) == CONNECTION_OK);
        // Schema installation belongs to the existing PG fixture/bootstrap workflow.
        // This HTTP fixture refuses to initialize an unknown database automatically.
        auto schema = sql(fixture->conn,
            "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 1");
        REQUIRE(PQntuples(schema) == 1);
        REQUIRE(text(schema, 0, 0) == cell::cell_schema_candidate);
        auto clock = sql(fixture->conn, "SELECT oly_cell.wall_ms()");
        fixture->now = integer(clock, 0, 0);
        fixture->ids = std::make_unique<UlidFactory>();
        return fixture;
    }

    ~Fixture() { if (conn) PQfinish(conn); }
    template<class Id> Id next_id() { return Id::from_bytes(ids->next().bytes()); }

    // Partition-wide scan tests need an isolated partition, not merely a fresh tenant.
    // The integration suite is serial; never clear old data or overwrite its ownership.
    cell::StreamKey next_unassigned_stream() {
        auto rows = sql(conn, "SELECT partition_id FROM oly_cell.partitions");
        std::vector<bool> occupied(cell::virtual_partition_count, false);
        // Building the table is fixture bookkeeping, not a scored assertion per row:
        // the shared database accumulates thousands of partitions across runs.
        bool out_of_range = false;
        for (int row = 0; row < PQntuples(rows); ++row) {
            const char* const raw = PQgetvalue(rows, row, 0);
            const auto length = static_cast<std::size_t>(PQgetlength(rows, row, 0));
            std::int64_t partition{};
            const auto parsed = std::from_chars(raw, raw + length, partition);
            if (parsed.ec != std::errc{} || parsed.ptr != raw + length || partition < 0 ||
                partition >= cell::virtual_partition_count) {
                out_of_range = true;
            } else {
                occupied[static_cast<std::size_t>(partition)] = true;
            }
        }
        REQUIRE_FALSE(out_of_range);
        REQUIRE(PQntuples(rows) < static_cast<int>(cell::virtual_partition_count));
        for (unsigned attempt = 0; attempt < 100000; ++attempt) {
            cell::StreamKey stream{next_id<cell::TenantId>(), next_id<cell::StreamId>()};
            if (!occupied[cell::partition_for(stream).value]) return stream;
        }
        FAIL("cannot allocate an isolated test partition");
        return {};
    }

    Authority seed(const cell::StreamKey& stream) {
        // Reuse the owner/epoch established by older PG fixtures; a generated
        // fallback is used only if this partition has never been assigned.
        Args partition;
        partition.integer(cell::partition_for(stream).value);
        partition.id(next_id<cell::CellId>());
        sql(conn,
            "INSERT INTO oly_cell.partitions (partition_id, cell_id, owner_epoch, phase) "
            "VALUES ($1, $2, 1, 'active') ON CONFLICT (partition_id) DO NOTHING", partition);
        Args lookup;
        lookup.integer(cell::partition_for(stream).value);
        auto existing = sql(conn,
            "SELECT encode(cell_id, 'hex'), owner_epoch, phase::text FROM oly_cell.partitions "
            "WHERE partition_id = $1", lookup);
        REQUIRE(PQntuples(existing) == 1);
        REQUIRE(text(existing, 0, 2) == "active");
        const auto hex = text(existing, 0, 0);
        REQUIRE(hex.size() == 32);
        Ulid::Bytes bytes{};
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            unsigned byte{};
            const auto parsed = std::from_chars(hex.data() + i * 2, hex.data() + i * 2 + 2,
                                                 byte, 16);
            REQUIRE(parsed.ec == std::errc{});
            bytes[i] = static_cast<std::byte>(byte);
        }
        Authority authority{cell::CellId::from_bytes(bytes),
                            cell::OwnerEpoch{integer(existing, 0, 1)}};
        Args issuer;
        issuer.id(stream.tenant);
        issuer.integer(now - 86400000);
        issuer.integer(now + 86400000);
        sql(conn,
            "INSERT INTO oly_cell.identity_issuers "
            "(tenant_id, generation, key_reference, issue_from_ms, issue_until_ms, "
            "max_window_ms, issuance_enabled) VALUES ($1, 1, 'test-key', $2, $3, 172800000, true)",
            issuer);
        return authority;
    }

    std::shared_ptr<cell_svc::CellService> make_service() const {
        cell_svc::CellServiceOptions options;
        options.store.connection_string = dsn;
        options.store.connect_timeout_seconds = 10;
        options.store.statement_timeout_ms = 30000;
        options.store.lock_timeout_ms = 5000;
        options.store.verify_schema = true;
        options.signing_key.generation = cell::Generation{1};
        options.signing_key.secret.fill(std::byte{0x5a});
        options.signing_key.issue_from = cell::UnixMillis{now - 86400000};
        options.signing_key.issue_until = cell::UnixMillis{now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        auto service = cell_svc::CellService::open(std::move(options));
        if (!service) FAIL("CellService::open: " << service.error().code << " / "
                                                << service.error().message);
        return std::shared_ptr<cell_svc::CellService>{std::move(*service)};
    }

    void set_acl(const cell::StreamKey& stream, PrincipalId principal,
                 std::int64_t permissions, std::int64_t revision) {
        // One statement/transaction changes only this isolated tenant's stream.
        Args args;
        args.id(stream.tenant);
        args.id(stream.stream);
        args.id(principal);
        args.integer(permissions);
        args.integer(revision);
        auto changed = sql(conn,
            "WITH head AS (UPDATE oly_cell.stream_heads SET acl_revision = $5 "
            "WHERE tenant_id = $1 AND stream_id = $2 RETURNING tenant_id, stream_id) "
            "UPDATE oly_cell.acl SET permissions = $4, revision = $5 FROM head "
            "WHERE oly_cell.acl.tenant_id = head.tenant_id "
            "AND oly_cell.acl.stream_id = head.stream_id AND principal_id = $3 RETURNING 1",
            args);
        REQUIRE(PQntuples(changed) == 1);
    }

    PGconn* conn{};
    std::string dsn;
    std::int64_t now{};
    std::unique_ptr<UlidFactory> ids;
};

} // namespace oly::test::cell_pg
