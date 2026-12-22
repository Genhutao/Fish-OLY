// OLY · timeline_pg: PostgreSQL adapter for the F5 persistent lineage/timeline slice.
//
// Structure: a fixed-size libpq connection pool above one slot-shared Impl; every
// operation leases one slot, opens a short transaction, replays a matching receipt,
// mutates the mutable session heads under a fixed row-lock order and appends immutable
// cutpoints/pins/receipts before COMMIT. A COMMIT with no definite reply stays unknown.
//
// Row-lock order (fixed everywhere, deadlock avoidance):
//   1. lineage_sessions   (rows ordered by session_id byte order; fork/rollback lock the
//                          parent before inserting the child, discard locks its whole
//                          subtree in session_id order before sealing it)
//   2. lineage_cutpoints  (FOR SHARE when a pin/release touches the cutpoint's pins)
//   3. lineage_cut_pins   (FOR UPDATE for the single one-way release of one pin)
//   4. insert of lineage_commands (last, no row to lock)
//
// Subtree sealing locks every descendant explicitly in session_id order first, so two
// overlapping discards (ancestor vs. descendant) can never acquire the same rows in
// opposite orders: one of them waits for a lock the other already holds, never a cycle.
#include "oly/timeline_pg/postgres_timeline_store.hpp"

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

namespace oly::timeline_pg {

using namespace oly::timeline;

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
// `timeline.<token>` message is surfaced as that code; everything else (including raw
// libpq text) is collapsed to a category so no server detail or DSN reaches callers.
Error sanitized_error(std::string_view operation, PGresult* result) {
    const std::string state = sqlstate_of(result);
    std::string code = "timeline.storage_error";
    if (state == "40001" || state == "40P01") {
        code = "timeline.serialization_failure";
    } else if (state == "42501") {
        code = "timeline.permission_denied";
    } else if (state == "57014" || state == "55P03") {
        code = "timeline.timeout";
    } else if (state.rfind("08", 0) == 0) {
        code = "timeline.storage_unavailable";
    } else if (state == "23505" || state == "23503" || state == "23514") {
        code = "timeline.constraint_violation";
    } else if (state == "22P02" || state == "22001" || state == "22003") {
        code = "timeline.invalid_input";
    } else if (state == "P0001") {
        code = "timeline.policy_rejected";
    }
    bool policy_code = false;
    if (result) {
        const char* primary = PQresultErrorField(result, PG_DIAG_MESSAGE_PRIMARY);
        if (primary) {
            const std::string_view text{primary};
            if (text.size() > 9 && text.size() <= 96 && text.rfind("timeline.", 0) == 0) {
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
    std::string message = policy_code ? "timeline policy rejected the operation"
                                      : "timeline PostgreSQL operation failed";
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
    void add_content_id(const ContentId& digest) {
        add(hex_of(std::span<const std::byte>{digest.bytes.data(), digest.bytes.size()}));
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
            return unexpected(err("timeline.timeout", "timeline query budget exhausted"));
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
        return unexpected(err("timeline.storage_unavailable", "rollback lost connection"));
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
        return unexpected(err("timeline.commit_unknown",
                              "timeline COMMIT reply was not observed"));
    }
    const auto status = PQresultStatus(raw);
    if (status == PGRES_COMMAND_OK) return {};
    if (status == PGRES_FATAL_ERROR && sqlstate_of(raw).rfind("08", 0) == 0) {
        return unexpected(err("timeline.commit_unknown",
                              "timeline COMMIT connection outcome unknown"));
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

std::optional<ContentId> content_id_at(PGresult* result, int row, int column) {
    if (null_at(result, row, column)) return std::nullopt;
    const auto bytes = bytea_at(result, row, column);
    if (bytes.size() != 32) return std::nullopt;
    ContentId id;
    std::copy(bytes.begin(), bytes.end(), id.bytes.begin());
    return id;
}

Error storage_corruption(std::string_view what) {
    return err("timeline.storage_error", "stored timeline row is inconsistent: " + std::string{what});
}

Error replay_unavailable() {
    return err("timeline.replay_unavailable",
               "the receipted timeline row is no longer readable");
}

bool valid_options(const PostgresTimelineStoreOptions& options) {
    return !options.connection_string.empty() && options.connect_timeout_seconds >= 1 &&
           options.statement_timeout_ms >= 0 && options.lock_timeout_ms >= 0 &&
           options.client_query_timeout_ms > 0 && options.pool_size >= 1 &&
           options.pool_size <= 16 && options.pool_acquire_timeout_ms > 0;
}

// ── Select lists, receipt vocabulary and row mappers ────────────────────────

constexpr const char* kNodeColumns =
    "tenant_id, world_id, session_id, parent_session_id, fork_offset, canon_session_id, "
    "committed_seq, depth, sandbox, sealed_at_ms, revision, created_at_ms, updated_at_ms";

std::string cutpoint_columns(const std::string& now_ref) {
    return "c.cut_id, c.tenant_id, c.world_id, c.session_id, c.cut_seq, c.canon_session_id, "
           "c.schema_version, c.digest, c.created_at_ms, c.retention_ms, c.expires_at_ms, "
           "(SELECT count(*) FROM oly_cell.lineage_cut_pins p WHERE p.cut_id = c.cut_id "
           "AND p.released_at_ms IS NULL AND "
           "(p.expires_at_ms IS NULL OR p.expires_at_ms > " + now_ref + "))";
}

constexpr const char* kPinColumns =
    "pin_id, tenant_id, world_id, cut_id, created_at_ms, released_at_ms, retention_ms, "
    "expires_at_ms";

// Receipt result kinds. `session` carries the branch id, `cutpoint` the cut id and
// `sealed.<n>` the sealed-node count of one discard (append-only audit outcome).
constexpr const char* kReceiptSession = "session";
constexpr const char* kReceiptCutpoint = "cutpoint";
constexpr const char* kReceiptSealedPrefix = "sealed.";
constexpr const char* kReceiptReapedPrefix = "reaped.";

bool parse_u64_component(std::string_view text, std::uint64_t& value) {
    if (text.empty()) return false;
    value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

bool parse_reaped_receipt(std::string_view kind, std::uint64_t& released,
                          std::uint64_t& expired) {
    const std::string_view prefix{kReceiptReapedPrefix};
    if (kind.size() <= prefix.size() || kind.substr(0, prefix.size()) != prefix) return false;
    const auto body = kind.substr(prefix.size());
    const auto dot = body.find('.');
    if (dot == std::string_view::npos) return false;
    return parse_u64_component(body.substr(0, dot), released) &&
           parse_u64_component(body.substr(dot + 1), expired);
}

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

Result<TimelineNode> node_row(PGresult* rows, int row) {
    const auto tenant = id_at<cell::TenantId>(rows, row, 0);
    const auto world = id_at<world::WorldId>(rows, row, 1);
    const auto session = id_at<SessionId>(rows, row, 2);
    const auto canon = id_at<SessionId>(rows, row, 5);
    if (!tenant || !world || !session || !canon) {
        return unexpected(storage_corruption("session identity"));
    }
    TimelineNode node;
    node.tenant = *tenant;
    node.world = *world;
    node.session = *session;
    node.parent = id_at<SessionId>(rows, row, 3);
    node.fork_offset = u64_at(rows, row, 4);
    node.canon = *canon;
    node.committed_seq = u64_at(rows, row, 6);
    node.depth = static_cast<std::uint32_t>(u64_at(rows, row, 7));
    node.sandbox = bool_at(rows, row, 8);
    node.sealed = !null_at(rows, row, 9);
    node.revision = u64_at(rows, row, 10);
    node.created_at_ms = i64_at(rows, row, 11);
    node.updated_at_ms = i64_at(rows, row, 12);
    return node;
}

Result<TimelineCutpoint> cutpoint_row(PGresult* rows, int row, std::int64_t now_ms) {
    const auto cut_id = id_at<TimelineCutId>(rows, row, 0);
    const auto tenant = id_at<cell::TenantId>(rows, row, 1);
    const auto world = id_at<world::WorldId>(rows, row, 2);
    const auto session = id_at<SessionId>(rows, row, 3);
    const auto canon = id_at<SessionId>(rows, row, 5);
    const auto digest = content_id_at(rows, row, 7);
    if (!cut_id || !tenant || !world || !session || !canon || !digest) {
        return unexpected(storage_corruption("cutpoint identity"));
    }
    TimelineCutpoint cut;
    cut.cut_id = *cut_id;
    cut.tenant = *tenant;
    cut.world = *world;
    cut.session = *session;
    cut.cut_seq = u64_at(rows, row, 4);
    cut.canon = *canon;
    cut.schema_version = static_cast<std::uint32_t>(u64_at(rows, row, 6));
    cut.digest = *digest;
    cut.created_at_ms = i64_at(rows, row, 8);
    cut.retention_ms = u64_at(rows, row, 9);
    cut.expires_at_ms = optional_i64_at(rows, row, 10);
    cut.pin_count = u64_at(rows, row, 11);
    cut.state = timeline_cutpoint_state_for(cut.pin_count, cut.expires_at_ms, now_ms);
    return cut;
}

struct StoredPin {
    TimelinePinId pin;
    cell::TenantId tenant;
    world::WorldId world;
    TimelineCutId cut;
    std::int64_t created_at_ms{};
    std::optional<std::int64_t> released_at_ms;
    std::uint64_t retention_ms{};
    std::optional<std::int64_t> expires_at_ms;
};

Result<StoredPin> pin_row(PGresult* rows, int row) {
    const auto pin_id = id_at<TimelinePinId>(rows, row, 0);
    const auto tenant = id_at<cell::TenantId>(rows, row, 1);
    const auto world = id_at<world::WorldId>(rows, row, 2);
    const auto cut = id_at<TimelineCutId>(rows, row, 3);
    if (!pin_id || !tenant || !world || !cut) {
        return unexpected(storage_corruption("pin identity"));
    }
    StoredPin pin;
    pin.pin = *pin_id;
    pin.tenant = *tenant;
    pin.world = *world;
    pin.cut = *cut;
    pin.created_at_ms = i64_at(rows, row, 4);
    pin.released_at_ms = optional_i64_at(rows, row, 5);
    pin.retention_ms = u64_at(rows, row, 6);
    pin.expires_at_ms = optional_i64_at(rows, row, 7);
    return pin;
}

// ── Receipts ────────────────────────────────────────────────────────────────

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
        "FROM oly_cell.lineage_commands WHERE tenant_id = $1 AND command_id = $2",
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
        return unexpected(err("timeline.identity_conflict",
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
    params.add_request_digest(digest);
    params.add(std::string{result_kind});
    if (result_id) params.add_raw16(*result_id);
    else params.add_null();
    params.add_i64(created_at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.lineage_commands "
        "(tenant_id, command_id, action, request_digest, result_kind, result_id, "
        "created_at_ms) VALUES ($1,$2,$3,$4,$5,$6,$7)",
        params, "receipt.insert");
    if (!inserted) return unexpected(inserted.error());
    return {};
}

Result<SessionId> receipt_session(const StoredReceipt& receipt) {
    if (!receipt.result_id) return unexpected(replay_unavailable());
    return id_from_bytes<SessionId>(*receipt.result_id);
}

Result<TimelineCutId> receipt_cutpoint(const StoredReceipt& receipt) {
    if (!receipt.result_id) return unexpected(replay_unavailable());
    return id_from_bytes<TimelineCutId>(*receipt.result_id);
}

// ── Clock and request-shape helpers ─────────────────────────────────────────

Result<std::int64_t> db_now(Sql& sql) {
    auto rows = sql.run("SELECT oly_cell.wall_ms()", Params{}, "clock");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) != 1) return unexpected(storage_corruption("wall_ms"));
    return i64_at(rows->get(), 0, 0);
}

Result<void> require_reader(PrincipalId reader) {
    if (reader.is_nil()) {
        return unexpected(err("timeline.invalid_reader", "authenticated reader is required"));
    }
    return {};
}

Result<void> validate_read_scope(const TimelineScope& scope, PrincipalId reader) {
    auto validated = validate_timeline_scope(scope);
    if (!validated) return unexpected(validated.error());
    return require_reader(reader);
}

template <typename T>
Result<T> require_present(Result<std::optional<T>> loaded, Error missing) {
    if (!loaded) return unexpected(loaded.error());
    if (!*loaded) return unexpected(std::move(missing));
    return std::move(**loaded);
}

// ── Row loaders (row locks follow the documented order) ─────────────────────

Result<std::optional<TimelineNode>> load_node(Sql& sql, const TimelineScope& scope,
                                              SessionId session, bool lock) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    std::string statement = "SELECT ";
    statement += kNodeColumns;
    statement +=
        " FROM oly_cell.lineage_sessions WHERE tenant_id = $1 AND world_id = $2 "
        "AND session_id = $3";
    if (lock) statement += " FOR UPDATE";
    auto rows = sql.run(statement, params, lock ? "session.lock" : "session.get");
    if (!rows) return unexpected(rows.error());
    const int found = PQntuples(rows->get());
    if (found == 0) return std::optional<TimelineNode>{};
    if (found != 1) return unexpected(storage_corruption("session identity"));
    auto parsed = node_row(rows->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<TimelineNode>{std::move(*parsed)};
}

Result<std::optional<TimelineCutpoint>> load_cutpoint(Sql& sql, const TimelineScope& scope,
                                                      TimelineCutId cut, bool lock,
                                                      std::int64_t now_ms) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(cut);
    params.add_i64(now_ms);
    std::string statement = "SELECT ";
    statement += cutpoint_columns("$4");
    statement +=
        " FROM oly_cell.lineage_cutpoints c WHERE c.tenant_id = $1 AND c.world_id = $2 "
        "AND c.cut_id = $3";
    if (lock) statement += " FOR SHARE";
    auto rows = sql.run(statement, params, lock ? "cutpoint.lock" : "cutpoint.get");
    if (!rows) return unexpected(rows.error());
    const int found = PQntuples(rows->get());
    if (found == 0) return std::optional<TimelineCutpoint>{};
    if (found != 1) return unexpected(storage_corruption("cutpoint identity"));
    auto parsed = cutpoint_row(rows->get(), 0, now_ms);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<TimelineCutpoint>{std::move(*parsed)};
}

Result<std::optional<StoredPin>> load_pin(Sql& sql, const TimelineScope& scope,
                                          TimelinePinId pin, TimelineCutId cut, bool lock) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(pin);
    params.add_id(cut);
    std::string statement = "SELECT ";
    statement += kPinColumns;
    statement +=
        " FROM oly_cell.lineage_cut_pins WHERE tenant_id = $1 AND world_id = $2 "
        "AND pin_id = $3 AND cut_id = $4";
    if (lock) statement += " FOR UPDATE";
    auto rows = sql.run(statement, params, lock ? "pin.lock" : "pin.get");
    if (!rows) return unexpected(rows.error());
    const int found = PQntuples(rows->get());
    if (found == 0) return std::optional<StoredPin>{};
    if (found != 1) return unexpected(storage_corruption("pin identity"));
    auto parsed = pin_row(rows->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    return std::optional<StoredPin>{std::move(*parsed)};
}

// ── Mutating helpers ───────────────────────────────────────────────────────

// A conflicting insert is reported through the caller-supplied domain code instead of a
// generic constraint violation: every insert path pre-checks the row, so a surviving
// conflict is the same identity appearing concurrently.
Result<void> insert_session_row(Sql& sql, const TimelineScope& scope, SessionId session,
                                std::optional<SessionId> parent, std::uint64_t fork_offset,
                                SessionId canon, std::uint32_t depth, bool sandbox,
                                std::int64_t at_ms) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(session);
    if (parent) params.add_id(*parent);
    else params.add_null();
    params.add_u64(fork_offset);
    params.add_id(canon);
    params.add_u64(0);
    params.add_i64(static_cast<std::int64_t>(depth));
    params.add_bool(sandbox);
    params.add_i64(1);
    params.add_i64(at_ms);
    params.add_i64(at_ms);
    auto inserted = sql.run(
        "INSERT INTO oly_cell.lineage_sessions "
        "(tenant_id, world_id, session_id, parent_session_id, fork_offset, "
        "canon_session_id, committed_seq, depth, sandbox, revision, created_at_ms, "
        "updated_at_ms) VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12) "
        "ON CONFLICT (tenant_id, world_id, session_id) DO NOTHING",
        params, "session.insert");
    if (!inserted) return unexpected(inserted.error());
    if (std::string_view{PQcmdTuples(inserted->get())} != "1") {
        return unexpected(err("timeline.session_exists", "timeline session already exists"));
    }
    return {};
}

Result<void> update_session_watermark(Sql& sql, const TimelineNode& node,
                                      std::uint64_t committed_seq, std::int64_t at_ms) {
    Params params;
    params.add_id(node.tenant);
    params.add_id(node.world);
    params.add_id(node.session);
    params.add_u64(committed_seq);
    params.add_i64(at_ms);
    params.add_u64(node.revision);
    auto updated = sql.run(
        "UPDATE oly_cell.lineage_sessions SET committed_seq = $4, revision = revision + 1, "
        "updated_at_ms = $5 WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3 "
        "AND revision = $6 AND sealed_at_ms IS NULL",
        params, "session.advance");
    if (!updated) return unexpected(updated.error());
    if (std::string_view{PQcmdTuples(updated->get())} != "1") {
        return unexpected(err("timeline.serialization_failure",
                              "timeline session head moved under the row lock"));
    }
    return {};
}

Result<void> insert_cutpoint_row(Sql& sql, const TimelineScope& scope,
                                 const TimelineCutpoint& cut) {
    Params params;
    params.add_id(cut.cut_id);
    params.add_id(cut.tenant);
    params.add_id(cut.world);
    params.add_id(cut.session);
    params.add_u64(cut.cut_seq);
    params.add_id(cut.canon);
    params.add_i64(static_cast<std::int64_t>(cut.schema_version));
    params.add_content_id(cut.digest);
    params.add_i64(cut.created_at_ms);
    params.add_u64(cut.retention_ms);
    if (cut.expires_at_ms) params.add_i64(*cut.expires_at_ms);
    else params.add_null();
    auto inserted = sql.run(
        "INSERT INTO oly_cell.lineage_cutpoints "
        "(cut_id, tenant_id, world_id, session_id, cut_seq, canon_session_id, "
        "schema_version, digest, created_at_ms, retention_ms, expires_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11) "
        "ON CONFLICT (cut_id) DO NOTHING",
        params, "cutpoint.insert");
    if (!inserted) return unexpected(inserted.error());
    if (std::string_view{PQcmdTuples(inserted->get())} != "1") {
        return unexpected(err("timeline.cutpoint_exists", "timeline cutpoint already exists"));
    }
    (void)scope;
    return {};
}

Result<void> insert_pin_row(Sql& sql, const TimelineScope& scope, TimelinePinId pin,
                            TimelineCutId cut, std::int64_t at_ms,
                            std::uint64_t retention_ms,
                            std::optional<std::int64_t> expires_at_ms) {
    Params params;
    params.add_id(pin);
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(cut);
    params.add_i64(at_ms);
    params.add_u64(retention_ms);
    if (expires_at_ms) params.add_i64(*expires_at_ms);
    else params.add_null();
    auto inserted = sql.run(
        "INSERT INTO oly_cell.lineage_cut_pins "
        "(pin_id, tenant_id, world_id, cut_id, created_at_ms, retention_ms, expires_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7) "
        "ON CONFLICT (pin_id) DO NOTHING",
        params, "pin.insert");
    if (!inserted) return unexpected(inserted.error());
    if (std::string_view{PQcmdTuples(inserted->get())} != "1") {
        return unexpected(err("timeline.pin_exists", "timeline retention pin already exists"));
    }
    return {};
}

// Descendant set of one branch, session_id ascending. The recursive scan never leaves the
// requested (tenant, world) scope, so a corrupt cross-scope link can never be sealed.
constexpr const char* kSubtreeCte =
    "WITH RECURSIVE subtree(session_id) AS ("
    " SELECT session_id FROM oly_cell.lineage_sessions"
    " WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3"
    " UNION ALL"
    " SELECT child.session_id FROM oly_cell.lineage_sessions child"
    " JOIN subtree parent ON parent.session_id = child.parent_session_id"
    " WHERE child.tenant_id = $1 AND child.world_id = $2) ";

Result<std::vector<SessionId>> subtree_session_ids(Sql& sql, const TimelineScope& scope,
                                                   SessionId branch) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(branch);
    std::string statement = kSubtreeCte;
    statement += "SELECT session_id FROM subtree ORDER BY session_id";
    auto rows = sql.run(statement, params, "session.subtree");
    if (!rows) return unexpected(rows.error());
    const int count = PQntuples(rows->get());
    if (count <= 0) return unexpected(storage_corruption("empty timeline subtree"));
    std::vector<SessionId> sessions;
    sessions.reserve(static_cast<std::size_t>(count));
    for (int row = 0; row < count; ++row) {
        const auto session = id_at<SessionId>(rows->get(), row, 0);
        if (!session) return unexpected(storage_corruption("subtree session identity"));
        sessions.push_back(*session);
    }
    return sessions;
}

// Locks the whole subtree in session_id order with one statement, so the scan order of the
// subsequent sealing UPDATE can never introduce a lock cycle with a concurrent discard.
Result<void> lock_session_subtree(Sql& sql, const TimelineScope& scope,
                                  const std::vector<SessionId>& sessions) {
    if (sessions.empty()) return unexpected(storage_corruption("empty timeline subtree"));
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    std::string statement =
        "SELECT session_id FROM oly_cell.lineage_sessions "
        "WHERE tenant_id = $1 AND world_id = $2 AND session_id IN (";
    int index = 3;
    for (std::size_t i = 0; i < sessions.size(); ++i) {
        if (i != 0) statement += ", ";
        statement += "$" + std::to_string(index++);
        params.add_id(sessions[i]);
    }
    statement += ") ORDER BY session_id FOR UPDATE";
    auto rows = sql.run(statement, params, "session.subtree.lock");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) != static_cast<int>(sessions.size())) {
        return unexpected(err("timeline.serialization_failure",
                              "timeline subtree rows moved under the lock"));
    }
    return {};
}

Result<std::uint64_t> seal_subtree(Sql& sql, const TimelineScope& scope, SessionId branch,
                                   std::int64_t at_ms) {
    Params params;
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(branch);
    params.add_i64(at_ms);
    std::string statement = kSubtreeCte;
    statement +=
        "UPDATE oly_cell.lineage_sessions SET sealed_at_ms = $4, revision = revision + 1, "
        "updated_at_ms = $4 WHERE tenant_id = $1 AND world_id = $2 "
        "AND session_id IN (SELECT session_id FROM subtree) AND sealed_at_ms IS NULL";
    auto updated = sql.run(statement, params, "session.seal");
    if (!updated) return unexpected(updated.error());
    const std::string count{PQcmdTuples(updated->get())};
    std::uint64_t sealed{};
    const auto parsed = std::from_chars(count.data(), count.data() + count.size(), sealed);
    if (count.empty() || parsed.ec != std::errc{} ||
        parsed.ptr != count.data() + count.size()) {
        return unexpected(storage_corruption("sealed subtree count"));
    }
    return sealed;
}

} // namespace

struct PostgresTimelineStore::Impl {
    explicit Impl(PostgresTimelineStoreOptions options_in) : options(std::move(options_in)) {}

    PostgresTimelineStoreOptions options;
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
                    return unexpected(err("timeline.unavailable",
                                          "cannot open a PostgreSQL connection"));
                }
                busy[i] = true;
                return Lease{this, conn, i};
            }
            if (pool_cv.wait_until(guard, deadline) == std::cv_status::timeout) {
                return unexpected(err("timeline.pool_exhausted",
                                      "timeline connection pool is exhausted"));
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
    // not observed becomes timeline.commit_unknown (never a definite negative).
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

    // ── Session mutations ───────────────────────────────────────────────────

    Result<TimelineNodeResult> register_root(const RegisterTimelineRootRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<TimelineNodeResult> {
            auto existing =
                lookup_receipt(sql, request.scope.tenant, request.identity.key.command,
                               timeline_action_register_root, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                auto branch = receipt_session(**existing);
                if (!branch) return unexpected(branch.error());
                auto replayed_node = require_present(
                    load_node(sql, request.scope, *branch, false),
                    replay_unavailable());
                if (!replayed_node) return unexpected(replayed_node.error());
                TimelineNodeResult replayed;
                replayed.node = std::move(*replayed_node);
                replayed.replayed = true;
                return replayed;
            }
            auto present = load_node(sql, request.scope, request.session, true);
            if (!present) return unexpected(present.error());
            if (*present) {
                return unexpected(err("timeline.session_exists",
                                      "timeline session already exists"));
            }
            auto inserted = insert_session_row(sql, request.scope, request.session,
                                               std::nullopt, 0, request.canon, 0, false, now);
            if (!inserted) return unexpected(inserted.error());
            auto saved = require_present(
                load_node(sql, request.scope, request.session, false),
                storage_corruption("session after register"));
            if (!saved) return unexpected(saved.error());
            auto receipt = write_receipt(sql, request.scope.tenant,
                                         request.identity.key.command,
                                         timeline_action_register_root, request.digest,
                                         kReceiptSession, id_bytes_of(request.session), now);
            if (!receipt) return unexpected(receipt.error());
            TimelineNodeResult result;
            result.node = std::move(*saved);
            result.replayed = false;
            return result;
        });
    }

    Result<TimelineNodeResult> advance(const AdvanceTimelineRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<TimelineNodeResult> {
            auto existing = lookup_receipt(sql, request.scope.tenant,
                                           request.identity.key.command,
                                           timeline_action_advance, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                auto branch = receipt_session(**existing);
                if (!branch) return unexpected(branch.error());
                auto replayed_node = require_present(
                    load_node(sql, request.scope, *branch, false),
                    replay_unavailable());
                if (!replayed_node) return unexpected(replayed_node.error());
                TimelineNodeResult replayed;
                replayed.node = std::move(*replayed_node);
                replayed.replayed = true;
                return replayed;
            }
            auto current = require_present(load_node(sql, request.scope, request.session, true),
                                           err("timeline.session_not_found",
                                               "timeline session does not exist"));
            if (!current) return unexpected(current.error());
            if (current->sealed) {
                return unexpected(err("timeline.session_sealed",
                                      "sealed timeline sessions cannot advance"));
            }
            if (!timeline_advance_allowed(current->committed_seq, request.committed_seq)) {
                return unexpected(err("timeline.watermark_invalid",
                                      "advance may never rewind the committed watermark"));
            }
            auto updated = update_session_watermark(sql, *current, request.committed_seq, now);
            if (!updated) return unexpected(updated.error());
            auto saved = require_present(
                load_node(sql, request.scope, request.session, false),
                storage_corruption("session after advance"));
            if (!saved) return unexpected(saved.error());
            auto receipt = write_receipt(sql, request.scope.tenant,
                                         request.identity.key.command,
                                         timeline_action_advance, request.digest,
                                         kReceiptSession, id_bytes_of(request.session), now);
            if (!receipt) return unexpected(receipt.error());
            TimelineNodeResult result;
            result.node = std::move(*saved);
            result.replayed = false;
            return result;
        });
    }

    Result<TimelineNodeResult> fork(const ForkTimelineRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<TimelineNodeResult> {
            auto existing = lookup_receipt(sql, request.scope.tenant,
                                           request.identity.key.command,
                                           timeline_action_fork, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                auto branch = receipt_session(**existing);
                if (!branch) return unexpected(branch.error());
                auto replayed_node = require_present(
                    load_node(sql, request.scope, *branch, false),
                    replay_unavailable());
                if (!replayed_node) return unexpected(replayed_node.error());
                TimelineNodeResult replayed;
                replayed.node = std::move(*replayed_node);
                replayed.replayed = true;
                return replayed;
            }
            auto parent = require_present(load_node(sql, request.scope, request.parent, true),
                                          err("timeline.parent_not_found",
                                              "timeline fork parent does not exist"));
            if (!parent) return unexpected(parent.error());
            if (parent->sealed) {
                return unexpected(err("timeline.session_sealed",
                                      "sealed timeline sessions cannot be forked"));
            }
            if (!timeline_cut_seq_allowed(parent->committed_seq, request.fork_offset)) {
                return unexpected(err("timeline.fork_offset_invalid",
                                      "fork offset is beyond the parent committed watermark"));
            }
            const std::uint32_t depth = parent->depth + 1;
            if (depth > max_timeline_depth) {
                return unexpected(err("timeline.node_deep",
                                      "fork depth exceeds the lineage bound"));
            }
            auto present = load_node(sql, request.scope, request.new_session, false);
            if (!present) return unexpected(present.error());
            if (*present) {
                return unexpected(err("timeline.session_exists",
                                      "timeline session already exists"));
            }
            const SessionId canon = request.canon.value_or(parent->canon);
            auto inserted =
                insert_session_row(sql, request.scope, request.new_session, request.parent,
                                   request.fork_offset, canon, depth, request.sandbox, now);
            if (!inserted) return unexpected(inserted.error());
            auto saved = require_present(
                load_node(sql, request.scope, request.new_session, false),
                storage_corruption("session after fork"));
            if (!saved) return unexpected(saved.error());
            auto receipt = write_receipt(sql, request.scope.tenant,
                                         request.identity.key.command, timeline_action_fork,
                                         request.digest, kReceiptSession,
                                         id_bytes_of(request.new_session), now);
            if (!receipt) return unexpected(receipt.error());
            TimelineNodeResult result;
            result.node = std::move(*saved);
            result.replayed = false;
            return result;
        });
    }

    Result<TimelineDiscardResult> discard(const DiscardTimelineRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<TimelineDiscardResult> {
            auto existing = lookup_receipt(sql, request.scope.tenant,
                                           request.identity.key.command,
                                           timeline_action_discard, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                const auto sealed = parse_receipt_suffix((*existing)->result_kind,
                                                         kReceiptSealedPrefix);
                if (!sealed) return unexpected(storage_corruption("discard receipt outcome"));
                TimelineDiscardResult replayed;
                replayed.sealed_nodes = *sealed;
                replayed.replayed = true;
                return replayed;
            }
            auto branch = require_present(load_node(sql, request.scope, request.branch, true),
                                          err("timeline.session_not_found",
                                              "timeline branch does not exist"));
            if (!branch) return unexpected(branch.error());
            if (!branch->parent.has_value()) {
                return unexpected(err("timeline.root_immutable",
                                      "the timeline root can never be discarded"));
            }
            if (branch->sealed) {
                return unexpected(err("timeline.session_sealed",
                                      "timeline branch is already sealed"));
            }
            auto sessions = subtree_session_ids(sql, request.scope, request.branch);
            if (!sessions) return unexpected(sessions.error());
            auto locked = lock_session_subtree(sql, request.scope, *sessions);
            if (!locked) return unexpected(locked.error());
            auto sealed = seal_subtree(sql, request.scope, request.branch, now);
            if (!sealed) return unexpected(sealed.error());
            const std::string kind =
                std::string{kReceiptSealedPrefix} + std::to_string(*sealed);
            auto receipt = write_receipt(sql, request.scope.tenant,
                                         request.identity.key.command,
                                         timeline_action_discard, request.digest, kind,
                                         id_bytes_of(request.branch), now);
            if (!receipt) return unexpected(receipt.error());
            TimelineDiscardResult result;
            result.sealed_nodes = *sealed;
            result.replayed = false;
            return result;
        });
    }

    Result<TimelineNodeResult> rollback(const RollbackTimelineRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<TimelineNodeResult> {
            auto existing = lookup_receipt(sql, request.scope.tenant,
                                           request.identity.key.command,
                                           timeline_action_rollback, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                auto branch = receipt_session(**existing);
                if (!branch) return unexpected(branch.error());
                auto replayed_node = require_present(
                    load_node(sql, request.scope, *branch, false),
                    replay_unavailable());
                if (!replayed_node) return unexpected(replayed_node.error());
                TimelineNodeResult replayed;
                replayed.node = std::move(*replayed_node);
                replayed.replayed = true;
                return replayed;
            }
            auto source = require_present(load_node(sql, request.scope, request.source, true),
                                          err("timeline.source_not_found",
                                              "timeline rollback source does not exist"));
            if (!source) return unexpected(source.error());
            if (source->sealed) {
                return unexpected(err("timeline.session_sealed",
                                      "sealed timeline sessions cannot be rolled back"));
            }
            if (!timeline_cut_seq_allowed(source->committed_seq, request.to_seq)) {
                return unexpected(err("timeline.fork_offset_invalid",
                                      "rollback target is beyond the source watermark"));
            }
            const std::uint32_t depth = source->depth + 1;
            if (depth > max_timeline_depth) {
                return unexpected(err("timeline.node_deep",
                                      "rollback depth exceeds the lineage bound"));
            }
            auto present = load_node(sql, request.scope, request.new_session, false);
            if (!present) return unexpected(present.error());
            if (*present) {
                return unexpected(err("timeline.session_exists",
                                      "timeline session already exists"));
            }
            const SessionId canon = request.canon.value_or(source->canon);
            auto inserted = insert_session_row(sql, request.scope, request.new_session,
                                               request.source, request.to_seq, canon, depth,
                                               false, now);
            if (!inserted) return unexpected(inserted.error());
            auto saved = require_present(
                load_node(sql, request.scope, request.new_session, false),
                storage_corruption("session after rollback"));
            if (!saved) return unexpected(saved.error());
            auto receipt = write_receipt(sql, request.scope.tenant,
                                         request.identity.key.command,
                                         timeline_action_rollback, request.digest,
                                         kReceiptSession, id_bytes_of(request.new_session),
                                         now);
            if (!receipt) return unexpected(receipt.error());
            TimelineNodeResult result;
            result.node = std::move(*saved);
            result.replayed = false;
            return result;
        });
    }

    // ── Cutpoint and pin mutations ──────────────────────────────────────────

    Result<TimelineCutpointResult> create_cutpoint(
        const CreateTimelineCutpointRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<TimelineCutpointResult> {
            auto existing = lookup_receipt(sql, request.scope.tenant,
                                           request.identity.key.command,
                                           timeline_action_checkpoint, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                auto cut = receipt_cutpoint(**existing);
                if (!cut) return unexpected(cut.error());
                auto replayed_cut = require_present(
                    load_cutpoint(sql, request.scope, *cut, false, now),
                    replay_unavailable());
                if (!replayed_cut) return unexpected(replayed_cut.error());
                TimelineCutpointResult replayed;
                replayed.cutpoint = std::move(*replayed_cut);
                replayed.replayed = true;
                return replayed;
            }
            auto node = require_present(load_node(sql, request.scope, request.session, false),
                                        err("timeline.session_not_found",
                                            "timeline session does not exist"));
            if (!node) return unexpected(node.error());
            if (!timeline_cut_seq_allowed(node->committed_seq, request.cut_seq)) {
                return unexpected(err("timeline.cutpoint_not_committed",
                                      "cutpoint prefix is beyond the committed watermark"));
            }
            if (!(request.canon == node->canon)) {
                return unexpected(err("timeline.cutpoint_canon_mismatch",
                                      "cutpoint canon does not match the session canon"));
            }
            auto digest = timeline_cut_digest(request.scope, request.session,
                                              request.cut_seq, request.canon,
                                              request.schema_version);
            if (!digest) return unexpected(digest.error());
            TimelineCutpoint cut;
            cut.cut_id = timeline_cut_id_for(request.identity.key);
            cut.tenant = request.scope.tenant;
            cut.world = request.scope.world;
            cut.session = request.session;
            cut.cut_seq = request.cut_seq;
            cut.canon = request.canon;
            cut.schema_version = request.schema_version;
            cut.digest = *digest;
            cut.created_at_ms = now;
            cut.retention_ms = request.retention_ms;
            if (request.retention_ms > 0) {
                const auto window = static_cast<std::int64_t>(request.retention_ms);
                if (now > std::numeric_limits<std::int64_t>::max() - window) {
                    return unexpected(err("timeline.amount_overflow",
                                          "cutpoint retention expiry overflows the clock"));
                }
                cut.expires_at_ms = now + window;
            }
            auto inserted_cut = insert_cutpoint_row(sql, request.scope, cut);
            if (!inserted_cut) return unexpected(inserted_cut.error());
            const TimelinePinId pin = timeline_pin_id_for(request.identity.key);
            // The creation pin shares the cutpoint's retention window: it protects the
            // cutpoint until that window elapses (or explicit release), then both expire.
            auto inserted_pin = insert_pin_row(sql, request.scope, pin, cut.cut_id, now,
                                               request.retention_ms, cut.expires_at_ms);
            if (!inserted_pin) return unexpected(inserted_pin.error());
            auto saved = require_present(load_cutpoint(sql, request.scope, cut.cut_id, false, now),
                                         storage_corruption("cutpoint after create"));
            if (!saved) return unexpected(saved.error());
            auto receipt = write_receipt(sql, request.scope.tenant,
                                         request.identity.key.command,
                                         timeline_action_checkpoint, request.digest,
                                         kReceiptCutpoint, id_bytes_of(cut.cut_id), now);
            if (!receipt) return unexpected(receipt.error());
            TimelineCutpointResult result;
            result.cutpoint = std::move(*saved);
            result.replayed = false;
            return result;
        });
    }

    Result<TimelineCutpointResult> pin_cutpoint(const PinTimelineCutpointRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<TimelineCutpointResult> {
            auto existing = lookup_receipt(sql, request.scope.tenant,
                                           request.identity.key.command, timeline_action_pin,
                                           request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                auto cut = receipt_cutpoint(**existing);
                if (!cut) return unexpected(cut.error());
                auto replayed_cut = require_present(
                    load_cutpoint(sql, request.scope, *cut, false, now),
                    replay_unavailable());
                if (!replayed_cut) return unexpected(replayed_cut.error());
                TimelineCutpointResult replayed;
                replayed.cutpoint = std::move(*replayed_cut);
                replayed.replayed = true;
                return replayed;
            }
            auto cut = require_present(load_cutpoint(sql, request.scope, request.cut, true, now),
                                       err("timeline.cutpoint_not_found",
                                           "timeline cutpoint does not exist"));
            if (!cut) return unexpected(cut.error());
            if (cut->state == TimelineCutpointState::expired) {
                return unexpected(err("timeline.cutpoint_expired",
                                      "expired cutpoints cannot be revived by a new pin"));
            }
            std::optional<std::int64_t> pin_expires;
            if (request.retention_ms > 0) {
                const auto window = static_cast<std::int64_t>(request.retention_ms);
                if (now > std::numeric_limits<std::int64_t>::max() - window) {
                    return unexpected(err("timeline.amount_overflow",
                                          "pin retention expiry overflows the clock"));
                }
                pin_expires = now + window;
            }
            const TimelinePinId pin = timeline_pin_id_for(request.identity.key);
            auto inserted_pin = insert_pin_row(sql, request.scope, pin, request.cut, now,
                                               request.retention_ms, pin_expires);
            if (!inserted_pin) return unexpected(inserted_pin.error());
            auto saved = require_present(
                load_cutpoint(sql, request.scope, request.cut, false, now),
                storage_corruption("cutpoint after pin"));
            if (!saved) return unexpected(saved.error());
            auto receipt = write_receipt(sql, request.scope.tenant,
                                         request.identity.key.command, timeline_action_pin,
                                         request.digest, kReceiptCutpoint,
                                         id_bytes_of(request.cut), now);
            if (!receipt) return unexpected(receipt.error());
            TimelineCutpointResult result;
            result.cutpoint = std::move(*saved);
            result.replayed = false;
            return result;
        });
    }

    Result<TimelineCutpointResult> release_cutpoint(
        const ReleaseTimelineCutpointRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql,
                               [&](std::int64_t now) -> Result<TimelineCutpointResult> {
            auto existing =
                lookup_receipt(sql, request.scope.tenant, request.identity.key.command,
                               timeline_action_release, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                auto cut = receipt_cutpoint(**existing);
                if (!cut) return unexpected(cut.error());
                auto replayed_cut = require_present(
                    load_cutpoint(sql, request.scope, *cut, false, now),
                    replay_unavailable());
                if (!replayed_cut) return unexpected(replayed_cut.error());
                TimelineCutpointResult replayed;
                replayed.cutpoint = std::move(*replayed_cut);
                replayed.replayed = true;
                return replayed;
            }
            auto cut = require_present(load_cutpoint(sql, request.scope, request.cut, true, now),
                                       err("timeline.cutpoint_not_found",
                                           "timeline cutpoint does not exist"));
            if (!cut) return unexpected(cut.error());
            auto pin = require_present(
                load_pin(sql, request.scope, request.pin, request.cut, true),
                err("timeline.pin_not_found", "timeline retention pin does not exist"));
            if (!pin) return unexpected(pin.error());
            if (pin->released_at_ms.has_value()) {
                return unexpected(err("timeline.pin_released",
                                      "the retention pin was already released"));
            }
            Params params;
            params.add_id(request.scope.tenant);
            params.add_id(request.scope.world);
            params.add_id(request.pin);
            params.add_id(request.cut);
            params.add_i64(now);
            auto released = sql.run(
                "UPDATE oly_cell.lineage_cut_pins SET released_at_ms = $5 "
                "WHERE tenant_id = $1 AND world_id = $2 AND pin_id = $3 AND cut_id = $4 "
                "AND released_at_ms IS NULL",
                params, "pin.release");
            if (!released) return unexpected(released.error());
            if (std::string_view{PQcmdTuples(released->get())} != "1") {
                return unexpected(err("timeline.pin_released",
                                      "the retention pin was already released"));
            }
            auto saved = require_present(
                load_cutpoint(sql, request.scope, request.cut, false, now),
                storage_corruption("cutpoint after release"));
            if (!saved) return unexpected(saved.error());
            auto receipt = write_receipt(sql, request.scope.tenant,
                                         request.identity.key.command,
                                         timeline_action_release, request.digest,
                                         kReceiptCutpoint, id_bytes_of(request.cut), now);
            if (!receipt) return unexpected(receipt.error());
            TimelineCutpointResult result;
            result.cutpoint = std::move(*saved);
            result.replayed = false;
            return result;
        });
    }

    Result<ReapTimelineCutpointsResult> reap_cutpoints(
        const ReapTimelineCutpointsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(
            sql, [&](std::int64_t now) -> Result<ReapTimelineCutpointsResult> {
            auto existing = lookup_receipt(sql, request.scope.tenant,
                                           request.identity.key.command,
                                           timeline_action_reap, request.digest);
            if (!existing) return unexpected(existing.error());
            if (*existing) {
                ReapTimelineCutpointsResult replayed;
                if (!parse_reaped_receipt((*existing)->result_kind,
                                          replayed.released_pins,
                                          replayed.expired_cutpoints)) {
                    return unexpected(storage_corruption("reap receipt outcome"));
                }
                replayed.replayed = true;
                return replayed;
            }
            Params due_params;
            due_params.add_id(request.scope.tenant);
            due_params.add_id(request.scope.world);
            due_params.add_i64(now);
            due_params.add_u64(static_cast<std::uint64_t>(request.limit));
            auto due = sql.run(
                "SELECT pin_id FROM oly_cell.lineage_cut_pins "
                "WHERE tenant_id = $1 AND world_id = $2 AND released_at_ms IS NULL "
                "AND expires_at_ms IS NOT NULL AND expires_at_ms <= $3 "
                "ORDER BY expires_at_ms, pin_id LIMIT $4 FOR UPDATE",
                due_params, "pin.due");
            if (!due) return unexpected(due.error());
            ReapTimelineCutpointsResult result;
            const int due_count = PQntuples(due->get());
            for (int row = 0; row < due_count; ++row) {
                auto pin = id_at<TimelinePinId>(due->get(), row, 0);
                if (!pin) return unexpected(storage_corruption("due pin identity"));
                Params params;
                params.add_id(request.scope.tenant);
                params.add_id(request.scope.world);
                params.add_id(*pin);
                params.add_i64(now);
                auto released = sql.run(
                    "UPDATE oly_cell.lineage_cut_pins SET released_at_ms = $4 "
                    "WHERE tenant_id = $1 AND world_id = $2 AND pin_id = $3 "
                    "AND released_at_ms IS NULL",
                    params, "pin.reap");
                if (!released) return unexpected(released.error());
                if (std::string_view{PQcmdTuples(released->get())} == "1") {
                    ++result.released_pins;
                }
            }
            Params count_params;
            count_params.add_id(request.scope.tenant);
            count_params.add_id(request.scope.world);
            count_params.add_i64(now);
            count_params.add_u64(static_cast<std::uint64_t>(request.limit));
            auto counted = sql.run(
                "SELECT count(*) FROM (SELECT c.cut_id FROM oly_cell.lineage_cutpoints c "
                "WHERE c.tenant_id = $1 AND c.world_id = $2 "
                "AND c.expires_at_ms IS NOT NULL AND c.expires_at_ms <= $3 "
                "AND NOT EXISTS (SELECT 1 FROM oly_cell.lineage_cut_pins p "
                "WHERE p.cut_id = c.cut_id AND p.released_at_ms IS NULL "
                "AND (p.expires_at_ms IS NULL OR p.expires_at_ms > $3)) "
                "ORDER BY c.expires_at_ms, c.cut_id LIMIT $4) expired",
                count_params, "cutpoint.expired_count");
            if (!counted) return unexpected(counted.error());
            if (PQntuples(counted->get()) != 1) {
                return unexpected(storage_corruption("expired cutpoint count"));
            }
            result.expired_cutpoints = u64_at(counted->get(), 0, 0);
            const std::string kind =
                std::string{kReceiptReapedPrefix} + std::to_string(result.released_pins) +
                "." + std::to_string(result.expired_cutpoints);
            auto receipt = write_receipt(sql, request.scope.tenant,
                                         request.identity.key.command,
                                         timeline_action_reap, request.digest, kind,
                                         std::nullopt, now);
            if (!receipt) return unexpected(receipt.error());
            result.replayed = false;
            return result;
        });
    }

    // ── Bounded read faces ─────────────────────────────────────────────────

    Result<TimelineNode> get_node(const GetTimelineNodeRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t) -> Result<TimelineNode> {
            return require_present(load_node(sql, request.scope, request.session, false),
                                   err("timeline.session_not_found",
                                       "timeline session does not exist"));
        });
    }

    Result<TimelineNodePage> list_nodes(const ListTimelineNodesRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t) -> Result<TimelineNodePage> {
            std::string statement = "SELECT ";
            statement += kNodeColumns;
            statement +=
                " FROM oly_cell.lineage_sessions WHERE tenant_id = $1 AND world_id = $2";
            Params params;
            params.add_id(request.scope.tenant);
            params.add_id(request.scope.world);
            int index = 3;
            if (request.parent.has_value()) {
                params.add_id(*request.parent);
                statement += " AND parent_session_id = $" + std::to_string(index++);
            }
            if (request.state.has_value()) {
                switch (*request.state) {
                    case TimelineNodeState::active:
                        statement += " AND sealed_at_ms IS NULL AND sandbox = false";
                        break;
                    case TimelineNodeState::sandbox:
                        statement += " AND sealed_at_ms IS NULL AND sandbox = true";
                        break;
                    case TimelineNodeState::sealed:
                        statement += " AND sealed_at_ms IS NOT NULL";
                        break;
                }
            }
            if (request.after_session.has_value()) {
                params.add_id(*request.after_session);
                statement += " AND session_id > $" + std::to_string(index++);
            }
            statement += " ORDER BY session_id LIMIT $" + std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "session.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            TimelineNodePage page;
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

    Result<TimelineChain> chain(const TimelineChainRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t) -> Result<TimelineChain> {
            // Walk parent links upward from the viewer, bounded by the depth limit. The
            // recursive scan stays inside the requested (tenant, world) scope, and the
            // pure domain re-validates the root -> viewer order before returning it.
            std::string statement =
                "WITH RECURSIVE ancestor AS ("
                " SELECT s.tenant_id, s.world_id, s.session_id, s.parent_session_id, "
                "s.fork_offset, s.canon_session_id, s.committed_seq, s.depth, s.sandbox, "
                "s.sealed_at_ms, s.revision, s.created_at_ms, s.updated_at_ms, 0 AS level"
                " FROM oly_cell.lineage_sessions s"
                " WHERE s.tenant_id = $1 AND s.world_id = $2 AND s.session_id = $3"
                " UNION ALL"
                " SELECT p.tenant_id, p.world_id, p.session_id, p.parent_session_id, "
                "p.fork_offset, p.canon_session_id, p.committed_seq, p.depth, p.sandbox, "
                "p.sealed_at_ms, p.revision, p.created_at_ms, p.updated_at_ms, "
                "ancestor.level + 1"
                " FROM oly_cell.lineage_sessions p"
                " JOIN ancestor ON p.tenant_id = ancestor.tenant_id"
                " AND p.world_id = ancestor.world_id"
                " AND p.session_id = ancestor.parent_session_id"
                " WHERE ancestor.level < 9)"
                " SELECT ";
            statement += kNodeColumns;
            statement += " FROM ancestor ORDER BY level DESC";
            Params params;
            params.add_id(request.scope.tenant);
            params.add_id(request.scope.world);
            params.add_id(request.viewer);
            auto rows = sql.run(statement, params, "session.chain");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            if (available == 0) {
                return unexpected(err("timeline.session_not_found",
                                      "timeline session does not exist"));
            }
            std::vector<TimelineNode> nodes;
            nodes.reserve(static_cast<std::size_t>(available));
            for (int row = 0; row < available; ++row) {
                auto parsed = node_row(rows->get(), row);
                if (!parsed) return unexpected(parsed.error());
                nodes.push_back(std::move(*parsed));
            }
            return build_timeline_chain(request.scope, request.viewer, std::move(nodes));
        });
    }

    Result<TimelineCutpoint> get_cutpoint(const GetTimelineCutpointRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<TimelineCutpoint> {
            return require_present(load_cutpoint(sql, request.scope, request.cut, false, now),
                                   err("timeline.cutpoint_not_found",
                                       "timeline cutpoint does not exist"));
        });
    }

    Result<TimelineCutpointPage> list_cutpoints(
        const ListTimelineCutpointsRequest& request) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Sql sql = session(lease->conn);
        return run_transaction(sql, [&](std::int64_t now) -> Result<TimelineCutpointPage> {
            std::string statement = "SELECT ";
            statement += cutpoint_columns("$3");
            statement += " FROM oly_cell.lineage_cutpoints c WHERE c.tenant_id = $1 "
                         "AND c.world_id = $2";
            Params params;
            params.add_id(request.scope.tenant);
            params.add_id(request.scope.world);
            params.add_i64(now);
            int index = 4;
            if (!request.include_expired) {
                statement +=
                    " AND (c.expires_at_ms IS NULL OR c.expires_at_ms > $3 OR EXISTS ("
                    "SELECT 1 FROM oly_cell.lineage_cut_pins p "
                    "WHERE p.cut_id = c.cut_id AND p.released_at_ms IS NULL "
                    "AND (p.expires_at_ms IS NULL OR p.expires_at_ms > $3)))";
            }
            if (request.session.has_value()) {
                params.add_id(*request.session);
                statement += " AND c.session_id = $" + std::to_string(index++);
            }
            // Keyset cursor on the same (cut_seq DESC, cut_id DESC) ordering: the cursor row
            // is immutable, so its (cut_seq, cut_id) pair is a stable resume point.
            if (request.after_cut.has_value()) {
                auto cursor = load_cutpoint(sql, request.scope, *request.after_cut, false, now);
                if (!cursor) return unexpected(cursor.error());
                if (!*cursor) {
                    return unexpected(err("timeline.invalid_cursor",
                                          "cutpoint cursor does not exist in this scope"));
                }
                params.add_u64((*cursor)->cut_seq);
                const int seq_index = index++;
                params.add_id((*cursor)->cut_id);
                const int cut_index = index++;
                statement += " AND (c.cut_seq, c.cut_id) < ($" + std::to_string(seq_index) +
                             ", $" + std::to_string(cut_index) + ")";
            }
            statement += " ORDER BY c.cut_seq DESC, c.cut_id DESC LIMIT $" +
                         std::to_string(index);
            params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
            auto rows = sql.run(statement, params, "cutpoint.list");
            if (!rows) return unexpected(rows.error());
            const int available = PQntuples(rows->get());
            const int take = std::min<int>(available, static_cast<int>(request.limit));
            TimelineCutpointPage page;
            page.cutpoints.reserve(static_cast<std::size_t>(take));
            for (int row = 0; row < take; ++row) {
                auto parsed = cutpoint_row(rows->get(), row, now);
                if (!parsed) return unexpected(parsed.error());
                page.cutpoints.push_back(std::move(*parsed));
            }
            page.truncated = available > take;
            return page;
        });
    }
};

// ── Public surface ──────────────────────────────────────────────────────────

PostgresTimelineStore::PostgresTimelineStore(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

PostgresTimelineStore::~PostgresTimelineStore() {
    if (impl_) impl_->close_all();
}

Result<std::unique_ptr<PostgresTimelineStore>> PostgresTimelineStore::open(
    PostgresTimelineStoreOptions options) {
    if (!valid_options(options)) {
        return unexpected(err("timeline.invalid_options",
                              "invalid PostgreSQL timeline store options"));
    }
    auto impl = std::make_unique<Impl>(std::move(options));
    impl->connections.resize(static_cast<std::size_t>(impl->options.pool_size), nullptr);
    impl->busy.assign(impl->connections.size(), false);
    PGconn* first = impl->open_connection();
    if (!first) {
        return unexpected(err("timeline.unavailable",
                              "cannot open a PostgreSQL timeline connection"));
    }
    impl->connections[0] = first;
    auto migration = execute_simple(
        first, "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 32");
    const bool migrated = migration && PQntuples(migration->get()) == 1 &&
                          text_at(migration->get(), 0, 0) == "0032_timeline_retention";
    if (!migrated) {
        impl->close_all();
        return unexpected(err("timeline.schema_upgrade_required",
                              "migration 0032_timeline_retention is required"));
    }
    auto tables = execute_simple(
        first,
        "SELECT count(*) FROM (VALUES "
        "('oly_cell.lineage_sessions'), ('oly_cell.lineage_cutpoints'), "
        "('oly_cell.lineage_cut_pins'), ('oly_cell.lineage_commands')) "
        "AS expected(name) WHERE to_regclass(expected.name) IS NOT NULL");
    const bool complete = tables && PQntuples(tables->get()) == 1 &&
                          i64_at(tables->get(), 0, 0) == 4;
    if (!complete) {
        impl->close_all();
        return unexpected(err("timeline.schema_upgrade_required",
                              "the timeline authority tables are incomplete"));
    }
    return std::unique_ptr<PostgresTimelineStore>(
        new PostgresTimelineStore(std::move(impl)));
}

Result<TimelineNodeResult> PostgresTimelineStore::register_root(
    const RegisterTimelineRootRequest& request) {
    auto valid = validate_register_timeline_root_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->register_root(request);
}

Result<TimelineNodeResult> PostgresTimelineStore::advance(
    const AdvanceTimelineRequest& request) {
    auto valid = validate_advance_timeline_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->advance(request);
}

Result<TimelineNodeResult> PostgresTimelineStore::fork(const ForkTimelineRequest& request) {
    auto valid = validate_fork_timeline_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->fork(request);
}

Result<TimelineDiscardResult> PostgresTimelineStore::discard(
    const DiscardTimelineRequest& request) {
    auto valid = validate_discard_timeline_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->discard(request);
}

Result<TimelineNodeResult> PostgresTimelineStore::rollback(
    const RollbackTimelineRequest& request) {
    auto valid = validate_rollback_timeline_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->rollback(request);
}

Result<TimelineCutpointResult> PostgresTimelineStore::create_cutpoint(
    const CreateTimelineCutpointRequest& request) {
    auto valid = validate_create_timeline_cutpoint_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->create_cutpoint(request);
}

Result<TimelineCutpointResult> PostgresTimelineStore::pin_cutpoint(
    const PinTimelineCutpointRequest& request) {
    auto valid = validate_pin_timeline_cutpoint_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->pin_cutpoint(request);
}

Result<TimelineCutpointResult> PostgresTimelineStore::release_cutpoint(
    const ReleaseTimelineCutpointRequest& request) {
    auto valid = validate_release_timeline_cutpoint_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->release_cutpoint(request);
}

Result<ReapTimelineCutpointsResult> PostgresTimelineStore::reap_cutpoints(
    const ReapTimelineCutpointsRequest& request) {
    auto valid = validate_reap_timeline_cutpoints_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->reap_cutpoints(request);
}

Result<TimelineNode> PostgresTimelineStore::get_node(
    const GetTimelineNodeRequest& request) {
    auto valid = validate_read_scope(request.scope, request.reader);
    if (!valid) return unexpected(valid.error());
    auto session = validate_timeline_session(request.session);
    if (!session) return unexpected(session.error());
    return impl_->get_node(request);
}

Result<TimelineNodePage> PostgresTimelineStore::list_nodes(
    const ListTimelineNodesRequest& request) {
    auto valid = validate_list_timeline_nodes_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_nodes(request);
}

Result<TimelineChain> PostgresTimelineStore::chain(const TimelineChainRequest& request) {
    auto valid = validate_read_scope(request.scope, request.reader);
    if (!valid) return unexpected(valid.error());
    auto viewer = validate_timeline_session(request.viewer);
    if (!viewer) return unexpected(viewer.error());
    return impl_->chain(request);
}

Result<TimelineCutpoint> PostgresTimelineStore::get_cutpoint(
    const GetTimelineCutpointRequest& request) {
    auto valid = validate_read_scope(request.scope, request.reader);
    if (!valid) return unexpected(valid.error());
    if (request.cut.is_nil()) {
        return unexpected(err("timeline.invalid_cutpoint", "cutpoint is required"));
    }
    return impl_->get_cutpoint(request);
}

Result<TimelineCutpointPage> PostgresTimelineStore::list_cutpoints(
    const ListTimelineCutpointsRequest& request) {
    auto valid = validate_list_timeline_cutpoints_request(request);
    if (!valid) return unexpected(valid.error());
    return impl_->list_cutpoints(request);
}

} // namespace oly::timeline_pg
