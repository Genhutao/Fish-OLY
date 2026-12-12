// Real PostgreSQL tests require OLY_PG_DSN and migrations 0001..0005 already applied.
// This fixture never applies migrations; use a disposable integration database.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/core/ulid.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <libpq-fe.h>

#include <algorithm>
#include <cstdlib>
#include <future>
#include <memory>
#include <string>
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
struct Fixture {
    Connection connection;
    std::unique_ptr<PostgresCellStore> store;
    AuthorityProvisionRequest request;

    static std::unique_ptr<Fixture> open() {
        const char* dsn = std::getenv("OLY_PG_DSN");
        if (!dsn || !*dsn) return nullptr;
        auto fixture = std::make_unique<Fixture>();
        fixture->connection.reset(PQconnectdb(dsn));
        REQUIRE(fixture->connection);
        REQUIRE(PQstatus(fixture->connection.get()) == CONNECTION_OK);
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
    ~Fixture() {
        store.reset();
        if (!connection || request.tenant.is_nil()) return;
        // Best-effort cleanup restricted to generated identities and the selected free partition.
        for (const char* table : {"authority_provisions", "quota_accounts", "identity_issuers"}) {
            SqlResult ignored(PQexec(connection.get(), ("DELETE FROM oly_cell." + std::string(table) +
                " WHERE " + tenant_scope()).c_str()));
        }
        SqlResult ignored(PQexec(connection.get(), ("DELETE FROM oly_cell.partitions WHERE " +
            partition_scope() + " AND cell_id=" + sql_id(request.cell)).c_str()));
    }
};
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
