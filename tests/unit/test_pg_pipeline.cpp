// Shared PostgreSQL plumbing tests: parameter encoding, monotonic deadlines, error
// classification and the two pool modes. The real-PostgreSQL sections opt in with
// OLY_PG_DSN (the same disposable loopback database as the other *_pg tests) and only
// execute session-local statements; they never write persistent rows.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <oly/cell/command_identity.hpp>
#include <oly/core/hash.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/pg/libpq.hpp>
#include <oly/pg/pool.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

using namespace oly;
using namespace oly::pg;

namespace {

std::optional<std::string> integration_dsn() {
    const char* dsn = std::getenv("OLY_PG_DSN");
    if (!dsn || !*dsn) return std::nullopt;
    return std::string{dsn};
}

PoolOptions pool_options(std::string dsn, int pool_size = 1, int acquire_timeout_ms = 250,
                         int statement_timeout_ms = 0, int lock_timeout_ms = 0) {
    PoolOptions options;
    options.connection_string = std::move(dsn);
    options.pool_size = pool_size;
    options.pool_acquire_timeout_ms = acquire_timeout_ms;
    options.statement_timeout_ms = statement_timeout_ms;
    options.lock_timeout_ms = lock_timeout_ms;
    return options;
}

PrincipalId fixed_principal() {
    Ulid::Bytes bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<std::byte>(0x10 + i);
    }
    return PrincipalId::from_bytes(bytes);
}

} // namespace

TEST_CASE("pg Params encode text, null, hex bytea and doubles deterministically",
          "[pg][pipeline]") {
    ContentId content;
    for (std::size_t i = 0; i < content.bytes.size(); ++i) {
        content.bytes[i] = static_cast<std::byte>(i);
    }
    cell::RequestDigest digest;
    digest.hash = content;

    Params params;
    params.add("alpha");
    params.add_i32(-7);
    params.add_i64(-9007199254740993LL);
    params.add_u64(18446744073709551615ull);
    params.add_bool(true);
    params.add_bool(false);
    params.add_null();
    params.add_optional_i64(std::nullopt);
    params.add_optional_i64(std::int64_t{12});
    params.add_id(fixed_principal());
    params.add_digest(digest);
    params.add_request_digest(digest);
    params.add_content(content);
    params.add_raw16(fixed_principal().bytes());
    params.add_optional_double(0.1);
    params.add_optional_double(std::nullopt);
    params.add_i64(0);

    REQUIRE(params.size() == 17);
    const char* const* values = params.data();
    CHECK(std::string_view{values[0]} == "alpha");
    CHECK(std::string_view{values[1]} == "-7");
    CHECK(std::string_view{values[2]} == "-9007199254740993");
    CHECK(std::string_view{values[3]} == "18446744073709551615");
    CHECK(std::string_view{values[4]} == "true");
    CHECK(std::string_view{values[5]} == "false");
    CHECK(values[6] == nullptr);
    CHECK(values[7] == nullptr);
    CHECK(std::string_view{values[8]} == "12");
    CHECK(std::string_view{values[9]} == "\\x101112131415161718191a1b1c1d1e1f");
    CHECK(std::string_view{values[10]} ==
          "\\x000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    CHECK(std::string_view{values[11]} == std::string_view{values[10]});
    CHECK(std::string_view{values[12]} == std::string_view{values[10]});
    CHECK(std::string_view{values[13]} == std::string_view{values[9]});
    CHECK(std::strtod(values[14], nullptr) == 0.1);
    CHECK(values[15] == nullptr);
    CHECK(std::string_view{values[16]} == "0");
}

TEST_CASE("pg Deadline is monotonic and zero budget reports exhausted", "[pg][pipeline]") {
    Deadline expired(0);
    CHECK_FALSE(expired.remaining_ms().has_value());

    Deadline budget(5000);
    const auto first = budget.remaining_ms();
    REQUIRE(first.has_value());
    CHECK(*first >= 1);
    CHECK(*first <= 5000);
    const auto second = budget.remaining_ms();
    REQUIRE(second.has_value());
    CHECK(*second <= *first);
    CHECK(*second >= 1);
}

TEST_CASE("pg error classification keeps profile prefix and policy rules", "[pg][pipeline]") {
    const std::optional<std::string> dsn = integration_dsn();
    if (!dsn) SKIP("OLY_PG_DSN not set");
    PGconn* raw = PQconnectdb(dsn->c_str());
    REQUIRE(raw != nullptr);
    REQUIRE(PQstatus(raw) == CONNECTION_OK);
    struct Close {
        PGconn* conn{};
        ~Close() {
            if (conn) PQfinish(conn);
        }
    } guard{raw};

    constexpr ErrorProfile policy_profile{"probe"};
    constexpr ErrorProfile plain_profile{"memory", false, false, false};

    auto policy = execute_simple(policy_profile, raw,
                                 "DO $$ BEGIN RAISE EXCEPTION 'probe.denied'; END $$;");
    REQUIRE_FALSE(policy);
    CHECK(policy.error().code == "probe.denied");
    CHECK(policy.error().message == "probe policy rejected the operation: statement");

    auto plain = execute_simple(plain_profile, raw,
                                "DO $$ BEGIN RAISE EXCEPTION 'probe.denied'; END $$;");
    REQUIRE_FALSE(plain);
    CHECK(plain.error().code == "memory.storage_error");
    CHECK(plain.error().message ==
          "memory PostgreSQL operation failed (sqlstate P0001): statement");

    // SQLSTATE 22003 (bigint out of range): mapped when numeric range is classified.
    auto overflow_policy =
        execute_simple(policy_profile, raw, "SELECT 9223372036854775807::bigint + 1");
    REQUIRE_FALSE(overflow_policy);
    CHECK(overflow_policy.error().code == "probe.invalid_input");
    CHECK(overflow_policy.error().message ==
          "probe PostgreSQL operation failed (sqlstate 22003): statement");
    auto overflow_plain =
        execute_simple(plain_profile, raw, "SELECT 9223372036854775807::bigint + 1");
    REQUIRE_FALSE(overflow_plain);
    CHECK(overflow_plain.error().code == "memory.storage_error");

    // Policy codes must stay bounded to plain lower-case tokens.
    auto malformed = execute_simple(policy_profile, raw,
                                    "DO $$ BEGIN RAISE EXCEPTION 'probe.Bad Code'; END $$;");
    REQUIRE_FALSE(malformed);
    CHECK(malformed.error().code == "probe.policy_rejected");
    CHECK(malformed.error().message ==
          "probe PostgreSQL operation failed (sqlstate P0001): statement");
}

TEST_CASE("pg ConnectionPool enforces bounds and closed-aware release semantics",
          "[integration][pg][pipeline]") {
    const std::optional<std::string> dsn = integration_dsn();
    if (!dsn) SKIP("OLY_PG_DSN not set");
    constexpr ErrorProfile probe{"probe"};

    SECTION("lazy pool bounds slots, adopts a primed slot and reuses it after release") {
        ConnectionPool pool(
            pool_options(*dsn, 1, 120, 4321, 1234),
            PoolVocabulary{"probe.unavailable", "cannot open", "probe.pool_exhausted",
                           "probe connection pool is exhausted", "", ""},
            PoolMode::lazy);
        PGconn* first_raw = pool.open_connection();
        REQUIRE(first_raw != nullptr);
        pool.adopt_first(first_raw);
        {
            auto first = pool.acquire();
            REQUIRE(first.has_value());
            CHECK(first->conn == first_raw);
            auto show =
                execute_simple(probe, first->conn, "SHOW statement_timeout");
            REQUIRE(show.has_value());
            CHECK(text_at(show->get(), 0, 0) == "4321ms");
            auto lock_show = execute_simple(probe, first->conn, "SHOW lock_timeout");
            REQUIRE(lock_show.has_value());
            CHECK(text_at(lock_show->get(), 0, 0) == "1234ms");

            auto second = pool.acquire();
            REQUIRE_FALSE(second.has_value());
            CHECK(second.error().code == "probe.pool_exhausted");
            CHECK(second.error().message == "probe connection pool is exhausted");
        }
        auto again = pool.acquire();
        REQUIRE(again.has_value());
        CHECK(again->conn == first_raw);
    }

    SECTION("closeable pool rolls back aborted leases and rejects acquire after close") {
        ConnectionPool pool(
            pool_options(*dsn, 1, 120, 2000, 1234),
            PoolVocabulary{"probe.storage_unavailable", "cannot open",
                           "probe.pool_exhausted", "probe connection pool is exhausted",
                           "probe.unavailable", "probe store is closed"},
            PoolMode::closeable);
        {
            auto lease = pool.acquire();
            REQUIRE(lease.has_value());
            auto show = execute_simple(probe, lease->conn, "SHOW lock_timeout");
            REQUIRE(show.has_value());
            CHECK(text_at(show->get(), 0, 0) == "1234ms");
            auto begun = execute_simple(probe, lease->conn, "BEGIN");
            REQUIRE(begun.has_value());
            CHECK(PQtransactionStatus(lease->conn) == PQTRANS_INTRANS);
        }
        {
            auto next = pool.acquire();
            REQUIRE(next.has_value());
            CHECK(PQtransactionStatus(next->conn) == PQTRANS_IDLE);
        }
        pool.close_all();
        auto closed = pool.acquire();
        REQUIRE_FALSE(closed.has_value());
        CHECK(closed.error().code == "probe.unavailable");
        CHECK(closed.error().message == "probe store is closed");
    }
}
