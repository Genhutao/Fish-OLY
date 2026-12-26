// Shared real-PostgreSQL setup and assertion helpers for the World/Role/Permission
// integration suites. Additive only: existing rows are never cleared and existing
// partition owners are never changed. Without OLY_PG_DSN tests explicitly SKIP.
#pragma once

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "support/cell_pg_fixture.hpp"

#include <oly/cell_svc/cell_service.hpp>
#include <oly/world/codec.hpp>
#include <oly/world/store.hpp>
#include <oly/world/world.hpp>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace oly::test::world_pg {

using PgResult = cell_pg::PgResult;
using Args = cell_pg::Args;

inline std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        bytes.push_back(static_cast<std::byte>(
            static_cast<unsigned char>(text[i])));
    }
    return bytes;
}

inline std::string hex_of(std::span<const std::byte> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        const auto value = std::to_integer<unsigned>(byte);
        text.push_back(digits[value >> 4]);
        text.push_back(digits[value & 0x0f]);
    }
    return text;
}

template <class Id>
std::string id_hex(const Id& id) {
    return hex_of(id.bytes());
}

inline std::vector<std::byte> decode_hex_bytea(std::string_view text) {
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

inline bool same_receipt(const cell::Receipt& a, const cell::Receipt& b) {
    return a.identity.format == b.identity.format &&
           a.identity.key == b.identity.key &&
           a.identity.issuer_generation == b.identity.issuer_generation &&
           a.identity.issued_at == b.identity.issued_at &&
           a.identity.admission_until == b.identity.admission_until &&
           a.identity.authentication == b.identity.authentication &&
           a.digest == b.digest && a.state == b.state &&
           a.accepted_at == b.accepted_at &&
           a.execution_deadline == b.execution_deadline &&
           a.terminal_at == b.terminal_at && a.retain_until == b.retain_until &&
           a.result_version == b.result_version && a.result_code == b.result_code &&
           a.result == b.result && a.reconciliation_pending == b.reconciliation_pending;
}

inline void require_evidence(const cell::CommitEvidence& evidence) {
    REQUIRE(evidence.level == cell::Durability::local_flush);
    REQUIRE(!evidence.database_instance.empty());
    REQUIRE(!evidence.commit_position.empty());
    REQUIRE(evidence.role_generation.value > 0);
}

inline std::filesystem::path schema_directory() {
    std::vector<std::filesystem::path> candidates;
    if (const char* file = std::getenv("OLY_PG_SCHEMA_FILE"); file && *file) {
        candidates.emplace_back(std::filesystem::path(file).parent_path());
    }
    if (const char* root = std::getenv("OLY_SOURCE_ROOT"); root && *root) {
        candidates.emplace_back(std::filesystem::path(root) / "schema");
    }
    // tests/support/world_pg_fixture.hpp -> repository root / schema.
    candidates.emplace_back(
        std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "schema");
    candidates.emplace_back("schema");
    for (const auto& candidate : candidates) {
        std::ifstream probe(candidate / "0001_cell_kernel_v1.sql", std::ios::binary);
        if (probe.good()) return candidate;
    }
    FAIL("cannot locate schema directory (set OLY_SOURCE_ROOT or OLY_PG_SCHEMA_FILE)");
    return {};
}

inline void apply_sql_file(PGconn* conn, const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    REQUIRE(file.good());
    const std::string script{std::istreambuf_iterator<char>(file),
                             std::istreambuf_iterator<char>()};
    REQUIRE_FALSE(script.empty());
    PgResult result{PQexec(conn, script.c_str())};
    REQUIRE(static_cast<PGresult*>(result) != nullptr);
    INFO("migration file: " << path.string() << " / " << PQresultErrorMessage(result));
    const auto status = PQresultStatus(result);
    REQUIRE((status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK));
}

struct MigrationFile {
    int version;
    const char* candidate;
};

inline constexpr std::array<MigrationFile, 39> world_migrations{{
    {2, "0002_task_runner_dispatch_guard"},
    {3, "0003_dispatch_authorization"},
    {4, "0004_task_recovery_scan"},
    {5, "0005_authority_provision"},
    {6, "0006_task_result_journal"},
    {7, "0007_task_install_candidates"},
    {8, "0008_task_candidate_prevention"},
    {9, "0009_task_candidate_successor_proposals"},
    {10, "0010_task_candidate_successor_installation"},
    {11, "0011_task_successor_recovery_index"},
    {12, "0012_admission_quota"},
    {13, "0013_synchronous_genesis"},
    {14, "0014_admission_bytes"},
    {15, "0015_admission_account_lifecycle"},
    {16, "0016_command_deadline_expiry"},
    {17, "0017_world_roles"},
    {18, "0018_scenes"},
    {19, "0019_memory_scopes"},
    {20, "0020_budget"},
    {21, "0021_timeline"},
    {22, "0022_budget_transfer"},
    {23, "0023_director"},
    {24, "0024_entitlement"},
    {25, "0025_entitlement_roles"},
    {26, "0026_director_runtime"},
    {27, "0027_director_consumption"},
    {28, "0028_director_memory"},
    {29, "0029_director_batches"},
    {30, "0030_budget_reservation_expiry"},
    {31, "0031_scene_message_governance"},
    {32, "0032_timeline_retention"},
    {33, "0033_memory_forget"},
    {34, "0034_legacy_backlog_drain"},
    {35, "0035_partition_share_lock"},
    {36, "0036_director_autonomy"},
    {37, "0037_director_autonomy_default_pause"},
    {38, "0038_memory_shares"},
    {39, "0039_memory_embeddings"},
    {40, "0040_memory_contexts"},
}};

// Applies 0001 when the database is empty, then every missing prerequisite migration
// 0002..0037 in order. Safe to call from every test in the serial PostgreSQL process.
// Returns false only when OLY_PG_DSN is absent (callers SKIP).
inline bool prepare_world_database() {
    const char* dsn = std::getenv("OLY_PG_DSN");
    if (!dsn || !*dsn) return false;
    PGconn* conn = PQconnectdb(dsn);
    REQUIRE(conn != nullptr);
    struct ConnGuard {
        PGconn* conn;
        ~ConnGuard() { if (conn) PQfinish(conn); }
    } guard{conn};
    if (PQstatus(conn) != CONNECTION_OK) {
        const std::string error = PQerrorMessage(conn);
        PQfinish(conn);
        guard.conn = nullptr;
        FAIL("PostgreSQL connect failed: " << error);
    }

    const auto directory = schema_directory();
    const auto namespace_exists = [&]() {
        PgResult rows{PQexec(conn,
            "SELECT 1 FROM pg_namespace WHERE nspname = 'oly_cell'")};
        REQUIRE(static_cast<PGresult*>(rows) != nullptr);
        REQUIRE(PQresultStatus(rows) == PGRES_TUPLES_OK);
        return PQntuples(rows) > 0;
    };
    const auto migration_candidate = [&](int version) -> std::optional<std::string> {
        Args args;
        args.integer(version);
        PgResult rows{PQexecParams(conn,
            "SELECT candidate FROM oly_cell.schema_migrations WHERE version = $1",
            1, nullptr, args.values.data(), nullptr, nullptr, 0)};
        REQUIRE(static_cast<PGresult*>(rows) != nullptr);
        REQUIRE(PQresultStatus(rows) == PGRES_TUPLES_OK);
        if (PQntuples(rows) == 0) return std::nullopt;
        REQUIRE(PQntuples(rows) == 1);
        return cell_pg::text(rows, 0, 0);
    };
    const auto migration_applied = [&](const MigrationFile& migration) {
        const auto candidate = migration_candidate(migration.version);
        if (!candidate) return false;
        INFO("schema migration " << migration.version << " candidate: " << *candidate);
        REQUIRE(*candidate == migration.candidate);
        return true;
    };

    if (!namespace_exists()) {
        apply_sql_file(conn, directory / "0001_cell_kernel_v1.sql");
    } else {
        const auto candidate = migration_candidate(1);
        REQUIRE(candidate.has_value());
        REQUIRE(*candidate == cell::cell_schema_candidate);
    }

    for (const auto& migration : world_migrations) {
        if (migration_applied(migration)) continue;
        const auto path = directory / (std::string(migration.candidate) + ".sql");
        INFO("applying missing migration " << migration.version << ": " << path.string());
        apply_sql_file(conn, path);
        REQUIRE(migration_candidate(migration.version) ==
                std::optional<std::string>{migration.candidate});
    }
    return true;
}

// Call after prepare_world_database() returned true (or after checking OLY_PG_DSN).
inline std::unique_ptr<cell_pg::Fixture> open_world_fixture() {
    if (!prepare_world_database()) return nullptr;
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    return fixture;
}

inline std::int64_t wall_now(PGconn* conn) {
    auto rows = cell_pg::sql(conn, "SELECT oly_cell.wall_ms()");
    REQUIRE(PQntuples(rows) == 1);
    return cell_pg::integer(rows, 0, 0);
}

inline std::int64_t count_rows(PGconn* conn, const char* statement, const Args& args = {}) {
    auto rows = cell_pg::sql(conn, statement, args);
    REQUIRE(PQntuples(rows) == 1);
    return cell_pg::integer(rows, 0, 0);
}

inline void expect_sql_error(PGconn* conn, const std::string& statement,
                             std::string_view needle) {
    PgResult result{PQexec(conn, statement.c_str())};
    REQUIRE(static_cast<PGresult*>(result) != nullptr);
    const auto status = PQresultStatus(result);
    INFO("expected SQL error '" << needle << "' for: " << statement
                                << " but got: " << PQresultErrorMessage(result));
    REQUIRE(status != PGRES_COMMAND_OK);
    REQUIRE(status != PGRES_TUPLES_OK);
    CHECK(std::string{PQresultErrorMessage(result)}.find(std::string{needle}) !=
          std::string::npos);
}

inline void expect_sql_error(PGconn* conn, const char* statement, const Args& args,
                             std::string_view needle) {
    PgResult result{PQexecParams(conn, statement, static_cast<int>(args.values.size()), nullptr,
                                args.values.data(), nullptr, nullptr, 0)};
    REQUIRE(static_cast<PGresult*>(result) != nullptr);
    const auto status = PQresultStatus(result);
    INFO("expected SQL error '" << needle << "' for: " << statement
                                << " but got: " << PQresultErrorMessage(result));
    REQUIRE(status != PGRES_COMMAND_OK);
    REQUIRE(status != PGRES_TUPLES_OK);
    CHECK(std::string{PQresultErrorMessage(result)}.find(std::string{needle}) !=
          std::string::npos);
}

inline std::optional<std::int64_t> acl_permissions(PGconn* conn, const cell::StreamKey& stream,
                                                   PrincipalId principal) {
    Args args;
    args.id(stream.tenant);
    args.id(stream.stream);
    args.id(principal);
    auto rows = cell_pg::sql(conn,
        "SELECT permissions::bigint FROM oly_cell.acl "
        "WHERE tenant_id = $1 AND stream_id = $2 AND principal_id = $3", args);
    if (PQntuples(rows) == 0) return std::nullopt;
    REQUIRE(PQntuples(rows) == 1);
    return cell_pg::integer(rows, 0, 0);
}

inline std::int64_t acl_permissions_or_zero(PGconn* conn, const cell::StreamKey& stream,
                                            PrincipalId principal) {
    return acl_permissions(conn, stream, principal).value_or(0);
}

inline std::vector<std::string> fact_kinds(PGconn* conn, const cell::StreamKey& stream) {
    Args args;
    args.id(stream.tenant);
    args.id(stream.stream);
    auto rows = cell_pg::sql(conn,
        "SELECT kind FROM oly_cell.facts WHERE tenant_id = $1 AND stream_id = $2 "
        "ORDER BY seq", args);
    std::vector<std::string> kinds;
    kinds.reserve(static_cast<std::size_t>(PQntuples(rows)));
    for (int row = 0; row < PQntuples(rows); ++row) {
        kinds.push_back(cell_pg::text(rows, row, 0));
    }
    return kinds;
}

inline std::int64_t fact_count(PGconn* conn, const cell::StreamKey& stream) {
    Args args;
    args.id(stream.tenant);
    args.id(stream.stream);
    return count_rows(conn,
        "SELECT count(*) FROM oly_cell.facts WHERE tenant_id = $1 AND stream_id = $2", args);
}

inline std::int64_t terminal_receipt_count(PGconn* conn, const cell::StreamKey& stream,
                                           const CommandId& command) {
    Args args;
    args.id(stream.tenant);
    args.id(stream.stream);
    args.id(command);
    return count_rows(conn,
        "SELECT count(*) FROM oly_cell.receipts WHERE tenant_id = $1 AND stream_id = $2 "
        "AND command_id = $3 AND state = 'committed' AND terminal_at_ms IS NOT NULL", args);
}

// Partitions already assigned in the shared test database, including the sealed ones
// left behind by earlier runs. A fresh world must avoid all of them: seeding an
// existing sealed partition would reuse another run's lifecycle.
inline std::vector<bool> occupied_partitions(cell_pg::Fixture& pg) {
    auto rows = cell_pg::sql(pg.conn, "SELECT partition_id FROM oly_cell.partitions");
    std::vector<bool> occupied(cell::virtual_partition_count, false);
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
    return occupied;
}

// A fresh world whose control-stream partition has never been assigned. Callers that
// need a given tenant (cross-tenant isolation tests) keep it fixed and only draw the
// world; other fixtures draw both a tenant and a world.
inline world::WorldId next_unassigned_world(cell_pg::Fixture& pg, const cell::TenantId& tenant) {
    const auto occupied = occupied_partitions(pg);
    for (unsigned attempt = 0; attempt < 100000; ++attempt) {
        const auto world = pg.next_id<world::WorldId>();
        const cell::StreamKey control{tenant, world::world_stream_id(world)};
        if (!occupied[cell::partition_for(control).value]) return world;
    }
    FAIL("cannot allocate an unassigned world control partition");
    return world::WorldId{};
}

inline world::WorldId next_unassigned_world_with_tenant(cell_pg::Fixture& pg,
                                                      cell::TenantId& tenant_out) {
    const auto occupied = occupied_partitions(pg);
    for (unsigned attempt = 0; attempt < 100000; ++attempt) {
        const auto tenant = pg.next_id<cell::TenantId>();
        const auto world = pg.next_id<world::WorldId>();
        const cell::StreamKey control{tenant, world::world_stream_id(world)};
        if (!occupied[cell::partition_for(control).value]) {
            tenant_out = tenant;
            return world;
        }
    }
    FAIL("cannot allocate an unassigned world control partition");
    return world::WorldId{};
}

// Seeds a fresh active world row with the control stream head and one owner, mirroring
// the durable projection world genesis produces (without writing a fact/receipt). Used
// by director tests whose authority checks world permissions/grants/gates on the world.
// `key` must use a world from next_unassigned_world: seeding must never adopt an
// existing (possibly sealed) partition from an earlier run.
inline void seed_world_owner(cell_pg::Fixture& pg, const world::WorldKey& key,
                             PrincipalId owner) {
    const cell::StreamId stream = world::world_stream_id(key.world);
    const cell::StreamKey stream_key{key.tenant, stream};
    (void)pg.seed(stream_key);
    const auto partition = static_cast<std::int64_t>(cell::partition_for(stream_key).value);
    Args head;
    head.id(key.tenant);
    head.id(stream);
    head.integer(partition);
    cell_pg::sql(pg.conn,
        "INSERT INTO oly_cell.stream_heads (tenant_id, stream_id, partition_id) "
        "VALUES ($1, $2, $3)", head);
    Args world;
    world.id(key.tenant);
    world.id(key.world);
    world.integer(partition);
    world.id(owner);
    cell_pg::sql(pg.conn,
        "INSERT INTO oly_cell.worlds (tenant_id, world_id, partition_id, canon, "
        "canon_schema, canon_digest, lifecycle, created_at_ms, created_by) "
        "VALUES ($1, $2, $3, ''::bytea, 1, decode(repeat('00', 32), 'hex'), 'active', "
        "oly_cell.wall_ms(), $4)", world);
    Args owner_row;
    owner_row.id(key.tenant);
    owner_row.id(key.world);
    owner_row.id(owner);
    owner_row.id(owner);
    cell_pg::sql(pg.conn,
        "INSERT INTO oly_cell.world_owners (tenant_id, world_id, principal_id, granted_by, "
        "created_at_ms) VALUES ($1, $2, $3, $4, oly_cell.wall_ms())", owner_row);
}

} // namespace oly::test::world_pg
