// OLY · entitlement_pg: PostgreSQL adapter for the persistent entitlement ledger.
//
// Structure: a fixed-size libpq connection pool above one shared Impl; every operation
// leases one slot, opens a short transaction with an absolute per-query deadline,
// replays a matching receipt without repeating effects, mutates the subscription head and
// appends one pending translation and an immutable command receipt before COMMIT. A
// COMMIT with no definite reply stays unknown and is surfaced as
// entitlement.commit_unknown.
//
// Row-lock order (fixed, deadlock avoidance):
//   1. entitlement_subscriptions  (FOR UPDATE on the one target subscription)
//   2. entitlement_translations   (FOR UPDATE on the one translation for completion)
//   3. inserts of translations / command receipts
#include "oly/entitlement_pg/postgres_entitlement_store.hpp"

#include <libpq-fe.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace oly::entitlement_pg {

using namespace oly::entitlement;

namespace {

// ── libpq result/parameter plumbing ─────────────────────────────────────────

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

bool ok_status(PGresult* result) {
    const auto status = PQresultStatus(result);
    return status == PGRES_TUPLES_OK || status == PGRES_COMMAND_OK;
}

std::string sqlstate_of(PGresult* result) {
    const char* state = result ? PQresultErrorField(result, PG_DIAG_SQLSTATE) : nullptr;
    return state ? std::string{state} : std::string{};
}

// Stable, credential-free error mapping. A trigger/function that raises a bare
// `entitlement.<token>` message is surfaced as that code; everything else (including raw
// libpq text) is collapsed to a category so no server detail or DSN reaches callers.
Error sanitized_error(std::string_view operation, PGresult* result) {
    const std::string state = sqlstate_of(result);
    std::string code = "entitlement.storage_error";
    if (state == "40001" || state == "40P01") {
        code = "entitlement.serialization_failure";
    } else if (state == "42501") {
        code = "entitlement.permission_denied";
    } else if (state == "57014" || state == "55P03") {
        code = "entitlement.timeout";
    } else if (state.rfind("08", 0) == 0) {
        code = "entitlement.storage_unavailable";
    } else if (state == "23505" || state == "23503" || state == "23514") {
        code = "entitlement.constraint_violation";
    } else if (state == "22P02" || state == "22001" || state == "22003") {
        code = "entitlement.invalid_input";
    } else if (state == "P0001") {
        code = "entitlement.policy_rejected";
    }
    bool policy_code = false;
    if (result) {
        const char* primary = PQresultErrorField(result, PG_DIAG_MESSAGE_PRIMARY);
        if (primary) {
            const std::string_view text{primary};
            if (text.size() > 12 && text.size() <= 96 &&
                text.rfind("entitlement.", 0) == 0) {
                bool well_formed = true;
                for (const char c : text) {
                    if (!((c >= 'a' && c <= 'z') || c == '.' || c == '_')) {
                        well_formed = false;
                        break;
                    }
                }
                if (well_formed) {
                    code.assign(text);
                    policy_code = true;
                }
            }
        }
    }
    std::string message = policy_code ? "entitlement policy rejected the operation"
                                      : "entitlement PostgreSQL operation failed";
    if (!policy_code && !state.empty()) message += " (sqlstate " + state + ")";
    if (!operation.empty()) message += ": " + std::string{operation};
    return err(code, message);
}

class Params {
public:
    void add(std::string value) {
        owned_.push_back(std::move(value));
        values_.push_back(owned_.back().c_str());
    }
    void add(const char* value) { add(std::string{value}); }
    void add_i64(std::int64_t value) { add(std::to_string(value)); }
    void add_u64(std::uint64_t value) { add(std::to_string(value)); }
    void add_bool(bool value) { add(value ? "true" : "false"); }
    void add_null() { values_.push_back(nullptr); }
    template <typename Id>
    void add_id(const Id& id) {
        add(hex_of(id.bytes()));
    }
    void add_request_digest(const cell::RequestDigest& digest) {
        add(hex_of(std::span<const std::byte>{digest.hash.bytes.data(),
                                             digest.hash.bytes.size()}));
    }
    int size() const { return static_cast<int>(values_.size()); }
    const char* const* data() const { return values_.data(); }

private:
    static std::string hex_of(std::span<const std::byte> bytes) {
        static constexpr char digits[] = "0123456789abcdef";
        std::string text = "\\x";
        text.reserve(2 + bytes.size() * 2);
        for (const std::byte byte : bytes) {
            const auto value = std::to_integer<unsigned>(byte);
            text.push_back(digits[value >> 4]);
            text.push_back(digits[value & 0x0f]);
        }
        return text;
    }
    std::deque<std::string> owned_;
    std::vector<const char*> values_;
};

struct Deadline {
    std::chrono::steady_clock::time_point at;
    explicit Deadline(int budget_ms)
        : at(std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms)) {}
    std::optional<int> remaining_ms() const {
        const auto now = std::chrono::steady_clock::now();
        if (now >= at) return std::nullopt;
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(at - now).count();
        const auto bounded = std::min<std::int64_t>(
            remaining, static_cast<std::int64_t>(std::numeric_limits<int>::max()));
        return static_cast<int>(std::max<std::int64_t>(bounded, 1));
    }
};

struct Sql {
    PGconn* conn{};
    Deadline deadline;
    int statement_timeout_cap_ms{0};

    Sql(PGconn* connection, int client_budget_ms, int cap_ms)
        : conn(connection), deadline(client_budget_ms), statement_timeout_cap_ms(cap_ms) {}

    Result<PgResult> run(const std::string& statement, const Params& params,
                         std::string_view operation) {
        auto remaining = deadline.remaining_ms();
        if (!remaining) {
            return unexpected(err("entitlement.timeout", "entitlement query budget exhausted"));
        }
        int budget = *remaining;
        if (statement_timeout_cap_ms > 0 && statement_timeout_cap_ms < budget) {
            budget = statement_timeout_cap_ms;
        }
        const std::string set_timeout =
            "SET LOCAL statement_timeout = " + std::to_string(budget);
        PGresult* raw_timeout = PQexec(conn, set_timeout.c_str());
        PgResult timeout_result{raw_timeout};
        if (!raw_timeout || !ok_status(raw_timeout)) {
            return unexpected(sanitized_error("set deadline", raw_timeout));
        }
        PGresult* raw = PQexecParams(conn, statement.c_str(), params.size(), nullptr,
                                     params.data(), nullptr, nullptr, 0);
        PgResult result{raw};
        if (!raw || !ok_status(raw)) {
            return unexpected(sanitized_error(operation, raw));
        }
        return result;
    }
};

Result<PgResult> execute_simple(PGconn* conn, const char* statement) {
    PGresult* raw = PQexec(conn, statement);
    PgResult result{raw};
    if (!raw || !ok_status(raw)) return unexpected(sanitized_error("statement", raw));
    return result;
}

Result<void> begin_transaction(PGconn* conn) {
    auto begun = execute_simple(conn, "BEGIN");
    if (!begun) return unexpected(begun.error());
    return {};
}

Result<void> rollback_transaction(PGconn* conn) {
    PGresult* raw = PQexec(conn, "ROLLBACK");
    PgResult result{raw};
    if (!raw) {
        return unexpected(
            err("entitlement.storage_unavailable", "rollback lost connection"));
    }
    return {};
}

// COMMIT is the only declaration point. A missing/empty/transport failure reply is
// unknown: the caller must reconcile the same command identity and never treat it as a
// definite failure.
Result<void> commit_transaction(PGconn* conn) {
    PGresult* raw = PQexec(conn, "COMMIT");
    PgResult result{raw};
    if (!raw) {
        return unexpected(err("entitlement.commit_unknown",
                              "entitlement COMMIT reply was not observed"));
    }
    const auto status = PQresultStatus(raw);
    if (status == PGRES_COMMAND_OK) return {};
    if (status == PGRES_FATAL_ERROR && sqlstate_of(raw).rfind("08", 0) == 0) {
        return unexpected(err("entitlement.commit_unknown",
                              "entitlement COMMIT connection outcome unknown"));
    }
    const Error failure = sanitized_error("commit", raw);
    (void)rollback_transaction(conn);
    return unexpected(failure);
}

// ── Result column accessors ─────────────────────────────────────────────────

std::string text_at(PGresult* result, int row, int column) {
    return std::string(PQgetvalue(result, row, column),
                       static_cast<std::size_t>(PQgetlength(result, row, column)));
}

bool null_at(PGresult* result, int row, int column) {
    return PQgetisnull(result, row, column) != 0;
}

std::int64_t i64_at(PGresult* result, int row, int column) {
    const auto text = text_at(result, row, column);
    std::int64_t value{};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{}) return 0;
    return value;
}

std::uint64_t u64_at(PGresult* result, int row, int column) {
    const auto text = text_at(result, row, column);
    std::uint64_t value{};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{}) return 0;
    return value;
}

std::optional<std::int64_t> optional_i64_at(PGresult* result, int row, int column) {
    if (null_at(result, row, column)) return std::nullopt;
    return i64_at(result, row, column);
}

std::uint64_t affected_rows(PGresult* result) {
    const char* tuples = PQcmdTuples(result);
    if (!tuples || *tuples == '\0') return 0;
    std::uint64_t value{};
    const auto text = std::string_view{tuples};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} ? value : 0;
}

std::vector<std::byte> bytea_at(PGresult* result, int row, int column) {
    const auto text = text_at(result, row, column);
    if (text.size() < 2 || text[0] != '\\' || (text[1] != 'x' && text[1] != 'X')) return {};
    const auto hex_digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<std::byte> out;
    out.reserve((text.size() - 2) / 2);
    for (std::size_t i = 2; i + 1 < text.size(); i += 2) {
        const int high = hex_digit(text[i]);
        const int low = hex_digit(text[i + 1]);
        if (high < 0 || low < 0) return {};
        out.push_back(static_cast<std::byte>((high << 4) | low));
    }
    return out;
}

template <typename Id>
std::optional<Id> id_at(PGresult* result, int row, int column) {
    if (null_at(result, row, column)) return std::nullopt;
    const auto bytes = bytea_at(result, row, column);
    if (bytes.size() != 16) return std::nullopt;
    Ulid::Bytes id_bytes{};
    std::copy(bytes.begin(), bytes.end(), id_bytes.begin());
    return Id::from_bytes(id_bytes);
}

std::optional<cell::RequestDigest> digest_at(PGresult* result, int row, int column) {
    if (null_at(result, row, column)) return std::nullopt;
    const auto bytes = bytea_at(result, row, column);
    if (bytes.size() != 32) return std::nullopt;
    cell::RequestDigest digest;
    std::copy(bytes.begin(), bytes.end(), digest.hash.bytes.begin());
    return digest;
}

Error storage_corruption(std::string_view what) {
    return err("entitlement.storage_error",
               "stored entitlement row is inconsistent: " + std::string{what});
}

Error replay_unavailable() {
    return err("entitlement.replay_unavailable",
               "the receipted entitlement result is no longer readable");
}

bool valid_options(const PostgresEntitlementStoreOptions& options) {
    return !options.connection_string.empty() && options.connect_timeout_seconds >= 1 &&
           options.statement_timeout_ms >= 0 && options.lock_timeout_ms >= 0 &&
           options.client_query_timeout_ms > 0 && options.pool_size >= 1 &&
           options.pool_size <= 16 && options.pool_acquire_timeout_ms > 0;
}

// ── Row mapping ─────────────────────────────────────────────────────────────

constexpr const char* kSubscriptionColumns =
    "subscription_id, unit, subscriber_id, plan_id, grant_amount, period_no, state, "
    "revision, applied_revision, created_at_ms, updated_at_ms, role_world_id, role_name";

constexpr const char* kRoleTranslationColumns =
    "role_translation_id, unit, subscription_id, revision, action, world_id, role_name, "
    "principal_id, grant_id, actor_id, command_id, request_digest, status, error_code, "
    "created_at_ms, updated_at_ms, applied_at_ms";

constexpr const char* kTranslationColumns =
    "translation_id, unit, subscription_id, revision, action, amount, period_no, actor_id, "
    "command_id, request_digest, budget_command_id, status, budget_entry_id, error_code, "
    "created_at_ms, updated_at_ms, applied_at_ms";

Result<EntitlementSubscription> parse_subscription_row(PGresult* rows, int row,
                                                       cell::TenantId tenant) {
    const auto id = id_at<EntitlementSubscriptionId>(rows, row, 0);
    const auto subscriber = id_at<PrincipalId>(rows, row, 2);
    if (!id || !subscriber) return unexpected(storage_corruption("subscription identity"));
    const auto state = entitlement_state_from_name(text_at(rows, row, 6));
    if (!state) return unexpected(storage_corruption("subscription state"));
    EntitlementSubscription sub;
    sub.subscription_id = *id;
    sub.tenant = tenant;
    sub.unit = text_at(rows, row, 1);
    sub.subscriber = *subscriber;
    sub.plan_id = text_at(rows, row, 3);
    sub.grant_amount = i64_at(rows, row, 4);
    sub.period_no = u64_at(rows, row, 5);
    sub.state = *state;
    sub.revision = u64_at(rows, row, 7);
    sub.applied_revision = u64_at(rows, row, 8);
    sub.created_at_ms = i64_at(rows, row, 9);
    sub.updated_at_ms = i64_at(rows, row, 10);
    const auto role_world = id_at<world::WorldId>(rows, row, 11);
    const bool role_name_null = null_at(rows, row, 12);
    if (role_world.has_value() == role_name_null) {
        return unexpected(storage_corruption("subscription role binding"));
    }
    if (role_world) {
        sub.role = EntitlementRoleBinding{*role_world, text_at(rows, row, 12)};
    }
    if (auto valid = validate_entitlement_subscription_row(sub); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return sub;
}

Result<EntitlementRoleTranslation> parse_role_translation_row(PGresult* rows, int row,
                                                              cell::TenantId tenant) {
    const auto id = id_at<EntitlementRoleTranslationId>(rows, row, 0);
    const auto subscription = id_at<EntitlementSubscriptionId>(rows, row, 2);
    const auto action = entitlement_role_translation_action_from_name(text_at(rows, row, 4));
    const auto world_id = id_at<world::WorldId>(rows, row, 5);
    const auto principal = id_at<PrincipalId>(rows, row, 7);
    const auto grant = id_at<world::GrantId>(rows, row, 8);
    const auto actor = id_at<PrincipalId>(rows, row, 9);
    const auto command = id_at<CommandId>(rows, row, 10);
    const auto digest = digest_at(rows, row, 11);
    const auto status = entitlement_translation_status_from_name(text_at(rows, row, 12));
    if (!id || !subscription || !action || !world_id || !principal || !grant || !actor ||
        !command || !digest || !status) {
        return unexpected(storage_corruption("role translation identity"));
    }
    EntitlementRoleTranslation tr;
    tr.role_translation_id = *id;
    tr.tenant = tenant;
    tr.unit = text_at(rows, row, 1);
    tr.subscription = *subscription;
    tr.revision = u64_at(rows, row, 3);
    tr.action = *action;
    tr.world = *world_id;
    tr.role_name = text_at(rows, row, 6);
    tr.principal = *principal;
    tr.grant_id = *grant;
    tr.actor = *actor;
    tr.command = *command;
    tr.request_digest = *digest;
    tr.status = *status;
    tr.error_code = null_at(rows, row, 13) ? std::string{} : text_at(rows, row, 13);
    tr.created_at_ms = i64_at(rows, row, 14);
    tr.updated_at_ms = i64_at(rows, row, 15);
    tr.applied_at_ms = optional_i64_at(rows, row, 16);
    if (auto valid = validate_entitlement_role_translation_row(tr); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return tr;
}

Result<EntitlementTranslation> parse_translation_row(PGresult* rows, int row,
                                                     cell::TenantId tenant) {
    const auto id = id_at<EntitlementTranslationId>(rows, row, 0);
    const auto subscription = id_at<EntitlementSubscriptionId>(rows, row, 2);
    const auto actor = id_at<PrincipalId>(rows, row, 7);
    const auto command = id_at<CommandId>(rows, row, 8);
    const auto digest = digest_at(rows, row, 9);
    const auto budget_command = id_at<CommandId>(rows, row, 10);
    const auto action = entitlement_translation_action_from_name(text_at(rows, row, 4));
    const auto status = entitlement_translation_status_from_name(text_at(rows, row, 11));
    if (!id || !subscription || !actor || !command || !digest || !budget_command || !action ||
        !status) {
        return unexpected(storage_corruption("translation identity"));
    }
    EntitlementTranslation tr;
    tr.translation_id = *id;
    tr.tenant = tenant;
    tr.unit = text_at(rows, row, 1);
    tr.subscription = *subscription;
    tr.revision = u64_at(rows, row, 3);
    tr.action = *action;
    tr.amount = i64_at(rows, row, 5);
    tr.period_no = u64_at(rows, row, 6);
    tr.actor = *actor;
    tr.command = *command;
    tr.request_digest = *digest;
    tr.budget_command = *budget_command;
    tr.status = *status;
    tr.budget_entry = id_at<budget::BudgetEntryId>(rows, row, 12);
    tr.error_code = null_at(rows, row, 13) ? std::string{} : text_at(rows, row, 13);
    tr.created_at_ms = i64_at(rows, row, 14);
    tr.updated_at_ms = i64_at(rows, row, 15);
    tr.applied_at_ms = optional_i64_at(rows, row, 16);
    if (auto valid = validate_entitlement_translation_row(tr); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return tr;
}

struct Receipt {
    PrincipalId actor;
    std::string action;
    cell::RequestDigest digest;
    EntitlementSubscriptionId subscription;
    EntitlementTranslationId translation;
};

Result<std::optional<EntitlementSubscription>> load_subscription(Sql& sql,
                                                                cell::TenantId tenant,
                                                                EntitlementSubscriptionId id,
                                                                bool lock) {
    Params params;
    params.add_id(tenant);
    params.add_id(id);
    const std::string statement =
        std::string{"SELECT "} + kSubscriptionColumns +
        " FROM oly_cell.entitlement_subscriptions WHERE tenant_id = $1 "
        "AND subscription_id = $2" +
        (lock ? " FOR UPDATE" : "");
    auto rows = sql.run(statement, params, "entitlement.subscription.load");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<EntitlementSubscription>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("subscription row count"));
    }
    auto parsed = parse_subscription_row(rows->get(), 0, tenant);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<EntitlementSubscription>{std::move(*parsed)};
}

Result<std::optional<EntitlementSubscription>> find_subscription_for_subscriber(
    Sql& sql, cell::TenantId tenant, std::string_view unit, PrincipalId subscriber, bool lock) {
    Params params;
    params.add_id(tenant);
    params.add(std::string{unit});
    params.add_id(subscriber);
    const std::string statement =
        std::string{"SELECT "} + kSubscriptionColumns +
        " FROM oly_cell.entitlement_subscriptions WHERE tenant_id = $1 AND unit = $2 "
        "AND subscriber_id = $3" +
        (lock ? " FOR UPDATE" : "");
    auto rows = sql.run(statement, params, "entitlement.subscription.lookup");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<EntitlementSubscription>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("subscription lookup row count"));
    }
    auto parsed = parse_subscription_row(rows->get(), 0, tenant);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<EntitlementSubscription>{std::move(*parsed)};
}

Result<std::optional<EntitlementTranslation>> load_translation(Sql& sql,
                                                               cell::TenantId tenant,
                                                               EntitlementTranslationId id,
                                                               bool lock) {
    Params params;
    params.add_id(tenant);
    params.add_id(id);
    const std::string statement =
        std::string{"SELECT "} + kTranslationColumns +
        " FROM oly_cell.entitlement_translations WHERE tenant_id = $1 "
        "AND translation_id = $2" +
        (lock ? " FOR UPDATE" : "");
    auto rows = sql.run(statement, params, "entitlement.translation.load");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<EntitlementTranslation>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("translation row count"));
    }
    auto parsed = parse_translation_row(rows->get(), 0, tenant);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<EntitlementTranslation>{std::move(*parsed)};
}

Result<void> insert_subscription_row(Sql& sql, const EntitlementSubscription& sub) {
    Params params;
    params.add_id(sub.tenant);
    params.add_id(sub.subscription_id);
    params.add(sub.unit);
    params.add_id(sub.subscriber);
    params.add(sub.plan_id);
    params.add_i64(sub.grant_amount);
    params.add_u64(sub.period_no);
    params.add(entitlement_state_name(sub.state));
    params.add_u64(sub.revision);
    params.add_u64(sub.applied_revision);
    params.add_i64(sub.created_at_ms);
    params.add_i64(sub.updated_at_ms);
    if (sub.role) {
        params.add_id(sub.role->world);
        params.add(sub.role->role_name);
    } else {
        params.add_null();
        params.add_null();
    }
    auto result = sql.run(
        "INSERT INTO oly_cell.entitlement_subscriptions "
        "(tenant_id, subscription_id, unit, subscriber_id, plan_id, grant_amount, period_no, "
        "state, revision, applied_revision, created_at_ms, updated_at_ms, role_world_id, "
        "role_name) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14)",
        params, "entitlement.subscription.insert");
    if (!result) return unexpected(result.error());
    return {};
}

Result<void> update_subscription_lifecycle(Sql& sql, const EntitlementSubscription& sub) {
    Params params;
    params.add_id(sub.tenant);
    params.add_id(sub.subscription_id);
    params.add(sub.plan_id);
    params.add_i64(sub.grant_amount);
    params.add_u64(sub.period_no);
    params.add(entitlement_state_name(sub.state));
    params.add_u64(sub.revision);
    params.add_i64(sub.updated_at_ms);
    if (sub.role) {
        params.add_id(sub.role->world);
        params.add(sub.role->role_name);
    } else {
        params.add_null();
        params.add_null();
    }
    auto result = sql.run(
        "UPDATE oly_cell.entitlement_subscriptions SET plan_id = $3, grant_amount = $4, "
        "period_no = $5, state = $6, revision = $7, updated_at_ms = $8, role_world_id = $9, "
        "role_name = $10 WHERE tenant_id = $1 AND subscription_id = $2",
        params, "entitlement.subscription.update");
    if (!result) return unexpected(result.error());
    if (affected_rows(result->get()) != 1) {
        return unexpected(storage_corruption("subscription update touched no row"));
    }
    return {};
}

EntitlementTranslation make_translation(const EntitlementSubscription& sub,
                                        EntitlementTranslationAction action,
                                        std::int64_t amount, std::uint64_t revision,
                                        const cell::CommandIdentity& identity,
                                        const cell::RequestDigest& digest,
                                        std::int64_t now) {
    EntitlementTranslation tr;
    tr.translation_id = entitlement_translation_id_for(identity.key);
    tr.tenant = sub.tenant;
    tr.unit = sub.unit;
    tr.subscription = sub.subscription_id;
    tr.revision = revision;
    tr.action = action;
    tr.amount = amount;
    tr.period_no = sub.period_no;
    tr.actor = identity.key.principal;
    tr.command = identity.key.command;
    tr.request_digest = digest;
    tr.budget_command =
        entitlement_budget_command_id_for(tr.translation_id, action, tr.command);
    tr.status = EntitlementTranslationStatus::pending;
    tr.created_at_ms = now;
    tr.updated_at_ms = now;
    return tr;
}

Result<void> insert_translation_row(Sql& sql, const EntitlementTranslation& tr) {
    Params params;
    params.add_id(tr.tenant);
    params.add_id(tr.translation_id);
    params.add(tr.unit);
    params.add_id(tr.subscription);
    params.add_u64(tr.revision);
    params.add(entitlement_translation_action_name(tr.action));
    params.add_i64(tr.amount);
    params.add_u64(tr.period_no);
    params.add_id(tr.actor);
    params.add_id(tr.command);
    params.add_request_digest(tr.request_digest);
    params.add_id(tr.budget_command);
    params.add(entitlement_translation_status_name(tr.status));
    params.add_null();
    params.add_null();
    params.add_i64(tr.created_at_ms);
    params.add_i64(tr.updated_at_ms);
    params.add_null();
    auto result = sql.run(
        "INSERT INTO oly_cell.entitlement_translations "
        "(tenant_id, translation_id, unit, subscription_id, revision, action, amount, "
        "period_no, actor_id, command_id, request_digest, budget_command_id, status, "
        "budget_entry_id, error_code, created_at_ms, updated_at_ms, applied_at_ms) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, "
        "$17, $18)",
        params, "entitlement.translation.insert");
    if (!result) return unexpected(result.error());
    return {};
}

EntitlementRoleTranslation make_role_translation(const EntitlementSubscription& sub,
                                                 const EntitlementRoleBinding& binding,
                                                 EntitlementRoleTranslationAction action,
                                                 std::uint64_t revision,
                                                 const world::GrantId& grant,
                                                 const cell::CommandIdentity& identity,
                                                 const cell::RequestDigest& digest,
                                                 std::int64_t now) {
    EntitlementRoleTranslation tr;
    tr.role_translation_id =
        entitlement_role_translation_id_for(sub.subscription_id, revision, action);
    tr.tenant = sub.tenant;
    tr.unit = sub.unit;
    tr.subscription = sub.subscription_id;
    tr.revision = revision;
    tr.action = action;
    tr.world = binding.world;
    tr.role_name = binding.role_name;
    tr.principal = sub.subscriber;
    tr.grant_id = grant;
    tr.actor = identity.key.principal;
    tr.command = identity.key.command;
    tr.request_digest = digest;
    tr.status = EntitlementTranslationStatus::pending;
    tr.created_at_ms = now;
    tr.updated_at_ms = now;
    return tr;
}

Result<void> insert_role_translation_row(Sql& sql, const EntitlementRoleTranslation& tr) {
    Params params;
    params.add_id(tr.tenant);
    params.add_id(tr.role_translation_id);
    params.add(tr.unit);
    params.add_id(tr.subscription);
    params.add_u64(tr.revision);
    params.add(entitlement_role_translation_action_name(tr.action));
    params.add_id(tr.world);
    params.add(tr.role_name);
    params.add_id(tr.principal);
    params.add_id(tr.grant_id);
    params.add_id(tr.actor);
    params.add_id(tr.command);
    params.add_request_digest(tr.request_digest);
    params.add(entitlement_translation_status_name(tr.status));
    params.add_null();
    params.add_i64(tr.created_at_ms);
    params.add_i64(tr.updated_at_ms);
    params.add_null();
    auto result = sql.run(
        "INSERT INTO oly_cell.entitlement_role_translations "
        "(tenant_id, role_translation_id, unit, subscription_id, revision, action, "
        "world_id, role_name, principal_id, grant_id, actor_id, command_id, request_digest, "
        "status, error_code, created_at_ms, updated_at_ms, applied_at_ms) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, "
        "$17, $18)",
        params, "entitlement.role_translation.insert");
    if (!result) return unexpected(result.error());
    return {};
}

Result<std::optional<EntitlementRoleTranslation>> load_role_translation(
    Sql& sql, cell::TenantId tenant, EntitlementRoleTranslationId id, bool lock) {
    Params params;
    params.add_id(tenant);
    params.add_id(id);
    const std::string statement =
        std::string{"SELECT "} + kRoleTranslationColumns +
        " FROM oly_cell.entitlement_role_translations WHERE tenant_id = $1 "
        "AND role_translation_id = $2" +
        (lock ? " FOR UPDATE" : "");
    auto rows = sql.run(statement, params, "entitlement.role_translation.load");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<EntitlementRoleTranslation>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("role translation row count"));
    }
    auto parsed = parse_role_translation_row(rows->get(), 0, tenant);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<EntitlementRoleTranslation>{std::move(*parsed)};
}

Result<std::optional<EntitlementRoleTranslation>> load_role_translation_by_revision(
    Sql& sql, cell::TenantId tenant, EntitlementSubscriptionId subscription,
    std::uint64_t revision) {
    Params params;
    params.add_id(tenant);
    params.add_id(subscription);
    params.add_u64(revision);
    const std::string statement =
        std::string{"SELECT "} + kRoleTranslationColumns +
        " FROM oly_cell.entitlement_role_translations WHERE tenant_id = $1 "
        "AND subscription_id = $2 AND revision = $3";
    auto rows = sql.run(statement, params, "entitlement.role_translation.by_revision");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<EntitlementRoleTranslation>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("role translation revision row count"));
    }
    auto parsed = parse_role_translation_row(rows->get(), 0, tenant);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<EntitlementRoleTranslation>{std::move(*parsed)};
}

struct LatestRoleGrant {
    world::GrantId grant;
    world::WorldId world;
    std::string role_name;
};

Result<std::optional<LatestRoleGrant>> latest_role_grant(
    Sql& sql, cell::TenantId tenant, EntitlementSubscriptionId subscription) {
    Params params;
    params.add_id(tenant);
    params.add_id(subscription);
    auto rows = sql.run(
        "SELECT grant_id, world_id, role_name FROM oly_cell.entitlement_role_translations "
        "WHERE tenant_id = $1 AND subscription_id = $2 AND action = 'grant_role' "
        "ORDER BY revision DESC LIMIT 1",
        params, "entitlement.role_translation.latest_grant");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<LatestRoleGrant>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("latest role grant row count"));
    }
    const auto grant = id_at<world::GrantId>(rows->get(), 0, 0);
    const auto world_id = id_at<world::WorldId>(rows->get(), 0, 1);
    if (!grant || !world_id) return unexpected(storage_corruption("latest role grant"));
    LatestRoleGrant out;
    out.grant = *grant;
    out.world = *world_id;
    out.role_name = text_at(rows->get(), 0, 2);
    return std::optional<LatestRoleGrant>{std::move(out)};
}

Result<std::optional<Receipt>> lookup_receipt(Sql& sql, cell::TenantId tenant,
                                              const cell::CommandIdentity& identity,
                                              const cell::RequestDigest& digest,
                                              const char* expected_action) {
    Params params;
    params.add_id(tenant);
    params.add_id(identity.key.command);
    auto rows = sql.run(
        "SELECT actor_id, action, request_digest, subscription_id, translation_id "
        "FROM oly_cell.entitlement_commands WHERE tenant_id = $1 AND command_id = $2",
        params, "entitlement.receipt.lookup");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<Receipt>{};
    if (PQntuples(rows->get()) != 1) return unexpected(storage_corruption("receipt rows"));
    PGresult* row = rows->get();
    const auto actor = id_at<PrincipalId>(row, 0, 0);
    const auto receipt_digest = digest_at(row, 0, 2);
    const auto subscription = id_at<EntitlementSubscriptionId>(row, 0, 3);
    const auto translation = id_at<EntitlementTranslationId>(row, 0, 4);
    if (!actor || !receipt_digest || !subscription || !translation) {
        return unexpected(storage_corruption("receipt identity"));
    }
    Receipt receipt;
    receipt.actor = *actor;
    receipt.action = text_at(row, 0, 1);
    receipt.digest = *receipt_digest;
    receipt.subscription = *subscription;
    receipt.translation = *translation;
    if (receipt.actor != identity.key.principal || receipt.action != expected_action ||
        !(receipt.digest == digest)) {
        return unexpected(err("entitlement.identity_conflict",
                              "command was already committed with a different identity"));
    }
    return std::optional<Receipt>{std::move(receipt)};
}

Result<void> insert_receipt(Sql& sql, const EntitlementTranslation& tr,
                            std::string_view action, std::int64_t now) {
    Params params;
    params.add_id(tr.tenant);
    params.add_id(tr.command);
    params.add_id(tr.actor);
    params.add(std::string{action});
    params.add_request_digest(tr.request_digest);
    params.add_id(tr.subscription);
    params.add_id(tr.translation_id);
    params.add_i64(now);
    auto result = sql.run(
        "INSERT INTO oly_cell.entitlement_commands "
        "(tenant_id, command_id, actor_id, action, request_digest, subscription_id, "
        "translation_id, created_at_ms) VALUES ($1, $2, $3, $4, $5, $6, $7, $8)",
        params, "entitlement.receipt.insert");
    if (!result) return unexpected(result.error());
    return {};
}

Result<EntitlementSubscriptionResult> replay_result(Sql& sql, cell::TenantId tenant,
                                                    const Receipt& receipt) {
    auto sub = load_subscription(sql, tenant, receipt.subscription, false);
    if (!sub) return unexpected(sub.error());
    if (!*sub) return unexpected(replay_unavailable());
    auto tr = load_translation(sql, tenant, receipt.translation, false);
    if (!tr) return unexpected(tr.error());
    if (!*tr) return unexpected(replay_unavailable());
    auto role_tr = load_role_translation_by_revision(
        sql, tenant, receipt.subscription, (**tr).revision);
    if (!role_tr) return unexpected(role_tr.error());
    EntitlementSubscriptionResult out;
    out.subscription = std::move(**sub);
    out.translation = std::move(**tr);
    if (*role_tr) out.role_translation = std::move(**role_tr);
    out.replayed = true;
    return out;
}

} // namespace

// ── Connection pool + implementation ────────────────────────────────────────

struct PostgresEntitlementStore::Impl {
    explicit Impl(PostgresEntitlementStoreOptions opts) : options(std::move(opts)) {}

    PostgresEntitlementStoreOptions options;
    std::mutex pool_mutex;
    std::condition_variable pool_cv;
    std::vector<PGconn*> connections;
    std::vector<bool> busy;
    bool closed{false};

    PGconn* open_connection() {
        PGconn* conn = PQconnectdb(options.connection_string.c_str());
        if (!conn) return nullptr;
        if (PQstatus(conn) != CONNECTION_OK) {
            PQfinish(conn);
            return nullptr;
        }
        const std::string timeout = std::to_string(options.statement_timeout_ms);
        const std::string lock_timeout = std::to_string(options.lock_timeout_ms);
        PGresult* r1 = PQexec(conn, ("SET statement_timeout = " + timeout).c_str());
        if (!r1 || (PQresultStatus(r1) != PGRES_COMMAND_OK &&
                    PQresultStatus(r1) != PGRES_TUPLES_OK)) {
            if (r1) PQclear(r1);
            PQfinish(conn);
            return nullptr;
        }
        PQclear(r1);
        PGresult* r2 = PQexec(conn, ("SET lock_timeout = " + lock_timeout).c_str());
        if (!r2 || (PQresultStatus(r2) != PGRES_COMMAND_OK &&
                    PQresultStatus(r2) != PGRES_TUPLES_OK)) {
            if (r2) PQclear(r2);
            PQfinish(conn);
            return nullptr;
        }
        PQclear(r2);
        PGresult* r3 = PQexec(conn, "SET client_encoding TO 'UTF8'");
        if (r3) PQclear(r3);
        return conn;
    }

    struct Lease {
        Impl* impl{};
        PGconn* conn{};
        std::size_t slot{};
        ~Lease() {
            if (impl) impl->release(slot, conn);
        }
        Lease() = default;
        Lease(Impl* i, PGconn* c, std::size_t s) : impl(i), conn(c), slot(s) {}
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept : impl(other.impl), conn(other.conn), slot(other.slot) {
            other.impl = nullptr;
            other.conn = nullptr;
        }
    };

    Result<Lease> acquire() {
        std::unique_lock<std::mutex> lock(pool_mutex);
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(options.pool_acquire_timeout_ms);
        for (;;) {
            if (closed) {
                return unexpected(err("entitlement.unavailable",
                                      "entitlement store is closed"));
            }
            for (std::size_t i = 0; i < connections.size(); ++i) {
                if (!busy[i]) {
                    if (connections[i] == nullptr) {
                        lock.unlock();
                        PGconn* conn = open_connection();
                        lock.lock();
                        if (closed) {
                            if (conn) PQfinish(conn);
                            return unexpected(err("entitlement.unavailable",
                                                  "entitlement store is closed"));
                        }
                        if (!conn) {
                            return unexpected(err("entitlement.storage_unavailable",
                                                  "cannot open an entitlement connection"));
                        }
                        connections[i] = conn;
                    }
                    busy[i] = true;
                    return Lease{this, connections[i], i};
                }
            }
            if (!pool_cv.wait_until(lock, deadline, [&] {
                    return closed || std::any_of(busy.begin(), busy.end(),
                                                 [](bool value) { return !value; });
                })) {
                return unexpected(err("entitlement.pool_exhausted",
                                      "entitlement connection pool is exhausted"));
            }
        }
    }

    void release(std::size_t slot, PGconn* conn) {
        bool healthy = conn != nullptr && PQstatus(conn) == CONNECTION_OK;
        if (healthy) {
            const auto tx = PQtransactionStatus(conn);
            if (tx == PQTRANS_INTRANS || tx == PQTRANS_INERROR) {
                PGresult* r = PQexec(conn, "ROLLBACK");
                if (r) PQclear(r);
            } else if (tx != PQTRANS_IDLE) {
                healthy = false;
            }
            if (healthy && PQstatus(conn) != CONNECTION_OK) healthy = false;
        }
        std::lock_guard<std::mutex> lock(pool_mutex);
        if (slot < connections.size()) {
            if (!healthy && connections[slot]) {
                PQfinish(connections[slot]);
                connections[slot] = nullptr;
            }
            busy[slot] = false;
        } else if (conn) {
            PQfinish(conn);
        }
        pool_cv.notify_one();
    }

    void close_all() {
        std::lock_guard<std::mutex> guard(pool_mutex);
        closed = true;
        for (PGconn*& conn : connections) {
            if (conn) PQfinish(conn);
            conn = nullptr;
        }
        busy.assign(connections.size(), false);
        pool_cv.notify_all();
    }

    Sql session(PGconn* conn) const {
        return Sql{conn, options.client_query_timeout_ms, options.statement_timeout_ms};
    }

    template <typename Body>
    auto run_transaction(Sql& sql, Body&& body)
        -> decltype(std::forward<Body>(body)(std::declval<std::int64_t>())) {
        using Outcome = decltype(std::forward<Body>(body)(std::declval<std::int64_t>()));
        auto begun = begin_transaction(sql.conn);
        if (!begun) return Outcome{unexpected(begun.error())};
        auto now = db_now(sql);
        if (!now) {
            (void)rollback_transaction(sql.conn);
            return Outcome{unexpected(now.error())};
        }
        Outcome outcome = std::forward<Body>(body)(*now);
        if (!outcome) {
            (void)rollback_transaction(sql.conn);
            return outcome;
        }
        auto committed = commit_transaction(sql.conn);
        if (!committed) return Outcome{unexpected(committed.error())};
        return outcome;
    }

    static Result<std::int64_t> db_now(Sql& sql) {
        auto rows = sql.run("SELECT oly_cell.wall_ms()", Params{}, "clock");
        if (!rows) return unexpected(rows.error());
        if (PQntuples(rows->get()) != 1) return unexpected(storage_corruption("wall_ms"));
        return i64_at(rows->get(), 0, 0);
    }

    // ── Mutations ───────────────────────────────────────────────────────────

    Result<EntitlementSubscriptionResult> subscribe(
        const SubscribeEntitlementRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<EntitlementSubscriptionResult> {
                auto receipt = lookup_receipt(sql, request.tenant, request.identity,
                                              request.digest, entitlement_action_subscribe);
                if (!receipt) return unexpected(receipt.error());
                if (*receipt) return replay_result(sql, request.tenant, **receipt);
                auto existing = find_subscription_for_subscriber(
                    sql, request.tenant, request.unit, request.subscriber, true);
                if (!existing) return unexpected(existing.error());
                EntitlementSubscription sub;
                if (*existing) {
                    sub = **existing;
                    if (sub.state == EntitlementState::active) {
                        return unexpected(err(
                            "entitlement.subscription_exists",
                            "subscriber already has an active subscription in this unit"));
                    }
                    sub.plan_id = request.plan_id;
                    sub.grant_amount = request.grant_amount;
                    sub.period_no = request.period_no;
                    sub.state = EntitlementState::active;
                    sub.role = request.role_binding;
                    sub.revision += 1;
                    sub.updated_at_ms = std::max(now, sub.updated_at_ms);
                    if (auto valid = validate_entitlement_subscription_row(sub); !valid) {
                        return unexpected(valid.error());
                    }
                    auto updated = update_subscription_lifecycle(sql, sub);
                    if (!updated) return unexpected(updated.error());
                } else {
                    sub.subscription_id =
                        entitlement_subscription_id_for(request.identity.key);
                    sub.tenant = request.tenant;
                    sub.unit = request.unit;
                    sub.subscriber = request.subscriber;
                    sub.plan_id = request.plan_id;
                    sub.grant_amount = request.grant_amount;
                    sub.period_no = request.period_no;
                    sub.state = EntitlementState::active;
                    sub.revision = 1;
                    sub.applied_revision = 0;
                    sub.role = request.role_binding;
                    sub.created_at_ms = now;
                    sub.updated_at_ms = now;
                    if (auto valid = validate_entitlement_subscription_row(sub); !valid) {
                        return unexpected(valid.error());
                    }
                    auto inserted = insert_subscription_row(sql, sub);
                    if (!inserted) return unexpected(inserted.error());
                }
                auto tr = make_translation(sub, EntitlementTranslationAction::grant,
                                           request.grant_amount, sub.revision,
                                           request.identity, request.digest,
                                           sub.updated_at_ms);
                if (auto valid = validate_entitlement_translation_row(tr); !valid) {
                    return unexpected(valid.error());
                }
                auto inserted_tr = insert_translation_row(sql, tr);
                if (!inserted_tr) return unexpected(inserted_tr.error());
                std::optional<EntitlementRoleTranslation> role_tr;
                if (sub.role) {
                    const auto role_id = entitlement_role_translation_id_for(
                        sub.subscription_id, sub.revision,
                        EntitlementRoleTranslationAction::grant_role);
                    const auto grant = entitlement_role_grant_id_for(role_id);
                    auto rtr = make_role_translation(
                        sub, *sub.role, EntitlementRoleTranslationAction::grant_role,
                        sub.revision, grant, request.identity, request.digest,
                        sub.updated_at_ms);
                    if (auto valid = validate_entitlement_role_translation_row(rtr);
                        !valid) {
                        return unexpected(valid.error());
                    }
                    auto inserted_role = insert_role_translation_row(sql, rtr);
                    if (!inserted_role) return unexpected(inserted_role.error());
                    role_tr = std::move(rtr);
                }
                auto receipt_written = insert_receipt(
                    sql, tr, entitlement_action_subscribe, sub.updated_at_ms);
                if (!receipt_written) return unexpected(receipt_written.error());
                EntitlementSubscriptionResult result;
                result.subscription = std::move(sub);
                result.translation = std::move(tr);
                result.role_translation = std::move(role_tr);
                result.replayed = false;
                return result;
            });
    }

    Result<EntitlementSubscriptionResult> upgrade(const UpgradeEntitlementRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<EntitlementSubscriptionResult> {
                auto receipt = lookup_receipt(sql, request.tenant, request.identity,
                                              request.digest, entitlement_action_upgrade);
                if (!receipt) return unexpected(receipt.error());
                if (*receipt) return replay_result(sql, request.tenant, **receipt);
                auto loaded = load_subscription(sql, request.tenant, request.subscription, true);
                if (!loaded) return unexpected(loaded.error());
                if (!*loaded) {
                    return unexpected(err("entitlement.subscription_not_found",
                                          "subscription does not exist"));
                }
                auto sub = std::move(**loaded);
                if (sub.state != EntitlementState::active) {
                    return unexpected(err("entitlement.subscription_state_conflict",
                                          "only active subscriptions can be upgraded"));
                }
                if (request.new_grant_amount <= sub.grant_amount) {
                    return unexpected(err(
                        "entitlement.amount_not_greater",
                        "upgrade amount must be strictly greater than the current grant"));
                }
                const std::int64_t delta = request.new_grant_amount - sub.grant_amount;
                sub.plan_id = request.plan_id;
                sub.grant_amount = request.new_grant_amount;
                sub.revision += 1;
                sub.updated_at_ms = std::max(now, sub.updated_at_ms);
                if (auto valid = validate_entitlement_subscription_row(sub); !valid) {
                    return unexpected(valid.error());
                }
                auto updated = update_subscription_lifecycle(sql, sub);
                if (!updated) return unexpected(updated.error());
                auto tr = make_translation(sub, EntitlementTranslationAction::grant, delta,
                                           sub.revision, request.identity, request.digest,
                                           sub.updated_at_ms);
                if (auto valid = validate_entitlement_translation_row(tr); !valid) {
                    return unexpected(valid.error());
                }
                auto inserted_tr = insert_translation_row(sql, tr);
                if (!inserted_tr) return unexpected(inserted_tr.error());
                auto receipt_written = insert_receipt(
                    sql, tr, entitlement_action_upgrade, sub.updated_at_ms);
                if (!receipt_written) return unexpected(receipt_written.error());
                EntitlementSubscriptionResult result;
                result.subscription = std::move(sub);
                result.translation = std::move(tr);
                result.replayed = false;
                return result;
            });
    }

    Result<EntitlementSubscriptionResult> downgrade(const DowngradeEntitlementRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<EntitlementSubscriptionResult> {
                auto receipt = lookup_receipt(sql, request.tenant, request.identity,
                                              request.digest, entitlement_action_downgrade);
                if (!receipt) return unexpected(receipt.error());
                if (*receipt) return replay_result(sql, request.tenant, **receipt);
                auto loaded = load_subscription(sql, request.tenant, request.subscription, true);
                if (!loaded) return unexpected(loaded.error());
                if (!*loaded) {
                    return unexpected(err("entitlement.subscription_not_found",
                                          "subscription does not exist"));
                }
                auto sub = std::move(**loaded);
                if (sub.state != EntitlementState::active) {
                    return unexpected(err("entitlement.subscription_state_conflict",
                                          "only active subscriptions can be downgraded"));
                }
                if (request.new_grant_amount >= sub.grant_amount) {
                    return unexpected(err(
                        "entitlement.amount_not_smaller",
                        "downgrade amount must be strictly smaller than the current grant"));
                }
                const std::int64_t delta = sub.grant_amount - request.new_grant_amount;
                sub.plan_id = request.plan_id;
                sub.grant_amount = request.new_grant_amount;
                sub.revision += 1;
                sub.updated_at_ms = std::max(now, sub.updated_at_ms);
                if (auto valid = validate_entitlement_subscription_row(sub); !valid) {
                    return unexpected(valid.error());
                }
                auto updated = update_subscription_lifecycle(sql, sub);
                if (!updated) return unexpected(updated.error());
                auto tr = make_translation(sub, EntitlementTranslationAction::downgrade,
                                           delta, sub.revision, request.identity,
                                           request.digest, sub.updated_at_ms);
                if (auto valid = validate_entitlement_translation_row(tr); !valid) {
                    return unexpected(valid.error());
                }
                auto inserted_tr = insert_translation_row(sql, tr);
                if (!inserted_tr) return unexpected(inserted_tr.error());
                auto receipt_written = insert_receipt(
                    sql, tr, entitlement_action_downgrade, sub.updated_at_ms);
                if (!receipt_written) return unexpected(receipt_written.error());
                EntitlementSubscriptionResult result;
                result.subscription = std::move(sub);
                result.translation = std::move(tr);
                result.replayed = false;
                return result;
            });
    }

    Result<EntitlementSubscriptionResult> cancel(const CancelEntitlementRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<EntitlementSubscriptionResult> {
                auto receipt = lookup_receipt(sql, request.tenant, request.identity,
                                              request.digest, entitlement_action_cancel);
                if (!receipt) return unexpected(receipt.error());
                if (*receipt) return replay_result(sql, request.tenant, **receipt);
                auto loaded = load_subscription(sql, request.tenant, request.subscription, true);
                if (!loaded) return unexpected(loaded.error());
                if (!*loaded) {
                    return unexpected(err("entitlement.subscription_not_found",
                                          "subscription does not exist"));
                }
                auto sub = std::move(**loaded);
                if (sub.state != EntitlementState::active) {
                    return unexpected(err("entitlement.subscription_state_conflict",
                                          "only active subscriptions can be cancelled"));
                }
                sub.state = EntitlementState::cancelled;
                sub.revision += 1;
                sub.updated_at_ms = std::max(now, sub.updated_at_ms);
                if (auto valid = validate_entitlement_subscription_row(sub); !valid) {
                    return unexpected(valid.error());
                }
                auto updated = update_subscription_lifecycle(sql, sub);
                if (!updated) return unexpected(updated.error());
                auto tr = make_translation(sub, EntitlementTranslationAction::downgrade,
                                           sub.grant_amount, sub.revision, request.identity,
                                           request.digest, sub.updated_at_ms);
                if (auto valid = validate_entitlement_translation_row(tr); !valid) {
                    return unexpected(valid.error());
                }
                auto inserted_tr = insert_translation_row(sql, tr);
                if (!inserted_tr) return unexpected(inserted_tr.error());
                std::optional<EntitlementRoleTranslation> role_tr;
                if (sub.role) {
                    auto latest = latest_role_grant(sql, sub.tenant, sub.subscription_id);
                    if (!latest) return unexpected(latest.error());
                    if (!*latest) {
                        return unexpected(storage_corruption(
                            "role-bound subscription has no grant_role translation"));
                    }
                    const EntitlementRoleBinding binding{(*latest)->world,
                                                         (*latest)->role_name};
                    auto rtr = make_role_translation(
                        sub, binding, EntitlementRoleTranslationAction::revoke_role,
                        sub.revision, (*latest)->grant, request.identity, request.digest,
                        sub.updated_at_ms);
                    if (auto valid = validate_entitlement_role_translation_row(rtr);
                        !valid) {
                        return unexpected(valid.error());
                    }
                    auto inserted_role = insert_role_translation_row(sql, rtr);
                    if (!inserted_role) return unexpected(inserted_role.error());
                    role_tr = std::move(rtr);
                }
                auto receipt_written =
                    insert_receipt(sql, tr, entitlement_action_cancel, sub.updated_at_ms);
                if (!receipt_written) return unexpected(receipt_written.error());
                EntitlementSubscriptionResult result;
                result.subscription = std::move(sub);
                result.translation = std::move(tr);
                result.role_translation = std::move(role_tr);
                result.replayed = false;
                return result;
            });
    }

    // ── Reads ───────────────────────────────────────────────────────────────

    Result<EntitlementSubscription> get_subscription(
        const GetEntitlementSubscriptionRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t) -> Result<EntitlementSubscription> {
            auto loaded =
                load_subscription(sql, request.tenant, request.subscription, false);
            if (!loaded) return unexpected(loaded.error());
            if (!*loaded) {
                return unexpected(err("entitlement.subscription_not_found",
                                      "subscription does not exist"));
            }
            return std::move(**loaded);
        });
    }

    Result<EntitlementSubscriptionPage> list_subscriptions(
        const ListEntitlementSubscriptionsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t) -> Result<EntitlementSubscriptionPage> {
                std::string statement =
                    std::string{"SELECT "} + kSubscriptionColumns +
                    " FROM oly_cell.entitlement_subscriptions WHERE tenant_id = $1";
                Params params;
                params.add_id(request.tenant);
                int next = 2;
                if (request.unit) {
                    statement += " AND unit = $" + std::to_string(next++);
                    params.add(*request.unit);
                }
                if (request.after_subscription) {
                    statement += " AND subscription_id > $" + std::to_string(next++);
                    params.add_id(*request.after_subscription);
                }
                statement += " ORDER BY subscription_id LIMIT $" + std::to_string(next++);
                params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
                auto rows = sql.run(statement, params, "entitlement.subscription.list");
                if (!rows) return unexpected(rows.error());
                const auto available = static_cast<std::uint64_t>(PQntuples(rows->get()));
                const auto take =
                    std::min<std::uint64_t>(available, request.limit);
                EntitlementSubscriptionPage page;
                page.subscriptions.reserve(static_cast<std::size_t>(take));
                for (std::uint64_t i = 0; i < take; ++i) {
                    auto parsed = parse_subscription_row(
                        rows->get(), static_cast<int>(i), request.tenant);
                    if (!parsed) return unexpected(parsed.error());
                    page.subscriptions.push_back(std::move(*parsed));
                }
                page.truncated = available > take;
                return page;
            });
    }

    Result<EntitlementTranslationPage> list_subscription_translations(
        const ListEntitlementSubscriptionTranslationsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t) -> Result<EntitlementTranslationPage> {
                auto sub = load_subscription(sql, request.tenant, request.subscription, false);
                if (!sub) return unexpected(sub.error());
                if (!*sub) {
                    return unexpected(err("entitlement.subscription_not_found",
                                          "subscription does not exist"));
                }
                std::string statement =
                    std::string{"SELECT "} + kTranslationColumns +
                    " FROM oly_cell.entitlement_translations WHERE tenant_id = $1 "
                    "AND subscription_id = $2";
                Params params;
                params.add_id(request.tenant);
                params.add_id(request.subscription);
                int next = 3;
                if (request.after_revision) {
                    statement += " AND revision > $" + std::to_string(next++);
                    params.add_u64(*request.after_revision);
                }
                statement += " ORDER BY revision LIMIT $" + std::to_string(next++);
                params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
                auto rows = sql.run(statement, params, "entitlement.translation.list.sub");
                if (!rows) return unexpected(rows.error());
                const auto available = static_cast<std::uint64_t>(PQntuples(rows->get()));
                const auto take =
                    std::min<std::uint64_t>(available, request.limit);
                EntitlementTranslationPage page;
                page.translations.reserve(static_cast<std::size_t>(take));
                for (std::uint64_t i = 0; i < take; ++i) {
                    auto parsed = parse_translation_row(
                        rows->get(), static_cast<int>(i), request.tenant);
                    if (!parsed) return unexpected(parsed.error());
                    page.translations.push_back(std::move(*parsed));
                }
                page.truncated = available > take;
                return page;
            });
    }

    Result<EntitlementTranslationPage> list_translations(
        const ListEntitlementTranslationsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t) -> Result<EntitlementTranslationPage> {
                std::string statement =
                    std::string{"SELECT "} + kTranslationColumns +
                    " FROM oly_cell.entitlement_translations WHERE tenant_id = $1";
                Params params;
                params.add_id(request.tenant);
                int next = 2;
                if (request.status) {
                    statement += " AND status = $" + std::to_string(next++);
                    params.add(entitlement_translation_status_name(*request.status));
                }
                if (request.after_translation) {
                    statement += " AND translation_id > $" + std::to_string(next++);
                    params.add_id(*request.after_translation);
                }
                statement += " ORDER BY translation_id LIMIT $" + std::to_string(next++);
                params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
                auto rows = sql.run(statement, params, "entitlement.translation.list");
                if (!rows) return unexpected(rows.error());
                const auto available = static_cast<std::uint64_t>(PQntuples(rows->get()));
                const auto take =
                    std::min<std::uint64_t>(available, request.limit);
                EntitlementTranslationPage page;
                page.translations.reserve(static_cast<std::size_t>(take));
                for (std::uint64_t i = 0; i < take; ++i) {
                    auto parsed = parse_translation_row(
                        rows->get(), static_cast<int>(i), request.tenant);
                    if (!parsed) return unexpected(parsed.error());
                    page.translations.push_back(std::move(*parsed));
                }
                page.truncated = available > take;
                return page;
            });
    }

    // ── Role projection reads ────────────────────────────────────────────────

    Result<EntitlementRoleTranslationPage> list_subscription_role_translations(
        const ListEntitlementSubscriptionRoleTranslationsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t) -> Result<EntitlementRoleTranslationPage> {
                auto sub = load_subscription(sql, request.tenant, request.subscription, false);
                if (!sub) return unexpected(sub.error());
                if (!*sub) {
                    return unexpected(err("entitlement.subscription_not_found",
                                          "subscription does not exist"));
                }
                std::string statement =
                    std::string{"SELECT "} + kRoleTranslationColumns +
                    " FROM oly_cell.entitlement_role_translations WHERE tenant_id = $1 "
                    "AND subscription_id = $2";
                Params params;
                params.add_id(request.tenant);
                params.add_id(request.subscription);
                int next = 3;
                if (request.after_revision) {
                    statement += " AND revision > $" + std::to_string(next++);
                    params.add_u64(*request.after_revision);
                }
                statement += " ORDER BY revision LIMIT $" + std::to_string(next++);
                params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
                auto rows = sql.run(statement, params, "entitlement.role_translation.list.sub");
                if (!rows) return unexpected(rows.error());
                const auto available = static_cast<std::uint64_t>(PQntuples(rows->get()));
                const auto take = std::min<std::uint64_t>(available, request.limit);
                EntitlementRoleTranslationPage page;
                page.translations.reserve(static_cast<std::size_t>(take));
                for (std::uint64_t i = 0; i < take; ++i) {
                    auto parsed = parse_role_translation_row(
                        rows->get(), static_cast<int>(i), request.tenant);
                    if (!parsed) return unexpected(parsed.error());
                    page.translations.push_back(std::move(*parsed));
                }
                page.truncated = available > take;
                return page;
            });
    }

    Result<EntitlementRoleTranslationPage> list_role_translations(
        const ListEntitlementRoleTranslationsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t) -> Result<EntitlementRoleTranslationPage> {
                std::string statement =
                    std::string{"SELECT "} + kRoleTranslationColumns +
                    " FROM oly_cell.entitlement_role_translations WHERE tenant_id = $1";
                Params params;
                params.add_id(request.tenant);
                int next = 2;
                if (request.status) {
                    statement += " AND status = $" + std::to_string(next++);
                    params.add(entitlement_translation_status_name(*request.status));
                }
                if (request.after_translation) {
                    statement += " AND role_translation_id > $" + std::to_string(next++);
                    params.add_id(*request.after_translation);
                }
                statement += " ORDER BY role_translation_id LIMIT $" + std::to_string(next++);
                params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
                auto rows = sql.run(statement, params, "entitlement.role_translation.list");
                if (!rows) return unexpected(rows.error());
                const auto available = static_cast<std::uint64_t>(PQntuples(rows->get()));
                const auto take = std::min<std::uint64_t>(available, request.limit);
                EntitlementRoleTranslationPage page;
                page.translations.reserve(static_cast<std::size_t>(take));
                for (std::uint64_t i = 0; i < take; ++i) {
                    auto parsed = parse_role_translation_row(
                        rows->get(), static_cast<int>(i), request.tenant);
                    if (!parsed) return unexpected(parsed.error());
                    page.translations.push_back(std::move(*parsed));
                }
                page.truncated = available > take;
                return page;
            });
    }

    // ── Translation reconciliation ───────────────────────────────────────────

    Result<EntitlementTranslationBatch> prepare_translations(
        const PrepareEntitlementTranslationsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<EntitlementTranslationBatch> {
                Params params;
                params.add_id(request.tenant);
                params.add_bool(request.retry_blocked);
                params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
                const std::string statement =
                    std::string{"SELECT "} + kTranslationColumns +
                    " FROM oly_cell.entitlement_translations t WHERE t.tenant_id = $1 "
                    "AND t.revision = (SELECT s.applied_revision + 1 "
                    "FROM oly_cell.entitlement_subscriptions s "
                    "WHERE s.tenant_id = t.tenant_id AND s.subscription_id = t.subscription_id) "
                    "AND (t.status = 'pending' OR (t.status = 'blocked' AND $2::boolean)) "
                    "ORDER BY t.translation_id LIMIT $3 FOR UPDATE OF t";
                auto rows = sql.run(statement, params, "entitlement.translation.prepare");
                if (!rows) return unexpected(rows.error());
                const auto available = static_cast<std::uint64_t>(PQntuples(rows->get()));
                const auto take = std::min<std::uint64_t>(available, request.limit);
                EntitlementTranslationBatch batch;
                batch.translations.reserve(static_cast<std::size_t>(take));
                for (std::uint64_t i = 0; i < take; ++i) {
                    auto parsed = parse_translation_row(
                        rows->get(), static_cast<int>(i), request.tenant);
                    if (!parsed) return unexpected(parsed.error());
                    auto tr = std::move(*parsed);
                    if (tr.status == EntitlementTranslationStatus::blocked) {
                        const auto updated = std::max(now, tr.updated_at_ms);
                        Params reset;
                        reset.add_id(tr.tenant);
                        reset.add_id(tr.translation_id);
                        reset.add_i64(updated);
                        auto changed = sql.run(
                            "UPDATE oly_cell.entitlement_translations "
                            "SET status = 'pending', error_code = NULL, updated_at_ms = $3 "
                            "WHERE tenant_id = $1 AND translation_id = $2 "
                            "AND status = 'blocked'",
                            reset, "entitlement.translation.reset");
                        if (!changed) return unexpected(changed.error());
                        if (affected_rows(changed->get()) != 1) {
                            return unexpected(storage_corruption(
                                "blocked translation reset touched no row"));
                        }
                        tr.status = EntitlementTranslationStatus::pending;
                        tr.error_code.clear();
                        tr.updated_at_ms = updated;
                    }
                    batch.translations.push_back(std::move(tr));
                }
                batch.truncated = available > take;
                return batch;
            });
    }

    Result<EntitlementTranslationCompletion> complete_translation(
        const CompleteEntitlementTranslationRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<EntitlementTranslationCompletion> {
                Params owner_params;
                owner_params.add_id(request.tenant);
                owner_params.add_id(request.translation);
                auto owner_rows = sql.run(
                    "SELECT subscription_id FROM oly_cell.entitlement_translations "
                    "WHERE tenant_id = $1 AND translation_id = $2",
                    owner_params, "entitlement.translation.owner");
                if (!owner_rows) return unexpected(owner_rows.error());
                if (PQntuples(owner_rows->get()) == 0) {
                    return unexpected(err("entitlement.translation_not_found",
                                          "translation does not exist"));
                }
                const auto sub_id = id_at<EntitlementSubscriptionId>(
                    owner_rows->get(), 0, 0);
                if (!sub_id) return unexpected(storage_corruption("translation owner"));
                auto loaded_sub =
                    load_subscription(sql, request.tenant, *sub_id, true);
                if (!loaded_sub) return unexpected(loaded_sub.error());
                if (!*loaded_sub) {
                    return unexpected(storage_corruption("translation subscription missing"));
                }
                auto sub = std::move(**loaded_sub);
                auto loaded_tr =
                    load_translation(sql, request.tenant, request.translation, true);
                if (!loaded_tr) return unexpected(loaded_tr.error());
                if (!*loaded_tr) return unexpected(replay_unavailable());
                auto tr = std::move(**loaded_tr);

                if (tr.status == EntitlementTranslationStatus::applied) {
                    if (request.applied && request.budget_entry &&
                        tr.budget_entry && *request.budget_entry == *tr.budget_entry) {
                        EntitlementTranslationCompletion completion;
                        completion.translation = std::move(tr);
                        completion.subscription = std::move(sub);
                        completion.replayed = true;
                        return completion;
                    }
                    return unexpected(err("entitlement.state_conflict",
                                          "applied translation is terminal"));
                }
                if (request.applied) {
                    if (sub.applied_revision + 1 != tr.revision) {
                        return unexpected(err(
                            "entitlement.state_conflict",
                            "translation is not the next applied revision"));
                    }
                    const std::int64_t applied_now = std::max(now, tr.created_at_ms);
                    const std::int64_t updated_now =
                        std::max({now, tr.updated_at_ms, applied_now});
                    Params params;
                    params.add_id(tr.tenant);
                    params.add_id(tr.translation_id);
                    params.add_id(*request.budget_entry);
                    params.add_i64(applied_now);
                    params.add_i64(updated_now);
                    auto changed = sql.run(
                        "UPDATE oly_cell.entitlement_translations SET status = 'applied', "
                        "budget_entry_id = $3, error_code = NULL, applied_at_ms = $4, "
                        "updated_at_ms = $5 WHERE tenant_id = $1 AND translation_id = $2 "
                        "AND status <> 'applied'",
                        params, "entitlement.translation.apply");
                    if (!changed) return unexpected(changed.error());
                    if (affected_rows(changed->get()) != 1) {
                        return unexpected(storage_corruption(
                            "translation apply update touched no row"));
                    }
                    Params progress;
                    progress.add_id(sub.tenant);
                    progress.add_id(sub.subscription_id);
                    progress.add_u64(tr.revision);
                    auto bumped = sql.run(
                        "UPDATE oly_cell.entitlement_subscriptions "
                        "SET applied_revision = $3 WHERE tenant_id = $1 "
                        "AND subscription_id = $2",
                        progress, "entitlement.subscription.progress");
                    if (!bumped) return unexpected(bumped.error());
                    if (affected_rows(bumped->get()) != 1) {
                        return unexpected(storage_corruption(
                            "subscription progress update touched no row"));
                    }
                    tr.status = EntitlementTranslationStatus::applied;
                    tr.budget_entry = *request.budget_entry;
                    tr.error_code.clear();
                    tr.applied_at_ms = applied_now;
                    tr.updated_at_ms = updated_now;
                    sub.applied_revision = tr.revision;
                    if (auto valid = validate_entitlement_translation_row(tr); !valid) {
                        return unexpected(storage_corruption(valid.error().message));
                    }
                    EntitlementTranslationCompletion completion;
                    completion.translation = std::move(tr);
                    completion.subscription = std::move(sub);
                    completion.replayed = false;
                    return completion;
                }
                const std::int64_t updated_now = std::max(now, tr.updated_at_ms);
                Params params;
                params.add_id(tr.tenant);
                params.add_id(tr.translation_id);
                params.add(request.error_code);
                params.add_i64(updated_now);
                auto changed = sql.run(
                    "UPDATE oly_cell.entitlement_translations SET status = 'blocked', "
                    "error_code = $3, budget_entry_id = NULL, applied_at_ms = NULL, "
                    "updated_at_ms = $4 WHERE tenant_id = $1 AND translation_id = $2 "
                    "AND status <> 'applied'",
                    params, "entitlement.translation.block");
                if (!changed) return unexpected(changed.error());
                if (affected_rows(changed->get()) != 1) {
                    return unexpected(storage_corruption(
                        "translation block update touched no row"));
                }
                tr.status = EntitlementTranslationStatus::blocked;
                tr.error_code = request.error_code;
                tr.budget_entry.reset();
                tr.applied_at_ms.reset();
                tr.updated_at_ms = updated_now;
                if (auto valid = validate_entitlement_translation_row(tr); !valid) {
                    return unexpected(storage_corruption(valid.error().message));
                }
                EntitlementTranslationCompletion completion;
                completion.translation = std::move(tr);
                completion.subscription = std::move(sub);
                completion.replayed = false;
                return completion;
            });
    }

    // ── Role projection reconciliation ──────────────────────────────────────

    Result<EntitlementRoleTranslationBatch> prepare_role_translations(
        const PrepareEntitlementRoleTranslationsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<EntitlementRoleTranslationBatch> {
                Params params;
                params.add_id(request.tenant);
                params.add_bool(request.retry_blocked);
                params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
                const std::string statement =
                    std::string{"SELECT "} + kRoleTranslationColumns +
                    " FROM oly_cell.entitlement_role_translations t WHERE t.tenant_id = $1 "
                    "AND (t.status = 'pending' OR (t.status = 'blocked' AND $2::boolean)) "
                    "AND NOT EXISTS ("
                    "SELECT 1 FROM oly_cell.entitlement_role_translations p "
                    "WHERE p.tenant_id = t.tenant_id "
                    "AND p.subscription_id = t.subscription_id "
                    "AND p.revision < t.revision AND p.status <> 'applied') "
                    "ORDER BY t.role_translation_id LIMIT $3 FOR UPDATE OF t";
                auto rows = sql.run(statement, params,
                                    "entitlement.role_translation.prepare");
                if (!rows) return unexpected(rows.error());
                const auto available = static_cast<std::uint64_t>(PQntuples(rows->get()));
                const auto take = std::min<std::uint64_t>(available, request.limit);
                EntitlementRoleTranslationBatch batch;
                batch.translations.reserve(static_cast<std::size_t>(take));
                for (std::uint64_t i = 0; i < take; ++i) {
                    auto parsed = parse_role_translation_row(
                        rows->get(), static_cast<int>(i), request.tenant);
                    if (!parsed) return unexpected(parsed.error());
                    auto tr = std::move(*parsed);
                    if (tr.status == EntitlementTranslationStatus::blocked) {
                        const auto updated = std::max(now, tr.updated_at_ms);
                        Params reset;
                        reset.add_id(tr.tenant);
                        reset.add_id(tr.role_translation_id);
                        reset.add_i64(updated);
                        auto changed = sql.run(
                            "UPDATE oly_cell.entitlement_role_translations "
                            "SET status = 'pending', error_code = NULL, updated_at_ms = $3 "
                            "WHERE tenant_id = $1 AND role_translation_id = $2 "
                            "AND status = 'blocked'",
                            reset, "entitlement.role_translation.reset");
                        if (!changed) return unexpected(changed.error());
                        if (affected_rows(changed->get()) != 1) {
                            return unexpected(storage_corruption(
                                "blocked role translation reset touched no row"));
                        }
                        tr.status = EntitlementTranslationStatus::pending;
                        tr.error_code.clear();
                        tr.updated_at_ms = updated;
                    }
                    batch.translations.push_back(std::move(tr));
                }
                batch.truncated = available > take;
                return batch;
            });
    }

    Result<EntitlementRoleTranslationCompletion> complete_role_translation(
        const CompleteEntitlementRoleTranslationRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<EntitlementRoleTranslationCompletion> {
                Params owner_params;
                owner_params.add_id(request.tenant);
                owner_params.add_id(request.translation);
                auto owner_rows = sql.run(
                    "SELECT subscription_id FROM oly_cell.entitlement_role_translations "
                    "WHERE tenant_id = $1 AND role_translation_id = $2",
                    owner_params, "entitlement.role_translation.owner");
                if (!owner_rows) return unexpected(owner_rows.error());
                if (PQntuples(owner_rows->get()) == 0) {
                    return unexpected(err("entitlement.role_translation_not_found",
                                          "role translation does not exist"));
                }
                const auto sub_id =
                    id_at<EntitlementSubscriptionId>(owner_rows->get(), 0, 0);
                if (!sub_id) {
                    return unexpected(storage_corruption("role translation owner"));
                }
                auto loaded_sub = load_subscription(sql, request.tenant, *sub_id, true);
                if (!loaded_sub) return unexpected(loaded_sub.error());
                if (!*loaded_sub) {
                    return unexpected(storage_corruption(
                        "role translation subscription missing"));
                }
                auto loaded_tr =
                    load_role_translation(sql, request.tenant, request.translation, true);
                if (!loaded_tr) return unexpected(loaded_tr.error());
                if (!*loaded_tr) return unexpected(replay_unavailable());
                auto tr = std::move(**loaded_tr);

                if (tr.status == EntitlementTranslationStatus::applied) {
                    if (request.applied) {
                        EntitlementRoleTranslationCompletion completion;
                        completion.translation = std::move(tr);
                        completion.replayed = true;
                        return completion;
                    }
                    return unexpected(err("entitlement.state_conflict",
                                          "applied role translation is terminal"));
                }
                if (request.applied) {
                    Params earlier;
                    earlier.add_id(tr.tenant);
                    earlier.add_id(tr.subscription);
                    earlier.add_u64(tr.revision);
                    auto pending = sql.run(
                        "SELECT 1 FROM oly_cell.entitlement_role_translations "
                        "WHERE tenant_id = $1 AND subscription_id = $2 AND revision < $3 "
                        "AND status <> 'applied' LIMIT 1",
                        earlier, "entitlement.role_translation.ordering");
                    if (!pending) return unexpected(pending.error());
                    if (PQntuples(pending->get()) != 0) {
                        return unexpected(err(
                            "entitlement.state_conflict",
                            "role translation is not the next applied revision"));
                    }
                    const std::int64_t applied_now = std::max(now, tr.created_at_ms);
                    const std::int64_t updated_now =
                        std::max({now, tr.updated_at_ms, applied_now});
                    Params params;
                    params.add_id(tr.tenant);
                    params.add_id(tr.role_translation_id);
                    params.add_i64(applied_now);
                    params.add_i64(updated_now);
                    auto changed = sql.run(
                        "UPDATE oly_cell.entitlement_role_translations SET status = 'applied', "
                        "error_code = NULL, applied_at_ms = $3, updated_at_ms = $4 "
                        "WHERE tenant_id = $1 AND role_translation_id = $2 "
                        "AND status <> 'applied'",
                        params, "entitlement.role_translation.apply");
                    if (!changed) return unexpected(changed.error());
                    if (affected_rows(changed->get()) != 1) {
                        return unexpected(storage_corruption(
                            "role translation apply update touched no row"));
                    }
                    tr.status = EntitlementTranslationStatus::applied;
                    tr.error_code.clear();
                    tr.applied_at_ms = applied_now;
                    tr.updated_at_ms = updated_now;
                    if (auto valid = validate_entitlement_role_translation_row(tr);
                        !valid) {
                        return unexpected(storage_corruption(valid.error().message));
                    }
                    EntitlementRoleTranslationCompletion completion;
                    completion.translation = std::move(tr);
                    completion.replayed = false;
                    return completion;
                }
                const std::int64_t updated_now = std::max(now, tr.updated_at_ms);
                Params params;
                params.add_id(tr.tenant);
                params.add_id(tr.role_translation_id);
                params.add(request.error_code);
                params.add_i64(updated_now);
                auto changed = sql.run(
                    "UPDATE oly_cell.entitlement_role_translations SET status = 'blocked', "
                    "error_code = $3, applied_at_ms = NULL, updated_at_ms = $4 "
                    "WHERE tenant_id = $1 AND role_translation_id = $2 "
                    "AND status <> 'applied'",
                    params, "entitlement.role_translation.block");
                if (!changed) return unexpected(changed.error());
                if (affected_rows(changed->get()) != 1) {
                    return unexpected(storage_corruption(
                        "role translation block update touched no row"));
                }
                tr.status = EntitlementTranslationStatus::blocked;
                tr.error_code = request.error_code;
                tr.applied_at_ms.reset();
                tr.updated_at_ms = updated_now;
                if (auto valid = validate_entitlement_role_translation_row(tr); !valid) {
                    return unexpected(storage_corruption(valid.error().message));
                }
                EntitlementRoleTranslationCompletion completion;
                completion.translation = std::move(tr);
                completion.replayed = false;
                return completion;
            });
    }
};

// ── Public surface ──────────────────────────────────────────────────────────

PostgresEntitlementStore::PostgresEntitlementStore(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

PostgresEntitlementStore::~PostgresEntitlementStore() {
    if (impl_) impl_->close_all();
}

Result<std::unique_ptr<PostgresEntitlementStore>> PostgresEntitlementStore::open(
    PostgresEntitlementStoreOptions options) {
    if (!valid_options(options)) {
        return unexpected(err("entitlement.invalid_options",
                              "invalid PostgreSQL entitlement store options"));
    }
    auto impl = std::make_unique<Impl>(std::move(options));
    impl->connections.resize(static_cast<std::size_t>(impl->options.pool_size), nullptr);
    impl->busy.assign(impl->connections.size(), false);
    PGconn* first = impl->open_connection();
    if (!first) {
        return unexpected(err("entitlement.unavailable",
                              "cannot open a PostgreSQL entitlement connection"));
    }
    impl->connections[0] = first;
    auto migration = execute_simple(
        first, "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 25");
    const bool migrated = migration && PQntuples(migration->get()) == 1 &&
                          text_at(migration->get(), 0, 0) == "0025_entitlement_roles";
    if (!migrated) {
        impl->close_all();
        return unexpected(err("entitlement.schema_upgrade_required",
                              "migration 0025_entitlement_roles is required"));
    }
    auto tables = execute_simple(
        first,
        "SELECT count(*) FROM (VALUES "
        "('oly_cell.entitlement_subscriptions'), "
        "('oly_cell.entitlement_translations'), "
        "('oly_cell.entitlement_commands'), "
        "('oly_cell.entitlement_role_translations')) "
        "AS expected(name) WHERE to_regclass(expected.name) IS NOT NULL");
    const bool complete = tables && PQntuples(tables->get()) == 1 &&
                          i64_at(tables->get(), 0, 0) == 4;
    if (!complete) {
        impl->close_all();
        return unexpected(err("entitlement.schema_upgrade_required",
                              "the entitlement tables from migration 0025 are incomplete"));
    }
    return std::unique_ptr<PostgresEntitlementStore>(
        new PostgresEntitlementStore(std::move(impl)));
}

Result<EntitlementSubscriptionResult> PostgresEntitlementStore::subscribe(
    const SubscribeEntitlementRequest& request) {
    auto valid = validate_subscribe_entitlement_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->subscribe(request);
}

Result<EntitlementSubscriptionResult> PostgresEntitlementStore::upgrade(
    const UpgradeEntitlementRequest& request) {
    auto valid = validate_upgrade_entitlement_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->upgrade(request);
}

Result<EntitlementSubscriptionResult> PostgresEntitlementStore::downgrade(
    const DowngradeEntitlementRequest& request) {
    auto valid = validate_downgrade_entitlement_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->downgrade(request);
}

Result<EntitlementSubscriptionResult> PostgresEntitlementStore::cancel(
    const CancelEntitlementRequest& request) {
    auto valid = validate_cancel_entitlement_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->cancel(request);
}

Result<EntitlementSubscription> PostgresEntitlementStore::get_subscription(
    const GetEntitlementSubscriptionRequest& request) {
    auto valid = validate_get_entitlement_subscription_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->get_subscription(request);
}

Result<EntitlementSubscriptionPage> PostgresEntitlementStore::list_subscriptions(
    const ListEntitlementSubscriptionsRequest& request) {
    auto valid = validate_list_entitlement_subscriptions_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_subscriptions(request);
}

Result<EntitlementTranslationPage> PostgresEntitlementStore::list_subscription_translations(
    const ListEntitlementSubscriptionTranslationsRequest& request) {
    auto valid = validate_list_entitlement_subscription_translations_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_subscription_translations(request);
}

Result<EntitlementTranslationPage> PostgresEntitlementStore::list_translations(
    const ListEntitlementTranslationsRequest& request) {
    auto valid = validate_list_entitlement_translations_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_translations(request);
}

Result<EntitlementTranslationBatch> PostgresEntitlementStore::prepare_translations(
    const PrepareEntitlementTranslationsRequest& request) {
    auto valid = validate_prepare_entitlement_translations_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->prepare_translations(request);
}

Result<EntitlementTranslationCompletion> PostgresEntitlementStore::complete_translation(
    const CompleteEntitlementTranslationRequest& request) {
    auto valid = validate_complete_entitlement_translation_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->complete_translation(request);
}

Result<EntitlementRoleTranslationPage>
PostgresEntitlementStore::list_subscription_role_translations(
    const ListEntitlementSubscriptionRoleTranslationsRequest& request) {
    auto valid = validate_list_entitlement_subscription_role_translations_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_subscription_role_translations(request);
}

Result<EntitlementRoleTranslationPage>
PostgresEntitlementStore::list_role_translations(
    const ListEntitlementRoleTranslationsRequest& request) {
    auto valid = validate_list_entitlement_role_translations_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_role_translations(request);
}

Result<EntitlementRoleTranslationBatch>
PostgresEntitlementStore::prepare_role_translations(
    const PrepareEntitlementRoleTranslationsRequest& request) {
    auto valid = validate_prepare_entitlement_role_translations_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->prepare_role_translations(request);
}

Result<EntitlementRoleTranslationCompletion>
PostgresEntitlementStore::complete_role_translation(
    const CompleteEntitlementRoleTranslationRequest& request) {
    auto valid = validate_complete_entitlement_role_translation_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->complete_role_translation(request);
}

} // namespace oly::entitlement_pg
