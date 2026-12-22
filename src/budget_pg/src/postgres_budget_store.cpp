// OLY · budget_pg: PostgreSQL adapter for the F4 tenant budget ledger.
//
// Structure: a fixed-size libpq connection pool above one slot-shared Impl; every
// operation leases one slot, opens a short transaction, recomputes the actor's effective
// permissions from database time, replays a matching receipt, mutates the mutable heads
// under a fixed row-lock order and appends immutable journal entries/receipts before
// COMMIT. A COMMIT with no definite reply stays unknown.
//
// Row-lock order (fixed everywhere, deadlock avoidance):
//   1. budget_periods      (address rows; current period before its successor)
//   2. budget_nodes        (ORDER BY node_id ASC; allocate/reclaim lock the pair ASC)
//   3. budget_reservations (ORDER BY reservation_id ASC)
//   4. inserts of budget_entries / budget_commands (last, no row to lock)
// Governance rows (roles/grants/owners) are locked in their own transaction-scoped order
// and never interleave with the period/node order because governance mutations do not
// touch ledger heads.
#include "oly/budget_pg/postgres_budget_store.hpp"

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
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::budget_pg {

using namespace oly::budget;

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
    ~PgResult() { if (result_) PQclear(result_); }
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
// `budget.<token>` message is surfaced as that code; everything else (including raw
// libpq text) is collapsed to a category so no server detail or DSN reaches callers.
Error sanitized_error(std::string_view operation, PGresult* result) {
    const std::string state = sqlstate_of(result);
    std::string code = "budget.storage_error";
    if (state == "40001" || state == "40P01") {
        code = "budget.serialization_failure";
    } else if (state == "42501") {
        code = "budget.permission_denied";
    } else if (state == "57014" || state == "55P03") {
        code = "budget.timeout";
    } else if (state.rfind("08", 0) == 0) {
        code = "budget.storage_unavailable";
    } else if (state == "23505" || state == "23503" || state == "23514") {
        code = "budget.constraint_violation";
    } else if (state == "22P02" || state == "22001" || state == "22003") {
        code = "budget.invalid_input";
    } else if (state == "P0001") {
        code = "budget.policy_rejected";
    }
    bool policy_code = false;
    if (result) {
        const char* primary = PQresultErrorField(result, PG_DIAG_MESSAGE_PRIMARY);
        if (primary) {
            const std::string_view text{primary};
            if (text.size() > 7 && text.size() <= 96 && text.rfind("budget.", 0) == 0) {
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
    std::string message = policy_code ? "budget policy rejected the operation"
                                      : "budget PostgreSQL operation failed";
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
    void add_i64(std::int64_t value) { add(std::to_string(value)); }
    void add_u64(std::uint64_t value) { add(std::to_string(value)); }
    void add_bool(bool value) { add(value ? "true" : "false"); }
    void add_null() { values_.push_back(nullptr); }
    void add_optional_i64(const std::optional<std::int64_t>& value) {
        if (value) add_i64(*value);
        else add_null();
    }
    template <typename Id>
    void add_id(const Id& id) {
        add(hex_of(id.bytes()));
    }
    void add_digest(const cell::RequestDigest& digest) {
        add(hex_of(std::span<const std::byte>{digest.hash.bytes.data(),
                                             digest.hash.bytes.size()}));
    }
    void add_raw16(const std::array<std::byte, 16>& bytes) { add(hex_of(bytes)); }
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

// Absolute per-operation deadline. Every statement re-arms the transaction-local
// statement_timeout to the remaining budget, so one slow query cannot outlive the
// operation budget even when the session timeout is larger.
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

// One leased connection plus its operation budget/statement cap.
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
            return unexpected(err("budget.timeout", "budget query budget exhausted"));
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

Result<void> rollback(PGconn* conn) {
    PGresult* raw = PQexec(conn, "ROLLBACK");
    PgResult result{raw};
    if (!raw) return unexpected(err("budget.storage_unavailable", "rollback lost connection"));
    return {};
}

// COMMIT is the only declaration point. A missing/empty/transport failure reply is
// unknown: the caller must reconcile the same command identity and never treat it as a
// definite failure.
Result<void> commit_transaction(PGconn* conn) {
    PGresult* raw = PQexec(conn, "COMMIT");
    PgResult result{raw};
    if (!raw) {
        return unexpected(err("budget.commit_unknown",
                              "budget COMMIT reply was not observed"));
    }
    const auto status = PQresultStatus(raw);
    if (status == PGRES_COMMAND_OK) return {};
    if (status == PGRES_FATAL_ERROR && sqlstate_of(raw).rfind("08", 0) == 0) {
        return unexpected(err("budget.commit_unknown",
                              "budget COMMIT connection outcome unknown"));
    }
    const Error failure = sanitized_error("commit", raw);
    (void)rollback(conn);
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

bool bool_at(PGresult* result, int row, int column) {
    const auto text = text_at(result, row, column);
    return text == "t" || text == "true" || text == "1";
}

std::optional<std::int64_t> optional_i64_at(PGresult* result, int row, int column) {
    if (null_at(result, row, column)) return std::nullopt;
    return i64_at(result, row, column);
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

using IdBytes = std::array<std::byte, 16>;

template <typename Id>
std::optional<Id> id_at(PGresult* result, int row, int column) {
    if (null_at(result, row, column)) return std::nullopt;
    const auto bytes = bytea_at(result, row, column);
    if (bytes.size() != 16) return std::nullopt;
    Ulid::Bytes id_bytes{};
    std::copy(bytes.begin(), bytes.end(), id_bytes.begin());
    return Id::from_bytes(id_bytes);
}

std::optional<IdBytes> id_bytes_at(PGresult* result, int row, int column) {
    if (null_at(result, row, column)) return std::nullopt;
    const auto bytes = bytea_at(result, row, column);
    if (bytes.size() != 16) return std::nullopt;
    IdBytes out{};
    std::copy(bytes.begin(), bytes.end(), out.begin());
    return out;
}

template <typename Id>
Id id_from_bytes(const IdBytes& bytes) {
    Ulid::Bytes raw{};
    std::copy(bytes.begin(), bytes.end(), raw.begin());
    return Id::from_bytes(raw);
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
    return err("budget.storage_error", "stored budget row is inconsistent: " + std::string{what});
}

bool valid_options(const PostgresBudgetStoreOptions& options) {
    return !options.connection_string.empty() && options.connect_timeout_seconds >= 1 &&
           options.statement_timeout_ms >= 0 && options.lock_timeout_ms >= 0 &&
           options.client_query_timeout_ms > 0 && options.pool_size >= 1 &&
           options.pool_size <= 16 && options.pool_acquire_timeout_ms > 0;
}

// ── Select lists / result kinds ─────────────────────────────────────────────

constexpr const char* kPeriodColumns =
    "tenant_id, unit, period_no, period_id, starts_at_ms, ends_at_ms, state, "
    "carryover_policy, carry_in_amount, revision, created_at_ms, closed_at_ms";

constexpr const char* kNodeColumns =
    "node_id, tenant_id, unit, period_no, kind, parent_node_id, world_id, principal_id, "
    "partition_id, limit_amount, allocated_out, consumed, reserved, revision, "
    "created_at_ms, updated_at_ms";

constexpr const char* kEntryColumns =
    "entry_id, tenant_id, unit, period_no, node_id, kind, amount, limit_delta, "
    "allocated_out_delta, consumed_delta, reserved_delta, limit_after, allocated_after, "
    "consumed_after, reserved_after, command_id, request_digest, actor_id, at_ms";

constexpr const char* kReservationColumns =
    "reservation_id, tenant_id, unit, period_no, node_id, amount, settled_amount, state, "
    "command_id, request_digest, actor_id, created_at_ms, updated_at_ms, expires_at_ms, "
    "expiry_policy";

constexpr const char* kRoleColumns =
    "tenant_id, role_name, revision, permissions, max_delegation_depth, created_at_ms";

constexpr const char* kGrantColumns =
    "g.grant_id, g.tenant_id, g.principal_id, g.role_name, g.role_revision, "
    "g.extra_permissions, g.parent_grant_id, g.depth, g.remaining_depth, g.issuer_id, "
    "g.command_id, g.issued_at_ms, g.expires_at_ms, g.revoked_at_ms";

constexpr const char* kGrantFrom =
    "oly_cell.budget_role_grants g JOIN oly_cell.budget_roles r "
    "ON r.tenant_id = g.tenant_id AND r.role_name = g.role_name "
    "AND r.revision = g.role_revision";

constexpr const char* kOwnerColumns = "tenant_id, principal_id, added_by, added_at_ms";

constexpr const char* kReceiptPeriod = "period";
constexpr const char* kReceiptPeriodState = "period_state";
constexpr const char* kReceiptGrant = "grant";
constexpr const char* kReceiptDowngrade = "downgrade";
constexpr const char* kReceiptAllocation = "allocation";
constexpr const char* kReceiptTransfer = "transfer";
constexpr const char* kReceiptReservation = "reservation";
constexpr const char* kReceiptRolePrefix = "role.r";
constexpr const char* kReceiptGrantIssue = "grant_issue";
constexpr const char* kReceiptGrantRevokePrefix = "grant_revoke.";
constexpr const char* kReceiptOwnerAdd = "owner_add";
constexpr const char* kReceiptOwnerRemovePrefix = "owner_remove.";

std::optional<std::uint64_t> parse_receipt_suffix(std::string_view kind,
                                                  std::string_view prefix) {
    if (kind.size() <= prefix.size() || kind.substr(0, prefix.size()) != prefix) {
        return std::nullopt;
    }
    const auto digits = kind.substr(prefix.size());
    std::uint64_t value{};
    const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size()) {
        return std::nullopt;
    }
    return value;
}

// ── Row mappers (unknown stored vocabulary is reported, never guessed) ──────

Result<BudgetPeriodView> period_row(PGresult* rows, int row) {
    BudgetPeriodView view;
    const auto tenant = id_at<cell::TenantId>(rows, row, 0);
    const auto period_id = id_at<BudgetPeriodId>(rows, row, 3);
    if (!tenant || !period_id) return unexpected(storage_corruption("period identity"));
    view.tenant = *tenant;
    view.unit = text_at(rows, row, 1);
    view.period_no = u64_at(rows, row, 2);
    view.period_id = *period_id;
    view.starts_at_ms = i64_at(rows, row, 4);
    view.ends_at_ms = i64_at(rows, row, 5);
    const auto state = budget_period_state_from_name(text_at(rows, row, 6));
    if (!state) return unexpected(storage_corruption("period state"));
    view.state = *state;
    const auto policy = budget_carryover_policy_from_name(text_at(rows, row, 7));
    if (!policy) return unexpected(storage_corruption("period carryover policy"));
    view.carryover_policy = *policy;
    view.carry_in_amount = i64_at(rows, row, 8);
    view.revision = u64_at(rows, row, 9);
    view.created_at_ms = i64_at(rows, row, 10);
    view.closed_at_ms = optional_i64_at(rows, row, 11);
    return view;
}

Result<BudgetNodeView> node_row(PGresult* rows, int row) {
    BudgetNodeView view;
    const auto node_id = id_at<BudgetNodeId>(rows, row, 0);
    const auto tenant = id_at<cell::TenantId>(rows, row, 1);
    if (!node_id || !tenant) return unexpected(storage_corruption("node identity"));
    view.node_id = *node_id;
    view.tenant = *tenant;
    view.unit = text_at(rows, row, 2);
    view.period_no = u64_at(rows, row, 3);
    const auto kind = budget_node_kind_from_name(text_at(rows, row, 4));
    if (!kind) return unexpected(storage_corruption("node kind"));
    view.kind = *kind;
    view.parent_node = id_at<BudgetNodeId>(rows, row, 5);
    view.world = id_at<world::WorldId>(rows, row, 6);
    view.principal = id_at<PrincipalId>(rows, row, 7);
    if (!null_at(rows, row, 8)) {
        const auto partition = i64_at(rows, row, 8);
        if (partition < 0 || partition > std::numeric_limits<std::int32_t>::max()) {
            return unexpected(storage_corruption("node partition"));
        }
        view.partition_id = static_cast<std::int32_t>(partition);
    } else {
        view.partition_id = std::nullopt;
    }
    view.limit_amount = i64_at(rows, row, 9);
    view.allocated_out = i64_at(rows, row, 10);
    view.consumed = i64_at(rows, row, 11);
    view.reserved = i64_at(rows, row, 12);
    view.revision = u64_at(rows, row, 13);
    view.created_at_ms = i64_at(rows, row, 14);
    view.updated_at_ms = i64_at(rows, row, 15);
    return view;
}

Result<BudgetEntry> entry_row(PGresult* rows, int row) {
    BudgetEntry entry;
    const auto entry_id = id_at<BudgetEntryId>(rows, row, 0);
    const auto tenant = id_at<cell::TenantId>(rows, row, 1);
    const auto node_id = id_at<BudgetNodeId>(rows, row, 4);
    const auto command = id_at<CommandId>(rows, row, 15);
    const auto digest = digest_at(rows, row, 16);
    const auto actor = id_at<PrincipalId>(rows, row, 17);
    if (!entry_id || !tenant || !node_id || !command || !digest || !actor) {
        return unexpected(storage_corruption("budget entry identity"));
    }
    entry.entry_id = *entry_id;
    entry.tenant = *tenant;
    entry.unit = text_at(rows, row, 2);
    entry.period_no = u64_at(rows, row, 3);
    entry.node_id = *node_id;
    const auto kind = budget_entry_kind_from_name(text_at(rows, row, 5));
    if (!kind) return unexpected(storage_corruption("budget entry kind"));
    entry.kind = *kind;
    entry.amount = i64_at(rows, row, 6);
    entry.limit_delta = i64_at(rows, row, 7);
    entry.allocated_out_delta = i64_at(rows, row, 8);
    entry.consumed_delta = i64_at(rows, row, 9);
    entry.reserved_delta = i64_at(rows, row, 10);
    entry.limit_after = i64_at(rows, row, 11);
    entry.allocated_after = i64_at(rows, row, 12);
    entry.consumed_after = i64_at(rows, row, 13);
    entry.reserved_after = i64_at(rows, row, 14);
    entry.command = *command;
    entry.digest = *digest;
    entry.actor = *actor;
    entry.at_ms = i64_at(rows, row, 18);
    return entry;
}

Result<BudgetReservation> reservation_row(PGresult* rows, int row) {
    BudgetReservation reservation;
    const auto reservation_id = id_at<BudgetReservationId>(rows, row, 0);
    const auto tenant = id_at<cell::TenantId>(rows, row, 1);
    const auto node_id = id_at<BudgetNodeId>(rows, row, 4);
    const auto command = id_at<CommandId>(rows, row, 8);
    const auto digest = digest_at(rows, row, 9);
    const auto actor = id_at<PrincipalId>(rows, row, 10);
    if (!reservation_id || !tenant || !node_id || !command || !digest || !actor) {
        return unexpected(storage_corruption("reservation identity"));
    }
    reservation.reservation_id = *reservation_id;
    reservation.tenant = *tenant;
    reservation.unit = text_at(rows, row, 2);
    reservation.period_no = u64_at(rows, row, 3);
    reservation.node_id = *node_id;
    reservation.amount = i64_at(rows, row, 5);
    reservation.settled_amount = optional_i64_at(rows, row, 6);
    const auto state = budget_reservation_state_from_name(text_at(rows, row, 7));
    if (!state) return unexpected(storage_corruption("reservation state"));
    reservation.state = *state;
    reservation.command = *command;
    reservation.digest = *digest;
    reservation.actor = *actor;
    reservation.created_at_ms = i64_at(rows, row, 11);
    reservation.updated_at_ms = i64_at(rows, row, 12);
    reservation.expires_at_ms = optional_i64_at(rows, row, 13);
    const auto policy = budget_expiry_policy_from_name(text_at(rows, row, 14));
    if (!policy) return unexpected(storage_corruption("reservation expiry policy"));
    reservation.expiry_policy = *policy;
    return reservation;
}

Result<BudgetRoleView> role_row(PGresult* rows, int row) {
    BudgetRoleView role;
    const auto tenant = id_at<cell::TenantId>(rows, row, 0);
    if (!tenant) return unexpected(storage_corruption("role identity"));
    role.tenant = *tenant;
    role.role_name = text_at(rows, row, 1);
    role.revision = u64_at(rows, row, 2);
    role.permissions = static_cast<BudgetPermissionMask>(u64_at(rows, row, 3));
    role.max_delegation_depth = static_cast<std::uint32_t>(u64_at(rows, row, 4));
    role.created_at_ms = i64_at(rows, row, 5);
    return role;
}

Result<BudgetGrantView> grant_row(PGresult* rows, int row) {
    BudgetGrantView grant;
    const auto grant_id = id_at<BudgetGrantId>(rows, row, 0);
    const auto tenant = id_at<cell::TenantId>(rows, row, 1);
    const auto principal = id_at<PrincipalId>(rows, row, 2);
    const auto issuer = id_at<PrincipalId>(rows, row, 9);
    const auto command = id_at<CommandId>(rows, row, 10);
    if (!grant_id || !tenant || !principal || !issuer || !command) {
        return unexpected(storage_corruption("grant identity"));
    }
    grant.grant_id = *grant_id;
    grant.tenant = *tenant;
    grant.principal = *principal;
    grant.role_name = text_at(rows, row, 3);
    grant.role_revision = u64_at(rows, row, 4);
    grant.extra_permissions = static_cast<BudgetPermissionMask>(u64_at(rows, row, 5));
    grant.effective_permissions =
        static_cast<BudgetPermissionMask>(u64_at(rows, row, 14));
    grant.parent_grant = id_at<BudgetGrantId>(rows, row, 6);
    grant.depth = static_cast<std::uint32_t>(u64_at(rows, row, 7));
    grant.remaining_depth = static_cast<std::uint32_t>(u64_at(rows, row, 8));
    grant.issuer = *issuer;
    grant.command = *command;
    grant.issued_at_ms = i64_at(rows, row, 11);
    grant.expires_at_ms = optional_i64_at(rows, row, 12);
    grant.revoked_at_ms = optional_i64_at(rows, row, 13);
    return grant;
}

Result<BudgetOwnerView> owner_row(PGresult* rows, int row) {
    BudgetOwnerView owner;
    const auto tenant = id_at<cell::TenantId>(rows, row, 0);
    const auto principal = id_at<PrincipalId>(rows, row, 1);
    const auto added_by = id_at<PrincipalId>(rows, row, 2);
    if (!tenant || !principal || !added_by) {
        return unexpected(storage_corruption("owner identity"));
    }
    owner.tenant = *tenant;
    owner.principal = *principal;
    owner.added_by = *added_by;
    owner.added_at_ms = i64_at(rows, row, 3);
    return owner;
}

// ── Receipts and permissions ────────────────────────────────────────────────

struct StoredReceipt {
    std::string action;
    ContentId digest;
    std::string result_kind;
    std::optional<IdBytes> result_id;
};

Result<std::optional<StoredReceipt>> lookup_receipt(Sql& sql, cell::TenantId tenant,
                                                    const CommandId& command,
                                                    std::string_view expected_action,
                                                    const cell::RequestDigest& expected) {
    Params params;
    params.add_id(tenant);
    params.add_id(command);
    auto rows = sql.run(
        "SELECT action, request_digest, result_kind, result_id "
        "FROM oly_cell.budget_commands WHERE tenant_id = $1 AND command_id = $2",
        params, "receipt.lookup");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<StoredReceipt>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate command receipt"));
    }
    StoredReceipt receipt;
    receipt.action = text_at(rows->get(), 0, 0);
    const auto digest = digest_at(rows->get(), 0, 1);
    if (!digest) return unexpected(storage_corruption("receipt digest"));
    receipt.digest = digest->hash;
    receipt.result_kind = text_at(rows->get(), 0, 2);
    receipt.result_id = id_bytes_at(rows->get(), 0, 3);
    if (receipt.action != expected_action || !(receipt.digest == expected.hash)) {
        return unexpected(err("budget.identity_conflict",
                              "same command id with a different action or digest"));
    }
    return std::optional<StoredReceipt>{std::move(receipt)};
}

Result<void> write_receipt(Sql& sql, cell::TenantId tenant, const CommandId& command,
                           std::string_view action, const cell::RequestDigest& digest,
                           std::string_view result_kind,
                           const std::optional<IdBytes>& result_id,
                           std::int64_t created_at_ms) {
    Params params;
    params.add_id(tenant);
    params.add_id(command);
    params.add(std::string{action});
    params.add_digest(digest);
    params.add(std::string{result_kind});
    if (result_id) params.add_raw16(*result_id);
    else params.add_null();
    params.add_i64(created_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.budget_commands "
        "(tenant_id, command_id, action, request_digest, result_kind, result_id, "
        "created_at_ms) VALUES ($1,$2,$3,$4,$5,$6,$7)",
        params, "receipt.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

struct Authority {
    bool owner{};
    BudgetPermissionMask permissions{};
};

bool authority_allows(const Authority& authority, BudgetPermissionMask mask) {
    return authority.owner || (authority.permissions & mask) == mask;
}

Result<std::int64_t> db_now(Sql& sql) {
    auto rows = sql.run("SELECT oly_cell.wall_ms()", Params{}, "clock");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) != 1) return unexpected(storage_corruption("wall_ms"));
    return i64_at(rows->get(), 0, 0);
}

Result<Authority> load_authority(Sql& sql, cell::TenantId tenant, PrincipalId principal,
                                 std::int64_t now_ms) {
    Authority authority;
    Params owner_params;
    owner_params.add_id(tenant);
    owner_params.add_id(principal);
    auto owner = sql.run(
        "SELECT EXISTS (SELECT 1 FROM oly_cell.budget_owners "
        "WHERE tenant_id = $1 AND principal_id = $2)",
        owner_params, "authority.owner");
    if (!owner) return unexpected(owner.error());
    authority.owner = bool_at(owner->get(), 0, 0);
    if (authority.owner) {
        authority.permissions = budget_owner_implicit_permissions;
        return authority;
    }
    Params grant_params;
    grant_params.add_id(tenant);
    grant_params.add_id(principal);
    grant_params.add_i64(now_ms);
    auto grants = sql.run(
        "SELECT COALESCE(bit_or(r.permissions | g.extra_permissions), 0)::bigint "
        "FROM oly_cell.budget_role_grants g JOIN oly_cell.budget_roles r "
        "ON r.tenant_id = g.tenant_id AND r.role_name = g.role_name "
        "AND r.revision = g.role_revision "
        "WHERE g.tenant_id = $1 AND g.principal_id = $2 "
        "AND g.revoked_at_ms IS NULL "
        "AND (g.expires_at_ms IS NULL OR g.expires_at_ms > $3)",
        grant_params, "authority.grants");
    if (!grants) return unexpected(grants.error());
    authority.permissions =
        static_cast<BudgetPermissionMask>(u64_at(grants->get(), 0, 0));
    return authority;
}

Result<void> require_permission(Sql& sql, cell::TenantId tenant, PrincipalId principal,
                                std::int64_t now_ms, BudgetPermissionMask required) {
    auto authority = load_authority(sql, tenant, principal, now_ms);
    if (!authority) return unexpected(authority.error());
    if (!authority_allows(*authority, required)) {
        return unexpected(err("budget.permission_denied",
                              "actor lacks the required budget permission"));
    }
    return {};
}

Result<void> require_read(Sql& sql, cell::TenantId tenant, PrincipalId actor,
                          std::int64_t now_ms) {
    if (actor.is_nil()) {
        return unexpected(err("budget.invalid_actor", "authenticated actor is required"));
    }
    return require_permission(sql, tenant, actor, now_ms, budget_perm_read);
}

// ── Request-shape helpers for read faces ────────────────────────────────────

Result<void> require_ledger_scope(cell::TenantId tenant, std::string_view unit) {
    auto validated = validate_budget_tenant(tenant);
    if (!validated) return unexpected(validated.error());
    if (!valid_budget_unit(unit)) {
        return unexpected(err("budget.invalid_unit", "invalid budget unit"));
    }
    return {};
}

Result<void> require_scoped_period(cell::TenantId tenant, std::string_view unit,
                                   std::uint64_t period_no) {
    auto scope = require_ledger_scope(tenant, unit);
    if (!scope) return unexpected(scope.error());
    return validate_budget_period_no(period_no);
}

Result<void> require_actor(PrincipalId actor) {
    if (actor.is_nil()) {
        return unexpected(err("budget.invalid_actor", "authenticated actor is required"));
    }
    return {};
}

Result<void> require_page(std::uint32_t limit, std::uint32_t maximum) {
    if (limit == 0 || limit > maximum) {
        return unexpected(err("budget.invalid_page", "page limit is outside 1..maximum"));
    }
    return {};
}

// ── Period/node/reservation loaders (row locks follow the documented order) ─

Result<std::optional<BudgetPeriodView>> load_period(Sql& sql, cell::TenantId tenant,
                                                    const std::string& unit,
                                                    std::uint64_t period_no, bool lock) {
    Params params;
    params.add_id(tenant);
    params.add(unit);
    params.add_u64(period_no);
    std::string statement = "SELECT ";
    statement += kPeriodColumns;
    statement +=
        " FROM oly_cell.budget_periods WHERE tenant_id = $1 AND unit = $2 "
        "AND period_no = $3";
    if (lock) statement += " FOR UPDATE";
    auto rows = sql.run(statement, params, lock ? "period.lock" : "period.get");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<BudgetPeriodView>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("period address"));
    }
    auto parsed = period_row(rows->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<BudgetPeriodView>{std::move(*parsed)};
}

Result<std::optional<BudgetNodeView>> load_node(Sql& sql, cell::TenantId tenant,
                                                const std::string& unit,
                                                std::uint64_t period_no,
                                                BudgetNodeId node_id, bool lock) {
    Params params;
    params.add_id(tenant);
    params.add(unit);
    params.add_u64(period_no);
    params.add_id(node_id);
    std::string statement = "SELECT ";
    statement += kNodeColumns;
    statement +=
        " FROM oly_cell.budget_nodes WHERE tenant_id = $1 AND unit = $2 "
        "AND period_no = $3 AND node_id = $4";
    if (lock) statement += " FOR UPDATE";
    auto rows = sql.run(statement, params, lock ? "node.lock" : "node.get");
    if (!rows) return unexpected(rows.error());
    const int rows_found = PQntuples(rows->get());
    if (rows_found == 0) return std::optional<BudgetNodeView>{};
    if (rows_found != 1) return unexpected(storage_corruption("node identity"));
    auto parsed = node_row(rows->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<BudgetNodeView>{std::move(*parsed)};
}

Result<std::optional<BudgetNodeView>> load_root_node(Sql& sql, cell::TenantId tenant,
                                                     const std::string& unit,
                                                     std::uint64_t period_no, bool lock) {
    Params params;
    params.add_id(tenant);
    params.add(unit);
    params.add_u64(period_no);
    std::string statement = "SELECT ";
    statement += kNodeColumns;
    statement +=
        " FROM oly_cell.budget_nodes WHERE tenant_id = $1 AND unit = $2 "
        "AND period_no = $3 AND kind = 'tenant'";
    if (lock) statement += " FOR UPDATE";
    auto rows = sql.run(statement, params, lock ? "root.lock" : "root.get");
    if (!rows) return unexpected(rows.error());
    const int rows_found = PQntuples(rows->get());
    if (rows_found == 0) return std::optional<BudgetNodeView>{};
    if (rows_found != 1) return unexpected(storage_corruption("tenant root uniqueness"));
    auto parsed = node_row(rows->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<BudgetNodeView>{std::move(*parsed)};
}

// Address lookup for allocate: the unique partial indexes make at most one row match.
Result<std::optional<BudgetNodeView>> load_node_by_address(Sql& sql, cell::TenantId tenant,
                                                           const std::string& unit,
                                                           std::uint64_t period_no,
                                                           const BudgetNodeRef& ref,
                                                           bool lock) {
    Params params;
    params.add_id(tenant);
    params.add(unit);
    params.add_u64(period_no);
    std::string statement = "SELECT ";
    statement += kNodeColumns;
    statement +=
        " FROM oly_cell.budget_nodes WHERE tenant_id = $1 AND unit = $2 "
        "AND period_no = $3";
    switch (ref.kind) {
        case BudgetNodeKind::tenant:
            return unexpected(err("budget.invalid_node_ref",
                                  "tenant root cannot be an allocate target"));
        case BudgetNodeKind::world:
            statement += " AND kind = 'world' AND world_id = $4";
            params.add_id(ref.world);
            break;
        case BudgetNodeKind::principal:
            statement += " AND kind = 'principal' AND principal_id = $4";
            params.add_id(ref.principal);
            break;
        case BudgetNodeKind::partition:
            statement += " AND kind = 'partition' AND partition_id = $4";
            params.add_i64(ref.partition_id);
            break;
    }
    if (lock) statement += " FOR UPDATE";
    auto rows = sql.run(statement, params, lock ? "node.address.lock" : "node.address.get");
    if (!rows) return unexpected(rows.error());
    const int rows_found = PQntuples(rows->get());
    if (rows_found == 0) return std::optional<BudgetNodeView>{};
    if (rows_found != 1) return unexpected(storage_corruption("node address uniqueness"));
    auto parsed = node_row(rows->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<BudgetNodeView>{std::move(*parsed)};
}

// Locks a pair of node rows in ascending node_id byte order (deadlock avoidance). The
// caller passes the two ids; the returned order is unspecified but both are present.
Result<std::vector<BudgetNodeView>> lock_node_pair(Sql& sql, cell::TenantId tenant,
                                                   const std::string& unit,
                                                   std::uint64_t period_no,
                                                   BudgetNodeId first, BudgetNodeId second) {
    if (first.is_nil() || second.is_nil()) {
        return unexpected(err("budget.invalid_node_ref", "budget node is required"));
    }
    Params params;
    params.add_id(tenant);
    params.add(unit);
    params.add_u64(period_no);
    params.add_id(first);
    params.add_id(second);
    std::string statement = "SELECT ";
    statement += kNodeColumns;
    statement +=
        " FROM oly_cell.budget_nodes WHERE tenant_id = $1 AND unit = $2 "
        "AND period_no = $3 AND node_id IN ($4, $5) ORDER BY node_id FOR UPDATE";
    auto rows = sql.run(statement, params, "nodes.pair.lock");
    if (!rows) return unexpected(rows.error());
    std::vector<BudgetNodeView> nodes;
    nodes.reserve(2);
    for (int row = 0; row < PQntuples(rows->get()); ++row) {
        auto parsed = node_row(rows->get(), row);
        if (!parsed) return unexpected(parsed.error());
        nodes.push_back(std::move(*parsed));
    }
    if (nodes.size() != 2) {
        return unexpected(err("budget.node_not_found", "budget node row is missing"));
    }
    return nodes;
}

// Locks a set of budget node rows in ascending node_id byte order so a transfer between
// two subtrees always acquires its four heads in the same global order as allocate and
// reclaim. Duplicate ids are collapsed; the caller must pass only non-nil ids.
Result<std::vector<BudgetNodeView>> lock_node_set(Sql& sql, cell::TenantId tenant,
                                                  const std::string& unit,
                                                  std::uint64_t period_no,
                                                  std::vector<BudgetNodeId> ids) {
    for (const auto& id : ids) {
        if (id.is_nil()) {
            return unexpected(err("budget.invalid_node_ref", "budget node is required"));
        }
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    std::string statement = "SELECT ";
    statement += kNodeColumns;
    statement +=
        " FROM oly_cell.budget_nodes WHERE tenant_id = $1 AND unit = $2 "
        "AND period_no = $3 AND node_id IN (";
    Params params;
    params.add_id(tenant);
    params.add(unit);
    params.add_u64(period_no);
    for (std::size_t i = 0; i < ids.size(); ++i) {
        if (i != 0) statement += ", ";
        statement += "$" + std::to_string(i + 4);
        params.add_id(ids[i]);
    }
    statement += ") ORDER BY node_id FOR UPDATE";
    auto rows = sql.run(statement, params, "nodes.set.lock");
    if (!rows) return unexpected(rows.error());
    std::vector<BudgetNodeView> nodes;
    nodes.reserve(ids.size());
    for (int row = 0; row < PQntuples(rows->get()); ++row) {
        auto parsed = node_row(rows->get(), row);
        if (!parsed) return unexpected(parsed.error());
        nodes.push_back(std::move(*parsed));
    }
    if (nodes.size() != ids.size()) {
        return unexpected(err("budget.node_not_found", "budget node row is missing"));
    }
    return nodes;
}

Result<std::optional<BudgetReservation>> load_reservation(
    Sql& sql, cell::TenantId tenant, const std::string& unit, std::uint64_t period_no,
    BudgetReservationId reservation_id, bool lock) {
    Params params;
    params.add_id(tenant);
    params.add(unit);
    params.add_u64(period_no);
    params.add_id(reservation_id);
    std::string statement = "SELECT ";
    statement += kReservationColumns;
    statement +=
        " FROM oly_cell.budget_reservations WHERE tenant_id = $1 AND unit = $2 "
        "AND period_no = $3 AND reservation_id = $4";
    if (lock) statement += " FOR UPDATE";
    auto rows = sql.run(statement, params,
                        lock ? "reservation.lock" : "reservation.get");
    if (!rows) return unexpected(rows.error());
    const int rows_found = PQntuples(rows->get());
    if (rows_found == 0) return std::optional<BudgetReservation>{};
    if (rows_found != 1) return unexpected(storage_corruption("reservation identity"));
    auto parsed = reservation_row(rows->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<BudgetReservation>{std::move(*parsed)};
}

// ── Mutating helpers ────────────────────────────────────────────────────────

Result<void> insert_period(Sql& sql, cell::TenantId tenant, const std::string& unit,
                           std::uint64_t period_no, BudgetPeriodId period_id,
                           std::int64_t starts_at_ms, std::int64_t ends_at_ms,
                           BudgetCarryoverPolicy policy, std::int64_t at_ms) {
    Params params;
    params.add_id(tenant);
    params.add(unit);
    params.add_u64(period_no);
    params.add_id(period_id);
    params.add_i64(starts_at_ms);
    params.add_i64(ends_at_ms);
    params.add(std::string{budget_period_state_name(BudgetPeriodState::open)});
    params.add(std::string{budget_carryover_policy_name(policy)});
    params.add_i64(0);
    params.add_i64(1);
    params.add_i64(at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.budget_periods "
        "(tenant_id, unit, period_no, period_id, starts_at_ms, ends_at_ms, state, "
        "carryover_policy, carry_in_amount, revision, created_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11)",
        params, "period.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

Result<void> insert_node(Sql& sql, cell::TenantId tenant, const std::string& unit,
                         std::uint64_t period_no, BudgetNodeId node_id,
                         const BudgetNodeRef& ref, std::optional<BudgetNodeId> parent,
                         std::int64_t limit_amount, std::int64_t at_ms) {
    Params params;
    params.add_id(node_id);
    params.add_id(tenant);
    params.add(unit);
    params.add_u64(period_no);
    params.add(std::string{budget_node_kind_name(ref.kind)});
    if (parent) params.add_id(*parent);
    else params.add_null();
    if (ref.world.is_nil()) params.add_null();
    else params.add_id(ref.world);
    if (ref.principal.is_nil()) params.add_null();
    else params.add_id(ref.principal);
    if (ref.kind == BudgetNodeKind::partition) params.add_i64(ref.partition_id);
    else params.add_null();
    params.add_i64(limit_amount);
    params.add_i64(1);
    params.add_i64(at_ms);
    params.add_i64(at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.budget_nodes "
        "(node_id, tenant_id, unit, period_no, kind, parent_node_id, world_id, "
        "principal_id, partition_id, limit_amount, revision, created_at_ms, "
        "updated_at_ms) VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13)",
        params, "node.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

// Only totals/revision/updated_at move; the schema trigger enforces the revision rule.
Result<void> update_node(Sql& sql, const BudgetNodeView& base, std::int64_t limit_amount,
                         std::int64_t allocated_out, std::int64_t consumed,
                         std::int64_t reserved, std::int64_t at_ms) {
    auto totals =
        validate_budget_node_totals(limit_amount, allocated_out, consumed, reserved);
    if (!totals) return unexpected(totals.error());
    Params params;
    params.add_id(base.tenant);
    params.add(base.unit);
    params.add_u64(base.period_no);
    params.add_id(base.node_id);
    params.add_i64(limit_amount);
    params.add_i64(allocated_out);
    params.add_i64(consumed);
    params.add_i64(reserved);
    params.add_u64(base.revision + 1);
    params.add_i64(at_ms);
    params.add_u64(base.revision);
    auto updated = sql.run(
        "UPDATE oly_cell.budget_nodes SET limit_amount = $5, allocated_out = $6, "
        "consumed = $7, reserved = $8, revision = $9, updated_at_ms = $10 "
        "WHERE tenant_id = $1 AND unit = $2 AND period_no = $3 AND node_id = $4 "
        "AND revision = $11",
        params, "node.update");
    if (!updated) return unexpected(updated.error());
    if (std::string_view{PQcmdTuples(updated->get())} != "1") {
        return unexpected(err("budget.serialization_failure",
                              "budget node head moved under the row lock"));
    }
    return {};
}

// Period state/carry-in updates always advance revision (schema guard). A closed row can
// never move again, so only the closing period and its open successor are updated.
Result<void> update_period(Sql& sql, const BudgetPeriodView& base,
                           BudgetPeriodState state, std::int64_t carry_in_amount,
                           std::optional<std::int64_t> closed_at_ms) {
    Params params;
    params.add_id(base.tenant);
    params.add(base.unit);
    params.add_u64(base.period_no);
    params.add_u64(base.revision);
    params.add(std::string{budget_period_state_name(state)});
    params.add_i64(carry_in_amount);
    params.add_optional_i64(closed_at_ms);
    params.add_u64(base.revision + 1);
    auto updated = sql.run(
        "UPDATE oly_cell.budget_periods SET state = $5, carry_in_amount = $6, "
        "closed_at_ms = $7, revision = $8 "
        "WHERE tenant_id = $1 AND unit = $2 AND period_no = $3 AND revision = $4",
        params, "period.update");
    if (!updated) return unexpected(updated.error());
    if (std::string_view{PQcmdTuples(updated->get())} != "1") {
        return unexpected(err("budget.serialization_failure",
                              "budget period head moved under the row lock"));
    }
    return {};
}

Result<BudgetEntry> append_entry(Sql& sql, const cell::CommandKey& key,
                                 std::uint32_t ordinal, const BudgetNodeView& node,
                                 BudgetEntryKind kind, std::int64_t amount,
                                 std::int64_t limit_delta,
                                 std::int64_t allocated_out_delta,
                                 std::int64_t consumed_delta,
                                 std::int64_t reserved_delta,
                                 const cell::CommandIdentity& identity,
                                 const cell::RequestDigest& digest,
                                 std::int64_t at_ms) {
    // The actor is taken from the signed key; the identity is passed for call-site
    // symmetry with the other mutating helpers and is intentionally not re-read here.
    (void)identity;
    BudgetEntry entry;
    entry.entry_id = budget_entry_id_for(key, ordinal);
    entry.tenant = node.tenant;
    entry.unit = node.unit;
    entry.period_no = node.period_no;
    entry.node_id = node.node_id;
    entry.kind = kind;
    entry.amount = amount;
    entry.limit_delta = limit_delta;
    entry.allocated_out_delta = allocated_out_delta;
    entry.consumed_delta = consumed_delta;
    entry.reserved_delta = reserved_delta;
    entry.limit_after = node.limit_amount;
    entry.allocated_after = node.allocated_out;
    entry.consumed_after = node.consumed;
    entry.reserved_after = node.reserved;
    entry.command = key.command;
    entry.digest = digest;
    entry.actor = key.principal;
    entry.at_ms = at_ms;
    Params params;
    params.add_id(entry.entry_id);
    params.add_id(node.tenant);
    params.add(node.unit);
    params.add_u64(node.period_no);
    params.add_id(node.node_id);
    params.add(std::string{budget_entry_kind_name(kind)});
    params.add_i64(amount);
    params.add_i64(limit_delta);
    params.add_i64(allocated_out_delta);
    params.add_i64(consumed_delta);
    params.add_i64(reserved_delta);
    params.add_i64(node.limit_amount);
    params.add_i64(node.allocated_out);
    params.add_i64(node.consumed);
    params.add_i64(node.reserved);
    params.add_id(key.command);
    params.add_digest(digest);
    params.add_id(key.principal);
    params.add_i64(at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.budget_entries "
        "(entry_id, tenant_id, unit, period_no, node_id, kind, amount, limit_delta, "
        "allocated_out_delta, consumed_delta, reserved_delta, limit_after, "
        "allocated_after, consumed_after, reserved_after, command_id, request_digest, "
        "actor_id, at_ms) VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,"
        "$16,$17,$18,$19)",
        params, "entry.insert");
    if (!inserted) return unexpected(inserted.error());
    return entry;
}

Result<BudgetReservation> insert_reservation(
    Sql& sql, const cell::CommandKey& key, cell::TenantId tenant, const std::string& unit,
    std::uint64_t period_no, BudgetNodeId node_id, std::int64_t amount,
    std::optional<std::int64_t> expires_at_ms, BudgetExpiryPolicy expiry_policy,
    const cell::CommandIdentity& identity,
    const cell::RequestDigest& digest, std::int64_t at_ms) {
    // Actor/digest come from the signed key and the canonical request; the identity is
    // accepted only for call-site symmetry.
    (void)identity;
    BudgetReservation reservation;
    reservation.reservation_id = budget_reservation_id_for(key);
    reservation.tenant = tenant;
    reservation.unit = unit;
    reservation.period_no = period_no;
    reservation.node_id = node_id;
    reservation.amount = amount;
    reservation.settled_amount = std::nullopt;
    reservation.state = BudgetReservationState::reserved;
    reservation.command = key.command;
    reservation.digest = digest;
    reservation.actor = key.principal;
    reservation.created_at_ms = at_ms;
    reservation.updated_at_ms = at_ms;
    reservation.expires_at_ms = expires_at_ms;
    reservation.expiry_policy = expiry_policy;
    Params params;
    params.add_id(reservation.reservation_id);
    params.add_id(tenant);
    params.add(unit);
    params.add_u64(period_no);
    params.add_id(node_id);
    params.add_i64(amount);
    params.add(std::string{budget_reservation_state_name(BudgetReservationState::reserved)});
    params.add_id(key.command);
    params.add_digest(digest);
    params.add_id(key.principal);
    params.add_i64(at_ms);
    params.add_i64(at_ms);
    params.add_optional_i64(expires_at_ms);
    params.add(std::string{budget_expiry_policy_name(expiry_policy)});
    auto inserted = sql.run(
        "INSERT INTO oly_cell.budget_reservations "
        "(reservation_id, tenant_id, unit, period_no, node_id, amount, state, "
        "command_id, request_digest, actor_id, created_at_ms, updated_at_ms, "
        "expires_at_ms, expiry_policy) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14)",
        params, "reservation.insert");
    if (!inserted) return unexpected(inserted.error());
    return reservation;
}

Result<void> finish_reservation(Sql& sql, const BudgetReservation& base,
                                BudgetReservationState state,
                                std::optional<std::int64_t> settled_amount,
                                std::int64_t at_ms) {
    Params params;
    params.add_id(base.reservation_id);
    params.add_id(base.tenant);
    params.add(base.unit);
    params.add_u64(base.period_no);
    params.add(std::string{budget_reservation_state_name(state)});
    params.add_optional_i64(settled_amount);
    params.add_i64(at_ms);
    auto updated = sql.run(
        "UPDATE oly_cell.budget_reservations SET state = $5, settled_amount = $6, "
        "updated_at_ms = $7 WHERE reservation_id = $1 AND tenant_id = $2 "
        "AND unit = $3 AND period_no = $4 AND state = 'reserved'",
        params, "reservation.finish");
    if (!updated) return unexpected(updated.error());
    if (std::string_view{PQcmdTuples(updated->get())} != "1") {
        return unexpected(err("budget.reservation_conflict",
                              "reservation was already finalized"));
    }
    return {};
}

// ── Replay constructors ─────────────────────────────────────────────────────
// A matching receipt never re-applies effects: each replay re-reads the current immutable
// rows and marks the result replayed. A vanished authority row is reported instead of
// being guessed (budget.replay_unavailable).

Error replay_unavailable() {
    return err("budget.replay_unavailable",
               "the receipted budget result can no longer be read");
}

Result<std::optional<BudgetPeriodView>> find_period_by_id(Sql& sql, cell::TenantId tenant,
                                                          BudgetPeriodId period_id) {
    Params params;
    params.add_id(tenant);
    params.add_id(period_id);
    auto rows = sql.run(
        "SELECT " + std::string{kPeriodColumns} +
            " FROM oly_cell.budget_periods WHERE tenant_id = $1 AND period_id = $2",
        params, "period.get.by_id");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<BudgetPeriodView>{};
    if (PQntuples(rows->get()) != 1) return unexpected(storage_corruption("period_id"));
    auto parsed = period_row(rows->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<BudgetPeriodView>{std::move(*parsed)};
}

Result<std::vector<BudgetEntry>> entries_for_command(Sql& sql, cell::TenantId tenant,
                                                     const CommandId& command) {
    Params params;
    params.add_id(tenant);
    params.add_id(command);
    auto rows = sql.run(
        "SELECT " + std::string{kEntryColumns} +
            " FROM oly_cell.budget_entries WHERE tenant_id = $1 AND command_id = $2 "
            "ORDER BY entry_id",
        params, "entries.for_command");
    if (!rows) return unexpected(rows.error());
    std::vector<BudgetEntry> entries;
    entries.reserve(static_cast<std::size_t>(PQntuples(rows->get())));
    for (int row = 0; row < PQntuples(rows->get()); ++row) {
        auto parsed = entry_row(rows->get(), row);
        if (!parsed) return unexpected(parsed.error());
        entries.push_back(std::move(*parsed));
    }
    return entries;
}

template <typename Id>
IdBytes to_id_bytes(const Id& id) {
    IdBytes out{};
    std::copy(id.bytes().begin(), id.bytes().end(), out.begin());
    return out;
}

Result<std::optional<BudgetRoleView>> load_role(Sql& sql, cell::TenantId tenant,
                                                const std::string& role_name,
                                                std::uint64_t revision, bool lock) {
    Params params;
    params.add_id(tenant);
    params.add(role_name);
    params.add_u64(revision);
    std::string statement = "SELECT ";
    statement += kRoleColumns;
    statement +=
        " FROM oly_cell.budget_roles WHERE tenant_id = $1 AND role_name = $2 "
        "AND revision = $3";
    if (lock) statement += " FOR UPDATE";
    auto rows = sql.run(statement, params, "role.get");
    if (!rows) return unexpected(rows.error());
    const int rows_found = PQntuples(rows->get());
    if (rows_found == 0) return std::optional<BudgetRoleView>{};
    if (rows_found != 1) return unexpected(storage_corruption("role revision"));
    auto parsed = role_row(rows->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<BudgetRoleView>{std::move(*parsed)};
}

Result<std::optional<BudgetGrantView>> load_grant(Sql& sql, cell::TenantId tenant,
                                                  BudgetGrantId grant_id, bool lock) {
    Params params;
    params.add_id(tenant);
    params.add_id(grant_id);
    std::string statement = "SELECT ";
    statement += kGrantColumns;
    statement +=
        ", (r.permissions | g.extra_permissions)::bigint FROM ";
    statement += kGrantFrom;
    statement += " WHERE g.tenant_id = $1 AND g.grant_id = $2";
    if (lock) statement += " FOR UPDATE OF g";
    auto rows = sql.run(statement, params, "grant.get");
    if (!rows) return unexpected(rows.error());
    const int rows_found = PQntuples(rows->get());
    if (rows_found == 0) return std::optional<BudgetGrantView>{};
    if (rows_found != 1) return unexpected(storage_corruption("grant identity"));
    auto parsed = grant_row(rows->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<BudgetGrantView>{std::move(*parsed)};
}

Result<std::optional<BudgetOwnerView>> load_owner(Sql& sql, cell::TenantId tenant,
                                                  PrincipalId principal, bool lock) {
    Params params;
    params.add_id(tenant);
    params.add_id(principal);
    std::string statement = "SELECT ";
    statement += kOwnerColumns;
    statement +=
        " FROM oly_cell.budget_owners WHERE tenant_id = $1 AND principal_id = $2";
    if (lock) statement += " FOR UPDATE";
    auto rows = sql.run(statement, params, "owner.get");
    if (!rows) return unexpected(rows.error());
    const int rows_found = PQntuples(rows->get());
    if (rows_found == 0) return std::optional<BudgetOwnerView>{};
    if (rows_found != 1) return unexpected(storage_corruption("owner identity"));
    auto parsed = owner_row(rows->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<BudgetOwnerView>{std::move(*parsed)};
}

Result<std::uint64_t> count_owners(Sql& sql, cell::TenantId tenant) {
    Params params;
    params.add_id(tenant);
    auto rows = sql.run(
        "SELECT count(*) FROM oly_cell.budget_owners WHERE tenant_id = $1",
        params, "owner.count");
    if (!rows) return unexpected(rows.error());
    return u64_at(rows->get(), 0, 0);
}

// ── Operation-layer primitives (governance, carryover, replay) ──────────────

// Appends the next immutable role revision. The insert trigger re-checks that revision =
// current MAX(revision) + 1, so a concurrent publish is rejected instead of rewritten.
Result<BudgetRoleView> insert_role(Sql& sql, cell::TenantId tenant,
                                   const std::string& role_name,
                                   BudgetPermissionMask permissions,
                                   std::uint32_t max_delegation_depth,
                                   std::int64_t at_ms) {
    Params lookup;
    lookup.add_id(tenant);
    lookup.add(role_name);
    auto next = sql.run(
        "SELECT COALESCE(MAX(revision), 0) + 1 FROM oly_cell.budget_roles "
        "WHERE tenant_id = $1 AND role_name = $2",
        lookup, "role.next_revision");
    if (!next) return unexpected(next.error());
    const std::uint64_t revision = u64_at(next->get(), 0, 0);
    Params params;
    params.add_id(tenant);
    params.add(role_name);
    params.add_u64(revision);
    params.add_u64(permissions);
    params.add_u64(max_delegation_depth);
    params.add_i64(at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.budget_roles "
        "(tenant_id, role_name, revision, permissions, max_delegation_depth, created_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6)",
        params, "role.insert");
    if (!inserted) return unexpected(inserted.error());
    BudgetRoleView role;
    role.tenant = tenant;
    role.role_name = role_name;
    role.revision = revision;
    role.permissions = permissions;
    role.max_delegation_depth = max_delegation_depth;
    role.created_at_ms = at_ms;
    return role;
}

// Inserts one immutable grant row pinning (role_name, role_revision) and reloads it so
// the joined effective permissions are exactly what the schema computes.
Result<BudgetGrantView> insert_grant(Sql& sql, const cell::CommandKey& key,
                                     cell::TenantId tenant, PrincipalId principal,
                                     const std::string& role_name,
                                     std::uint64_t role_revision,
                                     BudgetPermissionMask extra_permissions,
                                     const std::optional<BudgetGrantId>& parent_grant,
                                     std::uint32_t depth, std::uint32_t remaining_depth,
                                     std::optional<std::int64_t> expires_at_ms,
                                     std::int64_t at_ms) {
    const BudgetGrantId grant_id = budget_grant_id_for(key);
    Params params;
    params.add_id(grant_id);
    params.add_id(tenant);
    params.add_id(principal);
    params.add(role_name);
    params.add_u64(role_revision);
    params.add_u64(extra_permissions);
    if (parent_grant) params.add_id(*parent_grant);
    else params.add_null();
    params.add_u64(depth);
    params.add_u64(remaining_depth);
    params.add_id(key.principal);
    params.add_id(key.command);
    params.add_i64(at_ms);
    params.add_optional_i64(expires_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.budget_role_grants "
        "(grant_id, tenant_id, principal_id, role_name, role_revision, extra_permissions, "
        "parent_grant_id, depth, remaining_depth, issuer_id, command_id, issued_at_ms, "
        "expires_at_ms) VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13)",
        params, "grant.insert");
    if (!inserted) return unexpected(inserted.error());
    auto loaded = load_grant(sql, tenant, grant_id, false);
    if (!loaded) return unexpected(loaded.error());
    if (!*loaded) return unexpected(storage_corruption("grant insert"));
    return std::move(**loaded);
}

Result<void> insert_owner(Sql& sql, cell::TenantId tenant, PrincipalId principal,
                          PrincipalId added_by, std::int64_t at_ms) {
    Params params;
    params.add_id(tenant);
    params.add_id(principal);
    params.add_id(added_by);
    params.add_i64(at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.budget_owners "
        "(tenant_id, principal_id, added_by, added_at_ms) VALUES ($1,$2,$3,$4)",
        params, "owner.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

// The last-owner guard runs as a BEFORE DELETE trigger and raises `budget.last_owner`,
// which sanitized_error surfaces unchanged.
Result<void> delete_owner(Sql& sql, cell::TenantId tenant, PrincipalId principal) {
    Params params;
    params.add_id(tenant);
    params.add_id(principal);
    auto deleted = sql.run(
        "DELETE FROM oly_cell.budget_owners WHERE tenant_id = $1 AND principal_id = $2",
        params, "owner.delete");
    if (!deleted) return unexpected(deleted.error());
    if (std::string_view{PQcmdTuples(deleted->get())} != "1") {
        return unexpected(err("budget.owner_not_found", "budget owner does not exist"));
    }
    return {};
}

// Locks two node rows by id across period boundaries (carryover moves the old period's
// root and the next period's root in one transaction). Ascending node_id order keeps the
// documented node lock order even for this cross-period pair.
Result<std::vector<BudgetNodeView>> lock_node_rows(Sql& sql, cell::TenantId tenant,
                                                   BudgetNodeId first, BudgetNodeId second) {
    if (first.is_nil() || second.is_nil()) {
        return unexpected(err("budget.invalid_node_ref", "budget node is required"));
    }
    if (first == second) {
        return unexpected(err("budget.invalid_node_ref", "carryover nodes must differ"));
    }
    Params params;
    params.add_id(tenant);
    params.add_id(first);
    params.add_id(second);
    std::string statement = "SELECT ";
    statement += kNodeColumns;
    statement +=
        " FROM oly_cell.budget_nodes WHERE tenant_id = $1 AND node_id IN ($2, $3) "
        "ORDER BY node_id FOR UPDATE";
    auto rows = sql.run(statement, params, "nodes.carryover.lock");
    if (!rows) return unexpected(rows.error());
    std::vector<BudgetNodeView> nodes;
    nodes.reserve(2);
    for (int row = 0; row < PQntuples(rows->get()); ++row) {
        auto parsed = node_row(rows->get(), row);
        if (!parsed) return unexpected(parsed.error());
        nodes.push_back(std::move(*parsed));
    }
    if (nodes.size() != 2) {
        return unexpected(err("budget.node_not_found", "budget node row is missing"));
    }
    return nodes;
}

Result<std::uint64_t> count_reserved_reservations(Sql& sql, cell::TenantId tenant,
                                                  const std::string& unit,
                                                  std::uint64_t period_no) {
    Params params;
    params.add_id(tenant);
    params.add(unit);
    params.add_u64(period_no);
    auto rows = sql.run(
        "SELECT count(*) FROM oly_cell.budget_reservations "
        "WHERE tenant_id = $1 AND unit = $2 AND period_no = $3 AND state = 'reserved'",
        params, "reservation.outstanding");
    if (!rows) return unexpected(rows.error());
    return u64_at(rows->get(), 0, 0);
}

// Revokes the target grant and every live descendant in one statement so the deferred
// cascade constraint trigger observes a fully revoked subtree at COMMIT. Returns the
// number of descendants revoked (target excluded).
Result<std::uint64_t> revoke_grant_subtree(Sql& sql, cell::TenantId tenant,
                                           BudgetGrantId grant_id, std::int64_t at_ms) {
    Params params;
    params.add_id(tenant);
    params.add_id(grant_id);
    params.add_i64(at_ms);
    auto updated = sql.run(
        "WITH RECURSIVE subtree AS ("
        " SELECT grant_id FROM oly_cell.budget_role_grants"
        " WHERE tenant_id = $1 AND grant_id = $2"
        " UNION ALL"
        " SELECT g.grant_id FROM oly_cell.budget_role_grants g"
        " JOIN subtree s ON g.parent_grant_id = s.grant_id"
        " WHERE g.tenant_id = $1)"
        " UPDATE oly_cell.budget_role_grants g SET revoked_at_ms = $3"
        " WHERE g.tenant_id = $1"
        " AND g.grant_id IN (SELECT grant_id FROM subtree)"
        " AND g.revoked_at_ms IS NULL",
        params, "grant.revoke");
    if (!updated) return unexpected(updated.error());
    const std::string changed{PQcmdTuples(updated->get())};
    std::uint64_t revoked = 0;
    const auto parsed =
        std::from_chars(changed.data(), changed.data() + changed.size(), revoked);
    if (parsed.ec != std::errc{} || revoked == 0) {
        return unexpected(storage_corruption("grant revoke"));
    }
    return revoked - 1;
}

Result<std::vector<BudgetGrantView>> load_active_grants(Sql& sql, cell::TenantId tenant,
                                                        PrincipalId principal,
                                                        std::int64_t at_ms) {
    Params params;
    params.add_id(tenant);
    params.add_id(principal);
    params.add_i64(at_ms);
    std::string statement = "SELECT ";
    statement += kGrantColumns;
    statement += ", (r.permissions | g.extra_permissions)::bigint FROM ";
    statement += kGrantFrom;
    statement +=
        " WHERE g.tenant_id = $1 AND g.principal_id = $2 "
        "AND g.revoked_at_ms IS NULL "
        "AND (g.expires_at_ms IS NULL OR g.expires_at_ms > $3) "
        "ORDER BY g.grant_id";
    auto rows = sql.run(statement, params, "grants.active");
    if (!rows) return unexpected(rows.error());
    std::vector<BudgetGrantView> grants;
    grants.reserve(static_cast<std::size_t>(PQntuples(rows->get())));
    for (int row = 0; row < PQntuples(rows->get()); ++row) {
        auto parsed = grant_row(rows->get(), row);
        if (!parsed) return unexpected(parsed.error());
        grants.push_back(std::move(*parsed));
    }
    return grants;
}

// ── Replay helpers (a receipted result is re-read, never re-applied) ────────

template <typename T>
Result<T> require_present(Result<std::optional<T>> loaded, Error missing) {
    if (!loaded) return unexpected(loaded.error());
    if (!loaded->has_value()) return unexpected(std::move(missing));
    return std::move(**loaded);
}

template <typename T>
Result<T> require_replayed_row(Result<std::optional<T>> loaded) {
    return require_present(std::move(loaded), replay_unavailable());
}

// Journal entries are immutable, so a replay can re-read the exact rows the first commit
// wrote; a vanished entry means the receipt can no longer be answered.
Result<std::vector<BudgetEntry>> replayed_entries(Sql& sql, cell::TenantId tenant,
                                                  const CommandId& command,
                                                  BudgetEntryKind kind) {
    auto entries = entries_for_command(sql, tenant, command);
    if (!entries) return unexpected(entries.error());
    std::vector<BudgetEntry> matching;
    for (auto& entry : *entries) {
        if (entry.kind == kind) matching.push_back(std::move(entry));
    }
    if (matching.empty()) return unexpected(replay_unavailable());
    return matching;
}

// Re-reads the exact rows a receipted transfer committed: the source comes from the
// signed request (its digest pins the id), the target from the receipt, and the journal
// entries are placed back into the fixed [source, target, source_parent?, target_parent?]
// order. A command whose journal does not match that shape cannot be answered.
Result<BudgetTransferResult> replayed_transfer(Sql& sql,
                                               const TransferBudgetRequest& request,
                                               const StoredReceipt& receipt) {
    if (!receipt.result_id) return unexpected(replay_unavailable());
    auto source = require_replayed_row(load_node(sql, request.tenant, request.unit,
                                                 request.period_no, request.source_node,
                                                 false));
    if (!source) return unexpected(source.error());
    auto target = require_replayed_row(load_node(
        sql, request.tenant, request.unit, request.period_no,
        id_from_bytes<BudgetNodeId>(*receipt.result_id), false));
    if (!target) return unexpected(target.error());
    if (target->node_id != request.target_node) return unexpected(replay_unavailable());
    auto journal = entries_for_command(sql, request.tenant, request.identity.key.command);
    if (!journal) return unexpected(journal.error());
    const BudgetEntry* source_entry = nullptr;
    const BudgetEntry* target_entry = nullptr;
    const BudgetEntry* source_parent_entry = nullptr;
    const BudgetEntry* target_parent_entry = nullptr;
    for (const auto& entry : *journal) {
        if (entry.node_id == source->node_id &&
            entry.kind == BudgetEntryKind::transfer_out) {
            source_entry = &entry;
        } else if (entry.node_id == target->node_id &&
                   entry.kind == BudgetEntryKind::transfer_in) {
            target_entry = &entry;
        } else if (entry.kind == BudgetEntryKind::transfer_out) {
            source_parent_entry = &entry;
        } else if (entry.kind == BudgetEntryKind::transfer_in) {
            target_parent_entry = &entry;
        } else {
            return unexpected(replay_unavailable());
        }
    }
    if (source_entry == nullptr || target_entry == nullptr) {
        return unexpected(replay_unavailable());
    }
    const bool same_parent = source->parent_node == target->parent_node;
    if (same_parent) {
        if (source_parent_entry != nullptr || target_parent_entry != nullptr) {
            return unexpected(replay_unavailable());
        }
    } else if (!source->parent_node || !target->parent_node ||
               source_parent_entry == nullptr || target_parent_entry == nullptr ||
               source_parent_entry->node_id != *source->parent_node ||
               target_parent_entry->node_id != *target->parent_node) {
        return unexpected(replay_unavailable());
    }
    BudgetTransferResult replayed;
    replayed.source = std::move(*source);
    replayed.target = std::move(*target);
    replayed.entries.push_back(*source_entry);
    replayed.entries.push_back(*target_entry);
    if (!same_parent) {
        replayed.entries.push_back(*source_parent_entry);
        replayed.entries.push_back(*target_parent_entry);
    }
    replayed.replayed = true;
    return replayed;
}

// A non-negative aggregate sum read as bigint; SQL guards the cast with a NULL when the
// numeric sum exceeds int64 so overflow is reported instead of silently parsed as zero.
Result<std::int64_t> checked_sum_at(PGresult* rows, int row, int column) {
    if (null_at(rows, row, column)) {
        return unexpected(err("budget.amount_overflow",
                              "budget aggregate total overflows int64"));
    }
    return i64_at(rows, row, column);
}

// ── Request shape checks for requests without a pure-domain validator ───────

Result<void> validate_read_scope(cell::TenantId tenant, const std::string& unit,
                                 std::uint64_t period_no, PrincipalId actor) {
    if (auto scope = require_scoped_period(tenant, unit, period_no); !scope) {
        return unexpected(scope.error());
    }
    return require_actor(actor);
}

Result<void> validate_governance_page(cell::TenantId tenant, PrincipalId actor,
                                      std::uint32_t limit, std::uint32_t maximum) {
    if (auto valid = validate_budget_tenant(tenant); !valid) {
        return unexpected(valid.error());
    }
    if (auto who = require_actor(actor); !who) return unexpected(who.error());
    return require_page(limit, maximum);
}

Result<void> validate_owner_mutation(const cell::CommandIdentity& identity,
                                     std::string_view action, cell::TenantId tenant,
                                     PrincipalId principal,
                                     const cell::RequestDigest& digest,
                                     Result<cell::RequestDigest> computed) {
    if (auto valid = validate_budget_tenant(tenant); !valid) {
        return unexpected(valid.error());
    }
    if (principal.is_nil()) {
        return unexpected(err("budget.invalid_principal", "owner principal is required"));
    }
    if (auto checked = validate_budget_command_identity(identity, action, tenant,
                                                        identity.key.principal);
        !checked) {
        return unexpected(checked.error());
    }
    if (!computed) return unexpected(computed.error());
    if (!(digest == *computed)) {
        return unexpected(err("budget.identity_conflict",
                              "request digest does not match the canonical request"));
    }
    return {};
}

Result<void> validate_add_owner_request(const AddBudgetOwnerRequest& request) {
    return validate_owner_mutation(request.identity, budget_action_add_owner,
                                   request.tenant, request.principal, request.digest,
                                   digest_add_budget_owner(request));
}

Result<void> validate_remove_owner_request(const RemoveBudgetOwnerRequest& request) {
    return validate_owner_mutation(request.identity, budget_action_remove_owner,
                                   request.tenant, request.principal, request.digest,
                                   digest_remove_budget_owner(request));
}

Result<void> validate_list_roles_request(const ListBudgetRolesRequest& request) {
    if (auto page = validate_governance_page(request.tenant, request.actor, request.limit,
                                            max_budget_role_page);
        !page) {
        return unexpected(page.error());
    }
    if (request.after_role_name.has_value()) {
        if (!valid_budget_role_name(*request.after_role_name)) {
            return unexpected(err("budget.invalid_role", "invalid role cursor"));
        }
    } else if (request.after_revision.has_value()) {
        return unexpected(err("budget.invalid_cursor",
                              "role revision cursor requires a role name"));
    }
    if (request.after_revision.has_value() && *request.after_revision == 0) {
        return unexpected(err("budget.invalid_cursor",
                              "role revision cursor must be positive"));
    }
    return {};
}

Result<void> validate_list_grants_request(const ListBudgetGrantsRequest& request) {
    if (auto page = validate_governance_page(request.tenant, request.actor, request.limit,
                                            max_budget_grant_page);
        !page) {
        return unexpected(page.error());
    }
    if (request.principal.has_value() && request.principal->is_nil()) {
        return unexpected(err("budget.invalid_principal", "principal filter must be non-nil"));
    }
    if (request.after_grant.has_value() && request.after_grant->is_nil()) {
        return unexpected(err("budget.invalid_cursor", "grant cursor must be non-nil"));
    }
    return {};
}

Result<void> validate_list_owners_request(const ListBudgetOwnersRequest& request) {
    if (auto page = validate_governance_page(request.tenant, request.actor, request.limit,
                                            max_budget_owner_page);
        !page) {
        return unexpected(page.error());
    }
    if (request.after_principal.has_value() && request.after_principal->is_nil()) {
        return unexpected(err("budget.invalid_cursor", "owner cursor must be non-nil"));
    }
    return {};
}

Result<void> validate_effective_permissions_request(
    const BudgetEffectivePermissionsRequest& request) {
    if (auto valid = validate_budget_tenant(request.tenant); !valid) {
        return unexpected(valid.error());
    }
    if (request.principal.is_nil()) {
        return unexpected(err("budget.invalid_principal", "principal is required"));
    }
    if (auto who = require_actor(request.actor); !who) {
        return unexpected(who.error());
    }
    if (request.at_ms.has_value() && *request.at_ms < 0) {
        return unexpected(err("budget.invalid_time",
                              "effective-permission timestamp must be non-negative"));
    }
    return {};
}

Result<void> validate_usage_request(const BudgetUsageRequest& request) {
    if (auto scope = validate_read_scope(request.tenant, request.unit, request.period_no,
                                         request.actor);
        !scope) {
        return unexpected(scope.error());
    }
    if (request.node.has_value() && request.node->is_nil()) {
        return unexpected(err("budget.invalid_node_ref", "node filter must be non-nil"));
    }
    return {};
}

Result<void> validate_get_node_request(const GetBudgetNodeRequest& request) {
    if (auto scope = validate_read_scope(request.tenant, request.unit, request.period_no,
                                         request.actor);
        !scope) {
        return unexpected(scope.error());
    }
    if (request.node.is_nil()) {
        return unexpected(err("budget.invalid_node_ref", "node is required"));
    }
    return {};
}

// ── Connection pool and implementation state ───────────────────────────────

} // namespace

struct PostgresBudgetStore::Impl {
    explicit Impl(PostgresBudgetStoreOptions options_in) : options(std::move(options_in)) {}

    PostgresBudgetStoreOptions options;
    std::mutex pool_mutex;
    std::condition_variable pool_cv;
    std::vector<PGconn*> connections;
    std::vector<bool> busy;

    PGconn* open_connection() const {
        PGconn* conn = PQconnectdb(options.connection_string.c_str());
        if (!conn || PQstatus(conn) != CONNECTION_OK) {
            if (conn) PQfinish(conn);
            return nullptr;
        }
        if (options.statement_timeout_ms > 0) {
            const std::string statement =
                "SET statement_timeout = " + std::to_string(options.statement_timeout_ms);
            PGresult* set_result = PQexec(conn, statement.c_str());
            if (set_result) PQclear(set_result);
        }
        if (options.lock_timeout_ms > 0) {
            const std::string lock =
                "SET lock_timeout = " + std::to_string(options.lock_timeout_ms);
            PGresult* lock_result = PQexec(conn, lock.c_str());
            if (lock_result) PQclear(lock_result);
        }
        PGresult* encoding = PQexec(conn, "SET client_encoding TO 'UTF8'");
        if (encoding) PQclear(encoding);
        return conn;
    }

    struct Lease {
        Impl* owner{};
        PGconn* conn{};
        std::size_t slot{};
        Lease(Impl* owner_in, PGconn* conn_in, std::size_t slot_in)
            : owner(owner_in), conn(conn_in), slot(slot_in) {}
        ~Lease() {
            if (owner && conn) {
                std::lock_guard<std::mutex> guard(owner->pool_mutex);
                owner->busy[slot] = false;
                owner->pool_cv.notify_one();
            }
        }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept
            : owner(other.owner), conn(other.conn), slot(other.slot) {
            other.owner = nullptr;
            other.conn = nullptr;
        }
        Lease& operator=(Lease&&) = delete;
    };

    // The slot mutex protects only slot ownership (never SQL). Waiting for a slot has its
    // own budget and never consumes the operation's query budget.
    Result<Lease> acquire() {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(options.pool_acquire_timeout_ms);
        std::unique_lock<std::mutex> guard(pool_mutex);
        for (;;) {
            for (std::size_t i = 0; i < busy.size(); ++i) {
                if (busy[i]) continue;
                PGconn* conn = connections[i];
                if (!conn || PQstatus(conn) != CONNECTION_OK) {
                    if (conn) {
                        PQfinish(conn);
                        connections[i] = nullptr;
                    }
                    conn = open_connection();
                    connections[i] = conn;
                }
                if (!conn) {
                    return unexpected(err("budget.unavailable",
                                          "cannot open a PostgreSQL connection"));
                }
                busy[i] = true;
                return Lease{this, conn, i};
            }
            if (pool_cv.wait_until(guard, deadline) == std::cv_status::timeout) {
                return unexpected(err("budget.pool_exhausted",
                                      "budget connection pool is exhausted"));
            }
        }
    }

    void close_all() {
        std::lock_guard<std::mutex> guard(pool_mutex);
        for (PGconn*& conn : connections) {
            if (conn) PQfinish(conn);
            conn = nullptr;
        }
        busy.assign(connections.size(), false);
    }

    Sql session(PGconn* conn) const {
        return Sql{conn, options.client_query_timeout_ms, options.statement_timeout_ms};
    }

    // ── Transaction scaffolding ─────────────────────────────────────────────

    // Runs one operation transaction: BEGIN, authoritative database time, the body, then
    // COMMIT. A body failure rolls back and propagates unchanged; a COMMIT whose reply is
    // not observed becomes budget.commit_unknown (never a definite negative) through
    // commit_transaction.
    template <typename Body>
    auto run_transaction(Sql& sql, Body&& body)
        -> decltype(std::forward<Body>(body)(std::declval<std::int64_t>())) {
        using Outcome = decltype(std::forward<Body>(body)(std::declval<std::int64_t>()));
        auto begun = begin_transaction(sql.conn);
        if (!begun) return Outcome{unexpected(begun.error())};
        auto now = db_now(sql);
        if (!now) {
            (void)rollback(sql.conn);
            return Outcome{unexpected(now.error())};
        }
        Outcome outcome = std::forward<Body>(body)(*now);
        if (!outcome) {
            (void)rollback(sql.conn);
            return outcome;
        }
        auto committed = commit_transaction(sql.conn);
        if (!committed) return Outcome{unexpected(committed.error())};
        return outcome;
    }

    // ── Period lifecycle and inbound entitlement ────────────────────────────

    Result<BudgetPeriodOpenResult> open_period(const OpenBudgetPeriodRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetPeriodOpenResult> {
            auto existing = lookup_receipt(sql, request.tenant, request.identity.key.command,
                                           budget_action_open_period, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto replayed_period = require_replayed_row(find_period_by_id(
                    sql, request.tenant,
                    id_from_bytes<BudgetPeriodId>(*(*existing)->result_id)));
                if (!replayed_period) return unexpected(replayed_period.error());
                auto replayed_root = require_replayed_row(load_root_node(
                    sql, request.tenant, replayed_period->unit,
                    replayed_period->period_no, false));
                if (!replayed_root) return unexpected(replayed_root.error());
                BudgetPeriodOpenResult replayed;
                replayed.period = std::move(*replayed_period);
                replayed.root = std::move(*replayed_root);
                replayed.replayed = true;
                return replayed;
            }

            // D-BUD-5 owner bootstrap: the first caller of a tenant becomes its first
            // owner (same transaction as the period); afterwards only a manage_periods
            // holder may open another period.
            const PrincipalId actor = request.identity.key.principal;
            auto owners = count_owners(sql, request.tenant);
            if (!owners) return unexpected(owners.error());
            if (*owners == 0) {
                auto bootstrapped =
                    insert_owner(sql, request.tenant, actor, actor, now);
                if (!bootstrapped) return unexpected(bootstrapped.error());
            } else {
                auto allowed = require_permission(sql, request.tenant, actor, now,
                                                  budget_perm_manage_periods);
                if (!allowed) return unexpected(allowed.error());
            }

            auto period = load_period(sql, request.tenant, request.unit, request.period_no,
                                      true);
            if (!period) return unexpected(period.error());
            if (*period) {
                return unexpected(err("budget.period_exists",
                                      "budget period address already exists"));
            }
            const BudgetPeriodId period_id = budget_period_id_for(request.identity.key);
            auto inserted_period =
                insert_period(sql, request.tenant, request.unit, request.period_no, period_id,
                              request.starts_at_ms, request.ends_at_ms,
                              request.carryover_policy, now);
            if (!inserted_period) return unexpected(inserted_period.error());
            const BudgetNodeId root_id = budget_node_id_for(request.identity.key);
            auto inserted_root = insert_node(sql, request.tenant, request.unit,
                                             request.period_no, root_id, BudgetNodeRef{},
                                             std::nullopt, 0, now);
            if (!inserted_root) return unexpected(inserted_root.error());
            auto saved_period = require_present(
                load_period(sql, request.tenant, request.unit, request.period_no, false),
                storage_corruption("period after open"));
            if (!saved_period) return unexpected(saved_period.error());
            auto saved_root = require_present(
                load_node(sql, request.tenant, request.unit, request.period_no, root_id,
                          false),
                storage_corruption("root after open"));
            if (!saved_root) return unexpected(saved_root.error());
            auto receipt = write_receipt(sql, request.tenant,
                                         request.identity.key.command,
                                         budget_action_open_period, request.digest,
                                         kReceiptPeriod, to_id_bytes(period_id), now);
            if (!receipt) return unexpected(receipt.error());
            BudgetPeriodOpenResult result;
            result.period = std::move(*saved_period);
            result.root = std::move(*saved_root);
            result.replayed = false;
            return result;
        });
    }

    Result<BudgetPeriodStateResult> begin_close_period(
        const BeginCloseBudgetPeriodRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<BudgetPeriodStateResult> {
                auto existing =
                    lookup_receipt(sql, request.tenant, request.identity.key.command,
                                   budget_action_begin_close, request.digest);
                if (!existing) return unexpected(existing.error());
                if (*existing) {
                    if (!(*existing)->result_id) return unexpected(replay_unavailable());
                    auto replayed = require_replayed_row(find_period_by_id(
                        sql, request.tenant,
                        id_from_bytes<BudgetPeriodId>(*(*existing)->result_id)));
                    if (!replayed) return unexpected(replayed.error());
                    BudgetPeriodStateResult result;
                    result.period = std::move(*replayed);
                    result.replayed = true;
                    return result;
                }
                auto allowed = require_permission(sql, request.tenant,
                                                  request.identity.key.principal, now,
                                                  budget_perm_manage_periods);
                if (!allowed) return unexpected(allowed.error());
                auto period = require_present(
                    load_period(sql, request.tenant, request.unit, request.period_no, true),
                    err("budget.period_not_found", "budget period does not exist"));
                if (!period) return unexpected(period.error());
                if (period->state != BudgetPeriodState::open) {
                    return unexpected(err("budget.period_state_conflict",
                                          "period is not open"));
                }
                auto updated = update_period(sql, *period, BudgetPeriodState::closing,
                                             period->carry_in_amount, std::nullopt);
                if (!updated) return unexpected(updated.error());
                auto current = require_present(
                    load_period(sql, request.tenant, request.unit, request.period_no,
                                false),
                    storage_corruption("period after begin close"));
                if (!current) return unexpected(current.error());
                auto receipt =
                    write_receipt(sql, request.tenant, request.identity.key.command,
                                  budget_action_begin_close, request.digest,
                                  kReceiptPeriodState, to_id_bytes(period->period_id), now);
                if (!receipt) return unexpected(receipt.error());
                BudgetPeriodStateResult result;
                result.period = std::move(*current);
                result.replayed = false;
                return result;
            });
    }

    Result<BudgetPeriodStateResult> close_period(const CloseBudgetPeriodRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<BudgetPeriodStateResult> {
                auto existing =
                    lookup_receipt(sql, request.tenant, request.identity.key.command,
                                   budget_action_close_period, request.digest);
                if (!existing) return unexpected(existing.error());
                if (*existing) {
                    if (!(*existing)->result_id) return unexpected(replay_unavailable());
                    auto replayed = require_replayed_row(find_period_by_id(
                        sql, request.tenant,
                        id_from_bytes<BudgetPeriodId>(*(*existing)->result_id)));
                    if (!replayed) return unexpected(replayed.error());
                    BudgetPeriodStateResult result;
                    result.period = std::move(*replayed);
                    result.replayed = true;
                    return result;
                }
                auto allowed = require_permission(sql, request.tenant,
                                                  request.identity.key.principal, now,
                                                  budget_perm_manage_periods);
                if (!allowed) return unexpected(allowed.error());
                auto period = require_present(
                    load_period(sql, request.tenant, request.unit, request.period_no, true),
                    err("budget.period_not_found", "budget period does not exist"));
                if (!period) return unexpected(period.error());
                if (period->state != BudgetPeriodState::closing) {
                    return unexpected(err("budget.period_state_conflict",
                                          "period is not closing"));
                }
                auto outstanding = count_reserved_reservations(
                    sql, request.tenant, request.unit, request.period_no);
                if (!outstanding) return unexpected(outstanding.error());
                if (*outstanding > 0) {
                    return unexpected(err("budget.reservations_outstanding",
                                          "period still holds reserved reservations"));
                }

                // Lock order: period rows (current before successor), then the two node
                // rows in ascending node_id order, then journal inserts.
                if (period->carryover_policy == BudgetCarryoverPolicy::carry) {
                    auto next = load_period(sql, request.tenant, request.unit,
                                            request.period_no + 1, true);
                    if (!next) return unexpected(next.error());
                    if (!*next || (*next)->state != BudgetPeriodState::open) {
                        return unexpected(err(
                            "budget.next_period_missing",
                            "carryover requires an existing open next period"));
                    }
                    auto root = require_present(
                        load_root_node(sql, request.tenant, request.unit,
                                       request.period_no, false),
                        storage_corruption("closing period root"));
                    if (!root) return unexpected(root.error());
                    auto carry_hint = budget_carryover_amount(*root);
                    if (!carry_hint) return unexpected(carry_hint.error());
                    if (*carry_hint > 0) {
                        auto next_root = require_present(
                            load_root_node(sql, request.tenant, request.unit,
                                           (*next)->period_no, false),
                            storage_corruption("next period root"));
                        if (!next_root) return unexpected(next_root.error());
                        auto locked = lock_node_rows(sql, request.tenant, root->node_id,
                                                     next_root->node_id);
                        if (!locked) return unexpected(locked.error());
                        const BudgetNodeView* old_root = nullptr;
                        const BudgetNodeView* new_root = nullptr;
                        for (const auto& node : *locked) {
                            if (node.node_id == root->node_id) old_root = &node;
                            else if (node.node_id == next_root->node_id) new_root = &node;
                        }
                        if (old_root == nullptr || new_root == nullptr) {
                            return unexpected(storage_corruption("carryover roots"));
                        }
                        auto carry = budget_carryover_amount(*old_root);
                        if (!carry) return unexpected(carry.error());
                        if (*carry > 0) {
                            auto old_limit =
                                budget_checked_sub(old_root->limit_amount, *carry);
                            if (!old_limit) return unexpected(old_limit.error());
                            auto new_limit =
                                budget_checked_add(new_root->limit_amount, *carry);
                            if (!new_limit) return unexpected(new_limit.error());
                            auto old_updated = update_node(
                                sql, *old_root, *old_limit, old_root->allocated_out,
                                old_root->consumed, old_root->reserved, now);
                            if (!old_updated) return unexpected(old_updated.error());
                            auto new_updated = update_node(
                                sql, *new_root, *new_limit, new_root->allocated_out,
                                new_root->consumed, new_root->reserved, now);
                            if (!new_updated) return unexpected(new_updated.error());
                            auto next_updated =
                                update_period(sql, **next, BudgetPeriodState::open, *carry,
                                              std::nullopt);
                            if (!next_updated) return unexpected(next_updated.error());
                            BudgetNodeView old_after = *old_root;
                            old_after.limit_amount = *old_limit;
                            old_after.revision = old_root->revision + 1;
                            old_after.updated_at_ms = now;
                            BudgetNodeView new_after = *new_root;
                            new_after.limit_amount = *new_limit;
                            new_after.revision = new_root->revision + 1;
                            new_after.updated_at_ms = now;
                            auto carry_out = append_entry(
                                sql, request.identity.key, 0, old_after,
                                BudgetEntryKind::carry_out, *carry, -*carry, 0, 0, 0,
                                request.identity, request.digest, now);
                            if (!carry_out) return unexpected(carry_out.error());
                            auto carry_in = append_entry(
                                sql, request.identity.key, 1, new_after,
                                BudgetEntryKind::carry_in, *carry, *carry, 0, 0, 0,
                                request.identity, request.digest, now);
                            if (!carry_in) return unexpected(carry_in.error());
                        }
                    }
                }
                auto closed_update =
                    update_period(sql, *period, BudgetPeriodState::closed,
                                  period->carry_in_amount,
                                  std::optional<std::int64_t>{now});
                if (!closed_update) return unexpected(closed_update.error());
                auto closed = require_present(
                    load_period(sql, request.tenant, request.unit, request.period_no,
                                false),
                    storage_corruption("period after close"));
                if (!closed) return unexpected(closed.error());
                auto receipt =
                    write_receipt(sql, request.tenant, request.identity.key.command,
                                  budget_action_close_period, request.digest,
                                  kReceiptPeriodState, to_id_bytes(period->period_id), now);
                if (!receipt) return unexpected(receipt.error());
                BudgetPeriodStateResult result;
                result.period = std::move(*closed);
                result.replayed = false;
                return result;
            });
    }

    Result<BudgetGrantResult> grant_budget(const GrantBudgetRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetGrantResult> {
            auto existing = lookup_receipt(sql, request.tenant, request.identity.key.command,
                                           budget_action_grant, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto replayed_period = require_replayed_row(load_period(
                    sql, request.tenant, request.unit, request.period_no, false));
                if (!replayed_period) return unexpected(replayed_period.error());
                auto replayed_root = require_replayed_row(load_node(
                    sql, request.tenant, request.unit, request.period_no,
                    id_from_bytes<BudgetNodeId>(*(*existing)->result_id), false));
                if (!replayed_root) return unexpected(replayed_root.error());
                auto replayed_entry = replayed_entries(
                    sql, request.tenant, request.identity.key.command, BudgetEntryKind::grant);
                if (!replayed_entry) return unexpected(replayed_entry.error());
                BudgetGrantResult replayed;
                replayed.period = std::move(*replayed_period);
                replayed.root = std::move(*replayed_root);
                replayed.entry = std::move(replayed_entry->front());
                replayed.replayed = true;
                return replayed;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_manage_periods);
            if (!allowed) return unexpected(allowed.error());
            auto period = require_present(
                load_period(sql, request.tenant, request.unit, request.period_no, true),
                err("budget.period_not_found", "budget period does not exist"));
            if (!period) return unexpected(period.error());
            if (period->state != BudgetPeriodState::open) {
                return unexpected(err("budget.period_state_conflict",
                                      "period is not open"));
            }
            auto root = require_present(
                load_root_node(sql, request.tenant, request.unit, request.period_no, true),
                storage_corruption("tenant root"));
            if (!root) return unexpected(root.error());
            auto limit = budget_checked_add(root->limit_amount, request.amount);
            if (!limit) return unexpected(limit.error());
            auto updated = update_node(sql, *root, *limit, root->allocated_out,
                                       root->consumed, root->reserved, now);
            if (!updated) return unexpected(updated.error());
            BudgetNodeView after = *root;
            after.limit_amount = *limit;
            after.revision = root->revision + 1;
            after.updated_at_ms = now;
            auto entry = append_entry(sql, request.identity.key, 0, after,
                                      BudgetEntryKind::grant, request.amount,
                                      request.amount, 0, 0, 0, request.identity,
                                      request.digest, now);
            if (!entry) return unexpected(entry.error());
            auto receipt = write_receipt(sql, request.tenant,
                                         request.identity.key.command, budget_action_grant,
                                         request.digest, kReceiptGrant,
                                         to_id_bytes(after.node_id), now);
            if (!receipt) return unexpected(receipt.error());
            BudgetGrantResult result;
            result.period = std::move(*period);
            result.root = std::move(after);
            result.entry = std::move(*entry);
            result.replayed = false;
            return result;
        });
    }

    Result<BudgetGrantResult> downgrade_budget(const DowngradeBudgetRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetGrantResult> {
            auto existing = lookup_receipt(sql, request.tenant, request.identity.key.command,
                                           budget_action_downgrade, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto replayed_period = require_replayed_row(load_period(
                    sql, request.tenant, request.unit, request.period_no, false));
                if (!replayed_period) return unexpected(replayed_period.error());
                auto replayed_root = require_replayed_row(load_node(
                    sql, request.tenant, request.unit, request.period_no,
                    id_from_bytes<BudgetNodeId>(*(*existing)->result_id), false));
                if (!replayed_root) return unexpected(replayed_root.error());
                auto replayed_entry = replayed_entries(
                    sql, request.tenant, request.identity.key.command,
                    BudgetEntryKind::downgrade);
                if (!replayed_entry) return unexpected(replayed_entry.error());
                BudgetGrantResult replayed;
                replayed.period = std::move(*replayed_period);
                replayed.root = std::move(*replayed_root);
                replayed.entry = std::move(replayed_entry->front());
                replayed.replayed = true;
                return replayed;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_manage_periods);
            if (!allowed) return unexpected(allowed.error());
            auto period = require_present(
                load_period(sql, request.tenant, request.unit, request.period_no, true),
                err("budget.period_not_found", "budget period does not exist"));
            if (!period) return unexpected(period.error());
            if (period->state != BudgetPeriodState::open) {
                return unexpected(err("budget.period_state_conflict",
                                      "period is not open"));
            }
            auto root = require_present(
                load_root_node(sql, request.tenant, request.unit, request.period_no, true),
                storage_corruption("tenant root"));
            if (!root) return unexpected(root.error());
            if (request.amount > budget_node_available(*root)) {
                return unexpected(err("budget.insufficient_available",
                                      "downgrade exceeds the root's available limit"));
            }
            auto limit = budget_checked_sub(root->limit_amount, request.amount);
            if (!limit) return unexpected(limit.error());
            auto updated = update_node(sql, *root, *limit, root->allocated_out,
                                       root->consumed, root->reserved, now);
            if (!updated) return unexpected(updated.error());
            BudgetNodeView after = *root;
            after.limit_amount = *limit;
            after.revision = root->revision + 1;
            after.updated_at_ms = now;
            auto entry = append_entry(sql, request.identity.key, 0, after,
                                      BudgetEntryKind::downgrade, request.amount,
                                      -request.amount, 0, 0, 0, request.identity,
                                      request.digest, now);
            if (!entry) return unexpected(entry.error());
            auto receipt = write_receipt(sql, request.tenant,
                                         request.identity.key.command,
                                         budget_action_downgrade, request.digest,
                                         kReceiptDowngrade, to_id_bytes(after.node_id), now);
            if (!receipt) return unexpected(receipt.error());
            BudgetGrantResult result;
            result.period = std::move(*period);
            result.root = std::move(after);
            result.entry = std::move(*entry);
            result.replayed = false;
            return result;
        });
    }

    // ── Tree allocation and reclaim ─────────────────────────────────────────

    Result<BudgetAllocationResult> allocate(const AllocateBudgetRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetAllocationResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_allocate, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto replayed_parent = require_replayed_row(load_node(
                    sql, request.tenant, request.unit, request.period_no,
                    request.parent_node, false));
                if (!replayed_parent) return unexpected(replayed_parent.error());
                auto replayed_child = require_replayed_row(load_node(
                    sql, request.tenant, request.unit, request.period_no,
                    id_from_bytes<BudgetNodeId>(*(*existing)->result_id), false));
                if (!replayed_child) return unexpected(replayed_child.error());
                auto replayed_journal = replayed_entries(
                    sql, request.tenant, request.identity.key.command,
                    BudgetEntryKind::allocate);
                if (!replayed_journal) return unexpected(replayed_journal.error());
                const BudgetEntry* parent_entry = nullptr;
                const BudgetEntry* child_entry = nullptr;
                for (const auto& entry : *replayed_journal) {
                    if (entry.node_id == replayed_parent->node_id) parent_entry = &entry;
                    else if (entry.node_id == replayed_child->node_id) child_entry = &entry;
                }
                if (parent_entry == nullptr || child_entry == nullptr) {
                    return unexpected(replay_unavailable());
                }
                BudgetAllocationResult replayed;
                replayed.parent = std::move(*replayed_parent);
                replayed.child = std::move(*replayed_child);
                replayed.entries.push_back(*parent_entry);
                replayed.entries.push_back(*child_entry);
                replayed.replayed = true;
                return replayed;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_allocate);
            if (!allowed) return unexpected(allowed.error());
            auto period = require_present(
                load_period(sql, request.tenant, request.unit, request.period_no, true),
                err("budget.period_not_found", "budget period does not exist"));
            if (!period) return unexpected(period.error());
            if (period->state != BudgetPeriodState::open) {
                return unexpected(err("budget.period_state_conflict",
                                      "period is not open"));
            }
            auto existing_child = load_node_by_address(
                sql, request.tenant, request.unit, request.period_no, request.child, false);
            if (!existing_child) return unexpected(existing_child.error());
            const BudgetNodeId child_id =
                *existing_child ? (*existing_child)->node_id
                                : budget_node_id_for(request.identity.key);
            BudgetNodeView parent_after;
            BudgetNodeView child_after;
            if (*existing_child) {
                auto pair = lock_node_pair(sql, request.tenant, request.unit,
                                           request.period_no, request.parent_node, child_id);
                if (!pair) return unexpected(pair.error());
                const BudgetNodeView* parent = nullptr;
                const BudgetNodeView* child = nullptr;
                for (const auto& node : *pair) {
                    if (node.node_id == request.parent_node) parent = &node;
                    else if (node.node_id == child_id) child = &node;
                }
                if (parent == nullptr || child == nullptr) {
                    return unexpected(storage_corruption("allocation pair"));
                }
                if (!budget_parent_kind_allows(parent->kind, request.child.kind)) {
                    return unexpected(err("budget.parent_kind_invalid",
                                          "parent kind cannot allocate this child kind"));
                }
                if (child->parent_node !=
                    std::optional<BudgetNodeId>{request.parent_node}) {
                    return unexpected(err("budget.node_parent_conflict",
                                          "child address is bound to another parent"));
                }
                if (budget_node_available(*parent) < request.amount) {
                    return unexpected(err("budget.insufficient_available",
                                          "parent has less available limit than requested"));
                }
                auto child_limit =
                    budget_checked_add(child->limit_amount, request.amount);
                if (!child_limit) return unexpected(child_limit.error());
                auto child_updated =
                    update_node(sql, *child, *child_limit, child->allocated_out,
                                child->consumed, child->reserved, now);
                if (!child_updated) return unexpected(child_updated.error());
                child_after = *child;
                child_after.limit_amount = *child_limit;
                child_after.revision = child->revision + 1;
                child_after.updated_at_ms = now;
                auto parent_allocated =
                    budget_checked_add(parent->allocated_out, request.amount);
                if (!parent_allocated) return unexpected(parent_allocated.error());
                auto parent_updated =
                    update_node(sql, *parent, parent->limit_amount, *parent_allocated,
                                parent->consumed, parent->reserved, now);
                if (!parent_updated) return unexpected(parent_updated.error());
                parent_after = *parent;
                parent_after.allocated_out = *parent_allocated;
                parent_after.revision = parent->revision + 1;
                parent_after.updated_at_ms = now;
            } else {
                auto parent = require_present(
                    load_node(sql, request.tenant, request.unit, request.period_no,
                              request.parent_node, true),
                    err("budget.node_not_found", "parent budget node does not exist"));
                if (!parent) return unexpected(parent.error());
                if (!budget_parent_kind_allows(parent->kind, request.child.kind)) {
                    return unexpected(err("budget.parent_kind_invalid",
                                          "parent kind cannot allocate this child kind"));
                }
                if (budget_node_available(*parent) < request.amount) {
                    return unexpected(err("budget.insufficient_available",
                                          "parent has less available limit than requested"));
                }
                auto created = insert_node(sql, request.tenant, request.unit,
                                           request.period_no, child_id, request.child,
                                           request.parent_node, request.amount, now);
                if (!created) return unexpected(created.error());
                auto reloaded_child = require_present(
                    load_node(sql, request.tenant, request.unit, request.period_no,
                              child_id, false),
                    storage_corruption("allocated child"));
                if (!reloaded_child) return unexpected(reloaded_child.error());
                child_after = std::move(*reloaded_child);
                auto parent_allocated =
                    budget_checked_add(parent->allocated_out, request.amount);
                if (!parent_allocated) return unexpected(parent_allocated.error());
                auto parent_updated =
                    update_node(sql, *parent, parent->limit_amount, *parent_allocated,
                                parent->consumed, parent->reserved, now);
                if (!parent_updated) return unexpected(parent_updated.error());
                parent_after = *parent;
                parent_after.allocated_out = *parent_allocated;
                parent_after.revision = parent->revision + 1;
                parent_after.updated_at_ms = now;
            }
            auto parent_entry = append_entry(
                sql, request.identity.key, 0, parent_after, BudgetEntryKind::allocate,
                request.amount, 0, request.amount, 0, 0, request.identity, request.digest,
                now);
            if (!parent_entry) return unexpected(parent_entry.error());
            auto child_entry = append_entry(
                sql, request.identity.key, 1, child_after, BudgetEntryKind::allocate,
                request.amount, request.amount, 0, 0, 0, request.identity, request.digest,
                now);
            if (!child_entry) return unexpected(child_entry.error());
            auto receipt = write_receipt(
                sql, request.tenant, request.identity.key.command, budget_action_allocate,
                request.digest, kReceiptAllocation, to_id_bytes(child_after.node_id), now);
            if (!receipt) return unexpected(receipt.error());
            BudgetAllocationResult result;
            result.parent = std::move(parent_after);
            result.child = std::move(child_after);
            result.entries.push_back(std::move(*parent_entry));
            result.entries.push_back(std::move(*child_entry));
            result.replayed = false;
            return result;
        });
    }

    Result<BudgetAllocationResult> reclaim(const ReclaimBudgetRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetAllocationResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_reclaim, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto replayed_child = require_replayed_row(load_node(
                    sql, request.tenant, request.unit, request.period_no,
                    id_from_bytes<BudgetNodeId>(*(*existing)->result_id), false));
                if (!replayed_child) return unexpected(replayed_child.error());
                if (!replayed_child->parent_node) return unexpected(replay_unavailable());
                auto replayed_parent = require_replayed_row(load_node(
                    sql, request.tenant, request.unit, request.period_no,
                    *replayed_child->parent_node, false));
                if (!replayed_parent) return unexpected(replayed_parent.error());
                auto replayed_journal = replayed_entries(
                    sql, request.tenant, request.identity.key.command,
                    BudgetEntryKind::reclaim);
                if (!replayed_journal) return unexpected(replayed_journal.error());
                const BudgetEntry* child_entry = nullptr;
                const BudgetEntry* parent_entry = nullptr;
                for (const auto& entry : *replayed_journal) {
                    if (entry.node_id == replayed_child->node_id) child_entry = &entry;
                    else if (entry.node_id == replayed_parent->node_id) {
                        parent_entry = &entry;
                    }
                }
                if (parent_entry == nullptr || child_entry == nullptr) {
                    return unexpected(replay_unavailable());
                }
                BudgetAllocationResult replayed;
                replayed.parent = std::move(*replayed_parent);
                replayed.child = std::move(*replayed_child);
                replayed.entries.push_back(*child_entry);
                replayed.entries.push_back(*parent_entry);
                replayed.replayed = true;
                return replayed;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_allocate);
            if (!allowed) return unexpected(allowed.error());
            auto period = require_present(
                load_period(sql, request.tenant, request.unit, request.period_no, true),
                err("budget.period_not_found", "budget period does not exist"));
            if (!period) return unexpected(period.error());
            if (period->state != BudgetPeriodState::open) {
                return unexpected(err("budget.period_state_conflict",
                                      "period is not open"));
            }
            auto base = require_present(
                load_node(sql, request.tenant, request.unit, request.period_no,
                          request.node, false),
                err("budget.node_not_found", "budget node does not exist"));
            if (!base) return unexpected(base.error());
            if (!base->parent_node) {
                return unexpected(err("budget.invalid_reclaim",
                                      "the tenant root cannot be reclaimed"));
            }
            auto pair = lock_node_pair(sql, request.tenant, request.unit,
                                       request.period_no, *base->parent_node,
                                       base->node_id);
            if (!pair) return unexpected(pair.error());
            const BudgetNodeView* child = nullptr;
            const BudgetNodeView* parent = nullptr;
            for (const auto& node : *pair) {
                if (node.node_id == base->node_id) child = &node;
                else if (node.node_id == *base->parent_node) parent = &node;
            }
            if (parent == nullptr || child == nullptr) {
                return unexpected(storage_corruption("reclaim pair"));
            }
            auto reclaimable = budget_reclaimable(*child);
            if (!reclaimable) return unexpected(reclaimable.error());
            if (request.amount > *reclaimable) {
                return unexpected(err("budget.insufficient_available",
                                      "reclaim exceeds the child's reclaimable limit"));
            }
            auto child_limit = budget_checked_sub(child->limit_amount, request.amount);
            if (!child_limit) return unexpected(child_limit.error());
            auto child_updated =
                update_node(sql, *child, *child_limit, child->allocated_out,
                            child->consumed, child->reserved, now);
            if (!child_updated) return unexpected(child_updated.error());
            BudgetNodeView child_after = *child;
            child_after.limit_amount = *child_limit;
            child_after.revision = child->revision + 1;
            child_after.updated_at_ms = now;
            auto parent_allocated =
                budget_checked_sub(parent->allocated_out, request.amount);
            if (!parent_allocated) return unexpected(parent_allocated.error());
            auto parent_updated =
                update_node(sql, *parent, parent->limit_amount, *parent_allocated,
                            parent->consumed, parent->reserved, now);
            if (!parent_updated) return unexpected(parent_updated.error());
            BudgetNodeView parent_after = *parent;
            parent_after.allocated_out = *parent_allocated;
            parent_after.revision = parent->revision + 1;
            parent_after.updated_at_ms = now;
            auto child_entry = append_entry(
                sql, request.identity.key, 0, child_after, BudgetEntryKind::reclaim,
                request.amount, -request.amount, 0, 0, 0, request.identity,
                request.digest, now);
            if (!child_entry) return unexpected(child_entry.error());
            auto parent_entry = append_entry(
                sql, request.identity.key, 1, parent_after, BudgetEntryKind::reclaim,
                request.amount, 0, -request.amount, 0, 0, request.identity,
                request.digest, now);
            if (!parent_entry) return unexpected(parent_entry.error());
            auto receipt = write_receipt(
                sql, request.tenant, request.identity.key.command, budget_action_reclaim,
                request.digest, kReceiptAllocation, to_id_bytes(child_after.node_id), now);
            if (!receipt) return unexpected(receipt.error());
            BudgetAllocationResult result;
            result.parent = std::move(parent_after);
            result.child = std::move(child_after);
            result.entries.push_back(std::move(*child_entry));
            result.entries.push_back(std::move(*parent_entry));
            result.replayed = false;
            return result;
        });
    }

    // ── Escrow transfer between disjoint non-root subtrees ────────────────

    Result<BudgetTransferResult> transfer(const TransferBudgetRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetTransferResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_transfer, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) return replayed_transfer(sql, request, **existing);
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_allocate);
            if (!allowed) return unexpected(allowed.error());
            auto period = require_present(
                load_period(sql, request.tenant, request.unit, request.period_no, true),
                err("budget.period_not_found", "budget period does not exist"));
            if (!period) return unexpected(period.error());
            if (period->state != BudgetPeriodState::open) {
                return unexpected(err("budget.period_state_conflict",
                                      "period is not open"));
            }
            // Parent links are immutable after node creation, so probing them before the
            // lock set is assembled cannot race with a concurrent change.
            auto source_probe = require_present(
                load_node(sql, request.tenant, request.unit, request.period_no,
                          request.source_node, false),
                err("budget.node_not_found", "source budget node does not exist"));
            if (!source_probe) return unexpected(source_probe.error());
            auto target_probe = require_present(
                load_node(sql, request.tenant, request.unit, request.period_no,
                          request.target_node, false),
                err("budget.node_not_found", "target budget node does not exist"));
            if (!target_probe) return unexpected(target_probe.error());
            if (!source_probe->parent_node || !target_probe->parent_node) {
                return unexpected(err("budget.invalid_transfer",
                                      "the tenant root cannot take part in a transfer"));
            }
            std::vector<BudgetNodeId> lock_ids{
                request.source_node, request.target_node, *source_probe->parent_node,
                *target_probe->parent_node};
            auto locked = lock_node_set(sql, request.tenant, request.unit,
                                        request.period_no, std::move(lock_ids));
            if (!locked) return unexpected(locked.error());
            const auto find_locked = [&](BudgetNodeId id) -> const BudgetNodeView* {
                for (const auto& node : *locked) {
                    if (node.node_id == id) return &node;
                }
                return nullptr;
            };
            const BudgetNodeView* source = find_locked(request.source_node);
            const BudgetNodeView* target = find_locked(request.target_node);
            if (source == nullptr || target == nullptr) {
                return unexpected(storage_corruption("transfer pair"));
            }
            const BudgetNodeView* source_parent = find_locked(*source->parent_node);
            const BudgetNodeView* target_parent = find_locked(*target->parent_node);
            if (source_parent == nullptr || target_parent == nullptr) {
                return unexpected(storage_corruption("transfer parent"));
            }
            // Disjoint subtrees only: neither endpoint may be an ancestor of the other.
            Params ancestry_params;
            ancestry_params.add_id(request.tenant);
            ancestry_params.add(request.unit);
            ancestry_params.add_u64(request.period_no);
            ancestry_params.add_id(request.source_node);
            ancestry_params.add_id(request.target_node);
            auto ancestry = sql.run(
                "WITH RECURSIVE src_anc AS ("
                "  SELECT parent_node_id AS node_id FROM oly_cell.budget_nodes"
                "  WHERE tenant_id = $1 AND unit = $2 AND period_no = $3"
                "    AND node_id = $4"
                "  UNION ALL"
                "  SELECT n.parent_node_id FROM oly_cell.budget_nodes n"
                "  JOIN src_anc a ON n.node_id = a.node_id"
                "  WHERE n.tenant_id = $1 AND n.unit = $2 AND n.period_no = $3"
                "    AND n.parent_node_id IS NOT NULL"
                "), tgt_anc AS ("
                "  SELECT parent_node_id AS node_id FROM oly_cell.budget_nodes"
                "  WHERE tenant_id = $1 AND unit = $2 AND period_no = $3"
                "    AND node_id = $5"
                "  UNION ALL"
                "  SELECT n.parent_node_id FROM oly_cell.budget_nodes n"
                "  JOIN tgt_anc a ON n.node_id = a.node_id"
                "  WHERE n.tenant_id = $1 AND n.unit = $2 AND n.period_no = $3"
                "    AND n.parent_node_id IS NOT NULL"
                ") SELECT EXISTS (SELECT 1 FROM src_anc WHERE node_id = $5), "
                "         EXISTS (SELECT 1 FROM tgt_anc WHERE node_id = $4)",
                ancestry_params, "transfer.ancestry");
            if (!ancestry) return unexpected(ancestry.error());
            if (PQntuples(ancestry->get()) != 1) {
                return unexpected(storage_corruption("transfer ancestry"));
            }
            if (bool_at(ancestry->get(), 0, 0) || bool_at(ancestry->get(), 0, 1)) {
                return unexpected(err("budget.invalid_transfer",
                                      "source and target must be disjoint non-root "
                                      "subtrees"));
            }
            auto source_reclaimable = budget_reclaimable(*source);
            if (!source_reclaimable) return unexpected(source_reclaimable.error());
            if (request.amount > *source_reclaimable) {
                return unexpected(err("budget.insufficient_available",
                                      "source has less available limit than requested"));
            }
            const bool same_parent = source->parent_node == target->parent_node;
            std::int64_t source_parent_allocated = source_parent->allocated_out;
            std::int64_t target_parent_allocated = target_parent->allocated_out;
            if (!same_parent) {
                if (request.amount > budget_node_available(*target_parent)) {
                    return unexpected(err(
                        "budget.insufficient_available",
                        "target parent has less available limit than requested"));
                }
                auto sp = budget_checked_sub(source_parent->allocated_out,
                                             request.amount);
                if (!sp) return unexpected(sp.error());
                auto tp = budget_checked_add(target_parent->allocated_out,
                                             request.amount);
                if (!tp) return unexpected(tp.error());
                source_parent_allocated = *sp;
                target_parent_allocated = *tp;
            }
            auto source_limit =
                budget_checked_sub(source->limit_amount, request.amount);
            if (!source_limit) return unexpected(source_limit.error());
            auto target_limit =
                budget_checked_add(target->limit_amount, request.amount);
            if (!target_limit) return unexpected(target_limit.error());

            auto source_updated = update_node(sql, *source, *source_limit,
                                              source->allocated_out, source->consumed,
                                              source->reserved, now);
            if (!source_updated) return unexpected(source_updated.error());
            BudgetNodeView source_after = *source;
            source_after.limit_amount = *source_limit;
            source_after.revision = source->revision + 1;
            source_after.updated_at_ms = now;
            auto target_updated = update_node(sql, *target, *target_limit,
                                              target->allocated_out, target->consumed,
                                              target->reserved, now);
            if (!target_updated) return unexpected(target_updated.error());
            BudgetNodeView target_after = *target;
            target_after.limit_amount = *target_limit;
            target_after.revision = target->revision + 1;
            target_after.updated_at_ms = now;
            BudgetNodeView source_parent_after;
            BudgetNodeView target_parent_after;
            if (!same_parent) {
                auto sp_updated =
                    update_node(sql, *source_parent, source_parent->limit_amount,
                                source_parent_allocated, source_parent->consumed,
                                source_parent->reserved, now);
                if (!sp_updated) return unexpected(sp_updated.error());
                source_parent_after = *source_parent;
                source_parent_after.allocated_out = source_parent_allocated;
                source_parent_after.revision = source_parent->revision + 1;
                source_parent_after.updated_at_ms = now;
                auto tp_updated =
                    update_node(sql, *target_parent, target_parent->limit_amount,
                                target_parent_allocated, target_parent->consumed,
                                target_parent->reserved, now);
                if (!tp_updated) return unexpected(tp_updated.error());
                target_parent_after = *target_parent;
                target_parent_after.allocated_out = target_parent_allocated;
                target_parent_after.revision = target_parent->revision + 1;
                target_parent_after.updated_at_ms = now;
            }
            // Entry ordinals: 0 source limit, 1 target limit, 2 source parent
            // allocated_out, 3 target parent allocated_out. Parents only enter the
            // journal when the two subtrees do not share the same parent.
            auto source_entry = append_entry(
                sql, request.identity.key, 0, source_after, BudgetEntryKind::transfer_out,
                request.amount, -request.amount, 0, 0, 0, request.identity,
                request.digest, now);
            if (!source_entry) return unexpected(source_entry.error());
            auto target_entry = append_entry(
                sql, request.identity.key, 1, target_after, BudgetEntryKind::transfer_in,
                request.amount, request.amount, 0, 0, 0, request.identity,
                request.digest, now);
            if (!target_entry) return unexpected(target_entry.error());
            std::vector<BudgetEntry> entries;
            entries.reserve(same_parent ? 2 : 4);
            entries.push_back(std::move(*source_entry));
            entries.push_back(std::move(*target_entry));
            if (!same_parent) {
                auto source_parent_entry = append_entry(
                    sql, request.identity.key, 2, source_parent_after,
                    BudgetEntryKind::transfer_out, request.amount, 0, -request.amount, 0,
                    0, request.identity, request.digest, now);
                if (!source_parent_entry) return unexpected(source_parent_entry.error());
                auto target_parent_entry = append_entry(
                    sql, request.identity.key, 3, target_parent_after,
                    BudgetEntryKind::transfer_in, request.amount, 0, request.amount, 0, 0,
                    request.identity, request.digest, now);
                if (!target_parent_entry) {
                    return unexpected(target_parent_entry.error());
                }
                entries.push_back(std::move(*source_parent_entry));
                entries.push_back(std::move(*target_parent_entry));
            }
            auto receipt = write_receipt(
                sql, request.tenant, request.identity.key.command, budget_action_transfer,
                request.digest, kReceiptTransfer, to_id_bytes(target_after.node_id), now);
            if (!receipt) return unexpected(receipt.error());
            BudgetTransferResult result;
            result.source = std::move(source_after);
            result.target = std::move(target_after);
            result.entries = std::move(entries);
            result.replayed = false;
            return result;
        });
    }

    // ── In-flight reservations (hot path: period -> node -> reservation) ────

    Result<BudgetReservationResult> reserve(const ReserveBudgetRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetReservationResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_reserve, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto replayed_reservation = require_replayed_row(load_reservation(
                    sql, request.tenant, request.unit, request.period_no,
                    id_from_bytes<BudgetReservationId>(*(*existing)->result_id), false));
                if (!replayed_reservation) return unexpected(replayed_reservation.error());
                auto replayed_node = require_replayed_row(load_node(
                    sql, request.tenant, request.unit, request.period_no,
                    replayed_reservation->node_id, false));
                if (!replayed_node) return unexpected(replayed_node.error());
                auto replayed_entry = replayed_entries(
                    sql, request.tenant, request.identity.key.command,
                    BudgetEntryKind::reserve);
                if (!replayed_entry) return unexpected(replayed_entry.error());
                BudgetReservationResult replayed;
                replayed.reservation = std::move(*replayed_reservation);
                replayed.node = std::move(*replayed_node);
                replayed.entry = std::move(replayed_entry->front());
                replayed.replayed = true;
                return replayed;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_spend);
            if (!allowed) return unexpected(allowed.error());
            auto period = require_present(
                load_period(sql, request.tenant, request.unit, request.period_no, true),
                err("budget.period_not_found", "budget period does not exist"));
            if (!period) return unexpected(period.error());
            if (period->state != BudgetPeriodState::open) {
                return unexpected(err("budget.period_state_conflict",
                                      "period is not open"));
            }
            if (request.expires_at_ms.has_value() &&
                *request.expires_at_ms < now) {
                return unexpected(err("budget.invalid_expiry",
                                      "reservation expiry is already in the past"));
            }
            if (request.expiry_policy == BudgetExpiryPolicy::lease &&
                request.expires_at_ms == now) {
                return unexpected(err("budget.invalid_expiry",
                                      "lease reservation deadline must be in the future"));
            }
            auto node = require_present(
                load_node(sql, request.tenant, request.unit, request.period_no,
                          request.node, true),
                err("budget.node_not_found", "budget node does not exist"));
            if (!node) return unexpected(node.error());
            if (budget_node_available(*node) < request.amount) {
                return unexpected(err("budget.insufficient_available",
                                      "node has less available limit than requested"));
            }
            auto reserved = budget_checked_add(node->reserved, request.amount);
            if (!reserved) return unexpected(reserved.error());
            auto updated = update_node(sql, *node, node->limit_amount,
                                       node->allocated_out, node->consumed, *reserved,
                                       now);
            if (!updated) return unexpected(updated.error());
            BudgetNodeView after = *node;
            after.reserved = *reserved;
            after.revision = node->revision + 1;
            after.updated_at_ms = now;
            auto reservation =
                insert_reservation(sql, request.identity.key, request.tenant,
                                   request.unit, request.period_no, node->node_id,
                                   request.amount, request.expires_at_ms,
                                   request.expiry_policy, request.identity,
                                   request.digest, now);
            if (!reservation) return unexpected(reservation.error());
            auto entry = append_entry(sql, request.identity.key, 0, after,
                                      BudgetEntryKind::reserve, request.amount, 0, 0, 0,
                                      request.amount, request.identity, request.digest,
                                      now);
            if (!entry) return unexpected(entry.error());
            auto receipt = write_receipt(
                sql, request.tenant, request.identity.key.command, budget_action_reserve,
                request.digest, kReceiptReservation,
                to_id_bytes(reservation->reservation_id), now);
            if (!receipt) return unexpected(receipt.error());
            BudgetReservationResult result;
            result.reservation = std::move(*reservation);
            result.node = std::move(after);
            result.entry = std::move(*entry);
            result.replayed = false;
            return result;
        });
    }

    Result<BudgetReservationResult> settle(const SettleBudgetRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetReservationResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_settle, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto replayed_reservation = require_replayed_row(load_reservation(
                    sql, request.tenant, request.unit, request.period_no,
                    id_from_bytes<BudgetReservationId>(*(*existing)->result_id), false));
                if (!replayed_reservation) return unexpected(replayed_reservation.error());
                auto replayed_node = require_replayed_row(load_node(
                    sql, request.tenant, request.unit, request.period_no,
                    replayed_reservation->node_id, false));
                if (!replayed_node) return unexpected(replayed_node.error());
                auto replayed_entry = replayed_entries(
                    sql, request.tenant, request.identity.key.command,
                    BudgetEntryKind::settle);
                if (!replayed_entry) return unexpected(replayed_entry.error());
                BudgetReservationResult replayed;
                replayed.reservation = std::move(*replayed_reservation);
                replayed.node = std::move(*replayed_node);
                replayed.entry = std::move(replayed_entry->front());
                replayed.replayed = true;
                return replayed;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_spend);
            if (!allowed) return unexpected(allowed.error());
            auto base = require_present(
                load_reservation(sql, request.tenant, request.unit, request.period_no,
                                 request.reservation, false),
                err("budget.reservation_not_found", "budget reservation does not exist"));
            if (!base) return unexpected(base.error());
            auto node = require_present(
                load_node(sql, request.tenant, request.unit, request.period_no,
                          base->node_id, true),
                storage_corruption("reservation node"));
            if (!node) return unexpected(node.error());
            auto reservation = require_present(
                load_reservation(sql, request.tenant, request.unit, request.period_no,
                                 request.reservation, true),
                err("budget.reservation_not_found", "budget reservation does not exist"));
            if (!reservation) return unexpected(reservation.error());
            if (reservation->state != BudgetReservationState::reserved) {
                return unexpected(err("budget.reservation_conflict",
                                      "reservation is already finalized"));
            }
            if (request.actual_amount > reservation->amount) {
                return unexpected(err("budget.invalid_amount",
                                      "settled amount exceeds the reservation"));
            }
            auto reserved = budget_checked_sub(node->reserved, reservation->amount);
            if (!reserved) return unexpected(reserved.error());
            auto consumed = budget_checked_add(node->consumed, request.actual_amount);
            if (!consumed) return unexpected(consumed.error());
            auto updated = update_node(sql, *node, node->limit_amount,
                                       node->allocated_out, *consumed, *reserved, now);
            if (!updated) return unexpected(updated.error());
            BudgetNodeView after = *node;
            after.consumed = *consumed;
            after.reserved = *reserved;
            after.revision = node->revision + 1;
            after.updated_at_ms = now;
            auto finished = finish_reservation(sql, *reservation,
                                               BudgetReservationState::settled,
                                               request.actual_amount, now);
            if (!finished) return unexpected(finished.error());
            BudgetReservation settled = *reservation;
            settled.state = BudgetReservationState::settled;
            settled.settled_amount = request.actual_amount;
            settled.updated_at_ms = now;
            auto entry = append_entry(sql, request.identity.key, 0, after,
                                      BudgetEntryKind::settle, request.actual_amount, 0,
                                      0, request.actual_amount, -reservation->amount,
                                      request.identity, request.digest, now);
            if (!entry) return unexpected(entry.error());
            auto receipt = write_receipt(
                sql, request.tenant, request.identity.key.command, budget_action_settle,
                request.digest, kReceiptReservation, to_id_bytes(settled.reservation_id),
                now);
            if (!receipt) return unexpected(receipt.error());
            BudgetReservationResult result;
            result.reservation = std::move(settled);
            result.node = std::move(after);
            result.entry = std::move(*entry);
            result.replayed = false;
            return result;
        });
    }

    Result<BudgetReservationResult> release(const ReleaseBudgetRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetReservationResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_release, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto replayed_reservation = require_replayed_row(load_reservation(
                    sql, request.tenant, request.unit, request.period_no,
                    id_from_bytes<BudgetReservationId>(*(*existing)->result_id), false));
                if (!replayed_reservation) return unexpected(replayed_reservation.error());
                auto replayed_node = require_replayed_row(load_node(
                    sql, request.tenant, request.unit, request.period_no,
                    replayed_reservation->node_id, false));
                if (!replayed_node) return unexpected(replayed_node.error());
                auto replayed_entry = replayed_entries(
                    sql, request.tenant, request.identity.key.command,
                    BudgetEntryKind::release);
                if (!replayed_entry) return unexpected(replayed_entry.error());
                BudgetReservationResult replayed;
                replayed.reservation = std::move(*replayed_reservation);
                replayed.node = std::move(*replayed_node);
                replayed.entry = std::move(replayed_entry->front());
                replayed.replayed = true;
                return replayed;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_spend);
            if (!allowed) return unexpected(allowed.error());
            auto base = require_present(
                load_reservation(sql, request.tenant, request.unit, request.period_no,
                                 request.reservation, false),
                err("budget.reservation_not_found", "budget reservation does not exist"));
            if (!base) return unexpected(base.error());
            auto node = require_present(
                load_node(sql, request.tenant, request.unit, request.period_no,
                          base->node_id, true),
                storage_corruption("reservation node"));
            if (!node) return unexpected(node.error());
            auto reservation = require_present(
                load_reservation(sql, request.tenant, request.unit, request.period_no,
                                 request.reservation, true),
                err("budget.reservation_not_found", "budget reservation does not exist"));
            if (!reservation) return unexpected(reservation.error());
            if (reservation->state != BudgetReservationState::reserved) {
                return unexpected(err("budget.reservation_conflict",
                                      "reservation is already finalized"));
            }
            auto reserved = budget_checked_sub(node->reserved, reservation->amount);
            if (!reserved) return unexpected(reserved.error());
            auto updated = update_node(sql, *node, node->limit_amount,
                                       node->allocated_out, node->consumed, *reserved,
                                       now);
            if (!updated) return unexpected(updated.error());
            BudgetNodeView after = *node;
            after.reserved = *reserved;
            after.revision = node->revision + 1;
            after.updated_at_ms = now;
            auto finished = finish_reservation(sql, *reservation,
                                               BudgetReservationState::released,
                                               std::nullopt, now);
            if (!finished) return unexpected(finished.error());
            BudgetReservation released = *reservation;
            released.state = BudgetReservationState::released;
            released.updated_at_ms = now;
            auto entry = append_entry(sql, request.identity.key, 0, after,
                                      BudgetEntryKind::release, reservation->amount, 0, 0,
                                      0, -reservation->amount, request.identity,
                                      request.digest, now);
            if (!entry) return unexpected(entry.error());
            auto receipt = write_receipt(
                sql, request.tenant, request.identity.key.command, budget_action_release,
                request.digest, kReceiptReservation, to_id_bytes(released.reservation_id),
                now);
            if (!receipt) return unexpected(receipt.error());
            BudgetReservationResult result;
            result.reservation = std::move(released);
            result.node = std::move(after);
            result.entry = std::move(*entry);
            result.replayed = false;
            return result;
        });
    }

    Result<BudgetReservationResult> expire(
        const ExpireBudgetReservationRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetReservationResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_expire, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto replayed_reservation = require_replayed_row(load_reservation(
                    sql, request.tenant, request.unit, request.period_no,
                    id_from_bytes<BudgetReservationId>(*(*existing)->result_id), false));
                if (!replayed_reservation) return unexpected(replayed_reservation.error());
                auto replayed_node = require_replayed_row(load_node(
                    sql, request.tenant, request.unit, request.period_no,
                    replayed_reservation->node_id, false));
                if (!replayed_node) return unexpected(replayed_node.error());
                auto replayed_entry = replayed_entries(
                    sql, request.tenant, request.identity.key.command,
                    BudgetEntryKind::expire);
                if (!replayed_entry) return unexpected(replayed_entry.error());
                BudgetReservationResult replayed;
                replayed.reservation = std::move(*replayed_reservation);
                replayed.node = std::move(*replayed_node);
                replayed.entry = std::move(replayed_entry->front());
                replayed.replayed = true;
                return replayed;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_spend);
            if (!allowed) return unexpected(allowed.error());
            auto base = require_present(
                load_reservation(sql, request.tenant, request.unit, request.period_no,
                                 request.reservation, false),
                err("budget.reservation_not_found", "budget reservation does not exist"));
            if (!base) return unexpected(base.error());
            auto node = require_present(
                load_node(sql, request.tenant, request.unit, request.period_no,
                          base->node_id, true),
                storage_corruption("reservation node"));
            if (!node) return unexpected(node.error());
            auto reservation = require_present(
                load_reservation(sql, request.tenant, request.unit, request.period_no,
                                 request.reservation, true),
                err("budget.reservation_not_found", "budget reservation does not exist"));
            if (!reservation) return unexpected(reservation.error());
            if (reservation->state != BudgetReservationState::reserved) {
                return unexpected(err("budget.reservation_conflict",
                                      "reservation is already finalized"));
            }
            if (reservation->expiry_policy != BudgetExpiryPolicy::lease ||
                !reservation->expires_at_ms.has_value()) {
                return unexpected(err("budget.reservation_not_expirable",
                                      "reservation is not a lease with a TTL"));
            }
            if (*reservation->expires_at_ms > now) {
                return unexpected(err("budget.reservation_not_due",
                                      "lease reservation has not reached its deadline"));
            }
            auto reserved = budget_checked_sub(node->reserved, reservation->amount);
            if (!reserved) return unexpected(reserved.error());
            auto updated = update_node(sql, *node, node->limit_amount,
                                       node->allocated_out, node->consumed, *reserved,
                                       now);
            if (!updated) return unexpected(updated.error());
            BudgetNodeView after = *node;
            after.reserved = *reserved;
            after.revision = node->revision + 1;
            after.updated_at_ms = now;
            auto finished = finish_reservation(sql, *reservation,
                                               BudgetReservationState::expired,
                                               std::nullopt, now);
            if (!finished) return unexpected(finished.error());
            BudgetReservation expired = *reservation;
            expired.state = BudgetReservationState::expired;
            expired.updated_at_ms = now;
            auto entry = append_entry(sql, request.identity.key, 0, after,
                                      BudgetEntryKind::expire, reservation->amount, 0,
                                      0, 0, -reservation->amount, request.identity,
                                      request.digest, now);
            if (!entry) return unexpected(entry.error());
            auto receipt = write_receipt(
                sql, request.tenant, request.identity.key.command, budget_action_expire,
                request.digest, kReceiptReservation, to_id_bytes(expired.reservation_id),
                now);
            if (!receipt) return unexpected(receipt.error());
            BudgetReservationResult result;
            result.reservation = std::move(expired);
            result.node = std::move(after);
            result.entry = std::move(*entry);
            result.replayed = false;
            return result;
        });
    }

    // ── Resource-level role / grant / owner governance ──────────────────────

    Result<BudgetRoleResult> publish_role(const PublishBudgetRoleRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetRoleResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_publish_role, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                const auto revision =
                    parse_receipt_suffix((*existing)->result_kind, kReceiptRolePrefix);
                if (!revision) return unexpected(replay_unavailable());
                auto replayed = require_replayed_row(load_role(
                    sql, request.tenant, request.role_name, *revision, false));
                if (!replayed) return unexpected(replayed.error());
                BudgetRoleResult result;
                result.role = std::move(*replayed);
                result.replayed = true;
                return result;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_manage_grants);
            if (!allowed) return unexpected(allowed.error());
            auto role = insert_role(sql, request.tenant, request.role_name,
                                    request.permissions, request.max_delegation_depth, now);
            if (!role) return unexpected(role.error());
            const std::string kind =
                std::string{kReceiptRolePrefix} + std::to_string(role->revision);
            auto receipt = write_receipt(sql, request.tenant,
                                         request.identity.key.command,
                                         budget_action_publish_role, request.digest, kind,
                                         std::nullopt, now);
            if (!receipt) return unexpected(receipt.error());
            BudgetRoleResult result;
            result.role = std::move(*role);
            result.replayed = false;
            return result;
        });
    }

    Result<BudgetGrantIssueResult> issue_grant(const IssueBudgetGrantRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetGrantIssueResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_issue_grant, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto replayed = require_replayed_row(load_grant(
                    sql, request.tenant,
                    id_from_bytes<BudgetGrantId>(*(*existing)->result_id), false));
                if (!replayed) return unexpected(replayed.error());
                BudgetGrantIssueResult result;
                result.grant = std::move(*replayed);
                result.replayed = true;
                return result;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_manage_grants);
            if (!allowed) return unexpected(allowed.error());
            auto role = require_present(
                load_role(sql, request.tenant, request.role_name, request.role_revision,
                          false),
                err("budget.role_not_found", "role revision does not exist"));
            if (!role) return unexpected(role.error());
            const BudgetPermissionMask requested =
                role->permissions | request.extra_permissions;
            auto authority = load_authority(sql, request.tenant,
                                            request.identity.key.principal, now);
            if (!authority) return unexpected(authority.error());
            if (!authority->owner &&
                (requested & ~authority->permissions) != 0) {
                return unexpected(err(
                    "budget.delegation_denied",
                    "grant permissions exceed the issuer's effective permissions"));
            }
            std::uint32_t depth = 0;
            std::uint32_t remaining_depth = role->max_delegation_depth;
            if (request.parent_grant.has_value()) {
                auto parent = require_present(
                    load_grant(sql, request.tenant, *request.parent_grant, false),
                    err("budget.grant_parent_invalid", "parent grant does not exist"));
                if (!parent) return unexpected(parent.error());
                if (parent->revoked_at_ms.has_value() ||
                    parent->remaining_depth == 0 ||
                    parent->depth >= max_budget_delegation_depth) {
                    return unexpected(err(
                        "budget.grant_parent_invalid",
                        "parent grant cannot delegate further"));
                }
                if (parent->expires_at_ms.has_value() &&
                    (!request.expires_at_ms.has_value() ||
                     *request.expires_at_ms > *parent->expires_at_ms)) {
                    return unexpected(err(
                        "budget.grant_parent_invalid",
                        "delegated grant expiry would outlive its parent"));
                }
                depth = parent->depth + 1;
                remaining_depth = parent->remaining_depth - 1;
            }
            if (request.expires_at_ms.has_value() &&
                *request.expires_at_ms <= now) {
                return unexpected(err("budget.invalid_expiry",
                                      "grant expiry is not in the future"));
            }
            auto grant = insert_grant(sql, request.identity.key, request.tenant,
                                      request.principal, request.role_name,
                                      request.role_revision, request.extra_permissions,
                                      request.parent_grant, depth, remaining_depth,
                                      request.expires_at_ms, now);
            if (!grant) return unexpected(grant.error());
            auto receipt = write_receipt(
                sql, request.tenant, request.identity.key.command,
                budget_action_issue_grant, request.digest, kReceiptGrantIssue,
                to_id_bytes(grant->grant_id), now);
            if (!receipt) return unexpected(receipt.error());
            BudgetGrantIssueResult result;
            result.grant = std::move(*grant);
            result.replayed = false;
            return result;
        });
    }

    Result<BudgetGrantRevokeResult> revoke_grant(const RevokeBudgetGrantRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetGrantRevokeResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_revoke_grant, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto descendants = parse_receipt_suffix((*existing)->result_kind,
                                                        kReceiptGrantRevokePrefix);
                if (!descendants) return unexpected(replay_unavailable());
                auto replayed = require_replayed_row(load_grant(
                    sql, request.tenant,
                    id_from_bytes<BudgetGrantId>(*(*existing)->result_id), false));
                if (!replayed) return unexpected(replayed.error());
                BudgetGrantRevokeResult result;
                result.grant = std::move(*replayed);
                result.revoked_descendants = *descendants;
                result.replayed = true;
                return result;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_manage_grants);
            if (!allowed) return unexpected(allowed.error());
            auto grant = require_present(
                load_grant(sql, request.tenant, request.grant, true),
                err("budget.grant_not_found", "budget grant does not exist"));
            if (!grant) return unexpected(grant.error());
            if (grant->revoked_at_ms.has_value()) {
                return unexpected(err("budget.grant_conflict",
                                      "budget grant is already revoked"));
            }
            auto descendants =
                revoke_grant_subtree(sql, request.tenant, request.grant, now);
            if (!descendants) return unexpected(descendants.error());
            auto revoked = require_present(
                load_grant(sql, request.tenant, request.grant, false),
                storage_corruption("revoked grant"));
            if (!revoked) return unexpected(revoked.error());
            const std::string kind = std::string{kReceiptGrantRevokePrefix} +
                                     std::to_string(*descendants);
            auto receipt = write_receipt(sql, request.tenant,
                                         request.identity.key.command,
                                         budget_action_revoke_grant, request.digest, kind,
                                         to_id_bytes(request.grant), now);
            if (!receipt) return unexpected(receipt.error());
            BudgetGrantRevokeResult result;
            result.grant = std::move(*revoked);
            result.revoked_descendants = *descendants;
            result.replayed = false;
            return result;
        });
    }

    Result<BudgetOwnerResult> add_owner(const AddBudgetOwnerRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetOwnerResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_add_owner, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                if (!(*existing)->result_id) return unexpected(replay_unavailable());
                auto replayed = require_replayed_row(load_owner(
                    sql, request.tenant,
                    id_from_bytes<PrincipalId>(*(*existing)->result_id), false));
                if (!replayed) return unexpected(replayed.error());
                auto remaining = count_owners(sql, request.tenant);
                if (!remaining) return unexpected(remaining.error());
                BudgetOwnerResult result;
                result.owner = std::move(*replayed);
                result.owners_remaining = *remaining;
                result.replayed = true;
                return result;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_manage_owners);
            if (!allowed) return unexpected(allowed.error());
            auto present = load_owner(sql, request.tenant, request.principal, true);
            if (!present) return unexpected(present.error());
            if (*present) {
                return unexpected(err("budget.owner_exists",
                                      "principal is already a budget owner"));
            }
            auto inserted = insert_owner(sql, request.tenant, request.principal,
                                         request.identity.key.principal, now);
            if (!inserted) return unexpected(inserted.error());
            auto owner = require_present(
                load_owner(sql, request.tenant, request.principal, false),
                storage_corruption("owner after insert"));
            if (!owner) return unexpected(owner.error());
            auto remaining = count_owners(sql, request.tenant);
            if (!remaining) return unexpected(remaining.error());
            auto receipt = write_receipt(sql, request.tenant,
                                         request.identity.key.command,
                                         budget_action_add_owner, request.digest,
                                         kReceiptOwnerAdd, to_id_bytes(request.principal),
                                         now);
            if (!receipt) return unexpected(receipt.error());
            BudgetOwnerResult result;
            result.owner = std::move(*owner);
            result.owners_remaining = *remaining;
            result.replayed = false;
            return result;
        });
    }

    Result<BudgetOwnerResult> remove_owner(const RemoveBudgetOwnerRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetOwnerResult> {
            auto existing = lookup_receipt(sql, request.tenant,
                                           request.identity.key.command,
                                           budget_action_remove_owner, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                auto remaining = parse_receipt_suffix((*existing)->result_kind,
                                                      kReceiptOwnerRemovePrefix);
                if (!remaining) return unexpected(replay_unavailable());
                // The owner row is intentionally gone, so an idempotent replay rebuilds
                // the committed membership view from the request and the receipt. The
                // original added_by/added_at are no longer authoritative.
                BudgetOwnerView owner;
                owner.tenant = request.tenant;
                owner.principal = request.principal;
                owner.added_by = request.identity.key.principal;
                owner.added_at_ms = 0;
                BudgetOwnerResult result;
                result.owner = std::move(owner);
                result.owners_remaining = *remaining;
                result.replayed = true;
                return result;
            }
            auto allowed = require_permission(sql, request.tenant,
                                              request.identity.key.principal, now,
                                              budget_perm_manage_owners);
            if (!allowed) return unexpected(allowed.error());
            auto owner = require_present(
                load_owner(sql, request.tenant, request.principal, true),
                err("budget.owner_not_found", "principal is not a budget owner"));
            if (!owner) return unexpected(owner.error());
            auto removed = delete_owner(sql, request.tenant, request.principal);
            if (!removed) return unexpected(removed.error());
            auto remaining = count_owners(sql, request.tenant);
            if (!remaining) return unexpected(remaining.error());
            const std::string kind = std::string{kReceiptOwnerRemovePrefix} +
                                     std::to_string(*remaining);
            auto receipt = write_receipt(sql, request.tenant,
                                         request.identity.key.command,
                                         budget_action_remove_owner, request.digest, kind,
                                         to_id_bytes(request.principal), now);
            if (!receipt) return unexpected(receipt.error());
            BudgetOwnerResult result;
            result.owner = std::move(*owner);
            result.owners_remaining = *remaining;
            result.replayed = false;
            return result;
        });
    }

    // ── Bounded read faces ──────────────────────────────────────────────────

    Result<BudgetPeriodView> get_period(const GetBudgetPeriodRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetPeriodView> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            return require_present(
                load_period(sql, request.tenant, request.unit, request.period_no, false),
                err("budget.period_not_found", "budget period does not exist"));
        });
    }

    Result<BudgetPeriodPage> list_periods(const ListBudgetPeriodsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetPeriodPage> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            std::string statement = "SELECT ";
            statement += kPeriodColumns;
            statement += " FROM oly_cell.budget_periods WHERE tenant_id = $1";
            Params params;
            params.add_id(request.tenant);
            int index = 2;
            if (request.unit.has_value()) {
                params.add(*request.unit);
                statement += " AND unit = $" + std::to_string(index++);
            }
            if (request.after_period_no.has_value()) {
                params.add_u64(*request.after_period_no);
                statement += " AND period_no > $" + std::to_string(index++);
            }
            statement += " ORDER BY unit, period_no LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "period.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            BudgetPeriodPage page;
            page.periods.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto parsed = period_row(rows->get(), row);
                if (!parsed) return unexpected(parsed.error());
                page.periods.push_back(std::move(*parsed));
            }
            page.truncated = available > take;
            return page;
        });
    }

    Result<BudgetNodeView> get_node(const GetBudgetNodeRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetNodeView> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            return require_present(
                load_node(sql, request.tenant, request.unit, request.period_no,
                          request.node, false),
                err("budget.node_not_found", "budget node does not exist"));
        });
    }

    Result<BudgetNodePage> list_nodes(const ListBudgetNodesRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetNodePage> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            std::string statement = "SELECT ";
            statement += kNodeColumns;
            statement +=
                " FROM oly_cell.budget_nodes WHERE tenant_id = $1 AND unit = $2 "
                "AND period_no = $3";
            Params params;
            params.add_id(request.tenant);
            params.add(request.unit);
            params.add_u64(request.period_no);
            int index = 4;
            if (request.kind.has_value()) {
                params.add(std::string{budget_node_kind_name(*request.kind)});
                statement += " AND kind = $" + std::to_string(index++);
            }
            if (request.parent_node.has_value()) {
                params.add_id(*request.parent_node);
                statement += " AND parent_node_id = $" + std::to_string(index++);
            }
            if (request.after_node.has_value()) {
                params.add_id(*request.after_node);
                statement += " AND node_id > $" + std::to_string(index++);
            }
            statement += " ORDER BY node_id LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "node.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            BudgetNodePage page;
            page.nodes.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto parsed = node_row(rows->get(), row);
                if (!parsed) return unexpected(parsed.error());
                page.nodes.push_back(std::move(*parsed));
            }
            page.truncated = available > take;
            return page;
        });
    }

    Result<BudgetEntryPage> list_entries(const ListBudgetEntriesRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetEntryPage> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            std::string statement = "SELECT ";
            statement += kEntryColumns;
            statement +=
                " FROM oly_cell.budget_entries WHERE tenant_id = $1 AND unit = $2 "
                "AND period_no = $3";
            Params params;
            params.add_id(request.tenant);
            params.add(request.unit);
            params.add_u64(request.period_no);
            int index = 4;
            if (request.node.has_value()) {
                params.add_id(*request.node);
                statement += " AND node_id = $" + std::to_string(index++);
            }
            if (request.after_at_ms.has_value() && request.after_entry.has_value()) {
                const int at_index = index++;
                const int entry_index = index++;
                params.add_i64(*request.after_at_ms);
                params.add_id(*request.after_entry);
                statement += " AND (at_ms > $" + std::to_string(at_index) +
                             " OR (at_ms = $" + std::to_string(at_index) +
                             " AND entry_id > $" + std::to_string(entry_index) + "))";
            }
            statement += " ORDER BY at_ms, entry_id LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "entry.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            BudgetEntryPage page;
            page.entries.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto parsed = entry_row(rows->get(), row);
                if (!parsed) return unexpected(parsed.error());
                page.entries.push_back(std::move(*parsed));
            }
            page.truncated = available > take;
            return page;
        });
    }

    Result<BudgetReservationPage> list_reservations(
        const ListBudgetReservationsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetReservationPage> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            std::string statement = "SELECT ";
            statement += kReservationColumns;
            statement +=
                " FROM oly_cell.budget_reservations WHERE tenant_id = $1 AND unit = $2 "
                "AND period_no = $3";
            Params params;
            params.add_id(request.tenant);
            params.add(request.unit);
            params.add_u64(request.period_no);
            int index = 4;
            if (request.state.has_value()) {
                params.add(std::string{budget_reservation_state_name(*request.state)});
                statement += " AND state = $" + std::to_string(index++);
            }
            if (request.node.has_value()) {
                params.add_id(*request.node);
                statement += " AND node_id = $" + std::to_string(index++);
            }
            if (request.after_reservation.has_value()) {
                params.add_id(*request.after_reservation);
                statement += " AND reservation_id > $" + std::to_string(index++);
            }
            statement += " ORDER BY reservation_id LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "reservation.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            BudgetReservationPage page;
            page.reservations.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto parsed = reservation_row(rows->get(), row);
                if (!parsed) return unexpected(parsed.error());
                page.reservations.push_back(std::move(*parsed));
            }
            page.truncated = available > take;
            return page;
        });
    }

    Result<BudgetReservationPage> list_due_reservations(
        const ListDueBudgetReservationsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetReservationPage> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            std::string statement = "SELECT ";
            statement += kReservationColumns;
            statement +=
                " FROM oly_cell.budget_reservations WHERE tenant_id = $1 AND unit = $2 "
                "AND state = 'reserved' AND expiry_policy = 'lease' "
                "AND expires_at_ms <= $3 ORDER BY expires_at_ms, reservation_id LIMIT $4";
            Params params;
            params.add_id(request.tenant);
            params.add(request.unit);
            params.add_i64(now);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "reservation.due_list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            BudgetReservationPage page;
            page.reservations.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto parsed = reservation_row(rows->get(), row);
                if (!parsed) return unexpected(parsed.error());
                page.reservations.push_back(std::move(*parsed));
            }
            page.truncated = available > take;
            return page;
        });
    }

    Result<BudgetUsageView> usage(const BudgetUsageRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetUsageView> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            auto period = require_present(
                load_period(sql, request.tenant, request.unit, request.period_no, false),
                err("budget.period_not_found", "budget period does not exist"));
            if (!period) return unexpected(period.error());
            BudgetNodeView node;
            if (request.node.has_value()) {
                auto loaded = require_present(
                    load_node(sql, request.tenant, request.unit, request.period_no,
                              *request.node, false),
                    err("budget.node_not_found", "budget node does not exist"));
                if (!loaded) return unexpected(loaded.error());
                node = std::move(*loaded);
            } else {
                auto root = require_present(
                    load_root_node(sql, request.tenant, request.unit, request.period_no,
                                   false),
                    storage_corruption("tenant root"));
                if (!root) return unexpected(root.error());
                node = std::move(*root);
            }
            const std::string scope =
                " FROM oly_cell.budget_entries WHERE tenant_id = $1 AND unit = $2 "
                "AND period_no = $3 AND node_id = $4";
            Params key_params;
            key_params.add_id(request.tenant);
            key_params.add(request.unit);
            key_params.add_u64(request.period_no);
            key_params.add_id(node.node_id);
            auto sums = sql.run(
                "SELECT COALESCE(sum(limit_delta), 0)::bigint, "
                "COALESCE(sum(allocated_out_delta), 0)::bigint, "
                "COALESCE(sum(consumed_delta), 0)::bigint, "
                "COALESCE(sum(reserved_delta), 0)::bigint, count(*)::bigint" +
                    scope,
                key_params, "usage.sums");
            if (!sums) return unexpected(sums.error());
            auto latest = sql.run(
                "SELECT limit_after, allocated_after, consumed_after, reserved_after" +
                    scope + " ORDER BY at_ms DESC, entry_id DESC LIMIT 1",
                key_params, "usage.latest");
            if (!latest) return unexpected(latest.error());
            std::string totals_statement =
                "SELECT kind, count(*)::bigint, COALESCE(sum(amount), 0)::bigint" + scope;
            Params totals_params;
            totals_params.add_id(request.tenant);
            totals_params.add(request.unit);
            totals_params.add_u64(request.period_no);
            totals_params.add_id(node.node_id);
            if (request.kind.has_value()) {
                totals_params.add(
                    std::string{budget_entry_kind_name(*request.kind)});
                totals_statement += " AND kind = $5";
            }
            totals_statement += " GROUP BY kind ORDER BY kind";
            auto totals = sql.run(totals_statement, totals_params, "usage.totals");
            if (!totals) return unexpected(totals.error());
            BudgetUsageView view;
            view.period = std::move(*period);
            view.node = std::move(node);
            view.entries_scanned =
                static_cast<std::uint64_t>(i64_at(sums->get(), 0, 4));
            for (int row = 0; row < PQntuples(totals->get()); ++row) {
                const auto kind =
                    budget_entry_kind_from_name(text_at(totals->get(), row, 0));
                if (!kind) return unexpected(storage_corruption("entry kind"));
                BudgetEntryKindTotal total;
                total.kind = *kind;
                total.count =
                    static_cast<std::uint64_t>(i64_at(totals->get(), row, 1));
                total.amount = i64_at(totals->get(), row, 2);
                view.entry_totals.push_back(total);
            }
            // Reconciled only when every delta sum and the latest snapshot equal the
            // mutable head; a tampered head is reported, never silently repaired.
            bool reconciled = i64_at(sums->get(), 0, 0) == view.node.limit_amount &&
                              i64_at(sums->get(), 0, 1) == view.node.allocated_out &&
                              i64_at(sums->get(), 0, 2) == view.node.consumed &&
                              i64_at(sums->get(), 0, 3) == view.node.reserved;
            if (PQntuples(latest->get()) == 1) {
                reconciled = reconciled &&
                             i64_at(latest->get(), 0, 0) == view.node.limit_amount &&
                             i64_at(latest->get(), 0, 1) == view.node.allocated_out &&
                             i64_at(latest->get(), 0, 2) == view.node.consumed &&
                             i64_at(latest->get(), 0, 3) == view.node.reserved;
            } else {
                reconciled = reconciled && view.node.limit_amount == 0 &&
                             view.node.allocated_out == 0 &&
                             view.node.consumed == 0 && view.node.reserved == 0;
            }
            view.reconciled = reconciled;
            return view;
        });
    }

    Result<BudgetPeriodReport> period_report(
        const BudgetPeriodReportRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<BudgetPeriodReport> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            auto period = require_present(
                load_period(sql, request.tenant, request.unit, request.period_no, false),
                err("budget.period_not_found", "budget period does not exist"));
            if (!period) return unexpected(period.error());
            Params params;
            params.add_id(request.tenant);
            params.add(request.unit);
            params.add_u64(request.period_no);
            // SQL guards each int64 cast behind a NULL so an overflowing aggregate is
            // reported explicitly instead of being truncated by libpq text parsing.
            const auto guarded_sum = [](const char* column) {
                return std::string{"CASE WHEN COALESCE(sum("} + column +
                       "),0) > 9223372036854775807 THEN NULL ELSE COALESCE(sum(" +
                       column + "),0)::bigint END";
            };
            auto sums = sql.run(
                "SELECT count(*)::bigint, " + guarded_sum("limit_amount") + ", " +
                    guarded_sum("allocated_out") + ", " + guarded_sum("consumed") +
                    ", " + guarded_sum("reserved") +
                    " FROM oly_cell.budget_nodes WHERE tenant_id = $1 AND unit = $2 "
                    "AND period_no = $3",
                params, "report.sums");
            if (!sums) return unexpected(sums.error());
            if (PQntuples(sums->get()) != 1) {
                return unexpected(storage_corruption("period report sums"));
            }
            auto limit_total = checked_sum_at(sums->get(), 0, 1);
            if (!limit_total) return unexpected(limit_total.error());
            auto allocated_total = checked_sum_at(sums->get(), 0, 2);
            if (!allocated_total) return unexpected(allocated_total.error());
            auto consumed_total = checked_sum_at(sums->get(), 0, 3);
            if (!consumed_total) return unexpected(consumed_total.error());
            auto reserved_total = checked_sum_at(sums->get(), 0, 4);
            if (!reserved_total) return unexpected(reserved_total.error());
            auto committed = budget_checked_add(*allocated_total, *consumed_total);
            if (!committed) return unexpected(committed.error());
            auto committed_all = budget_checked_add(*committed, *reserved_total);
            if (!committed_all) return unexpected(committed_all.error());
            auto available_total = budget_checked_sub(*limit_total, *committed_all);
            if (!available_total) return unexpected(available_total.error());
            if (*available_total < 0) {
                return unexpected(storage_corruption("period node totals"));
            }

            auto journal = sql.run(
                "SELECT count(*)::bigint, "
                "CASE WHEN sum(limit_delta) IS NULL THEN 0 "
                "     WHEN sum(limit_delta) BETWEEN -9223372036854775808 "
                "          AND 9223372036854775807 THEN sum(limit_delta)::bigint END, "
                "CASE WHEN sum(allocated_out_delta) IS NULL THEN 0 "
                "     WHEN sum(allocated_out_delta) BETWEEN -9223372036854775808 "
                "          AND 9223372036854775807 THEN sum(allocated_out_delta)::bigint END, "
                "CASE WHEN sum(consumed_delta) IS NULL THEN 0 "
                "     WHEN sum(consumed_delta) BETWEEN -9223372036854775808 "
                "          AND 9223372036854775807 THEN sum(consumed_delta)::bigint END, "
                "CASE WHEN sum(reserved_delta) IS NULL THEN 0 "
                "     WHEN sum(reserved_delta) BETWEEN -9223372036854775808 "
                "          AND 9223372036854775807 THEN sum(reserved_delta)::bigint END "
                "FROM oly_cell.budget_entries WHERE tenant_id = $1 AND unit = $2 "
                "AND period_no = $3",
                params, "report.journal");
            if (!journal) return unexpected(journal.error());
            if (PQntuples(journal->get()) != 1) {
                return unexpected(storage_corruption("period report journal"));
            }
            bool reconciled = true;
            const auto matches = [&](int column, std::int64_t head) {
                if (null_at(journal->get(), 0, column)) return false;
                return i64_at(journal->get(), 0, column) == head;
            };
            reconciled = reconciled && matches(1, *limit_total) &&
                         matches(2, *allocated_total) && matches(3, *consumed_total) &&
                         matches(4, *reserved_total);

            auto totals = sql.run(
                "SELECT kind, count(*)::bigint, " + guarded_sum("amount") +
                    " FROM oly_cell.budget_entries WHERE tenant_id = $1 AND unit = $2 "
                    "AND period_no = $3 GROUP BY kind ORDER BY kind",
                params, "report.totals");
            if (!totals) return unexpected(totals.error());
            BudgetPeriodReport report;
            report.tenant = request.tenant;
            report.unit = request.unit;
            report.period_no = request.period_no;
            report.state = period->state;
            report.revision = period->revision;
            report.node_count =
                static_cast<std::uint64_t>(i64_at(sums->get(), 0, 0));
            report.limit_total = *limit_total;
            report.allocated_total = *allocated_total;
            report.consumed_total = *consumed_total;
            report.reserved_total = *reserved_total;
            report.available_total = *available_total;
            std::uint64_t scanned = 0;
            for (int row = 0; row < PQntuples(totals->get()); ++row) {
                const auto kind =
                    budget_entry_kind_from_name(text_at(totals->get(), row, 0));
                if (!kind) return unexpected(storage_corruption("entry kind"));
                auto amount = checked_sum_at(totals->get(), row, 2);
                if (!amount) return unexpected(amount.error());
                BudgetEntryKindTotal total;
                total.kind = *kind;
                total.count =
                    static_cast<std::uint64_t>(i64_at(totals->get(), row, 1));
                total.amount = *amount;
                scanned += total.count;
                report.entry_totals.push_back(total);
            }
            report.entries_scanned = scanned;

            // Per-node agreement: every node's delta sums and latest snapshot must equal
            // its mutable head. Aggregate equality alone could hide two offsetting
            // node-level disagreements, so the report requires both.
            auto mismatches = sql.run(
                "SELECT count(*)::bigint FROM ("
                " SELECT 1 FROM oly_cell.budget_nodes n"
                " LEFT JOIN ("
                "   SELECT node_id, sum(limit_delta) AS ld,"
                "          sum(allocated_out_delta) AS ad,"
                "          sum(consumed_delta) AS cd,"
                "          sum(reserved_delta) AS rd"
                "   FROM oly_cell.budget_entries"
                "   WHERE tenant_id = $1 AND unit = $2 AND period_no = $3"
                "   GROUP BY node_id"
                " ) e ON e.node_id = n.node_id"
                " LEFT JOIN LATERAL ("
                "   SELECT l.limit_after, l.allocated_after, l.consumed_after,"
                "          l.reserved_after"
                "   FROM oly_cell.budget_entries l"
                "   WHERE l.tenant_id = n.tenant_id AND l.unit = n.unit"
                "     AND l.period_no = n.period_no AND l.node_id = n.node_id"
                "   ORDER BY l.at_ms DESC, l.entry_id DESC LIMIT 1"
                " ) s ON true"
                " WHERE n.tenant_id = $1 AND n.unit = $2 AND n.period_no = $3"
                "   AND (COALESCE(e.ld, 0) <> n.limit_amount::numeric"
                "        OR COALESCE(e.ad, 0) <> n.allocated_out::numeric"
                "        OR COALESCE(e.cd, 0) <> n.consumed::numeric"
                "        OR COALESCE(e.rd, 0) <> n.reserved::numeric"
                "        OR (s.limit_after IS NOT NULL AND ("
                "            s.limit_after <> n.limit_amount"
                "            OR s.allocated_after <> n.allocated_out"
                "            OR s.consumed_after <> n.consumed"
                "            OR s.reserved_after <> n.reserved)))"
                ") AS mismatches",
                params, "report.mismatches");
            if (!mismatches) return unexpected(mismatches.error());
            if (PQntuples(mismatches->get()) != 1) {
                return unexpected(storage_corruption("period report mismatches"));
            }
            reconciled =
                reconciled && i64_at(mismatches->get(), 0, 0) == 0;
            report.reconciled = reconciled;
            return report;
        });
    }

    Result<BudgetRolePage> list_roles(const ListBudgetRolesRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetRolePage> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            std::string statement = "SELECT ";
            statement += kRoleColumns;
            statement += " FROM oly_cell.budget_roles WHERE tenant_id = $1";
            Params params;
            params.add_id(request.tenant);
            int index = 2;
            if (request.after_role_name.has_value()) {
                const int name_index = index++;
                const int revision_index = index++;
                params.add(*request.after_role_name);
                params.add_u64(request.after_revision.value_or(0));
                statement += " AND (role_name > $" + std::to_string(name_index) +
                             " OR (role_name = $" + std::to_string(name_index) +
                             " AND revision > $" + std::to_string(revision_index) + "))";
            }
            statement += " ORDER BY role_name, revision LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "role.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            BudgetRolePage page;
            page.roles.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto parsed = role_row(rows->get(), row);
                if (!parsed) return unexpected(parsed.error());
                page.roles.push_back(std::move(*parsed));
            }
            page.truncated = available > take;
            return page;
        });
    }

    Result<BudgetGrantPage> list_grants(const ListBudgetGrantsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetGrantPage> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            std::string statement = "SELECT ";
            statement += kGrantColumns;
            statement += ", (r.permissions | g.extra_permissions)::bigint FROM ";
            statement += kGrantFrom;
            statement += " WHERE g.tenant_id = $1";
            Params params;
            params.add_id(request.tenant);
            int index = 2;
            if (request.principal.has_value()) {
                params.add_id(*request.principal);
                statement += " AND g.principal_id = $" + std::to_string(index++);
            }
            if (request.after_grant.has_value()) {
                params.add_id(*request.after_grant);
                statement += " AND g.grant_id > $" + std::to_string(index++);
            }
            statement += " ORDER BY g.grant_id LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "grant.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            BudgetGrantPage page;
            page.grants.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto parsed = grant_row(rows->get(), row);
                if (!parsed) return unexpected(parsed.error());
                page.grants.push_back(std::move(*parsed));
            }
            page.truncated = available > take;
            return page;
        });
    }

    Result<BudgetOwnerPage> list_owners(const ListBudgetOwnersRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<BudgetOwnerPage> {
            auto allowed = require_read(sql, request.tenant, request.actor, now);
            if (!allowed) return unexpected(allowed.error());
            std::string statement = "SELECT ";
            statement += kOwnerColumns;
            statement += " FROM oly_cell.budget_owners WHERE tenant_id = $1";
            Params params;
            params.add_id(request.tenant);
            int index = 2;
            if (request.after_principal.has_value()) {
                params.add_id(*request.after_principal);
                statement += " AND principal_id > $" + std::to_string(index++);
            }
            statement += " ORDER BY principal_id LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "owner.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            BudgetOwnerPage page;
            page.owners.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto parsed = owner_row(rows->get(), row);
                if (!parsed) return unexpected(parsed.error());
                page.owners.push_back(std::move(*parsed));
            }
            page.truncated = available > take;
            return page;
        });
    }

    Result<BudgetEffectivePermissions> effective_permissions(
        const BudgetEffectivePermissionsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<BudgetEffectivePermissions> {
                if (request.actor != request.principal) {
                    auto allowed =
                        require_read(sql, request.tenant, request.actor, now);
                    if (!allowed) return unexpected(allowed.error());
                }
                const std::int64_t at_ms = request.at_ms.value_or(now);
                auto authority =
                    load_authority(sql, request.tenant, request.principal, at_ms);
                if (!authority) return unexpected(authority.error());
                auto grants =
                    load_active_grants(sql, request.tenant, request.principal, at_ms);
                if (!grants) return unexpected(grants.error());
                BudgetEffectivePermissions view;
                view.tenant = request.tenant;
                view.principal = request.principal;
                view.owner = authority->owner;
                view.permissions = authority->permissions;
                view.grants = std::move(*grants);
                return view;
            });
    }
};

// ── Public surface ──────────────────────────────────────────────────────────

PostgresBudgetStore::PostgresBudgetStore(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

PostgresBudgetStore::~PostgresBudgetStore() {
    if (impl_) impl_->close_all();
}

Result<std::unique_ptr<PostgresBudgetStore>> PostgresBudgetStore::open(
    PostgresBudgetStoreOptions options) {
    if (!valid_options(options)) {
        return unexpected(err("budget.invalid_options",
                              "invalid PostgreSQL budget store options"));
    }
    auto impl = std::make_unique<Impl>(std::move(options));
    impl->connections.resize(static_cast<std::size_t>(impl->options.pool_size), nullptr);
    impl->busy.assign(impl->connections.size(), false);
    PGconn* first = impl->open_connection();
    if (!first) {
        return unexpected(err("budget.unavailable",
                              "cannot open a PostgreSQL budget connection"));
    }
    impl->connections[0] = first;
    auto migration = execute_simple(
        first, "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 30");
    const bool migrated =
        migration && PQntuples(migration->get()) == 1 &&
        text_at(migration->get(), 0, 0) == "0030_budget_reservation_expiry";
    if (!migrated) {
        impl->close_all();
        return unexpected(err("budget.schema_upgrade_required",
                              "migration 0030_budget_reservation_expiry is required"));
    }
    auto tables = execute_simple(
        first,
        "SELECT count(*) FROM (VALUES "
        "('oly_cell.budget_periods'), ('oly_cell.budget_nodes'), "
        "('oly_cell.budget_entries'), ('oly_cell.budget_reservations'), "
        "('oly_cell.budget_commands'), ('oly_cell.budget_owners'), "
        "('oly_cell.budget_roles'), ('oly_cell.budget_role_grants')) "
        "AS expected(name) WHERE to_regclass(expected.name) IS NOT NULL");
    const bool complete = tables && PQntuples(tables->get()) == 1 &&
                          i64_at(tables->get(), 0, 0) == 8;
    if (!complete) {
        impl->close_all();
        return unexpected(err("budget.schema_upgrade_required",
                              "the budget tables from migration 0020 are incomplete"));
    }
    // 0022_budget_transfer widens the entry-kind constraint; the table check above
    // already proved 0020 is applied, so the exact migration row is the transfer gate.
    return std::unique_ptr<PostgresBudgetStore>(
        new PostgresBudgetStore(std::move(impl)));
}

Result<budget::BudgetPeriodOpenResult> PostgresBudgetStore::open_period(
    const budget::OpenBudgetPeriodRequest& request) {
    auto valid = budget::validate_open_budget_period_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->open_period(request);
}

Result<budget::BudgetPeriodStateResult> PostgresBudgetStore::begin_close_period(
    const budget::BeginCloseBudgetPeriodRequest& request) {
    auto valid = budget::validate_begin_close_budget_period_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->begin_close_period(request);
}

Result<budget::BudgetPeriodStateResult> PostgresBudgetStore::close_period(
    const budget::CloseBudgetPeriodRequest& request) {
    auto valid = budget::validate_close_budget_period_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->close_period(request);
}

Result<budget::BudgetGrantResult> PostgresBudgetStore::grant_budget(
    const budget::GrantBudgetRequest& request) {
    auto valid = budget::validate_grant_budget_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->grant_budget(request);
}

Result<budget::BudgetGrantResult> PostgresBudgetStore::downgrade_budget(
    const budget::DowngradeBudgetRequest& request) {
    auto valid = budget::validate_downgrade_budget_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->downgrade_budget(request);
}

Result<budget::BudgetAllocationResult> PostgresBudgetStore::allocate(
    const budget::AllocateBudgetRequest& request) {
    auto valid = budget::validate_allocate_budget_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->allocate(request);
}

Result<budget::BudgetAllocationResult> PostgresBudgetStore::reclaim(
    const budget::ReclaimBudgetRequest& request) {
    auto valid = budget::validate_reclaim_budget_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->reclaim(request);
}

Result<budget::BudgetTransferResult> PostgresBudgetStore::transfer(
    const budget::TransferBudgetRequest& request) {
    auto valid = budget::validate_transfer_budget_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->transfer(request);
}

Result<budget::BudgetReservationResult> PostgresBudgetStore::reserve(
    const budget::ReserveBudgetRequest& request) {
    auto valid = budget::validate_reserve_budget_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->reserve(request);
}

Result<budget::BudgetReservationResult> PostgresBudgetStore::settle(
    const budget::SettleBudgetRequest& request) {
    auto valid = budget::validate_settle_budget_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->settle(request);
}

Result<budget::BudgetReservationResult> PostgresBudgetStore::release(
    const budget::ReleaseBudgetRequest& request) {
    auto valid = budget::validate_release_budget_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->release(request);
}

Result<budget::BudgetReservationResult> PostgresBudgetStore::expire(
    const budget::ExpireBudgetReservationRequest& request) {
    auto valid = budget::validate_expire_budget_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->expire(request);
}

Result<budget::BudgetRoleResult> PostgresBudgetStore::publish_role(
    const budget::PublishBudgetRoleRequest& request) {
    auto valid = budget::validate_publish_budget_role_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->publish_role(request);
}

Result<budget::BudgetGrantIssueResult> PostgresBudgetStore::issue_grant(
    const budget::IssueBudgetGrantRequest& request) {
    auto valid = budget::validate_issue_budget_grant_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->issue_grant(request);
}

Result<budget::BudgetGrantRevokeResult> PostgresBudgetStore::revoke_grant(
    const budget::RevokeBudgetGrantRequest& request) {
    auto valid = budget::validate_revoke_budget_grant_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->revoke_grant(request);
}

Result<budget::BudgetOwnerResult> PostgresBudgetStore::add_owner(
    const budget::AddBudgetOwnerRequest& request) {
    auto valid = validate_add_owner_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->add_owner(request);
}

Result<budget::BudgetOwnerResult> PostgresBudgetStore::remove_owner(
    const budget::RemoveBudgetOwnerRequest& request) {
    auto valid = validate_remove_owner_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->remove_owner(request);
}

Result<budget::BudgetPeriodView> PostgresBudgetStore::get_period(
    const budget::GetBudgetPeriodRequest& request) {
    auto valid = validate_read_scope(request.tenant, request.unit, request.period_no,
                                     request.actor);
    if (!valid) return unexpected(valid.error());
    return impl_->get_period(request);
}

Result<budget::BudgetPeriodPage> PostgresBudgetStore::list_periods(
    const budget::ListBudgetPeriodsRequest& request) {
    auto valid = budget::validate_list_budget_periods_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_periods(request);
}

Result<budget::BudgetNodeView> PostgresBudgetStore::get_node(
    const budget::GetBudgetNodeRequest& request) {
    auto valid = validate_get_node_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->get_node(request);
}

Result<budget::BudgetNodePage> PostgresBudgetStore::list_nodes(
    const budget::ListBudgetNodesRequest& request) {
    auto valid = budget::validate_list_budget_nodes_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_nodes(request);
}

Result<budget::BudgetEntryPage> PostgresBudgetStore::list_entries(
    const budget::ListBudgetEntriesRequest& request) {
    auto valid = budget::validate_list_budget_entries_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_entries(request);
}

Result<budget::BudgetReservationPage> PostgresBudgetStore::list_reservations(
    const budget::ListBudgetReservationsRequest& request) {
    auto valid = budget::validate_list_budget_reservations_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_reservations(request);
}

Result<budget::BudgetReservationPage> PostgresBudgetStore::list_due_reservations(
    const budget::ListDueBudgetReservationsRequest& request) {
    auto valid = budget::validate_list_due_budget_reservations_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_due_reservations(request);
}

Result<budget::BudgetUsageView> PostgresBudgetStore::usage(
    const budget::BudgetUsageRequest& request) {
    auto valid = validate_usage_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->usage(request);
}

Result<budget::BudgetPeriodReport> PostgresBudgetStore::period_report(
    const budget::BudgetPeriodReportRequest& request) {
    auto valid = budget::validate_budget_period_report_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->period_report(request);
}

Result<budget::BudgetRolePage> PostgresBudgetStore::list_roles(
    const budget::ListBudgetRolesRequest& request) {
    auto valid = validate_list_roles_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_roles(request);
}

Result<budget::BudgetGrantPage> PostgresBudgetStore::list_grants(
    const budget::ListBudgetGrantsRequest& request) {
    auto valid = validate_list_grants_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_grants(request);
}

Result<budget::BudgetOwnerPage> PostgresBudgetStore::list_owners(
    const budget::ListBudgetOwnersRequest& request) {
    auto valid = validate_list_owners_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_owners(request);
}

Result<budget::BudgetEffectivePermissions> PostgresBudgetStore::effective_permissions(
    const budget::BudgetEffectivePermissionsRequest& request) {
    auto valid = validate_effective_permissions_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->effective_permissions(request);
}

} // namespace oly::budget_pg
