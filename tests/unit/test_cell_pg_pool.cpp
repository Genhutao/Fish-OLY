// Real PostgreSQL pool tests: opt in with OLY_PG_POOL_DSN pointing at a disposable
// loopback oly_continuous_test database. Only generated tenants/rows are changed.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/core/ulid.hpp>
#include <catch2/catch_test_macros.hpp>
#include <libpq-fe.h>

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

using namespace oly;
using namespace oly::cell;
using namespace std::chrono_literals;

namespace {

using Connection = std::unique_ptr<PGconn, decltype(&PQfinish)>;
using Rows = std::unique_ptr<PGresult, decltype(&PQclear)>;

std::optional<std::string> pool_database() {
    const char* dsn = std::getenv("OLY_PG_POOL_DSN");
    if (!dsn || !*dsn) return std::nullopt;
    char* error = nullptr;
    std::unique_ptr<PQconninfoOption, decltype(&PQconninfoFree)> options(PQconninfoParse(dsn, &error), &PQconninfoFree);
    if (error) PQfreemem(error);
    REQUIRE(options);
    const auto value = [&](std::string_view key) -> std::string_view {
        for (auto* option = options.get(); option->keyword; ++option) {
            if (key == option->keyword) return option->val ? option->val : "";
        }
        return {};
    };
    REQUIRE(value("service").empty());
    REQUIRE(value("dbname") == "oly_continuous_test");
    REQUIRE(value("user") == "postgres");
    REQUIRE((value("host").empty() || value("host") == "127.0.0.1" || value("host") == "localhost"));
    REQUIRE((value("hostaddr").empty() || value("hostaddr") == "127.0.0.1"));
    REQUIRE((!value("host").empty() || !value("hostaddr").empty()));
    const auto port = value("port");
    REQUIRE_FALSE(port.empty());
    unsigned parsed_port{};
    const auto parsed = std::from_chars(port.data(), port.data() + port.size(), parsed_port);
    REQUIRE(parsed.ec == std::errc{});
    REQUIRE(parsed.ptr == port.data() + port.size());
    REQUIRE((parsed_port > 0 && parsed_port <= 65535));
    std::string conninfo;
    for (auto* option = options.get(); option->keyword; ++option) {
        if (!option->val) continue;
        conninfo += std::string(option->keyword) + "='";
        for (const char* c = option->val; *c; ++c) {
            if (*c == '\\' || *c == '\'') conninfo.push_back('\\');
            conninfo.push_back(*c);
        }
        conninfo += "' ";
    }
    return conninfo + "hostaddr=127.0.0.1 connect_timeout=2 sslmode=disable gssencmode=disable";
}

Rows sql(PGconn* conn, const std::string& statement) {
    Rows result(PQexec(conn, statement.c_str()), &PQclear);
    REQUIRE(result);
    INFO(PQresultErrorMessage(result.get()));
    REQUIRE((PQresultStatus(result.get()) == PGRES_COMMAND_OK || PQresultStatus(result.get()) == PGRES_TUPLES_OK));
    return result;
}

Connection connect(const std::string& dsn) {
    Connection result(PQconnectdb(dsn.c_str()), &PQfinish);
    REQUIRE(result);
    REQUIRE(PQstatus(result.get()) == CONNECTION_OK);
    sql(result.get(), "SET statement_timeout = 3000");
    return result;
}

template<class Id>
std::string hex_id(const Id& id) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string value;
    for (const auto byte : id.bytes()) {
        const auto b = std::to_integer<unsigned>(byte);
        value.push_back(digits[b >> 4]);
        value.push_back(digits[b & 15]);
    }
    return value;
}

struct Input {
    TenantId tenant;
    CellId owner;
    PartitionId partition;
    OwnerEpoch epoch{1};
    IdentitySigningKey key;

    Result<void> provision(PostgresCellStore& store) const {
        return store.ensure_authority(partition, owner, epoch, tenant, key, "pool-test-key");
    }
};

struct Fixture {
    explicit Fixture(std::string dsn_in)
        : dsn(std::move(dsn_in)), control(connect(dsn)), monitor(connect(dsn)) {
        auto schema = sql(control.get(), "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 1");
        REQUIRE(PQntuples(schema.get()) == 1);
        REQUIRE(std::string_view(PQgetvalue(schema.get(), 0, 0)) == cell_schema_candidate);
    }
    Input input(std::optional<PartitionId> different_from = std::nullopt) {
        Input result;
        do {
            result.tenant = TenantId::from_bytes(ids.next().bytes());
            const StreamKey stream{result.tenant, StreamId::from_bytes(ids.next().bytes())};
            result.partition = partition_for(stream);
        } while (different_from && result.partition == *different_from);
        result.owner = CellId::from_bytes(ids.next().bytes());
        sql(control.get(), "INSERT INTO oly_cell.partitions(partition_id, cell_id, owner_epoch, phase) VALUES (" +
            std::to_string(result.partition.value) + ", decode('" + hex_id(result.owner) +
            "', 'hex'), 1, 'active') ON CONFLICT (partition_id) DO NOTHING");
        auto row = sql(control.get(), "SELECT encode(cell_id, 'hex'), owner_epoch, phase::text FROM oly_cell.partitions "
            "WHERE partition_id = " + std::to_string(result.partition.value));
        REQUIRE(PQntuples(row.get()) == 1);
        REQUIRE(std::string_view(PQgetvalue(row.get(), 0, 2)) == "active");
        const std::string hex = PQgetvalue(row.get(), 0, 0);
        Ulid::Bytes bytes{};
        REQUIRE(hex.size() == bytes.size() * 2);
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            unsigned byte{};
            const auto parsed = std::from_chars(hex.data() + i * 2, hex.data() + i * 2 + 2, byte, 16);
            REQUIRE(parsed.ec == std::errc{});
            bytes[i] = static_cast<std::byte>(byte);
        }
        result.owner = CellId::from_bytes(bytes);
        result.epoch = OwnerEpoch{std::stoll(PQgetvalue(row.get(), 0, 1))};
        result.key.generation = Generation{1};
        result.key.issue_from = UnixMillis{1};
        result.key.issue_until = UnixMillis{2000000000000LL};
        result.key.max_window_ms = 60000;
        return result;
    }
    PostgresStoreOptions options(int size) const {
        PostgresStoreOptions result;
        result.connection_string = dsn;
        result.pool_size = size;
        result.pool_acquire_timeout_ms = 150;
        result.connect_timeout_seconds = 2;
        result.client_query_timeout_ms = 3000;
        result.statement_timeout_ms = 0;
        result.lock_timeout_ms = 0;
        return result;
    }
    bool issuer_exists(const Input& input) {
        auto result = sql(monitor.get(), "SELECT 1 FROM oly_cell.identity_issuers WHERE tenant_id = decode('" +
                          hex_id(input.tenant) + "', 'hex') AND generation = 1");
        return PQntuples(result.get()) == 1;
    }
    int blocked_pid() {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        do {
            auto result = sql(monitor.get(), "SELECT pid FROM pg_stat_activity WHERE " +
                std::to_string(PQbackendPID(control.get())) + " = ANY(pg_blocking_pids(pid))");
            if (PQntuples(result.get()) == 1) return std::stoi(PQgetvalue(result.get(), 0, 0));
            std::this_thread::sleep_for(10ms);
        } while (std::chrono::steady_clock::now() < deadline);
        return 0;
    }
    std::string dsn;
    Connection control;
    Connection monitor;
    UlidFactory ids;
};

struct RowBlock {
    RowBlock(PGconn* conn_in, PartitionId partition) : conn(conn_in) {
        sql(conn, "BEGIN");
        sql(conn, "SELECT 1 FROM oly_cell.partitions WHERE partition_id = " +
            std::to_string(partition.value) + " FOR UPDATE");
    }
    ~RowBlock() { release(); }
    void release() noexcept {
        if (!conn) return;
        if (auto* result = PQexec(conn, "ROLLBACK")) PQclear(result);
        conn = nullptr;
    }
    PGconn* conn;
};

// No Catch assertions on the worker. Unblock before join even if REQUIRE unwinds.
class ProvisionWorker {
public:
    ProvisionWorker(RowBlock& block, const Input& input, PostgresCellStore& store)
        : block_(block), outcome_(promise_.get_future()), worker_([this, input, &store] {
            try { promise_.set_value(input.provision(store)); }
            catch (...) { promise_.set_exception(std::current_exception()); }
        }) {}
    ~ProvisionWorker() {
        block_.release();
        if (worker_.joinable()) worker_.join();
    }
    Result<void> finish() {
        block_.release();
        worker_.join();
        return outcome_.get();
    }
    bool ready(std::chrono::milliseconds budget) { return outcome_.wait_for(budget) == std::future_status::ready; }
private:
    RowBlock& block_;
    std::promise<Result<void>> promise_;
    std::future<Result<void>> outcome_;
    std::thread worker_;
};

} // namespace

TEST_CASE("PostgreSQL validates bounded pool options before connecting", "[cell_pg][pool]") {
    PostgresStoreOptions options;
    options.connection_string = "hostaddr=127.0.0.1 port=1 dbname=unused";
    REQUIRE(options.pool_size == 1);
    SECTION("empty pool") { options.pool_size = 0; }
    SECTION("negative pool") { options.pool_size = -1; }
    SECTION("oversized pool") { options.pool_size = 65; }
    SECTION("zero acquire budget") { options.pool_acquire_timeout_ms = 0; }
    SECTION("negative acquire budget") { options.pool_acquire_timeout_ms = -1; }
    auto opened = PostgresCellStore::open(options);
    REQUIRE_FALSE(opened);
    REQUIRE(opened.error().code == "cell.invalid_options");
}

TEST_CASE("PostgreSQL pool one saturation is bounded backpressure before COMMIT", "[integration][cell_pg][pool]") {
    auto dsn = pool_database();
    if (!dsn) SKIP("set OLY_PG_POOL_DSN to the dedicated loopback oly_continuous_test database with explicit port");
    Fixture fixture(*dsn);
    auto held = fixture.input();
    auto other = fixture.input(held.partition);
    auto opened = PostgresCellStore::open(fixture.options(1));
    REQUIRE(opened);
    RowBlock block(fixture.control.get(), held.partition);
    ProvisionWorker worker(block, held, **opened);
    REQUIRE(fixture.blocked_pid() > 0); // Lease held inside a real transaction, not a timed sleep.
    const auto start = std::chrono::steady_clock::now();
    auto saturated = other.provision(**opened);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    REQUIRE_FALSE(saturated);
    REQUIRE(saturated.error().code == "cell.pool_exhausted");
    REQUIRE(elapsed >= 100ms);
    REQUIRE(elapsed < 1500ms);
    REQUIRE_FALSE(fixture.issuer_exists(other));
    // A waiting write must retain NotCommitted rather than becoming UnknownCommit.
    UlidFactory ids;
    AdmissionRequest admission;
    admission.identity.key.resource = StreamKey{TenantId::from_bytes(ids.next().bytes()),
                                                StreamId::from_bytes(ids.next().bytes())};
    admission.identity.key.principal = PrincipalId::from_bytes(ids.next().bytes());
    admission.identity.key.action = "pool-test";
    admission.identity.key.command = CommandId::from_bytes(ids.next().bytes());
    admission.identity.issuer_generation = Generation{1};
    admission.identity.issued_at = UnixMillis{1};
    admission.identity.admission_until = UnixMillis{2};
    admission.identity.authentication.bytes[0] = std::byte{1};
    admission.digest.hash.bytes[0] = std::byte{1};
    admission.guard.partition = partition_for(admission.identity.key.resource);
    admission.guard.epoch = OwnerEpoch{1};
    admission.guard.required_permissions = 1;
    auto write = (*opened)->admit(admission);
    REQUIRE(std::holds_alternative<NotCommitted>(write));
    REQUIRE(std::get<NotCommitted>(write).reason.code == "cell.pool_exhausted");
    REQUIRE_FALSE(worker.ready(0ms));
    REQUIRE(worker.finish());
    REQUIRE(fixture.issuer_exists(held));
    REQUIRE(other.provision(**opened));
    REQUIRE(fixture.issuer_exists(other));
}

TEST_CASE("PostgreSQL pool two keeps unrelated partition transactions independent", "[integration][cell_pg][pool]") {
    auto dsn = pool_database();
    if (!dsn) SKIP("set OLY_PG_POOL_DSN to the dedicated loopback oly_continuous_test database with explicit port");
    Fixture fixture(*dsn);
    auto held = fixture.input();
    auto other = fixture.input(held.partition);
    auto opened = PostgresCellStore::open(fixture.options(2));
    REQUIRE(opened);
    RowBlock block(fixture.control.get(), held.partition);
    ProvisionWorker worker(block, held, **opened);
    const int first_pid = fixture.blocked_pid();
    REQUIRE(first_pid > 0);
    REQUIRE(other.provision(**opened));
    REQUIRE_FALSE(worker.ready(0ms));
    REQUIRE(fixture.issuer_exists(other));
    REQUIRE_FALSE(fixture.issuer_exists(held)); // The other COMMIT did not commit this transaction.
    REQUIRE(fixture.blocked_pid() == first_pid);
    REQUIRE(worker.finish());
    REQUIRE(fixture.issuer_exists(held));
    REQUIRE(held.provision(**opened));
    REQUIRE(other.provision(**opened));
}

TEST_CASE("PostgreSQL pool replaces a failed leased connection without leaking transactions", "[integration][cell_pg][pool]") {
    auto dsn = pool_database();
    if (!dsn) SKIP("set OLY_PG_POOL_DSN to the dedicated loopback oly_continuous_test database with explicit port");
    Fixture fixture(*dsn);
    auto held = fixture.input();
    auto other = fixture.input(held.partition);
    auto options = fixture.options(1);
    bool terminate = false;
    SECTION("server disconnect") { terminate = true; }
    SECTION("client query deadline") { options.client_query_timeout_ms = 700; }
    auto opened = PostgresCellStore::open(options);
    REQUIRE(opened);
    RowBlock block(fixture.control.get(), held.partition);
    ProvisionWorker worker(block, held, **opened);
    const int old_pid = fixture.blocked_pid();
    REQUIRE(old_pid > 0);
    if (terminate) {
        auto killed = sql(fixture.monitor.get(), "SELECT pg_terminate_backend(" + std::to_string(old_pid) + ")");
        REQUIRE(std::string_view(PQgetvalue(killed.get(), 0, 0)) == "t");
    }
    REQUIRE(worker.ready(2500ms));
    auto failed = worker.finish();
    REQUIRE_FALSE(failed);
    REQUIRE(failed.error().code != "cell.commit_unknown"); // Failure occurred before COMMIT.
    if (!terminate) REQUIRE(failed.error().code == "cell.timeout");
    REQUIRE_FALSE(fixture.issuer_exists(held));
    REQUIRE(other.provision(**opened)); // New session, not reuse of a partial/failed transaction.
    REQUIRE(fixture.issuer_exists(other));
    REQUIRE_FALSE(fixture.issuer_exists(held));
    RowBlock replacement_block(fixture.control.get(), held.partition);
    ProvisionWorker replacement(replacement_block, held, **opened);
    const int new_pid = fixture.blocked_pid();
    REQUIRE(new_pid > 0);
    REQUIRE(new_pid != old_pid);
    REQUIRE(replacement.finish());
    REQUIRE(fixture.issuer_exists(held));
}
