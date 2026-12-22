// OLY · director_pg: PostgreSQL adapter for the persistent director control plane.
//
// Structure: a fixed-size libpq connection pool above one shared Impl; every operation
// leases one slot, opens a short transaction with an absolute per-query deadline,
// re-checks world existence/lifecycle/permission and the session seal under row locks,
// replays a matching receipt without repeating effects, mutates the director head and
// appends immutable injections/recalls/receipts before COMMIT. A COMMIT with no definite
// reply stays unknown and is surfaced as director.commit_unknown.
//
// Row-lock order (fixed, deadlock avoidance):
//   1. worlds             (FOR SHARE on mutations: serializes against lifecycle changes)
//   2. lineage_sessions    (FOR UPDATE on the one target session: serializes director
//                           writes with advance/fork/discard sealing and with each other;
//                           FOR SHARE for the additive turn ledger tick and for the
//                           pending read, whose cursor and lists form one snapshot)
//   3. director_states     (FOR UPDATE: one head per session)
//   4. director_cursors    (FOR UPDATE: one consumption head per session)
//   5. inserts of director_injections / director_recalls / director_commands, of
//      director_turns / director_turn_commands for a tick, or of director_cursors /
//      director_cursor_commands / director_injection_recalls for consumption
#include "oly/director_pg/postgres_director_store.hpp"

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

namespace oly::director_pg {

using namespace oly::director;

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
// `director.<token>` message is surfaced as that code; everything else (including raw
// libpq text) is collapsed to a category so no server detail or DSN reaches callers.
Error sanitized_error(std::string_view operation, PGresult* result) {
    const std::string state = sqlstate_of(result);
    std::string code = "director.storage_error";
    if (state == "40001" || state == "40P01") {
        code = "director.serialization_failure";
    } else if (state == "42501") {
        code = "director.permission_denied";
    } else if (state == "57014" || state == "55P03") {
        code = "director.timeout";
    } else if (state.rfind("08", 0) == 0) {
        code = "director.storage_unavailable";
    } else if (state == "23505" || state == "23503" || state == "23514") {
        code = "director.constraint_violation";
    } else if (state == "22P02" || state == "22001" || state == "22003") {
        code = "director.invalid_input";
    } else if (state == "P0001") {
        code = "director.policy_rejected";
    }
    bool policy_code = false;
    if (result) {
        const char* primary = PQresultErrorField(result, PG_DIAG_MESSAGE_PRIMARY);
        if (primary) {
            const std::string_view text{primary};
            if (text.size() > 9 && text.size() <= 96 && text.rfind("director.", 0) == 0) {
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
    std::string message = policy_code ? "director policy rejected the operation"
                                      : "director PostgreSQL operation failed";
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
    template <typename Id>
    void add_id(const Id& id) {
        add(hex_of(id.bytes()));
    }
    void add_request_digest(const cell::RequestDigest& digest) {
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
            return unexpected(err("director.timeout", "director query budget exhausted"));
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
        return unexpected(err("director.storage_unavailable", "rollback lost connection"));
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
        return unexpected(err("director.commit_unknown",
                              "director COMMIT reply was not observed"));
    }
    const auto status = PQresultStatus(raw);
    if (status == PGRES_COMMAND_OK) return {};
    if (status == PGRES_FATAL_ERROR && sqlstate_of(raw).rfind("08", 0) == 0) {
        return unexpected(err("director.commit_unknown",
                              "director COMMIT connection outcome unknown"));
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

template <typename Id>
IdBytes id_bytes_of(const Id& id) {
    IdBytes out{};
    std::copy(id.bytes().begin(), id.bytes().end(), out.begin());
    return out;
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
    return err("director.storage_error",
               "stored director row is inconsistent: " + std::string{what});
}

Error replay_unavailable() {
    return err("director.replay_unavailable",
               "the receipted director result is no longer readable");
}

bool valid_options(const PostgresDirectorStoreOptions& options) {
    return !options.connection_string.empty() && options.connect_timeout_seconds >= 1 &&
           options.statement_timeout_ms >= 0 && options.lock_timeout_ms >= 0 &&
           options.client_query_timeout_ms > 0 && options.pool_size >= 1 &&
           options.pool_size <= 16 && options.pool_acquire_timeout_ms > 0;
}

// ── Row mapping and request-shape helpers ────────────────────────────────────

constexpr const char* kStateColumns =
    "mode, rate_q16, steps_issued, injections_total, recalls_total, revision, "
    "created_at_ms, updated_at_ms";

// Director turn columns in schema 0026 order (tenant/world/session are supplied by the
// scope parameter, not selected). Kept in one place so the load, get and list faces and
// the replay loader all agree on the projection.
constexpr const char* kTurnColumns =
    "turn_seq, turn_id, mode, rate_q16, ticks, turns, accumulator, "
    "injection_watermark, recall_watermark, actor_id, command_id, "
    "request_digest, created_at_ms";

Result<DirectorState> parse_state_row(PGresult* rows, int row, const DirectorScope& scope,
                                      SessionId session) {
    const auto mode = director_mode_from_name(text_at(rows, row, 0));
    if (!mode) return unexpected(storage_corruption("unknown director mode"));
    const auto rate = i64_at(rows, row, 1);
    if (rate < 0 || rate > static_cast<std::int64_t>(director_max_rate_q16)) {
        return unexpected(storage_corruption("director rate out of range"));
    }
    const auto created = optional_i64_at(rows, row, 6);
    const auto updated = optional_i64_at(rows, row, 7);
    DirectorState state;
    state.scope = scope;
    state.session = session;
    state.mode = *mode;
    state.rate_q16 = static_cast<std::uint32_t>(rate);
    state.steps_issued = u64_at(rows, row, 2);
    state.injections_total = u64_at(rows, row, 3);
    state.recalls_total = u64_at(rows, row, 4);
    state.revision = u64_at(rows, row, 5);
    state.created_at_ms = created;
    state.updated_at_ms = updated;
    state.initialized = true;
    if (auto valid = validate_director_state(state); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return state;
}

Result<std::optional<DirectorState>> load_state(Sql& sql, const DirectorScope& scope,
                                                SessionId session, bool for_update) {
    std::string statement = std::string{"SELECT "} + kStateColumns +
                            " FROM oly_cell.director_states WHERE tenant_id = $1 "
                            "AND world_id = $2 AND session_id = $3";
    if (for_update) statement += " FOR UPDATE";
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    auto rows = sql.run(statement, params, "director.state.load");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<DirectorState>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate director state row"));
    }
    auto state = parse_state_row(rows->get(), 0, scope, session);
    if (!state) return unexpected(state.error());
    return std::optional<DirectorState>{std::move(*state)};
}

struct SessionLock {
    std::uint64_t committed_seq{};
    bool sealed{};
};

// Mutations take FOR UPDATE on the session to serialize with each other and with
// sealing. The additive turn ledger tick only needs FOR SHARE: it appends immutable
// rows and never advances the timeline head, so it must not block other ticks.
Result<SessionLock> lock_session(Sql& sql, const DirectorScope& scope, SessionId session,
                                 bool for_update = true) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    std::string statement =
        "SELECT committed_seq, sealed_at_ms FROM oly_cell.lineage_sessions "
        "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3";
    statement += for_update ? " FOR UPDATE" : " FOR SHARE";
    auto rows = sql.run(statement, params, "director.session.lock");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) {
        return unexpected(err("director.session_not_found",
                              "director session does not exist"));
    }
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate timeline session row"));
    }
    SessionLock lock;
    lock.committed_seq = u64_at(rows->get(), 0, 0);
    lock.sealed = !null_at(rows->get(), 0, 1);
    return lock;
}

Result<void> require_session_exists(Sql& sql, const DirectorScope& scope,
                                    SessionId session) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    auto rows = sql.run(
        "SELECT 1 FROM oly_cell.lineage_sessions WHERE tenant_id = $1 "
        "AND world_id = $2 AND session_id = $3", params, "director.session.exists");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) {
        return unexpected(err("director.session_not_found",
                              "director session does not exist"));
    }
    return {};
}

// World existence/lifecycle. Mutations lock the world row FOR SHARE so a concurrent
// lifecycle change cannot commit underneath a director write; reads accept any
// lifecycle (frozen/archived worlds stay auditable).
Result<void> require_world(Sql& sql, const DirectorScope& scope, bool mutation) {
    std::string statement =
        "SELECT lifecycle::text FROM oly_cell.worlds WHERE tenant_id = $1 AND world_id = $2";
    if (mutation) statement += " FOR SHARE";
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    auto rows = sql.run(statement, params, "director.world.load");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) {
        return unexpected(err("director.world_not_found", "director world does not exist"));
    }
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate world row"));
    }
    if (mutation && text_at(rows->get(), 0, 0) != "active") {
        return unexpected(err("director.lifecycle_denied",
                              "director writes require an active world"));
    }
    return {};
}

// Owner rows hold every world permission implicitly; non-owners derive the mask from
// active, unexpired grants joined to their exact pinned role revision. The check runs
// against database wall time inside the same transaction as the write.
Result<void> require_permission(Sql& sql, const DirectorScope& scope, PrincipalId actor,
                                world::PermissionMask required, std::int64_t now) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(actor);
    params.add_i64(static_cast<std::int64_t>(required));
    params.add_i64(now);
    auto rows = sql.run(
        "SELECT ("
        " EXISTS (SELECT 1 FROM oly_cell.world_owners WHERE tenant_id = $1 "
        "  AND world_id = $2 AND principal_id = $3)"
        " OR EXISTS ("
        "  SELECT 1 FROM oly_cell.world_grants g"
        "  JOIN oly_cell.world_roles r ON r.tenant_id = g.tenant_id"
        "   AND r.world_id = g.world_id AND r.role_name = g.role_name"
        "   AND r.revision = g.role_revision"
        "  WHERE g.tenant_id = $1 AND g.world_id = $2 AND g.principal_id = $3"
        "   AND g.revoked_at_ms IS NULL"
        "   AND (g.expires_at_ms IS NULL OR g.expires_at_ms > $5)"
        "   AND (((r.permissions | g.extra_permissions) & $4::bigint) = $4::bigint)"
        " )"
        ")",
        params, "director.permission");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("director permission probe row"));
    }
    if (!bool_at(rows->get(), 0, 0)) {
        return unexpected(err("director.permission_denied",
                              "actor lacks the required world permission"));
    }
    return {};
}

// ── Receipts ─────────────────────────────────────────────────────────────────

struct StoredReceipt {
    std::string action;
    cell::RequestDigest digest;
    std::string result_kind;
    std::optional<IdBytes> result_id;
};

Result<std::optional<StoredReceipt>> lookup_receipt(
    Sql& sql, const DirectorScope& scope, SessionId session, PrincipalId actor,
    const CommandId& command, std::string_view expected_action,
    const cell::RequestDigest& expected) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(command);
    auto rows = sql.run(
        "SELECT world_id, session_id, actor_id, action, request_digest, result_kind, "
        "result_id FROM oly_cell.director_commands WHERE tenant_id = $1 "
        "AND command_id = $2", params, "director.receipt.lookup");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<StoredReceipt>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate director command receipt"));
    }
    const auto world = id_at<world::WorldId>(rows->get(), 0, 0);
    const auto stored_session = id_at<SessionId>(rows->get(), 0, 1);
    const auto stored_actor = id_at<PrincipalId>(rows->get(), 0, 2);
    const auto digest = digest_at(rows->get(), 0, 4);
    if (!world || !stored_session || !stored_actor || !digest) {
        return unexpected(storage_corruption("director receipt identifiers"));
    }
    StoredReceipt receipt;
    receipt.action = text_at(rows->get(), 0, 3);
    receipt.digest = *digest;
    receipt.result_kind = text_at(rows->get(), 0, 5);
    receipt.result_id = id_bytes_at(rows->get(), 0, 6);
    if (receipt.action != expected_action || !(receipt.digest == expected) ||
        *world != scope.world || *stored_session != session || *stored_actor != actor) {
        return unexpected(err("director.identity_conflict",
                              "same command id with a different action, request or digest"));
    }
    if (receipt.result_kind != "state" &&
        (receipt.result_kind != "injection" && receipt.result_kind != "recall")) {
        return unexpected(storage_corruption("unknown receipt result kind"));
    }
    return std::optional<StoredReceipt>{std::move(receipt)};
}

Result<void> write_receipt(Sql& sql, const DirectorScope& scope, SessionId session,
                           PrincipalId actor, const CommandId& command,
                           std::string_view action, const cell::RequestDigest& digest,
                           std::string_view result_kind,
                           const std::optional<IdBytes>& result_id,
                           std::int64_t created_at_ms) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(command);
    params.add_id(scope.world);
    params.add_id(session);
    params.add_id(actor);
    params.add(std::string{action});
    params.add_request_digest(digest);
    params.add(std::string{result_kind});
    if (result_id) params.add_raw16(*result_id);
    else params.add_null();
    params.add_i64(created_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_commands "
        "(tenant_id, command_id, world_id, session_id, actor_id, action, "
        " request_digest, result_kind, result_id, created_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10)",
        params, "director.receipt.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

// ── Immutable rows: parse / load / insert ─────────────────────────────────────

// Injection columns in schema 0023 order (tenant/world/session are supplied by the
// scope parameter, not selected). Shared by the replay loader, the list face and the
// pending read so every projection agrees on the column order.
constexpr const char* kInjectionColumns =
    "injection_seq, injection_id, kind, body, actor_id, command_id, "
    "request_digest, created_at_ms";

Result<DirectorInjection> parse_injection_row(PGresult* rows, int row,
                                              const DirectorScope& scope,
                                              SessionId session) {
    const auto id = id_at<DirectorInjectionId>(rows, row, 1);
    const auto kind = director_injection_kind_from_name(text_at(rows, row, 2));
    const auto actor = id_at<PrincipalId>(rows, row, 4);
    const auto command = id_at<CommandId>(rows, row, 5);
    const auto digest = digest_at(rows, row, 6);
    if (!id || !kind || !actor || !command || !digest) {
        return unexpected(storage_corruption("director injection identifiers"));
    }
    DirectorInjection injection;
    injection.injection_id = *id;
    injection.scope = scope;
    injection.session = session;
    injection.seq = u64_at(rows, row, 0);
    injection.kind = *kind;
    injection.text = text_at(rows, row, 3);
    injection.actor = *actor;
    injection.command = *command;
    injection.digest = *digest;
    injection.created_at_ms = i64_at(rows, row, 7);
    if (auto valid = validate_director_injection(injection); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return injection;
}

Result<DirectorInjection> load_injection_by_id(Sql& sql, const DirectorScope& scope,
                                               SessionId session,
                                               const IdBytes& injection_id) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    params.add_raw16(injection_id);
    auto rows = sql.run(
        std::string{"SELECT "} + kInjectionColumns +
            " FROM oly_cell.director_injections "
            "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3 "
            "AND injection_id = $4",
        params, "director.injection.load");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return unexpected(replay_unavailable());
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate director injection"));
    }
    return parse_injection_row(rows->get(), 0, scope, session);
}

Result<DirectorRecall> load_recall_by_id(Sql& sql, const DirectorScope& scope,
                                         SessionId session, const IdBytes& recall_id) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    params.add_raw16(recall_id);
    auto rows = sql.run(
        "SELECT target_seq, recall_id, reason, actor_id, command_id, request_digest, "
        "created_at_ms FROM oly_cell.director_recalls WHERE tenant_id = $1 "
        "AND world_id = $2 AND session_id = $3 AND recall_id = $4",
        params, "director.recall.load");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return unexpected(replay_unavailable());
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate director recall"));
    }
    const auto id = id_at<DirectorRecallId>(rows->get(), 0, 1);
    const auto actor = id_at<PrincipalId>(rows->get(), 0, 3);
    const auto command = id_at<CommandId>(rows->get(), 0, 4);
    const auto digest = digest_at(rows->get(), 0, 5);
    if (!id || !actor || !command || !digest) {
        return unexpected(storage_corruption("director recall identifiers"));
    }
    DirectorRecall recall;
    recall.recall_id = *id;
    recall.scope = scope;
    recall.session = session;
    recall.target_seq = u64_at(rows->get(), 0, 0);
    recall.reason = text_at(rows->get(), 0, 2);
    recall.actor = *actor;
    recall.command = *command;
    recall.digest = *digest;
    recall.created_at_ms = i64_at(rows->get(), 0, 6);
    if (auto valid = validate_director_recall(recall); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return recall;
}

Result<void> insert_injection(Sql& sql, const DirectorInjection& injection) {
    Params params;
    params.add_id(injection.scope.tenant);
    params.add_id(injection.scope.world);
    params.add_id(injection.session);
    params.add_u64(injection.seq);
    params.add_id(injection.injection_id);
    params.add(std::string{director_injection_kind_name(injection.kind)});
    params.add(injection.text);
    params.add_id(injection.actor);
    params.add_id(injection.command);
    params.add_request_digest(injection.digest);
    params.add_i64(injection.created_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_injections "
        "(tenant_id, world_id, session_id, injection_seq, injection_id, kind, body, "
        " actor_id, command_id, request_digest, created_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11)",
        params, "director.injection.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

constexpr const char* kMemoryTranslationColumns =
    "tenant_id, world_id, session_id, injection_seq, translation_id, injection_id, "
    "memory_id, owner_id, kind, command_id, request_digest, memory_command_id, status, "
    "candidate_revision, error_code, created_at_ms, updated_at_ms, applied_at_ms";
// Same projection qualified for the tenant-wide prepare join (t + immutable injection).
constexpr const char* kMemoryTranslationColumnsT =
    "t.tenant_id, t.world_id, t.session_id, t.injection_seq, t.translation_id, "
    "t.injection_id, t.memory_id, t.owner_id, t.kind, t.command_id, t.request_digest, "
    "t.memory_command_id, t.status, t.candidate_revision, t.error_code, "
    "t.created_at_ms, t.updated_at_ms, t.applied_at_ms";

Result<DirectorMemoryTranslation> parse_memory_translation_row(PGresult* rows, int row) {
    const auto tenant = id_at<cell::TenantId>(rows, row, 0);
    const auto world = id_at<world::WorldId>(rows, row, 1);
    const auto session = id_at<SessionId>(rows, row, 2);
    const auto translation_id = id_at<DirectorMemoryTranslationId>(rows, row, 4);
    const auto injection_id = id_at<DirectorInjectionId>(rows, row, 5);
    const auto memory = id_at<MemoryId>(rows, row, 6);
    const auto owner = id_at<PrincipalId>(rows, row, 7);
    const auto kind = director_injection_kind_from_name(text_at(rows, row, 8));
    const auto command = id_at<CommandId>(rows, row, 9);
    const auto digest = digest_at(rows, row, 10);
    const auto memory_command = id_at<CommandId>(rows, row, 11);
    const auto status =
        director_memory_translation_status_from_name(text_at(rows, row, 12));
    if (!tenant || !world || !session || !translation_id || !injection_id || !memory ||
        !owner || !kind || !command || !digest || !memory_command || !status) {
        return unexpected(
            storage_corruption("director memory translation identifiers"));
    }
    DirectorMemoryTranslation translation;
    translation.scope = DirectorScope{*tenant, *world};
    translation.session = *session;
    translation.injection_seq = u64_at(rows, row, 3);
    translation.translation_id = *translation_id;
    translation.injection_id = *injection_id;
    translation.memory = *memory;
    translation.owner = *owner;
    translation.kind = *kind;
    translation.command = *command;
    translation.digest = *digest;
    translation.memory_command = *memory_command;
    translation.status = *status;
    if (!null_at(rows, row, 13)) {
        const auto revision = i64_at(rows, row, 13);
        if (revision <= 0) {
            return unexpected(storage_corruption("memory translation revision"));
        }
        translation.candidate_revision = static_cast<std::uint64_t>(revision);
    }
    translation.error_code =
        null_at(rows, row, 14) ? std::string{} : text_at(rows, row, 14);
    translation.created_at_ms = i64_at(rows, row, 15);
    translation.updated_at_ms = i64_at(rows, row, 16);
    translation.applied_at_ms = optional_i64_at(rows, row, 17);
    if (auto valid = validate_director_memory_translation(translation); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return translation;
}

Result<void> insert_memory_translation(Sql& sql,
                                       const DirectorMemoryTranslation& translation) {
    Params params;
    params.add_id(translation.scope.tenant);
    params.add_id(translation.scope.world);
    params.add_id(translation.session);
    params.add_u64(translation.injection_seq);
    params.add_id(translation.translation_id);
    params.add_id(translation.injection_id);
    params.add_id(translation.memory);
    params.add_id(translation.owner);
    params.add(std::string{director_injection_kind_name(translation.kind)});
    params.add_id(translation.command);
    params.add_request_digest(translation.digest);
    params.add_id(translation.memory_command);
    params.add(std::string{
        director_memory_translation_status_name(translation.status)});
    params.add_i64(translation.created_at_ms);
    params.add_i64(translation.updated_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_memory_translations "
        "(tenant_id, world_id, session_id, injection_seq, translation_id, injection_id, "
        " memory_id, owner_id, kind, command_id, request_digest, memory_command_id, "
        " status, candidate_revision, error_code, created_at_ms, updated_at_ms, "
        " applied_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,NULL,NULL,$14,$15,NULL)",
        params, "director.memory_translation.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

// ── World-level batch control rows (F5+++++) ───────────────────────────────

constexpr const char* kBatchColumns =
    "tenant_id, batch_id, world_id, actor_id, action, mode, step_count, command_id, "
    "request_digest, session_count, created_at_ms";
constexpr const char* kBatchItemColumns =
    "batch_id, ordinal, world_id, session_id, command_id, mode, rate_q16, "
    "steps_issued, injections_total, recalls_total, revision, created_at_ms, "
    "updated_at_ms";

Result<DirectorBatch> parse_batch_row(PGresult* rows, int row) {
    const auto tenant = id_at<cell::TenantId>(rows, row, 0);
    const auto batch_id = id_at<DirectorBatchId>(rows, row, 1);
    const auto world = id_at<world::WorldId>(rows, row, 2);
    const auto actor = id_at<PrincipalId>(rows, row, 3);
    const auto action = director_batch_action_from_name(text_at(rows, row, 4));
    const auto command = id_at<CommandId>(rows, row, 7);
    const auto digest = digest_at(rows, row, 8);
    if (!tenant || !batch_id || !world || !actor || !action || !command || !digest) {
        return unexpected(storage_corruption("director batch identifiers"));
    }
    const auto session_count = i64_at(rows, row, 9);
    if (session_count <= 0 ||
        session_count > static_cast<std::int64_t>(max_director_batch_sessions)) {
        return unexpected(storage_corruption("director batch session count out of range"));
    }
    DirectorBatch batch;
    batch.batch_id = *batch_id;
    batch.scope = DirectorScope{*tenant, *world};
    batch.action = *action;
    batch.actor = *actor;
    batch.command = *command;
    batch.digest = *digest;
    batch.session_count = static_cast<std::uint32_t>(session_count);
    batch.created_at_ms = i64_at(rows, row, 10);
    if (!null_at(rows, row, 5)) {
        const auto mode = director_mode_from_name(text_at(rows, row, 5));
        if (!mode) return unexpected(storage_corruption("director batch mode"));
        batch.mode = *mode;
    }
    if (!null_at(rows, row, 6)) {
        const auto step = i64_at(rows, row, 6);
        if (step <= 0 ||
            step > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
            return unexpected(storage_corruption("director batch step count out of range"));
        }
        batch.step_count = static_cast<std::uint32_t>(step);
    }
    if (auto valid = validate_director_batch(batch); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return batch;
}

Result<DirectorBatchItem> parse_batch_item_row(PGresult* rows, int row,
                                               const DirectorBatch& batch) {
    const auto stored_batch = id_at<DirectorBatchId>(rows, row, 0);
    const auto world = id_at<world::WorldId>(rows, row, 2);
    const auto session = id_at<SessionId>(rows, row, 3);
    const auto command = id_at<CommandId>(rows, row, 4);
    const auto mode = director_mode_from_name(text_at(rows, row, 5));
    if (!stored_batch || !world || !session || !command || !mode) {
        return unexpected(storage_corruption("director batch item identifiers"));
    }
    const auto ordinal = i64_at(rows, row, 1);
    const auto rate = i64_at(rows, row, 6);
    if (ordinal < 0 || ordinal >= batch.session_count || *stored_batch != batch.batch_id ||
        *world != batch.scope.world || rate < 0 ||
        rate > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
        return unexpected(storage_corruption("director batch item shape out of range"));
    }
    DirectorBatchItem item;
    item.batch_id = *stored_batch;
    item.scope = batch.scope;
    item.ordinal = static_cast<std::uint32_t>(ordinal);
    item.session = *session;
    item.command = *command;
    item.state.scope = batch.scope;
    item.state.session = *session;
    item.state.mode = *mode;
    item.state.rate_q16 = static_cast<std::uint32_t>(rate);
    item.state.steps_issued = u64_at(rows, row, 7);
    item.state.injections_total = u64_at(rows, row, 8);
    item.state.recalls_total = u64_at(rows, row, 9);
    item.state.revision = u64_at(rows, row, 10);
    item.state.created_at_ms = i64_at(rows, row, 11);
    item.state.updated_at_ms = i64_at(rows, row, 12);
    item.state.initialized = true;
    if (auto valid = validate_director_batch_item(item); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return item;
}

Result<bool> insert_batch(Sql& sql, const DirectorBatch& batch) {
    Params params;
    params.add_id(batch.scope.tenant);
    params.add_id(batch.batch_id);
    params.add_id(batch.scope.world);
    params.add_id(batch.actor);
    params.add(std::string{director_batch_action_name(batch.action)});
    if (batch.mode) params.add(std::string{director_mode_name(*batch.mode)});
    else params.add_null();
    if (batch.step_count) {
        params.add_i64(static_cast<std::int64_t>(*batch.step_count));
    } else {
        params.add_null();
    }
    params.add_id(batch.command);
    params.add_request_digest(batch.digest);
    params.add_u64(batch.session_count);
    params.add_i64(batch.created_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_batches "
        "(tenant_id, batch_id, world_id, actor_id, action, mode, step_count, "
        " command_id, request_digest, session_count, created_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11) "
        "ON CONFLICT DO NOTHING RETURNING 1",
        params, "director.batch.insert");
    if (!inserted) return unexpected(inserted.error());
    return PQntuples(inserted->get()) == 1;
}

Result<void> insert_batch_item(Sql& sql, const DirectorBatchItem& item) {
    Params params;
    params.add_id(item.scope.tenant);
    params.add_id(item.batch_id);
    params.add_u64(item.ordinal);
    params.add_id(item.scope.world);
    params.add_id(item.session);
    params.add_id(item.command);
    params.add(std::string{director_mode_name(item.state.mode)});
    params.add_i64(static_cast<std::int64_t>(item.state.rate_q16));
    params.add_u64(item.state.steps_issued);
    params.add_u64(item.state.injections_total);
    params.add_u64(item.state.recalls_total);
    params.add_u64(item.state.revision);
    params.add_i64(item.state.created_at_ms.value_or(0));
    params.add_i64(item.state.updated_at_ms.value_or(0));
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_batch_items "
        "(tenant_id, batch_id, ordinal, world_id, session_id, command_id, mode, "
        " rate_q16, steps_issued, injections_total, recalls_total, revision, "
        " created_at_ms, updated_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14)",
        params, "director.batch_item.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

Result<std::optional<DirectorBatch>> load_batch_by_command(Sql& sql, cell::TenantId tenant,
                                                           const CommandId& command) {
    Params params;
    params.add_id(tenant);
    params.add_id(command);
    auto rows = sql.run(std::string{"SELECT "} + kBatchColumns +
                            " FROM oly_cell.director_batches "
                            "WHERE tenant_id = $1 AND command_id = $2",
                        params, "director.batch.load.command");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<DirectorBatch>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate director batch command row"));
    }
    auto batch = parse_batch_row(rows->get(), 0);
    if (!batch) return unexpected(batch.error());
    return std::optional<DirectorBatch>{std::move(*batch)};
}

Result<std::vector<DirectorBatchItem>> load_batch_items(Sql& sql,
                                                        const DirectorBatch& batch) {
    Params params;
    params.add_id(batch.scope.tenant);
    params.add_id(batch.batch_id);
    auto rows = sql.run(std::string{"SELECT "} + kBatchItemColumns +
                            " FROM oly_cell.director_batch_items "
                            "WHERE tenant_id = $1 AND batch_id = $2 ORDER BY ordinal",
                        params, "director.batch_item.list");
    if (!rows) return unexpected(rows.error());
    const int available = PQntuples(rows->get());
    if (available != static_cast<int>(batch.session_count)) {
        return unexpected(storage_corruption("director batch item count mismatch"));
    }
    std::vector<DirectorBatchItem> items;
    items.reserve(static_cast<std::size_t>(available));
    for (int row = 0; row < available; ++row) {
        auto item = parse_batch_item_row(rows->get(), row, batch);
        if (!item) return unexpected(item.error());
        items.push_back(std::move(*item));
    }
    return items;
}

Result<void> insert_recall(Sql& sql, const DirectorRecall& recall) {
    Params params;
    params.add_id(recall.scope.tenant);
    params.add_id(recall.scope.world);
    params.add_id(recall.session);
    params.add_u64(recall.target_seq);
    params.add_id(recall.recall_id);
    params.add(recall.reason);
    params.add_id(recall.actor);
    params.add_id(recall.command);
    params.add_request_digest(recall.digest);
    params.add_i64(recall.created_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_recalls "
        "(tenant_id, world_id, session_id, target_seq, recall_id, reason, actor_id, "
        " command_id, request_digest, created_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10)",
        params, "director.recall.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

Result<void> insert_state(Sql& sql, const DirectorState& state) {
    Params params;
    params.add_id(state.scope.tenant);
    params.add_id(state.scope.world);
    params.add_id(state.session);
    params.add(std::string{director_mode_name(state.mode)});
    params.add_i64(static_cast<std::int64_t>(state.rate_q16));
    params.add_u64(state.steps_issued);
    params.add_u64(state.injections_total);
    params.add_u64(state.recalls_total);
    params.add_u64(state.revision);
    params.add_i64(state.created_at_ms.value_or(0));
    params.add_i64(state.updated_at_ms.value_or(0));
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_states "
        "(tenant_id, world_id, session_id, mode, rate_q16, steps_issued, "
        " injections_total, recalls_total, revision, created_at_ms, updated_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11)",
        params, "director.state.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

Result<void> update_state(Sql& sql, const DirectorState& state) {
    Params params;
    params.add(std::string{director_mode_name(state.mode)});
    params.add_i64(static_cast<std::int64_t>(state.rate_q16));
    params.add_u64(state.steps_issued);
    params.add_u64(state.injections_total);
    params.add_u64(state.recalls_total);
    params.add_u64(state.revision);
    params.add_i64(state.updated_at_ms.value_or(0));
    params.add_id(state.scope.tenant);
    params.add_id(state.scope.world);
    params.add_id(state.session);
    auto updated = sql.run(
        "UPDATE oly_cell.director_states SET mode = $1, rate_q16 = $2, "
        " steps_issued = $3, injections_total = $4, recalls_total = $5, revision = $6, "
        " updated_at_ms = $7 WHERE tenant_id = $8 AND world_id = $9 AND session_id = $10",
        params, "director.state.update");
    if (!updated) return unexpected(updated.error());
    if (std::string_view{PQcmdTuples(updated->get())} != "1") {
        return unexpected(storage_corruption("director state update affected no row"));
    }
    return {};
}

// Stamps a purely computed next state with database wall time and persists it. Clock
// regression is clamped to the previous updated_at so the monotone head guard never
// turns a host clock adjustment into a spurious write failure.
Result<DirectorState> persist_next_state(Sql& sql, const DirectorState& current,
                                         std::optional<DirectorState> existing,
                                         DirectorState next, std::int64_t now) {
    const std::int64_t created =
        current.created_at_ms.has_value() ? *current.created_at_ms : now;
    std::int64_t updated = now;
    if (current.updated_at_ms.has_value() && *current.updated_at_ms > updated) {
        updated = *current.updated_at_ms;
    }
    next.initialized = true;
    next.created_at_ms = created;
    next.updated_at_ms = updated;
    if (auto valid = validate_director_state(next); !valid) {
        return unexpected(valid.error());
    }
    if (existing) {
        if (auto saved = update_state(sql, next); !saved) return unexpected(saved.error());
    } else {
        if (auto saved = insert_state(sql, next); !saved) return unexpected(saved.error());
    }
    return next;
}

// Shared prelude for one mutation: world lock/lifecycle, actor permission and receipt
// check. Returns the stored receipt when this command already committed.
struct MutationPrelude {
    std::optional<StoredReceipt> receipt;
};

Result<MutationPrelude> mutation_prelude(Sql& sql, std::int64_t now,
                                         const DirectorScope& scope, SessionId session,
                                         const cell::CommandIdentity& identity,
                                         const cell::RequestDigest& digest,
                                         std::string_view action) {
    if (auto world_ok = require_world(sql, scope, true); !world_ok) {
        return unexpected(world_ok.error());
    }
    if (auto allowed = require_permission(sql, scope, identity.key.principal,
                                          world::perm_director, now);
        !allowed) {
        return unexpected(allowed.error());
    }
    auto receipt = lookup_receipt(sql, scope, session, identity.key.principal,
                                  identity.key.command, action, digest);
    if (!receipt) return unexpected(receipt.error());
    return MutationPrelude{std::move(*receipt)};
}

Result<DirectorStateResult> replay_state_mutation(Sql& sql, const DirectorScope& scope,
                                                  SessionId session,
                                                  const StoredReceipt& receipt) {
    if (receipt.result_kind != "state" || receipt.result_id.has_value()) {
        return unexpected(storage_corruption("state action receipt shape"));
    }
    auto state = load_state(sql, scope, session, false);
    if (!state) return unexpected(state.error());
    if (!*state) return unexpected(replay_unavailable());
    DirectorStateResult result;
    result.state = std::move(**state);
    result.replayed = true;
    return result;
}

Result<DirectorInjectionResult> replay_injection_mutation(
    Sql& sql, const DirectorScope& scope, SessionId session,
    const StoredReceipt& receipt) {
    if (receipt.result_kind != "injection" || !receipt.result_id.has_value()) {
        return unexpected(storage_corruption("injection action receipt shape"));
    }
    auto injection = load_injection_by_id(sql, scope, session, *receipt.result_id);
    if (!injection) return unexpected(injection.error());
    auto state = load_state(sql, scope, session, false);
    if (!state) return unexpected(state.error());
    if (!*state) return unexpected(replay_unavailable());
    DirectorInjectionResult result;
    result.state = std::move(**state);
    result.injection = std::move(*injection);
    result.replayed = true;
    return result;
}

Result<DirectorRecallResult> replay_recall_mutation(Sql& sql, const DirectorScope& scope,
                                                    SessionId session,
                                                    const StoredReceipt& receipt) {
    if (receipt.result_kind != "recall" || !receipt.result_id.has_value()) {
        return unexpected(storage_corruption("recall action receipt shape"));
    }
    auto recall = load_recall_by_id(sql, scope, session, *receipt.result_id);
    if (!recall) return unexpected(recall.error());
    auto state = load_state(sql, scope, session, false);
    if (!state) return unexpected(state.error());
    if (!*state) return unexpected(replay_unavailable());
    DirectorRecallResult result;
    result.state = std::move(**state);
    result.recall = std::move(*recall);
    result.replayed = true;
    return result;
}

// ── Injection recalls (F5+++): parse / load / insert ──────────────────────────
//
// A recall bound to one injection. Its receipt lives in director_commands (0023) under
// the director.recall_injection action with result_kind 'recall' and the recall id, so
// neither the 0023 nor the 0026 constraints are touched.

constexpr const char* kInjectionRecallColumns =
    "injection_seq, recall_id, reason, actor_id, command_id, request_digest, "
    "created_at_ms";

Result<DirectorInjectionRecall> parse_injection_recall_row(
    PGresult* rows, int row, const DirectorScope& scope, SessionId session) {
    const auto id = id_at<DirectorRecallId>(rows, row, 1);
    const auto actor = id_at<PrincipalId>(rows, row, 3);
    const auto command = id_at<CommandId>(rows, row, 4);
    const auto digest = digest_at(rows, row, 5);
    if (!id || !actor || !command || !digest) {
        return unexpected(storage_corruption("director injection recall identifiers"));
    }
    DirectorInjectionRecall recall;
    recall.recall_id = *id;
    recall.scope = scope;
    recall.session = session;
    recall.injection_seq = u64_at(rows, row, 0);
    recall.reason = text_at(rows, row, 2);
    recall.actor = *actor;
    recall.command = *command;
    recall.digest = *digest;
    recall.created_at_ms = i64_at(rows, row, 6);
    if (auto valid = validate_director_injection_recall(recall); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return recall;
}

// Replay loader: a receipted injection recall must still have its immutable row.
Result<DirectorInjectionRecall> load_injection_recall_by_id(
    Sql& sql, const DirectorScope& scope, SessionId session, const IdBytes& recall_id) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    params.add_raw16(recall_id);
    auto rows = sql.run(
        std::string{"SELECT "} + kInjectionRecallColumns +
            " FROM oly_cell.director_injection_recalls WHERE tenant_id = $1 "
            "AND world_id = $2 AND session_id = $3 AND recall_id = $4",
        params, "director.injection_recall.load");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return unexpected(replay_unavailable());
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate director injection recall"));
    }
    return parse_injection_recall_row(rows->get(), 0, scope, session);
}

Result<void> insert_injection_recall(Sql& sql, const DirectorInjectionRecall& recall) {
    Params params;
    params.add_id(recall.scope.tenant);
    params.add_id(recall.scope.world);
    params.add_id(recall.session);
    params.add_u64(recall.injection_seq);
    params.add_id(recall.recall_id);
    params.add(recall.reason);
    params.add_id(recall.actor);
    params.add_id(recall.command);
    params.add_request_digest(recall.digest);
    params.add_i64(recall.created_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_injection_recalls "
        "(tenant_id, world_id, session_id, injection_seq, recall_id, reason, actor_id, "
        " command_id, request_digest, created_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10)",
        params, "director.injection_recall.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

Result<DirectorInjectionRecallResult> replay_injection_recall_mutation(
    Sql& sql, const DirectorScope& scope, SessionId session,
    const StoredReceipt& receipt) {
    if (receipt.result_kind != "recall" || !receipt.result_id.has_value()) {
        return unexpected(storage_corruption("injection recall action receipt shape"));
    }
    auto recall = load_injection_recall_by_id(sql, scope, session, *receipt.result_id);
    if (!recall) return unexpected(recall.error());
    DirectorInjectionRecallResult result;
    result.recall = std::move(*recall);
    result.replayed = true;
    return result;
}

// Existing session head with canonical uninitialized default when no row exists.
struct LockedCurrent {
    DirectorState current;
    std::optional<DirectorState> existing;
    std::uint64_t committed_seq{};
};

Result<LockedCurrent> lock_session_and_state(Sql& sql, const DirectorScope& scope,
                                             SessionId session) {
    auto locked = lock_session(sql, scope, session);
    if (!locked) return unexpected(locked.error());
    if (locked->sealed) {
        return unexpected(err("director.session_sealed",
                              "sealed timeline sessions reject director writes"));
    }
    auto stored = load_state(sql, scope, session, true);
    if (!stored) return unexpected(stored.error());
    LockedCurrent out;
    out.current = *stored ? **stored : initial_director_state(scope, session);
    out.existing = std::move(*stored);
    out.committed_seq = locked->committed_seq;
    return out;
}

// ── Runtime turn ledger (F5++): parse / load / insert ─────────────────────────

Result<DirectorTurn> parse_turn_row(PGresult* rows, int row, const DirectorScope& scope,
                                    SessionId session) {
    const auto mode = director_mode_from_name(text_at(rows, row, 2));
    if (!mode) return unexpected(storage_corruption("unknown director turn mode"));
    const auto rate = i64_at(rows, row, 3);
    const auto ticks = i64_at(rows, row, 4);
    const auto turns = i64_at(rows, row, 5);
    // Widen before narrowing to u32: validate_director_turn enforces the tighter
    // domain bounds once the row has been materialized.
    if (rate < 0 || rate > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()) ||
        ticks < 0 || ticks > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max()) ||
        turns < 0 || turns > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
        return unexpected(storage_corruption("director turn bounded field out of range"));
    }
    const auto id = id_at<DirectorTurnId>(rows, row, 1);
    const auto actor = id_at<PrincipalId>(rows, row, 9);
    const auto command = id_at<CommandId>(rows, row, 10);
    const auto digest = digest_at(rows, row, 11);
    if (!id || !actor || !command || !digest) {
        return unexpected(storage_corruption("director turn identifiers"));
    }
    DirectorTurn turn;
    turn.turn_id = *id;
    turn.ledger_scope.scope = scope;
    turn.ledger_scope.session = session;
    turn.seq = u64_at(rows, row, 0);
    turn.mode = *mode;
    turn.rate_q16 = static_cast<std::uint32_t>(rate);
    turn.ticks = static_cast<std::uint32_t>(ticks);
    turn.turns = static_cast<std::uint32_t>(turns);
    turn.accumulator = u64_at(rows, row, 6);
    turn.injection_watermark = u64_at(rows, row, 7);
    turn.recall_watermark = u64_at(rows, row, 8);
    turn.actor = *actor;
    turn.command = *command;
    turn.digest = *digest;
    turn.created_at_ms = i64_at(rows, row, 12);
    if (auto valid = validate_director_turn(turn); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return turn;
}

// Replay loader: a receipted tick must still have its immutable turn row.
Result<DirectorTurn> load_turn_by_seq(Sql& sql, const DirectorScope& scope, SessionId session,
                                      std::uint64_t seq) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    params.add_u64(seq);
    auto rows = sql.run(
        std::string{"SELECT "} + kTurnColumns +
            " FROM oly_cell.director_turns WHERE tenant_id = $1 AND world_id = $2 "
            "AND session_id = $3 AND turn_seq = $4",
        params, "director.turn.load");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return unexpected(replay_unavailable());
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate director turn"));
    }
    return parse_turn_row(rows->get(), 0, scope, session);
}

Result<void> insert_turn(Sql& sql, const DirectorTurn& turn) {
    Params params;
    params.add_id(turn.ledger_scope.scope.tenant);
    params.add_id(turn.ledger_scope.scope.world);
    params.add_id(turn.ledger_scope.session);
    params.add_u64(turn.seq);
    params.add_id(turn.turn_id);
    params.add(std::string{director_mode_name(turn.mode)});
    params.add_i64(static_cast<std::int64_t>(turn.rate_q16));
    params.add_i64(static_cast<std::int64_t>(turn.ticks));
    params.add_i64(static_cast<std::int64_t>(turn.turns));
    params.add_u64(turn.accumulator);
    params.add_u64(turn.injection_watermark);
    params.add_u64(turn.recall_watermark);
    params.add_id(turn.actor);
    params.add_id(turn.command);
    params.add_request_digest(turn.digest);
    params.add_i64(turn.created_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_turns "
        "(tenant_id, world_id, session_id, turn_seq, turn_id, mode, rate_q16, ticks, "
        " turns, accumulator, injection_watermark, recall_watermark, actor_id, "
        " command_id, request_digest, created_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16)",
        params, "director.turn.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

// Monotone per-session ordinal. The session FOR SHARE lock keeps the head from being
// sealed underneath the probe; concurrent ticks rely on the PK as the final arbiter.
Result<std::uint64_t> next_turn_seq(Sql& sql, const DirectorScope& scope, SessionId session) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    auto rows = sql.run(
        "SELECT COALESCE(MAX(turn_seq), 0) + 1 FROM oly_cell.director_turns "
        "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3",
        params, "director.turn.next_seq");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("director turn seq probe"));
    }
    const std::int64_t value = i64_at(rows->get(), 0, 0);
    if (value <= 0) return unexpected(storage_corruption("director turn seq overflow"));
    return static_cast<std::uint64_t>(value);
}

// ── Tick receipts (separate table from director_commands / 0023) ──────────────

struct StoredTurnReceipt {
    world::WorldId world;
    SessionId session;
    PrincipalId actor;
    std::string action;
    cell::RequestDigest digest;
    std::uint64_t turn_seq{};
};

Result<std::optional<StoredTurnReceipt>> lookup_turn_receipt(
    Sql& sql, const DirectorScope& scope, SessionId session, PrincipalId actor,
    const CommandId& command, const cell::RequestDigest& expected) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(command);
    auto rows = sql.run(
        "SELECT world_id, session_id, actor_id, action, request_digest, turn_seq "
        "FROM oly_cell.director_turn_commands WHERE tenant_id = $1 AND command_id = $2",
        params, "director.turn_receipt.lookup");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<StoredTurnReceipt>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate director turn command receipt"));
    }
    const auto stored_world = id_at<world::WorldId>(rows->get(), 0, 0);
    const auto stored_session = id_at<SessionId>(rows->get(), 0, 1);
    const auto stored_actor = id_at<PrincipalId>(rows->get(), 0, 2);
    const auto digest = digest_at(rows->get(), 0, 4);
    if (!stored_world || !stored_session || !stored_actor || !digest) {
        return unexpected(storage_corruption("director turn receipt identifiers"));
    }
    StoredTurnReceipt receipt;
    receipt.world = *stored_world;
    receipt.session = *stored_session;
    receipt.actor = *stored_actor;
    receipt.action = text_at(rows->get(), 0, 3);
    receipt.digest = *digest;
    receipt.turn_seq = u64_at(rows->get(), 0, 5);
    if (receipt.action != director_action_tick || !(receipt.digest == expected) ||
        receipt.world != scope.world || receipt.session != session || receipt.actor != actor) {
        return unexpected(err("director.identity_conflict",
                              "same command id with a different tick action, request or digest"));
    }
    return std::optional<StoredTurnReceipt>{std::move(receipt)};
}

Result<void> write_turn_receipt(Sql& sql, const DirectorScope& scope, SessionId session,
                                PrincipalId actor, const CommandId& command,
                                const cell::RequestDigest& digest, const DirectorTurnId& turn_id,
                                std::uint64_t turn_seq, std::int64_t created_at_ms) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(command);
    params.add_id(scope.world);
    params.add_id(session);
    params.add_id(actor);
    params.add(std::string{director_action_tick});
    params.add_request_digest(digest);
    params.add_id(turn_id);
    params.add_u64(turn_seq);
    params.add_i64(created_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_turn_commands "
        "(tenant_id, command_id, world_id, session_id, actor_id, action, "
        " request_digest, turn_id, turn_seq, created_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10)",
        params, "director.turn_receipt.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

// ── Consumption cursor (F5+++): parse / load / persist / receipts ─────────────

constexpr const char* kCursorColumns =
    "turn_seq, injection_seq, revision, created_at_ms, updated_at_ms";

Result<DirectorCursor> parse_cursor_row(PGresult* rows, int row,
                                        const DirectorScope& scope, SessionId session) {
    DirectorCursor cursor;
    cursor.ledger_scope = DirectorTurnScope{scope, session};
    cursor.turn_seq = u64_at(rows, row, 0);
    cursor.injection_seq = u64_at(rows, row, 1);
    cursor.revision = u64_at(rows, row, 2);
    cursor.created_at_ms = i64_at(rows, row, 3);
    cursor.updated_at_ms = i64_at(rows, row, 4);
    cursor.initialized = true;
    if (auto valid = validate_director_cursor(cursor); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return cursor;
}

// A missing row is the canonical uninitialized cursor, never an error. `for_update`
// is taken only by an ack, after the session row has been locked FOR UPDATE.
Result<std::optional<DirectorCursor>> load_cursor(Sql& sql, const DirectorScope& scope,
                                                  SessionId session, bool for_update) {
    std::string statement = std::string{"SELECT "} + kCursorColumns +
                            " FROM oly_cell.director_cursors WHERE tenant_id = $1 "
                            "AND world_id = $2 AND session_id = $3";
    if (for_update) statement += " FOR UPDATE";
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    auto rows = sql.run(statement, params, "director.cursor.load");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<DirectorCursor>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate director cursor row"));
    }
    auto cursor = parse_cursor_row(rows->get(), 0, scope, session);
    if (!cursor) return unexpected(cursor.error());
    return std::optional<DirectorCursor>{std::move(*cursor)};
}

// Highest sequence each append-only ledger holds for the session (0 when empty). An
// ack may not target anything above these: it would consume material that does not
// exist yet. Both writers that append to the ledgers (tick, inject) hold the session
// row, so the probe is stable for the rest of an ack transaction.
struct LedgerWatermarks {
    std::uint64_t turn_seq{};
    std::uint64_t injection_seq{};
};

Result<LedgerWatermarks> ledger_watermarks(Sql& sql, const DirectorScope& scope,
                                           SessionId session) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    auto rows = sql.run(
        "SELECT COALESCE((SELECT MAX(t.turn_seq) FROM oly_cell.director_turns t "
        " WHERE t.tenant_id = $1 AND t.world_id = $2 AND t.session_id = $3), 0), "
        "COALESCE((SELECT MAX(i.injection_seq) FROM oly_cell.director_injections i "
        " WHERE i.tenant_id = $1 AND i.world_id = $2 AND i.session_id = $3), 0)",
        params, "director.consumption.latest");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("director ledger watermark probe"));
    }
    return LedgerWatermarks{u64_at(rows->get(), 0, 0), u64_at(rows->get(), 0, 1)};
}

Result<void> insert_cursor(Sql& sql, const DirectorCursor& cursor) {
    Params params;
    params.add_id(cursor.ledger_scope.scope.tenant);
    params.add_id(cursor.ledger_scope.scope.world);
    params.add_id(cursor.ledger_scope.session);
    params.add_u64(cursor.turn_seq);
    params.add_u64(cursor.injection_seq);
    params.add_u64(cursor.revision);
    params.add_i64(cursor.created_at_ms.value_or(0));
    params.add_i64(cursor.updated_at_ms.value_or(0));
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_cursors "
        "(tenant_id, world_id, session_id, turn_seq, injection_seq, revision, "
        " created_at_ms, updated_at_ms) VALUES ($1,$2,$3,$4,$5,$6,$7,$8)",
        params, "director.cursor.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

Result<void> update_cursor(Sql& sql, const DirectorCursor& cursor) {
    Params params;
    params.add_u64(cursor.turn_seq);
    params.add_u64(cursor.injection_seq);
    params.add_u64(cursor.revision);
    params.add_i64(cursor.updated_at_ms.value_or(0));
    params.add_id(cursor.ledger_scope.scope.tenant);
    params.add_id(cursor.ledger_scope.scope.world);
    params.add_id(cursor.ledger_scope.session);
    auto updated = sql.run(
        "UPDATE oly_cell.director_cursors SET turn_seq = $1, injection_seq = $2, "
        " revision = $3, updated_at_ms = $4 WHERE tenant_id = $5 AND world_id = $6 "
        "AND session_id = $7",
        params, "director.cursor.update");
    if (!updated) return unexpected(updated.error());
    if (std::string_view{PQcmdTuples(updated->get())} != "1") {
        return unexpected(storage_corruption("director cursor update affected no row"));
    }
    return {};
}

// Stamps a purely computed next cursor with database wall time and persists it. Clock
// regression is clamped to the previous updated_at so the monotone guard never turns a
// host clock adjustment into a spurious ack failure.
Result<DirectorCursor> persist_next_cursor(Sql& sql, const DirectorCursor& current,
                                           std::optional<DirectorCursor> existing,
                                           DirectorCursor next, std::int64_t now) {
    const std::int64_t created =
        current.created_at_ms.has_value() ? *current.created_at_ms : now;
    std::int64_t updated = now;
    if (current.updated_at_ms.has_value() && *current.updated_at_ms > updated) {
        updated = *current.updated_at_ms;
    }
    next.initialized = true;
    next.created_at_ms = created;
    next.updated_at_ms = updated;
    if (auto valid = validate_director_cursor(next); !valid) {
        return unexpected(valid.error());
    }
    if (existing) {
        if (auto saved = update_cursor(sql, next); !saved) return unexpected(saved.error());
    } else {
        if (auto saved = insert_cursor(sql, next); !saved) return unexpected(saved.error());
    }
    return next;
}

// Ack receipts live in their own table (not director_commands / director_turn_commands)
// so the historical result_kind constraints are never rewritten. The row is the effect:
// the watermarks and cursor revision this ack left behind.
struct StoredCursorReceipt {
    cell::RequestDigest digest;
    std::uint64_t turn_seq{};
    std::uint64_t injection_seq{};
    std::uint64_t cursor_revision{};
    std::int64_t created_at_ms{};
};

Result<std::optional<StoredCursorReceipt>> lookup_cursor_receipt(
    Sql& sql, const DirectorScope& scope, SessionId session, PrincipalId actor,
    const CommandId& command, const cell::RequestDigest& expected) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(command);
    auto rows = sql.run(
        "SELECT world_id, session_id, actor_id, request_digest, turn_seq, "
        "injection_seq, cursor_revision, created_at_ms "
        "FROM oly_cell.director_cursor_commands WHERE tenant_id = $1 AND command_id = $2",
        params, "director.cursor_receipt.lookup");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<StoredCursorReceipt>{};
    if (PQntuples(rows->get()) != 1) {
        return unexpected(storage_corruption("duplicate director cursor command receipt"));
    }
    const auto stored_world = id_at<world::WorldId>(rows->get(), 0, 0);
    const auto stored_session = id_at<SessionId>(rows->get(), 0, 1);
    const auto stored_actor = id_at<PrincipalId>(rows->get(), 0, 2);
    const auto digest = digest_at(rows->get(), 0, 3);
    if (!stored_world || !stored_session || !stored_actor || !digest) {
        return unexpected(storage_corruption("director cursor receipt identifiers"));
    }
    // The table CHECK pins the action to director.ack, so a row that disagrees on
    // world/session/actor/digest is the same command id reused for a different request.
    if (*stored_world != scope.world || *stored_session != session ||
        *stored_actor != actor || !(*digest == expected)) {
        return unexpected(err("director.identity_conflict",
                              "same command id with a different ack request or digest"));
    }
    StoredCursorReceipt receipt;
    receipt.digest = *digest;
    receipt.turn_seq = u64_at(rows->get(), 0, 4);
    receipt.injection_seq = u64_at(rows->get(), 0, 5);
    receipt.cursor_revision = u64_at(rows->get(), 0, 6);
    receipt.created_at_ms = i64_at(rows->get(), 0, 7);
    return std::optional<StoredCursorReceipt>{std::move(receipt)};
}

Result<void> write_cursor_receipt(Sql& sql, const DirectorScope& scope, SessionId session,
                                  PrincipalId actor, const CommandId& command,
                                  const cell::RequestDigest& digest,
                                  const DirectorCursor& committed,
                                  std::int64_t created_at_ms) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(command);
    params.add_id(scope.world);
    params.add_id(session);
    params.add_id(actor);
    params.add(std::string{director_action_ack});
    params.add_request_digest(digest);
    params.add_u64(committed.turn_seq);
    params.add_u64(committed.injection_seq);
    params.add_u64(committed.revision);
    params.add_i64(created_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.director_cursor_commands "
        "(tenant_id, command_id, world_id, session_id, actor_id, action, "
        " request_digest, turn_seq, injection_seq, cursor_revision, created_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11)",
        params, "director.cursor_receipt.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

// The receipted effect of one ack, shared by the fresh and the replayed path so both
// return byte-identical evidence for the same command.
Result<DirectorCursorAck> ack_effect(const DirectorTurnScope& ledger_scope,
                                     PrincipalId actor, const CommandId& command,
                                     const cell::RequestDigest& digest,
                                     const StoredCursorReceipt& receipt) {
    DirectorCursorAck ack;
    ack.ledger_scope = ledger_scope;
    ack.turn_seq = receipt.turn_seq;
    ack.injection_seq = receipt.injection_seq;
    ack.cursor_revision = receipt.cursor_revision;
    ack.actor = actor;
    ack.command = command;
    ack.digest = digest;
    ack.created_at_ms = receipt.created_at_ms;
    if (auto valid = validate_director_cursor_ack(ack); !valid) {
        return unexpected(storage_corruption(valid.error().message));
    }
    return ack;
}

// Replay: the current head plus the effect this command established. The cursor row a
// receipted ack created must still be there; its absence is corruption, not a default.
Result<AckDirectorResult> replay_cursor_ack(Sql& sql, const DirectorTurnScope& ledger_scope,
                                            PrincipalId actor, const CommandId& command,
                                            const cell::RequestDigest& digest,
                                            const StoredCursorReceipt& receipt) {
    const DirectorScope& scope = ledger_scope.scope;
    auto stored = load_cursor(sql, scope, ledger_scope.session, false);
    if (!stored) return unexpected(stored.error());
    if (!*stored) return unexpected(replay_unavailable());
    AckDirectorResult result;
    result.cursor = std::move(**stored);
    auto ack = ack_effect(ledger_scope, actor, command, digest, receipt);
    if (!ack) return unexpected(ack.error());
    result.ack = std::move(*ack);
    result.replayed = true;
    return result;
}

} // namespace

// ── Connection pool + implementation ────────────────────────────────────────

struct PostgresDirectorStore::Impl {
    explicit Impl(PostgresDirectorStoreOptions opts) : options(std::move(opts)) {}

    PostgresDirectorStoreOptions options;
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
                return unexpected(err("director.unavailable",
                                      "director store is closed"));
            }
            for (std::size_t i = 0; i < connections.size(); ++i) {
                if (!busy[i]) {
                    if (connections[i] == nullptr) {
                        lock.unlock();
                        PGconn* conn = open_connection();
                        lock.lock();
                        if (closed) {
                            if (conn) PQfinish(conn);
                            return unexpected(err("director.unavailable",
                                                  "director store is closed"));
                        }
                        if (!conn) {
                            return unexpected(err("director.storage_unavailable",
                                                  "cannot open a director connection"));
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
                return unexpected(err("director.pool_exhausted",
                                      "director connection pool is exhausted"));
            }
        }
    }

    void release(std::size_t slot, PGconn* conn) {
        bool healthy = conn != nullptr && PQstatus(conn) == CONNECTION_OK;
        if (healthy) {
            // Only an aborted/open transaction needs a rollback; a committed connection is
            // already idle (issuing ROLLBACK there just logs a server warning). A broken or
            // unknown transaction state drops the slot instead of leaking it into reuse.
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

    template <typename Apply>
    Result<DirectorStateResult> state_mutation(
        const DirectorScope& scope, SessionId target_session,
        const cell::CommandIdentity& identity, const cell::RequestDigest& digest,
        const char* action, Apply&& apply) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorStateResult> {
            auto prelude =
                mutation_prelude(sql, now, scope, target_session, identity, digest, action);
            if (!prelude) return unexpected(prelude.error());
            if (prelude->receipt) {
                return replay_state_mutation(sql, scope, target_session, *prelude->receipt);
            }
            auto locked = lock_session_and_state(sql, scope, target_session);
            if (!locked) return unexpected(locked.error());
            auto next = apply(locked->current);
            if (!next) return unexpected(next.error());
            auto saved = persist_next_state(sql, locked->current, locked->existing,
                                            std::move(*next), now);
            if (!saved) return unexpected(saved.error());
            if (auto receipt = write_receipt(sql, scope, target_session,
                                             identity.key.principal, identity.key.command,
                                             action, digest, "state", std::nullopt, now);
                !receipt) {
                return unexpected(receipt.error());
            }
            DirectorStateResult result;
            result.state = std::move(*saved);
            result.replayed = false;
            return result;
        });
    }

    Result<DirectorStateResult> pause(const PauseDirectorRequest& request) {
        return state_mutation(request.scope, request.session, request.identity,
                              request.digest, director_action_pause,
                              [&](const DirectorState& current) {
                                  return apply_director_pause(current, request.mode);
                              });
    }

    Result<DirectorStateResult> resume(const ResumeDirectorRequest& request) {
        return state_mutation(request.scope, request.session, request.identity,
                              request.digest, director_action_resume,
                              [](const DirectorState& current) {
                                  return apply_director_resume(current);
                              });
    }

    Result<DirectorStateResult> step(const StepDirectorRequest& request) {
        return state_mutation(request.scope, request.session, request.identity,
                              request.digest, director_action_step,
                              [&](const DirectorState& current) {
                                  return apply_director_step(current, request.count);
                              });
    }

    Result<DirectorStateResult> set_rate(const SetDirectorRateRequest& request) {
        return state_mutation(request.scope, request.session, request.identity,
                              request.digest, director_action_set_rate,
                              [&](const DirectorState& current) {
                                  return apply_director_set_rate(current, request.rate_q16);
                              });
    }

    Result<DirectorInjectionResult> inject(const InjectDirectorRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorInjectionResult> {
            auto prelude = mutation_prelude(sql, now, request.scope, request.session,
                                            request.identity, request.digest,
                                            director_action_inject);
            if (!prelude) return unexpected(prelude.error());
            if (prelude->receipt) {
                return replay_injection_mutation(sql, request.scope, request.session,
                                                 *prelude->receipt);
            }
            auto locked = lock_session_and_state(sql, request.scope, request.session);
            if (!locked) return unexpected(locked.error());
            auto next = apply_director_inject(locked->current);
            if (!next) return unexpected(next.error());
            DirectorState next_state = *next;
            const std::int64_t created =
                locked->current.created_at_ms.has_value() ? *locked->current.created_at_ms : now;
            std::int64_t updated = now;
            if (locked->current.updated_at_ms.has_value() &&
                *locked->current.updated_at_ms > updated) {
                updated = *locked->current.updated_at_ms;
            }
            DirectorInjection injection;
            injection.injection_id = director_injection_id_for(request.identity.key);
            injection.scope = request.scope;
            injection.session = request.session;
            injection.seq = next_state.injections_total;
            injection.kind = request.kind;
            injection.text = request.text;
            injection.actor = request.identity.key.principal;
            injection.command = request.identity.key.command;
            injection.digest = request.digest;
            injection.created_at_ms = now;
            if (auto valid = validate_director_injection(injection); !valid) {
                return unexpected(valid.error());
            }
            next_state.initialized = true;
            next_state.created_at_ms = created;
            next_state.updated_at_ms = updated;
            if (auto valid = validate_director_state(next_state); !valid) {
                return unexpected(valid.error());
            }
            if (locked->existing) {
                if (auto saved = update_state(sql, next_state); !saved) {
                    return unexpected(saved.error());
                }
            } else {
                if (auto saved = insert_state(sql, next_state); !saved) {
                    return unexpected(saved.error());
                }
            }
            if (auto inserted = insert_injection(sql, injection); !inserted) {
                return unexpected(inserted.error());
            }
            // Every committed injection is also one pending memory translation in the
            // same transaction: no orphan row and no lost materialization intent.
            DirectorMemoryTranslation translation;
            translation.translation_id =
                director_memory_translation_id_for(injection.injection_id);
            translation.injection_id = injection.injection_id;
            translation.scope = injection.scope;
            translation.session = injection.session;
            translation.injection_seq = injection.seq;
            translation.kind = injection.kind;
            translation.owner = injection.actor;
            translation.memory = director_memory_id_for(translation.translation_id);
            translation.command = injection.command;
            translation.digest = injection.digest;
            translation.memory_command = director_memory_command_id_for(
                translation.translation_id, injection.command);
            translation.status = DirectorMemoryTranslationStatus::pending;
            translation.created_at_ms = now;
            translation.updated_at_ms = now;
            if (auto valid = validate_director_memory_translation(translation);
                !valid) {
                return unexpected(valid.error());
            }
            if (auto inserted_translation = insert_memory_translation(sql, translation);
                !inserted_translation) {
                return unexpected(inserted_translation.error());
            }
            if (auto receipt = write_receipt(
                    sql, request.scope, request.session, request.identity.key.principal,
                    request.identity.key.command, director_action_inject, request.digest,
                    "injection", id_bytes_of(injection.injection_id), now);
                !receipt) {
                return unexpected(receipt.error());
            }
            DirectorInjectionResult result;
            result.state = std::move(next_state);
            result.injection = std::move(injection);
            result.replayed = false;
            return result;
        });
    }

    Result<DirectorRecallResult> recall(const RecallDirectorRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorRecallResult> {
            auto prelude = mutation_prelude(sql, now, request.scope, request.session,
                                            request.identity, request.digest,
                                            director_action_recall);
            if (!prelude) return unexpected(prelude.error());
            if (prelude->receipt) {
                return replay_recall_mutation(sql, request.scope, request.session,
                                              *prelude->receipt);
            }
            auto locked = lock_session_and_state(sql, request.scope, request.session);
            if (!locked) return unexpected(locked.error());
            if (request.target_seq > locked->committed_seq) {
                return unexpected(err("director.target_not_committed",
                                      "recall target is beyond the session committed watermark"));
            }
            Params probe;
            probe.add_id(request.scope.tenant);
            probe.add_id(request.scope.world);
            probe.add_id(request.session);
            probe.add_u64(request.target_seq);
            auto existing = sql.run(
                "SELECT 1 FROM oly_cell.director_recalls WHERE tenant_id = $1 "
                "AND world_id = $2 AND session_id = $3 AND target_seq = $4 LIMIT 1",
                probe, "director.recall.probe");
            if (!existing) return unexpected(existing.error());
            if (PQntuples(existing->get()) != 0) {
                return unexpected(err("director.already_recalled",
                                      "the target sequence was already recalled"));
            }
            auto next = apply_director_recall(locked->current);
            if (!next) return unexpected(next.error());
            DirectorState next_state = *next;
            const std::int64_t created =
                locked->current.created_at_ms.has_value() ? *locked->current.created_at_ms : now;
            std::int64_t updated = now;
            if (locked->current.updated_at_ms.has_value() &&
                *locked->current.updated_at_ms > updated) {
                updated = *locked->current.updated_at_ms;
            }
            DirectorRecall recall;
            recall.recall_id = director_recall_id_for(request.identity.key);
            recall.scope = request.scope;
            recall.session = request.session;
            recall.target_seq = request.target_seq;
            recall.reason = request.reason;
            recall.actor = request.identity.key.principal;
            recall.command = request.identity.key.command;
            recall.digest = request.digest;
            recall.created_at_ms = now;
            if (auto valid = validate_director_recall(recall); !valid) {
                return unexpected(valid.error());
            }
            next_state.initialized = true;
            next_state.created_at_ms = created;
            next_state.updated_at_ms = updated;
            if (auto valid = validate_director_state(next_state); !valid) {
                return unexpected(valid.error());
            }
            if (locked->existing) {
                if (auto saved = update_state(sql, next_state); !saved) {
                    return unexpected(saved.error());
                }
            } else {
                if (auto saved = insert_state(sql, next_state); !saved) {
                    return unexpected(saved.error());
                }
            }
            if (auto inserted = insert_recall(sql, recall); !inserted) {
                return unexpected(inserted.error());
            }
            if (auto receipt = write_receipt(
                    sql, request.scope, request.session, request.identity.key.principal,
                    request.identity.key.command, director_action_recall, request.digest,
                    "recall", id_bytes_of(recall.recall_id), now);
                !receipt) {
                return unexpected(receipt.error());
            }
            DirectorRecallResult result;
            result.state = std::move(next_state);
            result.recall = std::move(recall);
            result.replayed = false;
            return result;
        });
    }

    // ── Reads ───────────────────────────────────────────────────────────────

    Result<DirectorState> get_state(const GetDirectorStateRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorState> {
            if (auto world_ok = require_world(sql, request.scope, false); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, request.scope, request.reader,
                                                  world::perm_read_world, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            if (auto present = require_session_exists(sql, request.scope, request.session);
                !present) {
                return unexpected(present.error());
            }
            auto state = load_state(sql, request.scope, request.session, false);
            if (!state) return unexpected(state.error());
            if (*state) return std::move(**state);
            return initial_director_state(request.scope, request.session);
        });
    }

    Result<DirectorInjectionPage> list_injections(
        const ListDirectorInjectionsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorInjectionPage> {
            if (auto world_ok = require_world(sql, request.scope, false); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, request.scope, request.reader,
                                                  world::perm_read_world, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            if (auto present = require_session_exists(sql, request.scope, request.session);
                !present) {
                return unexpected(present.error());
            }
            std::string statement = std::string{"SELECT "} + kInjectionColumns +
                                    " FROM oly_cell.director_injections "
                                    "WHERE tenant_id = $1 AND world_id = $2 "
                                    "AND session_id = $3";
            Params params;
            params.add_id(request.scope.tenant);
            params.add_id(request.scope.world);
            params.add_id(request.session);
            int index = 4;
            if (request.after_seq.has_value()) {
                params.add_u64(*request.after_seq);
                statement += " AND injection_seq > $" + std::to_string(index++);
            }
            statement += " ORDER BY injection_seq LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "director.injection.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            DirectorInjectionPage page;
            page.injections.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto injection =
                    parse_injection_row(rows->get(), row, request.scope, request.session);
                if (!injection) return unexpected(injection.error());
                page.injections.push_back(std::move(*injection));
            }
            page.truncated = available > take;
            return page;
        });
    }

    Result<DirectorRecallPage> list_recalls(const ListDirectorRecallsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorRecallPage> {
            if (auto world_ok = require_world(sql, request.scope, false); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, request.scope, request.reader,
                                                  world::perm_read_world, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            if (auto present = require_session_exists(sql, request.scope, request.session);
                !present) {
                return unexpected(present.error());
            }
            std::string statement =
                "SELECT target_seq, recall_id, reason, actor_id, command_id, "
                "request_digest, created_at_ms FROM oly_cell.director_recalls "
                "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3";
            Params params;
            params.add_id(request.scope.tenant);
            params.add_id(request.scope.world);
            params.add_id(request.session);
            int index = 4;
            if (request.after_seq.has_value()) {
                params.add_u64(*request.after_seq);
                statement += " AND target_seq > $" + std::to_string(index++);
            }
            statement += " ORDER BY target_seq LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "director.recall.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            DirectorRecallPage page;
            page.recalls.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                const auto id = id_at<DirectorRecallId>(rows->get(), row, 1);
                const auto actor = id_at<PrincipalId>(rows->get(), row, 3);
                const auto command = id_at<CommandId>(rows->get(), row, 4);
                const auto digest = digest_at(rows->get(), row, 5);
                if (!id || !actor || !command || !digest) {
                    return unexpected(storage_corruption("director recall row"));
                }
                DirectorRecall recall;
                recall.recall_id = *id;
                recall.scope = request.scope;
                recall.session = request.session;
                recall.target_seq = u64_at(rows->get(), row, 0);
                recall.reason = text_at(rows->get(), row, 2);
                recall.actor = *actor;
                recall.command = *command;
                recall.digest = *digest;
                recall.created_at_ms = i64_at(rows->get(), row, 6);
                if (auto valid = validate_director_recall(recall); !valid) {
                    return unexpected(storage_corruption(valid.error().message));
                }
                page.recalls.push_back(std::move(recall));
            }
            page.truncated = available > take;
            return page;
        });
    }

    // ── Runtime turn ledger (F5++) ─────────────────────────────────────────

    Result<DirectorTurnResult> tick(const TickDirectorRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorTurnResult> {
            const DirectorScope& scope = request.ledger_scope.scope;
            const SessionId session_id = request.ledger_scope.session;
            const PrincipalId actor = request.identity.key.principal;
            const CommandId& command = request.identity.key.command;

            // Same mutation prelude as inject/recall: world lock + lifecycle, world
            // permission and the idempotency receipt check (here the tick-specific
            // director_turn_commands table). COMMIT ambiguity is owned by run_transaction.
            if (auto world_ok = require_world(sql, scope, true); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, scope, actor, world::perm_director, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            auto receipt = lookup_turn_receipt(sql, scope, session_id, actor, command,
                                               request.digest);
            if (!receipt) return unexpected(receipt.error());
            if (receipt->has_value()) {
                auto turn = load_turn_by_seq(sql, scope, session_id, (*receipt)->turn_seq);
                if (!turn) return unexpected(turn.error());
                DirectorTurnResult result;
                result.turn = std::move(*turn);
                result.replayed = true;
                return result;
            }

            // Fixed lock order: session FOR SHARE (additive ledger, no head advance), then
            // director state FOR UPDATE for a consistent mode/rate/counter snapshot.
            auto locked = lock_session(sql, scope, session_id, false);
            if (!locked) return unexpected(locked.error());
            if (locked->sealed) {
                return unexpected(err("director.session_sealed",
                                      "sealed timeline sessions reject director writes"));
            }
            auto stored = load_state(sql, scope, session_id, true);
            if (!stored) return unexpected(stored.error());
            // A tick never materializes director_states: the canonical uninitialized view
            // (running / default rate / zero counters) is used when no row exists.
            const DirectorState state =
                *stored ? **stored : initial_director_state(scope, session_id);

            // Intentional simplification: the ledger has no cross-tick accumulator column,
            // so each tick is an independent decision with previous accumulator = 0. The
            // remainder is still recorded on the turn row for audit, but is never carried
            // into the next tick.
            auto decision = decide_director_turn(state.mode, state.rate_q16, std::uint64_t{0},
                                                  request.ticks);
            if (!decision) return unexpected(decision.error());

            auto seq = next_turn_seq(sql, scope, session_id);
            if (!seq) return unexpected(seq.error());

            DirectorTurn turn;
            turn.turn_id = director_turn_id_for(request.identity.key);
            turn.ledger_scope = request.ledger_scope;
            turn.seq = *seq;
            turn.mode = state.mode;
            turn.rate_q16 = state.rate_q16;
            turn.ticks = request.ticks;
            turn.turns = decision->turns;
            turn.accumulator = decision->accumulator;
            // Visible evidence watermarks only, not consumption claims: the executor owns
            // real injection/recall consumption out of band.
            turn.injection_watermark = state.injections_total;
            turn.recall_watermark = state.recalls_total;
            turn.actor = actor;
            turn.command = command;
            turn.digest = request.digest;
            turn.created_at_ms = now;
            if (auto valid = validate_director_turn(turn); !valid) {
                return unexpected(valid.error());
            }
            if (auto inserted = insert_turn(sql, turn); !inserted) {
                return unexpected(inserted.error());
            }
            if (auto written = write_turn_receipt(sql, scope, session_id, actor, command,
                                                  request.digest, turn.turn_id, turn.seq, now);
                !written) {
                return unexpected(written.error());
            }
            DirectorTurnResult result;
            result.turn = std::move(turn);
            result.replayed = false;
            return result;
        });
    }

    Result<DirectorTurn> get_turn(const GetDirectorTurnRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorTurn> {
            const DirectorScope& scope = request.ledger_scope.scope;
            const SessionId session_id = request.ledger_scope.session;
            if (auto world_ok = require_world(sql, scope, false); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, scope, request.reader,
                                                  world::perm_read_world, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            if (auto present = require_session_exists(sql, scope, session_id); !present) {
                return unexpected(present.error());
            }
            // GetDirectorTurnRequest has no turn id: the latest turn (MAX turn_seq) is
            // the read face. Missing ledger rows surface as director.turn_not_found.
            Params params;
            params.add_id(scope.tenant);
            params.add_id(scope.world);
            params.add_id(session_id);
            auto rows = sql.run(
                std::string{"SELECT "} + kTurnColumns +
                    " FROM oly_cell.director_turns WHERE tenant_id = $1 AND world_id = $2 "
                    "AND session_id = $3 ORDER BY turn_seq DESC LIMIT 1",
                params, "director.turn.get");
            if (!rows) return unexpected(rows.error());
            if (PQntuples(rows->get()) == 0) {
                return unexpected(err("director.turn_not_found",
                                      "no director turn exists for this session"));
            }
            return parse_turn_row(rows->get(), 0, scope, session_id);
        });
    }

    Result<DirectorTurnPage> list_turns(const ListDirectorTurnsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorTurnPage> {
            const DirectorScope& scope = request.ledger_scope.scope;
            const SessionId session_id = request.ledger_scope.session;
            if (auto world_ok = require_world(sql, scope, false); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, scope, request.reader,
                                                  world::perm_read_world, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            if (auto present = require_session_exists(sql, scope, session_id); !present) {
                return unexpected(present.error());
            }
            std::string statement = std::string{"SELECT "} + kTurnColumns +
                                    " FROM oly_cell.director_turns WHERE tenant_id = $1 "
                                    "AND world_id = $2 AND session_id = $3";
            Params params;
            params.add_id(scope.tenant);
            params.add_id(scope.world);
            params.add_id(session_id);
            int index = 4;
            if (request.after_seq.has_value()) {
                params.add_u64(*request.after_seq);
                statement += " AND turn_seq > $" + std::to_string(index++);
            }
            statement += " ORDER BY turn_seq LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "director.turn.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            DirectorTurnPage page;
            page.turns.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto turn = parse_turn_row(rows->get(), row, scope, session_id);
                if (!turn) return unexpected(turn.error());
                page.turns.push_back(std::move(*turn));
            }
            page.truncated = available > take;
            return page;
        });
    }

    // ── Consumption cursor (F5+++) ─────────────────────────────────────────

    Result<AckDirectorResult> ack_cursor(const AckDirectorRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<AckDirectorResult> {
            const DirectorScope& scope = request.ledger_scope.scope;
            const SessionId session_id = request.ledger_scope.session;
            const PrincipalId actor = request.identity.key.principal;
            const CommandId& command = request.identity.key.command;

            // Same mutation prelude as tick: world lock + lifecycle, world permission and
            // the idempotency receipt check (here the ack-specific director_cursor_commands
            // table, consulted before the seal check so a retry on a sealed session still
            // replays). COMMIT ambiguity is owned by run_transaction.
            if (auto world_ok = require_world(sql, scope, true); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, scope, actor, world::perm_director, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            auto receipt = lookup_cursor_receipt(sql, scope, session_id, actor, command,
                                                 request.digest);
            if (!receipt) return unexpected(receipt.error());
            if (*receipt) {
                return replay_cursor_ack(sql, request.ledger_scope, actor, command,
                                         request.digest, **receipt);
            }

            // Fixed lock order: session FOR UPDATE serializes the ack with every other
            // director write and with sealing; the cursor row locks beneath it.
            auto locked = lock_session(sql, scope, session_id);
            if (!locked) return unexpected(locked.error());
            if (locked->sealed) {
                return unexpected(err("director.session_sealed",
                                      "sealed timeline sessions reject director writes"));
            }
            // A duplicate of this command may have committed while this transaction
            // waited for the session lock; its receipt only becomes visible now, so the
            // receipt is checked again under the lock before this ack is treated as fresh.
            receipt = lookup_cursor_receipt(sql, scope, session_id, actor, command,
                                            request.digest);
            if (!receipt) return unexpected(receipt.error());
            if (*receipt) {
                return replay_cursor_ack(sql, request.ledger_scope, actor, command,
                                         request.digest, **receipt);
            }
            auto stored = load_cursor(sql, scope, session_id, true);
            if (!stored) return unexpected(stored.error());
            std::optional<DirectorCursor> existing = std::move(*stored);
            // An uninitialized cursor starts from the canonical default (0, 0) and is not
            // materialized until this ack commits.
            const DirectorCursor current =
                existing ? *existing : initial_director_cursor(request.ledger_scope);
            auto latest = ledger_watermarks(sql, scope, session_id);
            if (!latest) return unexpected(latest.error());
            auto next = advance_director_cursor(current, request.turn_seq,
                                                request.injection_seq, latest->turn_seq,
                                                latest->injection_seq);
            if (!next) return unexpected(next.error());
            auto saved = persist_next_cursor(sql, current, std::move(existing),
                                             std::move(*next), now);
            if (!saved) return unexpected(saved.error());
            if (auto written = write_cursor_receipt(sql, scope, session_id, actor, command,
                                                    request.digest, *saved, now);
                !written) {
                return unexpected(written.error());
            }
            StoredCursorReceipt committed;
            committed.digest = request.digest;
            committed.turn_seq = saved->turn_seq;
            committed.injection_seq = saved->injection_seq;
            committed.cursor_revision = saved->revision;
            committed.created_at_ms = now;
            AckDirectorResult result;
            auto ack = ack_effect(request.ledger_scope, actor, command, request.digest,
                                  committed);
            if (!ack) return unexpected(ack.error());
            result.cursor = std::move(*saved);
            result.ack = std::move(*ack);
            result.replayed = false;
            return result;
        });
    }

    Result<DirectorCursor> get_cursor(const GetDirectorCursorRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorCursor> {
            const DirectorScope& scope = request.ledger_scope.scope;
            const SessionId session_id = request.ledger_scope.session;
            if (auto world_ok = require_world(sql, scope, false); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, scope, request.reader,
                                                  world::perm_read_world, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            if (auto present = require_session_exists(sql, scope, session_id); !present) {
                return unexpected(present.error());
            }
            // Reads never materialize a cursor row: a missing row is the canonical default.
            auto stored = load_cursor(sql, scope, session_id, false);
            if (!stored) return unexpected(stored.error());
            if (*stored) return std::move(**stored);
            return initial_director_cursor(request.ledger_scope);
        });
    }

    Result<DirectorPending> list_pending(const ListDirectorPendingRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorPending> {
            const DirectorScope& scope = request.ledger_scope.scope;
            const SessionId session_id = request.ledger_scope.session;
            if (auto world_ok = require_world(sql, scope, false); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, scope, request.reader,
                                                  world::perm_read_world, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            // The cursor and both lists are one snapshot: FOR SHARE on the session keeps
            // an ack (FOR UPDATE) from moving the cursor between the three reads while
            // staying compatible with the additive tick.
            if (auto locked = lock_session(sql, scope, session_id, false); !locked) {
                return unexpected(locked.error());
            }
            auto stored = load_cursor(sql, scope, session_id, false);
            if (!stored) return unexpected(stored.error());
            DirectorPending pending;
            pending.cursor =
                *stored ? **stored : initial_director_cursor(request.ledger_scope);
            // Keyset anchors default to the cursor watermarks; a caller may page through
            // the pending window but may never reach back below what was consumed.
            const std::uint64_t turn_from =
                request.after_turn_seq.value_or(pending.cursor.turn_seq);
            const std::uint64_t injection_from =
                request.after_injection_seq.value_or(pending.cursor.injection_seq);
            if (turn_from < pending.cursor.turn_seq ||
                injection_from < pending.cursor.injection_seq) {
                return unexpected(err("director.invalid_cursor",
                                      "pending anchors may not point below the consumption cursor"));
            }

            Params turn_params;
            turn_params.add_id(scope.tenant);
            turn_params.add_id(scope.world);
            turn_params.add_id(session_id);
            turn_params.add_u64(turn_from);
            turn_params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto turns = sql.run(
                std::string{"SELECT "} + kTurnColumns +
                    " FROM oly_cell.director_turns WHERE tenant_id = $1 "
                    "AND world_id = $2 AND session_id = $3 AND turn_seq > $4 "
                    "ORDER BY turn_seq LIMIT $5",
                turn_params, "director.consumption.pending_turns");
            if (!turns) return unexpected(turns.error());
            {
                const int available = PQntuples(turns->get());
                const int take = std::min<int>(available, static_cast<int>(request.limit));
                pending.turns.turns.reserve(static_cast<std::size_t>(take));
                for (int row = 0; row < take; ++row) {
                    auto turn = parse_turn_row(turns->get(), row, scope, session_id);
                    if (!turn) return unexpected(turn.error());
                    pending.turns.turns.push_back(std::move(*turn));
                }
                pending.turns.truncated = available > take;
            }

            Params injection_params;
            injection_params.add_id(scope.tenant);
            injection_params.add_id(scope.world);
            injection_params.add_id(session_id);
            injection_params.add_u64(injection_from);
            injection_params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            // A recalled injection is never pending, whether or not it was consumed.
            auto injections = sql.run(
                std::string{"SELECT "} + kInjectionColumns +
                    " FROM oly_cell.director_injections i WHERE i.tenant_id = $1 "
                    "AND i.world_id = $2 AND i.session_id = $3 AND i.injection_seq > $4 "
                    "AND NOT EXISTS (SELECT 1 FROM oly_cell.director_injection_recalls r "
                    " WHERE r.tenant_id = i.tenant_id AND r.world_id = i.world_id "
                    " AND r.session_id = i.session_id "
                    " AND r.injection_seq = i.injection_seq) "
                    "ORDER BY i.injection_seq LIMIT $5",
                injection_params, "director.consumption.pending_injections");
            if (!injections) return unexpected(injections.error());
            {
                const int available = PQntuples(injections->get());
                const int take = std::min<int>(available, static_cast<int>(request.limit));
                pending.injections.injections.reserve(static_cast<std::size_t>(take));
                for (int row = 0; row < take; ++row) {
                    auto injection =
                        parse_injection_row(injections->get(), row, scope, session_id);
                    if (!injection) return unexpected(injection.error());
                    pending.injections.injections.push_back(std::move(*injection));
                }
                pending.injections.truncated = available > take;
            }
            return pending;
        });
    }

    Result<DirectorInjectionRecallResult> recall_injection(
        const RecallDirectorInjectionRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<DirectorInjectionRecallResult> {
                auto prelude = mutation_prelude(sql, now, request.scope, request.session,
                                                request.identity, request.digest,
                                                director_action_recall_injection);
                if (!prelude) return unexpected(prelude.error());
                if (prelude->receipt) {
                    return replay_injection_recall_mutation(sql, request.scope,
                                                            request.session,
                                                            *prelude->receipt);
                }
                // Additive ledger write: like a tick it never revises the director head,
                // so only the session row is locked (sealed sessions reject the write).
                auto locked = lock_session(sql, request.scope, request.session);
                if (!locked) return unexpected(locked.error());
                if (locked->sealed) {
                    return unexpected(err("director.session_sealed",
                                          "sealed timeline sessions reject director writes"));
                }
                // Same under-lock receipt re-check as ack: a duplicate of this command
                // may have committed while this transaction waited for the session row.
                auto again = lookup_receipt(sql, request.scope, request.session,
                                            request.identity.key.principal,
                                            request.identity.key.command,
                                            director_action_recall_injection, request.digest);
                if (!again) return unexpected(again.error());
                if (*again) {
                    return replay_injection_recall_mutation(sql, request.scope,
                                                            request.session, **again);
                }
                Params injection_probe;
                injection_probe.add_id(request.scope.tenant);
                injection_probe.add_id(request.scope.world);
                injection_probe.add_id(request.session);
                injection_probe.add_u64(request.injection_seq);
                auto injection = sql.run(
                    "SELECT 1 FROM oly_cell.director_injections WHERE tenant_id = $1 "
                    "AND world_id = $2 AND session_id = $3 AND injection_seq = $4 LIMIT 1",
                    injection_probe, "director.injection_recall.target");
                if (!injection) return unexpected(injection.error());
                if (PQntuples(injection->get()) == 0) {
                    return unexpected(err("director.injection_not_found",
                                          "the recalled injection does not exist"));
                }
                Params recall_probe;
                recall_probe.add_id(request.scope.tenant);
                recall_probe.add_id(request.scope.world);
                recall_probe.add_id(request.session);
                recall_probe.add_u64(request.injection_seq);
                auto existing = sql.run(
                    "SELECT 1 FROM oly_cell.director_injection_recalls WHERE tenant_id = $1 "
                    "AND world_id = $2 AND session_id = $3 AND injection_seq = $4 LIMIT 1",
                    recall_probe, "director.injection_recall.probe");
                if (!existing) return unexpected(existing.error());
                if (PQntuples(existing->get()) != 0) {
                    return unexpected(err("director.injection_already_recalled",
                                          "the injection was already recalled"));
                }
                DirectorInjectionRecall recall;
                recall.recall_id = director_recall_id_for(request.identity.key);
                recall.scope = request.scope;
                recall.session = request.session;
                recall.injection_seq = request.injection_seq;
                recall.reason = request.reason;
                recall.actor = request.identity.key.principal;
                recall.command = request.identity.key.command;
                recall.digest = request.digest;
                recall.created_at_ms = now;
                if (auto valid = validate_director_injection_recall(recall); !valid) {
                    return unexpected(valid.error());
                }
                if (auto inserted = insert_injection_recall(sql, recall); !inserted) {
                    return unexpected(inserted.error());
                }
                // The receipt reuses director_commands: action director.recall_injection
                // with result_kind 'recall' and the recall id fits the 0023 constraint.
                if (auto receipt = write_receipt(
                        sql, request.scope, request.session, request.identity.key.principal,
                        request.identity.key.command, director_action_recall_injection,
                        request.digest, "recall", id_bytes_of(recall.recall_id), now);
                    !receipt) {
                    return unexpected(receipt.error());
                }
                DirectorInjectionRecallResult result;
                result.recall = std::move(recall);
                result.replayed = false;
                return result;
            });
    }

    // ── Injection -> memory translation (F5++++) ─────────────────────────────

    Result<DirectorMemoryTranslationPage> list_memory_translations(
        const ListDirectorMemoryTranslationsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<DirectorMemoryTranslationPage> {
                if (auto world_ok = require_world(sql, request.scope, false); !world_ok) {
                    return unexpected(world_ok.error());
                }
                if (auto allowed = require_permission(sql, request.scope, request.reader,
                                                      world::perm_read_world, now);
                    !allowed) {
                    return unexpected(allowed.error());
                }
                if (auto present =
                        require_session_exists(sql, request.scope, request.session);
                    !present) {
                    return unexpected(present.error());
                }
                std::string statement =
                    std::string{"SELECT "} + kMemoryTranslationColumns +
                    " FROM oly_cell.director_memory_translations "
                    "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3";
                Params params;
                params.add_id(request.scope.tenant);
                params.add_id(request.scope.world);
                params.add_id(request.session);
                int index = 4;
                if (request.status.has_value()) {
                    params.add(std::string{
                        director_memory_translation_status_name(*request.status)});
                    statement += " AND status = $" + std::to_string(index++);
                }
                if (request.after_translation.has_value()) {
                    params.add_id(*request.after_translation);
                    statement += " AND translation_id > $" + std::to_string(index++);
                }
                statement += " ORDER BY translation_id LIMIT $" + std::to_string(index);
                params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
                auto rows =
                    sql.run(statement, params, "director.memory_translation.list");
                if (!rows) return unexpected(rows.error());
                const int available = PQntuples(rows->get());
                const int take =
                    std::min<int>(available, static_cast<int>(request.limit));
                DirectorMemoryTranslationPage page;
                page.translations.reserve(static_cast<std::size_t>(take));
                for (int row = 0; row < take; ++row) {
                    auto parsed = parse_memory_translation_row(rows->get(), row);
                    if (!parsed) return unexpected(parsed.error());
                    page.translations.push_back(std::move(*parsed));
                }
                page.truncated = available > take;
                return page;
            });
    }

    Result<DirectorMemoryTranslationBatch> prepare_memory_translations(
        const PrepareDirectorMemoryTranslationsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<DirectorMemoryTranslationBatch> {
                Params params;
                params.add_id(request.tenant);
                params.add_bool(request.retry_blocked);
                params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
                params.add_id(request.actor);
                params.add_i64(now);
                params.add_i64(static_cast<std::int64_t>(world::perm_director));
                const std::string statement =
                    std::string{"SELECT "} + kMemoryTranslationColumnsT + ", i.body "
                    "FROM oly_cell.director_memory_translations t "
                    "JOIN oly_cell.director_injections i "
                    "  ON i.tenant_id = t.tenant_id AND i.world_id = t.world_id "
                    " AND i.session_id = t.session_id "
                    " AND i.injection_seq = t.injection_seq "
                    "WHERE t.tenant_id = $1 "
                    "AND (t.status = 'pending' OR (t.status = 'blocked' AND $2::boolean)) "
                    "AND EXISTS (SELECT 1 FROM oly_cell.worlds w "
                    " WHERE w.tenant_id = t.tenant_id AND w.world_id = t.world_id "
                    " AND w.lifecycle = 'active') "
                    "AND (EXISTS (SELECT 1 FROM oly_cell.world_owners o "
                    " WHERE o.tenant_id = t.tenant_id AND o.world_id = t.world_id "
                    " AND o.principal_id = $4) "
                    " OR EXISTS (SELECT 1 FROM oly_cell.world_grants g "
                    "  JOIN oly_cell.world_roles r ON r.tenant_id = g.tenant_id "
                    "   AND r.world_id = g.world_id AND r.role_name = g.role_name "
                    "   AND r.revision = g.role_revision "
                    "  WHERE g.tenant_id = t.tenant_id AND g.world_id = t.world_id "
                    "   AND g.principal_id = $4 AND g.revoked_at_ms IS NULL "
                    "   AND (g.expires_at_ms IS NULL OR g.expires_at_ms > $5) "
                    "   AND (((r.permissions | g.extra_permissions) & $6::bigint) "
                    "        = $6::bigint))) "
                    "ORDER BY t.translation_id LIMIT $3 FOR UPDATE OF t";
                auto rows = sql.run(statement, params,
                                    "director.memory_translation.prepare");
                if (!rows) return unexpected(rows.error());
                const auto available = static_cast<std::uint64_t>(PQntuples(rows->get()));
                const auto take = std::min<std::uint64_t>(available, request.limit);
                DirectorMemoryTranslationBatch batch;
                batch.items.reserve(static_cast<std::size_t>(take));
                for (std::uint64_t i = 0; i < take; ++i) {
                    const int row = static_cast<int>(i);
                    auto parsed = parse_memory_translation_row(rows->get(), row);
                    if (!parsed) return unexpected(parsed.error());
                    DirectorMemoryTranslationWork work;
                    work.translation = std::move(*parsed);
                    work.text = text_at(rows->get(), row, 18);
                    if (work.translation.status ==
                        DirectorMemoryTranslationStatus::blocked) {
                        const auto updated =
                            std::max(now, work.translation.updated_at_ms);
                        Params reset;
                        reset.add_id(work.translation.scope.tenant);
                        reset.add_id(work.translation.translation_id);
                        reset.add_i64(updated);
                        auto changed = sql.run(
                            "UPDATE oly_cell.director_memory_translations "
                            "SET status = 'pending', error_code = NULL, "
                            "candidate_revision = NULL, applied_at_ms = NULL, "
                            "updated_at_ms = $3 WHERE tenant_id = $1 "
                            "AND translation_id = $2 AND status = 'blocked'",
                            reset, "director.memory_translation.reset");
                        if (!changed) return unexpected(changed.error());
                        if (std::string_view{PQcmdTuples(changed->get())} != "1") {
                            return unexpected(storage_corruption(
                                "blocked memory translation reset touched no row"));
                        }
                        work.translation.status =
                            DirectorMemoryTranslationStatus::pending;
                        work.translation.error_code.clear();
                        work.translation.updated_at_ms = updated;
                    }
                    batch.items.push_back(std::move(work));
                }
                batch.truncated = available > take;
                return batch;
            });
    }

    Result<DirectorMemoryTranslationCompletion> complete_memory_translation(
        const CompleteDirectorMemoryTranslationRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<DirectorMemoryTranslationCompletion> {
                Params params;
                params.add_id(request.tenant);
                params.add_id(request.translation);
                auto rows = sql.run(
                    std::string{"SELECT "} + kMemoryTranslationColumns +
                        " FROM oly_cell.director_memory_translations "
                        "WHERE tenant_id = $1 AND translation_id = $2 FOR UPDATE",
                    params, "director.memory_translation.lock");
                if (!rows) return unexpected(rows.error());
                if (PQntuples(rows->get()) == 0) {
                    return unexpected(err("director.memory_translation_not_found",
                                          "memory translation does not exist"));
                }
                if (PQntuples(rows->get()) != 1) {
                    return unexpected(
                        storage_corruption("duplicate memory translation"));
                }
                auto loaded = parse_memory_translation_row(rows->get(), 0);
                if (!loaded) return unexpected(loaded.error());
                auto translation = std::move(*loaded);
                if (translation.status == DirectorMemoryTranslationStatus::applied) {
                    if (request.applied && request.candidate_revision.has_value() &&
                        translation.candidate_revision.has_value() &&
                        *request.candidate_revision ==
                            *translation.candidate_revision) {
                        DirectorMemoryTranslationCompletion completion;
                        completion.translation = std::move(translation);
                        completion.replayed = true;
                        return completion;
                    }
                    return unexpected(err("director.state_conflict",
                                          "applied memory translation is terminal"));
                }
                if (!request.applied &&
                    translation.status == DirectorMemoryTranslationStatus::blocked) {
                    if (translation.error_code == request.error_code) {
                        DirectorMemoryTranslationCompletion completion;
                        completion.translation = std::move(translation);
                        completion.replayed = true;
                        return completion;
                    }
                    return unexpected(
                        err("director.state_conflict",
                            "blocked memory translation has a different error"));
                }
                if (request.applied) {
                    const std::int64_t applied_now =
                        std::max(now, translation.created_at_ms);
                    const std::int64_t updated_now =
                        std::max({now, translation.updated_at_ms, applied_now});
                    Params update;
                    update.add_id(translation.scope.tenant);
                    update.add_id(translation.translation_id);
                    update.add_i64(
                        static_cast<std::int64_t>(*request.candidate_revision));
                    update.add_i64(applied_now);
                    update.add_i64(updated_now);
                    auto changed = sql.run(
                        "UPDATE oly_cell.director_memory_translations "
                        "SET status = 'applied', candidate_revision = $3, "
                        "error_code = NULL, applied_at_ms = $4, updated_at_ms = $5 "
                        "WHERE tenant_id = $1 AND translation_id = $2 "
                        "AND status <> 'applied'",
                        update, "director.memory_translation.apply");
                    if (!changed) return unexpected(changed.error());
                    if (std::string_view{PQcmdTuples(changed->get())} != "1") {
                        return unexpected(storage_corruption(
                            "memory translation apply update touched no row"));
                    }
                    translation.status = DirectorMemoryTranslationStatus::applied;
                    translation.candidate_revision = *request.candidate_revision;
                    translation.error_code.clear();
                    translation.applied_at_ms = applied_now;
                    translation.updated_at_ms = updated_now;
                    if (auto valid =
                            validate_director_memory_translation(translation);
                        !valid) {
                        return unexpected(
                            storage_corruption(valid.error().message));
                    }
                    DirectorMemoryTranslationCompletion completion;
                    completion.translation = std::move(translation);
                    completion.replayed = false;
                    return completion;
                }
                const std::int64_t updated_now =
                    std::max(now, translation.updated_at_ms);
                Params update;
                update.add_id(translation.scope.tenant);
                update.add_id(translation.translation_id);
                update.add(request.error_code);
                update.add_i64(updated_now);
                auto changed = sql.run(
                    "UPDATE oly_cell.director_memory_translations "
                    "SET status = 'blocked', error_code = $3, "
                    "candidate_revision = NULL, applied_at_ms = NULL, "
                    "updated_at_ms = $4 WHERE tenant_id = $1 "
                    "AND translation_id = $2 AND status <> 'applied'",
                    update, "director.memory_translation.block");
                if (!changed) return unexpected(changed.error());
                if (std::string_view{PQcmdTuples(changed->get())} != "1") {
                    return unexpected(storage_corruption(
                        "memory translation block update touched no row"));
                }
                translation.status = DirectorMemoryTranslationStatus::blocked;
                translation.error_code = request.error_code;
                translation.candidate_revision.reset();
                translation.applied_at_ms.reset();
                translation.updated_at_ms = updated_now;
                if (auto valid = validate_director_memory_translation(translation);
                    !valid) {
                    return unexpected(storage_corruption(valid.error().message));
                }
                DirectorMemoryTranslationCompletion completion;
                completion.translation = std::move(translation);
                completion.replayed = false;
                return completion;
            });
    }

    // ── World-level batch control (F5+++++) ──────────────────────────────────

    Result<DirectorBatchResult> batch(const BatchDirectorRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorBatchResult> {
            if (auto world_ok = require_world(sql, request.scope, true); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, request.scope,
                                                  request.identity.key.principal,
                                                  world::perm_director, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            const auto sessions = canonical_director_batch_sessions(request.sessions);
            DirectorBatch batch;
            batch.batch_id = director_batch_id_for(request.identity.key);
            batch.scope = request.scope;
            batch.action = request.action;
            if (request.action == DirectorBatchAction::pause) {
                batch.mode = request.mode;
            } else if (request.action == DirectorBatchAction::step) {
                batch.step_count = request.step_count;
            }
            batch.actor = request.identity.key.principal;
            batch.command = request.identity.key.command;
            batch.digest = request.digest;
            batch.session_count = static_cast<std::uint32_t>(sessions.size());
            batch.created_at_ms = now;
            if (auto valid = validate_director_batch(batch); !valid) {
                return unexpected(valid.error());
            }
            auto inserted = insert_batch(sql, batch);
            if (!inserted) return unexpected(inserted.error());
            if (!*inserted) {
                auto existing = load_batch_by_command(
                    sql, request.scope.tenant, request.identity.key.command);
                if (!existing) return unexpected(existing.error());
                if (!*existing) {
                    return unexpected(err("director.identity_conflict",
                                          "batch command id already exists"));
                }
                DirectorBatch stored = std::move(**existing);
                if (stored.batch_id != batch.batch_id || stored.scope != batch.scope ||
                    stored.action != batch.action || stored.actor != batch.actor ||
                    stored.command != batch.command ||
                    !(stored.digest == batch.digest) ||
                    stored.session_count != batch.session_count ||
                    stored.mode != batch.mode || stored.step_count != batch.step_count) {
                    return unexpected(err(
                        "director.identity_conflict",
                        "same batch command id with a different request or digest"));
                }
                auto items = load_batch_items(sql, stored);
                if (!items) return unexpected(items.error());
                DirectorBatchResult result;
                result.batch = std::move(stored);
                result.items = std::move(*items);
                result.replayed = true;
                return result;
            }
            std::vector<DirectorBatchItem> items;
            items.reserve(sessions.size());
            for (std::size_t index = 0; index < sessions.size(); ++index) {
                const SessionId session = sessions[index];
                auto locked = lock_session_and_state(sql, request.scope, session);
                if (!locked) return unexpected(locked.error());
                auto next = [&]() -> Result<DirectorState> {
                    switch (request.action) {
                        case DirectorBatchAction::pause:
                            return apply_director_pause(locked->current, request.mode);
                        case DirectorBatchAction::resume:
                            return apply_director_resume(locked->current);
                        case DirectorBatchAction::step:
                            return apply_director_step(locked->current, request.step_count);
                    }
                    return unexpected(err("director.invalid_action",
                                          "unsupported batch action"));
                }();
                if (!next) return unexpected(next.error());
                auto saved = persist_next_state(sql, locked->current, locked->existing,
                                                std::move(*next), now);
                if (!saved) return unexpected(saved.error());
                DirectorBatchItem item;
                item.batch_id = batch.batch_id;
                item.scope = request.scope;
                item.ordinal = static_cast<std::uint32_t>(index);
                item.session = session;
                item.command = director_batch_item_command_id_for(
                    batch.command, batch.batch_id, session);
                item.state = std::move(*saved);
                if (auto valid = validate_director_batch_item(item); !valid) {
                    return unexpected(valid.error());
                }
                if (auto stored_item = insert_batch_item(sql, item); !stored_item) {
                    return unexpected(stored_item.error());
                }
                items.push_back(std::move(item));
            }
            DirectorBatchResult result;
            result.batch = std::move(batch);
            result.items = std::move(items);
            result.replayed = false;
            return result;
        });
    }

    Result<DirectorBatchView> get_batch(const GetDirectorBatchRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorBatchView> {
            if (auto world_ok = require_world(sql, request.scope, false); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, request.scope, request.reader,
                                                  world::perm_read_world, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            Params params;
            params.add_id(request.scope.tenant);
            params.add_id(request.batch);
            auto rows = sql.run(std::string{"SELECT "} + kBatchColumns +
                                    " FROM oly_cell.director_batches "
                                    "WHERE tenant_id = $1 AND batch_id = $2",
                                params, "director.batch.load");
            if (!rows) return unexpected(rows.error());
            if (PQntuples(rows->get()) == 0) {
                return unexpected(err("director.batch_not_found",
                                      "director batch does not exist"));
            }
            if (PQntuples(rows->get()) != 1) {
                return unexpected(storage_corruption("duplicate director batch row"));
            }
            auto batch = parse_batch_row(rows->get(), 0);
            if (!batch) return unexpected(batch.error());
            if (batch->scope.world != request.scope.world) {
                return unexpected(err("director.batch_not_found",
                                      "director batch does not exist in this world"));
            }
            auto items = load_batch_items(sql, *batch);
            if (!items) return unexpected(items.error());
            DirectorBatchView view;
            view.batch = std::move(*batch);
            view.items = std::move(*items);
            return view;
        });
    }

    Result<DirectorBatchPage> list_batches(const ListDirectorBatchesRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<DirectorBatchPage> {
            if (auto world_ok = require_world(sql, request.scope, false); !world_ok) {
                return unexpected(world_ok.error());
            }
            if (auto allowed = require_permission(sql, request.scope, request.reader,
                                                  world::perm_read_world, now);
                !allowed) {
                return unexpected(allowed.error());
            }
            std::string statement = std::string{"SELECT "} + kBatchColumns +
                                    " FROM oly_cell.director_batches "
                                    "WHERE tenant_id = $1 AND world_id = $2";
            Params params;
            params.add_id(request.scope.tenant);
            params.add_id(request.scope.world);
            int index = 3;
            if (request.after_batch.has_value()) {
                params.add_id(*request.after_batch);
                statement += " AND batch_id > $" + std::to_string(index++);
            }
            statement += " ORDER BY batch_id LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "director.batch.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            DirectorBatchPage page;
            page.batches.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto batch = parse_batch_row(rows->get(), row);
                if (!batch) return unexpected(batch.error());
                page.batches.push_back(std::move(*batch));
            }
            page.truncated = available > take;
            return page;
        });
    }
};

// ── Public surface ──────────────────────────────────────────────────────────

PostgresDirectorStore::PostgresDirectorStore(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

PostgresDirectorStore::~PostgresDirectorStore() {
    if (impl_) impl_->close_all();
}

Result<std::unique_ptr<PostgresDirectorStore>> PostgresDirectorStore::open(
    PostgresDirectorStoreOptions options) {
    if (!valid_options(options)) {
        return unexpected(err("director.invalid_options",
                              "invalid PostgreSQL director store options"));
    }
    auto impl = std::make_unique<Impl>(std::move(options));
    impl->connections.resize(static_cast<std::size_t>(impl->options.pool_size), nullptr);
    impl->busy.assign(impl->connections.size(), false);
    PGconn* first = impl->open_connection();
    if (!first) {
        return unexpected(err("director.unavailable",
                              "cannot open a PostgreSQL director connection"));
    }
    impl->connections[0] = first;
    auto migration = execute_simple(
        first, "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 29");
    const bool migrated = migration && PQntuples(migration->get()) == 1 &&
                          text_at(migration->get(), 0, 0) == "0029_director_batches";
    if (!migrated) {
        impl->close_all();
        return unexpected(err("director.schema_upgrade_required",
                              "migration 0029_director_batches is required"));
    }
    auto tables = execute_simple(
        first,
        "SELECT count(*) FROM (VALUES "
        "('oly_cell.director_states'), ('oly_cell.director_injections'), "
        "('oly_cell.director_recalls'), ('oly_cell.director_commands'), "
        "('oly_cell.director_turns'), ('oly_cell.director_turn_commands'), "
        "('oly_cell.director_cursors'), ('oly_cell.director_cursor_commands'), "
        "('oly_cell.director_injection_recalls'), "
        "('oly_cell.director_memory_translations'), "
        "('oly_cell.director_batches'), ('oly_cell.director_batch_items')) "
        "AS expected(name) WHERE to_regclass(expected.name) IS NOT NULL");
    const bool complete = tables && PQntuples(tables->get()) == 1 &&
                          i64_at(tables->get(), 0, 0) == 12;
    if (!complete) {
        impl->close_all();
        return unexpected(err("director.schema_upgrade_required",
                              "the director tables from migration 0029 are incomplete"));
    }
    return std::unique_ptr<PostgresDirectorStore>(
        new PostgresDirectorStore(std::move(impl)));
}

Result<DirectorStateResult> PostgresDirectorStore::pause(
    const PauseDirectorRequest& request) {
    auto valid = validate_pause_director_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->pause(request);
}

Result<DirectorStateResult> PostgresDirectorStore::resume(
    const ResumeDirectorRequest& request) {
    auto valid = validate_resume_director_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->resume(request);
}

Result<DirectorStateResult> PostgresDirectorStore::step(
    const StepDirectorRequest& request) {
    auto valid = validate_step_director_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->step(request);
}

Result<DirectorStateResult> PostgresDirectorStore::set_rate(
    const SetDirectorRateRequest& request) {
    auto valid = validate_set_director_rate_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->set_rate(request);
}

Result<DirectorInjectionResult> PostgresDirectorStore::inject(
    const InjectDirectorRequest& request) {
    auto valid = validate_inject_director_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->inject(request);
}

Result<DirectorRecallResult> PostgresDirectorStore::recall(
    const RecallDirectorRequest& request) {
    auto valid = validate_recall_director_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->recall(request);
}

Result<DirectorState> PostgresDirectorStore::get_state(
    const GetDirectorStateRequest& request) {
    auto valid = validate_get_director_state_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->get_state(request);
}

Result<DirectorInjectionPage> PostgresDirectorStore::list_injections(
    const ListDirectorInjectionsRequest& request) {
    auto valid = validate_list_director_injections_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_injections(request);
}

Result<DirectorRecallPage> PostgresDirectorStore::list_recalls(
    const ListDirectorRecallsRequest& request) {
    auto valid = validate_list_director_recalls_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_recalls(request);
}

Result<DirectorTurnResult> PostgresDirectorStore::tick(const TickDirectorRequest& request) {
    auto valid = validate_tick_director_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->tick(request);
}

Result<DirectorTurn> PostgresDirectorStore::get_turn(const GetDirectorTurnRequest& request) {
    auto valid = validate_get_director_turn_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->get_turn(request);
}

Result<DirectorTurnPage> PostgresDirectorStore::list_turns(
    const ListDirectorTurnsRequest& request) {
    auto valid = validate_list_director_turns_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_turns(request);
}

Result<AckDirectorResult> PostgresDirectorStore::ack_cursor(
    const AckDirectorRequest& request) {
    auto valid = validate_ack_director_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->ack_cursor(request);
}

Result<DirectorCursor> PostgresDirectorStore::get_cursor(
    const GetDirectorCursorRequest& request) {
    auto valid = validate_get_director_cursor_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->get_cursor(request);
}

Result<DirectorPending> PostgresDirectorStore::list_pending(
    const ListDirectorPendingRequest& request) {
    auto valid = validate_list_director_pending_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_pending(request);
}

Result<DirectorInjectionRecallResult> PostgresDirectorStore::recall_injection(
    const RecallDirectorInjectionRequest& request) {
    auto valid = validate_recall_director_injection_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->recall_injection(request);
}

Result<DirectorMemoryTranslationPage> PostgresDirectorStore::list_memory_translations(
    const ListDirectorMemoryTranslationsRequest& request) {
    auto valid = validate_list_director_memory_translations_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_memory_translations(request);
}

Result<DirectorMemoryTranslationBatch> PostgresDirectorStore::prepare_memory_translations(
    const PrepareDirectorMemoryTranslationsRequest& request) {
    auto valid = validate_prepare_director_memory_translations_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->prepare_memory_translations(request);
}

Result<DirectorMemoryTranslationCompletion>
PostgresDirectorStore::complete_memory_translation(
    const CompleteDirectorMemoryTranslationRequest& request) {
    auto valid = validate_complete_director_memory_translation_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->complete_memory_translation(request);
}

Result<DirectorBatchResult> PostgresDirectorStore::batch(
    const BatchDirectorRequest& request) {
    auto valid = validate_batch_director_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->batch(request);
}

Result<DirectorBatchView> PostgresDirectorStore::get_batch(
    const GetDirectorBatchRequest& request) {
    auto valid = validate_get_director_batch_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->get_batch(request);
}

Result<DirectorBatchPage> PostgresDirectorStore::list_batches(
    const ListDirectorBatchesRequest& request) {
    auto valid = validate_list_director_batches_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_batches(request);
}

} // namespace oly::director_pg
