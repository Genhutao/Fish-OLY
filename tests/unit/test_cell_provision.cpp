// Real PostgreSQL tests require OLY_PG_DSN pointing at a disposable integration database.
// Original tests expect 0001..0005. Admission tests load missing migrations through 0012 or 0014.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/core/hash.hpp>
#include <oly/core/ulid.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <libpq-fe.h>

#include <algorithm>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::cell;

namespace {
struct ResultDelete { void operator()(PGresult* value) const { if (value) PQclear(value); } };
using SqlResult = std::unique_ptr<PGresult, ResultDelete>;
struct ConnectionDelete { void operator()(PGconn* value) const { if (value) PQfinish(value); } };
using Connection = std::unique_ptr<PGconn, ConnectionDelete>;

// Test SQL only contains generated IDs and fixed literals, never signing material or DSNs.
template <typename Id>
std::string sql_id(const Id& id) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string result = "decode('";
    for (const auto byte : id.bytes()) {
        const auto value = std::to_integer<unsigned>(byte);
        result += hex[value >> 4];
        result += hex[value & 15];
    }
    return result + "','hex')";
}
SqlResult sql(PGconn* conn, const std::string& statement) {
    SqlResult result(PQexec(conn, statement.c_str()));
    REQUIRE(result);
    const auto status = PQresultStatus(result.get());
    REQUIRE((status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK));
    return result;
}
std::int64_t scalar(PGconn* conn, const std::string& statement) {
    auto result = sql(conn, statement);
    REQUIRE(PQntuples(result.get()) == 1);
    REQUIRE_FALSE(PQgetisnull(result.get(), 0, 0));
    return std::stoll(PQgetvalue(result.get(), 0, 0));
}
AuthorityProvisionRequest request_for_test() {
    UlidFactory ids;
    AuthorityProvisionRequest request;
    request.tenant = TenantId::from_bytes(ids.next().bytes());
    request.command = CommandId::from_bytes(ids.next().bytes());
    request.cell = CellId::from_bytes(ids.next().bytes());
    request.partition = PartitionId{17};
    request.epoch = OwnerEpoch{1};
    request.signing_key.generation = Generation{1};
    request.signing_key.secret.fill(std::byte{0x65});
    request.signing_key.issue_from = UnixMillis{1000};
    request.signing_key.issue_until = UnixMillis{100000};
    request.signing_key.max_window_ms = 5000;
    request.issuer_key_reference = "test/provision-key";
    const auto principal = PrincipalId::from_bytes(ids.next().bytes());
    request.quotas = {{principal, "a", 100}, {principal, "z", 200}};
    return request;
}
void require_rejected(const AuthorityProvisionOutcome& outcome, const std::string& code) {
    REQUIRE(std::holds_alternative<NotCommitted>(outcome));
    REQUIRE(std::get<NotCommitted>(outcome).reason.code == code);
}
void require_reconfigured(const AdmissionReconfigureOutcome& outcome,
                          const AdmissionReconfigureRequest& request, bool replayed) {
    if (const auto* failure = std::get_if<NotCommitted>(&outcome))
        FAIL(failure->reason.code + ": " + failure->reason.message);
    REQUIRE(std::holds_alternative<AdmissionReconfigured>(outcome));
    const auto& ok = std::get<AdmissionReconfigured>(outcome);
    REQUIRE(ok.replayed == replayed);
    auto digest = digest_admission_reconfigure(request);
    REQUIRE(digest);
    REQUIRE(ok.digest == *digest);
}
void require_reconfigure_rejected(const AdmissionReconfigureOutcome& outcome,
                                  const std::string& code) {
    REQUIRE(std::holds_alternative<NotCommitted>(outcome));
    REQUIRE(std::get<NotCommitted>(outcome).reason.code == code);
}
enum class AdmissionSchema { none, quota, bytes, lifecycle };
void ensure_admission_schema(PGconn* conn, AdmissionSchema schema) {
    REQUIRE(scalar(conn, "SELECT count(*) FROM oly_cell.schema_migrations WHERE version=1 "
                         "AND candidate='0001_cell_kernel_v1'") == 1);
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    const auto load = [&](const char* name) {
        if (scalar(conn, std::string("SELECT count(*) FROM oly_cell.schema_migrations WHERE candidate='") +
                         name + "'") == 1) return;
        INFO("required migration: " << name);
        std::ifstream file(std::string(root && *root ? root : ".") + "/schema/" + name + ".sql",
                           std::ios::binary);
        REQUIRE(file.good());
        sql(conn, std::string{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()});
    };
    for (const auto* name : {"0002_task_runner_dispatch_guard", "0003_dispatch_authorization",
                             "0004_task_recovery_scan", "0005_authority_provision",
                             "0006_task_result_journal", "0007_task_install_candidates",
                             "0008_task_candidate_prevention", "0009_task_candidate_successor_proposals",
                             "0010_task_candidate_successor_installation",
                             "0011_task_successor_recovery_index", "0012_admission_quota"}) load(name);
    if (schema == AdmissionSchema::bytes || schema == AdmissionSchema::lifecycle) {
        load("0013_synchronous_genesis");
        load("0014_admission_bytes");
    }
    if (schema == AdmissionSchema::lifecycle) {
        load("0015_admission_account_lifecycle");
    }
}

struct Fixture {
    Connection connection;
    std::unique_ptr<PostgresCellStore> store;
    AuthorityProvisionRequest request;
    bool retain_stream{}; // ACLs cannot be deleted and receipts must outlive their admission window.

    static std::unique_ptr<Fixture> open(AdmissionSchema schema = AdmissionSchema::none) {
        const char* dsn = std::getenv("OLY_PG_DSN");
        if (!dsn || !*dsn) return nullptr;
        auto fixture = std::make_unique<Fixture>();
        fixture->connection.reset(PQconnectdb(dsn));
        REQUIRE(fixture->connection);
        REQUIRE(PQstatus(fixture->connection.get()) == CONNECTION_OK);
        const bool admission = schema != AdmissionSchema::none;
        if (admission) ensure_admission_schema(fixture->connection.get(), schema);
        REQUIRE(scalar(fixture->connection.get(),
            "SELECT count(*) FROM oly_cell.schema_migrations WHERE version=5 "
            "AND candidate='0005_authority_provision'") == 1);
        fixture->request = request_for_test();
        fixture->request.partition = PartitionId{static_cast<std::uint32_t>(scalar(
            fixture->connection.get(), "SELECT n FROM generate_series(0,65535) n "
            "WHERE NOT EXISTS (SELECT 1 FROM oly_cell.partitions WHERE partition_id=n) LIMIT 1"))};
        PostgresStoreOptions options;
        options.connection_string = dsn;
        options.pool_size = 2;
        options.require_admission_quota = admission;
        auto opened = PostgresCellStore::open(std::move(options));
        REQUIRE(opened);
        fixture->store = std::move(*opened);
        return fixture;
    }
    std::string tenant_scope() const { return "tenant_id=" + sql_id(request.tenant); }
    std::string partition_scope() const { return "partition_id=" + std::to_string(request.partition.value); }
    std::int64_t count(const std::string& table) {
        return scalar(connection.get(), "SELECT count(*) FROM oly_cell." + table + " WHERE " +
                      (table == "partitions" ? partition_scope() : tenant_scope()));
    }
    std::string admission_scope(PrincipalId principal) const {
        return tenant_scope() + " AND " + partition_scope() + " AND principal_id=" + sql_id(principal);
    }
    void require_account(PrincipalId principal, std::int64_t limit, std::int64_t pending) const {
        REQUIRE(scalar(connection.get(), "SELECT count(*) FROM oly_cell.admission_accounts WHERE " +
            admission_scope(principal) + " AND max_pending=" + std::to_string(limit) +
            " AND pending=" + std::to_string(pending)) == 1);
    }
    void require_bytes(PrincipalId principal, std::optional<std::int64_t> limit, std::int64_t pending) const {
        REQUIRE(scalar(connection.get(), "SELECT count(*) FROM oly_cell.admission_accounts WHERE " +
            admission_scope(principal) + " AND max_pending_bytes IS NOT DISTINCT FROM " +
            (limit ? std::to_string(*limit) : "NULL") + " AND pending_bytes=" + std::to_string(pending)) == 1);
    }
    ~Fixture() {
        store.reset();
        if (!connection || request.tenant.is_nil() || retain_stream) return;
        // Best-effort cleanup restricted to generated identities and the selected free partition.
        if (!request.admission_accounts.empty()) {
            SqlResult removed(PQexec(connection.get(), ("DELETE FROM oly_cell.admission_accounts WHERE " +
                tenant_scope() + " AND pending=0").c_str()));
        }
        for (const char* table : {"authority_provisions", "admission_account_commands",
                                  "quota_accounts", "identity_issuers"}) {
            SqlResult ignored(PQexec(connection.get(), ("DELETE FROM oly_cell." + std::string(table) +
                " WHERE " + tenant_scope()).c_str()));
        }
        SqlResult ignored(PQexec(connection.get(), ("DELETE FROM oly_cell.partitions WHERE " +
            partition_scope() + " AND cell_id=" + sql_id(request.cell)).c_str()));
    }
};

// Distinct full-width principals with the same 64-bit prefix, in known sort order.
Ulid::Bytes numbered_id(unsigned value) {
    Ulid::Bytes bytes{};
    bytes.back() = static_cast<std::byte>(value);
    return bytes;
}
PrincipalId principal_for(unsigned value) {
    return PrincipalId::from_bytes(numbered_id(value));
}
void require_provisioned(const AuthorityProvisionOutcome& outcome, const AuthorityProvisionRequest& request,
                         bool replayed) {
    if (const auto* failure = std::get_if<NotCommitted>(&outcome)) FAIL(failure->reason.code);
    const auto* success = std::get_if<AuthorityProvisioned>(&outcome);
    REQUIRE(success != nullptr);
    REQUIRE(success->replayed == replayed);
    const auto digest = digest_authority_provision(request);
    REQUIRE(digest);
    REQUIRE(success->digest == *digest);
}
} // namespace

TEST_CASE("authority provision canonical digest validates scope and unique quota accounts",
          "[cell_pg][provision][unit]") {
    auto request = request_for_test();
    auto original = digest_authority_provision(request);
    REQUIRE(original);
    std::reverse(request.quotas.begin(), request.quotas.end());
    auto reordered = digest_authority_provision(request);
    REQUIRE(reordered);
    REQUIRE(*reordered == *original);
    const auto differs = [&](AuthorityProvisionRequest changed) {
        auto digest = digest_authority_provision(changed);
        REQUIRE(digest);
        REQUIRE(*digest != *original);
    };
    auto changed = request;
    changed.signing_key.secret[0] ^= std::byte{1}; differs(changed);
    changed = request; changed.epoch = OwnerEpoch{2}; differs(changed);
    changed = request; changed.signing_key.generation = Generation{2}; differs(changed);
    changed = request; changed.signing_key.issue_until = UnixMillis{90000}; differs(changed);
    changed = request; changed.quotas[0].limit_amount++; differs(changed);
    changed = request; changed.quotas[0].unit = "other"; differs(changed);
    changed = request; changed.tenant = TenantId::from_bytes(changed.cell.bytes()); differs(changed);
    changed = request; changed.command = CommandId::from_bytes(changed.cell.bytes()); differs(changed);
    changed = request; changed.partition = PartitionId{18}; differs(changed);
    changed = request; changed.cell = CellId::from_bytes(changed.tenant.bytes()); differs(changed);
    changed = request; changed.issuer_key_reference += "2"; differs(changed);
    changed = request; changed.signing_key.issue_from = UnixMillis{999}; differs(changed);
    changed = request; changed.signing_key.max_window_ms++; differs(changed);

    changed = request; changed.quotas.push_back(changed.quotas.front());
    REQUIRE_FALSE(digest_authority_provision(changed));
    changed = request; changed.quotas.front().limit_amount = -1;
    REQUIRE_FALSE(digest_authority_provision(changed));
    changed = request; changed.quotas.front().unit = std::string("a\0b", 3);
    REQUIRE_FALSE(digest_authority_provision(changed));
    changed = request; changed.issuer_key_reference = std::string("a\0b", 3);
    REQUIRE_FALSE(digest_authority_provision(changed));
    changed = request; changed.quotas.clear();
    REQUIRE(digest_authority_provision(changed));
    for (int i = 0; i < 64; ++i) {
        changed.quotas.push_back({request.quotas.front().principal, "unit" + std::to_string(i), 0});
    }
    REQUIRE(digest_authority_provision(changed));
    changed.quotas.push_back({request.quotas.front().principal, "too-many", 0});
    REQUIRE_FALSE(digest_authority_provision(changed));
}

TEST_CASE("empty admission accounts preserve the pre-admission v1 authority digest",
          "[cell_pg][provision][unit][admission_provision]") {
    auto request = request_for_test();
    request.tenant = TenantId::from_bytes(numbered_id(1));
    request.command = CommandId::from_bytes(numbered_id(2));
    request.cell = CellId::from_bytes(numbered_id(3));
    request.quotas = {{principal_for(4), "a", 100}, {principal_for(4), "z", 200}};
    REQUIRE(request.admission_accounts.empty());
    const auto digest = digest_authority_provision(request);
    REQUIRE(digest);
    REQUIRE(digest->version == 1);
    // Frozen v1 encoding ends immediately after the final monetary quota.
    REQUIRE(digest->hash.str() == "3403f0088c18fde236c3f4ae72c002928dd5182714d1870b3d5df7673af0f6e0");
}

TEST_CASE("authority digest binds each admission principal to its full limit independent of order",
          "[cell_pg][provision][unit][admission_provision]") {
    auto request = request_for_test();
    const auto empty = digest_authority_provision(request);
    REQUIRE(empty);
    request.admission_accounts = {{principal_for(1), 0}, {principal_for(2), 7}};
    const auto original = digest_authority_provision(request);
    REQUIRE(original);
    REQUIRE(*original != *empty);
    std::reverse(request.admission_accounts.begin(), request.admission_accounts.end());
    const auto reordered = digest_authority_provision(request);
    REQUIRE(reordered);
    REQUIRE(*reordered == *original);

    const auto differs = [&](const AuthorityProvisionRequest& changed) {
        const auto digest = digest_authority_provision(changed);
        REQUIRE(digest);
        REQUIRE(*digest != *original);
    };
    auto changed = request;
    changed.admission_accounts[0].max_pending += (std::int64_t{1} << 32);
    differs(changed);
    changed = request;
    changed.admission_accounts[0].principal = principal_for(3);
    differs(changed);
    changed = request;
    std::swap(changed.admission_accounts[0].max_pending, changed.admission_accounts[1].max_pending);
    differs(changed);
    changed = request;
    changed.admission_accounts.pop_back(); // A zero-capacity account is distinct from no account.
    differs(changed);
    changed = request;
    changed.quotas.front().limit_amount++;
    differs(changed);
}

TEST_CASE("authority digest accepts 64 admission principals and rejects invalid accounts",
          "[cell_pg][provision][unit][admission_provision]") {
    auto request = request_for_test();
    const auto invalid = [&] {
        const auto digest = digest_authority_provision(request);
        REQUIRE_FALSE(digest);
        REQUIRE(digest.error().code == "cell.invalid_authority");
    };
    for (unsigned i = 1; i <= 64; ++i) request.admission_accounts.push_back({principal_for(i), 0});
    REQUIRE(digest_authority_provision(request)); // Independent of the monetary quotas.
    request.admission_accounts.push_back({principal_for(65), 1});
    invalid();
    request.admission_accounts = {{principal_for(1), 2}, {principal_for(2), 3}, {principal_for(1), 2}};
    invalid();
    request.admission_accounts.back().max_pending = 4;
    invalid();
    request.admission_accounts = {{PrincipalId{}, 1}};
    invalid();
    request.admission_accounts = {{principal_for(1), -1}};
    invalid();
}

TEST_CASE("omitted byte limits retain the exact count-only v1 authority digest",
          "[cell_pg][unit][admission_byte_provision][provision]") {
    auto request = request_for_test();
    request.tenant = TenantId::from_bytes(numbered_id(1));
    request.command = CommandId::from_bytes(numbered_id(2));
    request.cell = CellId::from_bytes(numbered_id(3));
    request.quotas.clear();
    request.admission_accounts = {{principal_for(5), 7}, {principal_for(4), 0}};
    REQUIRE_FALSE(request.admission_accounts.front().max_pending_bytes.has_value());

    // Independent v1 fixture: the final byte belongs to the last max_pending.
    std::vector<std::byte> bytes;
    const auto u64 = [&](std::uint64_t value) {
        for (int shift = 56; shift >= 0; shift -= 8)
            bytes.push_back(static_cast<std::byte>((value >> shift) & 0xff));
    };
    const auto text = [&](std::string_view value) {
        u64(value.size());
        for (const auto c : value) bytes.push_back(static_cast<std::byte>(c));
    };
    const auto id = [&](unsigned n) {
        const auto raw = numbered_id(n);
        bytes.insert(bytes.end(), raw.begin(), raw.end());
    };
    text("oly.authority.issuer-key.v1");
    id(1); u64(1);
    bytes.insert(bytes.end(), 32, std::byte{0x65});
    const auto fingerprint = sha256(bytes);
    bytes.clear();
    text("oly.authority.provision.v1");
    id(1); u64(17); id(2); id(3); u64(1); u64(1);
    text("test/provision-key");
    u64(1000); u64(100000); u64(5000);
    bytes.insert(bytes.end(), fingerprint.bytes.begin(), fingerprint.bytes.end());
    u64(0); // monetary quotas
    text("oly.authority.admission_accounts.v1");
    u64(2);
    id(4); u64(0);
    id(5); u64(7);
    const auto digest = digest_authority_provision(request);
    REQUIRE(digest);
    REQUIRE(digest->version == 1);
    REQUIRE(digest->hash == sha256(bytes));
}

TEST_CASE("authority digest binds optional full-width byte limits to sorted admission principals",
          "[cell_pg][unit][admission_byte_provision][provision]") {
    auto request = request_for_test();
    request.admission_accounts = {{principal_for(3), 7}, {principal_for(1), 7}, {principal_for(2), 7}};
    const auto digest = [&] {
        const auto result = digest_authority_provision(request);
        REQUIRE(result);
        return *result;
    };
    const auto omitted = digest();
    auto& accounts = request.admission_accounts;
    accounts[0].max_pending_bytes = 0;
    const auto zero = digest();
    REQUIRE(zero != omitted);
    accounts[1].max_pending_bytes = 9;
    const auto low = digest();
    accounts[1].max_pending_bytes = (std::int64_t{1} << 32) + 9;
    const auto high = digest();
    REQUIRE(high != low);
    std::reverse(accounts.begin(), accounts.end());
    REQUIRE(digest() == high);
    std::swap(accounts[0].max_pending_bytes, accounts[2].max_pending_bytes);
    REQUIRE(digest() != high); // Move explicit zero to the previously omitted principal.
    accounts[1].max_pending_bytes = -1;
    const auto invalid = digest_authority_provision(request);
    REQUIRE_FALSE(invalid);
    REQUIRE(invalid.error().code == "cell.invalid_authority");
}

TEST_CASE("admission provisioning commits all accounts and enforces the original command on replay",
          "[integration][cell_pg][provision][admission_provision]") {
    auto f = Fixture::open(AdmissionSchema::quota);
    if (!f) SKIP("OLY_PG_DSN not configured");
    auto& request = f->request;
    const auto a = principal_for(1);
    const auto b = principal_for(2);
    request.admission_accounts = {{b, 0}, {a, 7}};
    auto invalid = request;
    invalid.admission_accounts.push_back({b, 1});
    require_rejected(f->store->provision_authority(invalid), "cell.invalid_authority");
    invalid = request;
    invalid.admission_accounts.front().max_pending = -1;
    require_rejected(f->store->provision_authority(invalid), "cell.invalid_authority");
    REQUIRE(f->count("authority_provisions") == 0);
    REQUIRE(f->count("partitions") == 0);
    require_provisioned(f->store->provision_authority(request), request, false);
    REQUIRE(f->count("partitions") == 1);
    REQUIRE(f->count("identity_issuers") == 1);
    REQUIRE(f->count("quota_accounts") == 2);
    REQUIRE(f->count("admission_accounts") == 2);
    REQUIRE(f->count("authority_provisions") == 1);
    f->require_account(a, 7, 0);
    f->require_account(b, 0, 0);

    auto retry = request;
    std::reverse(retry.admission_accounts.begin(), retry.admission_accounts.end());
    require_provisioned(f->store->provision_authority(retry), request, true);
    retry.admission_accounts.front().max_pending++;
    require_rejected(f->store->provision_authority(retry), "cell.identity_conflict");
    retry = request;
    retry.admission_accounts.clear();
    require_rejected(f->store->provision_authority(retry), "cell.identity_conflict");
    f->require_account(a, 7, 0);
    f->require_account(b, 0, 0);

    SECTION("a missing account is never recreated by replay") {
        sql(f->connection.get(), "DELETE FROM oly_cell.admission_accounts WHERE " + f->admission_scope(b));
        REQUIRE(f->count("admission_accounts") == 1);
        require_rejected(f->store->provision_authority(request), "cell.admission_quota_conflict");
        REQUIRE(f->count("admission_accounts") == 1);
    }
    SECTION("a changed limit is never repaired by replay") {
        sql(f->connection.get(), "UPDATE oly_cell.admission_accounts SET max_pending=5 WHERE " +
            f->admission_scope(b));
        require_rejected(f->store->provision_authority(request), "cell.admission_quota_conflict");
        f->require_account(b, 5, 0);
    }
    f->require_account(a, 7, 0);
    REQUIRE(f->count("authority_provisions") == 1);
}

TEST_CASE("admission provisioning rolls back earlier accounts, quotas, issuer and claim on conflict",
          "[integration][cell_pg][provision][admission_provision]") {
    auto f = Fixture::open(AdmissionSchema::quota);
    if (!f) SKIP("OLY_PG_DSN not configured");
    auto& request = f->request;
    const auto a = principal_for(1);
    const auto b = principal_for(2);
    const auto c = principal_for(3);
    request.admission_accounts = {{a, 1}, {b, 2}, {c, 3}};
    sql(f->connection.get(), "INSERT INTO oly_cell.partitions(partition_id,cell_id,owner_epoch,phase) VALUES (" +
        std::to_string(request.partition.value) + "," + sql_id(request.cell) + ",1,'active')");
    sql(f->connection.get(), "INSERT INTO oly_cell.admission_accounts "
        "(tenant_id,partition_id,principal_id,max_pending) VALUES (" + sql_id(request.tenant) + "," +
        std::to_string(request.partition.value) + "," + sql_id(b) + ",9)");
    require_rejected(f->store->provision_authority(request), "cell.admission_quota_conflict");
    REQUIRE(f->count("partitions") == 1);
    REQUIRE(f->count("identity_issuers") == 0);
    REQUIRE(f->count("quota_accounts") == 0);
    REQUIRE(f->count("authority_provisions") == 0);
    REQUIRE(f->count("admission_accounts") == 1);
    f->require_account(b, 9, 0);

    request.admission_accounts[1].max_pending = 9;
    require_provisioned(f->store->provision_authority(request), request, false);
    REQUIRE(f->count("authority_provisions") == 1);
    REQUIRE(f->count("quota_accounts") == 2);
    REQUIRE(f->count("admission_accounts") == 3);
    f->require_account(a, 1, 0);
    f->require_account(b, 9, 0);
    f->require_account(c, 3, 0);
}

TEST_CASE("concurrent admission provisions with reversed overlapping accounts commit only one command",
          "[integration][cell_pg][provision][admission_provision]") {
    auto f = Fixture::open(AdmissionSchema::quota);
    if (!f) SKIP("OLY_PG_DSN not configured");
    auto& first = f->request;
    auto second = first;
    second.command = CommandId::from_bytes(second.cell.bytes());
    // Both private accounts sort before the shared accounts, so either loser must roll back its insert.
    const auto a = principal_for(3);
    const auto b = principal_for(4);
    first.admission_accounts = {{principal_for(1), 1}, {a, 3}, {b, 4}};
    second.admission_accounts = {{b, 40}, {a, 30}, {principal_for(2), 2}};
    first.quotas.push_back({principal_for(1), "a", 10});
    second.quotas.push_back({principal_for(2), "a", 20});

    std::barrier start(2);
    auto task = std::async(std::launch::async, [&] {
        start.arrive_and_wait();
        return f->store->provision_authority(first);
    });
    start.arrive_and_wait();
    const auto right = f->store->provision_authority(second);
    const auto left = task.get();
    const bool first_won = std::holds_alternative<AuthorityProvisioned>(left);
    REQUIRE(first_won != std::holds_alternative<AuthorityProvisioned>(right));
    const auto& winner = first_won ? first : second;
    require_provisioned(first_won ? left : right, winner, false);
    require_rejected(first_won ? right : left, "cell.admission_quota_conflict");

    // All winning rows must retain their original inserting transaction, even on replay.
    const auto claim = " FROM oly_cell.authority_provisions WHERE " + f->tenant_scope() +
        " AND " + f->partition_scope() + " AND command_id=" + sql_id(winner.command);
    const auto xid = scalar(f->connection.get(), "SELECT xmin::text::bigint" + claim);
    const auto unchanged = " AND xmin::text::bigint=" + std::to_string(xid);
    const auto require_winner_only = [&] {
        REQUIRE(f->count("partitions") == 1);
        REQUIRE(f->count("identity_issuers") == 1);
        REQUIRE(f->count("authority_provisions") == 1);
        REQUIRE(scalar(f->connection.get(), "SELECT count(*)" + claim + unchanged) == 1);
        REQUIRE(f->count("quota_accounts") == 3);
        for (const auto& quota : winner.quotas) {
            REQUIRE(scalar(f->connection.get(), "SELECT count(*) FROM oly_cell.quota_accounts WHERE " +
                f->admission_scope(quota.principal) + " AND unit='" + quota.unit + "' AND limit_amount=" +
                std::to_string(quota.limit_amount) + unchanged) == 1);
        }
        REQUIRE(f->count("admission_accounts") == 3);
        REQUIRE(scalar(f->connection.get(), "SELECT count(*) FROM oly_cell.admission_accounts WHERE " +
            f->tenant_scope() + unchanged) == 3);
        for (const auto& account : winner.admission_accounts)
            f->require_account(account.principal, account.max_pending, 0);
    };
    require_winner_only();
    auto retry = winner;
    std::reverse(retry.admission_accounts.begin(), retry.admission_accounts.end());
    require_provisioned(f->store->provision_authority(retry), winner, true);
    require_winner_only();
}

TEST_CASE("schema 14 provisions mixed byte limits and replays them in reverse order",
          "[integration][cell_pg][admission_byte_provision][provision]") {
    auto f = Fixture::open(AdmissionSchema::bytes);
    if (!f) SKIP("OLY_PG_DSN not configured");
    auto& request = f->request;
    const auto a = principal_for(1);
    const auto b = principal_for(2);
    const auto c = principal_for(3);
    constexpr auto limit = (std::int64_t{1} << 32) + 9;
    request.admission_accounts = {{c, 3, limit}, {a, 1}, {b, 2, 0}};
    auto invalid = request;
    invalid.admission_accounts.front().max_pending_bytes = -1;
    require_rejected(f->store->provision_authority(invalid), "cell.invalid_authority");
    REQUIRE(f->count("authority_provisions") == 0);
    REQUIRE(f->count("admission_accounts") == 0);

    const auto require_original = [&] {
        REQUIRE(f->count("authority_provisions") == 1);
        REQUIRE(f->count("admission_accounts") == 3);
        f->require_account(a, 1, 0);
        f->require_account(b, 2, 0);
        f->require_account(c, 3, 0);
        f->require_bytes(a, std::nullopt, 0);
        f->require_bytes(b, 0, 0);
        f->require_bytes(c, limit, 0);
    };
    require_provisioned(f->store->provision_authority(request), request, false);
    require_original();
    auto retry = request;
    std::reverse(retry.admission_accounts.begin(), retry.admission_accounts.end());
    require_provisioned(f->store->provision_authority(retry), request, true);
    require_original();

    auto changed = request;
    changed.admission_accounts[0].max_pending_bytes = 9;
    require_rejected(f->store->provision_authority(changed), "cell.identity_conflict");
    changed = request;
    changed.admission_accounts[2].max_pending_bytes.reset();
    require_rejected(f->store->provision_authority(changed), "cell.identity_conflict");
    changed = request;
    changed.admission_accounts[1].max_pending_bytes = 0;
    require_rejected(f->store->provision_authority(changed), "cell.identity_conflict");
    require_original();

    // A fresh command cannot install even a zero limit over an existing NULL.
    changed.command = CommandId::from_bytes(request.cell.bytes());
    require_rejected(f->store->provision_authority(changed), "cell.admission_quota_conflict");
    require_original();
    sql(f->connection.get(), "UPDATE oly_cell.admission_accounts SET max_pending_bytes=17 WHERE " +
        f->admission_scope(a));
    require_provisioned(f->store->provision_authority(retry), request, true);
    f->require_bytes(a, 17, 0);
    retry.command = changed.command;
    require_provisioned(f->store->provision_authority(retry), retry, false);
    f->require_bytes(a, 17, 0);

    // An explicit limit must still match on replay, even when only the high bits drift.
    sql(f->connection.get(), "UPDATE oly_cell.admission_accounts SET max_pending_bytes=9 WHERE " +
        f->admission_scope(c));
    require_rejected(f->store->provision_authority(request), "cell.admission_quota_conflict");
    f->require_bytes(c, 9, 0);
    f->require_bytes(b, 0, 0);
    f->require_bytes(a, 17, 0);
    REQUIRE(f->count("authority_provisions") == 2);
}

namespace {
void check_pending_receipt(AdmissionSchema schema) {
    auto f = Fixture::open(schema);
    if (!f) SKIP("OLY_PG_DSN not configured");
    auto& request = f->request;
    UlidFactory ids;
    StreamKey stream{request.tenant, StreamId{}};
    // Pick an unused partition by the real stream mapping before provisioning its owner.
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        stream.stream = StreamId::from_bytes(ids.next().bytes());
        request.partition = partition_for(stream);
        if (f->count("partitions") == 0) break;
    }
    REQUIRE(f->count("partitions") == 0);
    const auto now = scalar(f->connection.get(), "SELECT oly_cell.wall_ms()");
    request.signing_key.issue_from = UnixMillis{now - 1000};
    request.signing_key.issue_until = UnixMillis{now + 120000};
    request.signing_key.max_window_ms = 120000;
    const auto principal = request.quotas.front().principal;
    request.admission_accounts = {{principal, 1}, {principal_for(2), 3}};
    const bool bytes = schema == AdmissionSchema::bytes;
    if (bytes) request.admission_accounts.front().max_pending_bytes = 64;
    require_provisioned(f->store->provision_authority(request), request, false);
    const auto scope = sql_id(stream.tenant) + "," + sql_id(stream.stream) + ",";
    sql(f->connection.get(), "INSERT INTO oly_cell.stream_heads "
        "(tenant_id,stream_id,partition_id,acl_revision,lifecycle) VALUES (" + scope +
        std::to_string(request.partition.value) + ",1,'active')");
    sql(f->connection.get(), "INSERT INTO oly_cell.acl "
        "(tenant_id,stream_id,principal_id,permissions,revision) VALUES (" + scope + sql_id(principal) + ",7,1)");
    f->retain_stream = true;

    const CommitGuard guard{request.partition, request.epoch,
                            {Sequence{0}, Revision{0}, Revision{0}, Revision{1}}, 2};
    const auto admit = [&] {
        const CommandKey key{stream, principal, "provision.admit", CommandId::from_bytes(ids.next().bytes())};
        const auto identity = issue_identity(key, UnixMillis{now}, UnixMillis{now + 60000}, request.signing_key);
        REQUIRE(identity);
        AdmissionRequest admission;
        admission.identity = *identity;
        admission.canonical_input = {std::byte{0x42}, std::byte{0x00}, std::byte{0x43}};
        admission.digest = {request_digest_version, sha256(admission.canonical_input)};
        admission.guard = guard;
        admission.now = UnixMillis{now};
        return f->store->admit(admission);
    };
    const auto first = admit();
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(first));
    const auto& receipt = std::get<ConfirmedReceipt>(first).receipt;
    REQUIRE(receipt.state == CommandState::accepted);
    const auto require_pending = [&] {
        f->require_account(principal, 1, 1);
        if (bytes) f->require_bytes(principal, 64, 3);
    };
    require_pending();

    auto retry = request;
    std::reverse(retry.admission_accounts.begin(), retry.admission_accounts.end());
    require_provisioned(f->store->provision_authority(retry), request, true);
    require_pending();
    retry.command = CommandId::from_bytes(ids.next().bytes());
    require_provisioned(f->store->provision_authority(retry), retry, false);
    require_pending();
    if (bytes) {
        retry.admission_accounts.back().max_pending_bytes = 65;
        require_rejected(f->store->provision_authority(retry), "cell.identity_conflict");
        require_pending();
        retry.command = CommandId::from_bytes(ids.next().bytes());
        require_rejected(f->store->provision_authority(retry), "cell.admission_quota_conflict");
        REQUIRE(f->count("authority_provisions") == 2);
        require_pending();
        retry.admission_accounts.back().max_pending_bytes.reset();
        require_provisioned(f->store->provision_authority(retry), retry, false);
        require_pending();
        require_provisioned(f->store->provision_authority(retry), retry, true);
        require_pending();
    }
    f->require_account(principal_for(2), 3, 0);
    const auto blocked = admit();
    REQUIRE(std::holds_alternative<NotCommitted>(blocked));
    REQUIRE(std::get<NotCommitted>(blocked).reason.code == "cell.admission_quota_exhausted");
    REQUIRE(scalar(f->connection.get(), "SELECT count(*) FROM oly_cell.receipts WHERE " +
        f->admission_scope(principal) + " AND command_id=" + sql_id(receipt.identity.key.command) +
        " AND state='accepted' AND admission_metered") == 1);

    CommitBatch terminal;
    terminal.identity = receipt.identity;
    terminal.digest = receipt.digest;
    terminal.guard = guard;
    terminal.now = UnixMillis{now};
    terminal.result_code = "done";
    terminal.retain_until = UnixMillis{now + 86400000};
    REQUIRE(std::holds_alternative<ConfirmedReceipt>(f->store->commit(terminal)));
    f->require_account(principal, 1, 0);
    if (bytes) f->require_bytes(principal, 64, 0);
}
} // namespace

TEST_CASE("admission provisioning preserves a metered pending receipt across replay and a fresh command",
          "[integration][cell_pg][provision][admission_provision]") {
    check_pending_receipt(AdmissionSchema::quota);
}

TEST_CASE("schema 14 preserves existing byte limits and metered input across provisions and conflicts",
          "[integration][cell_pg][admission_byte_provision][provision]") {
    check_pending_receipt(AdmissionSchema::bytes);
}

TEST_CASE("authority provision first commit and replay preserve quota consumption",
          "[integration][cell_pg][provision]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN not configured");
    const auto first = fixture->store->provision_authority(fixture->request);
    REQUIRE(std::holds_alternative<AuthorityProvisioned>(first));
    REQUIRE_FALSE(std::get<AuthorityProvisioned>(first).replayed);
    REQUIRE(fixture->count("partitions") == 1);
    REQUIRE(fixture->count("identity_issuers") == 1);
    REQUIRE(fixture->count("quota_accounts") == 2);
    REQUIRE(fixture->count("authority_provisions") == 1);
    REQUIRE(scalar(fixture->connection.get(),
        "SELECT octet_length(key_fingerprint) FROM oly_cell.identity_issuers WHERE " +
        fixture->tenant_scope()) == 32);
    sql(fixture->connection.get(), "UPDATE oly_cell.quota_accounts SET used_amount=17,reserved_amount=9 WHERE " +
        fixture->tenant_scope());
    auto replay_request = fixture->request;
    std::reverse(replay_request.quotas.begin(), replay_request.quotas.end());
    const auto replay = fixture->store->provision_authority(replay_request);
    REQUIRE(std::holds_alternative<AuthorityProvisioned>(replay));
    REQUIRE(std::get<AuthorityProvisioned>(replay).replayed);
    REQUIRE(std::get<AuthorityProvisioned>(first).digest == std::get<AuthorityProvisioned>(replay).digest);
    REQUIRE(scalar(fixture->connection.get(),
        "SELECT count(*) FROM oly_cell.quota_accounts WHERE " + fixture->tenant_scope() +
        " AND used_amount=17 AND reserved_amount=9") == 2);
    // A new command may verify identical existing accounts, without replenishing them.
    replay_request.command = CommandId::from_bytes(replay_request.cell.bytes());
    REQUIRE(std::holds_alternative<AuthorityProvisioned>(fixture->store->provision_authority(replay_request)));
    REQUIRE(scalar(fixture->connection.get(),
        "SELECT sum(used_amount+reserved_amount) FROM oly_cell.quota_accounts WHERE " +
        fixture->tenant_scope()) == 52);
}

TEST_CASE("authority provision conflicts reject changed command parameters owner and issuer material",
          "[integration][cell_pg][provision]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN not configured");
    REQUIRE(std::holds_alternative<AuthorityProvisioned>(fixture->store->provision_authority(fixture->request)));
    auto changed = fixture->request;
    changed.quotas.front().limit_amount++;
    require_rejected(fixture->store->provision_authority(changed), "cell.identity_conflict");
    changed = fixture->request;
    changed.signing_key.secret[0] ^= std::byte{1};
    require_rejected(fixture->store->provision_authority(changed), "cell.identity_conflict");
    changed.command = CommandId::from_bytes(changed.cell.bytes());
    require_rejected(fixture->store->provision_authority(changed), "cell.issuer_conflict");
    changed = fixture->request;
    changed.command = CommandId::from_bytes(changed.cell.bytes());
    changed.signing_key.issue_from = UnixMillis{1001}; // Old coverage rule would accept this.
    require_rejected(fixture->store->provision_authority(changed), "cell.issuer_conflict");
    changed = fixture->request;
    changed.command = CommandId::from_bytes(changed.cell.bytes());
    changed.epoch = OwnerEpoch{2};
    require_rejected(fixture->store->provision_authority(changed), "cell.stale_owner");
    REQUIRE(fixture->count("authority_provisions") == 1);
    REQUIRE(fixture->count("quota_accounts") == 2);
}

TEST_CASE("authority provision quota conflict rolls back issuer earlier quota and command claim",
          "[integration][cell_pg][provision]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN not configured");
    const auto& request = fixture->request;
    sql(fixture->connection.get(), "INSERT INTO oly_cell.partitions(partition_id,cell_id,owner_epoch,phase) VALUES (" +
        std::to_string(request.partition.value) + "," + sql_id(request.cell) + ",1,'active')");
    sql(fixture->connection.get(),
        "INSERT INTO oly_cell.quota_accounts(tenant_id,partition_id,principal_id,unit,limit_amount) VALUES (" +
        sql_id(request.tenant) + "," + std::to_string(request.partition.value) + "," +
        sql_id(request.quotas[1].principal) + ",'z',199)");
    require_rejected(fixture->store->provision_authority(request), "cell.quota_conflict");
    REQUIRE(fixture->count("identity_issuers") == 0);
    REQUIRE(fixture->count("authority_provisions") == 0);
    REQUIRE(fixture->count("quota_accounts") == 1); // Earlier sorted 'a' insert rolled back.
    REQUIRE(scalar(fixture->connection.get(), "SELECT limit_amount FROM oly_cell.quota_accounts WHERE " +
        fixture->tenant_scope()) == 199);
    auto corrected = request;
    corrected.quotas[1].limit_amount = 199;
    REQUIRE(std::holds_alternative<AuthorityProvisioned>(fixture->store->provision_authority(corrected)));
}

TEST_CASE("authority provision refuses legacy NULL fingerprint and rolls back new partition",
          "[integration][cell_pg][provision]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN not configured");
    sql(fixture->connection.get(),
        "INSERT INTO oly_cell.identity_issuers(tenant_id,generation,key_reference,issue_from_ms,issue_until_ms,max_window_ms) "
        "VALUES (" + sql_id(fixture->request.tenant) + ",1,'test/provision-key',1000,100000,5000)");
    require_rejected(fixture->store->provision_authority(fixture->request), "cell.issuer_unverified");
    REQUIRE(fixture->count("partitions") == 0);
    REQUIRE(fixture->count("authority_provisions") == 0);
    REQUIRE(fixture->count("quota_accounts") == 0);
    REQUIRE(scalar(fixture->connection.get(), "SELECT count(*) FROM oly_cell.identity_issuers WHERE " +
        fixture->tenant_scope() + " AND key_fingerprint IS NULL") == 1);
}

TEST_CASE("authority provision COMMIT disconnect remains unknown and same request reconciles",
          "[integration][cell_pg][provision][unknown]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN not configured");
    const std::string suffix = fixture->request.command.str();
    const std::string name = "test_provision_disconnect_" + suffix;
    const std::string function = "oly_cell." + name;
    const std::string drop_trigger = "DROP TRIGGER IF EXISTS " + name + " ON oly_cell.authority_provisions";
    const std::string drop_function = "DROP FUNCTION IF EXISTS " + function + "()";
    // Scope the failure injector to this generated tenant; other provisioning is unaffected.
    sql(fixture->connection.get(), "CREATE FUNCTION " + function +
        "() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN PERFORM pg_terminate_backend(pg_backend_pid()); "
        "RETURN NULL; END $$");
    struct Cleanup {
        PGconn* connection;
        std::string trigger;
        std::string function;
        ~Cleanup() {
            if (!connection) return;
            SqlResult a(PQexec(connection, trigger.c_str()));
            SqlResult b(PQexec(connection, function.c_str()));
        }
    } cleanup{fixture->connection.get(), drop_trigger, drop_function};
    sql(fixture->connection.get(), "CREATE CONSTRAINT TRIGGER " + name +
        " AFTER INSERT ON oly_cell.authority_provisions DEFERRABLE INITIALLY DEFERRED "
        "FOR EACH ROW WHEN (NEW.tenant_id=" + sql_id(fixture->request.tenant) +
        ") EXECUTE FUNCTION " + function + "()");
    const auto uncertain = fixture->store->provision_authority(fixture->request);
    REQUIRE(std::holds_alternative<AuthorityProvisionUnknown>(uncertain));
    const auto& unknown = std::get<AuthorityProvisionUnknown>(uncertain);
    REQUIRE(unknown.tenant == fixture->request.tenant);
    REQUIRE(unknown.partition == fixture->request.partition);
    REQUIRE(unknown.command == fixture->request.command);
    REQUIRE(unknown.observation_error.code == "cell.commit_unknown");
    const auto expected_digest = digest_authority_provision(fixture->request);
    REQUIRE(expected_digest);
    REQUIRE(unknown.digest == *expected_digest);
    sql(fixture->connection.get(), drop_trigger);
    sql(fixture->connection.get(), drop_function);
    cleanup.connection = nullptr;
    REQUIRE(fixture->count("authority_provisions") == 0);
    REQUIRE(fixture->count("partitions") == 0);
    REQUIRE(fixture->count("identity_issuers") == 0);
    REQUIRE(fixture->count("quota_accounts") == 0);
    const auto retry = fixture->store->provision_authority(fixture->request);
    REQUIRE(std::holds_alternative<AuthorityProvisioned>(retry));
    const auto replay = fixture->store->provision_authority(fixture->request);
    REQUIRE(std::holds_alternative<AuthorityProvisioned>(replay));
    REQUIRE(std::get<AuthorityProvisioned>(replay).replayed);
    REQUIRE(fixture->count("authority_provisions") == 1);
}

TEST_CASE("authority provision same command concurrency serializes identical and conflicting requests",
          "[integration][cell_pg][provision]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN not configured");
    auto second_request = fixture->request;
    const bool conflicting = GENERATE(false, true);
    if (conflicting) second_request.quotas.front().limit_amount++;
    std::promise<void> start;
    auto ready = start.get_future().share();
    auto first = std::async(std::launch::async, [&] {
        ready.wait(); return fixture->store->provision_authority(fixture->request);
    });
    auto second = std::async(std::launch::async, [&] {
        ready.wait(); return fixture->store->provision_authority(second_request);
    });
    start.set_value();
    auto a = first.get();
    auto b = second.get();
    if (conflicting) {
        REQUIRE(std::holds_alternative<AuthorityProvisioned>(a) != std::holds_alternative<AuthorityProvisioned>(b));
        require_rejected(std::holds_alternative<AuthorityProvisioned>(a) ? b : a, "cell.identity_conflict");
    } else {
        REQUIRE(std::holds_alternative<AuthorityProvisioned>(a));
        REQUIRE(std::holds_alternative<AuthorityProvisioned>(b));
        REQUIRE(std::get<AuthorityProvisioned>(a).replayed != std::get<AuthorityProvisioned>(b).replayed);
    }
    REQUIRE(fixture->count("authority_provisions") == 1);
    REQUIRE(fixture->count("identity_issuers") == 1);
    REQUIRE(fixture->count("quota_accounts") == 2);
}

TEST_CASE("admission reconfiguration digest binds limits retirement and expected configuration",
          "[cell_pg][unit][admission_reconfigure]") {
    UlidFactory ids;
    AdmissionReconfigureRequest request;
    request.tenant = TenantId::from_bytes(ids.next().bytes());
    request.command = CommandId::from_bytes(ids.next().bytes());
    request.partition = PartitionId{17};
    const auto p1 = PrincipalId::from_bytes(ids.next().bytes());
    const auto p2 = PrincipalId::from_bytes(ids.next().bytes());
    request.changes = {
        {p2, 4, std::nullopt, false, 3, std::nullopt, false},
        {p1, 5, (std::int64_t{1} << 40), true, 2, std::int64_t{10}, false}};
    const auto digest = [](const AdmissionReconfigureRequest& r) {
        auto d = digest_admission_reconfigure(r);
        REQUIRE(d);
        return *d;
    };
    const auto base = digest(request);
    REQUIRE(base.version == 1);
    auto reordered = request;
    std::reverse(reordered.changes.begin(), reordered.changes.end());
    REQUIRE(digest(reordered) == base);
    {
        auto changed = request;
        changed.changes[0].max_pending++;
        REQUIRE(digest(changed) != base);
    }
    {
        auto changed = request;
        changed.changes[0].max_pending_bytes = 0;
        REQUIRE(digest(changed) != base);
    }
    {
        auto changed = request;
        changed.changes[1].max_pending_bytes.reset();
        REQUIRE(digest(changed) != base);
    }
    {
        auto changed = request;
        changed.changes[1].retired = false;
        REQUIRE(digest(changed) != base);
    }
    {
        auto changed = request;
        changed.changes[0].expected_max_pending++;
        REQUIRE(digest(changed) != base);
    }
    {
        auto changed = request;
        changed.changes[0].expected_max_pending_bytes = 0;
        REQUIRE(digest(changed) != base);
    }
    {
        auto changed = request;
        changed.changes[1].expected_retired = true;
        REQUIRE(digest(changed) != base);
    }
    const auto invalid = [](const AdmissionReconfigureRequest& r) {
        auto d = digest_admission_reconfigure(r);
        REQUIRE_FALSE(d);
        REQUIRE(d.error().code == "cell.invalid_admission_change");
    };
    invalid([&] {
        auto changed = request;
        changed.changes.clear();
        return changed;
    }());
    invalid([&] {
        auto changed = request;
        changed.changes[0].principal = changed.changes[1].principal;
        return changed;
    }());
    invalid([&] {
        auto changed = request;
        changed.changes[0].max_pending = -1;
        return changed;
    }());
    invalid([&] {
        auto changed = request;
        changed.changes[0].expected_max_pending_bytes = -1;
        return changed;
    }());
    invalid([&] {
        auto changed = request;
        changed.changes[0].principal = PrincipalId{};
        return changed;
    }());
    invalid([&] {
        auto changed = request;
        changed.command = CommandId{};
        return changed;
    }());
    invalid([&] {
        auto changed = request;
        changed.changes.assign(65, request.changes[1]);
        for (unsigned i = 0; i < 65; ++i)
            changed.changes[i].principal = PrincipalId::from_bytes(ids.next().bytes());
        return changed;
    }());
}

TEST_CASE("schema 15 reconfigures and retires admission accounts idempotently without resetting usage",
          "[integration][cell_pg][admission_reconfigure]") {
    auto f = Fixture::open(AdmissionSchema::lifecycle);
    if (!f) SKIP("OLY_PG_DSN not configured");
    auto& request = f->request;
    UlidFactory ids;
    StreamKey stream{request.tenant, StreamId{}};
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        stream.stream = StreamId::from_bytes(ids.next().bytes());
        request.partition = partition_for(stream);
        if (f->count("partitions") == 0) break;
    }
    REQUIRE(f->count("partitions") == 0);
    const auto now = scalar(f->connection.get(), "SELECT oly_cell.wall_ms()");
    request.signing_key.issue_from = UnixMillis{now - 1000};
    request.signing_key.issue_until = UnixMillis{now + 120000};
    request.signing_key.max_window_ms = 120000;
    const auto a = principal_for(1);
    const auto b = principal_for(2);
    request.admission_accounts = {{a, 2, 10}, {b, 3, std::nullopt}};
    require_provisioned(f->store->provision_authority(request), request, false);
    REQUIRE(f->count("admission_account_commands") == 0);

    const auto change = [](PrincipalId p, std::int64_t max_pending,
                           std::optional<std::int64_t> max_bytes, bool retired,
                           std::int64_t expected_pending,
                           std::optional<std::int64_t> expected_bytes, bool expected_retired) {
        return AuthorityAdmissionChange{p, max_pending, max_bytes, retired,
                                        expected_pending, expected_bytes, expected_retired};
    };
    const auto make = [&](CommandId command, std::vector<AuthorityAdmissionChange> changes) {
        AdmissionReconfigureRequest out;
        out.tenant = request.tenant;
        out.partition = request.partition;
        out.command = command;
        out.changes = std::move(changes);
        return out;
    };
    const auto require_state = [&](PrincipalId p, std::int64_t max_pending,
                                   std::optional<std::int64_t> max_bytes, bool retired,
                                   std::int64_t pending, std::int64_t pending_bytes) {
        auto row = sql(f->connection.get(),
            "SELECT max_pending, COALESCE(max_pending_bytes::text, 'null'), pending, pending_bytes, "
            "retired::text FROM oly_cell.admission_accounts WHERE " + f->admission_scope(p));
        REQUIRE(PQntuples(row.get()) == 1);
        REQUIRE(std::string(PQgetvalue(row.get(), 0, 0)) == std::to_string(max_pending));
        REQUIRE(std::string(PQgetvalue(row.get(), 0, 1)) ==
                (max_bytes ? std::to_string(*max_bytes) : "null"));
        REQUIRE(std::stoll(PQgetvalue(row.get(), 0, 2)) == pending);
        REQUIRE(std::stoll(PQgetvalue(row.get(), 0, 3)) == pending_bytes);
        REQUIRE((std::string(PQgetvalue(row.get(), 0, 4)) == "true") == retired);
    };

    const auto cmd1 = make(CommandId::from_bytes(ids.next().bytes()),
        {change(a, 5, 20, true, 2, 10, false), change(b, 4, 8, false, 3, std::nullopt, false)});
    require_reconfigured(f->store->reconfigure_admission_accounts(cmd1), cmd1, false);
    require_state(a, 5, 20, true, 0, 0);
    require_state(b, 4, 8, false, 0, 0);
    REQUIRE(f->count("admission_account_commands") == 1);
    {
        auto audit = f->store->audit_admission_accounts(request.tenant, request.partition);
        REQUIRE(audit);
        REQUIRE(audit->clean());
        REQUIRE(audit->accounts == 2);
        REQUIRE(audit->pending_accounts == 0);
        REQUIRE(audit->pending_account_bytes == 0);
        REQUIRE(audit->metered_pending_receipts == 0);
        REQUIRE(audit->unmetered_pending_receipts == 0);
        auto invalid_tenant = f->store->audit_admission_accounts(TenantId{}, request.partition);
        REQUIRE_FALSE(invalid_tenant);
        REQUIRE(invalid_tenant.error().code == "cell.invalid_audit");
        auto invalid_partition = f->store->audit_admission_accounts(
            request.tenant, PartitionId{virtual_partition_count});
        REQUIRE_FALSE(invalid_partition);
        REQUIRE(invalid_partition.error().code == "cell.invalid_audit");
    }

    auto reversed = cmd1;
    std::reverse(reversed.changes.begin(), reversed.changes.end());
    require_reconfigured(f->store->reconfigure_admission_accounts(reversed), reversed, true);
    require_state(a, 5, 20, true, 0, 0);
    require_state(b, 4, 8, false, 0, 0);
    auto changed = cmd1;
    changed.changes[0].max_pending = 6;
    require_reconfigure_rejected(f->store->reconfigure_admission_accounts(changed),
                                 "cell.identity_conflict");
    auto stale = make(CommandId::from_bytes(ids.next().bytes()), {change(a, 6, 20, true, 2, 10, false)});
    require_reconfigure_rejected(f->store->reconfigure_admission_accounts(stale),
                                 "cell.admission_quota_conflict");
    auto missing = make(CommandId::from_bytes(ids.next().bytes()),
                        {change(principal_for(3), 1, 1, false, 1, 1, false)});
    require_reconfigure_rejected(f->store->reconfigure_admission_accounts(missing),
                                 "cell.admission_account_missing");
    require_state(a, 5, 20, true, 0, 0);
    REQUIRE(f->count("admission_account_commands") == 1);

    auto enabled = make(CommandId::from_bytes(ids.next().bytes()),
                        {change(a, 5, 20, false, 5, 20, true)});
    require_reconfigured(f->store->reconfigure_admission_accounts(enabled), enabled, false);
    require_state(a, 5, 20, false, 0, 0);

    sql(f->connection.get(), "INSERT INTO oly_cell.stream_heads "
        "(tenant_id,stream_id,partition_id,acl_revision,lifecycle) VALUES (" +
        sql_id(stream.tenant) + "," + sql_id(stream.stream) + "," +
        std::to_string(request.partition.value) + ",1,'active')");
    f->retain_stream = true;
    const auto pending_command = CommandId::from_bytes(ids.next().bytes());
    const auto pending_sql = [&](CommandId command) {
        return std::string{"WITH receipt AS (INSERT INTO oly_cell.receipts "
            "(tenant_id,principal_id,stream_id,action,command_id,partition_id,identity_version,"
            "issuer_generation,issued_at_ms,admission_until_ms,identity_authentication,digest_version,"
            "request_digest,state,required_permissions) VALUES (" +
            sql_id(request.tenant) + "," + sql_id(a) + "," + sql_id(stream.stream) +
            ",'provision.pending'," + sql_id(command) + "," +
            std::to_string(request.partition.value) + ",1,1," + std::to_string(now - 500) + "," +
            std::to_string(now + 60000) +
            ",decode(repeat('01',32),'hex'),1,decode(repeat('02',32),'hex'),'accepted',7) RETURNING *) "
            "INSERT INTO oly_cell.inbox(tenant_id,principal_id,stream_id,action,command_id,"
            "ready_at_ms,input_schema,canonical_input) SELECT tenant_id,principal_id,stream_id,action,"
            "command_id,accepted_at_ms,1,'x'::bytea FROM receipt"};
    };
    sql(f->connection.get(), pending_sql(pending_command));
    require_state(a, 5, 20, false, 1, 1);
    {
        auto audit = f->store->audit_admission_accounts(request.tenant, request.partition);
        REQUIRE(audit);
        REQUIRE(audit->clean());
        REQUIRE(audit->accounts == 2);
        REQUIRE(audit->pending_accounts == 1);
        REQUIRE(audit->pending_account_bytes == 1);
        REQUIRE(audit->metered_pending_receipts == 1);
        REQUIRE(audit->metered_pending_bytes == 1);
        REQUIRE(audit->count_only_pending_receipts == 0);
        REQUIRE(audit->unmetered_pending_receipts == 0);
        REQUIRE(audit->account_count_mismatches == 0);
        REQUIRE(audit->account_bytes_mismatches == 0);
        REQUIRE(audit->receipt_bytes_mismatches == 0);
    }

    auto below_count = make(CommandId::from_bytes(ids.next().bytes()),
                            {change(a, 0, 20, false, 5, 20, false)});
    require_reconfigure_rejected(f->store->reconfigure_admission_accounts(below_count),
                                 "cell.admission_limit_below_usage");
    auto below_bytes = make(CommandId::from_bytes(ids.next().bytes()),
                            {change(a, 5, 0, false, 5, 20, false)});
    require_reconfigure_rejected(f->store->reconfigure_admission_accounts(below_bytes),
                                 "cell.admission_limit_below_usage");
    require_state(a, 5, 20, false, 1, 1);

    auto tightened = make(CommandId::from_bytes(ids.next().bytes()),
                          {change(a, 1, 1, false, 5, 20, false)});
    require_reconfigured(f->store->reconfigure_admission_accounts(tightened), tightened, false);
    require_state(a, 1, 1, false, 1, 1);
    auto retired = make(CommandId::from_bytes(ids.next().bytes()),
                        {change(a, 1, 1, true, 1, 1, false)});
    require_reconfigured(f->store->reconfigure_admission_accounts(retired), retired, false);
    require_state(a, 1, 1, true, 1, 1);

    const auto blocked_sql = pending_sql(CommandId::from_bytes(ids.next().bytes()));
    SqlResult blocked(PQexec(f->connection.get(), blocked_sql.c_str()));
    REQUIRE(blocked);
    REQUIRE(PQresultStatus(blocked.get()) == PGRES_FATAL_ERROR);
    const std::string blocked_error = PQresultErrorMessage(blocked.get());
    REQUIRE(blocked_error.find("cell.admission_quota_exhausted") != std::string::npos);
    require_state(a, 1, 1, true, 1, 1);

    sql(f->connection.get(),
        "WITH receipt AS (UPDATE oly_cell.receipts SET state='cancelled', "
        "terminal_at_ms=oly_cell.wall_ms(), retain_until_ms=oly_cell.wall_ms()+86400000 "
        "WHERE tenant_id=" + sql_id(request.tenant) + " AND principal_id=" + sql_id(a) +
        " AND stream_id=" + sql_id(stream.stream) + " AND action='provision.pending' AND command_id=" +
        sql_id(pending_command) + " AND state='accepted' RETURNING tenant_id,principal_id,stream_id,"
        "action,command_id) UPDATE oly_cell.inbox SET state='cancelled', claim_until_ms=NULL "
        "FROM receipt WHERE oly_cell.inbox.tenant_id=receipt.tenant_id AND oly_cell.inbox.principal_id="
        "receipt.principal_id AND oly_cell.inbox.stream_id=receipt.stream_id AND oly_cell.inbox.action="
        "receipt.action AND oly_cell.inbox.command_id=receipt.command_id");
    require_state(a, 1, 1, true, 0, 0);

    // Release must not make the retirement flag vacuous: a retired account with
    // zero usage still refuses new metered admissions.
    {
        SqlResult idle_blocked(PQexec(f->connection.get(),
            pending_sql(CommandId::from_bytes(ids.next().bytes())).c_str()));
        REQUIRE(idle_blocked);
        REQUIRE(PQresultStatus(idle_blocked.get()) == PGRES_FATAL_ERROR);
        REQUIRE(std::string(PQresultErrorMessage(idle_blocked.get()))
                    .find("cell.admission_quota_exhausted") != std::string::npos);
        require_state(a, 1, 1, true, 0, 0);
    }

    // Exact replay of the earlier command is claim-only and never rewrites newer state.
    require_reconfigured(f->store->reconfigure_admission_accounts(cmd1), cmd1, true);
    require_state(a, 1, 1, true, 0, 0);
    require_state(b, 4, 8, false, 0, 0);
    REQUIRE(f->count("admission_account_commands") == 4);

    auto reprovision = request;
    reprovision.command = CommandId::from_bytes(ids.next().bytes());
    reprovision.admission_accounts = {{a, 1, 1}};
    require_provisioned(f->store->provision_authority(reprovision), reprovision, false);
    require_state(a, 1, 1, true, 0, 0);

    // Retiring an account with a live command preserves its occupancy, and the
    // store cancellation path releases count and bytes while the account stays retired.
    {
        const auto enable = make(CommandId::from_bytes(ids.next().bytes()),
                                 {change(a, 1, 1, false, 1, 1, true)});
        require_reconfigured(f->store->reconfigure_admission_accounts(enable), enable, false);
        require_state(a, 1, 1, false, 0, 0);
        const auto live = CommandId::from_bytes(ids.next().bytes());
        sql(f->connection.get(), pending_sql(live));
        require_state(a, 1, 1, false, 1, 1);
        const auto retire_live = make(CommandId::from_bytes(ids.next().bytes()),
                                      {change(a, 1, 1, true, 1, 1, false)});
        require_reconfigured(f->store->reconfigure_admission_accounts(retire_live),
                             retire_live, false);
        require_state(a, 1, 1, true, 1, 1);
        sql(f->connection.get(),
            "INSERT INTO oly_cell.acl(tenant_id,stream_id,principal_id,permissions,revision) "
            "VALUES (" + sql_id(request.tenant) + "," + sql_id(stream.stream) + "," +
            sql_id(a) + ",7,1) ON CONFLICT (tenant_id,stream_id,principal_id) DO UPDATE "
            "SET permissions=EXCLUDED.permissions");
        CancelCommandRequest cancel;
        cancel.key = {stream, a, "provision.pending", live};
        cancel.actor = a;
        cancel.owner_epoch = request.epoch;
        cancel.required_permissions = 2;
        cancel.retention_ms = 3600000;
        auto outcome = f->store->cancel_command(cancel);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(outcome));
        const auto& cancelled = std::get<ConfirmedReceipt>(outcome);
        REQUIRE_FALSE(cancelled.replayed);
        REQUIRE(cancelled.receipt.state == CommandState::cancelled);
        require_state(a, 1, 1, true, 0, 0);
        auto replay = f->store->cancel_command(cancel);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(replay));
        REQUIRE(std::get<ConfirmedReceipt>(replay).replayed);
        require_state(a, 1, 1, true, 0, 0);
    }

    // Signed 64-bit upper bounds round-trip through digest, database bigint, and
    // state verification without narrowing or treating INT64_MAX as nullable.
    {
        constexpr auto imax = std::numeric_limits<std::int64_t>::max();
        const auto widen = make(CommandId::from_bytes(ids.next().bytes()),
                                {change(b, imax, std::nullopt, false, 4, 8, false)});
        require_reconfigured(f->store->reconfigure_admission_accounts(widen), widen, false);
        require_state(b, imax, std::nullopt, false, 0, 0);
        const auto bytes_max = make(CommandId::from_bytes(ids.next().bytes()),
                                    {change(b, imax, imax, false, imax, std::nullopt, false)});
        require_reconfigured(f->store->reconfigure_admission_accounts(bytes_max), bytes_max, false);
        require_state(b, imax, imax, false, 0, 0);
        REQUIRE(f->count("admission_account_commands") == 8);
    }

    // A receipt for a principal without an account remains visible as unmetered
    // backlog (predating strict accounts or admitted in non-strict mode) and does
    // not poison the counter invariants.
    {
        const auto c = principal_for(3);
        const auto unmetered = CommandId::from_bytes(ids.next().bytes());
        sql(f->connection.get(),
            "WITH receipt AS (INSERT INTO oly_cell.receipts "
            "(tenant_id,principal_id,stream_id,action,command_id,partition_id,identity_version,"
            "issuer_generation,issued_at_ms,admission_until_ms,identity_authentication,digest_version,"
            "request_digest,state,required_permissions) VALUES (" +
            sql_id(request.tenant) + "," + sql_id(c) + "," + sql_id(stream.stream) +
            ",'provision.unmetered'," + sql_id(unmetered) + "," +
            std::to_string(request.partition.value) + ",1,1," + std::to_string(now - 500) +
            "," + std::to_string(now + 60000) +
            ",decode(repeat('01',32),'hex'),1,decode(repeat('02',32),'hex'),'accepted',1) RETURNING *) "
            "INSERT INTO oly_cell.inbox(tenant_id,principal_id,stream_id,action,command_id,"
            "ready_at_ms,input_schema,canonical_input) SELECT tenant_id,principal_id,stream_id,"
            "action,command_id,accepted_at_ms,1,'legacy'::bytea FROM receipt");
        auto audit = f->store->audit_admission_accounts(request.tenant, request.partition);
        REQUIRE(audit);
        REQUIRE(audit->clean());
        REQUIRE(audit->accounts == 2);
        REQUIRE(audit->pending_accounts == 0);
        REQUIRE(audit->pending_account_bytes == 0);
        REQUIRE(audit->metered_pending_receipts == 0);
        REQUIRE(audit->unmetered_pending_receipts == 1);
        REQUIRE(audit->unmetered_pending_input_bytes == 6);
        REQUIRE(audit->account_count_mismatches == 0);
        REQUIRE(audit->account_bytes_mismatches == 0);
        REQUIRE(audit->receipt_bytes_mismatches == 0);
    }
}
