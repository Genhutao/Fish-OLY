// OLY · cell_pg: libpq-native short transactions for the CellStore port.
//
// Safety posture:
//  * Every public operation owns one connection and one explicit BEGIN/COMMIT.
//  * Write transactions lock partition (SHARE) -> stream head (UPDATE) -> receipt
//    (UPDATE) -> quota accounts (sorted) -> tasks/outbox, matching schema §adapter
//    protocol. All ACL/lifecycle/quota decisions are rechecked under those locks.
//  * COMMIT is the only place where an outcome is declared. A server ERROR reply
//    proves rollback (NotCommitted); a timeout/disconnect/unknown reply proves
//    nothing and becomes UnknownCommit. Evidence is always local_flush.

#include "oly/cell_pg/postgres_store.hpp"
#include "oly/cell/commit_batch_codec.hpp"
#include "oly/pg/libpq.hpp"
#include "oly/core/hash.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#else
#include <poll.h>
#endif

#include <libpq-fe.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace oly::cell {
namespace {

constexpr std::uint64_t permission_bit_63 = 1ull << 63;
// Disclosure policy: read history/receipts requires the service read bit, not merely a
// non-zero membership mask. Write/manage-only ACLs must not unlock history or receipts.
constexpr std::uint64_t cell_read_permission = 1ull << 0;
constexpr std::size_t max_canonical_input_bytes = 1024 * 1024;
constexpr std::uint32_t max_history_events = 4096;
constexpr std::uint32_t max_history_bytes = 16u * 1024u * 1024u;
constexpr std::size_t history_fact_overhead = 128;

// Small RAII wrapper that converts implicitly to PGresult* so row-inspection helpers
// remain terse while ownership stays with this translation unit.
using pg::PgResult;

bool tuples_or_command(PGresult* result) {
    const auto status = PQresultStatus(result);
    return status == PGRES_TUPLES_OK || status == PGRES_COMMAND_OK;
}

bool is_class_08(std::string_view sqlstate) {
    return sqlstate.size() >= 2 && sqlstate.substr(0, 2) == "08";
}

bool is_cancel_or_shutdown(std::string_view sqlstate) {
    return sqlstate == "57014" || sqlstate == "57015" || sqlstate == "57P01" ||
           sqlstate == "57P02" || sqlstate == "57P03" || sqlstate == "57P04";
}

std::string primary_message(const PGresult* result) {
    const char* primary = PQresultErrorField(result, PG_DIAG_MESSAGE_PRIMARY);
    if (primary && *primary) return std::string(primary);
    const char* whole = PQresultErrorMessage(result);
    return whole ? std::string(whole) : std::string{};
}

std::string diagnostic_suffix(const PGresult* result) {
    std::string suffix;
    const auto add = [&](const char* name, int field) {
        const char* value = PQresultErrorField(result, field);
        if (!value || !*value) return;
        if (!suffix.empty()) suffix.push_back(' ');
        suffix += name;
        suffix.push_back('=');
        suffix += value;
    };
    add("constraint", PG_DIAG_CONSTRAINT_NAME);
    add("schema", PG_DIAG_SCHEMA_NAME);
    add("table", PG_DIAG_TABLE_NAME);
    add("column", PG_DIAG_COLUMN_NAME);
    add("datatype", PG_DIAG_DATATYPE_NAME);
    add("position", PG_DIAG_STATEMENT_POSITION);
    return suffix;
}

Error pg_error(const PGresult* result) {
    const char* state_field = PQresultErrorField(result, PG_DIAG_SQLSTATE);
    const std::string state = state_field ? state_field : std::string{};
    std::string message = primary_message(result);

    std::string code = "cell.storage_error";
    if (state == "40001") {
        if (message == "cell.stale_owner" || message == "cell.version_conflict") {
            code = message;
        } else {
            code = "cell.serialization_failure";
        }
    } else if (state == "40P01") {
        code = "cell.deadlock_detected";
    } else if (state == "42501") {
        code = "cell.permission_denied";
    } else if (state == "57014" || state == "57015") {
        code = "cell.timeout";
    } else if (is_class_08(state)) {
        code = "cell.connection_lost";
    } else if (state == "57P01" || state == "57P02" || state == "57P03" || state == "57P04") {
        code = "cell.storage_unavailable";
    } else if (state == "23505") {
        code = "cell.constraint_violation";
        if (message.find("world_grants_pkey") != std::string::npos) {
            code = "world.grant_exists";
        } else if (message.find("world_owners_pkey") != std::string::npos) {
            code = "world.owner_exists";
        } else if (message.find("world_roles_pkey") != std::string::npos) {
            code = "world.role_revision_conflict";
        } else if (message.find("worlds_pkey") != std::string::npos) {
            code = "world.exists";
        } else if (message.find("scenes_pkey") != std::string::npos) {
            code = "scene.exists";
        } else if (message.find("scene_visitor_grants_pkey") != std::string::npos) {
            code = "scene.visitor_exists";
        } else if (message.find("scene_participants_pkey") != std::string::npos) {
            code = "scene.participant_exists";
        } else if (message.find("scene_presence_pkey") != std::string::npos) {
            code = "scene.presence_exists";
        } else if (message.find("scene_messages_") != std::string::npos) {
            code = "scene.identity_conflict";
        }
    } else if (state == "23503" || state == "23514" || state == "23502") {
        code = "cell.constraint_violation";
    } else if (state == "42P01" || state == "3F000") {
        code = "cell.schema_missing";
    } else if (state == "25006") {
        code = "cell.read_only";
    } else if (state == "22001" || state == "22003" || state == "22P02") {
        code = "cell.invalid_value";
    } else if (state == "P0001") {
        if (message.rfind("cell.", 0) == 0 || message.rfind("world.", 0) == 0 ||
            message.rfind("scene.", 0) == 0) {
            code = message;
        } else if (message == "invalid issuer generation/window") {
            code = "cell.invalid_issuer_window";
        } else if (message == "new stream must start at sequence zero" ||
                   message == "immutable stream identity") {
            code = "cell.stream_invariant";
        } else if (message == "invalid stream revision" || message == "state revision required" ||
                   message == "policy revision required" || message == "ACL identity immutable and revision must advance" ||
                   message == "ACL and head revision must commit together") {
            code = "cell.version_conflict";
        } else if (message == "noncontiguous fact append") {
            code = "cell.fact_noncontiguous";
        } else if (message == "fact not installed in stream head") {
            code = "cell.fact_head_conflict";
        } else if (message == "fact and committed result must install atomically") {
            code = "cell.fact_receipt_mismatch";
        } else if (message == "facts immutable; archival/retention requires a later migration") {
            code = "cell.fact_immutable";
        } else if (message == "reserve before settlement" || message == "explicit bounded usage required" ||
                   message == "immutable or already settled ticket") {
            code = "cell.invalid_settlement";
        } else if (message == "receipt retained") {
            code = "cell.receipt_retained";
        } else if (message == "unresolved command dependencies") {
            code = "cell.receipt_blocked";
        } else if (message == "possibly dispatched attempt requires reconciliation") {
            code = "cell.reconciliation_required";
        } else {
            code = "cell.invariant_violation";
        }
    }

    std::string detail;
    if (!state.empty()) detail = "sqlstate=" + state;
    const std::string extra = diagnostic_suffix(result);
    if (!extra.empty()) {
        if (!detail.empty()) detail.push_back(' ');
        detail += extra;
    }
    if (!detail.empty()) {
        if (!message.empty()) message.push_back(' ');
        message += "[" + detail + "]";
    }
    return Error{std::move(code), std::move(message)};
}

struct PgConn {
    PGconn* raw{};
    std::string instance;
    bool dispatch_authorization{};
    bool synchronous_genesis{};
    int query_timeout_ms{30000};
    bool unusable{};
    bool world_schema_checked{};
    bool world_schema_ready{};

    ~PgConn() {
        if (raw) PQfinish(raw);
    }
};

using PgClock = std::chrono::steady_clock;
using PgDeadline = PgClock::time_point;

// libpq owns the socket. Re-read it on every wait: connect polling can replace it.
Result<void> wait_socket(PGconn* conn, bool write, PgDeadline deadline) {
    for (;;) {
        const auto now = PgClock::now();
        if (now >= deadline) return unexpected(err("cell.timeout", "PostgreSQL client deadline exceeded"));
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
        const int timeout = static_cast<int>(std::min<std::int64_t>(remaining, std::numeric_limits<int>::max()));
        const int socket = PQsocket(conn);
        if (socket < 0) return unexpected(err("cell.connection_lost", "PostgreSQL socket unavailable"));
#ifdef _WIN32
        WSAPOLLFD descriptor{};
        descriptor.fd = static_cast<SOCKET>(socket);
        descriptor.events = static_cast<SHORT>(POLLRDNORM | (write ? POLLWRNORM : 0));
        const int ready = WSAPoll(&descriptor, 1, timeout);
        const bool interrupted = ready == SOCKET_ERROR && WSAGetLastError() == WSAEINTR;
#else
        pollfd descriptor{};
        descriptor.fd = socket;
        descriptor.events = static_cast<short>(POLLIN | (write ? POLLOUT : 0));
        const int ready = poll(&descriptor, 1, timeout);
        const bool interrupted = ready < 0 && errno == EINTR;
#endif
        if (interrupted || ready == 0) continue; // Recompute the absolute budget.
        if (ready < 0 || (descriptor.revents & POLLNVAL)) {
            return unexpected(err("cell.connection_lost", "PostgreSQL socket wait failed"));
        }
        // Even HUP/ERR can accompany a complete reply. Let libpq consume it first.
        return {};
    }
}

Error connection_error(PGconn* conn) {
    const char* message = PQerrorMessage(conn);
    return err("cell.connection_lost", message ? message : "PostgreSQL connection lost");
}

// Preserve server ERROR results until the caller classifies them. Only transport/protocol
// failures poison the connection; a drained SQL error is still safe for bounded ROLLBACK.
Result<PgResult> receive_query(PgConn& conn, PgDeadline deadline) {
    PgResult result;
    const auto fail = [&](Error failure) -> Result<PgResult> {
        conn.unusable = true;
        return unexpected(std::move(failure));
    };
    for (;;) {
        if (PgClock::now() >= deadline) {
            return fail(err("cell.timeout", "PostgreSQL client query deadline exceeded"));
        }
        const int pending = PQflush(conn.raw);
        if (pending < 0 || !PQconsumeInput(conn.raw)) return fail(connection_error(conn.raw));
        if (pending == 0 && !PQisBusy(conn.raw)) {
            PGresult* raw = PQgetResult(conn.raw);
            if (!raw) {
                if (!result.get() || PQstatus(conn.raw) != CONNECTION_OK) {
                    return fail(connection_error(conn.raw));
                }
                return result;
            }
            PgResult next(raw);
            const auto status = PQresultStatus(raw);
            if (result.get() || (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK &&
                                 status != PGRES_FATAL_ERROR)) {
                return fail(err("cell.storage_error", "unexpected PostgreSQL query result"));
            }
            result = std::move(next);
            continue; // Check busy/deadline again, including the final ReadyForQuery.
        }
        auto ready = wait_socket(conn.raw, pending != 0, deadline);
        if (!ready) return fail(ready.error());
    }
}

template<class Send>
Result<PgResult> send_query(PgConn& conn, Send send, bool* send_attempted = nullptr) {
    const auto deadline = PgClock::now() + std::chrono::milliseconds(conn.query_timeout_ms);
    if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) {
        return unexpected(connection_error(conn.raw));
    }
    if (PgClock::now() >= deadline) {
        return unexpected(err("cell.timeout", "PostgreSQL client query deadline exceeded before send"));
    }
    // A failed PQsend call does not prove that no bytes reached the server.
    if (send_attempted) *send_attempted = true;
    if (!send()) {
        conn.unusable = true;
        return unexpected(connection_error(conn.raw));
    }
    return receive_query(conn, deadline);
}

Result<PgResult> simple_query(PgConn& conn, const char* sql) {
    auto result = send_query(conn, [&] { return PQsendQuery(conn.raw, sql); });
    if (!result) return unexpected(result.error());
    if (!tuples_or_command(result->get())) return unexpected(pg_error(result->get()));
    return std::move(*result);
}

using pg::Params;

Result<PgResult> exec_params(PgConn& conn, const char* sql, const Params& params) {
    auto result = send_query(conn, [&] {
        return PQsendQueryParams(conn.raw, sql, params.size(), nullptr, params.data(), nullptr,
                                 nullptr, 0);
    });
    if (!result) return unexpected(result.error());
    if (!tuples_or_command(result->get())) return unexpected(pg_error(result->get()));
    return std::move(*result);
}

// Admission task insertion distinguishes a duplicate task id from generic constraint
// failures without returning server SQL/statement text. The tasks table has two unique
// scopes (tenant+task and tenant+stream+task); both mean the trusted task id is taken.
Result<PgResult> exec_task_admission_insert(PgConn& conn, const char* sql, const Params& params) {
    auto result = send_query(conn, [&] {
        return PQsendQueryParams(conn.raw, sql, params.size(), nullptr, params.data(), nullptr,
                                 nullptr, 0);
    });
    if (!result) return unexpected(result.error());
    if (!tuples_or_command(result->get())) {
        const char* state_field = PQresultErrorField(result->get(), PG_DIAG_SQLSTATE);
        const std::string_view state = state_field ? std::string_view{state_field} : std::string_view{};
        if (state == "23505") {
            return unexpected(err("cell.task_conflict", "task id is already used by another origin"));
        }
        return unexpected(pg_error(result->get()));
    }
    return std::move(*result);
}

std::string text_at(const PGresult* result, int row, int column) {
    return std::string(PQgetvalue(result, row, column),
                       static_cast<std::size_t>(PQgetlength(result, row, column)));
}

Result<std::vector<std::byte>> bytea_at(const PGresult* result, int row, int column) {
    if (PQgetisnull(result, row, column)) {
        return unexpected(err("cell.storage_corrupt", "unexpected NULL bytea column"));
    }
    const std::string text = text_at(result, row, column);
    if (text.empty()) return std::vector<std::byte>{};
    if (text.size() < 2 || text[0] != '\\' || (text[1] != 'x' && text[1] != 'X')) {
        return unexpected(err("cell.storage_corrupt", "bytea_output is not hex"));
    }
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
        if (high < 0 || low < 0) {
            return unexpected(err("cell.storage_corrupt", "invalid hex bytea"));

        }
        bytes.push_back(static_cast<std::byte>((high << 4) | low));
    }
    return bytes;
}

template <typename Id>
Result<Id> id_at(const PGresult* result, int row, int column) {
    auto bytes = bytea_at(result, row, column);
    if (!bytes) return unexpected(bytes.error());
    if (bytes->size() != 16) {
        return unexpected(err("cell.storage_corrupt", "entity id is not 16 bytes"));
    }
    Ulid::Bytes id{};
    std::copy(bytes->begin(), bytes->end(), id.begin());
    return Id::from_bytes(id);
}

Result<ContentId> content_at(const PGresult* result, int row, int column) {
    auto bytes = bytea_at(result, row, column);
    if (!bytes) return unexpected(bytes.error());
    if (bytes->size() != 32) {
        return unexpected(err("cell.storage_corrupt", "digest is not 32 bytes"));
    }
    std::array<std::byte, 32> digest{};
    std::copy(bytes->begin(), bytes->end(), digest.begin());
    return ContentId::from_bytes(digest);
}

Result<std::int64_t> i64_at(const PGresult* result, int row, int column) {
    if (PQgetisnull(result, row, column)) {
        return unexpected(err("cell.storage_corrupt", "unexpected NULL integer column"));
    }
    const std::string text = text_at(result, row, column);
    std::int64_t value = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto parsed = std::from_chars(begin, end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
        return unexpected(err("cell.storage_corrupt", "invalid bigint column"));
    }
    return value;
}

Result<std::optional<std::int64_t>> optional_i64_at(const PGresult* result, int row, int column) {
    if (PQgetisnull(result, row, column)) return std::optional<std::int64_t>{};
    auto value = i64_at(result, row, column);
    if (!value) return unexpected(value.error());
    return std::optional<std::int64_t>{*value};
}

Result<bool> bool_at(const PGresult* result, int row, int column) {
    if (PQgetisnull(result, row, column)) {
        return unexpected(err("cell.storage_corrupt", "unexpected NULL boolean column"));
    }
    const std::string text = text_at(result, row, column);
    if (text == "t" || text == "true" || text == "1") return true;
    if (text == "f" || text == "false" || text == "0") return false;
    return unexpected(err("cell.storage_corrupt", "invalid boolean column"));
}

std::optional<CommandState> command_state_from(std::string_view text) {
    if (text == "accepted") return CommandState::accepted;
    if (text == "running") return CommandState::running;
    if (text == "committed") return CommandState::committed;
    if (text == "denied") return CommandState::denied;
    if (text == "cancelled") return CommandState::cancelled;
    if (text == "failed") return CommandState::failed;
    return std::nullopt;
}
std::optional<TaskState> task_state_from(std::string_view text) {
    if (text == "ready") return TaskState::ready;
    if (text == "claimed") return TaskState::claimed;
    if (text == "dispatching") return TaskState::dispatching;
    if (text == "result") return TaskState::result;
    if (text == "unknown") return TaskState::unknown;
    if (text == "terminal") return TaskState::terminal;
    return std::nullopt;
}
std::optional<Lifecycle> lifecycle_from(std::string_view text) {
    if (text == "active") return Lifecycle::active;
    if (text == "frozen") return Lifecycle::frozen;
    if (text == "archived") return Lifecycle::archived;
    return std::nullopt;
}
std::optional<PartitionPhase> partition_phase_from(std::string_view text) {
    if (text == "active") return PartitionPhase::active;
    if (text == "sealed") return PartitionPhase::sealed;
    if (text == "copying") return PartitionPhase::copying;
    if (text == "retired") return PartitionPhase::retired;
    return std::nullopt;
}
const char* text_of(CommandState state) {
    switch (state) {
    case CommandState::accepted: return "accepted";
    case CommandState::running: return "running";
    case CommandState::committed: return "committed";
    case CommandState::denied: return "denied";
    case CommandState::cancelled: return "cancelled";
    case CommandState::failed: return "failed";
    }
    return "failed";
}
const char* text_of(Lifecycle lifecycle) {
    switch (lifecycle) {
    case Lifecycle::active: return "active";
    case Lifecycle::frozen: return "frozen";
    case Lifecycle::archived: return "archived";
    }
    return "archived";
}
const char* text_of(ReservationState state) {
    switch (state) {
    case ReservationState::reserved: return "reserved";
    case ReservationState::settled: return "settled";
    case ReservationState::released: return "released";
    }
    return "released";
}

bool valid_action(std::string_view action) {
    if (action.empty() || action.size() > 128) return false;
    for (const char c : action) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        if (!ok) return false;
    }
    return true;
}

Result<void> validate_identity_shape(const CommandIdentity& identity) {
    const auto& key = identity.key;
    if (key.resource.tenant.is_nil() || key.resource.stream.is_nil() || key.principal.is_nil() ||
        key.command.is_nil() || !valid_action(key.action) ||
        identity.format != command_identity_version ||
        identity.issuer_generation.value <= 0 || identity.issued_at.value < 0 ||
        identity.admission_until <= identity.issued_at || identity.authentication.is_nil()) {
        return unexpected(err("cell.invalid_command"));
    }
    return {};
}

Result<void> check_required_permissions(std::uint64_t required) {
    if (required == 0 || (required & permission_bit_63) != 0) {
        return unexpected(err("cell.permission_denied", "invalid required permission mask"));
    }
    return {};
}

Result<void> check_permissions(std::uint64_t actual, std::uint64_t required) {
    if ((actual & required) != required) {
        return unexpected(err("cell.permission_denied"));
    }
    return {};
}

void notice_noop(void*, const char*) {}

Result<std::string> read_instance_identifier(PgConn& conn) {
    auto cluster = simple_query(conn, "SELECT NULLIF(current_setting('cluster_name', true), '')");
    if (!cluster && conn.unusable) return unexpected(cluster.error());
    if (cluster && PQntuples(*cluster) == 1 && !PQgetisnull(cluster->get(), 0, 0)) {
        const std::string name = text_at(cluster->get(), 0, 0);
        if (std::any_of(name.begin(), name.end(), [](char c) { return c != ' ' && c != '\t'; })) {
            return "cluster_name/" + name;
        }
    }
    auto system = simple_query(conn, "SELECT system_identifier::text FROM pg_control_system()");
    if (!system && conn.unusable) return unexpected(system.error());
    if (system && PQntuples(*system) == 1 && !PQgetisnull(system->get(), 0, 0)) {
        const std::string identifier = text_at(system->get(), 0, 0);
        if (!identifier.empty()) return "system_identifier/" + identifier;
    }
    // Explicitly degraded: still a real database instance, but no stable public identifier
    // was readable. Never upgrade this to replica/HA evidence.
    return "degraded/instance-identifier-unavailable";
}

Result<void> require_admission_schema(PgConn& conn) {
    auto quota = simple_query(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=12 "
        "AND candidate='0012_admission_quota') AND EXISTS ("
        "SELECT 1 FROM pg_trigger WHERE tgrelid=to_regclass('oly_cell.admission_accounts') "
        "AND tgname='admission_account_guard' AND tgenabled IN ('O','A')) AND EXISTS ("
        "SELECT 1 FROM pg_attribute WHERE attrelid=to_regclass('oly_cell.receipts') "
        "AND attname='admission_metered' AND atttypid='boolean'::regtype AND NOT attisdropped) AND "
        "(SELECT count(*) FROM pg_trigger WHERE tgrelid=to_regclass('oly_cell.receipts') "
        "AND tgname IN ('receipt_admission_marker','receipt_admission_account') "
        "AND tgenabled IN ('O','A'))=2");
    if (!quota) return unexpected(quota.error());
    auto ready = bool_at(quota->get(), 0, 0);
    if (!ready) return unexpected(ready.error());
    if (!*ready) return unexpected(err("cell.schema_upgrade_required", "admission quota requires migration 0012"));
    return {};
}

Result<std::unique_ptr<PgConn>> make_connection(const PostgresStoreOptions& options) {
    const std::string timeout = std::to_string(std::max(1, options.connect_timeout_seconds));
    const char* keys[] = {"dbname", "connect_timeout", "application_name", "client_encoding", nullptr};
    const char* values[] = {options.connection_string.c_str(), timeout.c_str(), "oly-cell-pg", "UTF8",
                            nullptr};
    // PQconnectStartParams can resolve DNS synchronously. Use hostaddr when DNS must
    // be excluded; the monotonic budget below bounds libpq's socket handshake polling.
    const auto deadline = PgClock::now() +
                          std::chrono::seconds(std::max(1, options.connect_timeout_seconds));
    auto connection = std::make_unique<PgConn>();
    connection->query_timeout_ms = options.client_query_timeout_ms;
    connection->raw = PQconnectStartParams(keys, values, 1);
    PGconn* raw = connection->raw;
    if (!raw) return unexpected(err("cell.connect_failed", "out of memory"));
    for (;;) {
        if (PgClock::now() >= deadline) {
            return unexpected(err("cell.connect_failed", "PostgreSQL client connect deadline exceeded"));
        }
        const auto status = PQconnectPoll(raw);
        if (status == PGRES_POLLING_OK) break;
        if (status == PGRES_POLLING_FAILED) {
            return unexpected(err("cell.connect_failed", PQerrorMessage(raw)));
        }
        if (status == PGRES_POLLING_ACTIVE) continue;
        auto ready = wait_socket(raw, status == PGRES_POLLING_WRITING, deadline);
        if (!ready) return unexpected(err("cell.connect_failed", ready.error().message));
    }
    if (PQsetnonblocking(raw, 1) != 0) {
        return unexpected(err("cell.connect_failed", PQerrorMessage(raw)));
    }
    PQsetNoticeProcessor(raw, notice_noop, nullptr);
    if (PQserverVersion(raw) < 170000) {
        Error failure = err("cell.unsupported_server", "PostgreSQL 17+ required");
        connection.reset();
        return unexpected(std::move(failure));
    }
    auto instance = read_instance_identifier(*connection);
    if (!instance) return unexpected(instance.error());
    connection->instance = std::move(*instance);
    if (options.verify_schema) {
        auto schema = simple_query(*connection,
            "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 1");
        if (!schema) {
            Error failure = err("cell.schema_missing", schema.error().message);
            connection.reset();
            return unexpected(std::move(failure));
        }
        if (PQntuples(*schema) != 1) {
            Error failure = err("cell.schema_missing", "schema_migrations row 1 missing");
            connection.reset();
            return unexpected(std::move(failure));
        }
        if (text_at(schema->get(), 0, 0) != cell_schema_candidate) {
            Error failure = err("cell.schema_missing", "schema candidate mismatch");
            connection.reset();
            return unexpected(std::move(failure));
        }
    }
    auto capability = simple_query(*connection,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 3 "
        "AND candidate = '0003_dispatch_authorization') AND EXISTS ("
        "SELECT 1 FROM pg_attribute WHERE attrelid = 'oly_cell.receipts'::regclass "
        "AND attname = 'required_permissions' AND NOT attisdropped), "
        "EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=13 "
        "AND candidate='0013_synchronous_genesis')");
    if (!capability) return unexpected(capability.error());
    auto dispatch_authorization = bool_at(capability->get(), 0, 0);
    if (!dispatch_authorization) return unexpected(dispatch_authorization.error());
    connection->dispatch_authorization = *dispatch_authorization;
    auto synchronous = bool_at(capability->get(), 0, 1);
    if (!synchronous) return unexpected(synchronous.error());
    connection->synchronous_genesis = *synchronous;
    if (options.require_admission_quota) {
        auto quota = require_admission_schema(*connection);
        if (!quota) return unexpected(quota.error());
    }
    return connection;
}

void abort_transaction(PgConn& conn) {
    // Never send cleanup on a timed-out/partially drained protocol. Closing the socket
    // rolls back an uncommitted transaction without waiting for another server reply.
    if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) {
        conn.unusable = true;
        return;
    }
    auto result = simple_query(conn, "ROLLBACK");
    if (!result || PQtransactionStatus(conn.raw) != PQTRANS_IDLE) conn.unusable = true;
}

Result<void> begin_transaction(PgConn& conn, const PostgresStoreOptions& options, bool read_only) {
    auto begin = simple_query(conn, read_only ? "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY" : "BEGIN");
    if (!begin) return unexpected(begin.error());
    auto bytea = simple_query(conn, "SET LOCAL bytea_output = 'hex'");
    if (!bytea) return unexpected(bytea.error());
    if (!read_only) {
        // Do not silently downgrade a primary configured for remote_write/remote_apply.
        // Only off/local (which do not guarantee a local WAL flush) are upgraded to on.
        auto mode_query = simple_query(conn, "SHOW synchronous_commit");
        if (!mode_query) return unexpected(mode_query.error());
        const std::string mode =
            PQntuples(*mode_query) == 1 ? text_at(mode_query->get(), 0, 0) : std::string{};
        if (mode.empty() || mode == "off" || mode == "local") {
            auto synchronous = simple_query(conn, "SET LOCAL synchronous_commit = on");
            if (!synchronous) return unexpected(synchronous.error());
        }
    }
    if (options.statement_timeout_ms > 0) {
        const std::string sql =
            "SET LOCAL statement_timeout = " + std::to_string(options.statement_timeout_ms);
        auto timeout = simple_query(conn, sql.c_str());
        if (!timeout) return unexpected(timeout.error());
    }
    if (options.lock_timeout_ms > 0) {
        const std::string sql = "SET LOCAL lock_timeout = " + std::to_string(options.lock_timeout_ms);
        auto timeout = simple_query(conn, sql.c_str());
        if (!timeout) return unexpected(timeout.error());
    }
    return {};
}

Result<void> finish_read_transaction(PgConn& conn) {
    auto commit = simple_query(conn, "COMMIT");
    if (!commit) return unexpected(commit.error());
    if (std::string_view(PQcmdStatus(commit->get())) != "COMMIT") {
        conn.unusable = true;
        return unexpected(err("cell.transaction_rolled_back", "read COMMIT returned an unexpected command tag"));
    }
    return {};
}

struct CommitAttempt {
    PgCommitObservation observation{PgCommitObservation::unknown};
    Error error;
    bool drop_connection{};
};

// COMMIT is special: only a successful COMMIT reply is confirmation. Any ERROR reply
// from a healthy, idle connection proves the transaction was rolled back. Anything else
// (lost connection, cancel/timeout, malformed reply) is unknown, never failure.
CommitAttempt try_commit(PgConn& conn) {
    bool send_attempted = false;
    auto reply = send_query(conn, [&] { return PQsendQuery(conn.raw, "COMMIT"); }, &send_attempted);
    if (!reply) {
        Error failure = reply.error();
        if (!send_attempted) {
            // No COMMIT was attempted; closing this transaction cannot commit it.
            conn.unusable = true;
            return {PgCommitObservation::not_committed, std::move(failure), true};
        }
        failure.code = "cell.commit_unknown";
        return {PgCommitObservation::unknown, std::move(failure), true};
    }
    PGresult* raw = reply->get();
    const auto status = PQresultStatus(raw);
    const bool healthy = PQstatus(conn.raw) == CONNECTION_OK;
    const bool idle = PQtransactionStatus(conn.raw) == PQTRANS_IDLE;
    const char* state_field = PQresultErrorField(raw, PG_DIAG_SQLSTATE);
    const std::string sqlstate = state_field ? state_field : std::string{};
    const std::string_view tag = PQcmdStatus(raw);

    // COMMIT in an aborted transaction can succeed as a command but report ROLLBACK.
    if (status == PGRES_COMMAND_OK && tag == "ROLLBACK" && healthy && idle) {
        return {PgCommitObservation::not_committed,
                err("cell.transaction_rolled_back", "COMMIT returned ROLLBACK"), false};
    }
    PgCommitReplyKind kind = PgCommitReplyKind::unexpected_status;
    if (status == PGRES_COMMAND_OK && tag == "COMMIT") kind = PgCommitReplyKind::command_ok;
    else if (status == PGRES_FATAL_ERROR) kind = PgCommitReplyKind::server_error;

    const auto observation = classify_pg_commit_reply(kind, healthy, idle, sqlstate);
    if (observation == PgCommitObservation::confirmed) {
        return {observation, {}, false};
    }
    if (observation == PgCommitObservation::not_committed) {
        return {observation, pg_error(raw), false};
    }
    Error failure = status == PGRES_FATAL_ERROR
                        ? pg_error(raw)
                        : err("cell.commit_unknown", "unexpected COMMIT status or command tag");
    failure.code = "cell.commit_unknown";
    conn.unusable = true;
    return {observation, std::move(failure), true};
}

Result<CommitEvidence> collect_evidence(PgConn& conn, const std::string& instance,
                                        std::uint64_t role_generation) {
    auto position = simple_query(conn, "SELECT pg_current_wal_flush_lsn()::text");
    if (!position) return unexpected(position.error());
    if (PQntuples(*position) != 1 || PQgetisnull(position->get(), 0, 0)) {
        return unexpected(err("cell.wal_position_unavailable", "pg_current_wal_flush_lsn is NULL"));
    }
    std::string commit_position = text_at(position->get(), 0, 0);
    if (commit_position.empty()) {
        return unexpected(err("cell.wal_position_unavailable", "pg_current_wal_flush_lsn is empty"));
    }
    return CommitEvidence{Durability::local_flush, instance,
                          Generation{static_cast<std::int64_t>(role_generation)},
                          std::move(commit_position)};
}

struct ReceiptRow {
    Receipt receipt;
    std::int32_t partition_id{};
};

constexpr const char* kReceiptColumns =
    "tenant_id, principal_id, stream_id, action, command_id, partition_id, "
    "identity_version, issuer_generation, issued_at_ms, admission_until_ms, "
    "identity_authentication, digest_version, request_digest, state::text, "
    "accepted_at_ms, execution_deadline_ms, terminal_at_ms, retain_until_ms, "
    "result_head_seq, result_state_revision, result_policy_revision, "
    "result_acl_revision, result_code, result, reconciliation_pending";

std::string receipt_select_sql(bool for_update) {
    std::string sql = "SELECT ";
    sql += kReceiptColumns;
    sql += " FROM oly_cell.receipts WHERE tenant_id = $1 AND principal_id = $2 "
           "AND stream_id = $3 AND action = $4 AND command_id = $5";
    if (for_update) sql += " FOR UPDATE";
    return sql;
}

Result<ReceiptRow> receipt_from_row(const PGresult* result, int row) {
    ReceiptRow out;
    auto tenant = id_at<TenantId>(result, row, 0);
    auto principal = id_at<PrincipalId>(result, row, 1);
    auto stream = id_at<StreamId>(result, row, 2);
    auto command = id_at<CommandId>(result, row, 4);
    auto authentication = content_at(result, row, 10);
    auto digest = content_at(result, row, 12);
    auto state = command_state_from(text_at(result, row, 13));
    auto accepted = i64_at(result, row, 14);
    auto deadline = optional_i64_at(result, row, 15);
    auto terminal = optional_i64_at(result, row, 16);
    auto retain = optional_i64_at(result, row, 17);
    auto result_head = optional_i64_at(result, row, 18);
    auto result_state = optional_i64_at(result, row, 19);
    auto result_policy = optional_i64_at(result, row, 20);
    auto result_acl = optional_i64_at(result, row, 21);
    auto reconciliation = bool_at(result, row, 24);
    const std::string result_code = text_at(result, row, 22);
    auto result_bytes = bytea_at(result, row, 23);
    auto partition = i64_at(result, row, 5);
    auto identity_version = i64_at(result, row, 6);
    auto issuer_generation = i64_at(result, row, 7);
    auto issued_at = i64_at(result, row, 8);
    auto admission_until = i64_at(result, row, 9);
    auto digest_version = i64_at(result, row, 11);

    if (!tenant) return unexpected(tenant.error());
    if (!principal) return unexpected(principal.error());
    if (!stream) return unexpected(stream.error());
    if (!command) return unexpected(command.error());
    if (!authentication) return unexpected(authentication.error());
    if (!digest) return unexpected(digest.error());
    if (!state) return unexpected(err("cell.storage_corrupt", "unknown command state"));
    if (!accepted) return unexpected(accepted.error());
    if (!deadline) return unexpected(deadline.error());
    if (!terminal) return unexpected(terminal.error());
    if (!retain) return unexpected(retain.error());
    if (!result_head) return unexpected(result_head.error());
    if (!result_state) return unexpected(result_state.error());
    if (!result_policy) return unexpected(result_policy.error());
    if (!result_acl) return unexpected(result_acl.error());
    if (!reconciliation) return unexpected(reconciliation.error());
    if (!result_bytes) return unexpected(result_bytes.error());
    if (!partition) return unexpected(partition.error());
    if (!identity_version) return unexpected(identity_version.error());
    if (!issuer_generation) return unexpected(issuer_generation.error());
    if (!issued_at) return unexpected(issued_at.error());
    if (!admission_until) return unexpected(admission_until.error());
    if (!digest_version) return unexpected(digest_version.error());

    out.receipt.identity.format = static_cast<std::uint32_t>(*identity_version);
    out.receipt.identity.key.resource = {*tenant, *stream};
    out.receipt.identity.key.principal = *principal;
    out.receipt.identity.key.action = text_at(result, row, 3);
    out.receipt.identity.key.command = *command;
    out.receipt.identity.issuer_generation = Generation{*issuer_generation};
    out.receipt.identity.issued_at = UnixMillis{*issued_at};
    out.receipt.identity.admission_until = UnixMillis{*admission_until};
    out.receipt.identity.authentication = *authentication;
    out.receipt.digest.version = static_cast<std::uint32_t>(*digest_version);
    out.receipt.digest.hash = *digest;
    out.receipt.state = *state;
    out.receipt.accepted_at = UnixMillis{*accepted};
    if (*deadline) out.receipt.execution_deadline = UnixMillis{**deadline};
    if (*terminal) out.receipt.terminal_at = UnixMillis{**terminal};
    if (*retain) out.receipt.retain_until = UnixMillis{**retain};
    const bool any_version = *result_head || *result_state || *result_policy || *result_acl;
    const bool all_version = *result_head && *result_state && *result_policy && *result_acl;
    if (any_version && !all_version) {
        return unexpected(err("cell.storage_corrupt", "partial result version"));
    }
    if (all_version) {
        out.receipt.result_version = StreamVersion{Sequence{**result_head}, Revision{**result_state},
                                                   Revision{**result_policy}, Revision{**result_acl}};
    }
    out.receipt.result_code = result_code;
    out.receipt.result = std::move(*result_bytes);
    out.receipt.reconciliation_pending = *reconciliation;
    out.partition_id = static_cast<std::int32_t>(*partition);
    return out;
}

// Decodes the complete TaskRecord needed by admission replay. Columns must match
// kTaskOriginSelectSql. Any inconsistent row is a storage-corruption failure rather than
// a silently fabricated task.
Result<TaskRecord> task_from_origin_row(const PGresult* result, int row,
                                        const StreamKey& stream, const CommandId& origin) {
    auto task_id = id_at<TaskId>(result, row, 0);
    auto stream_id = id_at<StreamId>(result, row, 1);
    auto state = task_state_from(text_at(result, row, 2));
    auto generation = i64_at(result, row, 3);
    auto attempt = i64_at(result, row, 4);
    auto ready_at = i64_at(result, row, 5);
    auto deadline = optional_i64_at(result, row, 6);
    auto input = bytea_at(result, row, 8);

    if (!task_id) return unexpected(task_id.error());
    if (!stream_id) return unexpected(stream_id.error());
    if (!generation) return unexpected(generation.error());
    if (!attempt) return unexpected(attempt.error());
    if (!ready_at) return unexpected(ready_at.error());
    if (!deadline) return unexpected(deadline.error());
    if (!input) return unexpected(input.error());
    if (*stream_id != stream.stream) {
        return unexpected(err("cell.storage_corrupt", "task row stream/tenant mismatch"));
    }
    if (!state) return unexpected(err("cell.storage_corrupt", "unknown task state"));
    if (*generation <= 0 || *attempt < 0 || *ready_at < 0) {
        return unexpected(err("cell.storage_corrupt", "invalid task counters/timestamps"));
    }

    TaskRecord task;
    task.id = *task_id;
    task.stream = stream;
    task.origin = origin;
    task.state = *state;
    task.generation = Generation{*generation};
    task.attempt = Attempt{*attempt};
    task.ready_at = UnixMillis{*ready_at};
    if (*deadline) task.execution_deadline = UnixMillis{**deadline};
    if (!PQgetisnull(result, row, 7)) {
        auto ticket = id_at<TicketId>(result, row, 7);
        if (!ticket) return unexpected(ticket.error());
        task.ticket = *ticket;
    }
    task.input = std::move(*input);
    return task;
}

bool same_identity(const CommandIdentity& a, const CommandIdentity& b) {
    return a.format == b.format && a.key == b.key && a.issuer_generation == b.issuer_generation &&
           a.issued_at == b.issued_at && a.admission_until == b.admission_until &&
           a.authentication == b.authentication;
}

struct AccountKey {
    std::int32_t partition{};
    std::string principal; // raw 16 bytes
    std::string unit;

    friend bool operator<(const AccountKey& a, const AccountKey& b) {
        return std::tie(a.partition, a.principal, a.unit) <
               std::tie(b.partition, b.principal, b.unit);
    }
};

// Partition-scoped maintenance (deadline expiry) can touch multiple tenants in one
// transaction. Include tenant in the sort key so quota-account locks are globally
// ordered rather than acquired in per-command scan order.
struct TenantAccountKey {
    TenantId tenant;
    AccountKey account;

    friend bool operator<(const TenantAccountKey& a, const TenantAccountKey& b) {
        if (a.tenant < b.tenant) return true;
        if (b.tenant < a.tenant) return false;
        return a.account < b.account;
    }
};

std::string raw_id(const auto& id) {
    const auto& bytes = id.bytes();
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

constexpr const char* kQuotaLockSql =
    "SELECT limit_amount, used_amount, reserved_amount FROM oly_cell.quota_accounts "
    "WHERE tenant_id = $1 AND partition_id = $2 AND principal_id = $3 AND unit = $4 FOR UPDATE";

constexpr const char* kReservationMetaSql =
    "SELECT partition_id, principal_id, unit, state::text, stream_id, reserved_amount "
    "FROM oly_cell.charge_reservations "
    "WHERE tenant_id = $1 AND ticket_id = $2";

struct ReservationMetadata {
    std::int32_t partition{};
    PrincipalId principal;
    std::string unit;
    std::string state;
    StreamId stream;
    std::int64_t reserved_amount{};
};

Result<ReservationMetadata> read_reservation_metadata(
    PgConn& conn, const TenantId& tenant, TicketId ticket) {
    Params params;
    params.add_id(tenant);
    params.add_id(ticket);
    auto meta = exec_params(conn, kReservationMetaSql, params);
    if (!meta) return unexpected(meta.error());
    if (PQntuples(*meta) != 1) {
        return unexpected(err("cell.reservation_missing", ticket.str()));
    }
    auto partition = i64_at(meta->get(), 0, 0);
    auto principal = id_at<PrincipalId>(meta->get(), 0, 1);
    auto stream = id_at<StreamId>(meta->get(), 0, 4);
    auto reserved = i64_at(meta->get(), 0, 5);
    if (!partition) return unexpected(partition.error());
    if (!principal) return unexpected(principal.error());
    if (!stream) return unexpected(stream.error());
    if (!reserved) return unexpected(reserved.error());
    if (*partition < std::numeric_limits<std::int32_t>::min() ||
        *partition > std::numeric_limits<std::int32_t>::max()) {
        return unexpected(err("cell.storage_corrupt", "charge reservation partition out of range"));
    }
    const std::string state = text_at(meta->get(), 0, 3);
    if (state != "reserved" && state != "settled" && state != "released") {
        return unexpected(err("cell.storage_corrupt", "unknown charge reservation state"));
    }
    ReservationMetadata out;
    out.partition = static_cast<std::int32_t>(*partition);
    out.principal = *principal;
    out.unit = text_at(meta->get(), 0, 2);
    out.state = state;
    out.stream = *stream;
    out.reserved_amount = *reserved;
    return out;
}

// Locks the listed quota accounts in globally deterministic (tenant, partition, principal,
// unit) order. Missing accounts fail the same way for every caller so trigger-driven
// accounting can never race provisioning or lock rows in caller order.
Result<void> lock_quota_accounts(PgConn& conn,
                                 const std::map<TenantAccountKey, std::int64_t>& required) {
    for (const auto& [key, amount] : required) {
        Params params;
        params.add_id(key.tenant);
        params.add_i32(key.account.partition);
        Ulid::Bytes principal{};
        for (std::size_t i = 0;
             i < key.account.principal.size() && i < principal.size(); ++i) {
            principal[i] = static_cast<std::byte>(key.account.principal[i]);
        }
        params.add_id(PrincipalId::from_bytes(principal));
        params.add(key.account.unit);
        auto quota = exec_params(conn, kQuotaLockSql, params);
        if (!quota) return unexpected(quota.error());
        if (PQntuples(*quota) != 1) {
            return unexpected(err("cell.quota_exhausted",
                                  "quota account missing for unit " + key.account.unit));
        }
        auto limit = i64_at(quota->get(), 0, 0);
        auto used = i64_at(quota->get(), 0, 1);
        auto reserved = i64_at(quota->get(), 0, 2);
        if (!limit) return unexpected(limit.error());
        if (!used) return unexpected(used.error());
        if (!reserved) return unexpected(reserved.error());
        const std::int64_t available = *limit - *used - *reserved;
        if (amount > available) {
            return unexpected(err("cell.quota_exhausted",
                                  "unit " + key.account.unit + " needs " +
                                      std::to_string(amount) + " available " +
                                      std::to_string(available)));
        }
    }
    return {};
}

Result<void> lock_quota_accounts(PgConn& conn, const TenantId& tenant,
                                 const std::map<AccountKey, std::int64_t>& required) {
    std::map<TenantAccountKey, std::int64_t> expanded;
    for (const auto& [key, amount] : required) {
        expanded.emplace(TenantAccountKey{tenant, key}, amount);
    }
    return lock_quota_accounts(conn, expanded);
}

// Locks every quota account touched by the batch in deterministic (partition, principal,
// unit) order before any charge row is written. Trigger-driven accounting otherwise locks
// rows in caller order and can deadlock across concurrent commits.
Result<void> lock_quota_scope(PgConn& conn, const CommitBatch& batch,
                              std::int32_t partition,
                              const std::optional<AccountKey>& extra_account = std::nullopt) {
    std::map<AccountKey, std::int64_t> required;
    std::map<std::string, AccountKey> batch_tickets;

    const auto add_required = [&](const AccountKey& key, std::int64_t amount) -> Result<void> {
        auto& total = required[key];
        if (amount < 0 || total > std::numeric_limits<std::int64_t>::max() - amount) {
            return unexpected(err("cell.invalid_reservation", "charge amount overflow"));
        }
        total += amount;
        return {};
    };

    for (const auto& reservation : batch.reservations) {
        AccountKey key{partition, raw_id(reservation.principal), reservation.unit};
        batch_tickets.emplace(raw_id(reservation.ticket), key);
        auto added = add_required(key, reservation.amount);
        if (!added) return unexpected(added.error());
    }

    for (const auto& settlement : batch.settlements) {
        if (batch_tickets.contains(raw_id(settlement.ticket))) continue;
        Params params;
        params.add_id(batch.identity.key.resource.tenant);
        params.add_id(settlement.ticket);
        auto meta = exec_params(conn, kReservationMetaSql, params);
        if (!meta) return unexpected(meta.error());
        if (PQntuples(*meta) != 1) {
            return unexpected(err("cell.reservation_missing", settlement.ticket.str()));
        }
        if (text_at(meta->get(), 0, 3) != "reserved") {
            return unexpected(err("cell.reservation_conflict", settlement.ticket.str()));
        }
        auto meta_partition = i64_at(meta->get(), 0, 0);
        auto meta_principal = id_at<PrincipalId>(meta->get(), 0, 1);
        auto meta_stream = id_at<StreamId>(meta->get(), 0, 4);
        if (!meta_partition) return unexpected(meta_partition.error());
        if (!meta_principal) return unexpected(meta_principal.error());
        if (!meta_stream) return unexpected(meta_stream.error());
        if (*meta_partition != partition || *meta_stream != batch.identity.key.resource.stream) {
            return unexpected(err("cell.invalid_settlement", "ticket belongs to another resource"));
        }
        // A later command on this stream may settle asynchronous work. Lock the
        // reservation's payer account, which need not belong to that command's principal.
        AccountKey key{static_cast<std::int32_t>(*meta_partition), raw_id(*meta_principal),
                       text_at(meta->get(), 0, 2)};
        required.emplace(key, 0);
    }

    // Result installation may auto-settle/release the terminated task's own ticket. Its
    // payer account is prelocked at amount zero before any reservation row is updated.
    if (extra_account) required.emplace(*extra_account, 0);
    return lock_quota_accounts(conn, batch.identity.key.resource.tenant, required);
}

const std::string& command_reservation_select_sql(bool for_update) {
    static const std::string sql =
        "SELECT c.ticket_id, c.partition_id, c.principal_id, c.unit, c.state::text, "
        "c.stream_id, c.origin_principal_id, c.origin_action, c.origin_command_id "
        "FROM oly_cell.charge_reservations c "
        "WHERE c.tenant_id = $1 AND ("
        "(c.origin_principal_id = $2 AND c.stream_id = $3 AND c.origin_action = $4 "
        "AND c.origin_command_id = $5) OR c.ticket_id IN ("
        "SELECT t.ticket_id FROM oly_cell.tasks t WHERE t.tenant_id = $1 "
        "AND t.origin_principal_id = $2 AND t.stream_id = $3 AND t.origin_action = $4 "
        "AND t.origin_command_id = $5 AND t.ticket_id IS NOT NULL)) "
        "ORDER BY c.ticket_id";
    static const std::string locked = sql + " FOR UPDATE OF c";
    return for_update ? locked : sql;
}

struct CommandReservationRow {
    TicketId ticket;
    std::int64_t partition{};
    PrincipalId principal;
    std::string unit;
    std::string state;
    StreamId stream;
    PrincipalId origin_principal;
    std::string origin_action;
    CommandId origin_command;
};

Result<std::vector<CommandReservationRow>> read_command_reservations(
    PgConn& conn, const CommandKey& key, bool lock) {
    Params params;
    params.add_id(key.resource.tenant);
    params.add_id(key.principal);
    params.add_id(key.resource.stream);
    params.add(key.action);
    params.add_id(key.command);
    const auto& sql = command_reservation_select_sql(lock);
    auto rows = exec_params(conn, sql.c_str(), params);
    if (!rows) return unexpected(rows.error());
    std::vector<CommandReservationRow> out;
    const auto count = static_cast<std::size_t>(PQntuples(*rows));
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const int row = static_cast<int>(i);
        auto ticket = id_at<TicketId>(rows->get(), row, 0);
        auto partition = i64_at(rows->get(), row, 1);
        auto principal = id_at<PrincipalId>(rows->get(), row, 2);
        auto stream = id_at<StreamId>(rows->get(), row, 5);
        auto origin_principal = id_at<PrincipalId>(rows->get(), row, 6);
        auto origin_command = id_at<CommandId>(rows->get(), row, 8);
        if (!ticket) return unexpected(ticket.error());
        if (!partition) return unexpected(partition.error());
        if (!principal) return unexpected(principal.error());
        if (!stream) return unexpected(stream.error());
        if (!origin_principal) return unexpected(origin_principal.error());
        if (!origin_command) return unexpected(origin_command.error());
        if (*partition < std::numeric_limits<std::int32_t>::min() ||
            *partition > std::numeric_limits<std::int32_t>::max()) {
            return unexpected(err("cell.storage_corrupt", "charge reservation partition out of range"));
        }
        const std::string state = text_at(rows->get(), row, 4);
        if (state != "reserved" && state != "settled" && state != "released") {
            return unexpected(err("cell.storage_corrupt", "unknown charge reservation state"));
        }
        CommandReservationRow entry;
        entry.ticket = *ticket;
        entry.partition = *partition;
        entry.principal = *principal;
        entry.unit = text_at(rows->get(), row, 3);
        entry.state = state;
        entry.stream = *stream;
        entry.origin_principal = *origin_principal;
        entry.origin_action = text_at(rows->get(), row, 7);
        entry.origin_command = *origin_command;
        out.push_back(std::move(entry));
    }
    return out;
}

// Pre-locks the quota accounts referenced by a pending command's charge reservations in
// deterministic order. Reservation rows themselves are locked later by inspection, after
// this call and before any task lock, preserving quota -> reservations -> tasks/outbox.
Result<void> lock_command_quota_accounts(PgConn& conn, const CommandKey& key) {
    auto reservations = read_command_reservations(conn, key, false);
    if (!reservations) return unexpected(reservations.error());
    std::map<AccountKey, std::int64_t> required;
    for (const auto& reservation : *reservations) {
        required.emplace(AccountKey{static_cast<std::int32_t>(reservation.partition),
                                    raw_id(reservation.principal), reservation.unit},
                         0);
    }
    return lock_quota_accounts(conn, key.resource.tenant, required);
}

Result<void> release_command_tickets(PgConn& conn, const TenantId& tenant,
                                     const std::vector<TicketId>& tickets,
                                     const char* failure_message) {
    for (const auto& ticket : tickets) {
        Params params;
        params.add_id(tenant);
        params.add_id(ticket);
        auto updated = exec_params(conn,
            "UPDATE oly_cell.charge_reservations SET state='released', actual_amount=NULL, "
            "settled_at_ms=oly_cell.wall_ms() WHERE tenant_id=$1 AND ticket_id=$2 "
            "AND state='reserved' RETURNING 1", params);
        if (!updated) return unexpected(updated.error());
        if (PQntuples(*updated) != 1) {
            return unexpected(err("cell.storage_corrupt", failure_message));
        }
    }
    return {};
}

constexpr const char* kReceiptInsertSql =
    "INSERT INTO oly_cell.receipts ("
    "tenant_id, principal_id, stream_id, action, command_id, partition_id, "
    "identity_version, issuer_generation, issued_at_ms, admission_until_ms, "
    "identity_authentication, digest_version, request_digest, state, "
    "accepted_at_ms, execution_deadline_ms, terminal_at_ms, retain_until_ms, "
    "result_code, result, reconciliation_pending) "
    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, "
    "'accepted', oly_cell.wall_ms(), $14, NULL, NULL, '', ''::bytea, false) "
    "RETURNING accepted_at_ms";

std::string authorized_receipt_insert_sql() {
    std::string sql = kReceiptInsertSql;
    const auto columns = sql.find("reconciliation_pending)");
    sql.replace(columns, std::string_view("reconciliation_pending)").size(),
                "reconciliation_pending, required_permissions)");
    const auto values = sql.find("false) RETURNING");
    sql.replace(values, std::string_view("false)").size(), "false, $15)");
    return sql;
}

constexpr const char* kInboxInsertSql =
    "INSERT INTO oly_cell.inbox ("
    "tenant_id, principal_id, stream_id, action, command_id, state, ready_at_ms, "
    "input_schema, canonical_input, generation, claim_until_ms) "
    "VALUES ($1, $2, $3, $4, $5, 'accepted', oly_cell.wall_ms(), 1, $6, 1, NULL)";

// Runtime roles hold only SELECT on oly_cell.partitions, and PostgreSQL requires
// UPDATE privilege for any row-locking clause. The SECURITY DEFINER function takes
// the same shared row lock without granting DML on partition ownership rows.
constexpr const char* kPartitionLockSql =
    "SELECT cell_id, owner_epoch, phase FROM oly_cell.partition_share_lock($1)";
constexpr const char* kPartitionReadSql =
    "SELECT cell_id, owner_epoch, phase::text FROM oly_cell.partitions WHERE partition_id = $1";
constexpr const char* kStreamLockSql =
    "SELECT head_seq, state_revision, policy_revision, acl_revision, lifecycle::text, current_state "
    "FROM oly_cell.stream_heads WHERE tenant_id = $1 AND stream_id = $2 FOR UPDATE";
constexpr const char* kStreamReadSql =
    "SELECT head_seq, state_revision, policy_revision, acl_revision, lifecycle::text, current_state "
    "FROM oly_cell.stream_heads WHERE tenant_id = $1 AND stream_id = $2";
constexpr const char* kAclReadSql =
    "SELECT permissions FROM oly_cell.acl "
    "WHERE tenant_id = $1 AND stream_id = $2 AND principal_id = $3";
constexpr const char* kIssuerReadSql =
    "SELECT issue_from_ms, issue_until_ms, max_window_ms, issuance_enabled "
    "FROM oly_cell.identity_issuers WHERE tenant_id = $1 AND generation = $2";
constexpr const char* kHeadUpdateSql =
    "UPDATE oly_cell.stream_heads SET head_seq = $3, state_revision = $4, "
    "policy_revision = $5, acl_revision = $6, lifecycle = $7::oly_cell.lifecycle, "
    "current_state = $8 WHERE tenant_id = $1 AND stream_id = $2 RETURNING head_seq";
constexpr const char* kFactInsertSql =
    "INSERT INTO oly_cell.facts ("
    "tenant_id, stream_id, seq, event_id, origin_principal_id, origin_action, "
    "origin_command_id, schema_version, kind, caused_by, payload, committed_at_ms) "
    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, oly_cell.wall_ms())";
constexpr const char* kAclUpsertSql =
    "INSERT INTO oly_cell.acl (tenant_id, stream_id, principal_id, permissions, revision) "
    "VALUES ($1, $2, $3, $4, $5) "
    "ON CONFLICT (tenant_id, stream_id, principal_id) "
    "DO UPDATE SET permissions = EXCLUDED.permissions, revision = EXCLUDED.revision";
constexpr const char* kReceiptUpdateSql =
    "UPDATE oly_cell.receipts SET state = $6::oly_cell.command_state, "
    "terminal_at_ms = oly_cell.wall_ms(), retain_until_ms = $7, "
    "result_head_seq = $8, result_state_revision = $9, result_policy_revision = $10, "
    "result_acl_revision = $11, result_code = $12, result = $13, "
    "reconciliation_pending = false "
    "WHERE tenant_id = $1 AND principal_id = $2 AND stream_id = $3 AND action = $4 "
    "AND command_id = $5 RETURNING terminal_at_ms";
constexpr const char* kInboxUpdateSql =
    "UPDATE oly_cell.inbox SET state = $6::oly_cell.command_state, claim_until_ms = NULL "
    "WHERE tenant_id = $1 AND principal_id = $2 AND stream_id = $3 AND action = $4 "
    "AND command_id = $5 RETURNING 1";
constexpr const char* kReservationInsertSql =
    "INSERT INTO oly_cell.charge_reservations ("
    "tenant_id, ticket_id, partition_id, principal_id, unit, origin_principal_id, "
    "stream_id, origin_action, origin_command_id, reserved_amount, actual_amount, "
    "state, settled_at_ms) VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, "
    "NULL, 'reserved', NULL)";
constexpr const char* kSettlementUpdateSql =
    "UPDATE oly_cell.charge_reservations SET state = $3::oly_cell.charge_state, "
    "actual_amount = $4, settled_at_ms = oly_cell.wall_ms() "
    "WHERE tenant_id = $1 AND ticket_id = $2 AND state = 'reserved' RETURNING state::text";
constexpr const char* kTaskInsertSql =
    "INSERT INTO oly_cell.tasks ("
    "tenant_id, task_id, stream_id, partition_id, origin_principal_id, origin_action, "
    "origin_command_id, state, generation, attempt, ready_at_ms, execution_deadline_ms, "
    "claim_until_ms, ticket_id, input_schema, input, result) "
    "VALUES ($1, $2, $3, $4, $5, $6, $7, 'ready', 1, 0, $8, $9, NULL, $10, 1, $11, NULL)";
// Admission carries an explicit, caller-versioned input schema. Generation/attempt are
// fixed at the durable ready state; the origin columns are the receipt identity so the
// tasks_origin index can resolve the original task on replay.
constexpr const char* kTaskAdmissionInsertSql =
    "INSERT INTO oly_cell.tasks ("
    "tenant_id, task_id, stream_id, partition_id, origin_principal_id, origin_action, "
    "origin_command_id, state, generation, attempt, ready_at_ms, execution_deadline_ms, "
    "claim_until_ms, ticket_id, input_schema, input, result) "
    "VALUES ($1, $2, $3, $4, $5, $6, $7, 'ready', 1, 0, $8, $9, NULL, $10, $11, $12, NULL)";
// Replay lookup uses tasks_origin and reads at most two rows to detect ambiguity.
// Neither absence nor multiple tasks may be resolved by choosing an arbitrary task.
constexpr const char* kTaskOriginSelectSql =
    "SELECT task_id, stream_id, state::text, generation, attempt, ready_at_ms, "
    "execution_deadline_ms, ticket_id, input FROM oly_cell.tasks "
    "WHERE tenant_id = $1 AND origin_principal_id = $2 AND stream_id = $3 "
    "AND origin_action = $4 AND origin_command_id = $5 LIMIT 2";
constexpr const char* kOutboxInsertSql =
    "INSERT INTO oly_cell.outbox ("
    "tenant_id, outbox_id, stream_id, partition_id, origin_principal_id, origin_action, "
    "origin_command_id, task_id, generation, state, effect_key, payload, claim_until_ms) "
    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, 1, 'pending', $9, $10, NULL)";

// Task claim/recovery protocol. Due tasks are locked with SKIP LOCKED so two owners
// cannot claim the same row; ORDER BY makes batches deterministic. A claim must bump
// both generation and attempt, which the schema trigger rechecks.
constexpr const char* kDueTaskSelectSql =
    "SELECT tenant_id, task_id, stream_id, origin_command_id, partition_id, generation, "
    "attempt, ready_at_ms, execution_deadline_ms, ticket_id, input FROM oly_cell.tasks "
    "WHERE partition_id = $1 AND state = 'ready' AND ready_at_ms <= $2 "
    "AND (execution_deadline_ms IS NULL OR execution_deadline_ms > $2) "
    "ORDER BY ready_at_ms, task_id LIMIT $3 FOR UPDATE SKIP LOCKED";
constexpr const char* kExpiredTaskSelectSql =
    "WITH clock AS MATERIALIZED (SELECT oly_cell.wall_ms() AS now) "
    "SELECT tenant_id, task_id, stream_id, generation, attempt, claim_until_ms "
    "FROM oly_cell.tasks WHERE partition_id = $1 "
    "AND state IN ('claimed', 'dispatching') "
    "AND claim_until_ms <= (SELECT now FROM clock) "
    "AND (claim_until_ms, tenant_id, task_id) > ($2::bigint, $3::bytea, $4::bytea) "
    "ORDER BY claim_until_ms, tenant_id, task_id LIMIT $5";
constexpr const char* kTaskClaimSql =
    "UPDATE oly_cell.tasks SET state = 'claimed', generation = $3, attempt = $4, "
    "claim_until_ms = $5 WHERE tenant_id = $1 AND task_id = $2 AND state = 'ready' "
    "AND generation = $6 RETURNING generation";
constexpr const char* kTaskLockSql =
    "SELECT stream_id, partition_id, state::text, generation, attempt, claim_until_ms "
    "FROM oly_cell.tasks WHERE tenant_id = $1 AND task_id = $2 FOR UPDATE";
constexpr const char* kAttemptReadSql =
    "SELECT state::text FROM oly_cell.task_attempts "
    "WHERE tenant_id = $1 AND task_id = $2 AND attempt = $3";
constexpr const char* kAttemptResolveSql =
    "UPDATE oly_cell.task_attempts SET state = $4::oly_cell.task_state, result = $5 "
    "WHERE tenant_id = $1 AND task_id = $2 AND attempt = $3 RETURNING 1";
constexpr const char* kAttemptTerminalSql =
    "UPDATE oly_cell.task_attempts SET state = 'terminal' "
    "WHERE tenant_id = $1 AND task_id = $2 AND attempt = $3 RETURNING 1";
constexpr const char* kTaskReclaimReadySql =
    "UPDATE oly_cell.tasks SET state = 'ready', generation = $3, claim_until_ms = NULL "
    "WHERE tenant_id = $1 AND task_id = $2 AND state = 'claimed' AND generation = $4 "
    "RETURNING generation";
constexpr const char* kTaskClaimToDispatchingSql =
    "UPDATE oly_cell.tasks SET state = 'dispatching' "
    "WHERE tenant_id = $1 AND task_id = $2 AND state = 'claimed' AND generation = $3 "
    "RETURNING generation";
constexpr const char* kTaskDispatchingToUnknownSql =
    "UPDATE oly_cell.tasks SET state = 'unknown' "
    "WHERE tenant_id = $1 AND task_id = $2 AND state = 'dispatching' AND generation = $3 "
    "RETURNING generation";
// Dispatch boundary protocol (0002_task_runner_dispatch_guard). Authorization first
// locks partition -> head and reads the immutable origin receipt and current ACL.
// The task lock then serializes generation/lease checks and attempt changes.
constexpr const char* kTaskDispatchLockSql =
    "SELECT stream_id, partition_id, state::text, generation, attempt, claim_until_ms, "
    "execution_deadline_ms, oly_cell.wall_ms() FROM oly_cell.tasks "
    "WHERE tenant_id = $1 AND task_id = $2 FOR UPDATE";
constexpr const char* kAttemptDispatchReadSql =
    "SELECT state::text, generation, attempt, supplier, effect_key, "
    "supplier_supports_idempotency, external_request_state "
    "FROM oly_cell.task_attempts WHERE tenant_id = $1 AND task_id = $2 AND attempt = $3 "
    "FOR UPDATE";
constexpr const char* kAttemptDispatchInsertSql =
    "INSERT INTO oly_cell.task_attempts ("
    "tenant_id, task_id, attempt, generation, state, supplier, effect_key, "
    "supplier_supports_idempotency, dispatch_intent_at_ms, external_request_state) "
    "VALUES ($1, $2, $3, $4, 'dispatching', $5, $6, $7, oly_cell.wall_ms(), 'intent')";
constexpr const char* kTaskBeginDispatchSql =
    "UPDATE oly_cell.tasks SET state = 'dispatching' "
    "WHERE tenant_id = $1 AND task_id = $2 AND state = 'claimed' "
    "AND generation = $3 AND attempt = $4 RETURNING generation";
constexpr const char* kAttemptMarkSentSql =
    "UPDATE oly_cell.task_attempts SET external_request_state = 'sent' "
    "WHERE tenant_id = $1 AND task_id = $2 AND attempt = $3 "
    "AND external_request_state = 'intent' RETURNING 1";
constexpr const char* kAttemptMarkUnknownSql =
    "UPDATE oly_cell.task_attempts SET external_request_state = 'unknown' "
    "WHERE tenant_id = $1 AND task_id = $2 AND attempt = $3 "
    "AND external_request_state IN ('sent', 'unknown') RETURNING 1";
constexpr const char* kAttemptForceUnknownSql =
    "UPDATE oly_cell.task_attempts SET external_request_state = 'unknown' "
    "WHERE tenant_id = $1 AND task_id = $2 AND attempt = $3 RETURNING 1";
constexpr const char* kTaskRetryReadyFromDispatchingSql =
    "UPDATE oly_cell.tasks SET state = 'ready', generation = $3, claim_until_ms = NULL "
    "WHERE tenant_id = $1 AND task_id = $2 AND state = 'dispatching' "
    "AND generation = $4 AND attempt = $5 RETURNING generation";
constexpr const char* kTaskRetryReadyFromClaimedSql =
    "UPDATE oly_cell.tasks SET state = 'ready', generation = $3, claim_until_ms = NULL "
    "WHERE tenant_id = $1 AND task_id = $2 AND state = 'claimed' "
    "AND generation = $4 AND attempt = $5 RETURNING generation";
constexpr const char* kTaskInstallResultSql =
    "UPDATE oly_cell.tasks SET state = 'result', result = $4 "
    "WHERE tenant_id = $1 AND task_id = $2 AND generation = $3 "
    "AND state = $5::oly_cell.task_state RETURNING generation";
constexpr const char* kTaskInstallTerminalSql =
    "UPDATE oly_cell.tasks SET state = 'terminal', result = $4, claim_until_ms = NULL "
    "WHERE tenant_id = $1 AND task_id = $2 AND generation = $3 "
    "AND state IN ('claimed', 'result') RETURNING generation";
constexpr const char* kHistoryFactsSql =
    "SELECT tenant_id, stream_id, seq, event_id, origin_principal_id, origin_action, "
    "origin_command_id, schema_version, kind, caused_by, payload FROM oly_cell.facts "
    "WHERE tenant_id = $1 AND stream_id = $2 AND seq > $3 AND seq <= $4 "
    "ORDER BY seq LIMIT $5";
constexpr const char* kStreamHeadGenesisInsertSql =
    "INSERT INTO oly_cell.stream_heads ("
    "tenant_id, stream_id, partition_id, head_seq, state_revision, policy_revision, "
    "acl_revision, lifecycle, state_schema, current_state) "
    "VALUES ($1, $2, $3, 0, $4, 0, 1, 'active', $5, $6)";
constexpr const char* kAclGenesisInsertSql =
    "INSERT INTO oly_cell.acl (tenant_id, stream_id, principal_id, permissions, revision) "
    "VALUES ($1, $2, $3, $4, 1)";
// The issuer trigger supplies accepted_at_ms. Migration 0013 uses that same
// instant for terminal_at_ms. A synchronous command never occupies a pending slot.
constexpr const char* kSynchronousGenesisSql =
    "WITH receipt AS (INSERT INTO oly_cell.receipts ("
    "tenant_id,principal_id,stream_id,action,command_id,partition_id,identity_version,"
    "issuer_generation,issued_at_ms,admission_until_ms,identity_authentication,digest_version,"
    "request_digest,state,retain_until_ms,result_head_seq,result_state_revision,"
    "result_policy_revision,result_acl_revision,result_code) VALUES ("
    "$1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,'committed',$14,1,$15,0,1,'stream.created') "
    "RETURNING tenant_id,principal_id,stream_id,action,command_id,accepted_at_ms,terminal_at_ms), "
    "inbox AS (INSERT INTO oly_cell.inbox (tenant_id,principal_id,stream_id,action,command_id,"
    "state,ready_at_ms,input_schema,canonical_input) SELECT tenant_id,principal_id,stream_id,"
    "action,command_id,'committed',accepted_at_ms,1,$16 FROM receipt RETURNING 1) "
    "SELECT accepted_at_ms,terminal_at_ms FROM receipt CROSS JOIN inbox";

constexpr const char* kGenesisHeadBumpSql =
    "UPDATE oly_cell.stream_heads SET head_seq = 1 "
    "WHERE tenant_id = $1 AND stream_id = $2 RETURNING head_seq";

Result<void> validate_genesis_request(const GenesisRequest& request) {
    auto identity = validate_identity_shape(request.identity);
    if (!identity) return identity;
    if (request.digest.version != request_digest_version || request.digest.hash.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid request digest"));
    }
    if (request.stream.tenant.is_nil() || request.stream.stream.is_nil() ||
        request.identity.key.resource != request.stream ||
        request.owner_cell.is_nil() || request.owner_epoch.value <= 0) {
        return unexpected(err("cell.invalid_genesis", "invalid stream owner/identity scope"));
    }
    if (request.initial_acl.empty()) {
        return unexpected(err("cell.invalid_genesis", "initial ACL required"));
    }
    std::set<PrincipalId> members;
    bool creator_present = false;
    for (const auto& acl : request.initial_acl) {
        if (acl.principal.is_nil() ||
            acl.permissions > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
            !members.insert(acl.principal).second) {
            return unexpected(err("cell.invalid_acl"));
        }
        if (acl.principal == request.identity.key.principal) {
            if (acl.permissions == 0) {
                return unexpected(err("cell.invalid_genesis", "creator ACL must be non-zero"));
            }
            creator_present = true;
        }
    }
    if (!creator_present) {
        return unexpected(err("cell.invalid_genesis", "creator must appear in initial ACL"));
    }
    if (request.state_schema == 0 || request.current_state.size() > 4 * 1024 * 1024) {
        return unexpected(err("cell.invalid_genesis", "invalid current state"));
    }
    if (request.genesis_fact.event.is_nil() || request.genesis_fact.schema_version == 0 ||
        request.genesis_fact.kind.empty() || request.genesis_fact.kind.size() > 128 ||
        (request.genesis_fact.caused_by && request.genesis_fact.caused_by->is_nil()) ||
        request.genesis_fact.payload.size() > 4 * 1024 * 1024) {
        return unexpected(err("cell.invalid_fact"));
    }
    if (request.canonical_input.size() > max_canonical_input_bytes ||
        request.retain_until.value < 0) {
        return unexpected(err("cell.invalid_genesis", "input or retention out of range"));
    }
    return {};
}

constexpr const char* kWorldSchemaCheckSql =
    "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=17 "
    "AND candidate='0017_world_roles')";
constexpr const char* kWorldRowLockSql =
    "SELECT lifecycle::text, partition_id FROM oly_cell.worlds "
    "WHERE tenant_id = $1 AND world_id = $2 FOR UPDATE";
constexpr std::size_t max_world_read_rows = 1024;

// The old-schema fixtures never create migration 17 objects. Cache the capability on the
// connection (operators reopen pools after migrations) so pre-17 deployments pay at most one
// catalog read per connection and never reference missing world tables.
Result<bool> connection_has_world_schema(PgConn& conn) {
    if (conn.world_schema_checked) return conn.world_schema_ready;
    auto row = simple_query(conn, kWorldSchemaCheckSql);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "world schema check returned no row"));
    }
    auto ready = bool_at(row->get(), 0, 0);
    if (!ready) return unexpected(ready.error());
    conn.world_schema_checked = true;
    conn.world_schema_ready = *ready;
    return *ready;
}

struct WorldActorAccess {
    bool owner{};
    world::PermissionMask effective{};
    std::vector<world::GrantCandidate> candidates;
};

// Owner rows grant every defined world permission implicitly. Non-owners derive their
// effective mask from active, unexpired grants joined to the exact pinned role revision.
Result<WorldActorAccess> read_world_actor_access(PgConn& conn, const world::WorldKey& key,
                                                 PrincipalId principal, UnixMillis now) {
    Params owner_params;
    owner_params.add_id(key.tenant);
    owner_params.add_id(key.world);
    owner_params.add_id(principal);
    auto owner = exec_params(conn,
        "SELECT 1 FROM oly_cell.world_owners WHERE tenant_id = $1 AND world_id = $2 "
        "AND principal_id = $3 LIMIT 2", owner_params);
    if (!owner) return unexpected(owner.error());
    if (PQntuples(*owner) > 1) {
        return unexpected(err("cell.storage_corrupt", "duplicate world owner row"));
    }
    if (PQntuples(*owner) == 1) {
        return WorldActorAccess{true, world::all_world_permissions, {}};
    }

    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    params.add_id(principal);
    params.add_i64(now.value);
    auto rows = exec_params(conn,
        "SELECT g.grant_id, g.extra_permissions, g.delegation_depth, g.remaining_delegation, "
        "g.expires_at_ms, r.permissions FROM oly_cell.world_grants g "
        "JOIN oly_cell.world_roles r ON r.tenant_id = g.tenant_id "
        "AND r.world_id = g.world_id AND r.role_name = g.role_name "
        "AND r.revision = g.role_revision "
        "WHERE g.tenant_id = $1 AND g.world_id = $2 AND g.principal_id = $3 "
        "AND g.revoked_at_ms IS NULL "
        "AND (g.expires_at_ms IS NULL OR g.expires_at_ms > $4) "
        "ORDER BY g.grant_id LIMIT 1025", params);
    if (!rows) return unexpected(rows.error());

    WorldActorAccess access;
    const int count = PQntuples(*rows);
    if (count > static_cast<int>(max_world_read_rows)) {
        return unexpected(err("world.read_limit_exceeded", "active world grants exceed bound"));
    }
    access.candidates.reserve(static_cast<std::size_t>(count));
    for (int row = 0; row < count; ++row) {
        auto grant_id = id_at<world::GrantId>(rows->get(), row, 0);
        auto extra = i64_at(rows->get(), row, 1);
        auto depth = i64_at(rows->get(), row, 2);
        auto remaining = i64_at(rows->get(), row, 3);
        auto expires = optional_i64_at(rows->get(), row, 4);
        auto role_permissions = i64_at(rows->get(), row, 5);
        if (!grant_id) return unexpected(grant_id.error());
        if (!extra) return unexpected(extra.error());
        if (!depth) return unexpected(depth.error());
        if (!remaining) return unexpected(remaining.error());
        if (!expires) return unexpected(expires.error());
        if (!role_permissions) return unexpected(role_permissions.error());
        if (grant_id->is_nil() || *extra < 0 ||
            !world::is_known_world_permission_mask(static_cast<world::PermissionMask>(*extra)) ||
            *role_permissions <= 0 ||
            !world::valid_world_permission_mask(
                static_cast<world::PermissionMask>(*role_permissions)) ||
            *depth < 0 || *depth > static_cast<std::int64_t>(world::max_world_delegation_depth) ||
            *remaining < 0 ||
            *remaining > static_cast<std::int64_t>(world::max_world_delegation_depth) ||
            (*expires && **expires < 0)) {
            return unexpected(err("cell.storage_corrupt", "invalid world grant row"));
        }
        world::GrantCandidate candidate;
        candidate.id = *grant_id;
        candidate.effective_permissions = world::combine_grant_permissions(
            static_cast<world::PermissionMask>(*role_permissions),
            static_cast<world::PermissionMask>(*extra));
        candidate.delegation_depth = static_cast<std::uint8_t>(*depth);
        candidate.remaining_delegation = static_cast<std::uint8_t>(*remaining);
        if (*expires) candidate.expires_at = UnixMillis{**expires};
        access.effective = world::combine_grant_permissions(access.effective,
                                                            candidate.effective_permissions);
        access.candidates.push_back(candidate);
    }
    return access;
}

// World control-stream ACK/commit checks need expiry-adjusted permissions, not only the
// last-mutated ACL mirror. Non-world streams and schema<17 deployments retain the mirror
// fast path.
Result<std::uint64_t> read_stream_effective_permissions(PgConn& conn, const StreamKey& stream,
                                                        PrincipalId principal) {
    auto world_schema = connection_has_world_schema(conn);
    if (!world_schema) return unexpected(world_schema.error());
    if (*world_schema) {
        Params world_params;
        world_params.add_id(stream.tenant);
        world_params.add_id(stream.stream);
        auto world_row = exec_params(conn,
            "SELECT 1 FROM oly_cell.worlds WHERE tenant_id = $1 AND world_id = $2", world_params);
        if (!world_row) return unexpected(world_row.error());
        if (PQntuples(*world_row) > 1) {
            return unexpected(err("cell.storage_corrupt", "duplicate world row"));
        }
        if (PQntuples(*world_row) == 1) {
            auto now_row = simple_query(conn, "SELECT oly_cell.wall_ms()");
            if (!now_row) return unexpected(now_row.error());
            if (PQntuples(*now_row) != 1) {
                return unexpected(err("cell.storage_corrupt", "wall_ms returned no row"));
            }
            auto now = i64_at(now_row->get(), 0, 0);
            if (!now) return unexpected(now.error());
            const world::WorldKey key{stream.tenant, world::world_id_from_stream(stream.stream)};
            auto access = read_world_actor_access(conn, key, principal, UnixMillis{*now});
            if (!access) return unexpected(access.error());
            return access->effective;
        }
    }
    Params acl_params;
    acl_params.add_id(stream.tenant);
    acl_params.add_id(stream.stream);
    acl_params.add_id(principal);
    auto acl = exec_params(conn, kAclReadSql, acl_params);
    if (!acl) return unexpected(acl.error());
    if (PQntuples(*acl) != 1) return unexpected(err("cell.permission_denied"));
    auto permissions = i64_at(acl->get(), 0, 0);
    if (!permissions) return unexpected(permissions.error());
    if (*permissions < 0) return unexpected(err("cell.storage_corrupt", "negative permissions"));
    return static_cast<std::uint64_t>(*permissions);
}

Result<void> check_world_admission_lifecycle(PgConn& conn, const StreamKey& stream,
                                             const std::string& action) {
    auto world_schema = connection_has_world_schema(conn);
    if (!world_schema) return unexpected(world_schema.error());
    if (!*world_schema) return {};
    Params params;
    params.add_id(stream.tenant);
    params.add_id(stream.stream);
    auto row = exec_params(conn,
        "SELECT lifecycle::text FROM oly_cell.worlds WHERE tenant_id = $1 AND world_id = $2",
        params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) == 0) return {};
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "duplicate world row"));
    }
    auto lifecycle = lifecycle_from(text_at(row->get(), 0, 0));
    if (!lifecycle) return unexpected(err("cell.storage_corrupt", "unknown world lifecycle"));
    if (*lifecycle == Lifecycle::active) return {};
    if (*lifecycle == Lifecycle::frozen && action == "world.lifecycle.set") return {};
    return unexpected(err("world.lifecycle_denied"));
}

// Shared admission-window check used by admit and genesis. It deliberately ignores any
// caller clock and re-reads oly_cell.wall_ms() inside the active transaction.
Result<void> check_issuer_window(PgConn& conn, const CommandIdentity& identity) {
    Params issuer_params;
    issuer_params.add_id(identity.key.resource.tenant);
    issuer_params.add_i64(identity.issuer_generation.value);
    auto issuer = exec_params(conn, kIssuerReadSql, issuer_params);
    if (!issuer) return unexpected(issuer.error());
    if (PQntuples(*issuer) != 1) return unexpected(err("cell.issuer_unknown"));
    auto issue_from = i64_at(issuer->get(), 0, 0);
    auto issue_until = i64_at(issuer->get(), 0, 1);
    auto max_window = i64_at(issuer->get(), 0, 2);
    auto enabled = bool_at(issuer->get(), 0, 3);
    if (!issue_from) return unexpected(issue_from.error());
    if (!issue_until) return unexpected(issue_until.error());
    if (!max_window) return unexpected(max_window.error());
    if (!enabled) return unexpected(enabled.error());
    if (!*enabled) return unexpected(err("cell.issuer_disabled"));
    if (identity.issued_at.value < *issue_from) {
        return unexpected(err("cell.identity_not_yet_valid"));
    }
    if (identity.issued_at.value >= *issue_until) {
        return unexpected(err("cell.identity_expired", "issuer generation window closed"));
    }
    if (identity.admission_until.value - identity.issued_at.value > *max_window) {
        return unexpected(err("cell.identity_window_too_large"));
    }
    auto now_query = simple_query(conn, "SELECT oly_cell.wall_ms()");
    if (!now_query) return unexpected(now_query.error());
    auto now = i64_at(now_query->get(), 0, 0);
    if (!now) return unexpected(now.error());
    if (*now < identity.issued_at.value) {
        return unexpected(err("cell.identity_not_yet_valid"));
    }
    if (*now >= identity.admission_until.value) {
        return unexpected(err("cell.identity_expired"));
    }
    return {};
}

// Authorization precedes the task/attempt locks. The caller already holds partition
// SHARE; the head lock serializes every ACL writer through guard_acl.
Result<void> check_dispatch_authorization(PgConn& conn, const StreamKey& stream, TaskId task) {
    Params head_params;
    head_params.add_id(stream.tenant);
    head_params.add_id(stream.stream);
    auto head = exec_params(conn, kStreamLockSql, head_params);
    if (!head) return unexpected(head.error());
    if (PQntuples(*head) != 1) return unexpected(err("cell.stream_missing"));
    auto lifecycle = lifecycle_from(text_at(head->get(), 0, 4));
    if (!lifecycle) return unexpected(err("cell.storage_corrupt", "unknown lifecycle"));
    if (*lifecycle != Lifecycle::active) return unexpected(err("cell.lifecycle_denied"));

    // Origin keys and the admitted mask are immutable. Read without locking tasks so
    // ACL validation remains before the task lock, including on idempotent replays.
    Params origin_params;
    origin_params.add_id(stream.tenant);
    origin_params.add_id(task);
    origin_params.add_id(stream.stream);
    auto origin = exec_params(conn,
        "SELECT t.origin_principal_id, r.required_permissions FROM oly_cell.tasks t "
        "JOIN oly_cell.receipts r ON r.tenant_id = t.tenant_id "
        "AND r.principal_id = t.origin_principal_id AND r.stream_id = t.stream_id "
        "AND r.action = t.origin_action AND r.command_id = t.origin_command_id "
        "WHERE t.tenant_id = $1 AND t.task_id = $2 AND t.stream_id = $3", origin_params);
    if (!origin) return unexpected(origin.error());
    if (PQntuples(*origin) != 1) return unexpected(err("cell.task_scope_mismatch", task.str()));
    auto principal = id_at<PrincipalId>(origin->get(), 0, 0);
    auto required = optional_i64_at(origin->get(), 0, 1);
    if (!principal) return unexpected(principal.error());
    if (!required) return unexpected(required.error());
    if (!*required || **required <= 0) {
        return unexpected(err("cell.permission_denied", "origin admission permissions unavailable"));
    }
    auto effective = read_stream_effective_permissions(conn, stream, *principal);
    if (!effective) return unexpected(effective.error());
    return check_permissions(*effective, static_cast<std::uint64_t>(**required));
}

Result<void> check_admission_permissions(PgConn& conn, const CommandKey& key,
                                          std::uint64_t required) {
    Params params;
    params.add_id(key.resource.tenant);
    params.add_id(key.principal);
    params.add_id(key.resource.stream);
    params.add(key.action);
    params.add_id(key.command);
    auto row = exec_params(conn,
        "SELECT required_permissions FROM oly_cell.receipts WHERE tenant_id = $1 "
        "AND principal_id = $2 AND stream_id = $3 AND action = $4 AND command_id = $5", params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) != 1) return unexpected(err("cell.receipt_missing"));
    auto stored = optional_i64_at(row->get(), 0, 0);
    if (!stored) return unexpected(stored.error());
    // Migration cannot reconstruct historical masks. Identity/digest validation has
    // already authenticated this replay; preserve its NULL without backfilling it.
    if (*stored && **stored != static_cast<std::int64_t>(required)) {
        return unexpected(err("cell.identity_conflict", "admission permissions differ"));
    }
    return {};
}

struct DispatchAttemptRow {
    std::string state;
    std::int64_t generation{};
    std::int64_t attempt{};
    std::string supplier;
    std::string effect_key;
    bool supplier_supports_idempotency{};
    std::string external_request_state;
};

struct DispatchTaskRow {
    StreamId stream;
    std::int64_t partition{};
    std::string state;
    std::int64_t generation{};
    std::int64_t attempt{};
    std::optional<std::int64_t> claim_until;
    std::optional<std::int64_t> execution_deadline;
    std::int64_t db_now{};
};

Result<DispatchTaskRow> read_dispatch_task_row(PgConn& conn, const StreamKey& stream,
                                               TaskId task) {
    Params params;
    params.add_id(stream.tenant);
    params.add_id(task);
    auto row = exec_params(conn, kTaskDispatchLockSql, params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.task_missing", task.str()));
    }
    auto stream_id = id_at<StreamId>(row->get(), 0, 0);
    auto partition = i64_at(row->get(), 0, 1);
    auto generation = i64_at(row->get(), 0, 3);
    auto attempt = i64_at(row->get(), 0, 4);
    auto claim_until = optional_i64_at(row->get(), 0, 5);
    auto deadline = optional_i64_at(row->get(), 0, 6);
    auto db_now = i64_at(row->get(), 0, 7);
    if (!stream_id) return unexpected(stream_id.error());
    if (!partition) return unexpected(partition.error());
    if (!generation) return unexpected(generation.error());
    if (!attempt) return unexpected(attempt.error());
    if (!claim_until) return unexpected(claim_until.error());
    if (!deadline) return unexpected(deadline.error());
    if (!db_now) return unexpected(db_now.error());
    DispatchTaskRow result;
    result.stream = *stream_id;
    result.partition = *partition;
    result.state = text_at(row->get(), 0, 2);
    result.generation = *generation;
    result.attempt = *attempt;
    result.claim_until = *claim_until;
    result.execution_deadline = *deadline;
    result.db_now = *db_now;
    return result;
}

Result<void> validate_claim_ref_shape(const TaskClaimRef& claim) {
    if (claim.task.is_nil() || claim.stream.tenant.is_nil() || claim.stream.stream.is_nil() ||
        claim.epoch.value <= 0 || claim.generation.value <= 0 || claim.attempt.value <= 0) {
        return unexpected(err("cell.invalid_task", "invalid task claim scope"));
    }
    if (partition_for(claim.stream).value >= virtual_partition_count) {
        return unexpected(err("cell.invalid_partition", "partition out of range"));
    }
    return {};
}

Result<void> validate_dispatch_intent_shape(const TaskDispatchIntent& intent) {
    auto claim = validate_claim_ref_shape(intent.claim);
    if (!claim) return claim;
    if (intent.supplier.empty() || intent.supplier.size() > 128 ||
        intent.effect_key.empty() || intent.effect_key.size() > 256) {
        return unexpected(err("cell.invalid_dispatch_intent"));
    }
    for (const char c : intent.supplier) {
        if (c == '\0' || c == '\n' || c == '\r') {
            return unexpected(err("cell.invalid_dispatch_intent"));
        }
    }
    for (const char c : intent.effect_key) {
        if (c == '\0' || c == '\n' || c == '\r') {
            return unexpected(err("cell.invalid_dispatch_intent"));
        }
    }
    return {};
}

Result<std::optional<DispatchAttemptRow>> read_dispatch_attempt(PgConn& conn,
                                                                const StreamKey& stream,
                                                                TaskId task, Attempt attempt) {
    Params params;
    params.add_id(stream.tenant);
    params.add_id(task);
    params.add_i64(attempt.value);
    auto row = exec_params(conn, kAttemptDispatchReadSql, params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) == 0) return std::optional<DispatchAttemptRow>{};
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "duplicate task attempt row"));
    }
    auto generation = i64_at(row->get(), 0, 1);
    auto attempt_value = i64_at(row->get(), 0, 2);
    auto supports = bool_at(row->get(), 0, 5);
    if (!generation) return unexpected(generation.error());
    if (!attempt_value) return unexpected(attempt_value.error());
    if (!supports) return unexpected(supports.error());
    DispatchAttemptRow result;
    result.state = text_at(row->get(), 0, 0);
    result.generation = *generation;
    result.attempt = *attempt_value;
    result.supplier = text_at(row->get(), 0, 3);
    result.effect_key = text_at(row->get(), 0, 4);
    result.supplier_supports_idempotency = *supports;
    result.external_request_state = text_at(row->get(), 0, 6);
    return std::optional<DispatchAttemptRow>{std::move(result)};
}

bool dispatch_attempt_matches(const DispatchAttemptRow& row, const TaskDispatchIntent& intent) {
    return row.generation == intent.claim.generation.value &&
           row.attempt == intent.claim.attempt.value &&
           row.supplier == intent.supplier && row.effect_key == intent.effect_key &&
           row.supplier_supports_idempotency == intent.supplier_supports_idempotency;
}

TaskBoundaryOutcome boundary_not_committed(Error reason) {
    TaskBoundaryOutcome outcome;
    outcome.observation = TaskBoundaryObservation::not_committed;
    outcome.error = std::move(reason);
    return outcome;
}

TaskBoundaryOutcome boundary_unknown(Error reason) {
    TaskBoundaryOutcome outcome;
    outcome.observation = TaskBoundaryObservation::unknown;
    outcome.error = std::move(reason);
    return outcome;
}

TaskBoundaryOutcome boundary_confirmed(CommitEvidence evidence, bool replayed) {
    TaskBoundaryOutcome outcome;
    outcome.observation = TaskBoundaryObservation::confirmed;
    outcome.evidence = std::move(evidence);
    outcome.replayed = replayed;
    return outcome;
}

// Probe within each transaction: pooled connections may predate migration 0006.
Result<bool> has_result_journal(PgConn& conn) {
    auto row = simple_query(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 6 "
        "AND candidate = '0006_task_result_journal')");
    if (!row) return unexpected(row.error());
    return bool_at(row->get(), 0, 0);
}

Result<bool> has_install_candidates(PgConn& conn) {
    auto row = simple_query(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 7 "
        "AND candidate = '0007_task_install_candidates')");
    if (!row) return unexpected(row.error());
    return bool_at(row->get(), 0, 0);
}

Result<bool> has_candidate_prevention(PgConn& conn) {
    auto row = simple_query(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 8 "
        "AND candidate = '0008_task_candidate_prevention')");
    if (!row) return unexpected(row.error());
    return bool_at(row->get(), 0, 0);
}

Result<bool> has_successor_proposals(PgConn& conn) {
    auto row = simple_query(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 9 "
        "AND candidate = '0009_task_candidate_successor_proposals')");
    if (!row) return unexpected(row.error());
    return bool_at(row->get(), 0, 0);
}

// Called after journal/candidate locking; never touches schema-8 columns on schema 7.
Result<bool> candidate_prevented(PgConn& conn, const TaskClaimRef& claim) {
    auto capable = has_candidate_prevention(conn);
    if (!capable) return unexpected(capable.error());
    if (!*capable) return false;
    Params params;
    params.add_id(claim.stream.tenant);
    params.add_id(claim.task);
    params.add_i64(claim.generation.value);
    params.add_i64(claim.attempt.value);
    auto row = exec_params(conn,
        "SELECT prevented_at_ms IS NOT NULL FROM oly_cell.task_install_candidates "
        "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 FOR UPDATE", params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) == 0) return false;
    return bool_at(row->get(), 0, 0);
}

Result<void> reject_unbound_candidate_install(PgConn& conn, TaskId task, Generation generation,
                                              const StreamKey& stream) {
    Params params;
    params.add_id(stream.tenant);
    params.add_id(task);
    params.add_i64(generation.value);
    auto rows = exec_params(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.task_install_candidates "
        "WHERE tenant_id = $1 AND task_id = $2 AND generation = $3)", params);
    if (!rows) return unexpected(rows.error());
    auto exists = bool_at(rows->get(), 0, 0);
    if (!exists) return unexpected(exists.error());
    if (*exists) return unexpected(err("cell.candidate_required"));
    return {};
}

Result<void> validate_candidate_binding(PgConn& conn, const CommitBatch& batch,
                                        const TaskInstallCandidateRequest& request) {
    const auto& claim = request.record.claim;
    const TaskResultKey result_key{claim.stream, claim.task, claim.generation, claim.attempt};
    auto expected_ref = install_candidate_ref(result_key, batch);
    if (!expected_ref) return unexpected(expected_ref.error());
    if (*expected_ref != request.candidate || batch.identity.key.resource != claim.stream) {
        return unexpected(err("cell.candidate_conflict"));
    }
    Params journal_params;
    journal_params.add_id(claim.stream.tenant);
    journal_params.add_id(claim.task);
    journal_params.add_id(claim.stream.stream);
    journal_params.add_i64(claim.generation.value);
    journal_params.add_i64(claim.attempt.value);
    auto journal = exec_params(conn,
        "SELECT stream_id,partition_id,codec_version,payload,payload_digest "
        "FROM oly_cell.task_result_journal WHERE tenant_id=$1 AND task_id=$2 AND stream_id=$3 "
        "AND generation=$4 AND attempt=$5 FOR UPDATE", journal_params);
    if (!journal) return unexpected(journal.error());
    if (PQntuples(*journal) != 1) return unexpected(err("cell.result_journal_missing"));
    auto stream = id_at<StreamId>(journal->get(), 0, 0);
    auto partition = i64_at(journal->get(), 0, 1);
    auto codec = i64_at(journal->get(), 0, 2);
    auto payload = bytea_at(journal->get(), 0, 3);
    auto digest = content_at(journal->get(), 0, 4);
    if (!stream) return unexpected(stream.error());
    if (!partition) return unexpected(partition.error());
    if (!codec) return unexpected(codec.error());
    if (!payload) return unexpected(payload.error());
    if (!digest) return unexpected(digest.error());
    if (*stream != claim.stream.stream ||
        *partition != static_cast<std::int64_t>(partition_for(claim.stream).value) ||
        *codec != static_cast<std::int64_t>(request.record.codec_version) ||
        *payload != request.record.payload || *digest != request.record.payload_digest ||
        sha256(*payload) != *digest) {
        return unexpected(err("cell.result_conflict"));
    }
    auto encoded = encode_commit_batch(batch);
    if (!encoded) return unexpected(encoded.error());
    Params candidate_params;
    candidate_params.add_id(claim.stream.tenant);
    candidate_params.add_id(claim.task);
    candidate_params.add_i64(claim.generation.value);
    candidate_params.add_i64(claim.attempt.value);
    candidate_params.add_id(request.candidate.id);
    candidate_params.add_content(request.candidate.batch_digest);
    candidate_params.add_content(request.record.payload_digest);
    candidate_params.add_bytes(*encoded);
    auto candidate = exec_params(conn,
        "SELECT 1 FROM oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2 "
        "AND generation=$3 AND attempt=$4 AND candidate_id=$5 AND batch_digest=$6 "
        "AND original_payload_digest=$7 AND batch_bytes=$8::bytea FOR UPDATE", candidate_params);
    if (!candidate) return unexpected(candidate.error());
    if (PQntuples(*candidate) != 1) return unexpected(err("cell.candidate_conflict"));
    auto prevented = candidate_prevented(conn, claim);
    if (!prevented) return unexpected(prevented.error());
    if (*prevented) return unexpected(err("cell.candidate_never_install"));
    return {};
}

// Caller holds the task lock: serialize retained evidence against dispatch grants,
// including otherwise-idempotent intent/sent replays.
Result<void> reject_retained_dispatch(PgConn& conn, const TaskClaimRef& claim) {
    auto capable = has_result_journal(conn);
    if (!capable) return unexpected(capable.error());
    if (!*capable) return {};
    Params params;
    params.add_id(claim.stream.tenant);
    params.add_id(claim.stream.stream);
    params.add_id(claim.task);
    params.add_i64(claim.generation.value);
    params.add_i64(claim.attempt.value);
    auto row = exec_params(conn,
        "SELECT 1 FROM oly_cell.task_result_journal WHERE tenant_id = $1 AND stream_id = $2 "
        "AND task_id = $3 AND generation = $4 AND attempt = $5 AND installed_at_ms IS NULL", params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) != 0) return unexpected(err("cell.result_retained"));
    return {};
}

Result<void> fence_result_journal(PgConn& conn, PartitionId partition, OwnerEpoch epoch) {
    Params params;
    params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, params);
    if (!owner) return unexpected(owner.error());
    if (PQntuples(*owner) != 1) return unexpected(err("cell.partition_missing"));
    auto actual = i64_at(owner->get(), 0, 1);
    if (!actual) return unexpected(actual.error());
    if (*actual != epoch.value || text_at(owner->get(), 0, 2) != "active") {
        return unexpected(err("cell.stale_owner"));
    }
    return {};
}

// Successor operations use one lease and the same partition -> stream -> task -> journal
// -> root order. They authenticate saved evidence, never replay the root's old guard.
Result<void> validate_successor_request(const TaskInstallCandidateRequest& request) {
    auto shape = validate_claim_ref_shape(request.record.claim);
    if (!shape) return shape;
    const auto& record = request.record;
    if (record.codec_version == 0 || record.payload.empty() ||
        record.payload.size() > max_task_result_payload_bytes || request.candidate.id.is_nil() ||
        request.candidate.batch_digest.is_nil()) return unexpected(err("cell.invalid_result_record"));
    if (sha256(record.payload) != record.payload_digest) return unexpected(err("cell.result_digest_mismatch"));
    return {};
}

struct SuccessorRoot {
    CommitBatch batch;
    std::vector<std::byte> bytes;
    TaskResultRecord journal;
    Receipt receipt;
};

// A scan selects metadata under the partition lock in the same repeatable-read
// transaction. Stream and task authorization still run for each result.
struct SuccessorPageRow {
    PartitionId partition;
    OwnerEpoch epoch;
    std::size_t payload_bytes;
    std::size_t batch_bytes;
};

struct SuccessorPredecessor {
    const TaskResultRecord& record;
    const InstallCandidateRef& candidate;
};

enum class SuccessorRootMode { outstanding, installation_proof };

Result<SuccessorRoot> lock_successor_root(PgConn& conn, SuccessorPredecessor request,
                                        SuccessorRootMode mode = SuccessorRootMode::outstanding,
                                        const SuccessorPageRow* scanned = nullptr) {
    const auto& record = request.record;
    const auto& claim = record.claim;
    const auto partition = partition_for(claim.stream);
    if (scanned) {
        if (partition != scanned->partition || claim.epoch != scanned->epoch || !record.payload.empty())
            return unexpected(err("cell.task_scope_mismatch"));
    } else {
        auto fenced = fence_result_journal(conn, partition, claim.epoch);
        if (!fenced) return unexpected(fenced.error());
    }
    auto authorized = check_dispatch_authorization(conn, claim.stream, claim.task);
    if (!authorized) return unexpected(authorized.error());
    auto task = read_dispatch_task_row(conn, claim.stream, claim.task);
    if (!task) return unexpected(task.error());
    if (task->stream != claim.stream.stream || task->partition != partition.value) {
        return unexpected(err("cell.task_scope_mismatch"));
    }
    if (task->generation != claim.generation.value) return unexpected(err("cell.stale_generation"));
    if (task->attempt != claim.attempt.value) return unexpected(err("cell.stale_attempt"));
    if (task->state != "claimed" && task->state != "dispatching" && task->state != "unknown" &&
        task->state != "result" &&
        !(mode == SuccessorRootMode::installation_proof && task->state == "terminal")) {
        return unexpected(err("cell.task_not_installable"));
    }
    Params scope;
    scope.add_id(claim.stream.tenant);
    scope.add_id(claim.task);
    scope.add_i64(claim.generation.value);
    scope.add_i64(claim.attempt.value);
    auto journal = exec_params(conn,
        "SELECT stream_id,partition_id,codec_version,payload,payload_digest,installed_at_ms IS NOT NULL "
        "FROM oly_cell.task_result_journal WHERE tenant_id=$1 AND task_id=$2 "
        "AND generation=$3 AND attempt=$4 FOR UPDATE", scope);
    if (!journal) return unexpected(journal.error());
    if (PQntuples(*journal) != 1) return unexpected(err("cell.result_journal_missing"));
    auto stream = id_at<StreamId>(journal->get(), 0, 0);
    auto part = i64_at(journal->get(), 0, 1);
    auto codec = i64_at(journal->get(), 0, 2);
    auto payload = bytea_at(journal->get(), 0, 3);
    auto digest = content_at(journal->get(), 0, 4);
    auto journal_installed = bool_at(journal->get(), 0, 5);
    if (!stream) return unexpected(stream.error());
    if (!part) return unexpected(part.error());
    if (!codec) return unexpected(codec.error());
    if (!payload) return unexpected(payload.error());
    if (!digest) return unexpected(digest.error());
    if (!journal_installed) return unexpected(journal_installed.error());
    if (*stream != claim.stream.stream || *part != partition.value) return unexpected(err("cell.task_scope_mismatch"));
    if (*codec != record.codec_version || *digest != record.payload_digest ||
        (scanned ? payload->size() != scanned->payload_bytes : *payload != record.payload) ||
        sha256(*payload) != *digest) return unexpected(err("cell.result_conflict"));
    if (*journal_installed && mode == SuccessorRootMode::outstanding) {
        return unexpected(err("cell.result_installation_unproven"));
    }
    auto row = exec_params(conn,
        "SELECT stream_id,partition_id,original_payload_digest,candidate_id,batch_digest,batch_bytes,"
        "installed_at_ms IS NOT NULL,confirmed_at_ms IS NOT NULL,prevented_at_ms IS NOT NULL,"
        "created_epoch,prevention_epoch FROM oly_cell.task_install_candidates "
        "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 FOR UPDATE", scope);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) != 1) return unexpected(err("cell.candidate_conflict"));
    auto root_stream = id_at<StreamId>(row->get(), 0, 0);
    auto root_partition = i64_at(row->get(), 0, 1);
    auto original_digest = content_at(row->get(), 0, 2);
    auto id = id_at<CommandId>(row->get(), 0, 3);
    auto batch_digest = content_at(row->get(), 0, 4);
    auto bytes = bytea_at(row->get(), 0, 5);
    auto installed = bool_at(row->get(), 0, 6);
    auto confirmed = bool_at(row->get(), 0, 7);
    auto prevented = bool_at(row->get(), 0, 8);
    auto created = i64_at(row->get(), 0, 9);
    auto prevention_epoch = optional_i64_at(row->get(), 0, 10);
    if (!root_stream) return unexpected(root_stream.error());
    if (!root_partition) return unexpected(root_partition.error());
    if (!original_digest) return unexpected(original_digest.error());
    if (!id) return unexpected(id.error());
    if (!batch_digest) return unexpected(batch_digest.error());
    if (!bytes) return unexpected(bytes.error());
    if (!installed) return unexpected(installed.error());
    if (!confirmed) return unexpected(confirmed.error());
    if (!prevented) return unexpected(prevented.error());
    if (!created) return unexpected(created.error());
    if (!prevention_epoch) return unexpected(prevention_epoch.error());
    if (*root_stream != claim.stream.stream || *root_partition != partition.value ||
        *original_digest != record.payload_digest || *id != request.candidate.id ||
        *batch_digest != request.candidate.batch_digest) return unexpected(err("cell.candidate_conflict"));
    if (*installed || *confirmed) return unexpected(err("cell.candidate_already_installed"));
    if (!*prevented || !*prevention_epoch || **prevention_epoch <= 0) {
        return unexpected(err("cell.successor_predecessor_not_prevented"));
    }
    if (*created <= 0 || bytes->empty() || bytes->size() > max_commit_batch_payload_bytes ||
        sha256(*bytes) != *batch_digest) return unexpected(err("cell.storage_corrupt", "invalid successor root"));
    auto batch = decode_commit_batch(*bytes);
    if (!batch) return unexpected(batch.error());
    auto canonical = encode_commit_batch(*batch);
    if (!canonical) return unexpected(canonical.error());
    auto expected = install_candidate_ref(TaskResultKey{claim.stream, claim.task, claim.generation, claim.attempt}, *batch);
    if (!expected || *expected != request.candidate || *canonical != *bytes) return unexpected(err("cell.candidate_conflict"));
    if (batch->identity.key.resource != claim.stream || batch->guard.partition != partition ||
        batch->guard.epoch.value <= 0) return unexpected(err("cell.task_scope_mismatch"));
    auto identity_shape = validate_identity_shape(batch->identity);
    if (!identity_shape) return unexpected(identity_shape.error());
    const auto& key = batch->identity.key;
    Params origin;
    origin.add_id(claim.stream.tenant);
    origin.add_id(claim.task);
    origin.add_id(key.principal);
    origin.add(key.action);
    origin.add_id(key.command);
    auto match = exec_params(conn, "SELECT 1 FROM oly_cell.tasks WHERE tenant_id=$1 AND task_id=$2 "
        "AND origin_principal_id=$3 AND origin_action=$4 AND origin_command_id=$5", origin);
    if (!match) return unexpected(match.error());
    if (PQntuples(*match) != 1) return unexpected(err("cell.identity_conflict"));
    Params receipt_params;
    receipt_params.add_id(key.resource.tenant);
    receipt_params.add_id(key.principal);
    receipt_params.add_id(key.resource.stream);
    receipt_params.add(key.action);
    receipt_params.add_id(key.command);
    const auto sql = receipt_select_sql(false);
    auto receipt = exec_params(conn, sql.c_str(), receipt_params);
    if (!receipt) return unexpected(receipt.error());
    if (PQntuples(*receipt) != 1) return unexpected(err("cell.receipt_missing"));
    auto parsed = receipt_from_row(receipt->get(), 0);
    if (!parsed) return unexpected(parsed.error());
    auto retry = validate_retry(parsed->receipt, batch->identity, batch->digest);
    if (!retry) return unexpected(retry.error());
    if (parsed->partition_id != static_cast<std::int32_t>(partition.value)) return unexpected(err("cell.task_scope_mismatch"));
    if (mode == SuccessorRootMode::outstanding &&
        (is_terminal(parsed->receipt.state) || parsed->receipt.terminal_at || parsed->receipt.reconciliation_pending)) {
        return unexpected(err("cell.result_installation_unproven"));
    }
    return SuccessorRoot{std::move(*batch), std::move(*bytes),
        TaskResultRecord{claim, record.codec_version, std::move(*payload), *digest},
        std::move(parsed->receipt)};
}

Result<std::optional<TaskInstallCandidate>> read_successor_proposal(
    PgConn& conn, SuccessorPredecessor request, SuccessorRoot& root,
    const SuccessorPageRow* scanned = nullptr) {
    const auto& record = request.record;
    const auto& claim = record.claim;
    Params scope;
    scope.add_id(claim.stream.tenant);
    scope.add_id(claim.task);
    scope.add_i64(claim.generation.value);
    scope.add_i64(claim.attempt.value);
    auto row = exec_params(conn,
        "SELECT stream_id,partition_id,original_payload_digest,predecessor_id,predecessor_batch_digest,"
        "candidate_id,batch_digest,batch_bytes,created_epoch FROM oly_cell.task_candidate_successor_proposals "
        "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 FOR UPDATE", scope);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) == 0) return std::optional<TaskInstallCandidate>{};
    if (PQntuples(*row) != 1) return unexpected(err("cell.storage_corrupt", "duplicate successor proposal"));
    auto stream = id_at<StreamId>(row->get(), 0, 0);
    auto partition = i64_at(row->get(), 0, 1);
    auto original = content_at(row->get(), 0, 2);
    auto predecessor = id_at<CommandId>(row->get(), 0, 3);
    auto predecessor_digest = content_at(row->get(), 0, 4);
    auto id = id_at<CommandId>(row->get(), 0, 5);
    auto digest = content_at(row->get(), 0, 6);
    auto bytes = bytea_at(row->get(), 0, 7);
    auto created = i64_at(row->get(), 0, 8);
    if (!stream) return unexpected(stream.error());
    if (!partition) return unexpected(partition.error());
    if (!original) return unexpected(original.error());
    if (!predecessor) return unexpected(predecessor.error());
    if (!predecessor_digest) return unexpected(predecessor_digest.error());
    if (!id) return unexpected(id.error());
    if (!digest) return unexpected(digest.error());
    if (!bytes) return unexpected(bytes.error());
    if (!created) return unexpected(created.error());
    if (*stream != claim.stream.stream || *partition != partition_for(claim.stream).value ||
        *original != record.payload_digest || *predecessor != request.candidate.id ||
        *predecessor_digest != request.candidate.batch_digest || *id == *predecessor ||
        *digest == *predecessor_digest || *bytes == root.bytes || *created <= 0 ||
        (scanned && bytes->size() != scanned->batch_bytes) ||
        bytes->empty() || bytes->size() > max_commit_batch_payload_bytes || sha256(*bytes) != *digest) {
        return unexpected(err("cell.storage_corrupt", "invalid successor proposal"));
    }
    auto batch = decode_commit_batch(*bytes);
    if (!batch) return unexpected(batch.error());
    auto canonical = encode_commit_batch(*batch);
    if (!canonical) return unexpected(canonical.error());
    auto required = check_required_permissions(batch->guard.required_permissions);
    if (!required) return unexpected(required.error());
    auto expected = install_candidate_ref(TaskResultKey{claim.stream, claim.task, claim.generation, claim.attempt}, *batch);
    if (!expected || expected->id != *id || expected->batch_digest != *digest || *canonical != *bytes) {
        return unexpected(err("cell.storage_corrupt", "successor reference mismatch"));
    }
    if (!same_identity(batch->identity, root.batch.identity) || batch->digest.version != root.batch.digest.version ||
        batch->digest.hash != root.batch.digest.hash) return unexpected(err("cell.identity_conflict"));
    if (batch->guard.partition != partition_for(claim.stream) || batch->guard.epoch.value != *created) {
        return unexpected(err("cell.storage_corrupt", "successor guard scope mismatch"));
    }
    return std::optional<TaskInstallCandidate>{TaskInstallCandidate{
        std::move(root.journal), InstallCandidateRef{*id, *digest}, std::move(*batch), OwnerEpoch{*created}, false}};
}

Result<void> require_successor_installation(PgConn& conn) {
    auto row = simple_query(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=10 "
        "AND candidate='0010_task_candidate_successor_installation')");
    if (!row) return unexpected(row.error());
    auto present = bool_at(row->get(), 0, 0);
    if (!present) return unexpected(present.error());
    if (!*present) return unexpected(err("cell.schema_upgrade_required", "successors require migration 0010"));
    return {};
}

Result<void> validate_successor_install_request(const TaskInstallSuccessorRequest& request) {
    auto shape = validate_successor_request({request.record, request.predecessor});
    if (!shape) return shape;
    if (request.successor.id.is_nil() || request.successor.batch_digest.is_nil() ||
        request.successor.id == request.predecessor.id ||
        request.successor.batch_digest == request.predecessor.batch_digest) {
        return unexpected(err("cell.successor_activation_conflict"));
    }
    return {};
}

Params successor_scope(const TaskInstallSuccessorRequest& request) {
    const auto& claim = request.record.claim;
    Params scope;
    scope.add_id(claim.stream.tenant);
    scope.add_id(claim.task);
    scope.add_i64(claim.generation.value);
    scope.add_i64(claim.attempt.value);
    return scope;
}

struct ActivationTimes {
    OwnerEpoch activation_epoch;
    UnixMillis activated_at;
    std::optional<OwnerEpoch> installed_epoch;
    std::optional<UnixMillis> installed_at;
    std::optional<UnixMillis> confirmed_at;
};

struct SuccessorState {
    TaskInstallCandidate proposal;
    std::optional<ActivationTimes> activation;
    std::optional<Receipt> receipt;

    // Keep one owner for the large journal and proposal until returning the result.
    TaskInstallSuccessorActivation take_activation() && {
        return {std::move(proposal), activation->activation_epoch, activation->activated_at,
                activation->installed_epoch, activation->installed_at, activation->confirmed_at};
    }
};

// This path admits terminal tasks only to prove an already-installed link. It never
// applies an outstanding-only root check to installed lookup or positive confirmation.
Result<SuccessorState> lock_successor_state(PgConn& conn, const TaskInstallSuccessorRequest& request,
                                            const SuccessorPageRow* scanned = nullptr) {
    if (!scanned) {
        auto capable = require_successor_installation(conn);
        if (!capable) return unexpected(capable.error());
    }
    const SuccessorPredecessor predecessor{request.record, request.predecessor};
    auto root = lock_successor_root(conn, predecessor, SuccessorRootMode::installation_proof, scanned);
    if (!root) return unexpected(root.error());
    auto proposal = read_successor_proposal(conn, predecessor, *root, scanned);
    if (!proposal) return unexpected(proposal.error());
    if (!*proposal || (**proposal).candidate != request.successor) {
        return unexpected(err("cell.successor_activation_conflict"));
    }
    auto scope = successor_scope(request);
    auto row = exec_params(conn,
        "SELECT stream_id,partition_id,original_payload_digest,predecessor_id,predecessor_batch_digest,"
        "candidate_id,batch_digest,activation_epoch,activated_at_ms,installed_epoch,installed_at_ms,confirmed_at_ms "
        "FROM oly_cell.task_candidate_successor_activations WHERE tenant_id=$1 AND task_id=$2 "
        "AND generation=$3 AND attempt=$4 FOR UPDATE", scope);
    if (!row) return unexpected(row.error());
    SuccessorState state{std::move(**proposal), std::nullopt, std::nullopt};
    if (PQntuples(*row) == 1) {
        auto stream = id_at<StreamId>(row->get(), 0, 0);
        auto partition = i64_at(row->get(), 0, 1);
        auto original = content_at(row->get(), 0, 2);
        auto pred = id_at<CommandId>(row->get(), 0, 3);
        auto pred_digest = content_at(row->get(), 0, 4);
        auto id = id_at<CommandId>(row->get(), 0, 5);
        auto digest = content_at(row->get(), 0, 6);
        auto epoch = i64_at(row->get(), 0, 7);
        auto activated = i64_at(row->get(), 0, 8);
        auto installed_epoch = optional_i64_at(row->get(), 0, 9);
        auto installed = optional_i64_at(row->get(), 0, 10);
        auto confirmed = optional_i64_at(row->get(), 0, 11);
        if (!stream) return unexpected(stream.error());
        if (!partition) return unexpected(partition.error());
        if (!original) return unexpected(original.error());
        if (!pred) return unexpected(pred.error());
        if (!pred_digest) return unexpected(pred_digest.error());
        if (!id) return unexpected(id.error());
        if (!digest) return unexpected(digest.error());
        if (!epoch) return unexpected(epoch.error());
        if (!activated) return unexpected(activated.error());
        if (!installed_epoch) return unexpected(installed_epoch.error());
        if (!installed) return unexpected(installed.error());
        if (!confirmed) return unexpected(confirmed.error());
        if (*stream != request.record.claim.stream.stream ||
            *partition != partition_for(request.record.claim.stream).value ||
            *original != request.record.payload_digest || *pred != request.predecessor.id ||
            *pred_digest != request.predecessor.batch_digest || *id != request.successor.id ||
            *digest != request.successor.batch_digest || *epoch <= 0 ||
            installed_epoch->has_value() != installed->has_value() ||
            (*installed_epoch && **installed_epoch <= 0) || (*confirmed && !*installed)) {
            return unexpected(err("cell.successor_activation_conflict"));
        }
        state.proposal.installed = installed->has_value();
        ActivationTimes activation{OwnerEpoch{*epoch}, UnixMillis{*activated}};
        if (*installed_epoch) activation.installed_epoch = OwnerEpoch{**installed_epoch};
        if (*installed) activation.installed_at = UnixMillis{**installed};
        if (*confirmed) activation.confirmed_at = UnixMillis{**confirmed};
        state.activation = std::move(activation);
    } else if (PQntuples(*row) != 0) {
        return unexpected(err("cell.storage_corrupt", "duplicate successor activation"));
    }
    // Positive current-state proof also rejects missing dependencies and installed
    // journal/task without activation; never turn installation into false absence.
    auto proof = exec_params(conn,
        "SELECT oly_cell.successor_prevention_valid(c) FROM oly_cell.task_install_candidates c "
        "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4", scope);
    if (!proof) return unexpected(proof.error());
    if (PQntuples(*proof) != 1) return unexpected(err("cell.successor_installation_unproven"));
    auto valid = bool_at(proof->get(), 0, 0);
    if (!valid) return unexpected(valid.error());
    if (!*valid) return unexpected(err("cell.successor_installation_unproven"));
    const auto& batch = state.proposal.batch;
    const auto& key = batch.identity.key;
    // The stream lock serializes receipt updates. The root read authenticated this
    // receipt, and the proposal must have the identical command and request digest.
    auto& receipt = root->receipt;
    auto retry = validate_retry(receipt, batch.identity, batch.digest);
    if (!retry) return unexpected(retry.error());
    auto admitted = check_admission_permissions(conn, key, batch.guard.required_permissions);
    if (!admitted) return unexpected(admitted.error());
    if (state.proposal.installed) {
        if (!is_terminal(receipt.state) || !receipt.terminal_at ||
            receipt.reconciliation_pending || !receipt.result_version ||
            receipt.result != batch.result || receipt.state != batch.terminal_state ||
            receipt.result_code != batch.result_code) {
            return unexpected(err("cell.successor_installation_unproven"));
        }
        state.receipt = std::move(receipt);
    } else if (is_terminal(receipt.state) || receipt.terminal_at ||
               receipt.reconciliation_pending) {
        return unexpected(err("cell.successor_installation_unproven"));
    }
    return state;
}

Result<void> check_successor_fresh_guard(PgConn& conn, const TaskInstallCandidate& proposal) {
    const auto& batch = proposal.batch;
    if (batch.guard.epoch != proposal.record.claim.epoch) return unexpected(err("cell.stale_owner"));
    Params scope;
    scope.add_id(proposal.record.claim.stream.tenant);
    scope.add_id(proposal.record.claim.stream.stream);
    auto head = exec_params(conn, kStreamLockSql, scope);
    if (!head) return unexpected(head.error());
    if (PQntuples(*head) != 1) return unexpected(err("cell.stream_missing"));
    for (int i = 0; i < 4; ++i) {
        auto actual = i64_at(head->get(), 0, i);
        if (!actual) return unexpected(actual.error());
        const std::int64_t expected[] = {batch.guard.expected.head.value, batch.guard.expected.state.value,
            batch.guard.expected.policy.value, batch.guard.expected.acl.value};
        if (*actual != expected[i]) return unexpected(err("cell.version_conflict"));
    }
    auto permissions = read_stream_effective_permissions(
        conn, batch.identity.key.resource, batch.identity.key.principal);
    if (!permissions) return unexpected(permissions.error());
    return check_permissions(*permissions, batch.guard.required_permissions);
}

Result<void> prebind_successor_installation(PgConn& conn, const TaskInstallSuccessorRequest& request,
                                           const CommitBatch& batch) {
    auto scope = successor_scope(request);
    scope.add_i64(request.record.claim.epoch.value);
    scope.add_id(batch.identity.key.principal);
    scope.add(batch.identity.key.action);
    scope.add_id(batch.identity.key.command);
    scope.add_content(batch.digest.hash);
    auto row = exec_params(conn,
        "UPDATE oly_cell.task_candidate_successor_activations SET installed_epoch=$5,"
        "installed_at_ms=oly_cell.wall_ms(),installed_principal_id=$6,installed_action=$7,"
        "installed_command_id=$8,installed_request_digest=$9 WHERE tenant_id=$1 AND task_id=$2 "
        "AND generation=$3 AND attempt=$4 AND installed_at_ms IS NULL RETURNING 1", scope);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) != 1) return unexpected(err("cell.successor_installation_unproven"));
    return {};
}

// Called only after task termination inside the BUSINESS transaction. A terminal
// receipt replay cannot attach an outstanding record to an unrelated old receipt.
Result<void> install_journal_result(PgConn& conn, const CommitBatch& batch, TaskId task,
                                    Generation generation, bool replay) {
    auto capable = has_result_journal(conn);
    if (!capable) return unexpected(capable.error());
    if (!*capable) return {};
    const auto& key = batch.identity.key;
    Params params;
    params.add_id(key.resource.tenant);
    params.add_id(task);
    params.add_id(key.resource.stream);
    params.add_i64(generation.value);
    params.add_id(key.principal);
    params.add(key.action);
    params.add_id(key.command);
    params.add_content(batch.digest.hash);
    auto row = exec_params(conn,
        "SELECT j.installed_at_ms IS NOT NULL, "
        "coalesce(j.installed_principal_id = $5::bytea AND j.installed_action = $6 "
        "AND j.installed_command_id = $7::bytea AND j.installed_request_digest = $8::bytea, false) "
        "FROM oly_cell.task_result_journal j JOIN oly_cell.tasks t "
        "ON t.tenant_id = j.tenant_id AND t.task_id = j.task_id "
        "AND t.stream_id = j.stream_id AND t.generation = j.generation AND t.attempt = j.attempt "
        "WHERE j.tenant_id = $1 AND j.task_id = $2 AND j.stream_id = $3 AND j.generation = $4 "
        "FOR UPDATE OF j", params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) == 0) return {};
    auto installed = bool_at(row->get(), 0, 0);
    auto matches = bool_at(row->get(), 0, 1);
    if (!installed) return unexpected(installed.error());
    if (!matches) return unexpected(matches.error());
    if (*installed) {
        if (replay && *matches) return {};
        return unexpected(err("cell.result_installation_unproven"));
    }
    if (replay) return unexpected(err("cell.result_installation_unproven",
                                      "terminal receipt cannot acknowledge an outstanding result"));
    auto update = exec_params(conn,
        "UPDATE oly_cell.task_result_journal j SET installed_at_ms = oly_cell.wall_ms(), "
        "installed_principal_id = $5, installed_action = $6, installed_command_id = $7, "
        "installed_request_digest = $8 FROM oly_cell.tasks t "
        "WHERE j.tenant_id = $1 AND j.task_id = $2 AND j.stream_id = $3 AND j.generation = $4 "
        "AND t.tenant_id = j.tenant_id AND t.task_id = j.task_id AND t.stream_id = j.stream_id "
        "AND t.generation = j.generation AND t.attempt = j.attempt AND t.state = 'terminal' "
        "AND j.installed_at_ms IS NULL RETURNING 1", params);
    if (!update) return unexpected(update.error());
    if (PQntuples(*update) != 1) return unexpected(err("cell.result_installation_unproven"));
    return {};
}

Result<void> bind_candidate_installation(PgConn& conn, const CommitBatch& batch,
                                         const TaskInstallCandidateRequest& request,
                                         bool replay) {
    const auto& claim = request.record.claim;
    const auto& key = batch.identity.key;
    Params params;
    params.add_id(claim.stream.tenant);
    params.add_id(claim.task);
    params.add_i64(claim.generation.value);
    params.add_i64(claim.attempt.value);
    params.add_id(request.candidate.id);
    params.add_content(request.candidate.batch_digest);
    params.add_content(request.record.payload_digest);
    params.add_id(key.principal);
    params.add(key.action);
    params.add_id(key.command);
    params.add_content(batch.digest.hash);
    auto updated = exec_params(conn,
        "UPDATE oly_cell.task_install_candidates SET installed_at_ms=oly_cell.wall_ms(), "
        "installed_principal_id=$8, installed_action=$9, installed_command_id=$10, "
        "installed_request_digest=$11 WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 "
        "AND attempt=$4 AND candidate_id=$5 AND batch_digest=$6 AND original_payload_digest=$7 "
        "AND installed_at_ms IS NULL RETURNING 1", params);
    if (!updated) return unexpected(updated.error());
    if (PQntuples(*updated) == 1) return {};
    if (!replay) return unexpected(err("cell.result_installation_unproven"));
    auto existing = exec_params(conn,
        "SELECT installed_at_ms IS NOT NULL AND installed_principal_id=$8::bytea "
        "AND installed_action=$9 AND installed_command_id=$10::bytea "
        "AND installed_request_digest=$11::bytea FROM oly_cell.task_install_candidates "
        "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 "
        "AND candidate_id=$5 AND batch_digest=$6 AND original_payload_digest=$7 FOR UPDATE", params);
    if (!existing) return unexpected(existing.error());
    if (PQntuples(*existing) != 1) return unexpected(err("cell.candidate_conflict"));
    auto matches = bool_at(existing->get(), 0, 0);
    if (!matches) return unexpected(matches.error());
    if (!*matches) return unexpected(err("cell.result_installation_unproven"));
    return {};
}

// Locks the task row and terminalizes it inside the caller's transaction. A generation
// mismatch or a non-installable state rejects the whole result batch, so facts, receipt and
// task state are never committed partially. A task_attempts row for the current attempt is
// resolved (dispatching/unknown -> result -> terminal) when present; its dispatch-intent
// fields are immutable and remain the reconciliation evidence.
Result<void> terminate_task_for_install(PgConn& conn, const StreamKey& stream, TaskId task_id,
                                        Generation expected,
                                        const std::vector<std::byte>& result_bytes,
                                        bool allow_already_terminal) {
    Params task_params;
    task_params.add_id(stream.tenant);
    task_params.add_id(task_id);
    auto row = exec_params(conn, kTaskLockSql, task_params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.task_missing", task_id.str()));
    }
    auto stream_id = id_at<StreamId>(row->get(), 0, 0);
    auto partition_id = i64_at(row->get(), 0, 1);
    const std::string state = text_at(row->get(), 0, 2);
    auto generation = i64_at(row->get(), 0, 3);
    auto attempt = i64_at(row->get(), 0, 4);
    if (!stream_id) return unexpected(stream_id.error());
    if (!partition_id) return unexpected(partition_id.error());
    if (!generation) return unexpected(generation.error());
    if (!attempt) return unexpected(attempt.error());
    if (*stream_id != stream.stream) {
        return unexpected(err("cell.task_scope_mismatch", task_id.str()));
    }
    if (*partition_id != static_cast<std::int64_t>(partition_for(stream).value)) {
        return unexpected(err("cell.storage_corrupt", "task partition does not match stream"));
    }
    if (*generation <= 0 || *attempt < 0) {
        return unexpected(err("cell.storage_corrupt", "invalid task generation/attempt"));
    }
    if (*generation != expected.value) {
        return unexpected(err("cell.stale_generation", task_id.str()));
    }
    if (state == "terminal") {
        // A terminal task can only be acknowledged by a replay of the receipt that
        // installed a result; a user-cancelled task has terminal state without any
        // installed result and must never be acknowledged. Do not compare caller
        // reconstructed batch fields: the replay contract binds identity and digest.
        if (!allow_already_terminal) {
            return unexpected(err("cell.task_not_installable", "task is already terminal"));
        }
        Params result_params;
        result_params.add_id(stream.tenant);
        result_params.add_id(task_id);
        auto stored = exec_params(conn,
            "SELECT result IS NOT NULL FROM oly_cell.tasks WHERE tenant_id=$1 AND task_id=$2",
            result_params);
        if (!stored) return unexpected(stored.error());
        if (PQntuples(*stored) != 1) {
            return unexpected(err("cell.task_missing", task_id.str()));
        }
        auto installed = bool_at(stored->get(), 0, 0);
        if (!installed) return unexpected(installed.error());
        if (!*installed) {
            return unexpected(err("cell.task_not_installable", "terminal task has no installed result"));
        }
        return {};
    }
    if (state != "claimed" && state != "dispatching" && state != "unknown" && state != "result") {
        return unexpected(err("cell.task_not_installable", state));
    }

    Params attempt_params;
    attempt_params.add_id(stream.tenant);
    attempt_params.add_id(task_id);
    attempt_params.add_i64(*attempt);
    auto attempt_row = exec_params(conn, kAttemptReadSql, attempt_params);
    if (!attempt_row) return unexpected(attempt_row.error());
    const bool has_attempt = PQntuples(*attempt_row) == 1;
    if (has_attempt) {
        const std::string attempt_state = text_at(attempt_row->get(), 0, 0);
        if (attempt_state == "dispatching" || attempt_state == "unknown") {
            Params update;
            update.add_id(stream.tenant);
            update.add_id(task_id);
            update.add_i64(*attempt);
            update.add("result");
            update.add_bytes(result_bytes);
            auto resolved = exec_params(conn, kAttemptResolveSql, update);
            if (!resolved) return unexpected(resolved.error());
            if (PQntuples(*resolved) != 1) {
                return unexpected(err("cell.storage_corrupt", "attempt result transition failed"));
            }
        } else if (attempt_state != "result" && attempt_state != "terminal") {
            return unexpected(err("cell.storage_corrupt", "unknown attempt state"));
        }
    }

    // dispatching/unknown cannot jump to terminal directly: the trigger requires the
    // result state first. claimed and result can terminalize in one step.
    if (state == "dispatching" || state == "unknown") {
        Params update;
        update.add_id(stream.tenant);
        update.add_id(task_id);
        update.add_i64(*generation);
        update.add_bytes(result_bytes);
        update.add(state);
        auto intermediate = exec_params(conn, kTaskInstallResultSql, update);
        if (!intermediate) return unexpected(intermediate.error());
        if (PQntuples(*intermediate) != 1) {
            return unexpected(err("cell.storage_corrupt", "task result transition failed"));
        }
    }
    Params terminal;
    terminal.add_id(stream.tenant);
    terminal.add_id(task_id);
    terminal.add_i64(*generation);
    terminal.add_bytes(result_bytes);
    auto finalized = exec_params(conn, kTaskInstallTerminalSql, terminal);
    if (!finalized) return unexpected(finalized.error());
    if (PQntuples(*finalized) != 1) {
        return unexpected(err("cell.storage_corrupt", "task terminal transition failed"));
    }
    if (has_attempt) {
        // Terminal task => its recorded attempt is resolved too, so receipt GC is not
        // blocked by an unresolved dispatch row.
        Params attempt_terminal;
        attempt_terminal.add_id(stream.tenant);
        attempt_terminal.add_id(task_id);
        attempt_terminal.add_i64(*attempt);
        auto attempt_finalized = exec_params(conn, kAttemptTerminalSql, attempt_terminal);
        if (!attempt_finalized) return unexpected(attempt_finalized.error());
        if (PQntuples(*attempt_finalized) != 1) {
            return unexpected(err("cell.storage_corrupt", "attempt terminal transition failed"));
        }
    }
    return {};
}

} // namespace

PgCommitObservation classify_pg_commit_reply(PgCommitReplyKind reply, bool connection_healthy,
                                             bool transaction_idle, std::string_view sqlstate) {
    if (reply == PgCommitReplyKind::command_ok) return PgCommitObservation::confirmed;
    if (reply != PgCommitReplyKind::server_error) return PgCommitObservation::unknown;
    // Only a server-side ERROR on a healthy, idle connection positively proves that the
    // transaction did not commit. Timeouts/cancels/shutdowns/class-08 are unknown.
    if (!connection_healthy || !transaction_idle || sqlstate.empty()) {
        return PgCommitObservation::unknown;
    }
    if (is_class_08(sqlstate) || is_cancel_or_shutdown(sqlstate)) {
        return PgCommitObservation::unknown;
    }
    return PgCommitObservation::not_committed;
}

struct PostgresCellStore::Impl {
    struct Slot {
        explicit Slot(const PostgresStoreOptions& options_in) : options(options_in) {}

        Result<void> ensure_connected() {
            if (conn && !conn->unusable && PQstatus(conn->raw) == CONNECTION_OK &&
                PQtransactionStatus(conn->raw) == PQTRANS_IDLE) return {};
            conn.reset();
            auto replacement = make_connection(options);
            if (!replacement) return unexpected(replacement.error());
            conn = std::move(*replacement);
            return {};
        }

        PostgresStoreOptions options;
        std::unique_ptr<PgConn> conn;
    };

    // A lease owns its slot across connection setup and the entire transaction. The
    // pool only transfers indices; no PGconn is ever shared by concurrent operations.
    class Lease {
    public:
        Lease(Impl& owner, std::size_t index) noexcept : owner_(&owner), index_(index) {}
        Lease(Lease&& other) noexcept : owner_(std::exchange(other.owner_, nullptr)), index_(other.index_) {}
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease& operator=(Lease&&) = delete;
        ~Lease() { if (owner_) owner_->release(index_); }

        Result<void> ensure_connected() { return owner_->slots[index_].ensure_connected(); }
        PgConn& connection() { return *owner_->slots[index_].conn; }
        const PostgresStoreOptions& options() const { return owner_->slots[index_].options; }
        void drop_connection() noexcept { owner_->slots[index_].conn.reset(); }

    private:
        Impl* owner_;
        std::size_t index_;
    };

    explicit Impl(PostgresStoreOptions options) {
        const auto count = static_cast<std::size_t>(options.pool_size);
        slots.reserve(count);
        available.reserve(count); // Returning a lease must not allocate.
        for (std::size_t index = 0; index < count; ++index) {
            slots.emplace_back(options);
            available.push_back(count - index - 1); // Slot zero is borrowed first.
        }
    }

    Result<Lease> acquire() {
        const auto deadline = PgClock::now() +
            std::chrono::milliseconds(slots.front().options.pool_acquire_timeout_ms);
        std::unique_lock<std::mutex> lock(pool_mutex);
        if (!pool_ready.wait_until(lock, deadline, [&] { return !available.empty(); })) {
            return unexpected(err("cell.pool_exhausted", "PostgreSQL connection pool acquire deadline exceeded"));
        }
        const auto index = available.back();
        available.pop_back();
        return Lease(*this, index);
    }

    void release(std::size_t index) noexcept {
        // No network calls or connection destruction under the pool mutex. An early
        // return/exception must not leak a live transaction into the next borrower.
        auto& conn = slots[index].conn;
        if (conn && (conn->unusable || PQstatus(conn->raw) != CONNECTION_OK ||
                     PQtransactionStatus(conn->raw) != PQTRANS_IDLE)) conn.reset();
        {
            std::lock_guard<std::mutex> lock(pool_mutex);
            available.push_back(index);
        }
        pool_ready.notify_one();
    }

    std::mutex pool_mutex;
    std::condition_variable pool_ready;
    std::vector<Slot> slots;
    std::vector<std::size_t> available;
};

PostgresCellStore::PostgresCellStore(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
PostgresCellStore::~PostgresCellStore() = default;

Result<std::unique_ptr<PostgresCellStore>> PostgresCellStore::open(PostgresStoreOptions options) {
    if (options.connection_string.empty()) {
        return unexpected(err("cell.invalid_dsn", "connection string is empty"));
    }
    if (options.connect_timeout_seconds < 0 || options.statement_timeout_ms < 0 ||
        options.lock_timeout_ms < 0 || options.client_query_timeout_ms <= 0 ||
        options.pool_size < 1 || options.pool_size > 64 || options.pool_acquire_timeout_ms <= 0) {
        return unexpected(err("cell.invalid_options", "server timeouts must be non-negative, client timeouts positive, and pool size within 1..64"));
    }
    auto impl = std::make_unique<Impl>(std::move(options));
    // Verify one real connection immediately, independent of the configured slot count.
    // Remaining slots connect lazily with the existing bounded connection/query helpers.
    auto connected = impl->slots.front().ensure_connected();
    if (!connected) return unexpected(connected.error());
    return std::unique_ptr<PostgresCellStore>(new PostgresCellStore(std::move(impl)));
}

Result<AuthorityRead> PostgresCellStore::authority(const StreamKey& stream, PrincipalId reader,
                                                   std::uint64_t required_permissions) {
    if (stream.tenant.is_nil() || stream.stream.is_nil() || reader.is_nil()) {
        return unexpected(err("cell.invalid_command"));
    }
    auto required = check_required_permissions(required_permissions);
    if (!required) return unexpected(required.error());

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<AuthorityRead> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };

    const PartitionId partition = partition_for(stream);
    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionReadSql, partition_params);
    if (!owner) return fail(owner.error());
    if (PQntuples(*owner) != 1) return fail(err("cell.partition_missing"));
    auto cell_id = id_at<CellId>(owner->get(), 0, 0);
    auto epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!cell_id) return fail(cell_id.error());
    if (!epoch) return fail(epoch.error());
    if (!phase) return fail(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active) {
        return fail(err("cell.stale_owner", "partition is not ACTIVE"));
    }
    if (*epoch <= 0) return fail(err("cell.stale_owner", "invalid owner epoch"));

    Params stream_params;
    stream_params.add_id(stream.tenant);
    stream_params.add_id(stream.stream);
    auto head = exec_params(conn, kStreamReadSql, stream_params);
    if (!head) return fail(head.error());
    if (PQntuples(*head) != 1) return fail(err("cell.stream_missing"));
    auto head_seq = i64_at(head->get(), 0, 0);
    auto state_rev = i64_at(head->get(), 0, 1);
    auto policy_rev = i64_at(head->get(), 0, 2);
    auto acl_rev = i64_at(head->get(), 0, 3);
    auto lifecycle = lifecycle_from(text_at(head->get(), 0, 4));
    if (!head_seq) return fail(head_seq.error());
    if (!state_rev) return fail(state_rev.error());
    if (!policy_rev) return fail(policy_rev.error());
    if (!acl_rev) return fail(acl_rev.error());
    if (!lifecycle) return fail(err("cell.storage_corrupt", "unknown lifecycle"));
    if (*lifecycle != Lifecycle::active) return fail(err("cell.lifecycle_denied"));

    auto effective = read_stream_effective_permissions(conn, stream, reader);
    if (!effective) return fail(effective.error());
    auto allowed = check_permissions(*effective, required_permissions);
    if (!allowed) return fail(allowed.error());

    auto evidence = collect_evidence(conn, lease->connection().instance, static_cast<std::uint64_t>(*epoch));
    if (!evidence) return fail(evidence.error());
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());

    AuthorityRead out;
    out.snapshot.owner = {partition, *cell_id, OwnerEpoch{*epoch}, PartitionPhase::active};
    out.snapshot.version = {Sequence{*head_seq}, Revision{*state_rev}, Revision{*policy_rev},
                            Revision{*acl_rev}};
    out.snapshot.lifecycle = *lifecycle;
    out.snapshot.permissions = *effective;
    out.evidence = std::move(*evidence);
    return out;
}

WriteOutcome PostgresCellStore::admit(const AdmissionRequest& request) {
    const CommandIdentity& identity = request.identity;
    auto shape = validate_identity_shape(identity);
    if (!shape) return NotCommitted{shape.error()};
    if (request.digest.version != request_digest_version || request.digest.hash.is_nil()) {
        return NotCommitted{err("cell.invalid_command", "invalid request digest")};
    }
    if (request.guard.partition != partition_for(identity.key.resource) ||
        request.guard.epoch.value <= 0 || request.guard.expected.head.value < 0 ||
        request.guard.expected.state.value < 0 || request.guard.expected.policy.value < 0 ||
        request.guard.expected.acl.value < 0 || request.guard.required_permissions == 0 ||
        (request.guard.required_permissions & permission_bit_63) != 0) {
        return NotCommitted{err("cell.invalid_admission", "invalid commit guard")};
    }
    if (request.canonical_input.size() > max_canonical_input_bytes) {
        return NotCommitted{err("cell.commit_too_large", "canonical input exceeds 1 MiB")};
    }
    if (request.execution_deadline && request.execution_deadline->value < 0) {
        return NotCommitted{err("cell.invalid_admission", "negative execution deadline")};
    }
    if (request.task) {
        if (request.task->task.is_nil()) {
            return NotCommitted{err("cell.invalid_task", "task id is nil")};
        }
        if (request.task->ready_at.value < 0) {
            return NotCommitted{err("cell.invalid_task", "negative task ready time")};
        }
        if (request.task->input_schema == 0 ||
            request.task->input_schema >
                static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
            return NotCommitted{err("cell.invalid_task", "task input schema must be within 1..INT32_MAX")};
        }
        if (request.task->input.size() > max_task_input_bytes) {
            return NotCommitted{err("cell.task_input_too_large", "task input exceeds 4 MiB")};
        }
        if (request.task->ticket && request.task->ticket->is_nil()) {
            return NotCommitted{err("cell.invalid_task", "nil task ticket")};
        }
    }
    if (request.charge) {
        if (!request.task) {
            return NotCommitted{err("cell.invalid_charge", "charge requires a task admission")};
        }
        if (request.charge->ticket.is_nil()) {
            return NotCommitted{err("cell.invalid_charge", "nil charge ticket")};
        }
        if (!request.task->ticket || request.task->ticket->is_nil() ||
            *request.task->ticket != request.charge->ticket) {
            return NotCommitted{err("cell.invalid_task", "charge ticket must match task ticket")};
        }
        if (request.charge->principal.is_nil() ||
            request.charge->principal != identity.key.principal) {
            return NotCommitted{err("cell.invalid_charge", "charge principal must match command principal")};
        }
        const auto& unit = request.charge->unit;
        if (unit.empty() || unit.size() > 64 || unit.find('\0') != std::string::npos) {
            return NotCommitted{err("cell.invalid_charge", "charge unit must be 1..64 bytes without NUL")};
        }
        if (request.charge->amount <= 0) {
            return NotCommitted{err("cell.invalid_charge", "charge amount must be positive")};
        }
    }

    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> WriteOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> WriteOutcome {
        return UnknownCommit{identity.key, std::move(error)};
    };

    const PartitionId partition = partition_for(identity.key.resource);
    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    auto epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!epoch) return reject(epoch.error());
    if (!phase) return reject(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *epoch != request.guard.epoch.value) {
        return reject(err("cell.stale_owner"));
    }

    Params stream_params;
    stream_params.add_id(identity.key.resource.tenant);
    stream_params.add_id(identity.key.resource.stream);
    auto head = exec_params(conn, kStreamLockSql, stream_params);
    if (!head) return reject(head.error());
    if (PQntuples(*head) != 1) return reject(err("cell.stream_missing"));
    auto head_seq = i64_at(head->get(), 0, 0);
    auto state_rev = i64_at(head->get(), 0, 1);
    auto policy_rev = i64_at(head->get(), 0, 2);
    auto acl_rev = i64_at(head->get(), 0, 3);
    auto lifecycle = lifecycle_from(text_at(head->get(), 0, 4));
    if (!head_seq) return reject(head_seq.error());
    if (!state_rev) return reject(state_rev.error());
    if (!policy_rev) return reject(policy_rev.error());
    if (!acl_rev) return reject(acl_rev.error());
    if (!lifecycle) return reject(err("cell.storage_corrupt", "unknown lifecycle"));

    Params receipt_params;
    receipt_params.add_id(identity.key.resource.tenant);
    receipt_params.add_id(identity.key.principal);
    receipt_params.add_id(identity.key.resource.stream);
    receipt_params.add(identity.key.action);
    receipt_params.add_id(identity.key.command);
    const std::string receipt_query = receipt_select_sql(true);
    auto existing = exec_params(conn, receipt_query.c_str(), receipt_params);
    if (!existing) return reject(existing.error());

    if (PQntuples(*existing) == 1) {
        auto row = receipt_from_row(existing->get(), 0);
        if (!row) return reject(row.error());
        auto retry = validate_retry(row->receipt, identity, request.digest);
        if (!retry) return reject(retry.error());
        if (lease->connection().dispatch_authorization) {
            auto permissions = check_admission_permissions(conn, identity.key,
                                                           request.guard.required_permissions);
            if (!permissions) return reject(permissions.error());
        }
        std::optional<TaskRecord> replay_task;
        if (request.task) {
            // The stream head remains locked in this transaction. Revalidate current
            // authority before returning durable task input, even for an accepted retry.
            if (*lifecycle != Lifecycle::active) return reject(err("cell.lifecycle_denied"));
            auto permissions = read_stream_effective_permissions(
                conn, identity.key.resource, identity.key.principal);
            if (!permissions) return reject(permissions.error());
            auto allowed = check_permissions(*permissions, request.guard.required_permissions);
            if (!allowed) return reject(allowed.error());

            Params task_params;
            task_params.add_id(identity.key.resource.tenant);
            task_params.add_id(identity.key.principal);
            task_params.add_id(identity.key.resource.stream);
            task_params.add(identity.key.action);
            task_params.add_id(identity.key.command);
            auto existing_task = exec_params(conn, kTaskOriginSelectSql, task_params);
            if (!existing_task) return reject(existing_task.error());
            if (PQntuples(*existing_task) == 0) {
                return reject(err("cell.task_admission_missing",
                                  "accepted receipt has no task for this origin"));
            }
            if (PQntuples(*existing_task) > 1) {
                return reject(err("cell.task_admission_ambiguous",
                                  "accepted receipt has multiple tasks for this origin"));
            }
            auto decoded = task_from_origin_row(existing_task->get(), 0, identity.key.resource,
                                                identity.key.command);
            if (!decoded) return reject(decoded.error());
            replay_task = std::move(*decoded);
        }
        auto evidence = collect_evidence(conn, lease->connection().instance, static_cast<std::uint64_t>(*epoch));
        if (!evidence) return reject(evidence.error());
        auto attempt = try_commit(conn);
        if (attempt.drop_connection) lease->drop_connection();
        if (attempt.observation == PgCommitObservation::confirmed) {
            return ConfirmedReceipt{std::move(row->receipt), std::move(*evidence), true,
                                    std::move(replay_task)};
        }
        if (attempt.observation == PgCommitObservation::not_committed) {
            return NotCommitted{std::move(attempt.error)};
        }
        return unknown(std::move(attempt.error));
    }

    if ((*head_seq != request.guard.expected.head.value) ||
        (*state_rev != request.guard.expected.state.value) ||
        (*policy_rev != request.guard.expected.policy.value) ||
        (*acl_rev != request.guard.expected.acl.value)) {
        return reject(err("cell.version_conflict"));
    }
    if (*lifecycle != Lifecycle::active) return reject(err("cell.lifecycle_denied"));
    // A frozen world keeps its control stream ACTIVE to permit lifecycle commands; other
    // admissions must fail before a pending receipt is created. Archived worlds reject all.
    auto world_lifecycle =
        check_world_admission_lifecycle(conn, identity.key.resource, identity.key.action);
    if (!world_lifecycle) return reject(world_lifecycle.error());

    auto permissions = read_stream_effective_permissions(
        conn, identity.key.resource, identity.key.principal);
    if (!permissions) return reject(permissions.error());
    auto allowed = check_permissions(*permissions, request.guard.required_permissions);
    if (!allowed) return reject(allowed.error());

    auto window = check_issuer_window(conn, identity);
    if (!window) return reject(window.error());

    Params insert_params;
    insert_params.add_id(identity.key.resource.tenant);
    insert_params.add_id(identity.key.principal);
    insert_params.add_id(identity.key.resource.stream);
    insert_params.add(identity.key.action);
    insert_params.add_id(identity.key.command);
    insert_params.add_i32(static_cast<std::int32_t>(partition.value));
    insert_params.add_i64(static_cast<std::int64_t>(identity.format));
    insert_params.add_i64(identity.issuer_generation.value);
    insert_params.add_i64(identity.issued_at.value);
    insert_params.add_i64(identity.admission_until.value);
    insert_params.add_content(identity.authentication);
    insert_params.add_i64(static_cast<std::int64_t>(request.digest.version));
    insert_params.add_content(request.digest.hash);
    insert_params.add_optional_i64(
        request.execution_deadline
            ? std::optional<std::int64_t>{request.execution_deadline->value}
            : std::optional<std::int64_t>{});
    // The receipt trigger chooses the account and charges it in this transaction.
    // Strict admission checks that decision on the inserted row, without a separate
    // account probe racing provisioning or affecting the existing-receipt branch.
    static const std::string authorized = authorized_receipt_insert_sql();
    static const std::string metered = authorized + ", admission_metered";
    const bool require_quota = lease->options().require_admission_quota;
    const char* insert_sql = kReceiptInsertSql;
    if (lease->connection().dispatch_authorization) {
        insert_sql = require_quota ? metered.c_str() : authorized.c_str();
        insert_params.add_i64(static_cast<std::int64_t>(request.guard.required_permissions));
    } else if (require_quota) {
        return reject(err("cell.schema_upgrade_required"));
    }
    auto inserted = exec_params(conn, insert_sql, insert_params);
    if (!inserted) return reject(inserted.error());
    if (PQntuples(*inserted) != 1) return reject(err("cell.storage_error", "receipt insert returned no row"));
    if (require_quota) {
        auto charged = bool_at(inserted->get(), 0, 1);
        if (!charged) return reject(charged.error());
        if (!*charged) return reject(err("cell.admission_quota_missing"));
    }
    auto accepted_at = i64_at(inserted->get(), 0, 0);
    if (!accepted_at) return reject(accepted_at.error());

    Params inbox_params;
    inbox_params.add_id(identity.key.resource.tenant);
    inbox_params.add_id(identity.key.principal);
    inbox_params.add_id(identity.key.resource.stream);
    inbox_params.add(identity.key.action);
    inbox_params.add_id(identity.key.command);
    inbox_params.add_bytes(request.canonical_input);
    auto inbox = exec_params(conn, kInboxInsertSql, inbox_params);
    if (!inbox) return reject(inbox.error());

    // Reserve the fixed task fee in the same transaction as receipt, inbox and task. The
    // trigger locks and debits the quota account; a missing/insufficient account raises
    // cell.quota_exhausted and rolls back every admission write. The task insert below
    // depends on this reservation's ticket FK.
    if (request.charge) {
        Params charge_params;
        charge_params.add_id(identity.key.resource.tenant);
        charge_params.add_id(request.charge->ticket);
        charge_params.add_i32(static_cast<std::int32_t>(partition.value));
        charge_params.add_id(request.charge->principal);
        charge_params.add(request.charge->unit);
        charge_params.add_id(identity.key.principal);
        charge_params.add_id(identity.key.resource.stream);
        charge_params.add(identity.key.action);
        charge_params.add_id(identity.key.command);
        charge_params.add_i64(request.charge->amount);
        auto reserved = exec_params(conn, kReservationInsertSql, charge_params);
        if (!reserved) return reject(reserved.error());
    }

    // The ready task is part of the same transaction as the accepted receipt and inbox.
    // A duplicate task id (PK or stream-scoped unique) aborts the whole admission.
    std::optional<TaskRecord> admitted_task;
    if (request.task) {
        Params task_params;
        task_params.add_id(identity.key.resource.tenant);
        task_params.add_id(request.task->task);
        task_params.add_id(identity.key.resource.stream);
        task_params.add_i32(static_cast<std::int32_t>(partition.value));
        task_params.add_id(identity.key.principal);
        task_params.add(identity.key.action);
        task_params.add_id(identity.key.command);
        task_params.add_i64(request.task->ready_at.value);
        task_params.add_optional_i64(
            request.execution_deadline
                ? std::optional<std::int64_t>{request.execution_deadline->value}
                : std::optional<std::int64_t>{});
        if (request.task->ticket) task_params.add_id(*request.task->ticket);
        else task_params.add_null();
        task_params.add_i32(static_cast<std::int32_t>(request.task->input_schema));
        task_params.add_bytes(request.task->input);
        auto inserted_task = exec_task_admission_insert(conn, kTaskAdmissionInsertSql, task_params);
        if (!inserted_task) return reject(inserted_task.error());

        TaskRecord task;
        task.id = request.task->task;
        task.stream = identity.key.resource;
        task.origin = identity.key.command;
        task.state = TaskState::ready;
        task.generation = Generation{1};
        task.attempt = Attempt{0};
        task.ready_at = request.task->ready_at;
        if (request.execution_deadline) task.execution_deadline = *request.execution_deadline;
        task.ticket = request.task->ticket;
        task.input = request.task->input;
        admitted_task = std::move(task);
    }

    auto evidence = collect_evidence(conn, lease->connection().instance, static_cast<std::uint64_t>(*epoch));
    if (!evidence) return reject(evidence.error());
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }

    Receipt receipt;
    receipt.identity = identity;
    receipt.digest = request.digest;
    receipt.state = CommandState::accepted;
    receipt.accepted_at = UnixMillis{*accepted_at};
    if (request.execution_deadline) receipt.execution_deadline = *request.execution_deadline;
    receipt.result_code = {};
    receipt.result = {};
    receipt.reconciliation_pending = false;
    return ConfirmedReceipt{std::move(receipt), std::move(*evidence), false,
                            std::move(admitted_task)};
}

WriteOutcome PostgresCellStore::commit(const CommitBatch& batch) {
    return commit_batch(batch, std::nullopt);
}

WriteOutcome PostgresCellStore::install_result(const CommitBatch& result, TaskId task,
                                               Generation generation) {
    return commit_batch(result, TaskTermination{task, generation});
}

WriteOutcome PostgresCellStore::commit_batch(
    const CommitBatch& batch, const std::optional<TaskTermination>& termination,
    const std::optional<TaskInstallCandidateRequest>& candidate,
    const std::optional<SuccessorBinding>& successor) {
    auto shape = validate_batch(batch);
    if (!shape) return NotCommitted{shape.error()};
    auto identity_shape = validate_identity_shape(batch.identity);
    if (!identity_shape) return NotCommitted{identity_shape.error()};
    auto required = check_required_permissions(batch.guard.required_permissions);
    if (!required) return NotCommitted{required.error()};
    if (termination && (termination->task.is_nil() || termination->generation.value <= 0)) {
        return NotCommitted{err("cell.invalid_task", "invalid task termination scope")};
    }
    if (candidate) {
        auto candidate_shape = validate_claim_ref_shape(candidate->record.claim);
        if (!candidate_shape) return NotCommitted{candidate_shape.error()};
        if (!termination || candidate->record.claim.task != termination->task ||
            candidate->record.claim.generation != termination->generation ||
            candidate->candidate.id.is_nil() || candidate->candidate.batch_digest.is_nil()) {
            return NotCommitted{err("cell.candidate_conflict")};
        }
    }

    if (successor) {
        auto request_shape = validate_successor_install_request(successor->request);
        if (!request_shape) return NotCommitted{request_shape.error()};
        const auto& claim = successor->request.record.claim;
        if (candidate || !termination || claim.task != termination->task ||
            claim.generation != termination->generation || claim.stream != batch.identity.key.resource) {
            return NotCommitted{err("cell.successor_activation_conflict")};
        }
    }
    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> WriteOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> WriteOutcome {
        return UnknownCommit{batch.identity.key, std::move(error)};
    };

    const auto& key = batch.identity.key;
    const std::int32_t partition_id = static_cast<std::int32_t>(batch.guard.partition.value);

    Params partition_params;
    partition_params.add_i32(partition_id);
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    auto epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!epoch) return reject(epoch.error());
    if (!phase) return reject(err("cell.storage_corrupt", "unknown partition phase"));
    const auto authority_epoch = successor ? successor->request.record.claim.epoch : batch.guard.epoch;
    if (*phase != PartitionPhase::active || *epoch != authority_epoch.value) {
        return reject(err("cell.stale_owner"));
    }

    Params stream_params;
    stream_params.add_id(key.resource.tenant);
    stream_params.add_id(key.resource.stream);
    auto head = exec_params(conn, kStreamLockSql, stream_params);
    if (!head) return reject(head.error());
    if (PQntuples(*head) != 1) return reject(err("cell.stream_missing"));
    auto head_seq = i64_at(head->get(), 0, 0);
    auto state_rev = i64_at(head->get(), 0, 1);
    auto policy_rev = i64_at(head->get(), 0, 2);
    auto acl_rev = i64_at(head->get(), 0, 3);
    auto lifecycle = lifecycle_from(text_at(head->get(), 0, 4));
    auto old_state = bytea_at(head->get(), 0, 5);
    if (!head_seq) return reject(head_seq.error());
    if (!state_rev) return reject(state_rev.error());
    if (!policy_rev) return reject(policy_rev.error());
    if (!acl_rev) return reject(acl_rev.error());
    if (!lifecycle) return reject(err("cell.storage_corrupt", "unknown lifecycle"));
    if (!old_state) return reject(old_state.error());

    Params receipt_params;
    receipt_params.add_id(key.resource.tenant);
    receipt_params.add_id(key.principal);
    receipt_params.add_id(key.resource.stream);
    receipt_params.add(key.action);
    receipt_params.add_id(key.command);
    // Candidate paths use the stream barrier and keep receipt reads lock-free so
    // their tuple locks remain partition -> stream -> task -> journal -> candidate.
    const std::string receipt_query = receipt_select_sql(!candidate && !successor);
    auto existing = exec_params(conn, receipt_query.c_str(), receipt_params);
    if (!existing) return reject(existing.error());
    if (PQntuples(*existing) != 1) return reject(err("cell.receipt_missing"));
    auto row = receipt_from_row(existing->get(), 0);
    if (!row) return reject(row.error());
    auto retry = validate_retry(row->receipt, batch.identity, batch.digest);
    if (!retry) return reject(retry.error());

    std::optional<SuccessorState> successor_state;
    if (successor) {
        auto state = lock_successor_state(conn, successor->request);
        if (!state) return reject(state.error());
        if (!state->activation) return reject(err("cell.successor_activation_required"));
        auto canonical = encode_commit_batch(state->proposal.batch);
        auto supplied = encode_commit_batch(batch);
        if (!canonical) return reject(canonical.error());
        if (!supplied) return reject(supplied.error());
        if (*canonical != *supplied) return reject(err("cell.successor_activation_conflict"));
        successor_state = std::move(*state);
    }
    if (!candidate && !successor) {
        auto capable = has_install_candidates(conn);
        if (!capable) return reject(capable.error());
        if (*capable) {
            auto managed = exec_params(conn,
                "SELECT 1 FROM oly_cell.task_install_candidates c JOIN oly_cell.tasks t "
                "ON t.tenant_id=c.tenant_id AND t.task_id=c.task_id "
                "WHERE t.tenant_id=$1 AND t.origin_principal_id=$2 AND t.stream_id=$3 "
                "AND t.origin_action=$4 AND t.origin_command_id=$5 LIMIT 1", receipt_params);
            if (!managed) return reject(managed.error());
            if (PQntuples(*managed) != 0) return reject(err("cell.candidate_required"));
        }
    }
    if (termination) {
        auto candidate_capable = has_install_candidates(conn);
        if (!candidate_capable) return reject(candidate_capable.error());
        if (candidate) {
            if (!*candidate_capable) {
                return reject(err("cell.schema_upgrade_required", "install candidates require migration 0007"));
            }
            auto authorized = check_dispatch_authorization(conn, key.resource, termination->task);
            if (!authorized) return reject(authorized.error());
            auto task = read_dispatch_task_row(conn, key.resource, termination->task);
            if (!task) return reject(task.error());
            const auto& claim = candidate->record.claim;
            if (claim.epoch.value != *epoch) return reject(err("cell.stale_owner"));
            if (task->stream != key.resource.stream || task->partition != partition_id) {
                return reject(err("cell.task_scope_mismatch"));
            }
            if (task->generation != claim.generation.value) return reject(err("cell.stale_generation"));
            if (task->attempt != claim.attempt.value) return reject(err("cell.stale_attempt"));
            auto binding = validate_candidate_binding(conn, batch, *candidate);
            if (!binding) return reject(binding.error());
        } else if (*candidate_capable && !successor) {
            auto unbound = reject_unbound_candidate_install(conn, termination->task,
                                                              termination->generation, key.resource);
            if (!unbound) return reject(unbound.error());
        }
    }

    // Replays return the original receipt/result regardless of later stream versions.
    if (is_terminal(row->receipt.state)) {
        if (successor && (!successor_state->proposal.installed || !successor_state->receipt)) {
            return reject(err("cell.successor_installation_unproven"));
        }
        if (termination && !successor) {
            auto terminated = terminate_task_for_install(
                conn, key.resource, termination->task, termination->generation, batch.result,
                true);
            if (!terminated) return reject(terminated.error());
            if (candidate) {
                auto linked = bind_candidate_installation(conn, batch, *candidate, true);
                if (!linked) return reject(linked.error());
            }
            auto journal = install_journal_result(conn, batch, termination->task,
                                                   termination->generation, true);
            if (!journal) return reject(journal.error());
        }
        auto evidence = collect_evidence(conn, lease->connection().instance, static_cast<std::uint64_t>(*epoch));
        if (!evidence) return reject(evidence.error());
        auto attempt = try_commit(conn);
        if (attempt.drop_connection) lease->drop_connection();
        if (attempt.observation == PgCommitObservation::confirmed) {
            return ConfirmedReceipt{std::move(row->receipt), std::move(*evidence), true};
        }
        if (attempt.observation == PgCommitObservation::not_committed) {
            return NotCommitted{std::move(attempt.error)};
        }
        return unknown(std::move(attempt.error));
    }

    if ((*head_seq != batch.guard.expected.head.value) ||
        (*state_rev != batch.guard.expected.state.value) ||
        (*policy_rev != batch.guard.expected.policy.value) ||
        (*acl_rev != batch.guard.expected.acl.value)) {
        return reject(err("cell.version_conflict"));
    }
    if (*lifecycle != Lifecycle::active) return reject(err("cell.lifecycle_denied"));

    auto permissions =
        read_stream_effective_permissions(conn, key.resource, key.principal);
    if (!permissions) return reject(permissions.error());
    auto allowed = check_permissions(*permissions, batch.guard.required_permissions);
    if (!allowed) return reject(allowed.error());

    // An installed successor can only replay its exact original terminal receipt.
    // Before any business DML, validate fresh authority/guard and prebind the link.
    if (successor) {
        if (successor_state->proposal.installed) return reject(err("cell.successor_installation_unproven"));
        auto fresh = check_successor_fresh_guard(conn, successor_state->proposal);
        if (!fresh) return reject(fresh.error());
        auto linked = prebind_successor_installation(conn, successor->request, batch);
        if (!linked) return reject(linked.error());
    }
    const std::int64_t maximum = std::numeric_limits<std::int64_t>::max();
    const bool policy_changed = batch.lifecycle != *lifecycle;
    // CommitBatch has no separate "state absent" flag. For this adapter an empty
    // current_state means "do not rewrite current state"; a non-empty value replaces it.
    // This is required so a message append does not clear state or bump state_revision.
    const bool state_written = !batch.current_state.empty();
    // check_head_append treats (current_state, lifecycle) as one state tuple: even a
    // lifecycle-only change requires a state revision advance, and a lifecycle change
    // additionally requires a policy revision advance.
    const bool state_changed = (state_written && batch.current_state != *old_state) ||
                               policy_changed;
    if (state_changed && *state_rev == maximum) return reject(err("cell.revision_exhausted"));
    if (policy_changed && *policy_rev == maximum) return reject(err("cell.revision_exhausted"));
    if (!batch.acl.empty() && *acl_rev == maximum) return reject(err("cell.revision_exhausted"));

    const std::int64_t new_head = *head_seq + static_cast<std::int64_t>(batch.facts.size());
    const std::int64_t new_state_rev = *state_rev + (state_changed ? 1 : 0);
    const std::int64_t new_policy_rev = *policy_rev + (policy_changed ? 1 : 0);
    const std::int64_t new_acl_rev = *acl_rev + (batch.acl.empty() ? 0 : 1);

    for (std::size_t i = 0; i < batch.facts.size(); ++i) {
        const FactDraft& fact = batch.facts[i];
        Params params;
        params.add_id(key.resource.tenant);
        params.add_id(key.resource.stream);
        params.add_i64(*head_seq + static_cast<std::int64_t>(i) + 1);
        params.add_id(fact.event);
        params.add_id(key.principal);
        params.add(key.action);
        params.add_id(key.command);
        params.add_i32(static_cast<std::int32_t>(fact.schema_version));
        params.add(fact.kind);
        if (fact.caused_by) params.add_id(*fact.caused_by);
        else params.add_null();
        params.add_bytes(fact.payload);
        auto inserted = exec_params(conn, kFactInsertSql, params);
        if (!inserted) return reject(inserted.error());
    }

    Params head_params;
    head_params.add_id(key.resource.tenant);
    head_params.add_id(key.resource.stream);
    head_params.add_i64(new_head);
    head_params.add_i64(new_state_rev);
    head_params.add_i64(new_policy_rev);
    head_params.add_i64(new_acl_rev);
    head_params.add(text_of(batch.lifecycle));
    if (state_written) head_params.add_bytes(batch.current_state);
    else head_params.add_bytes(*old_state);
    auto head_update = exec_params(conn, kHeadUpdateSql, head_params);
    if (!head_update) return reject(head_update.error());
    if (PQntuples(*head_update) != 1) return reject(err("cell.stream_missing"));

    std::vector<const AclChange*> acl_changes;
    acl_changes.reserve(batch.acl.size());
    for (const auto& change : batch.acl) acl_changes.push_back(&change);
    std::sort(acl_changes.begin(), acl_changes.end(), [](const AclChange* a, const AclChange* b) {
        return a->principal < b->principal;
    });
    for (const AclChange* change : acl_changes) {
        Params params;
        params.add_id(key.resource.tenant);
        params.add_id(key.resource.stream);
        params.add_id(change->principal);
        params.add_i64(static_cast<std::int64_t>(change->permissions));
        params.add_i64(new_acl_rev);
        auto acl = exec_params(conn, kAclUpsertSql, params);
        if (!acl) return reject(acl.error());
    }

    Params receipt_update_params;
    receipt_update_params.add_id(key.resource.tenant);
    receipt_update_params.add_id(key.principal);
    receipt_update_params.add_id(key.resource.stream);
    receipt_update_params.add(key.action);
    receipt_update_params.add_id(key.command);
    receipt_update_params.add(text_of(batch.terminal_state));
    receipt_update_params.add_i64(batch.retain_until.value);
    receipt_update_params.add_i64(new_head);
    receipt_update_params.add_i64(new_state_rev);
    receipt_update_params.add_i64(new_policy_rev);
    receipt_update_params.add_i64(new_acl_rev);
    receipt_update_params.add(batch.result_code);
    receipt_update_params.add_bytes(batch.result);
    auto receipt_update = exec_params(conn, kReceiptUpdateSql, receipt_update_params);
    if (!receipt_update) return reject(receipt_update.error());
    if (PQntuples(*receipt_update) != 1) return reject(err("cell.receipt_missing"));
    auto terminal_at = i64_at(receipt_update->get(), 0, 0);
    if (!terminal_at) return reject(terminal_at.error());

    Params inbox_params;
    inbox_params.add_id(key.resource.tenant);
    inbox_params.add_id(key.principal);
    inbox_params.add_id(key.resource.stream);
    inbox_params.add(key.action);
    inbox_params.add_id(key.command);
    inbox_params.add(text_of(batch.terminal_state));
    auto inbox_update = exec_params(conn, kInboxUpdateSql, inbox_params);
    if (!inbox_update) return reject(inbox_update.error());
    if (PQntuples(*inbox_update) != 1) return reject(err("cell.inbox_missing"));

    // A fresh result installation resolves the terminated task's own ticket exactly once.
    // The ticket is immutable, so read it without locking before the quota account prelock
    // set is computed. Terminal receipt replays returned above and never touch charge.
    std::optional<AccountKey> task_ticket_account;
    std::optional<TicketId> task_ticket_settlement;
    std::optional<std::int64_t> task_ticket_actual;
    if (termination) {
        Params task_ticket_params;
        task_ticket_params.add_id(key.resource.tenant);
        task_ticket_params.add_id(termination->task);
        task_ticket_params.add_id(key.resource.stream);
        auto ticket_row = exec_params(conn,
            "SELECT ticket_id FROM oly_cell.tasks "
            "WHERE tenant_id=$1 AND task_id=$2 AND stream_id=$3", task_ticket_params);
        if (!ticket_row) return reject(ticket_row.error());
        if (PQntuples(*ticket_row) > 1) {
            return reject(err("cell.storage_corrupt", "duplicate task row"));
        }
        if (PQntuples(*ticket_row) == 1 && !PQgetisnull(ticket_row->get(), 0, 0)) {
            auto ticket = id_at<TicketId>(ticket_row->get(), 0, 0);
            if (!ticket) return reject(ticket.error());
            if (ticket->is_nil()) {
                return reject(err("cell.storage_corrupt", "nil task ticket"));
            }
            bool explicit_settlement = false;
            for (const auto& settlement : batch.settlements) {
                if (settlement.ticket == *ticket) {
                    explicit_settlement = true;
                    break;
                }
            }
            if (!explicit_settlement) {
                auto meta = read_reservation_metadata(conn, key.resource.tenant, *ticket);
                if (!meta) return reject(meta.error());
                if (meta->partition != partition_id ||
                    meta->stream != key.resource.stream) {
                    return reject(err("cell.invalid_settlement",
                                      "task ticket belongs to another resource"));
                }
                if (meta->state == "reserved") {
                    task_ticket_account = AccountKey{meta->partition, raw_id(meta->principal),
                                                     meta->unit};
                    task_ticket_settlement = *ticket;
                    if (batch.terminal_state == CommandState::committed) {
                        task_ticket_actual = meta->reserved_amount;
                    }
                }
            }
        }
    }
    auto quota = lock_quota_scope(conn, batch, partition_id, task_ticket_account);
    if (!quota) return reject(quota.error());

    std::vector<const ChargeReservation*> reservations;
    reservations.reserve(batch.reservations.size());
    for (const auto& reservation : batch.reservations) reservations.push_back(&reservation);
    std::sort(reservations.begin(), reservations.end(),
              [](const ChargeReservation* a, const ChargeReservation* b) {
                  const AccountKey left{0, raw_id(a->principal), a->unit};
                  const AccountKey right{0, raw_id(b->principal), b->unit};
                  return std::tie(left.principal, left.unit, a->ticket) <
                         std::tie(right.principal, right.unit, b->ticket);
              });
    for (const ChargeReservation* reservation : reservations) {
        Params params;
        params.add_id(key.resource.tenant);
        params.add_id(reservation->ticket);
        params.add_i32(partition_id);
        params.add_id(reservation->principal);
        params.add(reservation->unit);
        params.add_id(key.principal);
        params.add_id(key.resource.stream);
        params.add(key.action);
        params.add_id(key.command);
        params.add_i64(reservation->amount);
        auto charge = exec_params(conn, kReservationInsertSql, params);
        if (!charge) return reject(charge.error());
    }

    std::vector<const ChargeSettlement*> settlements;
    settlements.reserve(batch.settlements.size());
    for (const auto& settlement : batch.settlements) settlements.push_back(&settlement);
    std::sort(settlements.begin(), settlements.end(),
              [](const ChargeSettlement* a, const ChargeSettlement* b) {
                  return a->ticket < b->ticket;
              });
    for (const ChargeSettlement* settlement : settlements) {
        Params params;
        params.add_id(key.resource.tenant);
        params.add_id(settlement->ticket);
        params.add(text_of(settlement->state));
        params.add_optional_i64(settlement->actual);
        auto update = exec_params(conn, kSettlementUpdateSql, params);
        if (!update) return reject(update.error());
        if (PQntuples(*update) != 1) {
            return reject(err("cell.reservation_missing", settlement->ticket.str()));
        }
    }

    if (task_ticket_settlement) {
        Params params;
        params.add_id(key.resource.tenant);
        params.add_id(*task_ticket_settlement);
        params.add(text_of(batch.terminal_state == CommandState::committed
                               ? ReservationState::settled
                               : ReservationState::released));
        params.add_optional_i64(task_ticket_actual);
        auto update = exec_params(conn, kSettlementUpdateSql, params);
        if (!update) return reject(update.error());
        if (PQntuples(*update) != 1) {
            return reject(err("cell.reservation_missing", task_ticket_settlement->str()));
        }
    }

    std::vector<const TaskRecord*> tasks;
    tasks.reserve(batch.tasks.size());
    for (const auto& task : batch.tasks) tasks.push_back(&task);
    std::sort(tasks.begin(), tasks.end(), [](const TaskRecord* a, const TaskRecord* b) { return a->id < b->id; });
    for (const TaskRecord* task : tasks) {
        Params params;
        params.add_id(key.resource.tenant);
        params.add_id(task->id);
        params.add_id(key.resource.stream);
        params.add_i32(partition_id);
        params.add_id(key.principal);
        params.add(key.action);
        params.add_id(key.command);
        params.add_i64(task->ready_at.value);
        params.add_optional_i64(task->execution_deadline
                                   ? std::optional<std::int64_t>{task->execution_deadline->value}
                                   : std::optional<std::int64_t>{});
        if (task->ticket) params.add_id(*task->ticket);
        else params.add_null();
        params.add_bytes(task->input);
        auto inserted = exec_params(conn, kTaskInsertSql, params);
        if (!inserted) return reject(inserted.error());
    }

    std::vector<const OutboxRecord*> outboxes;
    outboxes.reserve(batch.outbox.size());
    for (const auto& outbox : batch.outbox) outboxes.push_back(&outbox);
    std::sort(outboxes.begin(), outboxes.end(),
              [](const OutboxRecord* a, const OutboxRecord* b) { return a->id < b->id; });
    for (const OutboxRecord* outbox : outboxes) {
        Params params;
        params.add_id(key.resource.tenant);
        params.add_id(outbox->id);
        params.add_id(key.resource.stream);
        params.add_i32(partition_id);
        params.add_id(key.principal);
        params.add(key.action);
        params.add_id(key.command);
        if (outbox->task) params.add_id(*outbox->task);
        else params.add_null();
        params.add(outbox->effect_key);
        params.add_bytes(outbox->payload);
        auto inserted = exec_params(conn, kOutboxInsertSql, params);
        if (!inserted) return reject(inserted.error());
    }

    if (termination) {
        auto terminated = terminate_task_for_install(
            conn, key.resource, termination->task, termination->generation, batch.result, false);
        if (!terminated) return reject(terminated.error());
        if (candidate) {
            auto linked = bind_candidate_installation(conn, batch, *candidate, false);
            if (!linked) return reject(linked.error());
        }
        auto journal = install_journal_result(conn, batch, termination->task,
                                               termination->generation, false);
        if (!journal) return reject(journal.error());
    }

    auto evidence = collect_evidence(conn, lease->connection().instance, static_cast<std::uint64_t>(*epoch));
    if (!evidence) return reject(evidence.error());
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }

    row->receipt.state = batch.terminal_state;
    row->receipt.terminal_at = UnixMillis{*terminal_at};
    row->receipt.retain_until = batch.retain_until;
    row->receipt.result_version =
        StreamVersion{Sequence{new_head}, Revision{new_state_rev}, Revision{new_policy_rev},
                      Revision{new_acl_rev}};
    row->receipt.result_code = batch.result_code;
    row->receipt.result = batch.result;
    row->receipt.reconciliation_pending = false;
    return ConfirmedReceipt{std::move(row->receipt), std::move(*evidence), false};
}

struct PendingTaskTerminalization {
    TaskId id;
    std::int64_t generation{};
    std::int64_t attempt{};
};
struct PendingCommandInspection {
    std::vector<PendingTaskTerminalization> tasks;
    std::vector<TicketId> release_tickets;
    Error blocker; // empty code means terminalizable (subject to caller's receipt checks)
};
Result<PendingCommandInspection> inspect_pending_command(
    PgConn& conn, const CommandKey& key, bool journal_capable, bool candidate_capable) {
    // Lock the command's reservations (and any reservation referenced by a command task's
    // ticket) before tasks. The quota accounts were already prelocked by the caller.
    auto reservations = read_command_reservations(conn, key, true);
    if (!reservations) return unexpected(reservations.error());

    const auto add_key = [&](Params& params) {
        params.add_id(key.resource.tenant);
        params.add_id(key.principal);
        params.add_id(key.resource.stream);
        params.add(key.action);
        params.add_id(key.command);
    };
    Params tasks_params;
    add_key(tasks_params);
    auto tasks = exec_params(conn,
        "SELECT task_id, state::text, generation, attempt, ticket_id FROM oly_cell.tasks "
        "WHERE tenant_id=$1 AND origin_principal_id=$2 AND stream_id=$3 "
        "AND origin_action=$4 AND origin_command_id=$5 ORDER BY task_id FOR UPDATE", tasks_params);
    if (!tasks) return unexpected(tasks.error());
    PendingCommandInspection inspection;
    std::set<TicketId> pending_tickets;
    const auto rows = static_cast<std::size_t>(PQntuples(*tasks));
    inspection.tasks.reserve(rows);
    for (std::size_t i = 0; i < rows; ++i) {
        const int row = static_cast<int>(i);
        auto task_id = id_at<TaskId>(tasks->get(), row, 0);
        const std::string task_state = text_at(tasks->get(), row, 1);
        auto generation = i64_at(tasks->get(), row, 2);
        auto attempt = i64_at(tasks->get(), row, 3);
        if (!task_id) return unexpected(task_id.error());
        if (!generation) return unexpected(generation.error());
        if (!attempt) return unexpected(attempt.error());
        if (!PQgetisnull(tasks->get(), row, 4)) {
            auto ticket = id_at<TicketId>(tasks->get(), row, 4);
            if (!ticket) return unexpected(ticket.error());
            pending_tickets.insert(*ticket);
        }
        if (task_state != "ready" && task_state != "claimed") {
            inspection.blocker = err("cell.command_in_flight", task_id->str());
            return inspection;
        }
        Params task_params;
        task_params.add_id(key.resource.tenant);
        task_params.add_id(*task_id);
        auto attempts = exec_params(conn,
            "SELECT 1 FROM oly_cell.task_attempts WHERE tenant_id=$1 AND task_id=$2 "
            "LIMIT 1 FOR UPDATE", task_params);
        if (!attempts) return unexpected(attempts.error());
        if (PQntuples(*attempts) != 0) {
            inspection.blocker = err("cell.command_in_flight", task_id->str());
            return inspection;
        }
        if (journal_capable) {
            auto journal = exec_params(conn,
                "SELECT 1 FROM oly_cell.task_result_journal WHERE tenant_id=$1 AND task_id=$2 "
                "LIMIT 1 FOR UPDATE", task_params);
            if (!journal) return unexpected(journal.error());
            if (PQntuples(*journal) != 0) {
                inspection.blocker = err("cell.command_in_flight", task_id->str());
                return inspection;
            }
        }
        if (candidate_capable) {
            auto candidate = exec_params(conn,
                "SELECT 1 FROM oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2 "
                "LIMIT 1 FOR UPDATE", task_params);
            if (!candidate) return unexpected(candidate.error());
            if (PQntuples(*candidate) != 0) {
                inspection.blocker = err("cell.command_in_flight", task_id->str());
                return inspection;
            }
        }
        inspection.tasks.push_back({*task_id, *generation, *attempt});
    }
    Params other_params;
    add_key(other_params);
    auto other = exec_params(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.outbox WHERE tenant_id=$1 "
        "AND origin_principal_id=$2 AND stream_id=$3 AND origin_action=$4 AND origin_command_id=$5)",
        other_params);
    if (!other) return unexpected(other.error());
    auto blocked = bool_at(other->get(), 0, 0);
    if (!blocked) return unexpected(blocked.error());
    if (*blocked) {
        inspection.blocker = err("cell.command_in_flight", "command has outbox evidence");
        return inspection;
    }

    const std::int64_t expected_partition =
        static_cast<std::int64_t>(partition_for(key.resource).value);
    for (const auto& reservation : *reservations) {
        if (reservation.partition != expected_partition ||
            reservation.stream != key.resource.stream) {
            return unexpected(err("cell.storage_corrupt",
                                  "charge reservation partition/stream mismatch"));
        }
        const bool belongs_to_command =
            reservation.origin_principal == key.principal &&
            reservation.origin_action == key.action &&
            reservation.origin_command == key.command;
        if (!belongs_to_command || reservation.state != "reserved" ||
            !pending_tickets.contains(reservation.ticket)) {
            inspection.blocker = err("cell.command_in_flight", reservation.ticket.str());
            return inspection;
        }
        inspection.release_tickets.push_back(reservation.ticket);
    }
    return inspection;
}

Result<void> terminalize_pending_tasks(PgConn& conn, const CommandKey& key,
                                       const std::vector<PendingTaskTerminalization>& tasks,
                                       const char* failure_message) {
    for (const auto& task : tasks) {
        Params update;
        update.add_id(key.resource.tenant);
        update.add_id(task.id);
        update.add_i64(task.generation);
        update.add_i64(task.attempt);
        auto done = exec_params(conn,
            "UPDATE oly_cell.tasks SET state='terminal', claim_until_ms=NULL "
            "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 "
            "AND state IN ('ready','claimed') RETURNING task_id", update);
        if (!done) return unexpected(done.error());
        if (PQntuples(*done) != 1) {
            return unexpected(err("cell.storage_corrupt", failure_message));
        }
    }
    return {};
}

WriteOutcome PostgresCellStore::cancel_command(const CancelCommandRequest& request) {
    const auto& key = request.key;
    if (key.resource.tenant.is_nil() || key.resource.stream.is_nil() ||
        key.principal.is_nil() || key.command.is_nil() || !valid_action(key.action) ||
        request.actor.is_nil() || request.owner_epoch.value <= 0 ||
        request.required_permissions == 0 ||
        (request.required_permissions & permission_bit_63) != 0 ||
        request.retention_ms <= 0) {
        return NotCommitted{err("cell.invalid_cancel", "invalid command cancellation request")};
    }

    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> WriteOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> WriteOutcome {
        return UnknownCommit{key, std::move(error)};
    };

    const PartitionId partition = partition_for(key.resource);
    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    auto owner_epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!owner_epoch) return reject(owner_epoch.error());
    if (!phase) return reject(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *owner_epoch != request.owner_epoch.value) {
        return reject(err("cell.stale_owner"));
    }

    Params stream_params;
    stream_params.add_id(key.resource.tenant);
    stream_params.add_id(key.resource.stream);
    auto head = exec_params(conn, kStreamLockSql, stream_params);
    if (!head) return reject(head.error());
    if (PQntuples(*head) != 1) return reject(err("cell.stream_missing"));
    auto lifecycle = lifecycle_from(text_at(head->get(), 0, 4));
    if (!lifecycle) return reject(err("cell.storage_corrupt", "unknown lifecycle"));
    if (*lifecycle != Lifecycle::active) return reject(err("cell.lifecycle_denied"));

    auto permissions =
        read_stream_effective_permissions(conn, key.resource, request.actor);
    if (!permissions) return reject(permissions.error());
    auto allowed = check_permissions(*permissions, request.required_permissions);
    if (!allowed) return reject(allowed.error());

    Params key_params;
    key_params.add_id(key.resource.tenant);
    key_params.add_id(key.principal);
    key_params.add_id(key.resource.stream);
    key_params.add(key.action);
    key_params.add_id(key.command);
    auto current = exec_params(conn,
        "SELECT partition_id, state::text, accepted_at_ms, reconciliation_pending, "
        "audit_hold, recovery_hold FROM oly_cell.receipts "
        "WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 AND action=$4 AND command_id=$5 "
        "FOR UPDATE", key_params);
    if (!current) return reject(current.error());
    if (PQntuples(*current) != 1) return reject(err("cell.receipt_missing", key.command.str()));
    auto saved_partition = i64_at(current->get(), 0, 0);
    auto parsed_state = command_state_from(text_at(current->get(), 0, 1));
    auto accepted_at = i64_at(current->get(), 0, 2);
    auto reconciliation = bool_at(current->get(), 0, 3);
    auto audit_hold = bool_at(current->get(), 0, 4);
    auto recovery_hold = bool_at(current->get(), 0, 5);
    if (!saved_partition) return reject(saved_partition.error());
    if (!parsed_state) return reject(err("cell.storage_corrupt", "unknown command state"));
    if (!accepted_at) return reject(accepted_at.error());
    if (!reconciliation) return reject(reconciliation.error());
    if (!audit_hold) return reject(audit_hold.error());
    if (!recovery_hold) return reject(recovery_hold.error());
    if (*saved_partition != static_cast<std::int64_t>(partition.value)) {
        return reject(err("cell.storage_corrupt", "receipt partition does not match stream"));
    }
    if (is_terminal(*parsed_state)) {
        if (*parsed_state != CommandState::cancelled) {
            return reject(err("cell.command_terminal", "command already reached another terminal state"));
        }
        auto stored = exec_params(conn, receipt_select_sql(false).c_str(), key_params);
        if (!stored) return reject(stored.error());
        if (PQntuples(*stored) != 1) return reject(err("cell.storage_corrupt", "receipt missing"));
        auto row = receipt_from_row(stored->get(), 0);
        if (!row) return reject(row.error());
        auto evidence = collect_evidence(conn, lease->connection().instance,
                                         static_cast<std::uint64_t>(*owner_epoch));
        if (!evidence) return reject(evidence.error());
        // No writes were made; never turn a cleanup failure into NotCommitted for an
        // already-observed terminal cancellation.
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return ConfirmedReceipt{std::move(row->receipt), std::move(*evidence), true};
    }
    if (*reconciliation || *audit_hold || *recovery_hold) {
        return reject(err("cell.command_hold", "command has reconciliation or retention holds"));
    }
    // Retention is irrelevant to deterministic replay of an already-cancelled receipt.
    if (*accepted_at > std::numeric_limits<std::int64_t>::max() - request.retention_ms) {
        return reject(err("cell.invalid_cancel", "invalid receipt retention horizon"));
    }

    auto journal_capable = has_result_journal(conn);
    if (!journal_capable) return reject(journal_capable.error());
    auto candidate_capable = has_install_candidates(conn);
    if (!candidate_capable) return reject(candidate_capable.error());
    auto quota_locked = lock_command_quota_accounts(conn, key);
    if (!quota_locked) return reject(quota_locked.error());
    auto inspected = inspect_pending_command(conn, key, *journal_capable, *candidate_capable);
    if (!inspected) return reject(inspected.error());
    if (!inspected->blocker.code.empty()) return reject(inspected->blocker);
    auto terminalized = terminalize_pending_tasks(conn, key, inspected->tasks,
                                                  "task cancellation transition failed");
    if (!terminalized) return reject(terminalized.error());
    auto released = release_command_tickets(conn, key.resource.tenant, inspected->release_tickets,
                                            "task cancellation ticket release failed");
    if (!released) return reject(released.error());

    Params cancel_params;
    cancel_params.add_id(key.resource.tenant);
    cancel_params.add_id(key.principal);
    cancel_params.add_id(key.resource.stream);
    cancel_params.add(key.action);
    cancel_params.add_id(key.command);
    cancel_params.add_i64(request.retention_ms);
    auto cancelled = exec_params(conn,
        "WITH stamp AS MATERIALIZED (SELECT oly_cell.wall_ms() AS now_ms) "
        "UPDATE oly_cell.receipts r SET state='cancelled', "
        "terminal_at_ms=GREATEST(s.now_ms, r.accepted_at_ms), "
        "retain_until_ms=GREATEST(s.now_ms, r.accepted_at_ms) + $6 "
        "FROM stamp s WHERE r.tenant_id=$1 AND r.principal_id=$2 AND r.stream_id=$3 "
        "AND r.action=$4 AND r.command_id=$5 AND r.state IN ('accepted','running') "
        "AND GREATEST(s.now_ms, r.accepted_at_ms) <= 9223372036854775807::bigint - $6 "
        "RETURNING terminal_at_ms, retain_until_ms", cancel_params);
    if (!cancelled) return reject(cancelled.error());
    if (PQntuples(*cancelled) == 0) {
        return reject(err("cell.invalid_cancel", "receipt retention horizon overflow"));
    }
    if (PQntuples(*cancelled) != 1) {
        return reject(err("cell.storage_corrupt", "receipt cancellation transition failed"));
    }

    auto inbox = exec_params(conn,
        "UPDATE oly_cell.inbox SET state='cancelled', claim_until_ms=NULL "
        "WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 AND action=$4 "
        "AND command_id=$5 AND state IN ('accepted','running') RETURNING 1", key_params);
    if (!inbox) return reject(inbox.error());
    if (PQntuples(*inbox) != 1) {
        return reject(err("cell.storage_corrupt", "inbox cancellation transition failed"));
    }

    auto stored = exec_params(conn, receipt_select_sql(false).c_str(), key_params);
    if (!stored) return reject(stored.error());
    if (PQntuples(*stored) != 1) return reject(err("cell.storage_corrupt", "cancelled receipt missing"));
    auto row = receipt_from_row(stored->get(), 0);
    if (!row) return reject(row.error());
    auto evidence = collect_evidence(conn, lease->connection().instance,
                                     static_cast<std::uint64_t>(*owner_epoch));
    if (!evidence) return reject(evidence.error());
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }
    return ConfirmedReceipt{std::move(row->receipt), std::move(*evidence), false};
}

LegacyBacklogDrainOutcome PostgresCellStore::drain_legacy_backlog(
    const LegacyBacklogDrainRequest& request) {
    auto digest = digest_legacy_backlog_drain(request);
    if (!digest) return NotCommitted{digest.error()};
    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> LegacyBacklogDrainOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> LegacyBacklogDrainOutcome {
        return LegacyBacklogDrainUnknown{request.tenant, request.partition, request.command,
                                         *digest, std::move(error)};
    };

    auto capability = simple_query(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=34 "
        "AND candidate='0034_legacy_backlog_drain') AND "
        "to_regclass('oly_cell.admission_backlog_drain_commands') IS NOT NULL");
    if (!capability) return reject(capability.error());
    auto ready = bool_at(capability->get(), 0, 0);
    if (!ready) return reject(ready.error());
    if (!*ready) {
        return reject(err("cell.schema_upgrade_required",
                          "legacy backlog drain requires migration 0034"));
    }

    // Record the command claim first. Concurrent identical commands block on the
    // primary key, then observe the completed row instead of draining twice.
    Params claim;
    claim.add_id(request.tenant);
    claim.add_i32(static_cast<std::int32_t>(request.partition.value));
    claim.add_id(request.command);
    claim.add_i32(static_cast<std::int32_t>(digest->version));
    claim.add_content(digest->hash);
    claim.add_i64(request.owner_epoch.value);
    claim.add_i64(request.before_ms);
    claim.add_i64(request.retention_ms);
    claim.add_i32(static_cast<std::int32_t>(request.limit));
    auto inserted = exec_params(conn,
        "INSERT INTO oly_cell.admission_backlog_drain_commands "
        "(tenant_id, partition_id, command_id, digest_version, request_digest, "
        "owner_epoch, before_ms, retention_ms, scan_limit) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9) "
        "ON CONFLICT (tenant_id, partition_id, command_id) DO NOTHING RETURNING 1", claim);
    if (!inserted) return reject(inserted.error());
    if (PQntuples(*inserted) == 0) {
        Params scope;
        scope.add_id(request.tenant);
        scope.add_i32(static_cast<std::int32_t>(request.partition.value));
        scope.add_id(request.command);
        auto saved = exec_params(conn,
            "SELECT digest_version, request_digest, owner_epoch, before_ms, retention_ms, "
            "scan_limit, completed, scanned, drained, skipped_evidence, skipped, deferred "
            "FROM oly_cell.admission_backlog_drain_commands "
            "WHERE tenant_id=$1 AND partition_id=$2 AND command_id=$3 FOR UPDATE", scope);
        if (!saved) return reject(saved.error());
        if (PQntuples(*saved) != 1) {
            return reject(err("cell.storage_corrupt", "legacy drain claim missing"));
        }
        auto version = i64_at(saved->get(), 0, 0);
        auto saved_digest = content_at(saved->get(), 0, 1);
        auto saved_epoch = i64_at(saved->get(), 0, 2);
        auto saved_before = i64_at(saved->get(), 0, 3);
        auto saved_retention = i64_at(saved->get(), 0, 4);
        auto saved_limit = i64_at(saved->get(), 0, 5);
        auto completed = bool_at(saved->get(), 0, 6);
        auto scanned = i64_at(saved->get(), 0, 7);
        auto drained = i64_at(saved->get(), 0, 8);
        auto skipped_evidence = i64_at(saved->get(), 0, 9);
        auto skipped = i64_at(saved->get(), 0, 10);
        auto deferred = i64_at(saved->get(), 0, 11);
        if (!version || !saved_digest || !saved_epoch || !saved_before || !saved_retention ||
            !saved_limit || !completed || !scanned || !drained || !skipped_evidence ||
            !skipped || !deferred) {
            return reject(err("cell.storage_corrupt", "invalid legacy drain claim"));
        }
        if (*version != digest->version || *saved_digest != digest->hash) {
            return reject(err("cell.identity_conflict",
                              "legacy drain command has different parameters"));
        }
        if (*saved_epoch != request.owner_epoch.value || *saved_before != request.before_ms ||
            *saved_retention != request.retention_ms || *saved_limit != request.limit) {
            return reject(err("cell.storage_corrupt", "legacy drain claim request mismatch"));
        }
        if (!*completed) {
            return reject(err("cell.storage_corrupt", "legacy drain claim is incomplete"));
        }
        LegacyBacklogDrainReport report;
        report.digest = *digest;
        report.scanned = static_cast<std::uint32_t>(*scanned);
        report.drained = static_cast<std::uint32_t>(*drained);
        report.skipped_evidence = static_cast<std::uint32_t>(*skipped_evidence);
        report.skipped = static_cast<std::uint32_t>(*skipped);
        report.deferred = static_cast<std::uint32_t>(*deferred);
        report.replayed = true;
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return report;
    }

    Params partition;
    partition.add_i32(static_cast<std::int32_t>(request.partition.value));
    auto owner = exec_params(conn,
        "SELECT phase::text, owner_epoch, oly_cell.wall_ms() FROM oly_cell.partitions "
        "WHERE partition_id=$1 FOR UPDATE", partition);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    if (text_at(owner->get(), 0, 0) != "active") {
        return reject(err("cell.stale_owner", "partition is not ACTIVE"));
    }
    auto active_epoch = i64_at(owner->get(), 0, 1);
    auto db_now = i64_at(owner->get(), 0, 2);
    if (!active_epoch) return reject(active_epoch.error());
    if (!db_now) return reject(db_now.error());
    if (*active_epoch != request.owner_epoch.value) {
        return reject(err("cell.stale_owner", "partition owner epoch changed"));
    }
    if (request.before_ms > *db_now) {
        return reject(err("cell.invalid_legacy_drain", "before_ms must not be in the future"));
    }

    auto journal_capable = has_result_journal(conn);
    if (!journal_capable) return reject(journal_capable.error());
    auto candidate_capable = has_install_candidates(conn);
    if (!candidate_capable) return reject(candidate_capable.error());

    const std::uint32_t window =
        std::min<std::uint32_t>(max_legacy_drain_scan, request.limit * 8);
    Params scan;
    scan.add_id(request.tenant);
    scan.add_i32(static_cast<std::int32_t>(request.partition.value));
    scan.add_i64(request.before_ms);
    scan.add_i32(static_cast<std::int32_t>(window));
    auto rows = exec_params(conn,
        "SELECT r.tenant_id, r.principal_id, r.stream_id, r.action, r.command_id "
        "FROM oly_cell.receipts r "
        "WHERE r.tenant_id=$1 AND r.partition_id=$2 AND r.state IN ('accepted','running') "
        "AND r.execution_deadline_ms IS NULL AND r.accepted_at_ms <= $3 "
        "AND (NOT r.admission_metered OR r.admission_bytes IS NULL) "
        "AND NOT r.reconciliation_pending AND NOT r.audit_hold AND NOT r.recovery_hold "
        "ORDER BY r.accepted_at_ms, r.tenant_id, r.principal_id, r.stream_id, r.action, "
        "r.command_id LIMIT $4", scan);
    if (!rows) return reject(rows.error());

    struct DrainCandidate {
        CommandKey key;
        bool eligible{true};
    };
    std::vector<DrainCandidate> candidates;
    candidates.reserve(static_cast<std::size_t>(PQntuples(*rows)));
    for (int row = 0; row < PQntuples(*rows); ++row) {
        auto tenant = id_at<TenantId>(rows->get(), row, 0);
        auto principal = id_at<PrincipalId>(rows->get(), row, 1);
        auto stream_id = id_at<StreamId>(rows->get(), row, 2);
        const std::string action = text_at(rows->get(), row, 3);
        auto command = id_at<CommandId>(rows->get(), row, 4);
        if (!tenant) return reject(tenant.error());
        if (!principal) return reject(principal.error());
        if (!stream_id) return reject(stream_id.error());
        if (!command) return reject(command.error());
        candidates.push_back({{{*tenant, *stream_id}, *principal, action, *command}, true});
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const DrainCandidate& a, const DrainCandidate& b) {
                  const auto& left = a.key;
                  const auto& right = b.key;
                  if (left.resource.tenant != right.resource.tenant)
                      return left.resource.tenant < right.resource.tenant;
                  if (left.resource.stream != right.resource.stream)
                      return left.resource.stream < right.resource.stream;
                  if (left.principal != right.principal) return left.principal < right.principal;
                  if (left.action != right.action) return left.action < right.action;
                  return left.command < right.command;
              });

    LegacyBacklogDrainReport report;
    report.digest = *digest;
    report.scanned = static_cast<std::uint32_t>(candidates.size());

    // Lock streams, then receipts, in deterministic key order; same order as expiry.
    for (auto& candidate : candidates) {
        const auto& key = candidate.key;
        Params stream_params;
        stream_params.add_id(key.resource.tenant);
        stream_params.add_id(key.resource.stream);
        auto head = exec_params(conn, kStreamLockSql, stream_params);
        if (!head) return reject(head.error());
        if (PQntuples(*head) != 1) {
            return reject(err("cell.storage_corrupt", "drain receipt stream is missing"));
        }
        auto lifecycle = lifecycle_from(text_at(head->get(), 0, 4));
        if (!lifecycle) return reject(err("cell.storage_corrupt", "unknown lifecycle"));
        if (*lifecycle != Lifecycle::active) {
            candidate.eligible = false;
            ++report.skipped;
        }
    }

    for (auto& candidate : candidates) {
        if (!candidate.eligible) continue;
        const auto& key = candidate.key;
        Params receipt_params;
        receipt_params.add_id(key.resource.tenant);
        receipt_params.add_id(key.principal);
        receipt_params.add_id(key.resource.stream);
        receipt_params.add(key.action);
        receipt_params.add_id(key.command);
        auto current = exec_params(conn,
            "SELECT state::text, execution_deadline_ms IS NULL, accepted_at_ms, "
            "admission_metered, admission_bytes IS NULL, reconciliation_pending, audit_hold, "
            "recovery_hold, partition_id FROM oly_cell.receipts WHERE tenant_id=$1 "
            "AND principal_id=$2 AND stream_id=$3 AND action=$4 AND command_id=$5 FOR UPDATE",
            receipt_params);
        if (!current) return reject(current.error());
        if (PQntuples(*current) != 1) {
            candidate.eligible = false;
            ++report.skipped;
            continue;
        }
        const std::string state = text_at(current->get(), 0, 0);
        auto deadline_null = bool_at(current->get(), 0, 1);
        auto accepted_at = i64_at(current->get(), 0, 2);
        auto metered = bool_at(current->get(), 0, 3);
        auto bytes_null = bool_at(current->get(), 0, 4);
        auto reconciliation = bool_at(current->get(), 0, 5);
        auto audit_hold = bool_at(current->get(), 0, 6);
        auto recovery_hold = bool_at(current->get(), 0, 7);
        auto row_partition = i64_at(current->get(), 0, 8);
        if (!deadline_null || !accepted_at || !metered || !bytes_null || !reconciliation ||
            !audit_hold || !recovery_hold || !row_partition) {
            return reject(err("cell.storage_corrupt", "invalid legacy drain receipt row"));
        }
        if (*row_partition != static_cast<std::int64_t>(request.partition.value)) {
            return reject(err("cell.storage_corrupt",
                              "receipt partition does not match stream"));
        }
        const bool eligible =
            (state == "accepted" || state == "running") && *deadline_null &&
            *accepted_at <= request.before_ms && (!*metered || *bytes_null) &&
            !*reconciliation && !*audit_hold && !*recovery_hold;
        if (!eligible) {
            candidate.eligible = false;
            ++report.skipped;
        }
    }

    std::map<TenantAccountKey, std::int64_t> quota_accounts;
    for (const auto& candidate : candidates) {
        if (!candidate.eligible) continue;
        auto reservations = read_command_reservations(conn, candidate.key, false);
        if (!reservations) return reject(reservations.error());
        for (const auto& reservation : *reservations) {
            quota_accounts.emplace(
                TenantAccountKey{candidate.key.resource.tenant,
                                 AccountKey{static_cast<std::int32_t>(reservation.partition),
                                            raw_id(reservation.principal), reservation.unit}},
                0);
        }
    }
    if (!quota_accounts.empty()) {
        auto locked = lock_quota_accounts(conn, quota_accounts);
        if (!locked) return reject(locked.error());
    }

    for (const auto& candidate : candidates) {
        if (!candidate.eligible) continue;
        const auto& key = candidate.key;
        auto inspected = inspect_pending_command(conn, key, *journal_capable, *candidate_capable);
        if (!inspected) return reject(inspected.error());
        if (!inspected->blocker.code.empty()) {
            ++report.skipped_evidence;
            continue;
        }
        if (report.drained >= request.limit) {
            ++report.deferred;
            continue;
        }
        auto terminalized = terminalize_pending_tasks(conn, key, inspected->tasks,
                                                      "legacy drain task transition failed");
        if (!terminalized) return reject(terminalized.error());
        auto released = release_command_tickets(conn, key.resource.tenant,
                                                inspected->release_tickets,
                                                "legacy drain ticket release failed");
        if (!released) return reject(released.error());

        Params drain;
        drain.add_id(key.resource.tenant);
        drain.add_id(key.principal);
        drain.add_id(key.resource.stream);
        drain.add(key.action);
        drain.add_id(key.command);
        drain.add_i64(request.retention_ms);
        drain.add_i64(request.before_ms);
        auto drained = exec_params(conn,
            "WITH stamp AS MATERIALIZED (SELECT oly_cell.wall_ms() AS now_ms) "
            "UPDATE oly_cell.receipts r SET state='failed', result_code='legacy_drained', "
            "terminal_at_ms=GREATEST(s.now_ms, r.accepted_at_ms), "
            "retain_until_ms=GREATEST(s.now_ms, r.accepted_at_ms) + $6 "
            "FROM stamp s WHERE r.tenant_id=$1 AND r.principal_id=$2 AND r.stream_id=$3 "
            "AND r.action=$4 AND r.command_id=$5 AND r.state IN ('accepted','running') "
            "AND r.execution_deadline_ms IS NULL AND r.accepted_at_ms <= $7 "
            "AND (NOT r.admission_metered OR r.admission_bytes IS NULL) "
            "AND NOT r.reconciliation_pending AND NOT r.audit_hold AND NOT r.recovery_hold "
            "AND GREATEST(s.now_ms, r.accepted_at_ms) <= 9223372036854775807::bigint - $6 "
            "RETURNING 1", drain);
        if (!drained) return reject(drained.error());
        if (PQntuples(*drained) == 0) {
            return reject(err("cell.invalid_legacy_drain",
                              "receipt retention horizon overflow"));
        }
        if (PQntuples(*drained) != 1) {
            return reject(err("cell.storage_corrupt", "legacy drain receipt transition failed"));
        }
        Params inbox_params;
        inbox_params.add_id(key.resource.tenant);
        inbox_params.add_id(key.principal);
        inbox_params.add_id(key.resource.stream);
        inbox_params.add(key.action);
        inbox_params.add_id(key.command);
        auto inbox = exec_params(conn,
            "UPDATE oly_cell.inbox SET state='failed', claim_until_ms=NULL "
            "WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 AND action=$4 "
            "AND command_id=$5 AND state IN ('accepted','running') RETURNING 1", inbox_params);
        if (!inbox) return reject(inbox.error());
        if (PQntuples(*inbox) != 1) {
            return reject(err("cell.storage_corrupt", "legacy drain inbox transition failed"));
        }
        ++report.drained;
    }

    Params finish;
    finish.add_id(request.tenant);
    finish.add_i32(static_cast<std::int32_t>(request.partition.value));
    finish.add_id(request.command);
    finish.add_i32(static_cast<std::int32_t>(report.scanned));
    finish.add_i32(static_cast<std::int32_t>(report.drained));
    finish.add_i32(static_cast<std::int32_t>(report.skipped_evidence));
    finish.add_i32(static_cast<std::int32_t>(report.skipped));
    finish.add_i32(static_cast<std::int32_t>(report.deferred));
    auto completed = exec_params(conn,
        "UPDATE oly_cell.admission_backlog_drain_commands SET completed=true, scanned=$4, "
        "drained=$5, skipped_evidence=$6, skipped=$7, deferred=$8 "
        "WHERE tenant_id=$1 AND partition_id=$2 AND command_id=$3 AND NOT completed "
        "RETURNING 1", finish);
    if (!completed) return reject(completed.error());
    if (PQntuples(*completed) != 1) {
        return reject(err("cell.storage_corrupt", "legacy drain completion failed"));
    }

    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation == PgCommitObservation::unknown) {
        return unknown(std::move(committed.error));
    }
    if (committed.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(committed.error)};
    }
    return report;
}

CommandExpiryOutcome PostgresCellStore::expire_due_commands(const CommandExpiryRequest& request) {
    if (request.partition.value >= virtual_partition_count || request.owner_epoch.value <= 0 ||
        request.retention_ms <= 0 || request.limit == 0 || request.limit > 64) {
        return NotCommitted{err("cell.invalid_expiry", "invalid command expiry request")};
    }
    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> CommandExpiryOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> CommandExpiryOutcome {
        return CommandExpiryUnknown{request.partition, request.owner_epoch, std::move(error)};
    };

    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(request.partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    auto owner_epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!owner_epoch) return reject(owner_epoch.error());
    if (!phase) return reject(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *owner_epoch != request.owner_epoch.value) {
        return reject(err("cell.stale_owner"));
    }
    auto admission = require_admission_schema(conn);
    if (!admission) return reject(admission.error());
    auto journal_capable = has_result_journal(conn);
    if (!journal_capable) return reject(journal_capable.error());
    auto candidate_capable = has_install_candidates(conn);
    if (!candidate_capable) return reject(candidate_capable.error());

    Params scan;
    scan.add_i32(static_cast<std::int32_t>(request.partition.value));
    scan.add_i64(static_cast<std::int64_t>(request.limit));
    auto due = exec_params(conn,
        "SELECT r.tenant_id, r.principal_id, r.stream_id, r.action, r.command_id "
        "FROM oly_cell.receipts r "
        "WHERE r.partition_id=$1 AND r.state IN ('accepted','running') "
        "AND r.execution_deadline_ms IS NOT NULL AND r.execution_deadline_ms <= oly_cell.wall_ms() "
        "AND NOT r.reconciliation_pending AND NOT r.audit_hold AND NOT r.recovery_hold "
        "AND EXISTS (SELECT 1 FROM oly_cell.stream_heads h WHERE h.tenant_id=r.tenant_id "
        "AND h.stream_id=r.stream_id AND h.lifecycle='active') "
        "ORDER BY r.execution_deadline_ms, r.tenant_id, r.principal_id, r.stream_id, r.action, "
        "r.command_id LIMIT $2", scan);
    if (!due) return reject(due.error());

    struct DueCommand { CommandKey key; };
    std::vector<DueCommand> commands;
    commands.reserve(static_cast<std::size_t>(PQntuples(*due)));
    for (int row = 0; row < PQntuples(*due); ++row) {
        auto tenant = id_at<TenantId>(due->get(), row, 0);
        auto principal = id_at<PrincipalId>(due->get(), row, 1);
        auto stream_id = id_at<StreamId>(due->get(), row, 2);
        const std::string action = text_at(due->get(), row, 3);
        auto command = id_at<CommandId>(due->get(), row, 4);
        if (!tenant) return reject(tenant.error());
        if (!principal) return reject(principal.error());
        if (!stream_id) return reject(stream_id.error());
        if (!command) return reject(command.error());
        commands.push_back({{StreamKey{*tenant, *stream_id}, *principal, action, *command}});
    }

    CommandExpiryReport report;
    bool wrote = false;

    // Lock streams and receipts in deterministic key order before any quota account.
    // Keeping every command in partition -> stream -> receipt -> quota -> reservations ->
    // tasks order while prelocking the whole bounded batch's accounts once in globally
    // sorted (tenant, partition, principal, unit) order avoids cross-command deadlocks
    // with concurrent commits/cancellations and with another expiry sweep.
    std::sort(commands.begin(), commands.end(), [](const DueCommand& a, const DueCommand& b) {
        const auto& left = a.key;
        const auto& right = b.key;
        if (left.resource.tenant != right.resource.tenant)
            return left.resource.tenant < right.resource.tenant;
        if (left.resource.stream != right.resource.stream)
            return left.resource.stream < right.resource.stream;
        if (left.principal != right.principal) return left.principal < right.principal;
        if (left.action != right.action) return left.action < right.action;
        return left.command < right.command;
    });

    struct ExpiryCandidate {
        CommandKey key;
        bool eligible{};
    };
    std::vector<ExpiryCandidate> candidates;
    candidates.reserve(commands.size());

    for (const auto& item : commands) {
        const auto& key = item.key;
        Params stream_params;
        stream_params.add_id(key.resource.tenant);
        stream_params.add_id(key.resource.stream);
        auto head = exec_params(conn, kStreamLockSql, stream_params);
        if (!head) return reject(head.error());
        if (PQntuples(*head) != 1) {
            return reject(err("cell.storage_corrupt", "expired receipt stream is missing"));
        }
        auto lifecycle = lifecycle_from(text_at(head->get(), 0, 4));
        if (!lifecycle) return reject(err("cell.storage_corrupt", "unknown lifecycle"));
        if (*lifecycle != Lifecycle::active) {
            ++report.skipped;
            continue;
        }
        candidates.push_back({key, false});
    }

    const auto add_key = [](const CommandKey& key, Params& params) {
        params.add_id(key.resource.tenant);
        params.add_id(key.principal);
        params.add_id(key.resource.stream);
        params.add(key.action);
        params.add_id(key.command);
    };

    for (auto& candidate : candidates) {
        const auto& key = candidate.key;
        Params receipt_params;
        add_key(key, receipt_params);
        auto current = exec_params(conn,
            "SELECT partition_id, state::text, accepted_at_ms, reconciliation_pending, "
            "audit_hold, recovery_hold, execution_deadline_ms, oly_cell.wall_ms() "
            "FROM oly_cell.receipts WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 "
            "AND action=$4 AND command_id=$5 FOR UPDATE", receipt_params);
        if (!current) return reject(current.error());
        if (PQntuples(*current) != 1) {
            ++report.skipped;
            continue;
        }
        auto saved_partition = i64_at(current->get(), 0, 0);
        auto parsed_state = command_state_from(text_at(current->get(), 0, 1));
        auto accepted_at = i64_at(current->get(), 0, 2);
        auto reconciliation = bool_at(current->get(), 0, 3);
        auto audit_hold = bool_at(current->get(), 0, 4);
        auto recovery_hold = bool_at(current->get(), 0, 5);
        auto deadline = optional_i64_at(current->get(), 0, 6);
        auto db_now = i64_at(current->get(), 0, 7);
        if (!saved_partition) return reject(saved_partition.error());
        if (!parsed_state) return reject(err("cell.storage_corrupt", "unknown command state"));
        if (!accepted_at) return reject(accepted_at.error());
        if (!reconciliation) return reject(reconciliation.error());
        if (!audit_hold) return reject(audit_hold.error());
        if (!recovery_hold) return reject(recovery_hold.error());
        if (!deadline) return reject(deadline.error());
        if (!db_now) return reject(db_now.error());
        if (*saved_partition != static_cast<std::int64_t>(request.partition.value)) {
            return reject(err("cell.storage_corrupt", "receipt partition does not match stream"));
        }
        if ((*parsed_state != CommandState::accepted && *parsed_state != CommandState::running) ||
            !*deadline || **deadline > *db_now || *reconciliation || *audit_hold || *recovery_hold) {
            ++report.skipped;
            continue;
        }
        candidate.eligible = true;
    }

    std::map<TenantAccountKey, std::int64_t> quota_accounts;
    for (const auto& candidate : candidates) {
        if (!candidate.eligible) continue;
        auto reservations = read_command_reservations(conn, candidate.key, false);
        if (!reservations) return reject(reservations.error());
        for (const auto& reservation : *reservations) {
            quota_accounts.emplace(
                TenantAccountKey{candidate.key.resource.tenant,
                                 AccountKey{static_cast<std::int32_t>(reservation.partition),
                                            raw_id(reservation.principal), reservation.unit}},
                0);
        }
    }
    if (!quota_accounts.empty()) {
        auto locked = lock_quota_accounts(conn, quota_accounts);
        if (!locked) return reject(locked.error());
    }

    for (const auto& candidate : candidates) {
        if (!candidate.eligible) continue;
        const auto& key = candidate.key;
        auto inspected = inspect_pending_command(conn, key, *journal_capable, *candidate_capable);
        if (!inspected) return reject(inspected.error());
        if (!inspected->blocker.code.empty()) {
            Params mark;
            mark.add_id(key.resource.tenant);
            mark.add_id(key.principal);
            mark.add_id(key.resource.stream);
            mark.add(key.action);
            mark.add_id(key.command);
            auto marked = exec_params(conn,
                "UPDATE oly_cell.receipts SET reconciliation_pending=true "
                "WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 AND action=$4 "
                "AND command_id=$5 AND state IN ('accepted','running') "
                "AND execution_deadline_ms IS NOT NULL AND execution_deadline_ms <= oly_cell.wall_ms() "
                "AND NOT reconciliation_pending AND NOT audit_hold AND NOT recovery_hold RETURNING 1",
                mark);
            if (!marked) return reject(marked.error());
            if (PQntuples(*marked) != 1) {
                return reject(err("cell.storage_corrupt", "expiry reconciliation mark failed"));
            }
            ++report.reconciliation_marked;
            wrote = true;
            continue;
        }
        auto terminalized = terminalize_pending_tasks(conn, key, inspected->tasks,
                                                      "task expiry transition failed");
        if (!terminalized) return reject(terminalized.error());
        auto released = release_command_tickets(conn, key.resource.tenant, inspected->release_tickets,
                                                "task expiry ticket release failed");
        if (!released) return reject(released.error());

        Params expire;
        add_key(key, expire);
        expire.add_i64(request.retention_ms);
        auto expired = exec_params(conn,
            "WITH stamp AS MATERIALIZED (SELECT oly_cell.wall_ms() AS now_ms) "
            "UPDATE oly_cell.receipts r SET state='failed', result_code='deadline_exceeded', "
            "terminal_at_ms=GREATEST(s.now_ms, r.accepted_at_ms), "
            "retain_until_ms=GREATEST(s.now_ms, r.accepted_at_ms) + $6 "
            "FROM stamp s WHERE r.tenant_id=$1 AND r.principal_id=$2 AND r.stream_id=$3 "
            "AND r.action=$4 AND r.command_id=$5 AND r.state IN ('accepted','running') "
            "AND r.execution_deadline_ms IS NOT NULL AND r.execution_deadline_ms <= s.now_ms "
            "AND NOT r.reconciliation_pending AND NOT r.audit_hold AND NOT r.recovery_hold "
            "AND GREATEST(s.now_ms, r.accepted_at_ms) <= 9223372036854775807::bigint - $6 "
            "RETURNING 1", expire);
        if (!expired) return reject(expired.error());
        if (PQntuples(*expired) == 0) {
            return reject(err("cell.invalid_expiry", "receipt retention horizon overflow"));
        }
        if (PQntuples(*expired) != 1) {
            return reject(err("cell.storage_corrupt", "receipt expiry transition failed"));
        }
        Params inbox_params;
        add_key(key, inbox_params);
        auto inbox = exec_params(conn,
            "UPDATE oly_cell.inbox SET state='failed', claim_until_ms=NULL "
            "WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 AND action=$4 "
            "AND command_id=$5 AND state IN ('accepted','running') RETURNING 1", inbox_params);
        if (!inbox) return reject(inbox.error());
        if (PQntuples(*inbox) != 1) {
            return reject(err("cell.storage_corrupt", "inbox expiry transition failed"));
        }
        ++report.expired;
        wrote = true;
    }

    if (!wrote) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return report;
    }
    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation == PgCommitObservation::unknown) {
        return unknown(std::move(committed.error));
    }
    if (committed.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(committed.error)};
    }
    return report;
}

TaskBoundaryOutcome PostgresCellStore::begin_dispatch(const TaskDispatchIntent& intent) {
    auto shape = validate_dispatch_intent_shape(intent);
    if (!shape) return boundary_not_committed(shape.error());

    auto lease = impl_->acquire();
    if (!lease) return boundary_not_committed(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return boundary_not_committed(connected.error());
    if (!lease->connection().dispatch_authorization) {
        return boundary_not_committed(err("cell.schema_upgrade_required", "dispatch requires migration 0003"));
    }
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return boundary_not_committed(begin.error());
    }
    const auto reject = [&](Error error) -> TaskBoundaryOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return boundary_not_committed(std::move(error));
    };
    const auto unknown = [&](Error error) -> TaskBoundaryOutcome {
        return boundary_unknown(std::move(error));
    };

    const PartitionId partition = partition_for(intent.claim.stream);
    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    auto owner_epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!owner_epoch) return reject(owner_epoch.error());
    if (!phase) return reject(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *owner_epoch != intent.claim.epoch.value) {
        return reject(err("cell.stale_owner"));
    }

    auto authorized = check_dispatch_authorization(conn, intent.claim.stream, intent.claim.task);
    if (!authorized) return reject(authorized.error());

    auto task = read_dispatch_task_row(conn, intent.claim.stream, intent.claim.task);
    if (!task) return reject(task.error());
    if (task->stream != intent.claim.stream.stream) {
        return reject(err("cell.task_scope_mismatch", intent.claim.task.str()));
    }
    if (task->partition != static_cast<std::int64_t>(partition.value)) {
        return reject(err("cell.storage_corrupt", "task partition does not match stream"));
    }
    if (task->generation != intent.claim.generation.value ||
        task->attempt != intent.claim.attempt.value) {
        return reject(err("cell.stale_generation", intent.claim.task.str()));
    }
    auto retained = reject_retained_dispatch(conn, intent.claim);
    if (!retained) return reject(retained.error());

    auto attempt = read_dispatch_attempt(conn, intent.claim.stream, intent.claim.task,
                                         intent.claim.attempt);
    if (!attempt) return reject(attempt.error());

    if (task->state == "dispatching") {
        if (!*attempt) {
            return reject(err("cell.storage_corrupt", "dispatching task has no attempt row"));
        }
        if (!dispatch_attempt_matches(**attempt, intent)) {
            return reject(err("cell.dispatch_intent_conflict", intent.claim.task.str()));
        }
        if ((*attempt)->state != "dispatching") {
            return reject(err("cell.task_not_dispatchable", (*attempt)->state));
        }
        if ((*attempt)->external_request_state == "unknown") {
            return reject(err("cell.dispatch_already_unknown", intent.claim.task.str()));
        }
        if ((*attempt)->external_request_state == "sent") {
            return reject(err("cell.dispatch_already_sent", intent.claim.task.str()));
        }
        if ((*attempt)->external_request_state != "intent") {
            return reject(err("cell.storage_corrupt", "unknown external request state"));
        }
        auto evidence = collect_evidence(conn, lease->connection().instance,
                                         static_cast<std::uint64_t>(*owner_epoch));
        if (!evidence) return reject(evidence.error());
        auto commit_attempt = try_commit(conn);
        if (commit_attempt.drop_connection) lease->drop_connection();
        if (commit_attempt.observation == PgCommitObservation::not_committed) {
            return boundary_not_committed(std::move(commit_attempt.error));
        }
        if (commit_attempt.observation == PgCommitObservation::unknown) {
            return unknown(std::move(commit_attempt.error));
        }
        return boundary_confirmed(std::move(*evidence), true);
    }
    if (task->state == "unknown") {
        return reject(err("cell.dispatch_already_unknown", intent.claim.task.str()));
    }
    if (task->state != "claimed") {
        return reject(err("cell.task_not_dispatchable", task->state));
    }
    if (*attempt) {
        return reject(err("cell.storage_corrupt", "claimed task already has an attempt row"));
    }
    if (!task->claim_until || *task->claim_until <= task->db_now) {
        return reject(err("cell.claim_expired", intent.claim.task.str()));
    }
    if (task->execution_deadline && *task->execution_deadline <= task->db_now) {
        return reject(err("cell.task_deadline_expired", intent.claim.task.str()));
    }

    Params attempt_params;
    attempt_params.add_id(intent.claim.stream.tenant);
    attempt_params.add_id(intent.claim.task);
    attempt_params.add_i64(intent.claim.attempt.value);
    attempt_params.add_i64(intent.claim.generation.value);
    attempt_params.add(intent.supplier);
    attempt_params.add(intent.effect_key);
    attempt_params.add(intent.supplier_supports_idempotency ? "true" : "false");
    auto inserted = exec_params(conn, kAttemptDispatchInsertSql, attempt_params);
    if (!inserted) return reject(inserted.error());

    Params task_params;
    task_params.add_id(intent.claim.stream.tenant);
    task_params.add_id(intent.claim.task);
    task_params.add_i64(intent.claim.generation.value);
    task_params.add_i64(intent.claim.attempt.value);
    auto dispatched = exec_params(conn, kTaskBeginDispatchSql, task_params);
    if (!dispatched) return reject(dispatched.error());
    if (PQntuples(*dispatched) != 1) {
        return reject(err("cell.claim_conflict", "task dispatching transition failed"));
    }

    auto evidence = collect_evidence(conn, lease->connection().instance,
                                     static_cast<std::uint64_t>(*owner_epoch));
    if (!evidence) return reject(evidence.error());
    auto commit_attempt = try_commit(conn);
    if (commit_attempt.drop_connection) lease->drop_connection();
    if (commit_attempt.observation == PgCommitObservation::not_committed) {
        return boundary_not_committed(std::move(commit_attempt.error));
    }
    if (commit_attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(commit_attempt.error));
    }
    return boundary_confirmed(std::move(*evidence), false);
}

TaskBoundaryOutcome PostgresCellStore::confirm_dispatch_sent(const TaskDispatchIntent& intent) {
    auto shape = validate_dispatch_intent_shape(intent);
    if (!shape) return boundary_not_committed(shape.error());

    auto lease = impl_->acquire();
    if (!lease) return boundary_not_committed(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return boundary_not_committed(connected.error());
    if (!lease->connection().dispatch_authorization) {
        return boundary_not_committed(err("cell.schema_upgrade_required", "dispatch requires migration 0003"));
    }
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return boundary_not_committed(begin.error());
    }
    const auto reject = [&](Error error) -> TaskBoundaryOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return boundary_not_committed(std::move(error));
    };
    const auto unknown = [&](Error error) -> TaskBoundaryOutcome {
        return boundary_unknown(std::move(error));
    };

    const PartitionId partition = partition_for(intent.claim.stream);
    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    auto owner_epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!owner_epoch) return reject(owner_epoch.error());
    if (!phase) return reject(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *owner_epoch != intent.claim.epoch.value) {
        return reject(err("cell.stale_owner"));
    }

    auto authorized = check_dispatch_authorization(conn, intent.claim.stream, intent.claim.task);
    if (!authorized) return reject(authorized.error());

    auto task = read_dispatch_task_row(conn, intent.claim.stream, intent.claim.task);
    if (!task) return reject(task.error());
    if (task->stream != intent.claim.stream.stream ||
        task->partition != static_cast<std::int64_t>(partition.value)) {
        return reject(err("cell.task_scope_mismatch", intent.claim.task.str()));
    }
    if (task->generation != intent.claim.generation.value ||
        task->attempt != intent.claim.attempt.value) {
        return reject(err("cell.task_not_dispatchable", task->state));
    }
    auto retained = reject_retained_dispatch(conn, intent.claim);
    if (!retained) return reject(retained.error());
    if (task->state != "dispatching") {
        return reject(err("cell.task_not_dispatchable", task->state));
    }

    auto attempt = read_dispatch_attempt(conn, intent.claim.stream, intent.claim.task,
                                         intent.claim.attempt);
    if (!attempt) return reject(attempt.error());
    if (!*attempt) {
        return reject(err("cell.storage_corrupt", "dispatching task has no attempt row"));
    }
    if (!dispatch_attempt_matches(**attempt, intent)) {
        return reject(err("cell.dispatch_intent_conflict", intent.claim.task.str()));
    }
    if ((*attempt)->state != "dispatching") {
        return reject(err("cell.storage_corrupt", "attempt is not dispatching"));
    }
    if (!task->claim_until || *task->claim_until <= task->db_now) {
        return reject(err("cell.claim_expired", intent.claim.task.str()));
    }
    if (task->execution_deadline && *task->execution_deadline <= task->db_now) {
        return reject(err("cell.task_deadline_expired", intent.claim.task.str()));
    }
    if ((*attempt)->external_request_state == "sent") {
        auto evidence = collect_evidence(conn, lease->connection().instance,
                                         static_cast<std::uint64_t>(*owner_epoch));
        if (!evidence) return reject(evidence.error());
        auto commit_attempt = try_commit(conn);
        if (commit_attempt.drop_connection) lease->drop_connection();
        if (commit_attempt.observation == PgCommitObservation::not_committed) {
            return boundary_not_committed(std::move(commit_attempt.error));
        }
        if (commit_attempt.observation == PgCommitObservation::unknown) {
            return unknown(std::move(commit_attempt.error));
        }
        return boundary_confirmed(std::move(*evidence), true);
    }
    if ((*attempt)->external_request_state == "unknown") {
        return reject(err("cell.dispatch_already_unknown", intent.claim.task.str()));
    }
    if ((*attempt)->external_request_state != "intent") {
        return reject(err("cell.storage_corrupt", "unknown external request state"));
    }

    Params sent_params;
    sent_params.add_id(intent.claim.stream.tenant);
    sent_params.add_id(intent.claim.task);
    sent_params.add_i64(intent.claim.attempt.value);
    auto sent = exec_params(conn, kAttemptMarkSentSql, sent_params);
    if (!sent) return reject(sent.error());
    if (PQntuples(*sent) != 1) {
        return reject(err("cell.claim_conflict", "attempt sent transition failed"));
    }

    auto evidence = collect_evidence(conn, lease->connection().instance,
                                     static_cast<std::uint64_t>(*owner_epoch));
    if (!evidence) return reject(evidence.error());
    auto commit_attempt = try_commit(conn);
    if (commit_attempt.drop_connection) lease->drop_connection();
    if (commit_attempt.observation == PgCommitObservation::not_committed) {
        return boundary_not_committed(std::move(commit_attempt.error));
    }
    if (commit_attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(commit_attempt.error));
    }
    return boundary_confirmed(std::move(*evidence), false);
}

TaskBoundaryOutcome PostgresCellStore::retry_undispatched(const TaskClaimRef& claim) {
    auto shape = validate_claim_ref_shape(claim);
    if (!shape) return boundary_not_committed(shape.error());

    auto lease = impl_->acquire();
    if (!lease) return boundary_not_committed(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return boundary_not_committed(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return boundary_not_committed(begin.error());
    }
    const auto reject = [&](Error error) -> TaskBoundaryOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return boundary_not_committed(std::move(error));
    };
    const auto unknown = [&](Error error) -> TaskBoundaryOutcome {
        return boundary_unknown(std::move(error));
    };

    const PartitionId partition = partition_for(claim.stream);
    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    auto owner_epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!owner_epoch) return reject(owner_epoch.error());
    if (!phase) return reject(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *owner_epoch != claim.epoch.value) {
        return reject(err("cell.stale_owner"));
    }

    auto task = read_dispatch_task_row(conn, claim.stream, claim.task);
    if (!task) return reject(task.error());
    if (task->stream != claim.stream.stream ||
        task->partition != static_cast<std::int64_t>(partition.value)) {
        return reject(err("cell.task_scope_mismatch", claim.task.str()));
    }
    auto attempt = read_dispatch_attempt(conn, claim.stream, claim.task, claim.attempt);
    if (!attempt) return reject(attempt.error());

    const auto confirm_replay = [&]() -> TaskBoundaryOutcome {
        auto evidence = collect_evidence(conn, lease->connection().instance,
                                         static_cast<std::uint64_t>(*owner_epoch));
        if (!evidence) return reject(evidence.error());
        auto commit_attempt = try_commit(conn);
        if (commit_attempt.drop_connection) lease->drop_connection();
        if (commit_attempt.observation == PgCommitObservation::not_committed) {
            return boundary_not_committed(std::move(commit_attempt.error));
        }
        if (commit_attempt.observation == PgCommitObservation::unknown) {
            return unknown(std::move(commit_attempt.error));
        }
        return boundary_confirmed(std::move(*evidence), true);
    };

    if (task->state == "ready" && task->generation == claim.generation.value + 1 &&
        task->attempt == claim.attempt.value && attempt && *attempt &&
        (*attempt)->state == "dispatching" && (*attempt)->external_request_state == "intent") {
        return confirm_replay();
    }
    if (task->generation != claim.generation.value ||
        task->attempt != claim.attempt.value) {
        return reject(err("cell.stale_generation", claim.task.str()));
    }
    if (task->state == "claimed") {
        if (*attempt) {
            return reject(err("cell.dispatch_not_retryable", "claimed task has attempt evidence"));
        }
        Params update;
        update.add_id(claim.stream.tenant);
        update.add_id(claim.task);
        update.add_i64(claim.generation.value + 1);
        update.add_i64(claim.generation.value);
        update.add_i64(claim.attempt.value);
        auto ready = exec_params(conn, kTaskRetryReadyFromClaimedSql, update);
        if (!ready) return reject(ready.error());
        if (PQntuples(*ready) != 1) {
            return reject(err("cell.claim_conflict", "claimed retry transition failed"));
        }
    } else if (task->state == "dispatching") {
        if (!*attempt || (*attempt)->state != "dispatching" ||
            (*attempt)->external_request_state != "intent") {
            return reject(err("cell.dispatch_not_retryable", claim.task.str()));
        }
        Params update;
        update.add_id(claim.stream.tenant);
        update.add_id(claim.task);
        update.add_i64(claim.generation.value + 1);
        update.add_i64(claim.generation.value);
        update.add_i64(claim.attempt.value);
        auto ready = exec_params(conn, kTaskRetryReadyFromDispatchingSql, update);
        if (!ready) return reject(ready.error());
        if (PQntuples(*ready) != 1) {
            return reject(err("cell.claim_conflict", "dispatching retry transition failed"));
        }
    } else {
        return reject(err("cell.dispatch_not_retryable", task->state));
    }

    auto evidence = collect_evidence(conn, lease->connection().instance,
                                     static_cast<std::uint64_t>(*owner_epoch));
    if (!evidence) return reject(evidence.error());
    auto commit_attempt = try_commit(conn);
    if (commit_attempt.drop_connection) lease->drop_connection();
    if (commit_attempt.observation == PgCommitObservation::not_committed) {
        return boundary_not_committed(std::move(commit_attempt.error));
    }
    if (commit_attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(commit_attempt.error));
    }
    return boundary_confirmed(std::move(*evidence), false);
}

TaskBoundaryOutcome PostgresCellStore::mark_dispatch_unknown(const TaskDispatchIntent& intent) {
    auto shape = validate_dispatch_intent_shape(intent);
    if (!shape) return boundary_not_committed(shape.error());

    auto lease = impl_->acquire();
    if (!lease) return boundary_not_committed(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return boundary_not_committed(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return boundary_not_committed(begin.error());
    }
    const auto reject = [&](Error error) -> TaskBoundaryOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return boundary_not_committed(std::move(error));
    };
    const auto unknown = [&](Error error) -> TaskBoundaryOutcome {
        return boundary_unknown(std::move(error));
    };

    const PartitionId partition = partition_for(intent.claim.stream);
    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    auto owner_epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!owner_epoch) return reject(owner_epoch.error());
    if (!phase) return reject(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *owner_epoch != intent.claim.epoch.value) {
        return reject(err("cell.stale_owner"));
    }

    auto task = read_dispatch_task_row(conn, intent.claim.stream, intent.claim.task);
    if (!task) return reject(task.error());
    if (task->stream != intent.claim.stream.stream ||
        task->partition != static_cast<std::int64_t>(partition.value)) {
        return reject(err("cell.task_scope_mismatch", intent.claim.task.str()));
    }
    if (task->generation != intent.claim.generation.value ||
        task->attempt != intent.claim.attempt.value) {
        return reject(err("cell.stale_generation", intent.claim.task.str()));
    }
    auto attempt = read_dispatch_attempt(conn, intent.claim.stream, intent.claim.task,
                                         intent.claim.attempt);
    if (!attempt) return reject(attempt.error());
    if (!*attempt) {
        return reject(err("cell.storage_corrupt", "dispatching task has no attempt row"));
    }
    if (!dispatch_attempt_matches(**attempt, intent)) {
        return reject(err("cell.dispatch_intent_conflict", intent.claim.task.str()));
    }
    if ((*attempt)->state != "dispatching") {
        return reject(err("cell.storage_corrupt", "attempt is not dispatching"));
    }
    if (task->state != "dispatching" && task->state != "unknown") {
        return reject(err("cell.task_not_dispatchable", task->state));
    }
    if ((*attempt)->external_request_state == "intent") {
        return reject(err("cell.dispatch_not_sent", "intent-only dispatch requires safe retry"));
    }
    if ((*attempt)->external_request_state != "sent" &&
        (*attempt)->external_request_state != "unknown") {
        return reject(err("cell.storage_corrupt", "unknown external request state"));
    }

    const bool already_unknown = task->state == "unknown" &&
                                 (*attempt)->external_request_state == "unknown";
    if (!already_unknown) {
        Params attempt_params;
        attempt_params.add_id(intent.claim.stream.tenant);
        attempt_params.add_id(intent.claim.task);
        attempt_params.add_i64(intent.claim.attempt.value);
        auto attempt_unknown = exec_params(conn, kAttemptMarkUnknownSql, attempt_params);
        if (!attempt_unknown) return reject(attempt_unknown.error());
        if (PQntuples(*attempt_unknown) != 1) {
            return reject(err("cell.claim_conflict", "attempt unknown transition failed"));
        }
        if (task->state == "dispatching") {
            Params task_params;
            task_params.add_id(intent.claim.stream.tenant);
            task_params.add_id(intent.claim.task);
            task_params.add_i64(intent.claim.generation.value);
            auto task_unknown = exec_params(conn, kTaskDispatchingToUnknownSql, task_params);
            if (!task_unknown) return reject(task_unknown.error());
            if (PQntuples(*task_unknown) != 1) {
                return reject(err("cell.claim_conflict", "task unknown transition failed"));
            }
        }
    }

    auto evidence = collect_evidence(conn, lease->connection().instance,
                                     static_cast<std::uint64_t>(*owner_epoch));
    if (!evidence) return reject(evidence.error());
    auto commit_attempt = try_commit(conn);
    if (commit_attempt.drop_connection) lease->drop_connection();
    if (commit_attempt.observation == PgCommitObservation::not_committed) {
        return boundary_not_committed(std::move(commit_attempt.error));
    }
    if (commit_attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(commit_attempt.error));
    }
    return boundary_confirmed(std::move(*evidence), already_unknown);
}

Result<std::vector<TaskClaim>> PostgresCellStore::claim_due(PartitionId partition,
                                                            OwnerEpoch epoch, UnixMillis now,
                                                            UnixMillis claim_until,
                                                            std::uint32_t limit) {
    if (partition.value >= virtual_partition_count) {
        return unexpected(err("cell.invalid_partition", "partition out of range"));
    }
    if (epoch.value <= 0) {
        return unexpected(err("cell.invalid_owner_epoch"));
    }
    if (now.value < 0 || claim_until.value <= now.value) {
        return unexpected(err("cell.invalid_claim", "claim window must end after now"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<std::vector<TaskClaim>> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };

    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return fail(owner.error());
    if (PQntuples(*owner) != 1) return fail(err("cell.partition_missing"));
    auto owner_epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!owner_epoch) return fail(owner_epoch.error());
    if (!phase) return fail(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *owner_epoch != epoch.value) {
        return fail(err("cell.stale_owner"));
    }

    Params due_params;
    due_params.add_i32(static_cast<std::int32_t>(partition.value));
    due_params.add_i64(now.value);
    due_params.add_i64(static_cast<std::int64_t>(limit));
    auto due = exec_params(conn, kDueTaskSelectSql, due_params);
    if (!due) return fail(due.error());

    std::vector<TaskClaim> claims;
    claims.reserve(static_cast<std::size_t>(PQntuples(*due)));
    for (int row_index = 0; row_index < PQntuples(*due); ++row_index) {
        auto tenant = id_at<TenantId>(due->get(), row_index, 0);
        auto task = id_at<TaskId>(due->get(), row_index, 1);
        auto stream_id = id_at<StreamId>(due->get(), row_index, 2);
        auto origin = id_at<CommandId>(due->get(), row_index, 3);
        auto row_partition = i64_at(due->get(), row_index, 4);
        auto due_generation = i64_at(due->get(), row_index, 5);
        auto due_attempt = i64_at(due->get(), row_index, 6);
        auto ready_at = i64_at(due->get(), row_index, 7);
        auto deadline = optional_i64_at(due->get(), row_index, 8);
        auto input = bytea_at(due->get(), row_index, 10);
        if (!tenant) return fail(tenant.error());
        if (!task) return fail(task.error());
        if (!stream_id) return fail(stream_id.error());
        if (!origin) return fail(origin.error());
        if (!row_partition) return fail(row_partition.error());
        if (!due_generation) return fail(due_generation.error());
        if (!due_attempt) return fail(due_attempt.error());
        if (!ready_at) return fail(ready_at.error());
        if (!deadline) return fail(deadline.error());
        if (!input) return fail(input.error());
        if (*row_partition != static_cast<std::int64_t>(partition.value)) {
            return fail(err("cell.storage_corrupt", "task row escaped its partition"));
        }
        constexpr auto counter_max = std::numeric_limits<std::int64_t>::max();
        if (*due_generation <= 0 || *due_generation == counter_max ||
            *due_attempt < 0 || *due_attempt == counter_max) {
            return fail(err("cell.counter_exhausted", "task generation/attempt cannot advance"));
        }
        const std::int64_t new_generation = *due_generation + 1;
        const std::int64_t new_attempt = *due_attempt + 1;

        Params claim_params;
        claim_params.add_id(*tenant);
        claim_params.add_id(*task);
        claim_params.add_i64(new_generation);
        claim_params.add_i64(new_attempt);
        claim_params.add_i64(claim_until.value);
        claim_params.add_i64(*due_generation);
        auto claimed = exec_params(conn, kTaskClaimSql, claim_params);
        if (!claimed) return fail(claimed.error());
        if (PQntuples(*claimed) != 1) {
            return fail(err("cell.claim_conflict", "task claim row was not updated"));
        }

        TaskClaim claim;
        claim.task.id = *task;
        claim.task.stream = {*tenant, *stream_id};
        claim.task.origin = *origin;
        claim.task.state = TaskState::claimed;
        claim.task.generation = Generation{new_generation};
        claim.task.attempt = Attempt{new_attempt};
        claim.task.ready_at = UnixMillis{*ready_at};
        if (*deadline) claim.task.execution_deadline = UnixMillis{**deadline};
        if (!PQgetisnull(due->get(), row_index, 9)) {
            auto ticket = id_at<TicketId>(due->get(), row_index, 9);
            if (!ticket) return fail(ticket.error());
            claim.task.ticket = *ticket;
        }
        claim.task.input = std::move(*input);
        claim.generation = Generation{new_generation};
        claim.claim_until = claim_until;
        claims.push_back(std::move(claim));
    }

    // Evidence requires a real WAL flush position. It is only attached after a confirmed
    // COMMIT below; an unknown/lost COMMIT returns an error and never a claim vector.
    std::optional<CommitEvidence> evidence;
    if (!claims.empty()) {
        auto collected = collect_evidence(conn, lease->connection().instance,
                                          static_cast<std::uint64_t>(*owner_epoch));
        if (!collected) return fail(collected.error());
        evidence = std::move(*collected);
    }
    auto commit_attempt = try_commit(conn);
    if (commit_attempt.drop_connection) lease->drop_connection();
    if (commit_attempt.observation == PgCommitObservation::not_committed) {
        return unexpected(std::move(commit_attempt.error));
    }
    if (commit_attempt.observation == PgCommitObservation::unknown) {
        return unexpected(std::move(commit_attempt.error));
    }
    if (evidence) {
        for (auto& claim : claims) claim.evidence = *evidence;
    }
    return claims;
}

Result<TaskRecoveryPage> PostgresCellStore::scan_expired_claims(
    PartitionId partition, OwnerEpoch epoch, std::uint32_t limit,
    const std::optional<TaskRecoveryCursor>& after) {
    if (partition.value >= virtual_partition_count) {
        return unexpected(err("cell.invalid_partition"));
    }
    if (epoch.value <= 0) return unexpected(err("cell.invalid_owner_epoch"));
    if (limit == 0 || limit > 64) return unexpected(err("cell.invalid_recovery_limit"));
    if (after && (after->claim_until.value < 0 || after->tenant.is_nil() ||
                  after->task.is_nil())) {
        return unexpected(err("cell.invalid_recovery_cursor"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<TaskRecoveryPage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return fail(owner.error());
    if (PQntuples(*owner) != 1) return fail(err("cell.partition_missing"));
    auto owner_epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!owner_epoch) return fail(owner_epoch.error());
    if (!phase) return fail(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *owner_epoch != epoch.value) {
        return fail(err("cell.stale_owner"));
    }

    Params params;
    params.add_i32(static_cast<std::int32_t>(partition.value));
    params.add_i64(after ? after->claim_until.value : -1);
    params.add_id(after ? after->tenant : TenantId{});
    params.add_id(after ? after->task : TaskId{});
    params.add_i64(limit);
    auto rows = exec_params(conn, kExpiredTaskSelectSql, params);
    if (!rows) return fail(rows.error());
    TaskRecoveryPage page;
    page.claims.reserve(static_cast<std::size_t>(PQntuples(*rows)));
    for (int row = 0; row < PQntuples(*rows); ++row) {
        auto tenant = id_at<TenantId>(rows->get(), row, 0);
        auto task = id_at<TaskId>(rows->get(), row, 1);
        auto stream = id_at<StreamId>(rows->get(), row, 2);
        auto generation = i64_at(rows->get(), row, 3);
        auto attempt = i64_at(rows->get(), row, 4);
        auto until = i64_at(rows->get(), row, 5);
        if (!tenant) return fail(tenant.error());
        if (!task) return fail(task.error());
        if (!stream) return fail(stream.error());
        if (!generation) return fail(generation.error());
        if (!attempt) return fail(attempt.error());
        if (!until) return fail(until.error());
        const StreamKey key{*tenant, *stream};
        if (partition_for(key) != partition || *generation <= 0 || *attempt <= 0 ||
            *until < 0) {
            return fail(err("cell.storage_corrupt", "invalid recovery candidate scope"));
        }
        page.claims.push_back(TaskClaimRef{*task, key, epoch,
                                          Generation{*generation}, Attempt{*attempt}});
        page.next = TaskRecoveryCursor{UnixMillis{*until}, *tenant, *task};
    }
    if (page.claims.size() < limit) page.next.reset();
    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation != PgCommitObservation::confirmed) {
        return unexpected(std::move(committed.error));
    }
    return page;
}

TaskBoundaryOutcome PostgresCellStore::retain_result(const TaskResultRecord& record) {
    auto shape = validate_claim_ref_shape(record.claim);
    if (!shape) return boundary_not_committed(shape.error());
    if (record.codec_version == 0 || record.payload.empty() ||
        record.payload.size() > max_task_result_payload_bytes) {
        return boundary_not_committed(err("cell.invalid_result_record"));
    }
    if (sha256(record.payload) != record.payload_digest) {
        return boundary_not_committed(err("cell.result_digest_mismatch"));
    }
    auto lease = impl_->acquire();
    if (!lease) return boundary_not_committed(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return boundary_not_committed(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        return boundary_not_committed(begin.error());
    }
    const auto reject = [&](Error error) -> TaskBoundaryOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return boundary_not_committed(std::move(error));
    };
    auto capable = has_result_journal(conn);
    if (!capable) return reject(capable.error());
    if (!*capable) return reject(err("cell.schema_upgrade_required", "result journal requires migration 0006"));
    const auto& claim = record.claim;
    const auto partition = partition_for(claim.stream);
    auto fenced = fence_result_journal(conn, partition, claim.epoch);
    if (!fenced) return reject(fenced.error());
    auto authorized = check_dispatch_authorization(conn, claim.stream, claim.task);
    if (!authorized) return reject(authorized.error());
    auto task = read_dispatch_task_row(conn, claim.stream, claim.task);
    if (!task) return reject(task.error());
    if (task->stream != claim.stream.stream || task->partition != partition.value) {
        return reject(err("cell.task_scope_mismatch"));
    }
    if (task->generation != claim.generation.value) return reject(err("cell.stale_generation"));
    if (task->attempt != claim.attempt.value) return reject(err("cell.stale_attempt"));
    if (task->state != "claimed" && task->state != "dispatching" && task->state != "unknown") {
        return reject(err("cell.task_not_installable", task->state));
    }
    // Lease expiry never discards a late known result. A preparation rejection has
    // no attempt row; dispatched tasks must retain their authoritative intent.
    auto attempt = read_dispatch_attempt(conn, claim.stream, claim.task, claim.attempt);
    if (!attempt) return reject(attempt.error());
    if (!*attempt && task->state != "claimed") {
        return reject(err("cell.storage_corrupt", "dispatched task has no attempt evidence"));
    }
    if (*attempt && ((*attempt)->generation != claim.generation.value ||
                     (*attempt)->attempt != claim.attempt.value)) {
        return reject(err("cell.stale_attempt"));
    }
    Params params;
    params.add_id(claim.stream.tenant);
    params.add_id(claim.task);
    params.add_id(claim.stream.stream);
    params.add_i32(static_cast<std::int32_t>(partition.value));
    params.add_i64(claim.generation.value);
    params.add_i64(claim.attempt.value);
    params.add_i64(claim.epoch.value);
    params.add_i64(record.codec_version);
    params.add_bytes(record.payload);
    params.add_content(record.payload_digest);
    auto inserted = exec_params(conn,
        "INSERT INTO oly_cell.task_result_journal "
        "(tenant_id, task_id, stream_id, partition_id, generation, attempt, retained_epoch, "
        "codec_version, payload, payload_digest) VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10) "
        "ON CONFLICT (tenant_id, task_id, generation, attempt) DO NOTHING RETURNING 1", params);
    if (!inserted) return reject(inserted.error());
    const bool replayed = PQntuples(*inserted) == 0;
    if (replayed) {
        auto same = exec_params(conn,
            "SELECT stream_id = $3::bytea AND partition_id = $4 AND codec_version = $8 "
            "AND payload = $9::bytea AND payload_digest = $10::bytea "
            "FROM oly_cell.task_result_journal WHERE tenant_id = $1 AND task_id = $2 "
            "AND generation = $5 AND attempt = $6 AND $7::bigint > 0", params);
        if (!same) return reject(same.error());
        if (PQntuples(*same) != 1) return reject(err("cell.storage_corrupt"));
        auto matches = bool_at(same->get(), 0, 0);
        if (!matches) return reject(matches.error());
        if (!*matches) return reject(err("cell.result_conflict"));
    }
    auto evidence = collect_evidence(conn, conn.instance, static_cast<std::uint64_t>(claim.epoch.value));
    if (!evidence) return reject(evidence.error());
    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation == PgCommitObservation::not_committed) {
        return boundary_not_committed(std::move(committed.error));
    }
    if (committed.observation == PgCommitObservation::unknown) {
        return boundary_unknown(std::move(committed.error));
    }
    return boundary_confirmed(std::move(*evidence), replayed);
}

Result<std::optional<TaskInstallSuccessorActivation>> PostgresCellStore::observe_successor(
    const TaskInstallSuccessorRequest& request, TaskBoundaryOutcome* activation,
    TaskResultInstallation* confirmation) {
    using Observation = Result<std::optional<TaskInstallSuccessorActivation>>;
    auto shape = validate_successor_install_request(request);
    if (!shape) return unexpected(shape.error());
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    const auto fail = [&](Error error) -> Observation {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) return fail(begin.error());
    auto state = lock_successor_state(conn, request);
    if (!state) return fail(state.error());
    const bool replayed = state->activation.has_value();
    bool changed = false;
    if (activation && !state->activation) {
        auto fresh = check_successor_fresh_guard(conn, state->proposal);
        if (!fresh) return fail(fresh.error());
        const auto& claim = request.record.claim;
        auto scope = successor_scope(request);
        scope.add_id(claim.stream.stream);
        scope.add_i32(static_cast<std::int32_t>(partition_for(claim.stream).value));
        scope.add_content(request.record.payload_digest);
        scope.add_id(request.predecessor.id);
        scope.add_content(request.predecessor.batch_digest);
        scope.add_id(request.successor.id);
        scope.add_content(request.successor.batch_digest);
        scope.add_i64(claim.epoch.value);
        auto inserted = exec_params(conn,
            "INSERT INTO oly_cell.task_candidate_successor_activations "
            "(tenant_id,task_id,generation,attempt,stream_id,partition_id,original_payload_digest,"
            "predecessor_id,predecessor_batch_digest,candidate_id,batch_digest,activation_epoch) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12) RETURNING 1", scope);
        if (!inserted) return fail(inserted.error());
        if (PQntuples(*inserted) != 1) return fail(err("cell.successor_activation_conflict"));
        state = lock_successor_state(conn, request);
        if (!state) return fail(state.error());
        changed = true;
    }
    if (confirmation) {
        if (!state->activation || !state->proposal.installed || !state->receipt) {
            confirmation->reason = err(state->activation ? "cell.successor_installation_unproven"
                                                        : "cell.successor_activation_required");
        } else {
            if (!state->activation->confirmed_at) {
                auto scope = successor_scope(request);
                auto updated = exec_params(conn,
                    "UPDATE oly_cell.task_candidate_successor_activations SET confirmed_at_ms=oly_cell.wall_ms() "
                    "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 "
                    "AND installed_at_ms IS NOT NULL AND confirmed_at_ms IS NULL RETURNING confirmed_at_ms", scope);
                if (!updated) return fail(updated.error());
                if (PQntuples(*updated) != 1) return fail(err("cell.successor_installation_unproven"));
                auto at = i64_at(updated->get(), 0, 0);
                if (!at) return fail(at.error());
                state->activation->confirmed_at = UnixMillis{*at};
                changed = true;
            }
            confirmation->receipt = state->receipt;
        }
    }
    auto evidence = collect_evidence(conn, conn.instance,
        static_cast<std::uint64_t>(request.record.claim.epoch.value));
    if (!evidence) return fail(evidence.error());
    if (activation || changed) {
        auto committed = try_commit(conn);
        if (committed.drop_connection) lease->drop_connection();
        if (committed.observation != PgCommitObservation::confirmed) {
            if (activation) {
                *activation = committed.observation == PgCommitObservation::unknown
                    ? boundary_unknown(std::move(committed.error))
                    : boundary_not_committed(std::move(committed.error));
                return std::optional<TaskInstallSuccessorActivation>{};
            }
            // Confirmation uncertainty preserves this exact binding and remains unresolved.
            if (confirmation) {
                confirmation->receipt.reset();
                confirmation->reason = committed.observation == PgCommitObservation::unknown
                    ? err("cell.commit_unknown", committed.error.code) : std::move(committed.error);
                return std::optional<TaskInstallSuccessorActivation>{};
            }
        }
    } else {
        auto finished = finish_read_transaction(conn);
        if (!finished) return fail(finished.error());
    }
    if (activation) *activation = boundary_confirmed(*evidence, replayed);
    if (confirmation && confirmation->receipt) {
        confirmation->observation = TaskResultInstallationObservation::confirmed;
        confirmation->evidence = std::move(*evidence);
    }
    if (!state->activation) return std::optional<TaskInstallSuccessorActivation>{};
    return std::optional<TaskInstallSuccessorActivation>{std::move(*state).take_activation()};
}

Result<std::optional<TaskInstallSuccessorDiscovery>> PostgresCellStore::discover_successor_activation(
    const TaskResultInstallationRequest& request) {
    const auto& record = request.record;
    const auto& claim = record.claim;
    auto shape = validate_claim_ref_shape(claim);
    if (!shape) return unexpected(shape.error());
    if (record.codec_version == 0 || record.payload.empty() ||
        record.payload.size() > max_task_result_payload_bytes) {
        return unexpected(err("cell.invalid_result_record"));
    }
    if (sha256(record.payload) != record.payload_digest) {
        return unexpected(err("cell.result_digest_mismatch"));
    }
    auto identity_shape = validate_identity_shape(request.identity);
    if (!identity_shape) return unexpected(identity_shape.error());
    if (request.identity.key.resource != claim.stream) {
        return unexpected(err("cell.task_scope_mismatch"));
    }
    if (request.digest.version != request_digest_version || request.digest.hash.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid request digest"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    using Observation = Result<std::optional<TaskInstallSuccessorDiscovery>>;
    const auto fail = [&](Error error) -> Observation {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) return fail(begin.error());
    auto isolation = simple_query(conn, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ");
    if (!isolation) return fail(isolation.error());
    const auto finish = [&](std::optional<TaskInstallSuccessorDiscovery> found) -> Observation {
        auto committed = finish_read_transaction(conn);
        if (!committed) return fail(committed.error());
        return found;
    };
    auto capable = require_successor_installation(conn);
    if (!capable) return fail(capable.error());
    const auto partition = partition_for(claim.stream);
    auto fenced = fence_result_journal(conn, partition, claim.epoch);
    if (!fenced) return fail(fenced.error());
    auto authorized = check_dispatch_authorization(conn, claim.stream, claim.task);
    if (!authorized) return fail(authorized.error());
    auto task = read_dispatch_task_row(conn, claim.stream, claim.task);
    if (!task) return fail(task.error());
    if (task->stream != claim.stream.stream || task->partition != partition.value) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (task->generation != claim.generation.value) return fail(err("cell.stale_generation"));
    if (task->attempt != claim.attempt.value) return fail(err("cell.stale_attempt"));

    const auto& key = request.identity.key;
    Params origin;
    origin.add_id(claim.stream.tenant);
    origin.add_id(claim.task);
    origin.add_id(key.principal);
    origin.add(key.action);
    origin.add_id(key.command);
    auto origin_match = exec_params(conn,
        "SELECT 1 FROM oly_cell.tasks WHERE tenant_id=$1 AND task_id=$2 "
        "AND origin_principal_id=$3 AND origin_action=$4 AND origin_command_id=$5", origin);
    if (!origin_match) return fail(origin_match.error());
    if (PQntuples(*origin_match) != 1) return fail(err("cell.identity_conflict"));
    Params receipt_params;
    receipt_params.add_id(key.resource.tenant);
    receipt_params.add_id(key.principal);
    receipt_params.add_id(key.resource.stream);
    receipt_params.add(key.action);
    receipt_params.add_id(key.command);
    const auto receipt_sql = receipt_select_sql(false);
    auto receipt = exec_params(conn, receipt_sql.c_str(), receipt_params);
    if (!receipt) return fail(receipt.error());
    if (PQntuples(*receipt) != 1) return fail(err("cell.receipt_missing"));
    auto parsed = receipt_from_row(receipt->get(), 0);
    if (!parsed) return fail(parsed.error());
    auto retry = validate_retry(parsed->receipt, request.identity, request.digest);
    if (!retry) return fail(retry.error());
    if (parsed->partition_id != static_cast<std::int32_t>(partition.value)) {
        return fail(err("cell.task_scope_mismatch"));
    }

    Params scope;
    scope.add_id(claim.stream.tenant);
    scope.add_id(claim.task);
    scope.add_i64(claim.generation.value);
    scope.add_i64(claim.attempt.value);
    auto journal = exec_params(conn,
        "SELECT stream_id,partition_id,codec_version,payload,payload_digest,"
        "installed_at_ms IS NOT NULL FROM oly_cell.task_result_journal "
        "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 FOR UPDATE", scope);
    if (!journal) return fail(journal.error());
    if (PQntuples(*journal) == 0) return fail(err("cell.result_journal_missing"));
    if (PQntuples(*journal) != 1) return fail(err("cell.storage_corrupt", "duplicate result journal"));
    auto stream = id_at<StreamId>(journal->get(), 0, 0);
    auto stored_partition = i64_at(journal->get(), 0, 1);
    auto codec = i64_at(journal->get(), 0, 2);
    auto payload = bytea_at(journal->get(), 0, 3);
    auto digest = content_at(journal->get(), 0, 4);
    auto journal_installed = bool_at(journal->get(), 0, 5);
    if (!stream) return fail(stream.error());
    if (!stored_partition) return fail(stored_partition.error());
    if (!codec) return fail(codec.error());
    if (!payload) return fail(payload.error());
    if (!digest) return fail(digest.error());
    if (!journal_installed) return fail(journal_installed.error());
    if (*stream != claim.stream.stream || *stored_partition != partition.value) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (*codec <= 0 || *codec > std::numeric_limits<std::uint32_t>::max() || payload->empty() ||
        payload->size() > max_task_result_payload_bytes || sha256(*payload) != *digest) {
        return fail(err("cell.storage_corrupt", "invalid retained result"));
    }
    if (*codec != record.codec_version || *payload != record.payload || *digest != record.payload_digest) {
        return fail(err("cell.result_conflict"));
    }

    const auto absent = [&]() -> Observation {
        if (*journal_installed) return fail(err("cell.result_installation_unproven"));
        if (task->state != "claimed" && task->state != "dispatching" &&
            task->state != "unknown" && task->state != "result") {
            return fail(err("cell.task_not_installable", task->state));
        }
        if (is_terminal(parsed->receipt.state) || parsed->receipt.terminal_at ||
            parsed->receipt.reconciliation_pending) {
            return fail(err("cell.result_installation_unproven"));
        }
        return finish(std::nullopt);
    };

    auto root = exec_params(conn,
        "SELECT stream_id,partition_id,original_payload_digest,candidate_id,batch_digest,"
        "batch_bytes,created_epoch,installed_at_ms IS NOT NULL,confirmed_at_ms IS NOT NULL,"
        "prevented_at_ms IS NOT NULL FROM oly_cell.task_install_candidates "
        "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 FOR UPDATE", scope);
    if (!root) return fail(root.error());
    if (PQntuples(*root) == 0) return absent();
    if (PQntuples(*root) != 1) return fail(err("cell.storage_corrupt", "duplicate install candidate"));
    auto root_stream = id_at<StreamId>(root->get(), 0, 0);
    auto root_partition = i64_at(root->get(), 0, 1);
    auto original_digest = content_at(root->get(), 0, 2);
    auto candidate_id = id_at<CommandId>(root->get(), 0, 3);
    auto batch_digest = content_at(root->get(), 0, 4);
    auto bytes = bytea_at(root->get(), 0, 5);
    auto created_epoch = i64_at(root->get(), 0, 6);
    auto root_installed = bool_at(root->get(), 0, 7);
    auto root_confirmed = bool_at(root->get(), 0, 8);
    auto prevented = bool_at(root->get(), 0, 9);
    if (!root_stream) return fail(root_stream.error());
    if (!root_partition) return fail(root_partition.error());
    if (!original_digest) return fail(original_digest.error());
    if (!candidate_id) return fail(candidate_id.error());
    if (!batch_digest) return fail(batch_digest.error());
    if (!bytes) return fail(bytes.error());
    if (!created_epoch) return fail(created_epoch.error());
    if (!root_installed) return fail(root_installed.error());
    if (!root_confirmed) return fail(root_confirmed.error());
    if (!prevented) return fail(prevented.error());
    if (*root_stream != claim.stream.stream || *root_partition != partition.value ||
        *original_digest != record.payload_digest || *created_epoch <= 0 || bytes->empty() ||
        bytes->size() > max_commit_batch_payload_bytes || sha256(*bytes) != *batch_digest) {
        return fail(err("cell.storage_corrupt", "invalid install candidate"));
    }
    auto root_batch = decode_commit_batch(*bytes);
    if (!root_batch) return fail(root_batch.error());
    auto root_canonical = encode_commit_batch(*root_batch);
    if (!root_canonical) return fail(root_canonical.error());
    auto derived_root_ref = install_candidate_ref(
        TaskResultKey{claim.stream, claim.task, claim.generation, claim.attempt}, *root_batch);
    if (!derived_root_ref || derived_root_ref->id != *candidate_id ||
        derived_root_ref->batch_digest != *batch_digest || *root_canonical != *bytes) {
        return fail(err("cell.storage_corrupt", "candidate reference mismatch"));
    }
    if (!same_identity(root_batch->identity, request.identity) ||
        root_batch->digest.version != request.digest.version ||
        root_batch->digest.hash != request.digest.hash) {
        return fail(err("cell.identity_conflict"));
    }
    auto root_identity = validate_identity_shape(root_batch->identity);
    if (!root_identity) return fail(root_identity.error());
    auto root_permissions = check_required_permissions(root_batch->guard.required_permissions);
    if (!root_permissions) return fail(root_permissions.error());
    if (root_batch->guard.partition != partition || root_batch->guard.epoch.value <= 0) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (*root_installed || *root_confirmed) return fail(err("cell.result_installation_unproven"));
    if (!*prevented) return absent();

    auto proposal = exec_params(conn,
        "SELECT stream_id,partition_id,original_payload_digest,predecessor_id,predecessor_batch_digest,"
        "candidate_id,batch_digest,batch_bytes,created_epoch FROM oly_cell.task_candidate_successor_proposals "
        "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 FOR UPDATE", scope);
    if (!proposal) return fail(proposal.error());
    if (PQntuples(*proposal) == 0) return absent();
    if (PQntuples(*proposal) != 1) return fail(err("cell.storage_corrupt", "duplicate successor proposal"));
    auto proposal_stream = id_at<StreamId>(proposal->get(), 0, 0);
    auto proposal_partition = i64_at(proposal->get(), 0, 1);
    auto proposal_original = content_at(proposal->get(), 0, 2);
    auto predecessor_id = id_at<CommandId>(proposal->get(), 0, 3);
    auto predecessor_digest = content_at(proposal->get(), 0, 4);
    auto successor_id = id_at<CommandId>(proposal->get(), 0, 5);
    auto successor_digest = content_at(proposal->get(), 0, 6);
    auto proposal_bytes = bytea_at(proposal->get(), 0, 7);
    auto proposal_created = i64_at(proposal->get(), 0, 8);
    if (!proposal_stream) return fail(proposal_stream.error());
    if (!proposal_partition) return fail(proposal_partition.error());
    if (!proposal_original) return fail(proposal_original.error());
    if (!predecessor_id) return fail(predecessor_id.error());
    if (!predecessor_digest) return fail(predecessor_digest.error());
    if (!successor_id) return fail(successor_id.error());
    if (!successor_digest) return fail(successor_digest.error());
    if (!proposal_bytes) return fail(proposal_bytes.error());
    if (!proposal_created) return fail(proposal_created.error());
    if (*proposal_stream != claim.stream.stream || *proposal_partition != partition.value ||
        *proposal_original != record.payload_digest || *predecessor_id != *candidate_id ||
        *predecessor_digest != *batch_digest || *proposal_created <= 0 || proposal_bytes->empty() ||
        proposal_bytes->size() > max_commit_batch_payload_bytes ||
        sha256(*proposal_bytes) != *successor_digest) {
        return fail(err("cell.storage_corrupt", "invalid successor proposal"));
    }
    const InstallCandidateRef root_ref{*candidate_id, *batch_digest};
    const InstallCandidateRef successor_ref{*successor_id, *successor_digest};
    const TaskInstallSuccessorRequest successor_request{record, root_ref, successor_ref};
    auto state = lock_successor_state(conn, successor_request);
    if (!state) return fail(state.error());
    auto batch = encode_commit_batch(state->proposal.batch);
    if (!batch) return fail(batch.error());
    if (*batch != *proposal_bytes) return fail(err("cell.storage_corrupt", "successor bytes mismatch"));
    if (!same_identity(state->proposal.batch.identity, request.identity) ||
        state->proposal.batch.digest.version != request.digest.version ||
        state->proposal.batch.digest.hash != request.digest.hash) {
        return fail(err("cell.identity_conflict"));
    }
    if (!state->activation) return finish(std::nullopt);
    return finish(std::optional<TaskInstallSuccessorDiscovery>{TaskInstallSuccessorDiscovery{
        root_ref, std::move(*state).take_activation()}});
}

Result<TaskInstallSuccessorPage> PostgresCellStore::scan_successor_activations(
    PartitionId partition, OwnerEpoch current_epoch, std::uint32_t limit,
    const std::optional<TaskResultKey>& after) {
    if (partition.value >= virtual_partition_count) return unexpected(err("cell.invalid_partition"));
    if (current_epoch.value <= 0) return unexpected(err("cell.invalid_owner_epoch"));
    if (limit == 0 || limit > 64) return unexpected(err("cell.invalid_result_limit"));
    if (after && (after->stream.tenant.is_nil() || after->stream.stream.is_nil() ||
                  after->task.is_nil() || after->generation.value <= 0 || after->attempt.value <= 0 ||
                  partition_for(after->stream) != partition)) {
        return unexpected(err("cell.invalid_result_cursor"));
    }
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    const auto fail = [&](Error error) -> Result<TaskInstallSuccessorPage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) return fail(begin.error());
    auto isolation = simple_query(conn, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ");
    if (!isolation) return fail(isolation.error());
    auto capable = require_successor_installation(conn);
    if (!capable) return fail(capable.error());
    auto fenced = fence_result_journal(conn, partition, current_epoch);
    if (!fenced) return fail(fenced.error());
    Params params;
    params.add_i32(static_cast<std::int32_t>(partition.value));
    params.add_id(after ? after->stream.tenant : TenantId{});
    params.add_id(after ? after->stream.stream : StreamId{});
    params.add_id(after ? after->task : TaskId{});
    params.add_i64(after ? after->generation.value : 0);
    params.add_i64(after ? after->attempt.value : 0);
    params.add_i64(limit);
    auto rows = exec_params(conn,
        "WITH candidates AS MATERIALIZED (SELECT a.tenant_id,a.stream_id,a.task_id,a.generation,a.attempt,"
        "j.codec_version,octet_length(j.payload) AS payload_bytes,j.payload_digest,"
        "p.predecessor_id,p.predecessor_batch_digest,p.candidate_id,p.batch_digest,"
        "octet_length(p.batch_bytes) AS batch_bytes "
        "FROM oly_cell.task_candidate_successor_activations a "
        "LEFT JOIN oly_cell.task_result_journal j ON (j.tenant_id,j.task_id,j.generation,j.attempt)="
        "(a.tenant_id,a.task_id,a.generation,a.attempt) "
        "AND j.stream_id=a.stream_id "
        "LEFT JOIN oly_cell.task_candidate_successor_proposals p ON (p.tenant_id,p.task_id,p.generation,p.attempt)="
        "(a.tenant_id,a.task_id,a.generation,a.attempt) "
        "AND p.stream_id=a.stream_id "
        "WHERE a.partition_id=$1 AND a.confirmed_at_ms IS NULL "
        "AND (a.tenant_id,a.stream_id,a.task_id,a.generation,a.attempt) > "
        "($2::bytea,$3::bytea,$4::bytea,$5::bigint,$6::bigint) "
        "ORDER BY a.tenant_id,a.stream_id,a.task_id,a.generation,a.attempt LIMIT $7), "
        "bounded AS (SELECT *, sum(coalesce(payload_bytes,0)+coalesce(batch_bytes,0)) "
        "OVER (ORDER BY tenant_id,stream_id,task_id,generation,attempt) "
        "AS total, row_number() OVER (ORDER BY tenant_id,stream_id,task_id,generation,attempt) AS rn "
        "FROM candidates) "
        "SELECT tenant_id,stream_id,task_id,generation,attempt,codec_version,payload_bytes,"
        "payload_digest,predecessor_id,predecessor_batch_digest,candidate_id,batch_digest,batch_bytes "
        "FROM bounded WHERE total <= 16777216 OR rn = 1 "
        "ORDER BY tenant_id,stream_id,task_id,generation,attempt", params);
    if (!rows) return fail(rows.error());
    TaskInstallSuccessorPage page;
    page.activations.reserve(static_cast<std::size_t>(PQntuples(*rows)));
    std::size_t total_bytes = 0;
    for (int row = 0; row < PQntuples(*rows); ++row) {
        for (int column = 0; column < 13; ++column) {
            if (PQgetisnull(rows->get(), row, column))
                return fail(err("cell.storage_corrupt", "activation dependency missing"));
        }
        auto tenant = id_at<TenantId>(rows->get(), row, 0);
        auto stream = id_at<StreamId>(rows->get(), row, 1);
        auto task = id_at<TaskId>(rows->get(), row, 2);
        auto generation = i64_at(rows->get(), row, 3);
        auto attempt = i64_at(rows->get(), row, 4);
        auto codec = i64_at(rows->get(), row, 5);
        auto payload_bytes = i64_at(rows->get(), row, 6);
        auto batch_bytes = i64_at(rows->get(), row, 12);
        auto digest = content_at(rows->get(), row, 7);
        auto predecessor_id = id_at<CommandId>(rows->get(), row, 8);
        auto predecessor_digest = content_at(rows->get(), row, 9);
        auto successor_id = id_at<CommandId>(rows->get(), row, 10);
        auto successor_digest = content_at(rows->get(), row, 11);
        if (!tenant) return fail(tenant.error());
        if (!stream) return fail(stream.error());
        if (!task) return fail(task.error());
        if (!generation) return fail(generation.error());
        if (!attempt) return fail(attempt.error());
        if (!codec) return fail(codec.error());
        if (!payload_bytes) return fail(payload_bytes.error());
        if (!batch_bytes) return fail(batch_bytes.error());
        if (!digest) return fail(digest.error());
        if (!predecessor_id) return fail(predecessor_id.error());
        if (!predecessor_digest) return fail(predecessor_digest.error());
        if (!successor_id) return fail(successor_id.error());
        if (!successor_digest) return fail(successor_digest.error());
        StreamKey key{*tenant, *stream};
        if (partition_for(key) != partition || *generation <= 0 || *attempt <= 0 || *codec <= 0 ||
            *codec > std::numeric_limits<std::uint32_t>::max() || *payload_bytes <= 0 ||
            *payload_bytes > static_cast<std::int64_t>(max_task_result_payload_bytes) ||
            *batch_bytes <= 0 || *batch_bytes > static_cast<std::int64_t>(max_commit_batch_payload_bytes) ||
            predecessor_id->is_nil() || predecessor_digest->is_nil() ||
            successor_id->is_nil() || successor_digest->is_nil() ||
            *successor_id == *predecessor_id || *successor_digest == *predecessor_digest) {
            return fail(err("cell.storage_corrupt", "invalid successor activation"));
        }
        const InstallCandidateRef predecessor{*predecessor_id, *predecessor_digest};
        const InstallCandidateRef successor{*successor_id, *successor_digest};
        const SuccessorPageRow scanned{partition, current_epoch,
            static_cast<std::size_t>(*payload_bytes), static_cast<std::size_t>(*batch_bytes)};
        total_bytes += scanned.payload_bytes + scanned.batch_bytes;
        if (total_bytes > max_task_result_payload_bytes && !page.activations.empty())
            return fail(err("cell.storage_corrupt", "successor activation page budget"));
        const TaskInstallSuccessorRequest request{
            {{*task, key, current_epoch, Generation{*generation}, Attempt{*attempt}},
             static_cast<std::uint32_t>(*codec), {}, *digest}, predecessor, successor};
        auto state = lock_successor_state(conn, request, &scanned);
        if (!state) return fail(state.error());
        if (!state->activation || state->activation->confirmed_at)
            return fail(err("cell.storage_corrupt", "invalid unconfirmed activation"));
        page.activations.push_back(TaskInstallSuccessorDiscovery{predecessor,
            std::move(*state).take_activation()});
        page.next = TaskResultKey{key, *task, Generation{*generation}, Attempt{*attempt}};
    }
    auto committed = finish_read_transaction(conn);
    if (!committed) return fail(committed.error());
    return page;
}

Result<TaskResultInstallation> PostgresCellStore::confirm_successor_installation(
    const TaskInstallSuccessorRequest& request) {
    auto shape = validate_successor_install_request(request);
    if (!shape) return unexpected(shape.error());
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    const auto fail = [&](Error error) -> Result<TaskResultInstallation> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) return fail(begin.error());
    auto isolation = simple_query(conn, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ");
    if (!isolation) return fail(isolation.error());
    const auto finish = [&](TaskResultInstallation outcome) -> Result<TaskResultInstallation> {
        auto committed = finish_read_transaction(conn);
        if (!committed) return fail(committed.error());
        return outcome;
    };
    auto state = lock_successor_state(conn, request);
    if (!state) return fail(state.error());
    TaskResultInstallation outcome;
    if (!state->activation) {
        outcome.reason = err("cell.successor_activation_required");
        return finish(std::move(outcome));
    }
    if (!state->proposal.installed || !state->receipt) {
        outcome.reason = err("cell.successor_installation_unproven");
        return finish(std::move(outcome));
    }
    auto evidence = collect_evidence(conn, conn.instance,
        static_cast<std::uint64_t>(request.record.claim.epoch.value));
    if (!evidence) return fail(evidence.error());
    outcome.observation = TaskResultInstallationObservation::confirmed;
    outcome.receipt = std::move(state->receipt);
    outcome.evidence = std::move(*evidence);
    return finish(std::move(outcome));
}

TaskBoundaryOutcome PostgresCellStore::activate_successor(const TaskInstallSuccessorRequest& request) {
    TaskBoundaryOutcome outcome;
    auto observed = observe_successor(request, &outcome, nullptr);
    if (!observed) return boundary_not_committed(observed.error());
    return outcome;
}

Result<std::optional<TaskInstallSuccessorActivation>> PostgresCellStore::lookup_successor_activation(
    const TaskInstallSuccessorRequest& request) {
    return observe_successor(request, nullptr, nullptr);
}

Result<TaskResultInstallation> PostgresCellStore::confirm_successor(
    const TaskInstallSuccessorRequest& request) {
    TaskResultInstallation outcome;
    auto observed = observe_successor(request, nullptr, &outcome);
    if (!observed) return unexpected(observed.error());
    return outcome;
}

WriteOutcome PostgresCellStore::install_successor(const TaskInstallSuccessorRequest& request) {
    auto shape = validate_successor_install_request(request);
    if (!shape) return NotCommitted{shape.error()};
    CommitBatch saved;
    {
        // Immutable proposal preload. Return this lease before the business transaction
        // so pool_size=1 is sufficient. Full authority and binding are rechecked there.
        auto lease = impl_->acquire();
        if (!lease) return NotCommitted{lease.error()};
        auto connected = lease->ensure_connected();
        if (!connected) return NotCommitted{connected.error()};
        PgConn& conn = lease->connection();
        auto begin = begin_transaction(conn, lease->options(), false);
        if (!begin) { abort_transaction(conn); return NotCommitted{begin.error()}; }
        const auto fail = [&](Error error) -> WriteOutcome {
            abort_transaction(conn);
            if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
            return NotCommitted{std::move(error)};
        };
        auto capable = require_successor_installation(conn);
        if (!capable) return fail(capable.error());
        auto scope = successor_scope(request);
        scope.add_id(request.successor.id);
        scope.add_content(request.successor.batch_digest);
        scope.add_id(request.predecessor.id);
        scope.add_content(request.predecessor.batch_digest);
        scope.add_content(request.record.payload_digest);
        auto row = exec_params(conn,
            "SELECT batch_bytes FROM oly_cell.task_candidate_successor_proposals "
            "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 "
            "AND candidate_id=$5 AND batch_digest=$6 AND predecessor_id=$7 "
            "AND predecessor_batch_digest=$8 AND original_payload_digest=$9", scope);
        if (!row) return fail(row.error());
        if (PQntuples(*row) != 1) return fail(err("cell.successor_activation_conflict"));
        auto bytes = bytea_at(row->get(), 0, 0);
        if (!bytes) return fail(bytes.error());
        if (bytes->empty() || bytes->size() > max_commit_batch_payload_bytes ||
            sha256(*bytes) != request.successor.batch_digest) return fail(err("cell.successor_activation_conflict"));
        auto decoded = decode_commit_batch(*bytes);
        if (!decoded) return fail(decoded.error());
        auto canonical = encode_commit_batch(*decoded);
        if (!canonical) return fail(canonical.error());
        auto ref = install_candidate_ref(TaskResultKey{request.record.claim.stream, request.record.claim.task,
            request.record.claim.generation, request.record.claim.attempt}, *decoded);
        if (!ref || *ref != request.successor || *canonical != *bytes) return fail(err("cell.successor_activation_conflict"));
        saved = std::move(*decoded);
        auto finished = finish_read_transaction(conn);
        if (!finished) return fail(finished.error());
    }
    return commit_batch(saved, TaskTermination{request.record.claim.task, request.record.claim.generation},
                        std::nullopt, SuccessorBinding{request});
}

TaskInstallCandidateOutcome PostgresCellStore::retain_successor_proposal(
    const TaskResultRecord& record, const InstallCandidateRef& predecessor, const CommitBatch& batch) {
    TaskInstallCandidateOutcome outcome;
    const auto reject_before_transaction = [&](Error error) {
        outcome.boundary = boundary_not_committed(std::move(error));
        return outcome;
    };
    auto encoded = encode_commit_batch(batch);
    if (!encoded) return reject_before_transaction(encoded.error());
    auto ref = install_candidate_ref(TaskResultKey{record.claim.stream, record.claim.task,
        record.claim.generation, record.claim.attempt}, batch);
    if (!ref) return reject_before_transaction(ref.error());
    outcome.candidate = *ref; // Deterministic even for an unknown COMMIT reply.
    const TaskInstallCandidateRequest request{record, predecessor};
    auto shape = validate_successor_request(request);
    if (!shape) return reject_before_transaction(shape.error());
    auto identity_shape = validate_identity_shape(batch.identity);
    if (!identity_shape) return reject_before_transaction(identity_shape.error());
    auto required = check_required_permissions(batch.guard.required_permissions);
    if (!required) return reject_before_transaction(required.error());
    const auto partition = partition_for(record.claim.stream);
    if (batch.identity.key.resource != record.claim.stream || batch.guard.partition != partition ||
        batch.guard.epoch.value <= 0) return reject_before_transaction(err("cell.task_scope_mismatch"));
    if (ref->id == predecessor.id || ref->batch_digest == predecessor.batch_digest) {
        return reject_before_transaction(err("cell.successor_proposal_conflict"));
    }
    auto lease = impl_->acquire();
    if (!lease) return reject_before_transaction(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return reject_before_transaction(connected.error());
    PgConn& conn = lease->connection();
    const auto reject = [&](Error error) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        outcome.boundary = boundary_not_committed(std::move(error));
        return outcome;
    };
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) return reject(begin.error());
    auto capable = has_successor_proposals(conn);
    if (!capable) return reject(capable.error());
    if (!*capable) return reject(err("cell.schema_upgrade_required", "successor proposals require migration 0009"));
    auto root = lock_successor_root(conn, {request.record, request.candidate});
    if (!root) return reject(root.error());
    if (!same_identity(batch.identity, root->batch.identity) || batch.digest.version != root->batch.digest.version ||
        batch.digest.hash != root->batch.digest.hash) return reject(err("cell.identity_conflict"));
    if (*encoded == root->bytes) return reject(err("cell.successor_proposal_conflict"));
    auto existing = read_successor_proposal(conn, {request.record, request.candidate}, *root);
    if (!existing) return reject(existing.error());
    const bool replayed = existing->has_value();
    if (replayed) {
        auto saved = encode_commit_batch((**existing).batch);
        if (!saved) return reject(saved.error());
        if ((**existing).candidate != *ref || *saved != *encoded) {
            return reject(err("cell.successor_proposal_conflict"));
        }
        // Current owner/ACL above authorize evidence reconciliation. The original guard
        // and first epoch survive head/epoch advancement; retention grants no install right.
    } else {
        // Only the first retention validates a fresh write guard. No head/state write,
        // activation, business install, dispatch or reservation settlement follows it.
        if (batch.guard.epoch != record.claim.epoch) return reject(err("cell.stale_owner"));
        auto admitted = check_admission_permissions(conn, batch.identity.key, batch.guard.required_permissions);
        if (!admitted) return reject(admitted.error());
        Params head_params;
        head_params.add_id(record.claim.stream.tenant);
        head_params.add_id(record.claim.stream.stream);
        auto head = exec_params(conn, kStreamLockSql, head_params); // Already owned stream lock.
        if (!head) return reject(head.error());
        if (PQntuples(*head) != 1) return reject(err("cell.stream_missing"));
        auto head_seq = i64_at(head->get(), 0, 0);
        auto state = i64_at(head->get(), 0, 1);
        auto policy = i64_at(head->get(), 0, 2);
        auto acl_revision = i64_at(head->get(), 0, 3);
        if (!head_seq) return reject(head_seq.error());
        if (!state) return reject(state.error());
        if (!policy) return reject(policy.error());
        if (!acl_revision) return reject(acl_revision.error());
        if (*head_seq != batch.guard.expected.head.value || *state != batch.guard.expected.state.value ||
            *policy != batch.guard.expected.policy.value || *acl_revision != batch.guard.expected.acl.value) {
            return reject(err("cell.version_conflict"));
        }
        if (text_at(head->get(), 0, 4) != "active") return reject(err("cell.lifecycle_denied"));
        auto actual = read_stream_effective_permissions(
            conn, record.claim.stream, batch.identity.key.principal);
        if (!actual) return reject(actual.error());
        auto allowed = check_permissions(*actual, batch.guard.required_permissions);
        if (!allowed) return reject(allowed.error());
        Params insert;
        insert.add_id(record.claim.stream.tenant);
        insert.add_id(record.claim.task);
        insert.add_id(record.claim.stream.stream);
        insert.add_i32(static_cast<std::int32_t>(partition.value));
        insert.add_i64(record.claim.generation.value);
        insert.add_i64(record.claim.attempt.value);
        insert.add_content(record.payload_digest);
        insert.add_id(predecessor.id);
        insert.add_content(predecessor.batch_digest);
        insert.add_id(ref->id);
        insert.add_content(ref->batch_digest);
        insert.add_bytes(*encoded);
        insert.add_i64(record.claim.epoch.value);
        auto inserted = exec_params(conn,
            "INSERT INTO oly_cell.task_candidate_successor_proposals "
            "(tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,"
            "predecessor_id,predecessor_batch_digest,candidate_id,batch_digest,batch_bytes,created_epoch) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13) RETURNING 1", insert);
        if (!inserted) return reject(inserted.error());
        if (PQntuples(*inserted) != 1) return reject(err("cell.successor_proposal_conflict"));
    }
    auto evidence = collect_evidence(conn, conn.instance, static_cast<std::uint64_t>(record.claim.epoch.value));
    if (!evidence) return reject(evidence.error());
    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation == PgCommitObservation::not_committed) {
        outcome.boundary = boundary_not_committed(std::move(committed.error));
    } else if (committed.observation == PgCommitObservation::unknown) {
        outcome.boundary = boundary_unknown(std::move(committed.error));
    } else {
        outcome.boundary = boundary_confirmed(std::move(*evidence), replayed);
    }
    return outcome;
}

Result<std::optional<TaskInstallCandidate>> PostgresCellStore::lookup_successor_proposal(
    const TaskInstallCandidateRequest& predecessor) {
    auto shape = validate_successor_request(predecessor);
    if (!shape) return unexpected(shape.error());
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    const auto fail = [&](Error error) -> Result<std::optional<TaskInstallCandidate>> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) return fail(begin.error());
    auto isolation = simple_query(conn, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ");
    if (!isolation) return fail(isolation.error());
    auto capable = has_successor_proposals(conn);
    if (!capable) return fail(capable.error());
    if (!*capable) return fail(err("cell.schema_upgrade_required", "successor proposals require migration 0009"));
    auto root = lock_successor_root(conn, {predecessor.record, predecessor.candidate});
    if (!root) return fail(root.error());
    auto proposal = read_successor_proposal(conn, {predecessor.record, predecessor.candidate}, *root);
    if (!proposal) return fail(proposal.error());
    // Saved guard and created_epoch are returned intact; this read grants no installation.
    auto committed = finish_read_transaction(conn);
    if (!committed) return fail(committed.error());
    return std::move(*proposal);
}

TaskInstallCandidateOutcome PostgresCellStore::retain_candidate(const TaskResultRecord& record,
                                                               const CommitBatch& batch) {
    TaskInstallCandidateOutcome outcome;
    auto encoded = encode_commit_batch(batch);
    if (!encoded) {
        outcome.boundary = boundary_not_committed(encoded.error());
        return outcome;
    }
    const TaskResultKey result_key{record.claim.stream, record.claim.task,
                                   record.claim.generation, record.claim.attempt};
    auto candidate_ref = install_candidate_ref(result_key, batch);
    if (!candidate_ref) {
        outcome.boundary = boundary_not_committed(candidate_ref.error());
        return outcome;
    }
    outcome.candidate = *candidate_ref;
    auto shape = validate_claim_ref_shape(record.claim);
    if (!shape) {
        outcome.boundary = boundary_not_committed(shape.error());
        return outcome;
    }
    if (record.codec_version == 0 || record.payload.empty() ||
        record.payload.size() > max_task_result_payload_bytes ||
        sha256(record.payload) != record.payload_digest) {
        outcome.boundary = boundary_not_committed(err("cell.invalid_result_record"));
        return outcome;
    }
    if (batch.identity.key.resource != record.claim.stream) {
        outcome.boundary = boundary_not_committed(err("cell.task_scope_mismatch"));
        return outcome;
    }

    auto lease = impl_->acquire();
    if (!lease) {
        outcome.boundary = boundary_not_committed(lease.error());
        return outcome;
    }
    auto connected = lease->ensure_connected();
    if (!connected) {
        outcome.boundary = boundary_not_committed(connected.error());
        return outcome;
    }
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        outcome.boundary = boundary_not_committed(begin.error());
        return outcome;
    }
    const auto reject = [&](Error error) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        outcome.boundary = boundary_not_committed(std::move(error));
        return outcome;
    };
    auto capable = has_install_candidates(conn);
    if (!capable) return reject(capable.error());
    if (!*capable) return reject(err("cell.schema_upgrade_required", "install candidates require migration 0007"));
    auto fenced = fence_result_journal(conn, partition_for(record.claim.stream), record.claim.epoch);
    if (!fenced) return reject(fenced.error());
    auto authorized = check_dispatch_authorization(conn, record.claim.stream, record.claim.task);
    if (!authorized) return reject(authorized.error());
    auto task = read_dispatch_task_row(conn, record.claim.stream, record.claim.task);
    if (!task) return reject(task.error());
    const auto partition = partition_for(record.claim.stream);
    if (task->stream != record.claim.stream.stream || task->partition != partition.value ||
        task->generation != record.claim.generation.value || task->attempt != record.claim.attempt.value ||
        (task->state != "claimed" && task->state != "dispatching" && task->state != "unknown" &&
         task->state != "result" && task->state != "terminal")) {
        return reject(err(task->generation != record.claim.generation.value ? "cell.stale_generation" :
                          task->attempt != record.claim.attempt.value ? "cell.stale_attempt" :
                          "cell.task_not_installable"));
    }
    Params journal_params;
    journal_params.add_id(record.claim.stream.tenant);
    journal_params.add_id(record.claim.task);
    journal_params.add_i64(record.claim.generation.value);
    journal_params.add_i64(record.claim.attempt.value);
    journal_params.add_content(record.payload_digest);
    journal_params.add_bytes(record.payload);
    journal_params.add_i64(record.codec_version);
    journal_params.add_id(record.claim.stream.stream);
    journal_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto journal = exec_params(conn,
        "SELECT 1 FROM oly_cell.task_result_journal WHERE tenant_id=$1 AND task_id=$2 "
        "AND generation=$3 AND attempt=$4 AND payload_digest=$5 AND payload=$6::bytea "
        "AND codec_version=$7 AND stream_id=$8 AND partition_id=$9 FOR UPDATE",
        journal_params);
    if (!journal) return reject(journal.error());
    if (PQntuples(*journal) != 1) return reject(err("cell.result_conflict"));
    Params receipt_params;
    receipt_params.add_id(batch.identity.key.resource.tenant);
    receipt_params.add_id(batch.identity.key.principal);
    receipt_params.add_id(batch.identity.key.resource.stream);
    receipt_params.add(batch.identity.key.action);
    receipt_params.add_id(batch.identity.key.command);
    const auto receipt_sql = receipt_select_sql(false); // Stream lock serializes receipt writers.
    auto receipt = exec_params(conn, receipt_sql.c_str(), receipt_params);
    if (!receipt) return reject(receipt.error());
    if (PQntuples(*receipt) != 1) return reject(err("cell.receipt_missing"));
    auto parsed = receipt_from_row(receipt->get(), 0);
    if (!parsed) return reject(parsed.error());
    auto retry = validate_retry(parsed->receipt, batch.identity, batch.digest);
    if (!retry) return reject(retry.error());
    Params origin;
    origin.add_id(record.claim.stream.tenant);
    origin.add_id(record.claim.task);
    origin.add_id(batch.identity.key.principal);
    origin.add(batch.identity.key.action);
    origin.add_id(batch.identity.key.command);
    auto origin_match = exec_params(conn,
        "SELECT 1 FROM oly_cell.tasks WHERE tenant_id=$1 AND task_id=$2 "
        "AND origin_principal_id=$3 AND origin_action=$4 AND origin_command_id=$5", origin);
    if (!origin_match) return reject(origin_match.error());
    if (PQntuples(*origin_match) != 1) return reject(err("cell.identity_conflict"));

    Params insert;
    insert.add_id(record.claim.stream.tenant);
    insert.add_id(record.claim.task);
    insert.add_id(record.claim.stream.stream);
    insert.add_i32(static_cast<std::int32_t>(partition.value));
    insert.add_i64(record.claim.generation.value);
    insert.add_i64(record.claim.attempt.value);
    insert.add_content(record.payload_digest);
    insert.add_id(candidate_ref->id);
    insert.add_content(candidate_ref->batch_digest);
    insert.add_bytes(*encoded);
    insert.add_i64(record.claim.epoch.value);
    auto inserted = exec_params(conn,
        "INSERT INTO oly_cell.task_install_candidates "
        "(tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,"
        "candidate_id,batch_digest,batch_bytes,created_epoch) SELECT $1::bytea,$2::bytea,$3::bytea,$4::integer,"
        "$5::bigint,$6::bigint,$7::bytea,$8::bytea,$9::bytea,$10::bytea,$11::bigint "
        "WHERE NOT EXISTS (SELECT 1 FROM oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2 "
        "AND generation=$5 AND attempt=$6) "
        "ON CONFLICT (tenant_id,task_id,generation,attempt) DO NOTHING RETURNING 1", insert);
    if (!inserted) return reject(inserted.error());
    bool replayed = PQntuples(*inserted) == 0;
    if (replayed) {
        auto same = exec_params(conn,
            "SELECT stream_id=$3::bytea AND partition_id=$4 AND original_payload_digest=$7::bytea "
            "AND candidate_id=$8::bytea AND batch_digest=$9::bytea AND batch_bytes=$10::bytea "
            "FROM oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2 "
            "AND generation=$5 AND attempt=$6 AND $11::bigint>0 FOR UPDATE", insert);
        if (!same) return reject(same.error());
        if (PQntuples(*same) != 1) return reject(err("cell.storage_corrupt"));
        auto matches = bool_at(same->get(), 0, 0);
        if (!matches) return reject(matches.error());
        if (!*matches) return reject(err("cell.candidate_conflict"));
    }
    auto evidence = collect_evidence(conn, conn.instance,
                                      static_cast<std::uint64_t>(record.claim.epoch.value));
    if (!evidence) return reject(evidence.error());
    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation == PgCommitObservation::not_committed) {
        outcome.boundary = boundary_not_committed(std::move(committed.error));
    } else if (committed.observation == PgCommitObservation::unknown) {
        outcome.boundary = boundary_unknown(std::move(committed.error));
    } else {
        outcome.boundary = boundary_confirmed(std::move(*evidence), replayed);
    }
    return outcome;
}

Result<TaskResultPage> PostgresCellStore::scan_retained_results(
    PartitionId partition, OwnerEpoch current_epoch, std::uint32_t limit,
    const std::optional<TaskResultKey>& after) {
    if (partition.value >= virtual_partition_count) return unexpected(err("cell.invalid_partition"));
    if (current_epoch.value <= 0) return unexpected(err("cell.invalid_owner_epoch"));
    if (limit == 0 || limit > 64) return unexpected(err("cell.invalid_result_limit"));
    if (after && (after->stream.tenant.is_nil() || after->stream.stream.is_nil() ||
                  after->task.is_nil() || after->generation.value <= 0 || after->attempt.value <= 0 ||
                  partition_for(after->stream) != partition)) {
        return unexpected(err("cell.invalid_result_cursor"));
    }
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<TaskResultPage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto capable = has_result_journal(conn);
    if (!capable) return fail(capable.error());
    if (!*capable) return fail(err("cell.schema_upgrade_required", "result journal requires migration 0006"));
    auto fenced = fence_result_journal(conn, partition, current_epoch);
    if (!fenced) return fail(fenced.error());
    Params params;
    params.add_i32(static_cast<std::int32_t>(partition.value));
    params.add_id(after ? after->stream.tenant : TenantId{});
    params.add_id(after ? after->stream.stream : StreamId{});
    params.add_id(after ? after->task : TaskId{});
    params.add_i64(after ? after->generation.value : 0);
    params.add_i64(after ? after->attempt.value : 0);
    params.add_i64(limit);
    // Materialize only keys/lengths first, bounding total TOAST payload bytes as well
    // as row count. Resume at the last returned key, including byte-limited pages.
    auto rows = exec_params(conn,
        "WITH candidates AS MATERIALIZED (SELECT tenant_id, stream_id, task_id, generation, attempt, "
        "octet_length(payload) AS bytes FROM oly_cell.task_result_journal "
        "WHERE partition_id = $1 AND installed_at_ms IS NULL "
        "AND (tenant_id,stream_id,task_id,generation,attempt) > "
        "($2::bytea,$3::bytea,$4::bytea,$5::bigint,$6::bigint) "
        "ORDER BY tenant_id,stream_id,task_id,generation,attempt LIMIT $7), "
        "bounded AS (SELECT *, sum(bytes) OVER (ORDER BY tenant_id,stream_id,task_id,generation,attempt) "
        "AS total FROM candidates) "
        "SELECT j.tenant_id,j.stream_id,j.task_id,j.generation,j.attempt,j.codec_version,j.payload,j.payload_digest "
        "FROM bounded b JOIN oly_cell.task_result_journal j USING (tenant_id,stream_id,task_id,generation,attempt) "
        "WHERE b.total <= 16777216 ORDER BY j.tenant_id,j.stream_id,j.task_id,j.generation,j.attempt", params);
    if (!rows) return fail(rows.error());
    TaskResultPage page;
    std::size_t total_bytes = 0;
    for (int row = 0; row < PQntuples(*rows); ++row) {
        auto tenant = id_at<TenantId>(rows->get(), row, 0);
        auto stream = id_at<StreamId>(rows->get(), row, 1);
        auto task = id_at<TaskId>(rows->get(), row, 2);
        auto generation = i64_at(rows->get(), row, 3);
        auto attempt = i64_at(rows->get(), row, 4);
        auto codec = i64_at(rows->get(), row, 5);
        auto payload = bytea_at(rows->get(), row, 6);
        auto digest = content_at(rows->get(), row, 7);
        if (!tenant) return fail(tenant.error());
        if (!stream) return fail(stream.error());
        if (!task) return fail(task.error());
        if (!generation) return fail(generation.error());
        if (!attempt) return fail(attempt.error());
        if (!codec) return fail(codec.error());
        if (!payload) return fail(payload.error());
        if (!digest) return fail(digest.error());
        StreamKey key{*tenant, *stream};
        total_bytes += payload->size();
        if (partition_for(key) != partition || *generation <= 0 || *attempt <= 0 ||
            *codec <= 0 || *codec > std::numeric_limits<std::uint32_t>::max() || payload->empty() ||
            total_bytes > max_task_result_payload_bytes || page.records.size() >= limit ||
            sha256(*payload) != *digest) {
            return fail(err("cell.storage_corrupt", "invalid retained result"));
        }
        page.records.push_back(TaskResultRecord{
            TaskClaimRef{*task, key, current_epoch, Generation{*generation}, Attempt{*attempt}},
            static_cast<std::uint32_t>(*codec), std::move(*payload), *digest});
        page.next = TaskResultKey{key, *task, Generation{*generation}, Attempt{*attempt}};
    }
    // Nonempty pages always carry a cursor. An extra empty page ends the sweep.
    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation != PgCommitObservation::confirmed) {
        return unexpected(std::move(committed.error));
    }
    return page;
}

Result<TaskInstallCandidatePage> PostgresCellStore::scan_candidates(
    PartitionId partition, OwnerEpoch current_epoch, std::uint32_t limit,
    const std::optional<TaskResultKey>& after) {
    if (partition.value >= virtual_partition_count) return unexpected(err("cell.invalid_partition"));
    if (current_epoch.value <= 0) return unexpected(err("cell.invalid_owner_epoch"));
    if (limit == 0 || limit > 64) return unexpected(err("cell.invalid_result_limit"));
    if (after && (after->stream.tenant.is_nil() || after->stream.stream.is_nil() ||
                  after->task.is_nil() || after->generation.value <= 0 || after->attempt.value <= 0 ||
                  partition_for(after->stream) != partition)) {
        return unexpected(err("cell.invalid_result_cursor"));
    }
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) { abort_transaction(conn); return unexpected(begin.error()); }
    const auto fail = [&](Error error) -> Result<TaskInstallCandidatePage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto capable = has_install_candidates(conn);
    if (!capable) return fail(capable.error());
    if (!*capable) return fail(err("cell.schema_upgrade_required", "install candidates require migration 0007"));
    auto fenced = fence_result_journal(conn, partition, current_epoch);
    if (!fenced) return fail(fenced.error());
    Params params;
    params.add_i32(static_cast<std::int32_t>(partition.value));
    params.add_id(after ? after->stream.tenant : TenantId{});
    params.add_id(after ? after->stream.stream : StreamId{});
    params.add_id(after ? after->task : TaskId{});
    params.add_i64(after ? after->generation.value : 0);
    params.add_i64(after ? after->attempt.value : 0);
    params.add_i64(limit);
    auto prevention_capable = has_candidate_prevention(conn);
    if (!prevention_capable) return fail(prevention_capable.error());
    std::string scan_sql =
        "WITH picked AS MATERIALIZED (SELECT c.tenant_id,c.stream_id,c.task_id,c.generation,c.attempt, "
        "octet_length(j.payload)+octet_length(c.batch_bytes) AS bytes, "
        "row_number() OVER (ORDER BY c.tenant_id,c.stream_id,c.task_id,c.generation,c.attempt) AS rn, "
        "sum(octet_length(j.payload)+octet_length(c.batch_bytes)) OVER "
        "(ORDER BY c.tenant_id,c.stream_id,c.task_id,c.generation,c.attempt) AS total "
        "FROM oly_cell.task_install_candidates c JOIN oly_cell.task_result_journal j "
        "ON j.tenant_id=c.tenant_id AND j.task_id=c.task_id AND j.generation=c.generation AND j.attempt=c.attempt "
        "WHERE c.partition_id=$1 AND c.confirmed_at_ms IS NULL AND (c.tenant_id,c.stream_id,c.task_id,c.generation,c.attempt)>"
        "($2::bytea,$3::bytea,$4::bytea,$5::bigint,$6::bigint) ORDER BY c.tenant_id,c.stream_id,c.task_id,c.generation,c.attempt LIMIT $7), "
        "bounded AS (SELECT * FROM picked WHERE total <= 16777216 OR rn=1) "
        "SELECT c.tenant_id,c.stream_id,c.task_id,c.partition_id,c.generation,c.attempt,j.codec_version,j.payload,j.payload_digest,"
        "c.candidate_id,c.batch_digest,c.batch_bytes,c.created_epoch,c.installed_at_ms IS NOT NULL "
        "FROM bounded b JOIN oly_cell.task_install_candidates c USING(tenant_id,stream_id,task_id,generation,attempt) "
        "JOIN oly_cell.task_result_journal j USING(tenant_id,task_id,generation,attempt) "
        "ORDER BY c.tenant_id,c.stream_id,c.task_id,c.generation,c.attempt";
    if (*prevention_capable) {
        const auto predicate = scan_sql.find("WHERE c.partition_id=$1");
        scan_sql.insert(predicate + std::string_view("WHERE ").size(), "c.prevented_at_ms IS NULL AND ");
    }
    auto rows = exec_params(conn, scan_sql.c_str(), params);
    if (!rows) return fail(rows.error());
    TaskInstallCandidatePage page;
    std::size_t total_bytes = 0;
    for (int row = 0; row < PQntuples(*rows); ++row) {
        auto tenant = id_at<TenantId>(rows->get(), row, 0);
        auto stream = id_at<StreamId>(rows->get(), row, 1);
        auto task = id_at<TaskId>(rows->get(), row, 2);
        auto part = i64_at(rows->get(), row, 3);
        auto generation = i64_at(rows->get(), row, 4);
        auto attempt = i64_at(rows->get(), row, 5);
        auto codec = i64_at(rows->get(), row, 6);
        auto original = bytea_at(rows->get(), row, 7);
        auto original_digest = content_at(rows->get(), row, 8);
        auto candidate_id = id_at<CommandId>(rows->get(), row, 9);
        auto batch_digest = content_at(rows->get(), row, 10);
        auto batch_bytes = bytea_at(rows->get(), row, 11);
        auto created = i64_at(rows->get(), row, 12);
        auto installed = bool_at(rows->get(), row, 13);
        if (!tenant) return fail(tenant.error()); if (!stream) return fail(stream.error());
        if (!task) return fail(task.error()); if (!part) return fail(part.error());
        if (!generation) return fail(generation.error()); if (!attempt) return fail(attempt.error());
        if (!codec) return fail(codec.error()); if (!original) return fail(original.error());
        if (!original_digest) return fail(original_digest.error()); if (!candidate_id) return fail(candidate_id.error());
        if (!batch_digest) return fail(batch_digest.error()); if (!batch_bytes) return fail(batch_bytes.error());
        if (!created) return fail(created.error()); if (!installed) return fail(installed.error());
        StreamKey key{*tenant, *stream};
        total_bytes += original->size() + batch_bytes->size();
        if (partition_for(key) != partition || *part != partition.value || *generation <= 0 || *attempt <= 0 ||
            *codec <= 0 || *codec > std::numeric_limits<std::uint32_t>::max() || original->empty() ||
            batch_bytes->empty() || batch_bytes->size() > max_commit_batch_payload_bytes ||
            total_bytes > max_task_result_payload_bytes && !page.candidates.empty() ||
            page.candidates.empty() && total_bytes > max_task_result_payload_bytes * 2 ||
            sha256(*original) != *original_digest) {
            return fail(err("cell.storage_corrupt", "invalid install candidate"));
        }
        auto batch = decode_commit_batch(*batch_bytes);
        if (!batch) return fail(batch.error());
        TaskResultKey result_key{key, *task, Generation{*generation}, Attempt{*attempt}};
        auto expected = install_candidate_ref(result_key, *batch);
        if (!expected || expected->id != *candidate_id || expected->batch_digest != *batch_digest ||
            sha256(*batch_bytes) != *batch_digest) return fail(err("cell.storage_corrupt", "candidate reference mismatch"));
        page.candidates.push_back(TaskInstallCandidate{
            TaskResultRecord{TaskClaimRef{*task, key, current_epoch, Generation{*generation}, Attempt{*attempt}},
                             static_cast<std::uint32_t>(*codec), std::move(*original), *original_digest},
            InstallCandidateRef{*candidate_id, *batch_digest}, std::move(*batch), OwnerEpoch{*created}, *installed});
        page.next = result_key;
    }
    // Nonempty byte-limited pages must resume at the last returned full key.
    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation != PgCommitObservation::confirmed) return unexpected(std::move(committed.error));
    return page;
}

Result<std::optional<TaskInstallCandidate>> PostgresCellStore::lookup_candidate(
    const TaskResultInstallationRequest& request) {
    return observe_candidate(request, nullptr);
}

Result<TaskInstallCandidateResolution> PostgresCellStore::resolve_candidate(
    const TaskResultInstallationRequest& request, const InstallCandidateRef& candidate) {
    if (candidate.id.is_nil() || candidate.batch_digest.is_nil())
        return unexpected(err("cell.invalid_install_candidate"));
    TaskInstallCandidateResolution resolution;
    resolution.candidate = candidate;
    auto observed = observe_candidate(request, &resolution);
    if (!observed) return unexpected(observed.error());
    return resolution;
}

// Lookup and strict handoff resolution share one authority snapshot and one lease.
// No caller can observe a provisional resolution if the read COMMIT fails.
Result<std::optional<TaskInstallCandidate>> PostgresCellStore::observe_candidate(
    const TaskResultInstallationRequest& request, TaskInstallCandidateResolution* resolution) {
    const auto& record = request.record;
    const auto& claim = record.claim;
    auto shape = validate_claim_ref_shape(claim);
    if (!shape) return unexpected(shape.error());
    if (record.codec_version == 0 || record.payload.empty() ||
        record.payload.size() > max_task_result_payload_bytes) {
        return unexpected(err("cell.invalid_result_record"));
    }
    if (sha256(record.payload) != record.payload_digest) {
        return unexpected(err("cell.result_digest_mismatch"));
    }
    auto identity_shape = validate_identity_shape(request.identity);
    if (!identity_shape) return unexpected(identity_shape.error());
    if (request.identity.key.resource != claim.stream) {
        return unexpected(err("cell.task_scope_mismatch"));
    }
    if (request.digest.version != request_digest_version || request.digest.hash.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid request digest"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    const auto fail = [&](Error error) -> Result<std::optional<TaskInstallCandidate>> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    // Row locks need a read/write transaction, but this operation performs no DML.
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) return fail(begin.error());
    auto isolation = simple_query(conn, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ");
    if (!isolation) return fail(isolation.error());
    const auto finish = [&](std::optional<TaskInstallCandidate> candidate)
        -> Result<std::optional<TaskInstallCandidate>> {
        auto committed = finish_read_transaction(conn);
        if (!committed) return fail(committed.error());
        return candidate;
    };
    auto capable = has_install_candidates(conn);
    if (!capable) return fail(capable.error());
    if (!*capable) return fail(err("cell.schema_upgrade_required", "install candidates require migration 0007"));
    const auto partition = partition_for(claim.stream);
    auto fenced = fence_result_journal(conn, partition, claim.epoch);
    if (!fenced) return fail(fenced.error());
    auto authorized = check_dispatch_authorization(conn, claim.stream, claim.task);
    if (!authorized) return fail(authorized.error());
    auto task = read_dispatch_task_row(conn, claim.stream, claim.task);
    if (!task) return fail(task.error());
    if (task->stream != claim.stream.stream || task->partition != partition.value) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (task->generation != claim.generation.value) return fail(err("cell.stale_generation"));
    if (task->attempt != claim.attempt.value) return fail(err("cell.stale_attempt"));

    // Bind the full original command, including authentication, even on an absent read.
    // Origin fields are immutable; the stream lock serializes receipt/ACL writers.
    const auto& key = request.identity.key;
    Params origin;
    origin.add_id(claim.stream.tenant);
    origin.add_id(claim.task);
    origin.add_id(key.principal);
    origin.add(key.action);
    origin.add_id(key.command);
    auto origin_match = exec_params(conn,
        "SELECT 1 FROM oly_cell.tasks WHERE tenant_id=$1 AND task_id=$2 "
        "AND origin_principal_id=$3 AND origin_action=$4 AND origin_command_id=$5", origin);
    if (!origin_match) return fail(origin_match.error());
    if (PQntuples(*origin_match) != 1) return fail(err("cell.identity_conflict"));
    Params receipt_params;
    receipt_params.add_id(key.resource.tenant);
    receipt_params.add_id(key.principal);
    receipt_params.add_id(key.resource.stream);
    receipt_params.add(key.action);
    receipt_params.add_id(key.command);
    const auto receipt_sql = receipt_select_sql(false);
    auto receipt = exec_params(conn, receipt_sql.c_str(), receipt_params);
    if (!receipt) return fail(receipt.error());
    if (PQntuples(*receipt) != 1) return fail(err("cell.receipt_missing"));
    auto parsed = receipt_from_row(receipt->get(), 0);
    if (!parsed) return fail(parsed.error());
    auto retry = validate_retry(parsed->receipt, request.identity, request.digest);
    if (!retry) return fail(retry.error());
    if (parsed->partition_id != static_cast<std::int32_t>(partition.value)) {
        return fail(err("cell.task_scope_mismatch"));
    }

    Params scope;
    scope.add_id(claim.stream.tenant);
    scope.add_id(claim.task);
    scope.add_i64(claim.generation.value);
    scope.add_i64(claim.attempt.value);
    auto journal = exec_params(conn,
        "SELECT stream_id,partition_id,codec_version,payload,payload_digest,"
        "installed_at_ms IS NOT NULL FROM oly_cell.task_result_journal "
        "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 FOR UPDATE", scope);
    if (!journal) return fail(journal.error());
    if (PQntuples(*journal) == 0) return fail(err("cell.result_journal_missing"));
    if (PQntuples(*journal) != 1) return fail(err("cell.storage_corrupt", "duplicate result journal"));
    auto stream = id_at<StreamId>(journal->get(), 0, 0);
    auto stored_partition = i64_at(journal->get(), 0, 1);
    auto codec = i64_at(journal->get(), 0, 2);
    auto payload = bytea_at(journal->get(), 0, 3);
    auto digest = content_at(journal->get(), 0, 4);
    auto journal_installed = bool_at(journal->get(), 0, 5);
    if (!stream) return fail(stream.error());
    if (!stored_partition) return fail(stored_partition.error());
    if (!codec) return fail(codec.error());
    if (!payload) return fail(payload.error());
    if (!digest) return fail(digest.error());
    if (!journal_installed) return fail(journal_installed.error());
    if (*stream != claim.stream.stream || *stored_partition != partition.value) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (*codec <= 0 || *codec > std::numeric_limits<std::uint32_t>::max() || payload->empty() ||
        payload->size() > max_task_result_payload_bytes || sha256(*payload) != *digest) {
        return fail(err("cell.storage_corrupt", "invalid retained result"));
    }
    if (*codec != record.codec_version || *payload != record.payload || *digest != record.payload_digest) {
        return fail(err("cell.result_conflict"));
    }
    // No unconfirmed predicate: an immutable winner remains discoverable after confirmation.
    auto row = exec_params(conn,
        "SELECT stream_id,partition_id,original_payload_digest,candidate_id,batch_digest,"
        "batch_bytes,created_epoch,installed_at_ms IS NOT NULL,confirmed_at_ms IS NOT NULL "
        "FROM oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2 "
        "AND generation=$3 AND attempt=$4 FOR UPDATE", scope);
    if (!row) return fail(row.error());
    if (PQntuples(*row) == 0) {
        if (*journal_installed) return fail(err("cell.result_installation_unproven"));
        if (task->state != "claimed" && task->state != "dispatching" &&
            task->state != "unknown" && task->state != "result") {
            return fail(err("cell.task_not_installable", task->state));
        }
        if (is_terminal(parsed->receipt.state) || parsed->receipt.reconciliation_pending) {
            return fail(err("cell.result_installation_unproven"));
        }
        // This snapshot is not a reservation: another retain may win after locks release.
        return finish(std::nullopt);
    }
    if (PQntuples(*row) != 1) return fail(err("cell.storage_corrupt", "duplicate install candidate"));
    auto candidate_stream = id_at<StreamId>(row->get(), 0, 0);
    auto candidate_partition = i64_at(row->get(), 0, 1);
    auto original_digest = content_at(row->get(), 0, 2);
    auto candidate_id = id_at<CommandId>(row->get(), 0, 3);
    auto batch_digest = content_at(row->get(), 0, 4);
    auto bytes = bytea_at(row->get(), 0, 5);
    auto created_epoch = i64_at(row->get(), 0, 6);
    auto installed = bool_at(row->get(), 0, 7);
    if (!candidate_stream) return fail(candidate_stream.error());
    if (!candidate_partition) return fail(candidate_partition.error());
    if (!original_digest) return fail(original_digest.error());
    if (!candidate_id) return fail(candidate_id.error());
    if (!batch_digest) return fail(batch_digest.error());
    if (!bytes) return fail(bytes.error());
    if (!created_epoch) return fail(created_epoch.error());
    if (!installed) return fail(installed.error());
    if (*candidate_stream != claim.stream.stream || *candidate_partition != partition.value ||
        *original_digest != record.payload_digest || *created_epoch <= 0 || bytes->empty() ||
        bytes->size() > max_commit_batch_payload_bytes || sha256(*bytes) != *batch_digest) {
        return fail(err("cell.storage_corrupt", "invalid install candidate"));
    }
    auto batch = decode_commit_batch(*bytes);
    if (!batch) return fail(batch.error());
    auto expected = install_candidate_ref(
        TaskResultKey{claim.stream, claim.task, claim.generation, claim.attempt}, *batch);
    if (!expected) return fail(expected.error());
    if (expected->id != *candidate_id || expected->batch_digest != *batch_digest) {
        return fail(err("cell.storage_corrupt", "candidate reference mismatch"));
    }
    if (!same_identity(batch->identity, request.identity) || batch->digest.version != request.digest.version ||
        batch->digest.hash != request.digest.hash) return fail(err("cell.identity_conflict"));
    if (batch->guard.partition != partition || batch->guard.epoch.value <= 0) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (resolution && resolution->candidate != *expected)
        return fail(err("cell.candidate_conflict"));
    auto prevented = candidate_prevented(conn, claim);
    if (!prevented) return fail(prevented.error());
    if (*prevented) {
        if (!resolution) return fail(err("cell.candidate_never_install"));
        auto confirmed = bool_at(row->get(), 0, 8);
        if (!confirmed) return fail(confirmed.error());
        if (*installed || *confirmed) return fail(err("cell.storage_corrupt"));
        // A successor may have installed the original journal. It cannot install
        // this root. Never attribute the successor's receipt to the saved root.
        resolution->kind = TaskInstallCandidateResolutionKind::root_prevented;
        return finish(std::nullopt);
    }
    if (*installed != *journal_installed ||
        (*installed ? task->state != "terminal" :
            (task->state != "claimed" && task->state != "dispatching" &&
             task->state != "unknown" && task->state != "result"))) {
        return fail(err("cell.result_installation_unproven"));
    }
    if (resolution) {
        if (!*installed) return finish(std::nullopt);
        // Scope, exact references, original payload and authenticated origin were
        // checked above. Require both installed links and the same terminal result.
        const auto& terminal = parsed->receipt;
        if (!is_terminal(terminal.state) || !terminal.terminal_at || !terminal.result_version ||
            terminal.reconciliation_pending || terminal.state != batch->terminal_state ||
            terminal.result_code != batch->result_code || terminal.result != batch->result)
            return fail(err("cell.result_installation_unproven"));
        scope.add_id(key.principal);
        scope.add(key.action);
        scope.add_id(key.command);
        scope.add_content(request.digest.hash);
        scope.add_bytes(batch->result);
        auto proof = exec_params(conn,
            "SELECT 1 FROM oly_cell.task_install_candidates c "
            "JOIN oly_cell.task_result_journal j USING (tenant_id,stream_id,task_id,generation,attempt) "
            "JOIN oly_cell.tasks t USING (tenant_id,stream_id,task_id,generation,attempt) "
            "WHERE c.tenant_id=$1 AND c.task_id=$2 AND c.generation=$3 AND c.attempt=$4 "
            "AND (c.installed_principal_id,c.installed_action,c.installed_command_id,c.installed_request_digest) "
            "= ($5::bytea,$6::text,$7::bytea,$8::bytea) "
            "AND (j.installed_principal_id,j.installed_action,j.installed_command_id,j.installed_request_digest) "
            "= ($5::bytea,$6::text,$7::bytea,$8::bytea) AND t.result=$9::bytea", scope);
        if (!proof) return fail(proof.error());
        if (PQntuples(*proof) != 1) return fail(err("cell.result_installation_unproven"));
        auto evidence = collect_evidence(conn, conn.instance, static_cast<std::uint64_t>(claim.epoch.value));
        if (!evidence) return fail(evidence.error());
        resolution->kind = TaskInstallCandidateResolutionKind::root_installed;
        resolution->installation = TaskResultInstallation{TaskResultInstallationObservation::confirmed,
            std::move(parsed->receipt), std::move(*evidence), {}};
        return finish(std::nullopt);
    }
    // Preserve the canonical original guard. Only the returned record's epoch is current.
    return finish(TaskInstallCandidate{record, InstallCandidateRef{*candidate_id, *batch_digest},
                                      std::move(*batch), OwnerEpoch{*created_epoch}, *installed});
} // The sole pool lease is destroyed before the result reaches the caller.

Result<TaskResultInstallation> PostgresCellStore::confirm_result_installation(
    const TaskResultInstallationRequest& request) {
    const auto& record = request.record;
    const auto& claim = record.claim;
    auto shape = validate_claim_ref_shape(claim);
    if (!shape) return unexpected(shape.error());
    if (record.codec_version == 0 || record.payload.empty() ||
        record.payload.size() > max_task_result_payload_bytes) {
        return unexpected(err("cell.invalid_result_record"));
    }
    if (sha256(record.payload) != record.payload_digest) {
        return unexpected(err("cell.result_digest_mismatch"));
    }
    auto identity_shape = validate_identity_shape(request.identity);
    if (!identity_shape) return unexpected(identity_shape.error());
    if (request.identity.key.resource != claim.stream) {
        return unexpected(err("cell.task_scope_mismatch"));
    }
    if (request.digest.version != request_digest_version || request.digest.hash.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid request digest"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    // PostgreSQL disallows row locks in READ ONLY transactions. Use a consistent
    // snapshot plus partition/head/task/journal locks in a transaction with no DML.
    // A concurrent authority change before its lock fails closed (serialization error);
    // after locking, owner advancement and ACL writers wait until this read completes.
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<TaskResultInstallation> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto isolation = simple_query(conn, "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ");
    if (!isolation) return fail(isolation.error());
    const auto finish = [&](TaskResultInstallation outcome) -> Result<TaskResultInstallation> {
        auto committed = finish_read_transaction(conn);
        if (!committed) return fail(committed.error());
        return outcome;
    };
    const auto unresolved = [&](const char* code) -> Result<TaskResultInstallation> {
        TaskResultInstallation outcome;
        outcome.reason = err(code);
        return finish(std::move(outcome));
    };
    auto capable = has_result_journal(conn);
    if (!capable) return fail(capable.error());
    if (!*capable) return fail(err("cell.schema_upgrade_required", "result journal requires migration 0006"));
    const auto partition = partition_for(claim.stream);
    auto fenced = fence_result_journal(conn, partition, claim.epoch);
    if (!fenced) return fail(fenced.error());
    auto authorized = check_dispatch_authorization(conn, claim.stream, claim.task);
    if (!authorized) return fail(authorized.error());
    auto task = read_dispatch_task_row(conn, claim.stream, claim.task);
    if (!task) return fail(task.error());
    if (task->stream != claim.stream.stream || task->partition != partition.value) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (task->generation != claim.generation.value) return fail(err("cell.stale_generation"));
    if (task->attempt != claim.attempt.value) return fail(err("cell.stale_attempt"));

    const auto& key = request.identity.key;
    Params params;
    params.add_id(claim.stream.tenant);
    params.add_id(claim.task);
    params.add_i64(claim.generation.value);
    params.add_i64(claim.attempt.value);
    params.add_id(key.principal);
    params.add(key.action);
    params.add_id(key.command);
    params.add_content(request.digest.hash);
    auto journal = exec_params(conn,
        "SELECT j.stream_id,j.partition_id,j.codec_version,j.payload,j.payload_digest, "
        "j.installed_at_ms IS NOT NULL, "
        "coalesce(j.installed_principal_id = $5::bytea AND j.installed_action = $6 "
        "AND j.installed_command_id = $7::bytea AND j.installed_request_digest = $8::bytea, false), "
        "t.result FROM oly_cell.task_result_journal j JOIN oly_cell.tasks t "
        "ON t.tenant_id = j.tenant_id AND t.task_id = j.task_id "
        "WHERE j.tenant_id = $1 AND j.task_id = $2 AND j.generation = $3 AND j.attempt = $4 "
        "FOR UPDATE OF j", params);
    if (!journal) return fail(journal.error());
    if (PQntuples(*journal) == 0) return unresolved("cell.result_journal_missing");
    if (PQntuples(*journal) != 1) return fail(err("cell.storage_corrupt", "duplicate result journal"));
    auto stream = id_at<StreamId>(journal->get(), 0, 0);
    auto stored_partition = i64_at(journal->get(), 0, 1);
    auto codec = i64_at(journal->get(), 0, 2);
    auto payload = bytea_at(journal->get(), 0, 3);
    auto digest = content_at(journal->get(), 0, 4);
    auto installed = bool_at(journal->get(), 0, 5);
    auto matches = bool_at(journal->get(), 0, 6);
    if (!stream) return fail(stream.error());
    if (!stored_partition) return fail(stored_partition.error());
    if (!codec) return fail(codec.error());
    if (!payload) return fail(payload.error());
    if (!digest) return fail(digest.error());
    if (!installed) return fail(installed.error());
    if (!matches) return fail(matches.error());
    if (*stream != claim.stream.stream || *stored_partition != partition.value) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (*codec <= 0 || *codec > std::numeric_limits<std::uint32_t>::max() || payload->empty() ||
        payload->size() > max_task_result_payload_bytes || sha256(*payload) != *digest) {
        return fail(err("cell.storage_corrupt", "invalid retained result"));
    }
    // Evidence remains opaque: exact codec + bytes + digest, without cell_svc decoding.
    if (*codec != record.codec_version || *payload != record.payload || *digest != record.payload_digest) {
        return fail(err("cell.result_conflict"));
    }
    // A terminal receipt alone is never evidence that an outstanding row was installed.
    if (!*installed) return unresolved("cell.result_outstanding");
    if (!*matches || task->state != "terminal") {
        return unresolved("cell.result_installation_unproven");
    }

    Params receipt_params;
    receipt_params.add_id(key.resource.tenant);
    receipt_params.add_id(key.principal);
    receipt_params.add_id(key.resource.stream);
    receipt_params.add(key.action);
    receipt_params.add_id(key.command);
    // Stream lock serializes receipt writers; no receipt lock after the journal lock.
    const auto query = receipt_select_sql(false);
    auto receipt = exec_params(conn, query.c_str(), receipt_params);
    if (!receipt) return fail(receipt.error());
    if (PQntuples(*receipt) != 1) return unresolved("cell.result_installation_unproven");
    auto row = receipt_from_row(receipt->get(), 0);
    if (!row) return fail(row.error());
    auto retry = validate_retry(row->receipt, request.identity, request.digest);
    if (!retry) return fail(retry.error());
    if (row->partition_id != static_cast<std::int32_t>(partition.value) ||
        !is_terminal(row->receipt.state) || !row->receipt.terminal_at ||
        !row->receipt.result_version || row->receipt.reconciliation_pending ||
        PQgetisnull(journal->get(), 0, 7)) {
        return unresolved("cell.result_installation_unproven");
    }
    auto task_result = bytea_at(journal->get(), 0, 7);
    if (!task_result) return fail(task_result.error());
    if (*task_result != row->receipt.result) return unresolved("cell.result_installation_unproven");
    auto evidence = collect_evidence(conn, conn.instance, static_cast<std::uint64_t>(claim.epoch.value));
    if (!evidence) return fail(evidence.error());
    TaskResultInstallation outcome;
    outcome.observation = TaskResultInstallationObservation::confirmed;
    outcome.receipt = std::move(row->receipt);
    outcome.evidence = std::move(*evidence);
    return finish(std::move(outcome));
}

WriteOutcome PostgresCellStore::install_candidate(const TaskInstallCandidateRequest& request) {
    const auto& claim = request.record.claim;
    auto shape = validate_claim_ref_shape(claim);
    if (!shape) return NotCommitted{shape.error()};
    if (request.record.codec_version == 0 || request.record.payload.empty() ||
        request.record.payload.size() > max_task_result_payload_bytes ||
        sha256(request.record.payload) != request.record.payload_digest ||
        request.candidate.id.is_nil() || request.candidate.batch_digest.is_nil()) {
        return NotCommitted{err("cell.invalid_result_record")};
    }
    CommitBatch saved_batch;
    {
    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) { abort_transaction(conn); return NotCommitted{begin.error()}; }
    auto capable = has_install_candidates(conn);
    if (!capable || !*capable) {
        abort_transaction(conn);
        return NotCommitted{capable ? err("cell.schema_upgrade_required") : capable.error()};
    }
    Params params;
    params.add_id(claim.stream.tenant);
    params.add_id(claim.task);
    params.add_i64(claim.generation.value);
    params.add_i64(claim.attempt.value);
    params.add_id(request.candidate.id);
    params.add_content(request.candidate.batch_digest);
    params.add_content(request.record.payload_digest);
    auto row = exec_params(conn,
        "SELECT c.batch_bytes FROM oly_cell.task_install_candidates c "
        "JOIN oly_cell.task_result_journal j ON j.tenant_id=c.tenant_id AND j.task_id=c.task_id "
        "AND j.generation=c.generation AND j.attempt=c.attempt "
        "WHERE c.tenant_id=$1 AND c.task_id=$2 AND c.generation=$3 AND c.attempt=$4 "
        "AND c.candidate_id=$5 AND c.batch_digest=$6 AND c.original_payload_digest=$7", params);
    if (!row) { abort_transaction(conn); return NotCommitted{row.error()}; }
    if (PQntuples(*row) != 1) { abort_transaction(conn); return NotCommitted{err("cell.candidate_conflict")}; }
    auto bytes = bytea_at(row->get(), 0, 0);
    if (!bytes) { abort_transaction(conn); return NotCommitted{bytes.error()}; }
    auto batch = decode_commit_batch(*bytes);
    if (!batch) { abort_transaction(conn); return NotCommitted{batch.error()}; }
    auto expected = install_candidate_ref(
        TaskResultKey{claim.stream, claim.task, claim.generation, claim.attempt}, *batch);
    if (!expected || *expected != request.candidate) {
        abort_transaction(conn);
        return NotCommitted{err("cell.candidate_conflict")};
    }
    // Release the read transaction before commit_batch. The candidate row is immutable;
    // commit_batch re-locks authority, task, journal and candidate in one business transaction.
    auto read_committed = finish_read_transaction(conn);
    if (!read_committed) return NotCommitted{read_committed.error()};
    saved_batch = std::move(*batch);
    } // Return the read lease before commit_batch acquires its own slot.
    return commit_batch(saved_batch, TaskTermination{claim.task, claim.generation}, request);
}

TaskBoundaryOutcome PostgresCellStore::prevent_candidate(const TaskInstallCandidateRequest& request) {
    const auto& record = request.record;
    const auto& claim = record.claim;
    auto shape = validate_claim_ref_shape(claim);
    if (!shape) return boundary_not_committed(shape.error());
    if (record.codec_version == 0 || record.payload.empty() ||
        record.payload.size() > max_task_result_payload_bytes ||
        sha256(record.payload) != record.payload_digest || request.candidate.id.is_nil() ||
        request.candidate.batch_digest.is_nil()) {
        return boundary_not_committed(err("cell.invalid_result_record"));
    }
    auto lease = impl_->acquire();
    if (!lease) return boundary_not_committed(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return boundary_not_committed(connected.error());
    PgConn& conn = lease->connection();
    const auto fail = [&](Error error) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return boundary_not_committed(std::move(error));
    };
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) return fail(begin.error());
    auto capable = has_candidate_prevention(conn);
    if (!capable) return fail(capable.error());
    if (!*capable) return fail(err("cell.schema_upgrade_required", "candidate prevention requires migration 0008"));
    const auto partition = partition_for(claim.stream);
    auto fenced = fence_result_journal(conn, partition, claim.epoch);
    if (!fenced) return fail(fenced.error());
    auto authorized = check_dispatch_authorization(conn, claim.stream, claim.task);
    if (!authorized) return fail(authorized.error());
    auto task = read_dispatch_task_row(conn, claim.stream, claim.task);
    if (!task) return fail(task.error());
    if (task->stream != claim.stream.stream || task->partition != partition.value) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (task->generation != claim.generation.value) return fail(err("cell.stale_generation"));
    if (task->attempt != claim.attempt.value) return fail(err("cell.stale_attempt"));
    Params scope;
    scope.add_id(claim.stream.tenant);
    scope.add_id(claim.task);
    scope.add_i64(claim.generation.value);
    scope.add_i64(claim.attempt.value);
    auto journal = exec_params(conn,
        "SELECT stream_id,partition_id,codec_version,payload,payload_digest,installed_at_ms IS NOT NULL "
        "FROM oly_cell.task_result_journal WHERE tenant_id=$1 AND task_id=$2 "
        "AND generation=$3 AND attempt=$4 FOR UPDATE", scope);
    if (!journal) return fail(journal.error());
    if (PQntuples(*journal) != 1) return fail(err("cell.result_journal_missing"));
    auto stream = id_at<StreamId>(journal->get(), 0, 0);
    auto stored_partition = i64_at(journal->get(), 0, 1);
    auto codec = i64_at(journal->get(), 0, 2);
    auto payload = bytea_at(journal->get(), 0, 3);
    auto digest = content_at(journal->get(), 0, 4);
    auto journal_installed = bool_at(journal->get(), 0, 5);
    if (!stream) return fail(stream.error());
    if (!stored_partition) return fail(stored_partition.error());
    if (!codec) return fail(codec.error());
    if (!payload) return fail(payload.error());
    if (!digest) return fail(digest.error());
    if (!journal_installed) return fail(journal_installed.error());
    if (*stream != claim.stream.stream || *stored_partition != partition.value) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (*codec != record.codec_version || *payload != record.payload || *digest != record.payload_digest ||
        sha256(*payload) != *digest) return fail(err("cell.result_conflict"));
    auto row = exec_params(conn,
        "SELECT stream_id,partition_id,original_payload_digest,candidate_id,batch_digest,batch_bytes,"
        "installed_at_ms IS NOT NULL,confirmed_at_ms IS NOT NULL,prevented_at_ms IS NOT NULL "
        "FROM oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2 "
        "AND generation=$3 AND attempt=$4 FOR UPDATE", scope);
    if (!row) return fail(row.error());
    if (PQntuples(*row) != 1) return fail(err("cell.candidate_conflict"));
    auto candidate_stream = id_at<StreamId>(row->get(), 0, 0);
    auto candidate_partition = i64_at(row->get(), 0, 1);
    auto original_digest = content_at(row->get(), 0, 2);
    auto id = id_at<CommandId>(row->get(), 0, 3);
    auto batch_digest = content_at(row->get(), 0, 4);
    auto bytes = bytea_at(row->get(), 0, 5);
    auto installed = bool_at(row->get(), 0, 6);
    auto confirmed = bool_at(row->get(), 0, 7);
    auto prevented = bool_at(row->get(), 0, 8);
    if (!candidate_stream) return fail(candidate_stream.error());
    if (!candidate_partition) return fail(candidate_partition.error());
    if (!original_digest) return fail(original_digest.error());
    if (!id) return fail(id.error());
    if (!batch_digest) return fail(batch_digest.error());
    if (!bytes) return fail(bytes.error());
    if (!installed) return fail(installed.error());
    if (!confirmed) return fail(confirmed.error());
    if (!prevented) return fail(prevented.error());
    if (*candidate_stream != claim.stream.stream || *candidate_partition != partition.value ||
        *original_digest != record.payload_digest || *id != request.candidate.id ||
        *batch_digest != request.candidate.batch_digest || sha256(*bytes) != *batch_digest) {
        return fail(err("cell.candidate_conflict"));
    }
    auto batch = decode_commit_batch(*bytes);
    if (!batch) return fail(batch.error());
    auto canonical = encode_commit_batch(*batch);
    if (!canonical) return fail(canonical.error());
    auto expected = install_candidate_ref(
        TaskResultKey{claim.stream, claim.task, claim.generation, claim.attempt}, *batch);
    if (!expected || *expected != request.candidate || *canonical != *bytes) {
        return fail(err("cell.candidate_conflict"));
    }
    if (batch->identity.key.resource != claim.stream || batch->guard.partition != partition ||
        batch->guard.epoch.value <= 0) return fail(err("cell.task_scope_mismatch"));
    const auto& key = batch->identity.key;
    Params origin;
    origin.add_id(claim.stream.tenant);
    origin.add_id(claim.task);
    origin.add_id(key.principal);
    origin.add(key.action);
    origin.add_id(key.command);
    auto origin_match = exec_params(conn,
        "SELECT 1 FROM oly_cell.tasks WHERE tenant_id=$1 AND task_id=$2 "
        "AND origin_principal_id=$3 AND origin_action=$4 AND origin_command_id=$5", origin);
    if (!origin_match) return fail(origin_match.error());
    if (PQntuples(*origin_match) != 1) return fail(err("cell.identity_conflict"));
    Params receipt_params;
    receipt_params.add_id(key.resource.tenant);
    receipt_params.add_id(key.principal);
    receipt_params.add_id(key.resource.stream);
    receipt_params.add(key.action);
    receipt_params.add_id(key.command);
    const auto receipt_sql = receipt_select_sql(false); // Stream barrier; no reverse receipt lock.
    auto receipt = exec_params(conn, receipt_sql.c_str(), receipt_params);
    if (!receipt) return fail(receipt.error());
    if (PQntuples(*receipt) != 1) return fail(err("cell.receipt_missing"));
    auto parsed = receipt_from_row(receipt->get(), 0);
    if (!parsed) return fail(parsed.error());
    auto retry = validate_retry(parsed->receipt, batch->identity, batch->digest);
    if (!retry) return fail(retry.error());
    if (parsed->partition_id != static_cast<std::int32_t>(partition.value)) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (*installed || *confirmed) return fail(err("cell.candidate_already_installed"));
    if (*journal_installed || is_terminal(parsed->receipt.state) || parsed->receipt.terminal_at ||
        (task->state != "claimed" && task->state != "dispatching" && task->state != "unknown" &&
         task->state != "result")) return fail(err("cell.result_installation_unproven"));
    if (!*prevented) {
        scope.add_i64(claim.epoch.value);
        auto marked = exec_params(conn,
            "UPDATE oly_cell.task_install_candidates SET prevented_at_ms=oly_cell.wall_ms(),prevention_epoch=$5 "
            "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 "
            "AND installed_at_ms IS NULL AND confirmed_at_ms IS NULL AND prevented_at_ms IS NULL RETURNING 1", scope);
        if (!marked) return fail(marked.error());
        if (PQntuples(*marked) != 1) return fail(err("cell.candidate_conflict"));
    }
    auto evidence = collect_evidence(conn, conn.instance, static_cast<std::uint64_t>(claim.epoch.value));
    if (!evidence) return fail(evidence.error());
    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation == PgCommitObservation::not_committed) {
        return boundary_not_committed(std::move(committed.error));
    }
    if (committed.observation == PgCommitObservation::unknown) {
        return boundary_unknown(std::move(committed.error));
    }
    return boundary_confirmed(std::move(*evidence), *prevented);
}

Result<TaskResultInstallation> PostgresCellStore::confirm_candidate(
    const TaskInstallCandidateRequest& request) {
    const auto& claim = request.record.claim;
    auto shape = validate_claim_ref_shape(claim);
    if (!shape) return unexpected(shape.error());
    if (request.record.codec_version == 0 || request.record.payload.empty() ||
        request.record.payload.size() > max_task_result_payload_bytes ||
        sha256(request.record.payload) != request.record.payload_digest ||
        request.candidate.id.is_nil() || request.candidate.batch_digest.is_nil()) {
        return unexpected(err("cell.invalid_result_record"));
    }
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) { abort_transaction(conn); return unexpected(begin.error()); }
    const auto fail = [&](Error error) -> Result<TaskResultInstallation> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto capable = has_install_candidates(conn);
    if (!capable) return fail(capable.error());
    if (!*capable) return fail(err("cell.schema_upgrade_required", "install candidates require migration 0007"));
    auto fenced = fence_result_journal(conn, partition_for(claim.stream), claim.epoch);
    if (!fenced) return fail(fenced.error());
    auto authorized = check_dispatch_authorization(conn, claim.stream, claim.task);
    if (!authorized) return fail(authorized.error());
    auto task = read_dispatch_task_row(conn, claim.stream, claim.task);
    if (!task) return fail(task.error());
    if (task->stream != claim.stream.stream || task->partition != partition_for(claim.stream).value) {
        return fail(err("cell.task_scope_mismatch"));
    }
    if (task->generation != claim.generation.value) return fail(err("cell.stale_generation"));
    if (task->attempt != claim.attempt.value) return fail(err("cell.stale_attempt"));
    // Lock and validate original evidence before the candidate, including confirmed replays.
    Params original;
    original.add_id(claim.stream.tenant);
    original.add_id(claim.task);
    original.add_i64(claim.generation.value);
    original.add_i64(claim.attempt.value);
    original.add_id(claim.stream.stream);
    original.add_i32(static_cast<std::int32_t>(partition_for(claim.stream).value));
    original.add_i64(request.record.codec_version);
    original.add_bytes(request.record.payload);
    original.add_content(request.record.payload_digest);
    auto exact_journal = exec_params(conn,
        "SELECT stream_id=$5::bytea AND partition_id=$6 AND codec_version=$7 "
        "AND payload=$8::bytea AND payload_digest=$9::bytea "
        "FROM oly_cell.task_result_journal WHERE tenant_id=$1 AND task_id=$2 "
        "AND generation=$3 AND attempt=$4 FOR UPDATE", original);
    if (!exact_journal) return fail(exact_journal.error());
    if (PQntuples(*exact_journal) != 1) return fail(err("cell.result_journal_missing"));
    auto exact_original = bool_at(exact_journal->get(), 0, 0);
    if (!exact_original) return fail(exact_original.error());
    if (!*exact_original) return fail(err("cell.result_conflict"));
    Params params;
    params.add_id(claim.stream.tenant);
    params.add_id(claim.task);
    params.add_i64(claim.generation.value);
    params.add_i64(claim.attempt.value);
    params.add_id(request.candidate.id);
    params.add_content(request.candidate.batch_digest);
    params.add_content(request.record.payload_digest);
    auto row = exec_params(conn,
        "SELECT c.batch_bytes,c.installed_at_ms IS NOT NULL,c.confirmed_at_ms IS NOT NULL "
        "FROM oly_cell.task_install_candidates c WHERE c.tenant_id=$1 AND c.task_id=$2 "
        "AND c.generation=$3 AND c.attempt=$4 AND c.candidate_id=$5 AND c.batch_digest=$6 "
        "AND c.original_payload_digest=$7 FOR UPDATE", params);
    if (!row) return fail(row.error());
    if (PQntuples(*row) != 1) return fail(err("cell.candidate_conflict"));
    auto bytes = bytea_at(row->get(), 0, 0);
    auto installed = bool_at(row->get(), 0, 1);
    auto confirmed = bool_at(row->get(), 0, 2);
    if (!bytes) return fail(bytes.error());
    if (!installed) return fail(installed.error());
    if (!confirmed) return fail(confirmed.error());
    auto never_install = candidate_prevented(conn, claim);
    if (!never_install) return fail(never_install.error());
    if (*never_install) return fail(err("cell.candidate_never_install"));
    if (!*installed) return [&] {
        TaskResultInstallation unresolved;
        unresolved.reason = err("cell.result_outstanding");
        auto done = finish_read_transaction(conn);
        if (!done) return fail(done.error());
        return Result<TaskResultInstallation>{std::move(unresolved)};
    }();
    {
        auto batch = decode_commit_batch(*bytes);
        if (!batch) return fail(batch.error());
        auto expected = install_candidate_ref(
            TaskResultKey{claim.stream, claim.task, claim.generation, claim.attempt}, *batch);
        if (!expected || *expected != request.candidate) return fail(err("cell.candidate_conflict"));
        Params proof;
        proof.add_id(claim.stream.tenant);
        proof.add_id(claim.task);
        proof.add_i64(claim.generation.value);
        proof.add_i64(claim.attempt.value);
        auto proof_row = exec_params(conn,
            "SELECT j.installed_principal_id,j.installed_action,j.installed_command_id,"
            "j.installed_request_digest,t.state,t.result FROM oly_cell.task_result_journal j "
            "JOIN oly_cell.tasks t ON t.tenant_id=j.tenant_id AND t.task_id=j.task_id "
            "AND t.generation=j.generation AND t.attempt=j.attempt WHERE j.tenant_id=$1 "
            "AND j.task_id=$2 AND j.generation=$3 AND j.attempt=$4 AND j.installed_at_ms IS NOT NULL "
            "FOR UPDATE OF j", proof);
        if (!proof_row) return fail(proof_row.error());
        if (PQntuples(*proof_row) != 1 || text_at(proof_row->get(), 0, 4) != "terminal") {
            TaskResultInstallation unresolved;
            unresolved.reason = err("cell.result_installation_unproven");
            auto done = finish_read_transaction(conn);
            if (!done) return fail(done.error());
            return Result<TaskResultInstallation>{std::move(unresolved)};
        }
        auto principal = id_at<PrincipalId>(proof_row->get(), 0, 0);
        auto command = id_at<CommandId>(proof_row->get(), 0, 2);
        auto digest = content_at(proof_row->get(), 0, 3);
        auto result = bytea_at(proof_row->get(), 0, 5);
        if (!principal || !command || !digest || !result) return fail(err("cell.storage_corrupt"));
        if (*principal != batch->identity.key.principal || *command != batch->identity.key.command ||
            *digest != batch->digest.hash || *result != batch->result) {
            TaskResultInstallation unresolved;
            unresolved.reason = err("cell.result_installation_unproven");
            auto done = finish_read_transaction(conn);
            if (!done) return fail(done.error());
            return Result<TaskResultInstallation>{std::move(unresolved)};
        }
        Params update = proof;
        update.add_id(*principal);
        update.add(text_at(proof_row->get(), 0, 1));
        update.add_id(*command);
        update.add_content(*digest);
        if (!*confirmed) {
        auto marked = exec_params(conn,
            "UPDATE oly_cell.task_install_candidates SET confirmed_at_ms=oly_cell.wall_ms() "
            "WHERE tenant_id=$1 AND task_id=$2 AND generation=$3 AND attempt=$4 "
            "AND candidate_id=$5 AND batch_digest=$6 AND original_payload_digest=$7 "
            "AND installed_at_ms IS NOT NULL AND confirmed_at_ms IS NULL RETURNING 1", params);
        if (!marked) return fail(marked.error());
        if (PQntuples(*marked) != 1) return fail(err("cell.result_installation_unproven"));
        }
    }
    auto evidence = collect_evidence(conn, conn.instance, static_cast<std::uint64_t>(claim.epoch.value));
    if (!evidence) return fail(evidence.error());
    auto receipt_query = std::string("SELECT ") + kReceiptColumns +
        " FROM oly_cell.receipts r WHERE EXISTS (SELECT 1 FROM oly_cell.task_install_candidates c "
        "WHERE c.tenant_id=r.tenant_id AND c.installed_principal_id=r.principal_id "
        "AND c.stream_id=r.stream_id AND c.installed_action=r.action AND c.installed_command_id=r.command_id "
        "AND c.tenant_id=$1 AND c.task_id=$2 AND c.generation=$3 AND c.attempt=$4 "
        "AND c.candidate_id=$5 AND c.batch_digest=$6 AND c.original_payload_digest=$7)";
    auto receipt = exec_params(conn, receipt_query.c_str(), params);
    if (!receipt || PQntuples(*receipt) != 1) return fail(err("cell.result_installation_unproven"));
    auto parsed = receipt_from_row(receipt->get(), 0);
    if (!parsed) return fail(parsed.error());
    auto saved_batch = decode_commit_batch(*bytes);
    if (!saved_batch) return fail(saved_batch.error());
    auto authentic = validate_retry(parsed->receipt, saved_batch->identity, saved_batch->digest);
    if (!authentic) return fail(authentic.error());
    if (!is_terminal(parsed->receipt.state) || !parsed->receipt.terminal_at ||
        !parsed->receipt.result_version || parsed->receipt.reconciliation_pending ||
        parsed->partition_id != static_cast<std::int32_t>(partition_for(claim.stream).value) ||
        parsed->receipt.result != saved_batch->result || parsed->receipt.state != saved_batch->terminal_state ||
        parsed->receipt.result_code != saved_batch->result_code) return fail(err("cell.result_installation_unproven"));
    TaskResultInstallation outcome;
    outcome.observation = TaskResultInstallationObservation::confirmed;
    outcome.receipt = std::move(parsed->receipt);
    outcome.evidence = std::move(*evidence);
    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation != PgCommitObservation::confirmed) return unexpected(std::move(committed.error));
    return outcome;
}

Result<void> PostgresCellStore::recover_claim(const TaskClaimRef& claim, UnixMillis now) {
    const auto task = claim.task;
    const auto& stream = claim.stream;
    const auto expected = claim.generation;
    if (task.is_nil() || stream.tenant.is_nil() || stream.stream.is_nil() ||
        expected.value <= 0 || claim.attempt.value <= 0 || now.value < 0) {
        return unexpected(err("cell.invalid_task", "invalid recover_claim scope"));
    }

    if (claim.epoch.value <= 0) return unexpected(err("cell.invalid_owner_epoch"));

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<void> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };

    const PartitionId partition = partition_for(stream);
    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return fail(owner.error());
    if (PQntuples(*owner) != 1) return fail(err("cell.partition_missing"));
    auto owner_epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!owner_epoch) return fail(owner_epoch.error());
    if (!phase) return fail(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *owner_epoch != claim.epoch.value) {
        return fail(err("cell.stale_owner"));
    }

    Params task_params;
    task_params.add_id(stream.tenant);
    task_params.add_id(task);
    auto row = exec_params(conn, kTaskLockSql, task_params);
    if (!row) return fail(row.error());
    if (PQntuples(*row) != 1) return fail(err("cell.task_missing", task.str()));
    auto stream_id = id_at<StreamId>(row->get(), 0, 0);
    auto row_partition = i64_at(row->get(), 0, 1);
    const std::string state = text_at(row->get(), 0, 2);
    auto stored_generation = i64_at(row->get(), 0, 3);
    auto stored_attempt = i64_at(row->get(), 0, 4);
    auto claim_until = optional_i64_at(row->get(), 0, 5);
    if (!stream_id) return fail(stream_id.error());
    if (!row_partition) return fail(row_partition.error());
    if (!stored_generation) return fail(stored_generation.error());
    if (!stored_attempt) return fail(stored_attempt.error());
    if (!claim_until) return fail(claim_until.error());
    if (*stream_id != stream.stream) {
        return fail(err("cell.task_scope_mismatch", task.str()));
    }
    if (*row_partition != static_cast<std::int64_t>(partition.value)) {
        return fail(err("cell.storage_corrupt", "task partition does not match stream"));
    }
    if (*stored_generation <= 0 || *stored_attempt < 0) {
        return fail(err("cell.storage_corrupt", "invalid task generation/attempt"));
    }
    if (state != "claimed" && state != "dispatching") {
        return fail(err("cell.claim_not_reclaimable", state));
    }
    if (*stored_generation != expected.value) {
        return fail(err("cell.stale_generation", task.str()));
    }
    if (*stored_attempt != claim.attempt.value) {
        return fail(err("cell.stale_attempt", task.str()));
    }
    if (!*claim_until) {
        return fail(err("cell.storage_corrupt", "live task has no claim expiry"));
    }
    // The legacy caller clock is shape-checked above, but cannot authorize reclaim.
    // Read the database wall clock after acquiring the task lock, including lock waits.
    auto clock = simple_query(conn, "SELECT oly_cell.wall_ms()");
    if (!clock) return fail(clock.error());
    auto db_now = i64_at(clock->get(), 0, 0);
    if (!db_now) return fail(db_now.error());
    if (**claim_until > *db_now) {
        return fail(err("cell.claim_not_expired", task.str()));
    }

    if (state == "dispatching") {
        auto attempt = read_dispatch_attempt(conn, stream, task, Attempt{*stored_attempt});
        if (!attempt) return fail(attempt.error());
        if (!*attempt) {
            return fail(err("cell.storage_corrupt", "dispatching task has no attempt row"));
        }
        if ((*attempt)->generation != *stored_generation ||
            (*attempt)->attempt != *stored_attempt) {
            return fail(err("cell.storage_corrupt", "attempt scope mismatch"));
        }
        if ((*attempt)->external_request_state == "intent") {
            // The persisted boundary is still intent-only: no outbound request was handed
            // off, so expiry may return the task to ready while preserving the audit row.
            if (*stored_generation == std::numeric_limits<std::int64_t>::max()) {
                return fail(err("cell.counter_exhausted", "task generation cannot advance"));
            }
            Params update;
            update.add_id(stream.tenant);
            update.add_id(task);
            update.add_i64(*stored_generation + 1);
            update.add_i64(*stored_generation);
            update.add_i64(*stored_attempt);
            auto reclaimed = exec_params(conn, kTaskRetryReadyFromDispatchingSql, update);
            if (!reclaimed) return fail(reclaimed.error());
            if (PQntuples(*reclaimed) != 1) {
                return fail(err("cell.claim_conflict", "task reclaim row was not updated"));
            }
        } else {
            // sent/unknown: the external effect may have happened. Route to unknown and
            // retain the charge reservation and attempt evidence.
            Params attempt_params;
            attempt_params.add_id(stream.tenant);
            attempt_params.add_id(task);
            attempt_params.add_i64(*stored_attempt);
            auto attempt_unknown = exec_params(conn, kAttemptForceUnknownSql, attempt_params);
            if (!attempt_unknown) return fail(attempt_unknown.error());
            if (PQntuples(*attempt_unknown) != 1) {
                return fail(err("cell.claim_conflict", "attempt unknown transition failed"));
            }
            Params update;
            update.add_id(stream.tenant);
            update.add_id(task);
            update.add_i64(*stored_generation);
            auto unknown = exec_params(conn, kTaskDispatchingToUnknownSql, update);
            if (!unknown) return fail(unknown.error());
            if (PQntuples(*unknown) != 1) {
                return fail(err("cell.claim_conflict", "task unknown transition failed"));
            }
        }
    } else {
        // Claimed path: use the original attempt-presence query so this method still works
        // on databases that have not yet applied migration 0002. Any persisted attempt row
        // means the effect may have happened; no row is positive proof of safe redispatch.
        Params attempt_params;
        attempt_params.add_id(stream.tenant);
        attempt_params.add_id(task);
        attempt_params.add_i64(*stored_attempt);
        auto attempt_row = exec_params(conn, kAttemptReadSql, attempt_params);
        if (!attempt_row) return fail(attempt_row.error());
        if (PQntuples(*attempt_row) == 0) {
            if (*stored_generation == std::numeric_limits<std::int64_t>::max()) {
                return fail(err("cell.counter_exhausted", "task generation cannot advance"));
            }
            Params update;
            update.add_id(stream.tenant);
            update.add_id(task);
            update.add_i64(*stored_generation + 1);
            update.add_i64(*stored_generation);
            auto reclaimed = exec_params(conn, kTaskReclaimReadySql, update);
            if (!reclaimed) return fail(reclaimed.error());
            if (PQntuples(*reclaimed) != 1) {
                return fail(err("cell.claim_conflict", "task reclaim row was not updated"));
            }
        } else {
            // Route through dispatching to satisfy the trigger, end in unknown, and leave
            // the charge reservation and attempt evidence untouched.
            Params update;
            update.add_id(stream.tenant);
            update.add_id(task);
            update.add_i64(*stored_generation);
            auto dispatched = exec_params(conn, kTaskClaimToDispatchingSql, update);
            if (!dispatched) return fail(dispatched.error());
            if (PQntuples(*dispatched) != 1) {
                return fail(err("cell.claim_conflict", "task dispatching transition failed"));
            }
            auto unknown = exec_params(conn, kTaskDispatchingToUnknownSql, update);
            if (!unknown) return fail(unknown.error());
            if (PQntuples(*unknown) != 1) {
                return fail(err("cell.claim_conflict", "task unknown transition failed"));
            }
        }
    }

    auto commit_attempt = try_commit(conn);
    if (commit_attempt.drop_connection) lease->drop_connection();
    if (commit_attempt.observation == PgCommitObservation::not_committed) {
        return unexpected(std::move(commit_attempt.error));
    }
    if (commit_attempt.observation == PgCommitObservation::unknown) {
        return unexpected(std::move(commit_attempt.error));
    }
    return {};
}

namespace {

// Length-prefixed strings, fixed-width big-endian integers, raw fixed-width IDs.
void provision_u64(std::vector<std::byte>& bytes, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        bytes.push_back(static_cast<std::byte>((value >> shift) & 0xff));
    }
}
void provision_text(std::vector<std::byte>& bytes, std::string_view text) {
    provision_u64(bytes, text.size());
    for (const unsigned char c : text) bytes.push_back(static_cast<std::byte>(c));
}
template <typename Id>
void provision_id(std::vector<std::byte>& bytes, const Id& id) {
    bytes.insert(bytes.end(), id.bytes().begin(), id.bytes().end());
}
ContentId provision_fingerprint(const AuthorityProvisionRequest& request) {
    std::vector<std::byte> bytes;
    provision_text(bytes, "oly.authority.issuer-key.v1");
    provision_id(bytes, request.tenant);
    provision_u64(bytes, static_cast<std::uint64_t>(request.signing_key.generation.value));
    bytes.insert(bytes.end(), request.signing_key.secret.begin(), request.signing_key.secret.end());
    const auto result = sha256(bytes);
    // The only persisted material is the fingerprint, never these secret-bearing bytes.
    std::fill(bytes.begin(), bytes.end(), std::byte{});
    return result;
}
bool provision_quota_less(const AuthorityQuota& a, const AuthorityQuota& b) {
    return std::tie(a.principal, a.unit) < std::tie(b.principal, b.unit);
}
// Text parameters must not be silently truncated by libpq's NUL-terminated protocol.
// Bounds are in bytes; UTF-8 references/units remain canonical opaque text.
bool provision_text_valid(std::string_view text, std::size_t limit) {
    return !text.empty() && text.size() <= limit && text.find('\0') == std::string_view::npos;
}

Result<void> require_admission_bytes_schema(PgConn& conn) {
    auto result = simple_query(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=14 "
        "AND candidate='0014_admission_bytes') AND "
        "(SELECT count(*) FROM pg_attribute WHERE NOT attisdropped AND atttypid='bigint'::regtype AND ("
        "(attrelid=to_regclass('oly_cell.admission_accounts') AND attname IN ('pending_bytes','max_pending_bytes')) "
        "OR (attrelid=to_regclass('oly_cell.receipts') AND attname='admission_bytes')))=3 AND "
        "(SELECT count(*) FROM pg_trigger WHERE tgenabled IN ('O','A') AND ("
        "(tgrelid=to_regclass('oly_cell.inbox') AND tgname IN ('inbox_admission_input','inbox_admission_guard')) "
        "OR (tgrelid=to_regclass('oly_cell.tasks') AND tgname IN ('task_admission_input','task_admission_guard'))))=4");
    if (!result) return unexpected(result.error());
    auto ready = bool_at(result->get(), 0, 0);
    if (!ready) return unexpected(ready.error());
    if (!*ready) return unexpected(err("cell.schema_upgrade_required", "admission bytes require migration 0014"));
    return {};
}

// The caller already holds the partition and issuer locks. Use at most two
// parameterized statements for account creation and verification after capability checks.
Result<void> provision_admission_accounts(PgConn& conn, const AuthorityProvisionRequest& request,
                                          bool replayed) {
    Params params;
    params.add_id(request.tenant);
    params.add_i32(static_cast<std::int32_t>(request.partition.value));
    const bool bytes = std::ranges::any_of(request.admission_accounts, [](const auto& account) {
        return account.max_pending_bytes.has_value();
    });
    if (bytes) {
        auto ready = require_admission_bytes_schema(conn);
        if (!ready) return unexpected(ready.error());
    }
    const std::string columns = bytes ? "principal_id,max_pending,max_pending_bytes" : "principal_id,max_pending";
    std::string accounts = "WITH desired(" + columns + ") AS (VALUES ";
    for (const auto& account : request.admission_accounts) {
        const auto n = params.size();
        if (n != 2) accounts += ',';
        accounts += "($" + std::to_string(n + 1) + "::bytea,$" + std::to_string(n + 2) + "::bigint";
        params.add_id(account.principal);
        params.add_i64(account.max_pending);
        if (bytes) {
            accounts += ",$" + std::to_string(n + 3) + "::bigint";
            params.add_optional_i64(account.max_pending_bytes);
        }
        accounts += ')';
    }
    accounts += ") ";
    if (!replayed) {
        const auto insert = accounts +
            "INSERT INTO oly_cell.admission_accounts(tenant_id,partition_id," + columns + ") "
            "SELECT $1::bytea,$2::integer," + columns + " FROM desired ORDER BY principal_id "
            "ON CONFLICT (tenant_id,partition_id,principal_id) DO NOTHING";
        auto created = exec_params(conn, insert.c_str(), params);
        if (!created) return unexpected(created.error());
    }
    // Never repair a replay or overwrite pending usage. Both inputs have unique
    // principals, so a complete match proves every requested limit is present.
    const auto verify = accounts +
        "SELECT 1 FROM oly_cell.admission_accounts a JOIN desired d "
        "ON a.principal_id=d.principal_id AND a.max_pending=d.max_pending " +
        (bytes ? "AND (d.max_pending_bytes IS NULL OR a.max_pending_bytes=d.max_pending_bytes) " : "") +
        "WHERE a.tenant_id=$1::bytea AND a.partition_id=$2::integer "
        "ORDER BY a.principal_id FOR UPDATE OF a";
    auto rows = exec_params(conn, verify.c_str(), params);
    if (!rows) return unexpected(rows.error());
    if (static_cast<std::size_t>(PQntuples(*rows)) != request.admission_accounts.size())
        return unexpected(err("cell.admission_quota_conflict"));
    return {};
}

} // namespace

Result<RequestDigest> digest_admission_reconfigure(const AdmissionReconfigureRequest& request) {
    if (request.tenant.is_nil() || request.command.is_nil() ||
        request.partition.value >= virtual_partition_count ||
        request.changes.empty() || request.changes.size() > 64) {
        return unexpected(err("cell.invalid_admission_change", "invalid reconfiguration request"));
    }
    auto changes = request.changes;
    std::ranges::sort(changes, {}, &AuthorityAdmissionChange::principal);
    PrincipalId previous;
    for (const auto& change : changes) {
        if (change.principal.is_nil() || change.principal == previous ||
            change.max_pending < 0 ||
            (change.max_pending_bytes && *change.max_pending_bytes < 0) ||
            change.expected_max_pending < 0 ||
            (change.expected_max_pending_bytes && *change.expected_max_pending_bytes < 0)) {
            return unexpected(err("cell.invalid_admission_change", "invalid or duplicate account change"));
        }
        previous = change.principal;
    }
    std::vector<std::byte> bytes;
    provision_text(bytes, "oly.admission.reconfigure.v1");
    provision_id(bytes, request.tenant);
    provision_u64(bytes, request.partition.value);
    provision_id(bytes, request.command);
    provision_u64(bytes, changes.size());
    for (const auto& change : changes) {
        provision_id(bytes, change.principal);
        provision_u64(bytes, static_cast<std::uint64_t>(change.max_pending));
        provision_u64(bytes, change.max_pending_bytes.has_value() ? 1 : 0);
        if (change.max_pending_bytes)
            provision_u64(bytes, static_cast<std::uint64_t>(*change.max_pending_bytes));
        provision_u64(bytes, change.retired ? 1 : 0);
        provision_u64(bytes, static_cast<std::uint64_t>(change.expected_max_pending));
        provision_u64(bytes, change.expected_max_pending_bytes.has_value() ? 1 : 0);
        if (change.expected_max_pending_bytes)
            provision_u64(bytes, static_cast<std::uint64_t>(*change.expected_max_pending_bytes));
        provision_u64(bytes, change.expected_retired ? 1 : 0);
    }
    return RequestDigest{1, sha256(bytes)};
}

Result<RequestDigest> digest_legacy_backlog_drain(const LegacyBacklogDrainRequest& request) {
    if (request.tenant.is_nil() || request.command.is_nil() ||
        request.partition.value >= virtual_partition_count ||
        request.owner_epoch.value <= 0 || request.before_ms < 0 ||
        request.retention_ms <= 0 ||
        request.retention_ms > max_legacy_drain_retention_ms ||
        request.limit == 0 || request.limit > max_legacy_drain_limit) {
        return unexpected(err("cell.invalid_legacy_drain", "invalid legacy backlog drain request"));
    }
    std::vector<std::byte> bytes;
    provision_text(bytes, "oly.admission.legacy-drain.v1");
    provision_id(bytes, request.tenant);
    provision_u64(bytes, request.partition.value);
    provision_u64(bytes, static_cast<std::uint64_t>(request.owner_epoch.value));
    provision_id(bytes, request.command);
    provision_u64(bytes, static_cast<std::uint64_t>(request.before_ms));
    provision_u64(bytes, static_cast<std::uint64_t>(request.retention_ms));
    provision_u64(bytes, request.limit);
    return RequestDigest{1, sha256(bytes)};
}

Result<RequestDigest> digest_authority_provision(const AuthorityProvisionRequest& request) {
    const auto& key = request.signing_key;
    if (request.tenant.is_nil() || request.command.is_nil() || request.cell.is_nil() ||
        request.partition.value >= virtual_partition_count || request.epoch.value <= 0 ||
        key.generation.value <= 0 || key.issue_from.value < 0 || key.issue_until <= key.issue_from ||
        key.max_window_ms <= 0 || !provision_text_valid(request.issuer_key_reference, 256) ||
        request.quotas.size() > 64 || request.admission_accounts.size() > 64) {
        return unexpected(err("cell.invalid_authority", "invalid authority provisioning input"));
    }
    auto quotas = request.quotas;
    std::sort(quotas.begin(), quotas.end(), provision_quota_less);
    for (std::size_t i = 0; i < quotas.size(); ++i) {
        const auto& quota = quotas[i];
        if (quota.principal.is_nil() || quota.limit_amount < 0 ||
            !provision_text_valid(quota.unit, 64) ||
            (i > 0 && quota.principal == quotas[i - 1].principal && quota.unit == quotas[i - 1].unit)) {
            return unexpected(err("cell.invalid_authority", "invalid or duplicate initial quota account"));
        }
    }
    std::vector<std::byte> bytes;
    provision_text(bytes, "oly.authority.provision.v1");
    provision_id(bytes, request.tenant);
    provision_u64(bytes, request.partition.value);
    provision_id(bytes, request.command);
    provision_id(bytes, request.cell);
    provision_u64(bytes, static_cast<std::uint64_t>(request.epoch.value));
    provision_u64(bytes, static_cast<std::uint64_t>(key.generation.value));
    provision_text(bytes, request.issuer_key_reference);
    provision_u64(bytes, static_cast<std::uint64_t>(key.issue_from.value));
    provision_u64(bytes, static_cast<std::uint64_t>(key.issue_until.value));
    provision_u64(bytes, static_cast<std::uint64_t>(key.max_window_ms));
    const auto fingerprint = provision_fingerprint(request);
    bytes.insert(bytes.end(), fingerprint.bytes.begin(), fingerprint.bytes.end());
    provision_u64(bytes, quotas.size());
    for (const auto& quota : quotas) {
        provision_id(bytes, quota.principal);
        provision_text(bytes, quota.unit);
        provision_u64(bytes, static_cast<std::uint64_t>(quota.limit_amount));
    }
    // Omit the extension entirely for legacy commands, including explicit [].
    if (!request.admission_accounts.empty()) {
        auto accounts = request.admission_accounts;
        std::ranges::sort(accounts, {}, &AuthorityAdmissionAccount::principal);
        provision_text(bytes, "oly.authority.admission_accounts.v1");
        provision_u64(bytes, accounts.size());
        PrincipalId previous;
        for (const auto& account : accounts) {
            if (account.principal.is_nil() || account.principal == previous || account.max_pending < 0 ||
                (account.max_pending_bytes && *account.max_pending_bytes < 0))
                return unexpected(err("cell.invalid_authority", "invalid or duplicate admission account"));
            provision_id(bytes, account.principal);
            provision_u64(bytes, static_cast<std::uint64_t>(account.max_pending));
            previous = account.principal;
        }
        // Bind only explicit caps. In particular, zero is distinct from omission.
        const auto capped = std::ranges::count_if(accounts, [](const auto& account) {
            return account.max_pending_bytes.has_value();
        });
        if (capped != 0) {
            provision_text(bytes, "oly.authority.admission_bytes.v1");
            provision_u64(bytes, static_cast<std::uint64_t>(capped));
            for (const auto& account : accounts) {
                if (!account.max_pending_bytes) continue;
                provision_id(bytes, account.principal);
                provision_u64(bytes, static_cast<std::uint64_t>(*account.max_pending_bytes));
            }
        }
    }
    return RequestDigest{1, sha256(bytes)};
}

AuthorityProvisionOutcome PostgresCellStore::provision_authority(
    const AuthorityProvisionRequest& request) {
    auto digest = digest_authority_provision(request);
    if (!digest) return NotCommitted{digest.error()};
    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    const auto fail = [&](Error error) -> AuthorityProvisionOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) return fail(begin.error());
    // Probe the actual capability even when general schema verification was disabled.
    auto capability = simple_query(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 5 "
        "AND candidate = '0005_authority_provision') AND "
        "to_regclass('oly_cell.authority_provisions') IS NOT NULL AND EXISTS ("
        "SELECT 1 FROM pg_attribute WHERE attrelid = to_regclass('oly_cell.identity_issuers') "
        "AND attname = 'key_fingerprint' AND atttypid = 'bytea'::regtype AND NOT attisdropped)");
    if (!capability) return fail(capability.error());
    auto capable = bool_at(capability->get(), 0, 0);
    if (!capable) return fail(capable.error());
    if (!*capable) return fail(err("cell.schema_upgrade_required", "provisioning requires migration 0005"));

    Params claim;
    claim.add_id(request.tenant);
    claim.add_i32(static_cast<std::int32_t>(request.partition.value));
    claim.add_id(request.command);
    claim.add_i32(static_cast<std::int32_t>(digest->version));
    claim.add_content(digest->hash);
    // An uncommitted unique claim serializes every concurrent caller of this command.
    auto inserted = exec_params(conn,
        "INSERT INTO oly_cell.authority_provisions "
        "(tenant_id, partition_id, command_id, digest_version, request_digest) "
        "VALUES ($1,$2,$3,$4,$5) ON CONFLICT (tenant_id, partition_id, command_id) DO NOTHING "
        "RETURNING request_digest", claim);
    if (!inserted) return fail(inserted.error());
    const bool replayed = PQntuples(*inserted) == 0;
    Params scope;
    scope.add_id(request.tenant);
    scope.add_i32(static_cast<std::int32_t>(request.partition.value));
    scope.add_id(request.command);
    auto saved = exec_params(conn,
        "SELECT digest_version, request_digest FROM oly_cell.authority_provisions "
        "WHERE tenant_id=$1 AND partition_id=$2 AND command_id=$3 FOR UPDATE", scope);
    if (!saved) return fail(saved.error());
    if (PQntuples(*saved) != 1) return fail(err("cell.storage_corrupt", "provision claim missing"));
    auto saved_version = i64_at(saved->get(), 0, 0);
    auto saved_hash = content_at(saved->get(), 0, 1);
    if (!saved_version) return fail(saved_version.error());
    if (!saved_hash) return fail(saved_hash.error());
    if (*saved_version != digest->version || *saved_hash != digest->hash) {
        return fail(err("cell.identity_conflict", "provision command has different parameters"));
    }
    // Preserve conflict precedence for legacy commands even on a schema 5 database.
    if (!request.admission_accounts.empty()) {
        auto admission = require_admission_schema(conn);
        if (!admission) return fail(admission.error());
    }

    Params owner_args;
    owner_args.add_i32(static_cast<std::int32_t>(request.partition.value));
    owner_args.add_id(request.cell);
    owner_args.add_i64(request.epoch.value);
    if (!replayed) {
        auto created = exec_params(conn,
            "INSERT INTO oly_cell.partitions (partition_id, cell_id, owner_epoch, phase) "
            "VALUES ($1,$2,$3,'active') ON CONFLICT (partition_id) DO NOTHING", owner_args);
        if (!created) return fail(created.error());
    }
    Params partition;
    partition.add_i32(static_cast<std::int32_t>(request.partition.value));
    auto owner = exec_params(conn,
        "SELECT cell_id, owner_epoch, phase::text FROM oly_cell.partitions "
        "WHERE partition_id=$1 FOR UPDATE", partition);
    if (!owner) return fail(owner.error());
    if (PQntuples(*owner) != 1) return fail(err("cell.partition_missing"));
    auto cell = id_at<CellId>(owner->get(), 0, 0);
    auto epoch = i64_at(owner->get(), 0, 1);
    if (!cell) return fail(cell.error());
    if (!epoch) return fail(epoch.error());
    if (*cell != request.cell || *epoch != request.epoch.value || text_at(owner->get(), 0, 2) != "active") {
        return fail(err("cell.stale_owner", "partition ownership does not match provision request"));
    }

    const auto& key = request.signing_key;
    const auto fingerprint = provision_fingerprint(request);
    Params issuer_args;
    issuer_args.add_id(request.tenant);
    issuer_args.add_i64(key.generation.value);
    issuer_args.add(request.issuer_key_reference);
    issuer_args.add_i64(key.issue_from.value);
    issuer_args.add_i64(key.issue_until.value);
    issuer_args.add_i64(key.max_window_ms);
    issuer_args.add_content(fingerprint);
    if (!replayed) {
        auto created = exec_params(conn,
            "INSERT INTO oly_cell.identity_issuers (tenant_id,generation,key_reference,issue_from_ms,"
            "issue_until_ms,max_window_ms,key_fingerprint,issuance_enabled) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7,true) ON CONFLICT (tenant_id,generation) DO NOTHING", issuer_args);
        if (!created) return fail(created.error());
    }
    Params issuer_scope;
    issuer_scope.add_id(request.tenant);
    issuer_scope.add_i64(key.generation.value);
    auto issuer = exec_params(conn,
        "SELECT key_reference,issue_from_ms,issue_until_ms,max_window_ms,issuance_enabled,key_fingerprint "
        "FROM oly_cell.identity_issuers WHERE tenant_id=$1 AND generation=$2 FOR UPDATE", issuer_scope);
    if (!issuer) return fail(issuer.error());
    if (PQntuples(*issuer) != 1) return fail(err("cell.issuer_missing"));
    if (PQgetisnull(issuer->get(), 0, 5)) {
        return fail(err("cell.issuer_unverified", "existing issuer has no verified fingerprint"));
    }
    auto from = i64_at(issuer->get(), 0, 1);
    auto until = i64_at(issuer->get(), 0, 2);
    auto window = i64_at(issuer->get(), 0, 3);
    auto enabled = bool_at(issuer->get(), 0, 4);
    auto saved_fingerprint = content_at(issuer->get(), 0, 5);
    if (!from) return fail(from.error());
    if (!until) return fail(until.error());
    if (!window) return fail(window.error());
    if (!enabled) return fail(enabled.error());
    if (!saved_fingerprint) return fail(saved_fingerprint.error());
    if (text_at(issuer->get(), 0, 0) != request.issuer_key_reference ||
        *from != key.issue_from.value || *until != key.issue_until.value ||
        *window != key.max_window_ms || !*enabled || *saved_fingerprint != fingerprint) {
        return fail(err("cell.issuer_conflict", "existing issuer does not exactly match provision request"));
    }

    // The partition UPDATE lock excludes business commits, which may acquire
    // these two kinds of account locks in the opposite order at terminalization.
    auto quotas = request.quotas;
    std::sort(quotas.begin(), quotas.end(), provision_quota_less);
    for (const auto& quota : quotas) {
        Params args;
        args.add_id(request.tenant);
        args.add_i32(static_cast<std::int32_t>(request.partition.value));
        args.add_id(quota.principal);
        args.add(quota.unit);
        args.add_i64(quota.limit_amount);
        if (!replayed) {
            auto created = exec_params(conn,
                "INSERT INTO oly_cell.quota_accounts (tenant_id,partition_id,principal_id,unit,limit_amount) "
                "VALUES ($1,$2,$3,$4,$5) ON CONFLICT (tenant_id,partition_id,principal_id,unit) DO NOTHING", args);
            if (!created) return fail(created.error());
        }
        Params account;
        account.add_id(request.tenant);
        account.add_i32(static_cast<std::int32_t>(request.partition.value));
        account.add_id(quota.principal);
        account.add(quota.unit);
        auto existing = exec_params(conn,
            "SELECT limit_amount FROM oly_cell.quota_accounts "
            "WHERE tenant_id=$1 AND partition_id=$2 AND principal_id=$3 AND unit=$4 FOR UPDATE", account);
        if (!existing) return fail(existing.error());
        if (PQntuples(*existing) != 1) return fail(err("cell.quota_conflict", "provisioned quota missing"));
        auto limit = i64_at(existing->get(), 0, 0);
        if (!limit) return fail(limit.error());
        if (*limit != quota.limit_amount) return fail(err("cell.quota_conflict", "initial quota limit differs"));
    }
    if (!request.admission_accounts.empty()) {
        auto provisioned = provision_admission_accounts(conn, request, replayed);
        if (!provisioned) return fail(provisioned.error());
    }
    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation == PgCommitObservation::unknown) {
        return AuthorityProvisionUnknown{request.tenant, request.partition, request.command,
                                         *digest, std::move(committed.error)};
    }
    if (committed.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(committed.error)};
    }
    return AuthorityProvisioned{*digest, replayed};
}

AdmissionReconfigureOutcome PostgresCellStore::reconfigure_admission_accounts(
    const AdmissionReconfigureRequest& request) {
    auto digest = digest_admission_reconfigure(request);
    if (!digest) return NotCommitted{digest.error()};
    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    const auto fail = [&](Error error) -> AdmissionReconfigureOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) return fail(begin.error());
    auto capability = simple_query(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=15 "
        "AND candidate='0015_admission_account_lifecycle') AND EXISTS ("
        "SELECT 1 FROM pg_attribute WHERE attrelid=to_regclass('oly_cell.admission_accounts') "
        "AND attname='retired' AND atttypid='boolean'::regtype AND NOT attisdropped) AND "
        "to_regclass('oly_cell.admission_account_commands') IS NOT NULL");
    if (!capability) return fail(capability.error());
    auto ready = bool_at(capability->get(), 0, 0);
    if (!ready) return fail(ready.error());
    if (!*ready) {
        return fail(err("cell.schema_upgrade_required", "reconfiguration requires migration 0015"));
    }

    Params claim;
    claim.add_id(request.tenant);
    claim.add_i32(static_cast<std::int32_t>(request.partition.value));
    claim.add_id(request.command);
    claim.add_i32(static_cast<std::int32_t>(digest->version));
    claim.add_content(digest->hash);
    auto inserted = exec_params(conn,
        "INSERT INTO oly_cell.admission_account_commands "
        "(tenant_id,partition_id,command_id,digest_version,request_digest) "
        "VALUES ($1,$2,$3,$4,$5) ON CONFLICT (tenant_id,partition_id,command_id) DO NOTHING "
        "RETURNING request_digest", claim);
    if (!inserted) return fail(inserted.error());
    if (PQntuples(*inserted) == 0) {
        Params scope;
        scope.add_id(request.tenant);
        scope.add_i32(static_cast<std::int32_t>(request.partition.value));
        scope.add_id(request.command);
        auto saved = exec_params(conn,
            "SELECT digest_version, request_digest FROM oly_cell.admission_account_commands "
            "WHERE tenant_id=$1 AND partition_id=$2 AND command_id=$3 FOR UPDATE", scope);
        if (!saved) return fail(saved.error());
        if (PQntuples(*saved) != 1) {
            return fail(err("cell.storage_corrupt", "reconfiguration claim missing"));
        }
        auto version = i64_at(saved->get(), 0, 0);
        auto saved_digest = content_at(saved->get(), 0, 1);
        if (!version) return fail(version.error());
        if (!saved_digest) return fail(saved_digest.error());
        if (*version != digest->version || *saved_digest != digest->hash) {
            return fail(err("cell.identity_conflict", "reconfiguration command has different parameters"));
        }
        const RequestDigest replay = *digest;
        // Exact committed retry: no writes were made by this attempt.
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return AdmissionReconfigured{replay, true};
    }

    Params partition;
    partition.add_i32(static_cast<std::int32_t>(request.partition.value));
    auto owner = exec_params(conn,
        "SELECT phase::text FROM oly_cell.partitions WHERE partition_id=$1 FOR UPDATE", partition);
    if (!owner) return fail(owner.error());
    if (PQntuples(*owner) != 1) return fail(err("cell.partition_missing"));
    if (text_at(owner->get(), 0, 0) != "active") {
        return fail(err("cell.stale_owner", "partition is not ACTIVE"));
    }

    auto changes = request.changes;
    std::ranges::sort(changes, {}, &AuthorityAdmissionChange::principal);
    for (const auto& change : changes) {
        Params account;
        account.add_id(request.tenant);
        account.add_i32(static_cast<std::int32_t>(request.partition.value));
        account.add_id(change.principal);
        auto current = exec_params(conn,
            "SELECT max_pending, max_pending_bytes, pending, pending_bytes, retired "
            "FROM oly_cell.admission_accounts WHERE tenant_id=$1 AND partition_id=$2 "
            "AND principal_id=$3 FOR UPDATE", account);
        if (!current) return fail(current.error());
        if (PQntuples(*current) != 1) return fail(err("cell.admission_account_missing"));
        auto current_pending_limit = i64_at(current->get(), 0, 0);
        auto current_byte_limit = optional_i64_at(current->get(), 0, 1);
        auto pending = i64_at(current->get(), 0, 2);
        auto pending_bytes = i64_at(current->get(), 0, 3);
        auto retired = bool_at(current->get(), 0, 4);
        if (!current_pending_limit) return fail(current_pending_limit.error());
        if (!current_byte_limit) return fail(current_byte_limit.error());
        if (!pending) return fail(pending.error());
        if (!pending_bytes) return fail(pending_bytes.error());
        if (!retired) return fail(retired.error());
        if (*current_pending_limit != change.expected_max_pending ||
            *current_byte_limit != change.expected_max_pending_bytes ||
            *retired != change.expected_retired) {
            return fail(err("cell.admission_quota_conflict", "account configuration changed"));
        }
        if (*pending < 0 || *pending_bytes < 0 ||
            change.max_pending < *pending ||
            (change.max_pending_bytes && *change.max_pending_bytes < *pending_bytes)) {
            return fail(err("cell.admission_limit_below_usage", "new limit is below current usage"));
        }
        Params update;
        update.add_id(request.tenant);
        update.add_i32(static_cast<std::int32_t>(request.partition.value));
        update.add_id(change.principal);
        update.add_i64(change.max_pending);
        update.add_optional_i64(change.max_pending_bytes);
        update.add_bool(change.retired);
        update.add_i64(change.expected_max_pending);
        update.add_optional_i64(change.expected_max_pending_bytes);
        update.add_bool(change.expected_retired);
        auto updated = exec_params(conn,
            "UPDATE oly_cell.admission_accounts SET max_pending=$4, max_pending_bytes=$5, retired=$6 "
            "WHERE tenant_id=$1 AND partition_id=$2 AND principal_id=$3 AND max_pending=$7 "
            "AND max_pending_bytes IS NOT DISTINCT FROM $8 AND retired=$9 RETURNING 1", update);
        if (!updated) return fail(updated.error());
        if (PQntuples(*updated) != 1) {
            return fail(err("cell.admission_quota_conflict", "account configuration changed"));
        }
    }
    auto committed = try_commit(conn);
    if (committed.drop_connection) lease->drop_connection();
    if (committed.observation == PgCommitObservation::unknown) {
        return AdmissionReconfigureUnknown{request.tenant, request.partition, request.command,
                                            *digest, std::move(committed.error)};
    }
    if (committed.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(committed.error)};
    }
    return AdmissionReconfigured{*digest, false};
}

Result<AdmissionAccountAudit> PostgresCellStore::audit_admission_accounts(
    TenantId tenant, PartitionId partition) {
    if (tenant.is_nil() || partition.value >= virtual_partition_count) {
        return unexpected(err("cell.invalid_audit", "invalid admission audit scope"));
    }
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    const auto failed = [&](Error error) -> Result<AdmissionAccountAudit> {
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto capability = simple_query(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=15 "
        "AND candidate='0015_admission_account_lifecycle') AND EXISTS ("
        "SELECT 1 FROM pg_attribute WHERE attrelid=to_regclass('oly_cell.admission_accounts') "
        "AND attname='retired' AND atttypid='boolean'::regtype AND NOT attisdropped)");
    if (!capability) return failed(capability.error());
    auto ready = bool_at(capability->get(), 0, 0);
    if (!ready) return failed(ready.error());
    if (!*ready) {
        return unexpected(err("cell.schema_upgrade_required",
                              "admission audit requires migration 0015"));
    }

    Params params;
    params.add_id(tenant);
    params.add_i32(static_cast<std::int32_t>(partition.value));
    auto audit = exec_params(conn,
        "WITH live AS ("
        " SELECT r.tenant_id, r.principal_id, r.admission_metered, r.admission_bytes,"
        "        r.execution_deadline_ms,"
        "        COALESCE((SELECT sum(octet_length(i.canonical_input)) FROM oly_cell.inbox i"
        "                  WHERE i.tenant_id=r.tenant_id AND i.principal_id=r.principal_id"
        "                    AND i.stream_id=r.stream_id AND i.action=r.action"
        "                    AND i.command_id=r.command_id),0)"
        "        + COALESCE((SELECT sum(octet_length(t.input)) FROM oly_cell.tasks t"
        "                    WHERE t.tenant_id=r.tenant_id"
        "                      AND t.origin_principal_id=r.principal_id"
        "                      AND t.stream_id=r.stream_id AND t.origin_action=r.action"
        "                      AND t.origin_command_id=r.command_id),0) AS input_bytes"
        " FROM oly_cell.receipts r"
        " WHERE r.tenant_id=$1 AND r.partition_id=$2"
        "   AND r.state IN ('accepted','running')"
        "), metered AS ("
        " SELECT principal_id, admission_bytes, input_bytes,"
        "        CASE WHEN admission_bytes IS NULL THEN 1 ELSE 0 END AS count_only"
        " FROM live WHERE admission_metered"
        "), metered_sums AS ("
        " SELECT principal_id, count(*) AS receipt_count,"
        "        COALESCE(sum(COALESCE(admission_bytes,0)),0) AS byte_count"
        " FROM metered GROUP BY principal_id"
        "), accounts AS ("
        " SELECT principal_id, pending, pending_bytes, retired"
        " FROM oly_cell.admission_accounts"
        " WHERE tenant_id=$1 AND partition_id=$2"
        "), joined AS ("
        " SELECT COALESCE(a.pending,0) AS pending,"
        "        COALESCE(a.pending_bytes,0) AS pending_bytes,"
        "        COALESCE(s.receipt_count,0) AS receipt_count,"
        "        COALESCE(s.byte_count,0) AS byte_count"
        " FROM accounts a FULL OUTER JOIN metered_sums s USING (principal_id)"
        ") SELECT"
        " (SELECT count(*) FROM accounts),"
        " (SELECT count(*) FROM accounts WHERE retired),"
        " (SELECT COALESCE(sum(pending),0)::bigint FROM accounts),"
        " (SELECT COALESCE(sum(pending_bytes),0)::bigint FROM accounts),"
        " (SELECT count(*) FROM metered),"
        " (SELECT COALESCE(sum(COALESCE(admission_bytes,0)),0)::bigint FROM metered),"
        " (SELECT COALESCE(sum(count_only),0)::bigint FROM metered),"
        " (SELECT count(*) FROM live WHERE NOT admission_metered),"
        " (SELECT COALESCE(sum(input_bytes),0)::bigint FROM live WHERE NOT admission_metered),"
        " (SELECT count(*) FROM live WHERE execution_deadline_ms IS NOT NULL"
        "    AND execution_deadline_ms <= oly_cell.wall_ms()),"
        " (SELECT count(*) FROM joined WHERE pending <> receipt_count),"
        " (SELECT count(*) FROM joined WHERE pending_bytes <> byte_count),"
        " (SELECT count(*) FROM metered WHERE admission_bytes IS NOT NULL"
        "    AND admission_bytes <> input_bytes)", params);
    if (!audit) return failed(audit.error());
    if (PQntuples(*audit) != 1 || PQnfields(*audit) != 13) {
        return failed(err("cell.storage_corrupt", "admission audit shape mismatch"));
    }
    AdmissionAccountAudit result;
    const auto read = [&](int column, std::int64_t& target) -> bool {
        auto value = i64_at(audit->get(), 0, column);
        if (!value || *value < 0) return false;
        target = *value;
        return true;
    };
    if (!read(0, result.accounts) || !read(1, result.retired_accounts) ||
        !read(2, result.pending_accounts) || !read(3, result.pending_account_bytes) ||
        !read(4, result.metered_pending_receipts) || !read(5, result.metered_pending_bytes) ||
        !read(6, result.count_only_pending_receipts) ||
        !read(7, result.unmetered_pending_receipts) ||
        !read(8, result.unmetered_pending_input_bytes) ||
        !read(9, result.overdue_pending_receipts) ||
        !read(10, result.account_count_mismatches) ||
        !read(11, result.account_bytes_mismatches) ||
        !read(12, result.receipt_bytes_mismatches)) {
        return failed(err("cell.storage_corrupt", "invalid admission audit integer"));
    }
    return result;
}

Result<void> PostgresCellStore::ensure_authority(PartitionId partition, CellId cell,
                                                 OwnerEpoch epoch, TenantId tenant,
                                                 const IdentitySigningKey& signing_key,
                                                 std::string_view issuer_key_reference) {
    if (partition.value >= virtual_partition_count || cell.is_nil() || tenant.is_nil() ||
        epoch.value <= 0 || signing_key.generation.value <= 0 ||
        signing_key.issue_from.value < 0 ||
        signing_key.issue_until <= signing_key.issue_from ||
        signing_key.max_window_ms <= 0 || issuer_key_reference.empty() ||
        issuer_key_reference.size() > 256) {
        return unexpected(err("cell.invalid_authority", "invalid authority bootstrap input"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<void> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };

    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    partition_params.add_id(cell);
    partition_params.add_i64(epoch.value);
    auto inserted_partition = exec_params(
        conn,
        "INSERT INTO oly_cell.partitions (partition_id, cell_id, owner_epoch, phase) "
        "VALUES ($1, $2, $3, 'active') ON CONFLICT (partition_id) DO NOTHING",
        partition_params);
    if (!inserted_partition) return fail(inserted_partition.error());

    Params owner_params;
    owner_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(
        conn,
        "SELECT cell_id, owner_epoch, phase::text FROM oly_cell.partitions "
        "WHERE partition_id = $1 FOR UPDATE",
        owner_params);
    if (!owner) return fail(owner.error());
    if (PQntuples(*owner) != 1) return fail(err("cell.partition_missing"));
    auto owner_cell = id_at<CellId>(owner->get(), 0, 0);
    auto owner_epoch = i64_at(owner->get(), 0, 1);
    auto owner_phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!owner_cell) return fail(owner_cell.error());
    if (!owner_epoch) return fail(owner_epoch.error());
    if (!owner_phase) return fail(err("cell.storage_corrupt", "unknown partition phase"));
    if (*owner_cell != cell || *owner_epoch != epoch.value ||
        *owner_phase != PartitionPhase::active) {
        return fail(err("cell.stale_owner", "partition owner does not match the requested cell/epoch"));
    }

    Params issuer_params;
    issuer_params.add_id(tenant);
    issuer_params.add_i64(signing_key.generation.value);
    issuer_params.add(std::string{issuer_key_reference});
    issuer_params.add_i64(signing_key.issue_from.value);
    issuer_params.add_i64(signing_key.issue_until.value);
    issuer_params.add_i64(signing_key.max_window_ms);
    auto inserted_issuer = exec_params(
        conn,
        "INSERT INTO oly_cell.identity_issuers "
        "(tenant_id, generation, key_reference, issue_from_ms, issue_until_ms, "
        "max_window_ms, issuance_enabled) VALUES ($1, $2, $3, $4, $5, $6, true) "
        "ON CONFLICT (tenant_id, generation) DO NOTHING",
        issuer_params);
    if (!inserted_issuer) return fail(inserted_issuer.error());

    Params verify_params;
    verify_params.add_id(tenant);
    verify_params.add_i64(signing_key.generation.value);
    auto issuer = exec_params(
        conn,
        "SELECT key_reference, issue_from_ms, issue_until_ms, max_window_ms, issuance_enabled "
        "FROM oly_cell.identity_issuers WHERE tenant_id = $1 AND generation = $2 FOR UPDATE",
        verify_params);
    if (!issuer) return fail(issuer.error());
    if (PQntuples(*issuer) != 1) return fail(err("cell.issuer_missing"));
    const std::string key_reference = text_at(issuer->get(), 0, 0);
    auto from_ms = i64_at(issuer->get(), 0, 1);
    auto until_ms = i64_at(issuer->get(), 0, 2);
    auto max_window = i64_at(issuer->get(), 0, 3);
    auto enabled = bool_at(issuer->get(), 0, 4);
    if (!from_ms) return fail(from_ms.error());
    if (!until_ms) return fail(until_ms.error());
    if (!max_window) return fail(max_window.error());
    if (!enabled) return fail(enabled.error());
    if (!*enabled || std::string_view{key_reference} != issuer_key_reference ||
        *from_ms > signing_key.issue_from.value ||
        *until_ms < signing_key.issue_until.value ||
        *max_window < signing_key.max_window_ms) {
        return fail(err("cell.issuer_conflict",
                        "existing issuer material does not cover the configured signing key"));
    }

    auto commit_attempt = try_commit(conn);
    if (commit_attempt.drop_connection) lease->drop_connection();
    if (commit_attempt.observation != PgCommitObservation::confirmed) {
        return unexpected(std::move(commit_attempt.error));
    }
    return {};
}

GenesisOutcome PostgresCellStore::create_stream(const GenesisRequest& request) {
    auto shape = validate_genesis_request(request);
    if (!shape) return NotCommitted{shape.error()};

    const CommandIdentity& identity = request.identity;
    const StreamKey& stream = request.stream;
    const auto& key = identity.key;

    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> GenesisOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> GenesisOutcome {
        return UnknownCommit{key, std::move(error)};
    };

    const PartitionId partition = partition_for(stream);
    const std::int32_t partition_id = static_cast<std::int32_t>(partition.value);

    Params partition_params;
    partition_params.add_i32(partition_id);
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    auto cell = id_at<CellId>(owner->get(), 0, 0);
    auto epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!cell) return reject(cell.error());
    if (!epoch) return reject(epoch.error());
    if (!phase) return reject(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *epoch != request.owner_epoch.value ||
        *cell != request.owner_cell) {
        return reject(err("cell.stale_owner"));
    }

    Params stream_params;
    stream_params.add_id(stream.tenant);
    stream_params.add_id(stream.stream);
    auto head = exec_params(conn, kStreamLockSql, stream_params);
    if (!head) return reject(head.error());
    const bool stream_exists = PQntuples(*head) == 1;

    Params receipt_params;
    receipt_params.add_id(key.resource.tenant);
    receipt_params.add_id(key.principal);
    receipt_params.add_id(key.resource.stream);
    receipt_params.add(key.action);
    receipt_params.add_id(key.command);
    const std::string receipt_query = receipt_select_sql(true);
    auto existing = exec_params(conn, receipt_query.c_str(), receipt_params);
    if (!existing) return reject(existing.error());
    const bool receipt_exists = PQntuples(*existing) == 1;

    if (stream_exists) {
        if (!receipt_exists) return reject(err("cell.stream_exists"));
        auto row = receipt_from_row(existing->get(), 0);
        if (!row) return reject(row.error());
        auto retry = validate_retry(row->receipt, identity, request.digest);
        if (!retry) return reject(retry.error());
        if (row->receipt.state != CommandState::committed) {
            return reject(err("cell.genesis_pending", "genesis receipt is not terminal"));
        }
        if (!row->receipt.result_version) {
            return reject(err("cell.storage_corrupt", "genesis receipt lacks result version"));
        }
        auto evidence =
            collect_evidence(conn, lease->connection().instance, static_cast<std::uint64_t>(*epoch));
        if (!evidence) return reject(evidence.error());
        auto attempt = try_commit(conn);
        if (attempt.drop_connection) lease->drop_connection();
        if (attempt.observation == PgCommitObservation::confirmed) {
            StreamGenesis result;
            result.stream = stream;
            result.version = *row->receipt.result_version;
            result.receipt = std::move(row->receipt);
            result.evidence = std::move(*evidence);
            result.replayed = true;
            return result;
        }
        if (attempt.observation == PgCommitObservation::not_committed) {
            return NotCommitted{std::move(attempt.error)};
        }
        return unknown(std::move(attempt.error));
    }
    if (receipt_exists) {
        return reject(err("cell.storage_corrupt", "receipt exists without stream head"));
    }

    auto window = check_issuer_window(conn, identity);
    if (!window) return reject(window.error());

    const std::int64_t state_revision = request.current_state.empty() ? 0 : 1;
    Params head_insert;
    head_insert.add_id(stream.tenant);
    head_insert.add_id(stream.stream);
    head_insert.add_i32(partition_id);
    head_insert.add_i64(state_revision);
    head_insert.add_i32(static_cast<std::int32_t>(request.state_schema));
    head_insert.add_bytes(request.current_state);
    auto head_written = exec_params(conn, kStreamHeadGenesisInsertSql, head_insert);
    if (!head_written) {
        if (head_written.error().message.find("stream_heads_pkey") != std::string::npos) {
            return reject(err("cell.stream_exists"));
        }
        return reject(head_written.error());
    }

    std::vector<const AclChange*> acl_entries;
    acl_entries.reserve(request.initial_acl.size());
    for (const auto& acl : request.initial_acl) acl_entries.push_back(&acl);
    std::sort(acl_entries.begin(), acl_entries.end(),
              [](const AclChange* a, const AclChange* b) { return a->principal < b->principal; });
    for (const AclChange* acl : acl_entries) {
        Params params;
        params.add_id(stream.tenant);
        params.add_id(stream.stream);
        params.add_id(acl->principal);
        params.add_i64(static_cast<std::int64_t>(acl->permissions));
        auto inserted = exec_params(conn, kAclGenesisInsertSql, params);
        if (!inserted) return reject(inserted.error());
    }

    Params fact_params;
    fact_params.add_id(stream.tenant);
    fact_params.add_id(stream.stream);
    fact_params.add_i64(1);
    fact_params.add_id(request.genesis_fact.event);
    fact_params.add_id(key.principal);
    fact_params.add(key.action);
    fact_params.add_id(key.command);
    fact_params.add_i32(static_cast<std::int32_t>(request.genesis_fact.schema_version));
    fact_params.add(request.genesis_fact.kind);
    if (request.genesis_fact.caused_by) fact_params.add_id(*request.genesis_fact.caused_by);
    else fact_params.add_null();
    fact_params.add_bytes(request.genesis_fact.payload);
    auto fact_written = exec_params(conn, kFactInsertSql, fact_params);
    if (!fact_written) return reject(fact_written.error());

    Params head_bump;
    head_bump.add_id(stream.tenant);
    head_bump.add_id(stream.stream);
    auto bumped = exec_params(conn, kGenesisHeadBumpSql, head_bump);
    if (!bumped) return reject(bumped.error());
    if (PQntuples(*bumped) != 1) return reject(err("cell.stream_missing"));

    Params insert_params;
    insert_params.add_id(key.resource.tenant);
    insert_params.add_id(key.principal);
    insert_params.add_id(key.resource.stream);
    insert_params.add(key.action);
    insert_params.add_id(key.command);
    insert_params.add_i32(partition_id);
    insert_params.add_i64(static_cast<std::int64_t>(identity.format));
    insert_params.add_i64(identity.issuer_generation.value);
    insert_params.add_i64(identity.issued_at.value);
    insert_params.add_i64(identity.admission_until.value);
    insert_params.add_content(identity.authentication);
    insert_params.add_i64(static_cast<std::int64_t>(request.digest.version));
    insert_params.add_content(request.digest.hash);
    std::int64_t accepted_at;
    std::int64_t terminal_at;
    if (conn.synchronous_genesis) {
        insert_params.add_i64(request.retain_until.value);
        insert_params.add_i64(state_revision);
        insert_params.add_bytes(request.canonical_input);
        auto created = exec_params(conn, kSynchronousGenesisSql, insert_params);
        if (!created) return reject(created.error());
        if (PQntuples(*created) != 1) return reject(err("cell.storage_error"));
        auto accepted = i64_at(created->get(), 0, 0);
        auto terminal = i64_at(created->get(), 0, 1);
        if (!accepted) return reject(accepted.error());
        if (!terminal) return reject(terminal.error());
        if (*accepted != *terminal) return reject(err("cell.storage_corrupt"));
        accepted_at = *accepted;
        terminal_at = *terminal;
    } else {
        insert_params.add_null(); // No execution deadline for a synchronous genesis.
        auto receipt_inserted = exec_params(conn, kReceiptInsertSql, insert_params);
        if (!receipt_inserted) return reject(receipt_inserted.error());
        if (PQntuples(*receipt_inserted) != 1) {
            return reject(err("cell.storage_error", "receipt insert returned no row"));
        }
        auto accepted = i64_at(receipt_inserted->get(), 0, 0);
        if (!accepted) return reject(accepted.error());
        accepted_at = *accepted;

        Params inbox_params;
        inbox_params.add_id(key.resource.tenant);
        inbox_params.add_id(key.principal);
        inbox_params.add_id(key.resource.stream);
        inbox_params.add(key.action);
        inbox_params.add_id(key.command);
        inbox_params.add_bytes(request.canonical_input);
        auto inbox = exec_params(conn, kInboxInsertSql, inbox_params);
        if (!inbox) return reject(inbox.error());

        Params receipt_update;
        receipt_update.add_id(key.resource.tenant);
        receipt_update.add_id(key.principal);
        receipt_update.add_id(key.resource.stream);
        receipt_update.add(key.action);
        receipt_update.add_id(key.command);
        receipt_update.add("committed");
        receipt_update.add_i64(request.retain_until.value);
        receipt_update.add_i64(1);
        receipt_update.add_i64(state_revision);
        receipt_update.add_i64(0);
        receipt_update.add_i64(1);
        receipt_update.add("stream.created");
        receipt_update.add_bytea(nullptr, 0);
        auto terminalized = exec_params(conn, kReceiptUpdateSql, receipt_update);
        if (!terminalized) return reject(terminalized.error());
        if (PQntuples(*terminalized) != 1) return reject(err("cell.receipt_missing"));
        auto terminal = i64_at(terminalized->get(), 0, 0);
        if (!terminal) return reject(terminal.error());
        terminal_at = *terminal;

        Params inbox_update;
        inbox_update.add_id(key.resource.tenant);
        inbox_update.add_id(key.principal);
        inbox_update.add_id(key.resource.stream);
        inbox_update.add(key.action);
        inbox_update.add_id(key.command);
        inbox_update.add("committed");
        auto inbox_terminal = exec_params(conn, kInboxUpdateSql, inbox_update);
        if (!inbox_terminal) return reject(inbox_terminal.error());
        if (PQntuples(*inbox_terminal) != 1) return reject(err("cell.inbox_missing"));
    }

    auto evidence = collect_evidence(conn, lease->connection().instance, static_cast<std::uint64_t>(*epoch));
    if (!evidence) return reject(evidence.error());
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }

    StreamGenesis result;
    result.stream = stream;
    result.version = StreamVersion{Sequence{1}, Revision{state_revision}, Revision{0}, Revision{1}};
    result.receipt.identity = identity;
    result.receipt.digest = request.digest;
    result.receipt.state = CommandState::committed;
    result.receipt.accepted_at = UnixMillis{accepted_at};
    result.receipt.terminal_at = UnixMillis{terminal_at};
    result.receipt.retain_until = request.retain_until;
    result.receipt.result_version = result.version;
    result.receipt.result_code = "stream.created";
    result.receipt.reconciliation_pending = false;
    result.evidence = std::move(*evidence);
    result.replayed = false;
    return result;
}

Result<ReceiptLookup> PostgresCellStore::lookup(const CommandIdentity& identity, PrincipalId reader) {
    auto shape = validate_identity_shape(identity);
    if (!shape) return unexpected(shape.error());
    if (reader.is_nil()) return unexpected(err("cell.invalid_command", "nil reader"));

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<ReceiptLookup> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };

    const auto& key = identity.key;
    const PartitionId partition = partition_for(key.resource);

    auto permissions =
        read_stream_effective_permissions(conn, key.resource, reader);
    if (!permissions) return fail(permissions.error());
    if ((*permissions & cell_read_permission) != cell_read_permission) {
        return fail(err("cell.permission_denied"));
    }

    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionReadSql, partition_params);
    if (!owner) return fail(owner.error());
    std::uint64_t role_generation = 0;
    if (PQntuples(*owner) == 1) {
        auto epoch = i64_at(owner->get(), 0, 1);
        if (!epoch) return fail(epoch.error());
        role_generation = static_cast<std::uint64_t>(*epoch);
    }

    auto now_query = simple_query(conn, "SELECT oly_cell.wall_ms()");
    if (!now_query) return fail(now_query.error());
    auto now = i64_at(now_query->get(), 0, 0);
    if (!now) return fail(now.error());

    Params receipt_params;
    receipt_params.add_id(key.resource.tenant);
    receipt_params.add_id(key.principal);
    receipt_params.add_id(key.resource.stream);
    receipt_params.add(key.action);
    receipt_params.add_id(key.command);
    const std::string receipt_query = receipt_select_sql(false);
    auto existing = exec_params(conn, receipt_query.c_str(), receipt_params);
    if (!existing) return fail(existing.error());

    ReceiptLookup out;
    if (PQntuples(*existing) == 1) {
        auto row = receipt_from_row(existing->get(), 0);
        if (!row) return fail(row.error());
        if (!same_identity(row->receipt.identity, identity)) {
            return fail(err("cell.identity_conflict"));
        }
        out.observation = ReceiptObservation::found;
        out.receipt = std::move(row->receipt);
    } else if (identity.admission_until.value <= *now) {
        out.observation = ReceiptObservation::expired;
    } else {
        out.observation = ReceiptObservation::absent;
    }

    auto evidence = collect_evidence(conn, lease->connection().instance, role_generation);
    if (!evidence) return fail(evidence.error());
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    out.evidence = std::move(*evidence);
    return out;
}

Result<HistoryPage> PostgresCellStore::history(const HistoryPageRequest& request) {
    if (request.stream.tenant.is_nil() || request.stream.stream.is_nil() || request.reader.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid history scope"));
    }
    if (request.after.value < 0 || (request.through && request.through->value < 0)) {
        return unexpected(err("cell.invalid_history", "negative sequence bound"));
    }
    if (request.max_events == 0 || request.max_events > max_history_events) {
        return unexpected(err("cell.history_bound_invalid", "max_events out of range"));
    }
    if (request.max_bytes == 0 || request.max_bytes > max_history_bytes) {
        return unexpected(err("cell.history_bound_invalid", "max_bytes out of range"));
    }
    if (request.required != Durability::local_flush) {
        return unexpected(err("cell.durability_unavailable",
                              "local_flush is the only level this adapter can prove"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<HistoryPage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };

    const auto& stream = request.stream;
    const PartitionId partition = partition_for(stream);

    auto permissions =
        read_stream_effective_permissions(conn, stream, request.reader);
    if (!permissions) return fail(permissions.error());
    if ((*permissions & cell_read_permission) != cell_read_permission) {
        return fail(err("cell.permission_denied"));
    }

    Params stream_params;
    stream_params.add_id(stream.tenant);
    stream_params.add_id(stream.stream);
    auto head = exec_params(conn, kStreamReadSql, stream_params);
    if (!head) return fail(head.error());
    if (PQntuples(*head) != 1) return fail(err("cell.stream_missing"));
    auto head_seq = i64_at(head->get(), 0, 0);
    if (!head_seq) return fail(head_seq.error());

    Params partition_params;
    partition_params.add_i32(static_cast<std::int32_t>(partition.value));
    auto owner = exec_params(conn, kPartitionReadSql, partition_params);
    if (!owner) return fail(owner.error());
    std::uint64_t role_generation = 0;
    if (PQntuples(*owner) == 1) {
        auto epoch = i64_at(owner->get(), 0, 1);
        if (!epoch) return fail(epoch.error());
        role_generation = static_cast<std::uint64_t>(*epoch);
    }

    std::int64_t upper_bound = *head_seq;
    if (request.through) {
        if (request.through->value > *head_seq) {
            return fail(err("cell.history_upper_bound_stale",
                            "through exceeds the confirmed head in this snapshot"));
        }
        upper_bound = request.through->value;
    }

    HistoryPage page;
    page.upper_bound = Sequence{upper_bound};
    page.scanned_through = Sequence{request.after.value};
    if (upper_bound > request.after.value) {
        Params fact_params;
        fact_params.add_id(stream.tenant);
        fact_params.add_id(stream.stream);
        fact_params.add_i64(request.after.value);
        fact_params.add_i64(upper_bound);
        fact_params.add_i64(static_cast<std::int64_t>(request.max_events) + 1);
        auto facts = exec_params(conn, kHistoryFactsSql, fact_params);
        if (!facts) return fail(facts.error());

        std::size_t bytes = 0;
        std::int64_t expected_sequence = request.after.value + 1;
        for (int row_index = 0; row_index < PQntuples(*facts); ++row_index) {
            if (page.facts.size() >= request.max_events) {
                page.more = true;
                break;
            }
            auto tenant_id = id_at<TenantId>(facts->get(), row_index, 0);
            auto stream_id = id_at<StreamId>(facts->get(), row_index, 1);
            auto seq = i64_at(facts->get(), row_index, 2);
            auto event_id = id_at<EventId>(facts->get(), row_index, 3);
            auto origin_principal = id_at<PrincipalId>(facts->get(), row_index, 4);
            auto origin_action = text_at(facts->get(), row_index, 5);
            auto origin_command = id_at<CommandId>(facts->get(), row_index, 6);
            auto schema_version = i64_at(facts->get(), row_index, 7);
            auto kind = text_at(facts->get(), row_index, 8);
            std::optional<EventId> caused_by;
            if (!PQgetisnull(facts->get(), row_index, 9)) {
                auto parsed = id_at<EventId>(facts->get(), row_index, 9);
                if (!parsed) return fail(parsed.error());
                caused_by = *parsed;
            }
            auto payload = bytea_at(facts->get(), row_index, 10);
            if (!tenant_id) return fail(tenant_id.error());
            if (!stream_id) return fail(stream_id.error());
            if (!seq) return fail(seq.error());
            if (!event_id) return fail(event_id.error());
            if (!origin_principal) return fail(origin_principal.error());
            if (!origin_command) return fail(origin_command.error());
            if (!schema_version) return fail(schema_version.error());
            if (!payload) return fail(payload.error());
            if (*tenant_id != stream.tenant || *stream_id != stream.stream ||
                (*origin_principal).is_nil() || !valid_action(origin_action)) {
                return fail(err("cell.storage_corrupt", "fact row does not match requested stream"));
            }
            if (*seq != expected_sequence) {
                return fail(err("cell.fact_noncontiguous", "history gap under fixed upper bound"));
            }
            const std::size_t cost = payload->size() + kind.size() + history_fact_overhead;
            if (page.facts.empty() && cost > request.max_bytes) {
                return fail(err("cell.history_item_too_large",
                                "first fact exceeds max_bytes bound"));
            }
            if (cost > static_cast<std::size_t>(request.max_bytes) - bytes) {
                page.more = true;
                break;
            }
            bytes += cost;
            Fact fact;
            fact.stream = {*tenant_id, *stream_id};
            fact.sequence = Sequence{*seq};
            fact.data.event = *event_id;
            fact.data.schema_version = static_cast<std::uint32_t>(*schema_version);
            fact.data.kind = kind;
            fact.data.payload = std::move(*payload);
            fact.data.caused_by = caused_by;
            page.facts.push_back(std::move(fact));
            page.scanned_through = Sequence{*seq};
            ++expected_sequence;
        }
    }

    auto evidence = collect_evidence(conn, lease->connection().instance, role_generation);
    if (!evidence) return fail(evidence.error());
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    page.evidence = std::move(*evidence);
    return page;
}

namespace {

Result<void> require_world_schema(PgConn& conn) {
    auto row = simple_query(conn, kWorldSchemaCheckSql);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "world schema check returned no row"));
    }
    auto ready = bool_at(row->get(), 0, 0);
    if (!ready) return unexpected(ready.error());
    if (!*ready) {
        return unexpected(err("cell.schema_upgrade_required", "world roles require migration 0017"));
    }
    return {};
}

Result<std::int64_t> read_db_wall_ms(PgConn& conn) {
    auto row = simple_query(conn, "SELECT oly_cell.wall_ms()");
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "wall_ms returned no row"));
    }
    return i64_at(row->get(), 0, 0);
}

StreamKey world_control_stream(const world::WorldKey& key) {
    return StreamKey{key.tenant, world::world_stream_id(key.world)};
}

constexpr const char* kSceneSchemaCheckSql =
    "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=18 "
    "AND candidate='0018_scenes')";

Result<void> require_scene_schema(PgConn& conn) {
    auto row = simple_query(conn, kSceneSchemaCheckSql);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "scene schema check returned no row"));
    }
    auto ready = bool_at(row->get(), 0, 0);
    if (!ready) return unexpected(ready.error());
    if (!*ready) {
        return unexpected(err("cell.schema_upgrade_required", "scenes require migration 0018"));
    }
    return {};
}

constexpr const char* kSceneGovernanceSchemaCheckSql =
    "SELECT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=31 "
    "AND candidate='0031_scene_message_governance')";

Result<void> require_scene_governance_schema(PgConn& conn) {
    auto row = simple_query(conn, kSceneGovernanceSchemaCheckSql);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) != 1) {
        return unexpected(
            err("cell.storage_corrupt", "scene governance schema check returned no row"));
    }
    auto ready = bool_at(row->get(), 0, 0);
    if (!ready) return unexpected(ready.error());
    if (!*ready) {
        return unexpected(err("cell.schema_upgrade_required",
                              "scene message governance requires migration 0031"));
    }
    return {};
}

bool is_scene_mutation(const world::WorldMutation& mutation) {
    return std::holds_alternative<world::CreateSceneMutation>(mutation) ||
           std::holds_alternative<world::UpdateSceneMutation>(mutation) ||
           std::holds_alternative<world::SetSceneLifecycleMutation>(mutation) ||
           std::holds_alternative<world::IssueSceneVisitorMutation>(mutation) ||
           std::holds_alternative<world::RevokeSceneVisitorMutation>(mutation);
}

Result<void> validate_scene_key(const scene::SceneKey& key) {
    if (key.tenant.is_nil() || key.world.is_nil() || key.scene.is_nil()) {
        return unexpected(err("scene.invalid_scene"));
    }
    return {};
}

Result<void> validate_scene_guard(const scene::SceneKey& key,
                                  const scene::SceneWriteGuard& guard) {
    if (key.tenant.is_nil() || key.world.is_nil()) {
        return unexpected(err("scene.invalid_scene"));
    }
    const PartitionId expected =
        partition_for(world_control_stream(world::WorldKey{key.tenant, key.world}));
    if (guard.partition != expected || guard.owner_epoch.value <= 0 ||
        guard.owner_cell.is_nil()) {
        return unexpected(err("cell.stale_owner"));
    }
    return {};
}

Result<void> lock_scene_partition(PgConn& conn, const scene::SceneWriteGuard& guard) {
    Params params;
    params.add_i32(static_cast<std::int32_t>(guard.partition.value));
    auto owner = exec_params(conn, kPartitionLockSql, params);
    if (!owner) return unexpected(owner.error());
    if (PQntuples(*owner) != 1) return unexpected(err("cell.partition_missing"));
    auto cell_id = id_at<CellId>(owner->get(), 0, 0);
    auto epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!cell_id) return unexpected(cell_id.error());
    if (!epoch) return unexpected(epoch.error());
    if (!phase) return unexpected(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *epoch != guard.owner_epoch.value ||
        *cell_id != guard.owner_cell) {
        return unexpected(err("cell.stale_owner"));
    }
    return {};
}

Result<void> validate_scene_command(const scene::SceneKey& key, PrincipalId principal,
                                    const CommandKey& command, std::string_view action) {
    if (key.tenant.is_nil() || key.world.is_nil() || key.scene.is_nil() ||
        principal.is_nil()) {
        return unexpected(err("scene.invalid_scene"));
    }
    const StreamKey expected = world_control_stream(world::WorldKey{key.tenant, key.world});
    if (command.resource != expected || command.principal != principal ||
        command.action != action || command.command.is_nil()) {
        return unexpected(err("scene.invalid_command"));
    }
    return {};
}

Result<void> validate_scene_digest(const RequestDigest& digest) {
    if (digest.version != request_digest_version || digest.hash.is_nil()) {
        return unexpected(err("scene.invalid_command"));
    }
    return {};
}

enum class SceneRowLock { none, share, update };

constexpr const char* kSceneSelectColumns =
    "scene_id, partition_id, title, capacity, lifecycle::text, revision, next_message_seq, "
    "created_at_ms, created_by, updated_at_ms, updated_by";

Result<scene::SceneView> parse_scene_view_row(const PGresult* result, int row,
                                              const scene::SceneKey& key,
                                              std::int64_t expected_partition) {
    auto scene_id = id_at<scene::SceneId>(result, row, 0);
    auto partition = i64_at(result, row, 1);
    const std::string title = text_at(result, row, 2);
    auto capacity = i64_at(result, row, 3);
    auto lifecycle = lifecycle_from(text_at(result, row, 4));
    auto revision = i64_at(result, row, 5);
    auto next_seq = i64_at(result, row, 6);
    auto created_at = i64_at(result, row, 7);
    auto created_by = id_at<PrincipalId>(result, row, 8);
    auto updated_at = i64_at(result, row, 9);
    auto updated_by = id_at<PrincipalId>(result, row, 10);
    if (!scene_id) return unexpected(scene_id.error());
    if (!partition) return unexpected(partition.error());
    if (!capacity) return unexpected(capacity.error());
    if (!revision) return unexpected(revision.error());
    if (!next_seq) return unexpected(next_seq.error());
    if (!created_at) return unexpected(created_at.error());
    if (!created_by) return unexpected(created_by.error());
    if (!updated_at) return unexpected(updated_at.error());
    if (!updated_by) return unexpected(updated_by.error());
    if (*scene_id != key.scene || *partition != expected_partition ||
        !scene::valid_scene_title(title) ||
        *capacity < static_cast<std::int64_t>(scene::min_scene_capacity) ||
        *capacity > static_cast<std::int64_t>(scene::max_scene_capacity) ||
        !lifecycle || *revision <= 0 || *next_seq < 0 || *created_at < 0 ||
        created_by->is_nil() || *updated_at < 0 || updated_by->is_nil()) {
        return unexpected(err("cell.storage_corrupt", "invalid scene row"));
    }
    scene::SceneView view;
    view.key = key;
    view.title = title;
    view.capacity = static_cast<std::uint32_t>(*capacity);
    view.lifecycle = *lifecycle;
    view.revision = static_cast<std::uint64_t>(*revision);
    view.next_message_seq = static_cast<std::uint64_t>(*next_seq);
    view.created_at = UnixMillis{*created_at};
    view.created_by = *created_by;
    view.updated_at = UnixMillis{*updated_at};
    view.updated_by = *updated_by;
    return view;
}

Result<scene::SceneView> load_scene_row(PgConn& conn, const scene::SceneKey& key,
                                        std::int64_t expected_partition, SceneRowLock lock) {
    std::string sql = "SELECT ";
    sql += kSceneSelectColumns;
    sql += " FROM oly_cell.scenes WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3";
    if (lock == SceneRowLock::share) sql += " FOR SHARE";
    else if (lock == SceneRowLock::update) sql += " FOR UPDATE";
    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    params.add_id(key.scene);
    auto row = exec_params(conn, sql.c_str(), params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) == 0) return unexpected(err("scene.not_found"));
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "duplicate scene row"));
    }
    return parse_scene_view_row(row->get(), 0, key, expected_partition);
}

Result<void> require_scene_world_row(PgConn& conn, const world::WorldKey& key) {
    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    auto row = exec_params(conn,
        "SELECT partition_id FROM oly_cell.worlds WHERE tenant_id = $1 AND world_id = $2",
        params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) == 0) return unexpected(err("world.not_found"));
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "duplicate world row"));
    }
    auto partition = i64_at(row->get(), 0, 0);
    if (!partition) return unexpected(partition.error());
    if (*partition !=
        static_cast<std::int64_t>(partition_for(world_control_stream(key)).value)) {
        return unexpected(err("cell.storage_corrupt", "world partition binding mismatch"));
    }
    return {};
}

Result<scene::ScenePermissionMask> read_scene_visitor_permissions(
    PgConn& conn, const scene::SceneKey& key, PrincipalId principal, UnixMillis now) {
    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    params.add_id(key.scene);
    params.add_id(principal);
    params.add_i64(now.value);
    auto rows = exec_params(conn,
        "SELECT permissions FROM oly_cell.scene_visitor_grants "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND principal_id = $4 "
        "AND revoked_at_ms IS NULL AND (expires_at_ms IS NULL OR expires_at_ms > $5) "
        "ORDER BY grant_id LIMIT 1025",
        params);
    if (!rows) return unexpected(rows.error());
    const int count = PQntuples(*rows);
    if (count > static_cast<int>(scene::max_scene_list_rows)) {
        return unexpected(err("scene.read_limit_exceeded",
                              "active scene visitor grants exceed bound"));
    }
    scene::ScenePermissionMask mask = 0;
    for (int i = 0; i < count; ++i) {
        auto permissions = i64_at(rows->get(), i, 0);
        if (!permissions) return unexpected(permissions.error());
        if (*permissions <= 0 ||
            !scene::valid_scene_permission_mask(
                static_cast<scene::ScenePermissionMask>(*permissions))) {
            return unexpected(err("cell.storage_corrupt", "invalid scene visitor permission row"));
        }
        mask |= static_cast<scene::ScenePermissionMask>(*permissions);
    }
    return mask;
}

Result<void> require_scene_enter_access(PgConn& conn, const scene::SceneKey& key,
                                        PrincipalId principal, UnixMillis now,
                                        scene::ScenePermissionMask visitor_required) {
    auto access = read_world_actor_access(conn, world::WorldKey{key.tenant, key.world},
                                          principal, now);
    if (!access) return unexpected(access.error());
    if (world::has_world_permission(access->effective, world::perm_enter_scene)) return {};
    auto visitor = read_scene_visitor_permissions(conn, key, principal, now);
    if (!visitor) return unexpected(visitor.error());
    if ((*visitor & visitor_required) == 0) {
        return unexpected(err("scene.permission_denied"));
    }
    return {};
}

Result<void> require_scene_world_access(PgConn& conn, const world::WorldKey& key,
                                        PrincipalId reader, UnixMillis now,
                                        world::PermissionMask allowed) {
    auto world_ok = require_scene_world_row(conn, key);
    if (!world_ok) return unexpected(world_ok.error());
    auto access = read_world_actor_access(conn, key, reader, now);
    if (!access) return unexpected(access.error());
    if ((access->effective & allowed) == 0) {
        return unexpected(err("scene.permission_denied"));
    }
    return {};
}

Result<void> require_scene_read_access(PgConn& conn, const scene::SceneKey& key,
                                       PrincipalId reader, UnixMillis now) {
    const world::PermissionMask world_scene_read =
        world::perm_read_world | world::perm_create_scene | world::perm_enter_scene;
    auto world_ok = require_scene_world_access(
        conn, world::WorldKey{key.tenant, key.world}, reader, now, world_scene_read);
    if (world_ok) return {};
    if (world_ok.error().code != "scene.permission_denied") {
        return unexpected(world_ok.error());
    }
    auto visitor = read_scene_visitor_permissions(conn, key, reader, now);
    if (!visitor) return unexpected(visitor.error());
    if ((*visitor & (scene::scene_perm_view | scene::scene_perm_enter)) == 0) {
        return unexpected(err("scene.permission_denied"));
    }
    return {};
}

// Moderation authority is a world permission (owner implicit); scene visitors cannot
// hold it. Requires the world row and active/current actor access at database time.
Result<void> require_scene_moderator_access(PgConn& conn, const scene::SceneKey& key,
                                           PrincipalId actor, UnixMillis now) {
    return require_scene_world_access(conn, world::WorldKey{key.tenant, key.world}, actor,
                                      now, world::perm_moderate_scenes);
}

struct SceneParticipantRow {
    bool present{};
    CommandId join_command;
    std::int64_t join_digest_version{};
    ContentId join_digest_hash;
    std::int64_t joined_at_ms{};
    std::optional<CommandId> left_command;
    std::optional<std::int64_t> left_digest_version;
    std::optional<ContentId> left_digest_hash;
    std::optional<std::int64_t> left_at_ms;
    std::int64_t updated_at_ms{};
};

Result<std::optional<SceneParticipantRow>> read_scene_participant(
    PgConn& conn, const scene::SceneKey& key, PrincipalId principal, bool for_update) {
    std::string sql =
        "SELECT state::text, join_command_id, join_digest_version, join_digest_hash, "
        "joined_at_ms, left_command_id, left_digest_version, left_digest_hash, left_at_ms, "
        "updated_at_ms FROM oly_cell.scene_participants "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND principal_id = $4";
    if (for_update) sql += " FOR UPDATE";
    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    params.add_id(key.scene);
    params.add_id(principal);
    auto row = exec_params(conn, sql.c_str(), params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) == 0) return std::optional<SceneParticipantRow>{};
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "duplicate scene participant row"));
    }
    const PGresult* r = row->get();
    const std::string state = text_at(r, 0, 0);
    auto join_command = id_at<CommandId>(r, 0, 1);
    auto join_digest_version = i64_at(r, 0, 2);
    auto join_digest_hash = content_at(r, 0, 3);
    auto joined_at = i64_at(r, 0, 4);
    auto updated_at = i64_at(r, 0, 9);
    if (!join_command) return unexpected(join_command.error());
    if (!join_digest_version) return unexpected(join_digest_version.error());
    if (!join_digest_hash) return unexpected(join_digest_hash.error());
    if (!joined_at) return unexpected(joined_at.error());
    if (!updated_at) return unexpected(updated_at.error());
    if ((state != "present" && state != "left") || join_command->is_nil() ||
        *join_digest_version <= 0 || join_digest_hash->is_nil() || *joined_at < 0 ||
        *updated_at < 0) {
        return unexpected(err("cell.storage_corrupt", "invalid scene participant row"));
    }
    SceneParticipantRow out;
    out.present = state == "present";
    out.join_command = *join_command;
    out.join_digest_version = *join_digest_version;
    out.join_digest_hash = *join_digest_hash;
    out.joined_at_ms = *joined_at;
    out.updated_at_ms = *updated_at;
    if (out.present) {
        for (int col = 5; col <= 8; ++col) {
            if (!PQgetisnull(r, 0, col)) {
                return unexpected(err("cell.storage_corrupt",
                                      "present scene participant has leave evidence"));
            }
        }
    } else {
        if (PQgetisnull(r, 0, 5) || PQgetisnull(r, 0, 6) || PQgetisnull(r, 0, 7) ||
            PQgetisnull(r, 0, 8)) {
            return unexpected(err("cell.storage_corrupt",
                                  "left scene participant lacks leave evidence"));
        }
        auto left_command = id_at<CommandId>(r, 0, 5);
        auto left_digest_version = i64_at(r, 0, 6);
        auto left_digest_hash = content_at(r, 0, 7);
        auto left_at = i64_at(r, 0, 8);
        if (!left_command) return unexpected(left_command.error());
        if (!left_digest_version) return unexpected(left_digest_version.error());
        if (!left_digest_hash) return unexpected(left_digest_hash.error());
        if (!left_at) return unexpected(left_at.error());
        if (left_command->is_nil() || *left_digest_version <= 0 ||
            left_digest_hash->is_nil() || *left_at < *joined_at ||
            *updated_at < *left_at) {
            return unexpected(err("cell.storage_corrupt", "invalid scene participant row"));
        }
        out.left_command = *left_command;
        out.left_digest_version = *left_digest_version;
        out.left_digest_hash = *left_digest_hash;
        out.left_at_ms = *left_at;
    }
    return std::optional<SceneParticipantRow>{std::move(out)};
}

struct ScenePresenceRow {
    std::uint64_t generation{};
    std::int64_t last_heartbeat_ms{};
    std::int64_t expires_at_ms{};
    std::optional<CommandId> last_heartbeat_command;
    std::optional<std::int64_t> last_heartbeat_digest_version;
    std::optional<ContentId> last_heartbeat_digest_hash;
};

Result<std::optional<ScenePresenceRow>> read_scene_presence(
    PgConn& conn, const scene::SceneKey& key, PrincipalId principal, bool for_update) {
    std::string sql =
        "SELECT generation, last_heartbeat_ms, expires_at_ms, last_heartbeat_command_id, "
        "last_heartbeat_digest_version, last_heartbeat_digest_hash "
        "FROM oly_cell.scene_presence "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND principal_id = $4";
    if (for_update) sql += " FOR UPDATE";
    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    params.add_id(key.scene);
    params.add_id(principal);
    auto row = exec_params(conn, sql.c_str(), params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) == 0) return std::optional<ScenePresenceRow>{};
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "duplicate scene presence row"));
    }
    const PGresult* r = row->get();
    auto generation = i64_at(r, 0, 0);
    auto last_heartbeat = i64_at(r, 0, 1);
    auto expires = i64_at(r, 0, 2);
    if (!generation) return unexpected(generation.error());
    if (!last_heartbeat) return unexpected(last_heartbeat.error());
    if (!expires) return unexpected(expires.error());
    if (*generation <= 0 || *last_heartbeat < 0 || *expires <= *last_heartbeat) {
        return unexpected(err("cell.storage_corrupt", "invalid scene presence row"));
    }
    ScenePresenceRow out;
    out.generation = static_cast<std::uint64_t>(*generation);
    out.last_heartbeat_ms = *last_heartbeat;
    out.expires_at_ms = *expires;
    const bool null_command = PQgetisnull(r, 0, 3);
    const bool null_version = PQgetisnull(r, 0, 4);
    const bool null_hash = PQgetisnull(r, 0, 5);
    if (!(null_command && null_version && null_hash)) {
        if (null_command || null_version || null_hash) {
            return unexpected(err("cell.storage_corrupt",
                                  "partial scene heartbeat replay evidence"));
        }
        auto command_id = id_at<CommandId>(r, 0, 3);
        auto digest_version = i64_at(r, 0, 4);
        auto digest_hash = content_at(r, 0, 5);
        if (!command_id) return unexpected(command_id.error());
        if (!digest_version) return unexpected(digest_version.error());
        if (!digest_hash) return unexpected(digest_hash.error());
        if (command_id->is_nil() || *digest_version <= 0 || digest_hash->is_nil()) {
            return unexpected(err("cell.storage_corrupt",
                                  "invalid scene heartbeat replay evidence"));
        }
        out.last_heartbeat_command = *command_id;
        out.last_heartbeat_digest_version = *digest_version;
        out.last_heartbeat_digest_hash = *digest_hash;
    }
    return std::optional<ScenePresenceRow>{std::move(out)};
}

Result<std::int64_t> scene_lease_expiry(std::int64_t now, std::int64_t ttl_ms) {
    if (now < 0 || ttl_ms <= 0 ||
        now > std::numeric_limits<std::int64_t>::max() - ttl_ms) {
        return unexpected(err("scene.invalid_lease_ttl"));
    }
    return now + ttl_ms;
}

const char* world_head_lifecycle_text(Lifecycle lifecycle) {
    // A frozen world keeps the control stream ACTIVE so lifecycle mutations can still be
    // admitted; the world row remains authoritative for frozen/active semantics.
    return lifecycle == Lifecycle::archived ? "archived" : "active";
}

Result<StreamKey> validate_world_create_request(const world::WorldCreateRequest& request) {
    auto shape = validate_identity_shape(request.identity);
    if (!shape) return unexpected(shape.error());
    if (request.key.tenant.is_nil() || request.key.world.is_nil()) {
        return unexpected(err("world.invalid_world"));
    }
    if (request.digest.version != request_digest_version || request.digest.hash.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid request digest"));
    }
    const StreamKey stream{request.key.tenant, world::world_stream_id(request.key.world)};
    if (request.identity.key.resource != stream) {
        return unexpected(err("cell.invalid_command",
                              "command identity scope does not match world control stream"));
    }
    if (request.creator.is_nil() || request.identity.key.principal != request.creator) {
        return unexpected(err("cell.invalid_command",
                              "world creator must equal the command principal"));
    }
    if (request.owner_cell.is_nil() || request.owner_epoch.value <= 0) {
        return unexpected(err("cell.invalid_genesis", "invalid world partition owner"));
    }
    if (request.canon.size() > world::max_world_canon_bytes) {
        return unexpected(err("world.canon_too_large", "world canon exceeds 4 MiB"));
    }
    if (request.canon_schema == 0 ||
        request.canon_schema >
            static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
        return unexpected(err("world.invalid_canon_schema", "invalid world canon schema"));
    }
    switch (request.lifecycle) {
    case Lifecycle::active:
        break;
    case Lifecycle::frozen:
    case Lifecycle::archived:
        return unexpected(err("world.lifecycle_denied", "a world must be created active"));
    default:
        return unexpected(err("world.lifecycle_denied", "invalid world lifecycle"));
    }
    if (request.fact_event.is_nil()) {
        return unexpected(err("cell.invalid_fact", "world creation event id is nil"));
    }
    if (request.canonical_input.size() > max_canonical_input_bytes) {
        return unexpected(err("cell.commit_too_large", "canonical input exceeds 1 MiB"));
    }
    if (request.retain_until.value < 0) {
        return unexpected(err("cell.invalid_genesis", "negative retain_until"));
    }
    return stream;
}

Result<void> validate_world_mutation_shape(const world::WorldMutation& mutation) {
    if (const auto* publish = std::get_if<world::PublishRoleMutation>(&mutation)) {
        if (publish->policy.revision != 0) {
            return unexpected(err("world.invalid_role_revision",
                                  "role revision is assigned by the store"));
        }
        world::RolePolicy policy = publish->policy;
        policy.revision = 1;
        auto valid = world::validate_role_policy(policy);
        if (!valid) return unexpected(valid.error());
        return {};
    }
    if (const auto* issue = std::get_if<world::IssueGrantMutation>(&mutation)) {
        if (issue->grant_id.is_nil()) return unexpected(err("world.grant_id_nil"));
        if (issue->principal.is_nil()) return unexpected(err("world.invalid_grant"));
        if (!world::valid_role_name(issue->role_name)) {
            return unexpected(err("world.invalid_role_name"));
        }
        if (!world::is_known_world_permission_mask(issue->extra_permissions)) {
            return unexpected(err("world.invalid_grant_permissions"));
        }
        if (issue->role_revision >
            static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
            return unexpected(err("world.invalid_role_revision"));
        }
        if (issue->expires_at && issue->expires_at->value < 0) {
            return unexpected(err("world.invalid_grant_expiry"));
        }
        return {};
    }
    if (const auto* revoke = std::get_if<world::RevokeGrantMutation>(&mutation)) {
        if (revoke->grant_id.is_nil()) return unexpected(err("world.invalid_grant"));
        return {};
    }
    if (const auto* add = std::get_if<world::AddOwnerMutation>(&mutation)) {
        if (add->principal.is_nil()) return unexpected(err("world.invalid_principal"));
        return {};
    }
    if (const auto* remove = std::get_if<world::RemoveOwnerMutation>(&mutation)) {
        if (remove->principal.is_nil()) return unexpected(err("world.invalid_principal"));
        return {};
    }
    if (const auto* set = std::get_if<world::SetLifecycleMutation>(&mutation)) {
        switch (set->lifecycle) {
        case Lifecycle::active:
        case Lifecycle::frozen:
        case Lifecycle::archived:
            return {};
        }
        return unexpected(err("world.invalid_lifecycle"));
    }
    if (const auto* create = std::get_if<world::CreateSceneMutation>(&mutation)) {
        if (create->scene.is_nil()) return unexpected(err("scene.invalid_scene"));
        if (!scene::valid_scene_title(create->title)) {
            return unexpected(err("scene.invalid_title"));
        }
        if (!scene::valid_scene_capacity(create->capacity)) {
            return unexpected(err("scene.invalid_capacity"));
        }
        return {};
    }
    if (const auto* update = std::get_if<world::UpdateSceneMutation>(&mutation)) {
        if (update->scene.is_nil()) return unexpected(err("scene.invalid_scene"));
        if (!scene::valid_scene_title(update->title)) {
            return unexpected(err("scene.invalid_title"));
        }
        if (!scene::valid_scene_capacity(update->capacity)) {
            return unexpected(err("scene.invalid_capacity"));
        }
        if (update->expected_revision == 0 ||
            update->expected_revision >
                static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return unexpected(err("scene.invalid_revision"));
        }
        return {};
    }
    if (const auto* lifecycle = std::get_if<world::SetSceneLifecycleMutation>(&mutation)) {
        if (lifecycle->scene.is_nil()) return unexpected(err("scene.invalid_scene"));
        switch (lifecycle->lifecycle) {
        case Lifecycle::active:
        case Lifecycle::frozen:
        case Lifecycle::archived:
            return {};
        }
        return unexpected(err("scene.invalid_lifecycle"));
    }
    if (const auto* grant = std::get_if<world::IssueSceneVisitorMutation>(&mutation)) {
        if (grant->grant.is_nil() || grant->scene.is_nil() ||
            grant->principal.is_nil()) {
            return unexpected(err("scene.invalid_visitor"));
        }
        if (!scene::valid_scene_permission_mask(grant->permissions)) {
            return unexpected(err("scene.invalid_visitor_permissions"));
        }
        if (grant->expires_at && grant->expires_at->value < 0) {
            return unexpected(err("scene.invalid_visitor_expiry"));
        }
        return {};
    }
    if (const auto* revoke = std::get_if<world::RevokeSceneVisitorMutation>(&mutation)) {
        if (revoke->grant.is_nil() || revoke->scene.is_nil()) {
            return unexpected(err("scene.invalid_visitor"));
        }
        return {};
    }
    return unexpected(err("world.invalid_mutation"));
}

world::WorldEffectKind expected_world_effect_kind(const world::WorldMutation& mutation) {
    return std::visit(
        [](const auto& value) -> world::WorldEffectKind {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, world::PublishRoleMutation>) {
                return world::WorldEffectKind::role_published;
            } else if constexpr (std::is_same_v<T, world::IssueGrantMutation>) {
                return world::WorldEffectKind::grant_issued;
            } else if constexpr (std::is_same_v<T, world::RevokeGrantMutation>) {
                return world::WorldEffectKind::grant_revoked;
            } else if constexpr (std::is_same_v<T, world::AddOwnerMutation>) {
                return world::WorldEffectKind::owner_added;
            } else if constexpr (std::is_same_v<T, world::RemoveOwnerMutation>) {
                return world::WorldEffectKind::owner_removed;
            } else if constexpr (std::is_same_v<T, world::CreateSceneMutation>) {
                return world::WorldEffectKind::scene_created;
            } else if constexpr (std::is_same_v<T, world::UpdateSceneMutation>) {
                return world::WorldEffectKind::scene_updated;
            } else if constexpr (std::is_same_v<T, world::SetSceneLifecycleMutation>) {
                return world::WorldEffectKind::scene_lifecycle_changed;
            } else if constexpr (std::is_same_v<T, world::IssueSceneVisitorMutation>) {
                return world::WorldEffectKind::scene_visitor_granted;
            } else if constexpr (std::is_same_v<T, world::RevokeSceneVisitorMutation>) {
                return world::WorldEffectKind::scene_visitor_revoked;
            } else {
                return world::WorldEffectKind::lifecycle_changed;
            }
        },
        mutation);
}

Result<StreamKey> validate_world_commit_request(const world::WorldCommitRequest& request) {
    auto shape = validate_identity_shape(request.identity);
    if (!shape) return unexpected(shape.error());
    if (request.digest.version != request_digest_version || request.digest.hash.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid request digest"));
    }
    const StreamKey stream = request.identity.key.resource;
    const auto& guard = request.guard;
    if (guard.partition != partition_for(stream) || guard.epoch.value <= 0 ||
        guard.expected.head.value < 0 || guard.expected.state.value < 0 ||
        guard.expected.policy.value < 0 || guard.expected.acl.value < 0) {
        return unexpected(err("cell.invalid_commit", "invalid world commit guard"));
    }
    const world::PermissionMask required = world::required_world_permission(request.mutation);
    if (required == 0 || guard.required_permissions != required) {
        return unexpected(err("cell.invalid_commit",
                              "world commit permission guard must equal mutation permission"));
    }
    if (request.fact_event.is_nil()) {
        return unexpected(err("cell.invalid_fact", "world event id is nil"));
    }
    if (request.retain_until.value < 0) {
        return unexpected(err("cell.invalid_commit", "negative retain_until"));
    }
    auto mutation_shape = validate_world_mutation_shape(request.mutation);
    if (!mutation_shape) return unexpected(mutation_shape.error());
    return stream;
}

Result<world::PermissionMask> require_world_read_access(PgConn& conn, const world::WorldKey& key,
                                                       PrincipalId reader, UnixMillis now) {
    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    auto row = exec_params(conn,
        "SELECT partition_id FROM oly_cell.worlds WHERE tenant_id = $1 AND world_id = $2", params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) == 0) return unexpected(err("world.not_found"));
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "duplicate world row"));
    }
    auto partition = i64_at(row->get(), 0, 0);
    if (!partition) return unexpected(partition.error());
    if (*partition != static_cast<std::int64_t>(partition_for(world_control_stream(key)).value)) {
        return unexpected(err("cell.storage_corrupt", "world partition binding mismatch"));
    }
    auto access = read_world_actor_access(conn, key, reader, now);
    if (!access) return unexpected(access.error());
    if (!world::has_world_permission(access->effective, world::perm_read_world)) {
        return unexpected(err("world.permission_denied"));
    }
    return access->effective;
}

struct ResolvedRole {
    std::uint32_t revision{};
    world::PermissionMask permissions{};
    std::uint8_t max_delegation_depth{};
};

Result<ResolvedRole> resolve_world_role(PgConn& conn, const world::WorldKey& key,
                                        const std::string& name,
                                        std::uint32_t requested_revision) {
    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    params.add(name);
    const char* sql = nullptr;
    if (requested_revision == 0) {
        sql = "SELECT revision, permissions, max_delegation_depth FROM oly_cell.world_roles "
              "WHERE tenant_id = $1 AND world_id = $2 AND role_name = $3 "
              "ORDER BY revision DESC LIMIT 1";
    } else {
        params.add_i64(static_cast<std::int64_t>(requested_revision));
        sql = "SELECT revision, permissions, max_delegation_depth FROM oly_cell.world_roles "
              "WHERE tenant_id = $1 AND world_id = $2 AND role_name = $3 AND revision = $4";
    }
    auto row = exec_params(conn, sql, params);
    if (!row) return unexpected(row.error());
    if (PQntuples(*row) == 0) return unexpected(err("world.role_not_found"));
    if (PQntuples(*row) != 1) {
        return unexpected(err("cell.storage_corrupt", "duplicate world role revision"));
    }
    auto revision = i64_at(row->get(), 0, 0);
    auto permissions = i64_at(row->get(), 0, 1);
    auto depth = i64_at(row->get(), 0, 2);
    if (!revision) return unexpected(revision.error());
    if (!permissions) return unexpected(permissions.error());
    if (!depth) return unexpected(depth.error());
    if (*revision <= 0 ||
        *revision > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) ||
        *permissions <= 0 ||
        !world::valid_world_permission_mask(
            static_cast<world::PermissionMask>(*permissions)) ||
        *depth < 0 ||
        *depth > static_cast<std::int64_t>(world::max_world_delegation_depth)) {
        return unexpected(err("cell.storage_corrupt", "invalid world role row"));
    }
    return ResolvedRole{static_cast<std::uint32_t>(*revision),
                        static_cast<world::PermissionMask>(*permissions),
                        static_cast<std::uint8_t>(*depth)};
}

Result<void> insert_world_fact(PgConn& conn, const StreamKey& stream, EventId event_id,
                               std::int64_t seq, const CommandIdentity& identity,
                               const std::string& kind, const std::vector<std::byte>& payload) {
    Params params;
    params.add_id(stream.tenant);
    params.add_id(stream.stream);
    params.add_i64(seq);
    params.add_id(event_id);
    params.add_id(identity.key.principal);
    params.add(identity.key.action);
    params.add_id(identity.key.command);
    params.add_i32(1);
    params.add(kind);
    params.add_null();
    params.add_bytes(payload);
    auto inserted = exec_params(conn, kFactInsertSql, params);
    if (!inserted) return unexpected(inserted.error());
    return {};
}

Result<void> upsert_world_acl(PgConn& conn, const world::WorldKey& key, PrincipalId principal,
                              world::PermissionMask permissions, std::int64_t revision) {
    Params params;
    params.add_id(key.tenant);
    params.add_id(world::world_stream_id(key.world));
    params.add_id(principal);
    params.add_i64(static_cast<std::int64_t>(permissions));
    params.add_i64(revision);
    auto acl = exec_params(conn, kAclUpsertSql, params);
    if (!acl) return unexpected(acl.error());
    return {};
}

} // namespace

world::WorldCreateOutcome PostgresCellStore::world_create(const world::WorldCreateRequest& request) {
    auto validated = validate_world_create_request(request);
    if (!validated) return NotCommitted{validated.error()};

    const StreamKey stream = *validated;
    const CommandIdentity& identity = request.identity;
    const auto& key = identity.key;

    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> world::WorldCreateOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> world::WorldCreateOutcome {
        return UnknownCommit{key, std::move(error)};
    };

    auto schema = require_world_schema(conn);
    if (!schema) return reject(schema.error());

    const PartitionId partition = partition_for(stream);
    const std::int32_t partition_id = static_cast<std::int32_t>(partition.value);

    Params partition_params;
    partition_params.add_i32(partition_id);
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    auto owner_cell = id_at<CellId>(owner->get(), 0, 0);
    auto epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!owner_cell) return reject(owner_cell.error());
    if (!epoch) return reject(epoch.error());
    if (!phase) return reject(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *epoch != request.owner_epoch.value ||
        *owner_cell != request.owner_cell) {
        return reject(err("cell.stale_owner"));
    }

    Params stream_params;
    stream_params.add_id(stream.tenant);
    stream_params.add_id(stream.stream);
    auto head = exec_params(conn, kStreamLockSql, stream_params);
    if (!head) return reject(head.error());
    if (PQntuples(*head) > 1) return reject(err("cell.storage_corrupt", "duplicate stream head"));
    const bool stream_exists = PQntuples(*head) == 1;

    Params receipt_params;
    receipt_params.add_id(key.resource.tenant);
    receipt_params.add_id(key.principal);
    receipt_params.add_id(key.resource.stream);
    receipt_params.add(key.action);
    receipt_params.add_id(key.command);
    const std::string receipt_query = receipt_select_sql(true);
    auto existing = exec_params(conn, receipt_query.c_str(), receipt_params);
    if (!existing) return reject(existing.error());
    if (PQntuples(*existing) > 1) return reject(err("cell.storage_corrupt", "duplicate receipt"));
    const bool receipt_exists = PQntuples(*existing) == 1;

    if (stream_exists) {
        if (!receipt_exists) return reject(err("cell.stream_exists"));
        auto row = receipt_from_row(existing->get(), 0);
        if (!row) return reject(row.error());
        auto retry = validate_retry(row->receipt, identity, request.digest);
        if (!retry) return reject(retry.error());
        if (row->receipt.state != CommandState::committed) {
            return reject(err("cell.genesis_pending", "world creation receipt is not terminal"));
        }
        if (!row->receipt.result_version) {
            return reject(err("cell.storage_corrupt", "world creation receipt lacks result version"));
        }
        Params world_params;
        world_params.add_id(request.key.tenant);
        world_params.add_id(request.key.world);
        world_params.add_i32(partition_id);
        auto world_row = exec_params(conn,
            "SELECT 1 FROM oly_cell.worlds WHERE tenant_id = $1 AND world_id = $2 "
            "AND partition_id = $3", world_params);
        if (!world_row) return reject(world_row.error());
        if (PQntuples(*world_row) != 1) {
            return reject(err("cell.storage_corrupt", "world row missing for replayed creation"));
        }
        auto evidence =
            collect_evidence(conn, lease->connection().instance, static_cast<std::uint64_t>(*epoch));
        if (!evidence) return reject(evidence.error());
        auto attempt = try_commit(conn);
        if (attempt.drop_connection) lease->drop_connection();
        if (attempt.observation == PgCommitObservation::confirmed) {
            world::WorldCreated result;
            result.key = request.key;
            result.version = *row->receipt.result_version;
            result.receipt = std::move(row->receipt);
            result.evidence = std::move(*evidence);
            result.replayed = true;
            return result;
        }
        if (attempt.observation == PgCommitObservation::not_committed) {
            return NotCommitted{std::move(attempt.error)};
        }
        return unknown(std::move(attempt.error));
    }
    if (receipt_exists) {
        return reject(err("cell.storage_corrupt", "world creation receipt exists without stream head"));
    }

    auto window = check_issuer_window(conn, identity);
    if (!window) return reject(window.error());
    auto now = read_db_wall_ms(conn);
    if (!now) return reject(now.error());
    const ContentId canon_digest = sha256(request.canon);

    world::WorldEvent created_event;
    created_event.kind = world::WorldEventKind::world_created;
    created_event.canon_schema = request.canon_schema;
    created_event.canon_digest = canon_digest;
    created_event.actor = request.creator;
    created_event.at = UnixMillis{*now};
    auto event_payload = world::encode_world_event(created_event);
    if (!event_payload) return reject(event_payload.error());

    const std::vector<std::byte> empty_state;
    Params head_insert;
    head_insert.add_id(stream.tenant);
    head_insert.add_id(stream.stream);
    head_insert.add_i32(partition_id);
    head_insert.add_i64(0); // empty current_state => state_revision 0
    head_insert.add_i32(1); // stream state_schema; world canon_schema lives in worlds
    head_insert.add_bytes(empty_state);
    auto head_written = exec_params(conn, kStreamHeadGenesisInsertSql, head_insert);
    if (!head_written) {
        if (head_written.error().message.find("stream_heads_pkey") != std::string::npos) {
            return reject(err("cell.stream_exists"));
        }
        return reject(head_written.error());
    }

    Params world_insert;
    world_insert.add_id(request.key.tenant);
    world_insert.add_id(request.key.world);
    world_insert.add_i32(partition_id);
    world_insert.add_bytes(request.canon);
    world_insert.add_i32(static_cast<std::int32_t>(request.canon_schema));
    world_insert.add_content(canon_digest);
    world_insert.add(text_of(request.lifecycle));
    world_insert.add_i64(*now);
    world_insert.add_id(request.creator);
    auto world_written = exec_params(conn,
        "INSERT INTO oly_cell.worlds (tenant_id, world_id, partition_id, canon, canon_schema, "
        "canon_digest, lifecycle, created_at_ms, created_by) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7::oly_cell.lifecycle, $8, $9)", world_insert);
    if (!world_written) return reject(world_written.error());

    Params owner_insert;
    owner_insert.add_id(request.key.tenant);
    owner_insert.add_id(request.key.world);
    owner_insert.add_id(request.creator);
    owner_insert.add_id(request.creator);
    owner_insert.add_i64(*now);
    auto owner_written = exec_params(conn,
        "INSERT INTO oly_cell.world_owners (tenant_id, world_id, principal_id, granted_by, "
        "created_at_ms) VALUES ($1, $2, $3, $4, $5)", owner_insert);
    if (!owner_written) return reject(owner_written.error());

    Params acl_params;
    acl_params.add_id(stream.tenant);
    acl_params.add_id(stream.stream);
    acl_params.add_id(request.creator);
    acl_params.add_i64(static_cast<std::int64_t>(world::all_world_permissions));
    auto acl_inserted = exec_params(conn, kAclGenesisInsertSql, acl_params);
    if (!acl_inserted) return reject(acl_inserted.error());

    auto fact_inserted = insert_world_fact(conn, stream, request.fact_event, 1, identity,
                                           "world.created", *event_payload);
    if (!fact_inserted) return reject(fact_inserted.error());

    Params head_bump;
    head_bump.add_id(stream.tenant);
    head_bump.add_id(stream.stream);
    auto bumped = exec_params(conn, kGenesisHeadBumpSql, head_bump);
    if (!bumped) return reject(bumped.error());
    if (PQntuples(*bumped) != 1) return reject(err("cell.stream_missing"));

    Params insert_params;
    insert_params.add_id(key.resource.tenant);
    insert_params.add_id(key.principal);
    insert_params.add_id(key.resource.stream);
    insert_params.add(key.action);
    insert_params.add_id(key.command);
    insert_params.add_i32(partition_id);
    insert_params.add_i64(static_cast<std::int64_t>(identity.format));
    insert_params.add_i64(identity.issuer_generation.value);
    insert_params.add_i64(identity.issued_at.value);
    insert_params.add_i64(identity.admission_until.value);
    insert_params.add_content(identity.authentication);
    insert_params.add_i64(static_cast<std::int64_t>(request.digest.version));
    insert_params.add_content(request.digest.hash);
    insert_params.add_null(); // No execution deadline for synchronous world genesis.
    auto receipt_inserted = exec_params(conn, kReceiptInsertSql, insert_params);
    if (!receipt_inserted) return reject(receipt_inserted.error());
    if (PQntuples(*receipt_inserted) != 1) {
        return reject(err("cell.storage_error", "receipt insert returned no row"));
    }
    auto accepted_at = i64_at(receipt_inserted->get(), 0, 0);
    if (!accepted_at) return reject(accepted_at.error());

    Params inbox_params;
    inbox_params.add_id(key.resource.tenant);
    inbox_params.add_id(key.principal);
    inbox_params.add_id(key.resource.stream);
    inbox_params.add(key.action);
    inbox_params.add_id(key.command);
    inbox_params.add_bytes(request.canonical_input);
    auto inbox = exec_params(conn, kInboxInsertSql, inbox_params);
    if (!inbox) return reject(inbox.error());

    // The synchronous-genesis SQL trigger only recognizes result_code='stream.created'.
    // World genesis uses result_code='world.created', so perform the same accepted ->
    // committed steps explicitly inside this transaction.
    Params receipt_update;
    receipt_update.add_id(key.resource.tenant);
    receipt_update.add_id(key.principal);
    receipt_update.add_id(key.resource.stream);
    receipt_update.add(key.action);
    receipt_update.add_id(key.command);
    receipt_update.add("committed");
    receipt_update.add_i64(request.retain_until.value);
    receipt_update.add_i64(1);
    receipt_update.add_i64(0);
    receipt_update.add_i64(0);
    receipt_update.add_i64(1);
    receipt_update.add("world.created");
    receipt_update.add_bytes(empty_state);
    auto terminalized = exec_params(conn, kReceiptUpdateSql, receipt_update);
    if (!terminalized) return reject(terminalized.error());
    if (PQntuples(*terminalized) != 1) return reject(err("cell.receipt_missing"));
    auto terminal_at = i64_at(terminalized->get(), 0, 0);
    if (!terminal_at) return reject(terminal_at.error());

    Params inbox_update;
    inbox_update.add_id(key.resource.tenant);
    inbox_update.add_id(key.principal);
    inbox_update.add_id(key.resource.stream);
    inbox_update.add(key.action);
    inbox_update.add_id(key.command);
    inbox_update.add("committed");
    auto inbox_terminal = exec_params(conn, kInboxUpdateSql, inbox_update);
    if (!inbox_terminal) return reject(inbox_terminal.error());
    if (PQntuples(*inbox_terminal) != 1) return reject(err("cell.inbox_missing"));

    auto evidence =
        collect_evidence(conn, lease->connection().instance, static_cast<std::uint64_t>(*epoch));
    if (!evidence) return reject(evidence.error());
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }

    world::WorldCreated result;
    result.key = request.key;
    result.version = StreamVersion{Sequence{1}, Revision{0}, Revision{0}, Revision{1}};
    result.receipt.identity = identity;
    result.receipt.digest = request.digest;
    result.receipt.state = CommandState::committed;
    result.receipt.accepted_at = UnixMillis{*accepted_at};
    result.receipt.terminal_at = UnixMillis{*terminal_at};
    result.receipt.retain_until = request.retain_until;
    result.receipt.result_version = result.version;
    result.receipt.result_code = "world.created";
    result.receipt.reconciliation_pending = false;
    result.evidence = std::move(*evidence);
    result.replayed = false;
    return result;
}

world::WorldCommandOutcome PostgresCellStore::world_commit(const world::WorldCommitRequest& request) {
    auto validated = validate_world_commit_request(request);
    if (!validated) return NotCommitted{validated.error()};

    const StreamKey stream = *validated;
    const world::WorldKey world_key{stream.tenant, world::world_id_from_stream(stream.stream)};
    const CommandIdentity& identity = request.identity;
    const auto& key = identity.key;

    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> world::WorldCommandOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> world::WorldCommandOutcome {
        return UnknownCommit{key, std::move(error)};
    };

    auto schema = require_world_schema(conn);
    if (!schema) return reject(schema.error());
    if (is_scene_mutation(request.mutation)) {
        auto scene_schema = require_scene_schema(conn);
        if (!scene_schema) return reject(scene_schema.error());
    }

    const PartitionId partition = partition_for(stream);
    const std::int32_t partition_id = static_cast<std::int32_t>(partition.value);

    Params partition_params;
    partition_params.add_i32(partition_id);
    auto owner = exec_params(conn, kPartitionLockSql, partition_params);
    if (!owner) return reject(owner.error());
    if (PQntuples(*owner) != 1) return reject(err("cell.partition_missing"));
    auto epoch = i64_at(owner->get(), 0, 1);
    auto phase = partition_phase_from(text_at(owner->get(), 0, 2));
    if (!epoch) return reject(epoch.error());
    if (!phase) return reject(err("cell.storage_corrupt", "unknown partition phase"));
    if (*phase != PartitionPhase::active || *epoch != request.guard.epoch.value) {
        return reject(err("cell.stale_owner"));
    }

    Params stream_params;
    stream_params.add_id(stream.tenant);
    stream_params.add_id(stream.stream);
    auto head = exec_params(conn, kStreamLockSql, stream_params);
    if (!head) return reject(head.error());
    if (PQntuples(*head) != 1) return reject(err("cell.stream_missing"));
    auto head_seq = i64_at(head->get(), 0, 0);
    auto state_rev = i64_at(head->get(), 0, 1);
    auto policy_rev = i64_at(head->get(), 0, 2);
    auto acl_rev = i64_at(head->get(), 0, 3);
    auto head_lifecycle = lifecycle_from(text_at(head->get(), 0, 4));
    auto old_state = bytea_at(head->get(), 0, 5);
    if (!head_seq) return reject(head_seq.error());
    if (!state_rev) return reject(state_rev.error());
    if (!policy_rev) return reject(policy_rev.error());
    if (!acl_rev) return reject(acl_rev.error());
    if (!head_lifecycle) return reject(err("cell.storage_corrupt", "unknown stream lifecycle"));
    if (!old_state) return reject(old_state.error());
    if (*head_seq < 0 || *state_rev < 0 || *policy_rev < 0 || *acl_rev < 0) {
        return reject(err("cell.storage_corrupt", "negative stream head counters"));
    }

    Params world_params;
    world_params.add_id(world_key.tenant);
    world_params.add_id(world_key.world);
    auto world_row = exec_params(conn, kWorldRowLockSql, world_params);
    if (!world_row) return reject(world_row.error());
    if (PQntuples(*world_row) == 0) return reject(err("world.not_found"));
    if (PQntuples(*world_row) != 1) {
        return reject(err("cell.storage_corrupt", "duplicate world row"));
    }
    auto world_lifecycle = lifecycle_from(text_at(world_row->get(), 0, 0));
    auto world_partition = i64_at(world_row->get(), 0, 1);
    if (!world_lifecycle) return reject(err("cell.storage_corrupt", "unknown world lifecycle"));
    if (!world_partition) return reject(world_partition.error());
    if (*world_partition != static_cast<std::int64_t>(partition.value)) {
        return reject(err("cell.storage_corrupt", "world partition binding mismatch"));
    }
    const Lifecycle expected_head_lifecycle =
        *world_lifecycle == Lifecycle::archived ? Lifecycle::archived : Lifecycle::active;
    if (*head_lifecycle != expected_head_lifecycle) {
        return reject(err("cell.storage_corrupt", "world and control stream lifecycle disagree"));
    }

    Params receipt_params;
    receipt_params.add_id(key.resource.tenant);
    receipt_params.add_id(key.principal);
    receipt_params.add_id(key.resource.stream);
    receipt_params.add(key.action);
    receipt_params.add_id(key.command);
    const std::string receipt_query = receipt_select_sql(true);
    auto existing = exec_params(conn, receipt_query.c_str(), receipt_params);
    if (!existing) return reject(existing.error());
    if (PQntuples(*existing) == 0) return reject(err("cell.receipt_missing"));
    if (PQntuples(*existing) != 1) return reject(err("cell.storage_corrupt", "duplicate receipt"));
    auto row = receipt_from_row(existing->get(), 0);
    if (!row) return reject(row.error());
    auto retry = validate_retry(row->receipt, identity, request.digest);
    if (!retry) return reject(retry.error());

    // Existing terminal receipts replay before version/lifecycle/permission rechecks.
    if (is_terminal(row->receipt.state)) {
        if (row->receipt.state != CommandState::committed) {
            return reject(err("cell.command_terminal", "world command receipt is non-committed"));
        }
        if (!row->receipt.result_version) {
            return reject(err("cell.storage_corrupt", "world receipt lacks result version"));
        }
        if (row->receipt.result_version->head.value < 0 ||
            row->receipt.result_version->state.value < 0 ||
            row->receipt.result_version->policy.value < 0 ||
            row->receipt.result_version->acl.value < 0) {
            return reject(err("cell.storage_corrupt", "world receipt has negative result version"));
        }
        if (row->receipt.result.empty()) {
            return reject(err("cell.storage_corrupt", "world receipt lacks encoded effect"));
        }
        if (row->receipt.result_code != "world.committed") {
            return reject(err("cell.storage_corrupt", "world receipt result code is invalid"));
        }
        auto effect = world::decode_world_command_effect(row->receipt.result);
        if (!effect) {
            return reject(err("cell.storage_corrupt", "world receipt effect is invalid"));
        }
        if (effect->kind != expected_world_effect_kind(request.mutation)) {
            return reject(err("cell.storage_corrupt", "world receipt effect kind mismatches mutation"));
        }
        auto evidence =
            collect_evidence(conn, lease->connection().instance, static_cast<std::uint64_t>(*epoch));
        if (!evidence) return reject(evidence.error());
        auto attempt = try_commit(conn);
        if (attempt.drop_connection) lease->drop_connection();
        if (attempt.observation == PgCommitObservation::confirmed) {
            world::WorldCommandConfirmed result;
            result.version = *row->receipt.result_version;
            result.receipt = std::move(row->receipt);
            result.evidence = std::move(*evidence);
            result.replayed = true;
            result.effect = std::move(*effect);
            return result;
        }
        if (attempt.observation == PgCommitObservation::not_committed) {
            return NotCommitted{std::move(attempt.error)};
        }
        return unknown(std::move(attempt.error));
    }

    if (*head_seq != request.guard.expected.head.value ||
        *state_rev != request.guard.expected.state.value ||
        *policy_rev != request.guard.expected.policy.value ||
        *acl_rev != request.guard.expected.acl.value) {
        return reject(err("cell.version_conflict"));
    }

    auto now = read_db_wall_ms(conn);
    if (!now) return reject(now.error());

    const bool lifecycle_mutation =
        std::holds_alternative<world::SetLifecycleMutation>(request.mutation);
    Lifecycle next_world_lifecycle = *world_lifecycle;
    if (!lifecycle_mutation) {
        if (*world_lifecycle != Lifecycle::active) {
            return reject(err("world.lifecycle_denied"));
        }
    } else {
        const auto& set = std::get<world::SetLifecycleMutation>(request.mutation);
        if (*world_lifecycle == Lifecycle::archived) {
            return reject(err("world.lifecycle_denied"));
        }
        if (*world_lifecycle == set.lifecycle) {
            return reject(err("world.lifecycle_unchanged"));
        }
        if (!world::legal_world_lifecycle_transition(*world_lifecycle, set.lifecycle)) {
            return reject(err("world.lifecycle_denied"));
        }
        next_world_lifecycle = set.lifecycle;
    }

    auto access = read_world_actor_access(conn, world_key, key.principal, UnixMillis{*now});
    if (!access) return reject(access.error());
    const world::PermissionMask required = world::required_world_permission(request.mutation);
    if (!world::has_world_permission(access->effective, required)) {
        return reject(err("world.permission_denied"));
    }

    bool policy_changed = false;
    bool state_changed = false;
    bool acl_changed = false;
    std::set<PrincipalId> affected_principals;
    world::WorldEvent event;
    std::string fact_kind;
    world::WorldCommandEffect effect;

    if (const auto* publish = std::get_if<world::PublishRoleMutation>(&request.mutation)) {
        Params max_params;
        max_params.add_id(world_key.tenant);
        max_params.add_id(world_key.world);
        max_params.add(publish->policy.name);
        auto max_row = exec_params(conn,
            "SELECT COALESCE(MAX(revision), 0) + 1 FROM oly_cell.world_roles "
            "WHERE tenant_id = $1 AND world_id = $2 AND role_name = $3", max_params);
        if (!max_row) return reject(max_row.error());
        if (PQntuples(*max_row) != 1) {
            return reject(err("cell.storage_corrupt", "role revision query returned no row"));
        }
        auto next_revision = i64_at(max_row->get(), 0, 0);
        if (!next_revision) return reject(next_revision.error());
        if (*next_revision <= 0 ||
            *next_revision >
                static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max())) {
            return reject(err("world.role_revision_exhausted"));
        }
        world::RolePolicy policy = publish->policy;
        policy.revision = static_cast<std::uint32_t>(*next_revision);
        auto valid = world::validate_role_policy(policy);
        if (!valid) return reject(valid.error());

        Params insert;
        insert.add_id(world_key.tenant);
        insert.add_id(world_key.world);
        insert.add(policy.name);
        insert.add_i32(static_cast<std::int32_t>(policy.revision));
        insert.add_i64(static_cast<std::int64_t>(policy.permissions));
        insert.add_i32(static_cast<std::int32_t>(policy.max_delegation_depth));
        insert.add_i64(*now);
        insert.add_id(key.principal);
        auto inserted = exec_params(conn,
            "INSERT INTO oly_cell.world_roles (tenant_id, world_id, role_name, revision, "
            "permissions, max_delegation_depth, created_at_ms, created_by) "
            "VALUES ($1, $2, $3, $4, $5, $6, $7, $8)", insert);
        if (!inserted) return reject(inserted.error());

        event.kind = world::WorldEventKind::role_published;
        event.role = policy;
        event.actor = key.principal;
        event.at = UnixMillis{*now};
        fact_kind = "world.role.published";
        effect.kind = world::WorldEffectKind::role_published;
        effect.role_revision = policy.revision;
        effect.role_name = policy.name;
        effect.lifecycle = *world_lifecycle;
        policy_changed = true;
    } else if (const auto* issue = std::get_if<world::IssueGrantMutation>(&request.mutation)) {
        auto role = resolve_world_role(conn, world_key, issue->role_name, issue->role_revision);
        if (!role) return reject(role.error());
        const world::PermissionMask requested =
            world::combine_grant_permissions(role->permissions, issue->extra_permissions);
        if (requested == 0 || !world::valid_world_permission_mask(requested)) {
            return reject(err("world.invalid_grant_permissions"));
        }
        if (!world::has_world_permission(access->effective, requested)) {
            return reject(err("world.permission_denied"));
        }
        if (issue->expires_at && issue->expires_at->value <= *now) {
            return reject(err("world.invalid_grant_expiry"));
        }

        std::optional<world::GrantId> parent_id;
        std::uint8_t delegation_depth = 0;
        std::uint8_t remaining_delegation = 0;
        if (access->owner) {
            remaining_delegation = role->max_delegation_depth;
        } else {
            auto chosen = world::choose_authorizing_grant(access->candidates, requested,
                                                          UnixMillis{*now});
            if (!chosen) return reject(chosen.error());
            if (chosen->expires_at &&
                (!issue->expires_at || issue->expires_at->value > chosen->expires_at->value)) {
                return reject(err("world.invalid_grant_expiry"));
            }
            auto terms = world::validate_child_grant_terms(*chosen, issue->expires_at,
                                                           role->max_delegation_depth);
            if (!terms) return reject(terms.error());
            auto bounds = world::delegated_grant_bounds(*chosen, role->max_delegation_depth);
            if (!bounds) return reject(bounds.error());
            parent_id = chosen->id;
            delegation_depth = bounds->delegation_depth;
            remaining_delegation = bounds->remaining_delegation;
        }

        Params existing_params;
        existing_params.add_id(world_key.tenant);
        existing_params.add_id(world_key.world);
        existing_params.add_id(issue->grant_id);
        auto existing_grant = exec_params(conn,
            "SELECT 1 FROM oly_cell.world_grants "
            "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3", existing_params);
        if (!existing_grant) return reject(existing_grant.error());
        if (PQntuples(*existing_grant) != 0) return reject(err("world.grant_exists"));

        world::Grant grant;
        grant.id = issue->grant_id;
        grant.principal = issue->principal;
        grant.role_name = issue->role_name;
        grant.role_revision = role->revision;
        grant.extra_permissions = issue->extra_permissions;
        grant.parent_grant_id = parent_id;
        grant.delegation_depth = delegation_depth;
        grant.remaining_delegation = remaining_delegation;
        grant.granted_by = key.principal;
        grant.issued_at = UnixMillis{*now};
        grant.expires_at = issue->expires_at;
        grant.revoked_at = std::nullopt;

        Params insert;
        insert.add_id(world_key.tenant);
        insert.add_id(world_key.world);
        insert.add_id(grant.id);
        insert.add_id(grant.principal);
        insert.add(grant.role_name);
        insert.add_i32(static_cast<std::int32_t>(grant.role_revision));
        insert.add_i64(static_cast<std::int64_t>(grant.extra_permissions));
        if (grant.parent_grant_id) insert.add_id(*grant.parent_grant_id);
        else insert.add_null();
        insert.add_i32(static_cast<std::int32_t>(grant.delegation_depth));
        insert.add_i32(static_cast<std::int32_t>(grant.remaining_delegation));
        insert.add_id(grant.granted_by);
        insert.add_i64(grant.issued_at.value);
        if (grant.expires_at) insert.add_i64(grant.expires_at->value);
        else insert.add_null();
        auto inserted = exec_params(conn,
            "INSERT INTO oly_cell.world_grants (tenant_id, world_id, grant_id, principal_id, "
            "role_name, role_revision, extra_permissions, parent_grant_id, delegation_depth, "
            "remaining_delegation, granted_by, issued_at_ms, expires_at_ms) "
            "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13)", insert);
        if (!inserted) {
            if (inserted.error().message.find("world_grants_pkey") != std::string::npos) {
                return reject(err("world.grant_exists"));
            }
            return reject(inserted.error());
        }

        event.kind = world::WorldEventKind::grant_issued;
        event.grant = grant;
        event.actor = key.principal;
        event.at = UnixMillis{*now};
        fact_kind = "world.grant.issued";
        effect.kind = world::WorldEffectKind::grant_issued;
        effect.role_revision = grant.role_revision;
        effect.role_name = grant.role_name;
        effect.grant_id = grant.id;
        effect.parent_grant_id = grant.parent_grant_id;
        effect.delegation_depth = grant.delegation_depth;
        effect.remaining_delegation = grant.remaining_delegation;
        effect.lifecycle = *world_lifecycle;
        acl_changed = true;
        affected_principals.insert(grant.principal);
    } else if (const auto* revoke = std::get_if<world::RevokeGrantMutation>(&request.mutation)) {
        Params grant_params;
        grant_params.add_id(world_key.tenant);
        grant_params.add_id(world_key.world);
        grant_params.add_id(revoke->grant_id);
        auto root = exec_params(conn,
            "SELECT revoked_at_ms FROM oly_cell.world_grants "
            "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3 FOR UPDATE", grant_params);
        if (!root) return reject(root.error());
        if (PQntuples(*root) == 0) return reject(err("world.grant_not_found"));
        if (PQntuples(*root) != 1) {
            return reject(err("cell.storage_corrupt", "duplicate grant row"));
        }
        auto revoked_at = optional_i64_at(root->get(), 0, 0);
        if (!revoked_at) return reject(revoked_at.error());
        if (*revoked_at) return reject(err("world.grant_already_revoked"));

        Params revoke_params;
        revoke_params.add_id(world_key.tenant);
        revoke_params.add_id(world_key.world);
        revoke_params.add_id(revoke->grant_id);
        revoke_params.add_i64(*now);
        auto revoked_rows = exec_params(conn,
            "WITH RECURSIVE sub AS ("
            " SELECT grant_id FROM oly_cell.world_grants "
            " WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3 "
            " AND revoked_at_ms IS NULL "
            " UNION ALL "
            " SELECT g.grant_id FROM oly_cell.world_grants g "
            " JOIN sub s ON g.parent_grant_id = s.grant_id "
            " WHERE g.tenant_id = $1 AND g.world_id = $2 AND g.revoked_at_ms IS NULL"
            ") UPDATE oly_cell.world_grants SET revoked_at_ms = $4 "
            "WHERE tenant_id = $1 AND world_id = $2 "
            "AND grant_id IN (SELECT grant_id FROM sub) "
            "RETURNING grant_id, principal_id", revoke_params);
        if (!revoked_rows) return reject(revoked_rows.error());
        const int revoked_count = PQntuples(*revoked_rows);
        if (revoked_count <= 0) {
            return reject(err("cell.storage_corrupt", "world grant revocation matched no rows"));
        }
        bool root_seen = false;
        for (int i = 0; i < revoked_count; ++i) {
            auto gid = id_at<world::GrantId>(revoked_rows->get(), i, 0);
            auto pid = id_at<PrincipalId>(revoked_rows->get(), i, 1);
            if (!gid) return reject(gid.error());
            if (!pid) return reject(pid.error());
            if (pid->is_nil()) {
                return reject(err("cell.storage_corrupt", "nil grant principal"));
            }
            if (*gid == revoke->grant_id) root_seen = true;
            affected_principals.insert(*pid);
        }
        if (!root_seen) {
            return reject(err("cell.storage_corrupt", "revoked grant root missing"));
        }
        const auto cascaded = static_cast<std::uint32_t>(revoked_count - 1);
        event.kind = world::WorldEventKind::grant_revoked;
        event.grant_id = revoke->grant_id;
        event.actor = key.principal;
        event.at = UnixMillis{*now};
        event.cascaded_revocations = cascaded;
        fact_kind = "world.grant.revoked";
        effect.kind = world::WorldEffectKind::grant_revoked;
        effect.grant_id = revoke->grant_id;
        effect.cascaded_revocations = cascaded;
        effect.lifecycle = *world_lifecycle;
        acl_changed = true;
    } else if (const auto* add = std::get_if<world::AddOwnerMutation>(&request.mutation)) {
        Params existing_params;
        existing_params.add_id(world_key.tenant);
        existing_params.add_id(world_key.world);
        existing_params.add_id(add->principal);
        auto existing_owner = exec_params(conn,
            "SELECT 1 FROM oly_cell.world_owners "
            "WHERE tenant_id = $1 AND world_id = $2 AND principal_id = $3", existing_params);
        if (!existing_owner) return reject(existing_owner.error());
        if (PQntuples(*existing_owner) != 0) return reject(err("world.owner_exists"));

        Params insert;
        insert.add_id(world_key.tenant);
        insert.add_id(world_key.world);
        insert.add_id(add->principal);
        insert.add_id(key.principal);
        insert.add_i64(*now);
        auto inserted = exec_params(conn,
            "INSERT INTO oly_cell.world_owners (tenant_id, world_id, principal_id, granted_by, "
            "created_at_ms) VALUES ($1, $2, $3, $4, $5)", insert);
        if (!inserted) return reject(inserted.error());

        event.kind = world::WorldEventKind::owner_added;
        event.principal = add->principal;
        event.actor = key.principal;
        event.at = UnixMillis{*now};
        fact_kind = "world.owner.added";
        effect.kind = world::WorldEffectKind::owner_added;
        effect.lifecycle = *world_lifecycle;
        acl_changed = true;
        affected_principals.insert(add->principal);
    } else if (const auto* remove =
                   std::get_if<world::RemoveOwnerMutation>(&request.mutation)) {
        Params existing_params;
        existing_params.add_id(world_key.tenant);
        existing_params.add_id(world_key.world);
        existing_params.add_id(remove->principal);
        auto existing_owner = exec_params(conn,
            "SELECT 1 FROM oly_cell.world_owners "
            "WHERE tenant_id = $1 AND world_id = $2 AND principal_id = $3", existing_params);
        if (!existing_owner) return reject(existing_owner.error());
        if (PQntuples(*existing_owner) == 0) return reject(err("world.owner_not_found"));
        if (PQntuples(*existing_owner) != 1) {
            return reject(err("cell.storage_corrupt", "duplicate world owner row"));
        }
        Params count_params;
        count_params.add_id(world_key.tenant);
        count_params.add_id(world_key.world);
        auto count_row = exec_params(conn,
            "SELECT count(*) FROM oly_cell.world_owners "
            "WHERE tenant_id = $1 AND world_id = $2", count_params);
        if (!count_row) return reject(count_row.error());
        if (PQntuples(*count_row) != 1) {
            return reject(err("cell.storage_corrupt", "world owner count returned no row"));
        }
        auto owner_count = i64_at(count_row->get(), 0, 0);
        if (!owner_count) return reject(owner_count.error());
        if (*owner_count <= 1) return reject(err("world.last_owner"));

        Params delete_params;
        delete_params.add_id(world_key.tenant);
        delete_params.add_id(world_key.world);
        delete_params.add_id(remove->principal);
        auto deleted = exec_params(conn,
            "DELETE FROM oly_cell.world_owners "
            "WHERE tenant_id = $1 AND world_id = $2 AND principal_id = $3 RETURNING 1",
            delete_params);
        if (!deleted) return reject(deleted.error());
        if (PQntuples(*deleted) != 1) {
            return reject(err("cell.storage_corrupt", "world owner delete affected unexpected rows"));
        }

        event.kind = world::WorldEventKind::owner_removed;
        event.principal = remove->principal;
        event.actor = key.principal;
        event.at = UnixMillis{*now};
        fact_kind = "world.owner.removed";
        effect.kind = world::WorldEffectKind::owner_removed;
        effect.lifecycle = *world_lifecycle;
        acl_changed = true;
        affected_principals.insert(remove->principal);
    } else if (const auto* set = std::get_if<world::SetLifecycleMutation>(&request.mutation)) {
        Params update;
        update.add_id(world_key.tenant);
        update.add_id(world_key.world);
        update.add(text_of(set->lifecycle));
        auto updated = exec_params(conn,
            "UPDATE oly_cell.worlds SET lifecycle = $3::oly_cell.lifecycle "
            "WHERE tenant_id = $1 AND world_id = $2 RETURNING lifecycle::text", update);
        if (!updated) return reject(updated.error());
        if (PQntuples(*updated) != 1) {
            return reject(err("cell.storage_corrupt", "world lifecycle update affected unexpected rows"));
        }
        auto stored_lifecycle = lifecycle_from(text_at(updated->get(), 0, 0));
        if (!stored_lifecycle) {
            return reject(err("cell.storage_corrupt", "unknown stored world lifecycle"));
        }
        if (*stored_lifecycle != set->lifecycle) {
            return reject(err("cell.storage_corrupt", "world lifecycle update mismatch"));
        }
        event.kind = world::WorldEventKind::lifecycle_changed;
        event.from_lifecycle = *world_lifecycle;
        event.to_lifecycle = set->lifecycle;
        event.actor = key.principal;
        event.at = UnixMillis{*now};
        fact_kind = "world.lifecycle.changed";
        effect.kind = world::WorldEffectKind::lifecycle_changed;
        effect.lifecycle = set->lifecycle;
        state_changed = true;
        policy_changed = true;
    } else if (const auto* create = std::get_if<world::CreateSceneMutation>(&request.mutation)) {
        Params insert;
        insert.add_id(world_key.tenant);
        insert.add_id(world_key.world);
        insert.add_id(create->scene);
        insert.add_i32(partition_id);
        insert.add(create->title);
        insert.add_i32(static_cast<std::int32_t>(create->capacity));
        insert.add_i64(*now);
        insert.add_id(key.principal);
        auto inserted = exec_params(conn,
            "INSERT INTO oly_cell.scenes (tenant_id, world_id, scene_id, partition_id, title, "
            "capacity, lifecycle, revision, next_message_seq, created_at_ms, created_by, "
            "updated_at_ms, updated_by) VALUES ($1, $2, $3, $4, $5, $6, "
            "'active'::oly_cell.lifecycle, 1, 0, $7, $8, $7, $8)", insert);
        if (!inserted) {
            if (inserted.error().code == "scene.exists" ||
                inserted.error().message.find("scenes_pkey") != std::string::npos) {
                return reject(err("scene.exists"));
            }
            return reject(inserted.error());
        }
        event.kind = world::WorldEventKind::scene_created;
        event.scene_id = create->scene;
        event.scene_title = create->title;
        event.scene_capacity = create->capacity;
        event.scene_revision = 1;
        event.to_lifecycle = Lifecycle::active;
        event.actor = key.principal;
        event.at = UnixMillis{*now};
        fact_kind = "world.scene.created";
        effect.kind = world::WorldEffectKind::scene_created;
        effect.scene_id = create->scene;
        effect.scene_title = create->title;
        effect.scene_capacity = create->capacity;
        effect.scene_revision = 1;
        effect.lifecycle = Lifecycle::active;
    } else if (const auto* update = std::get_if<world::UpdateSceneMutation>(&request.mutation)) {
        auto scene_row = load_scene_row(
            conn, scene::SceneKey{world_key.tenant, world_key.world, update->scene},
            static_cast<std::int64_t>(partition_id), SceneRowLock::update);
        if (!scene_row) return reject(scene_row.error());
        if (scene_row->lifecycle != Lifecycle::active) {
            return reject(err("scene.lifecycle_denied"));
        }
        if (scene_row->revision != update->expected_revision) {
            return reject(err("scene.version_conflict"));
        }
        if (scene_row->revision ==
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return reject(err("scene.revision_exhausted"));
        }
        const std::uint64_t next_revision = scene_row->revision + 1;
        Params params;
        params.add_id(world_key.tenant);
        params.add_id(world_key.world);
        params.add_id(update->scene);
        params.add(update->title);
        params.add_i32(static_cast<std::int32_t>(update->capacity));
        params.add_i64(static_cast<std::int64_t>(next_revision));
        params.add_i64(*now);
        params.add_id(key.principal);
        params.add_i64(static_cast<std::int64_t>(update->expected_revision));
        auto updated = exec_params(conn,
            "UPDATE oly_cell.scenes SET title = $4, capacity = $5, revision = $6, "
            "updated_at_ms = $7, updated_by = $8 "
            "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND revision = $9 "
            "RETURNING revision", params);
        if (!updated) return reject(updated.error());
        if (PQntuples(*updated) != 1) {
            return reject(err("cell.storage_corrupt", "scene update affected unexpected rows"));
        }
        auto stored_revision = i64_at(updated->get(), 0, 0);
        if (!stored_revision) return reject(stored_revision.error());
        if (static_cast<std::uint64_t>(*stored_revision) != next_revision) {
            return reject(err("cell.storage_corrupt", "scene revision update mismatch"));
        }
        event.kind = world::WorldEventKind::scene_updated;
        event.scene_id = update->scene;
        event.scene_title = update->title;
        event.scene_capacity = update->capacity;
        event.scene_revision = next_revision;
        event.to_lifecycle = scene_row->lifecycle;
        event.actor = key.principal;
        event.at = UnixMillis{*now};
        fact_kind = "world.scene.updated";
        effect.kind = world::WorldEffectKind::scene_updated;
        effect.scene_id = update->scene;
        effect.scene_title = update->title;
        effect.scene_capacity = update->capacity;
        effect.scene_revision = next_revision;
        effect.lifecycle = scene_row->lifecycle;
    } else if (const auto* set_scene =
                   std::get_if<world::SetSceneLifecycleMutation>(&request.mutation)) {
        auto scene_row = load_scene_row(
            conn, scene::SceneKey{world_key.tenant, world_key.world, set_scene->scene},
            static_cast<std::int64_t>(partition_id), SceneRowLock::update);
        if (!scene_row) return reject(scene_row.error());
        if (scene_row->lifecycle == Lifecycle::archived) {
            return reject(err("scene.lifecycle_denied"));
        }
        if (scene_row->lifecycle == set_scene->lifecycle) {
            return reject(err("scene.lifecycle_unchanged"));
        }
        if (!world::legal_world_lifecycle_transition(scene_row->lifecycle,
                                                     set_scene->lifecycle)) {
            return reject(err("scene.lifecycle_denied"));
        }
        // Lifecycle transitions update metadata audit fields but do not change the
        // optimistic-concurrency revision, which tracks title/capacity edits.
        Params params;
        params.add_id(world_key.tenant);
        params.add_id(world_key.world);
        params.add_id(set_scene->scene);
        params.add(text_of(set_scene->lifecycle));
        params.add_i64(*now);
        params.add_id(key.principal);
        params.add_i64(static_cast<std::int64_t>(scene_row->revision));
        auto updated = exec_params(conn,
            "UPDATE oly_cell.scenes SET lifecycle = $4::oly_cell.lifecycle, "
            "updated_at_ms = $5, updated_by = $6 "
            "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND revision = $7 "
            "RETURNING lifecycle::text, revision", params);
        if (!updated) return reject(updated.error());
        if (PQntuples(*updated) != 1) {
            return reject(err("cell.storage_corrupt",
                              "scene lifecycle update affected unexpected rows"));
        }
        auto stored_lifecycle = lifecycle_from(text_at(updated->get(), 0, 0));
        auto stored_revision = i64_at(updated->get(), 0, 1);
        if (!stored_lifecycle) {
            return reject(err("cell.storage_corrupt", "unknown stored scene lifecycle"));
        }
        if (!stored_revision) return reject(stored_revision.error());
        if (*stored_lifecycle != set_scene->lifecycle ||
            static_cast<std::uint64_t>(*stored_revision) != scene_row->revision) {
            return reject(err("cell.storage_corrupt", "scene lifecycle update mismatch"));
        }
        event.kind = world::WorldEventKind::scene_lifecycle_changed;
        event.scene_id = set_scene->scene;
        event.from_lifecycle = scene_row->lifecycle;
        event.to_lifecycle = set_scene->lifecycle;
        event.scene_revision = scene_row->revision;
        event.actor = key.principal;
        event.at = UnixMillis{*now};
        fact_kind = "world.scene.lifecycle_changed";
        effect.kind = world::WorldEffectKind::scene_lifecycle_changed;
        effect.scene_id = set_scene->scene;
        effect.scene_revision = scene_row->revision;
        effect.lifecycle = set_scene->lifecycle;
    } else if (const auto* grant =
                   std::get_if<world::IssueSceneVisitorMutation>(&request.mutation)) {
        auto scene_row = load_scene_row(
            conn, scene::SceneKey{world_key.tenant, world_key.world, grant->scene},
            static_cast<std::int64_t>(partition_id), SceneRowLock::update);
        if (!scene_row) return reject(scene_row.error());
        if (scene_row->lifecycle != Lifecycle::active) {
            return reject(err("scene.lifecycle_denied"));
        }
        if (grant->expires_at && grant->expires_at->value <= *now) {
            return reject(err("scene.invalid_visitor_expiry"));
        }
        Params existing_grant_params;
        existing_grant_params.add_id(world_key.tenant);
        existing_grant_params.add_id(world_key.world);
        existing_grant_params.add_id(grant->grant);
        auto existing_grant = exec_params(conn,
            "SELECT 1 FROM oly_cell.scene_visitor_grants "
            "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3 FOR UPDATE",
            existing_grant_params);
        if (!existing_grant) return reject(existing_grant.error());
        if (PQntuples(*existing_grant) != 0) return reject(err("scene.visitor_exists"));

        Params insert;
        insert.add_id(world_key.tenant);
        insert.add_id(world_key.world);
        insert.add_id(grant->scene);
        insert.add_id(grant->grant);
        insert.add_id(grant->principal);
        insert.add_i64(static_cast<std::int64_t>(grant->permissions));
        insert.add_id(key.principal);
        insert.add_i64(*now);
        if (grant->expires_at) insert.add_i64(grant->expires_at->value);
        else insert.add_null();
        auto inserted = exec_params(conn,
            "INSERT INTO oly_cell.scene_visitor_grants (tenant_id, world_id, scene_id, grant_id, "
            "principal_id, permissions, issued_by, issued_at_ms, expires_at_ms, revoked_at_ms) "
            "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, NULL)", insert);
        if (!inserted) {
            if (inserted.error().code == "scene.visitor_exists" ||
                inserted.error().message.find("scene_visitor_grants_pkey") !=
                    std::string::npos) {
                return reject(err("scene.visitor_exists"));
            }
            return reject(inserted.error());
        }
        event.kind = world::WorldEventKind::scene_visitor_granted;
        event.scene_grant_id = grant->grant;
        event.scene_id = grant->scene;
        event.principal = grant->principal;
        event.scene_permissions = grant->permissions;
        event.scene_expires_at = grant->expires_at;
        event.actor = key.principal;
        event.at = UnixMillis{*now};
        fact_kind = "world.scene.visitor_granted";
        effect.kind = world::WorldEffectKind::scene_visitor_granted;
        effect.scene_id = grant->scene;
        effect.scene_grant_id = grant->grant;
        effect.scene_permissions = grant->permissions;
        effect.scene_expires_at = grant->expires_at;
        effect.lifecycle = scene_row->lifecycle;
    } else if (const auto* scene_revoke =
                   std::get_if<world::RevokeSceneVisitorMutation>(&request.mutation)) {
        Params lock;
        lock.add_id(world_key.tenant);
        lock.add_id(world_key.world);
        lock.add_id(scene_revoke->grant);
        auto grant_row = exec_params(conn,
            "SELECT scene_id, revoked_at_ms FROM oly_cell.scene_visitor_grants "
            "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3 FOR UPDATE", lock);
        if (!grant_row) return reject(grant_row.error());
        if (PQntuples(*grant_row) == 0) return reject(err("scene.visitor_not_found"));
        if (PQntuples(*grant_row) != 1) {
            return reject(err("cell.storage_corrupt", "duplicate scene visitor grant"));
        }
        auto stored_scene = id_at<scene::SceneId>(grant_row->get(), 0, 0);
        auto revoked_at = optional_i64_at(grant_row->get(), 0, 1);
        if (!stored_scene) return reject(stored_scene.error());
        if (!revoked_at) return reject(revoked_at.error());
        if (*stored_scene != scene_revoke->scene) {
            return reject(err("scene.visitor_not_found"));
        }
        if (*revoked_at) return reject(err("scene.visitor_already_revoked"));
        Params revoke_update;
        revoke_update.add_id(world_key.tenant);
        revoke_update.add_id(world_key.world);
        revoke_update.add_id(scene_revoke->grant);
        revoke_update.add_i64(*now);
        auto revoke_updated = exec_params(conn,
            "UPDATE oly_cell.scene_visitor_grants SET revoked_at_ms = $4 "
            "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3 "
            "AND revoked_at_ms IS NULL RETURNING 1", revoke_update);
        if (!revoke_updated) return reject(revoke_updated.error());
        if (PQntuples(*revoke_updated) != 1) {
            return reject(err("cell.storage_corrupt", "scene visitor grant revocation failed"));
        }
        event.kind = world::WorldEventKind::scene_visitor_revoked;
        event.scene_grant_id = scene_revoke->grant;
        event.scene_id = scene_revoke->scene;
        event.actor = key.principal;
        event.at = UnixMillis{*now};
        fact_kind = "world.scene.visitor_revoked";
        effect.kind = world::WorldEffectKind::scene_visitor_revoked;
        effect.scene_id = scene_revoke->scene;
        effect.scene_grant_id = scene_revoke->grant;
        effect.lifecycle = *world_lifecycle;
    } else {
        return reject(err("world.invalid_mutation"));
    }

    const std::int64_t maximum = std::numeric_limits<std::int64_t>::max();
    if (*head_seq == maximum || (state_changed && *state_rev == maximum) ||
        (policy_changed && *policy_rev == maximum) || (acl_changed && *acl_rev == maximum)) {
        return reject(err("cell.revision_exhausted"));
    }
    const std::int64_t new_head = *head_seq + 1;
    const std::int64_t new_state_rev = *state_rev + (state_changed ? 1 : 0);
    const std::int64_t new_policy_rev = *policy_rev + (policy_changed ? 1 : 0);
    const std::int64_t new_acl_rev = *acl_rev + (acl_changed ? 1 : 0);

    auto event_payload = world::encode_world_event(event);
    if (!event_payload) return reject(event_payload.error());
    auto effect_payload = world::encode_world_command_effect(effect);
    if (!effect_payload) return reject(effect_payload.error());

    auto fact_inserted = insert_world_fact(conn, stream, request.fact_event, new_head, identity,
                                           fact_kind, *event_payload);
    if (!fact_inserted) return reject(fact_inserted.error());

    Params head_update;
    head_update.add_id(key.resource.tenant);
    head_update.add_id(key.resource.stream);
    head_update.add_i64(new_head);
    head_update.add_i64(new_state_rev);
    head_update.add_i64(new_policy_rev);
    head_update.add_i64(new_acl_rev);
    head_update.add(world_head_lifecycle_text(next_world_lifecycle));
    head_update.add_bytes(*old_state);
    auto updated_head = exec_params(conn, kHeadUpdateSql, head_update);
    if (!updated_head) return reject(updated_head.error());
    if (PQntuples(*updated_head) != 1) return reject(err("cell.stream_missing"));

    if (acl_changed) {
        for (const auto& principal : affected_principals) {
            auto effective =
                read_world_actor_access(conn, world_key, principal, UnixMillis{*now});
            if (!effective) return reject(effective.error());
            auto acl = upsert_world_acl(conn, world_key, principal, effective->effective,
                                        new_acl_rev);
            if (!acl) return reject(acl.error());
        }
    }

    Params receipt_update;
    receipt_update.add_id(key.resource.tenant);
    receipt_update.add_id(key.principal);
    receipt_update.add_id(key.resource.stream);
    receipt_update.add(key.action);
    receipt_update.add_id(key.command);
    receipt_update.add("committed");
    receipt_update.add_i64(request.retain_until.value);
    receipt_update.add_i64(new_head);
    receipt_update.add_i64(new_state_rev);
    receipt_update.add_i64(new_policy_rev);
    receipt_update.add_i64(new_acl_rev);
    receipt_update.add("world.committed");
    receipt_update.add_bytes(*effect_payload);
    auto receipt_updated = exec_params(conn, kReceiptUpdateSql, receipt_update);
    if (!receipt_updated) return reject(receipt_updated.error());
    if (PQntuples(*receipt_updated) != 1) return reject(err("cell.receipt_missing"));
    auto terminal_at = i64_at(receipt_updated->get(), 0, 0);
    if (!terminal_at) return reject(terminal_at.error());

    Params inbox_update;
    inbox_update.add_id(key.resource.tenant);
    inbox_update.add_id(key.principal);
    inbox_update.add_id(key.resource.stream);
    inbox_update.add(key.action);
    inbox_update.add_id(key.command);
    inbox_update.add("committed");
    auto inbox_updated = exec_params(conn, kInboxUpdateSql, inbox_update);
    if (!inbox_updated) return reject(inbox_updated.error());
    if (PQntuples(*inbox_updated) != 1) return reject(err("cell.inbox_missing"));

    auto evidence =
        collect_evidence(conn, lease->connection().instance, static_cast<std::uint64_t>(*epoch));
    if (!evidence) return reject(evidence.error());
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }

    world::WorldCommandConfirmed result;
    result.version = StreamVersion{Sequence{new_head}, Revision{new_state_rev},
                                   Revision{new_policy_rev}, Revision{new_acl_rev}};
    Receipt receipt = row->receipt;
    receipt.state = CommandState::committed;
    receipt.terminal_at = UnixMillis{*terminal_at};
    receipt.retain_until = request.retain_until;
    receipt.result_version = result.version;
    receipt.result_code = "world.committed";
    receipt.result = *effect_payload;
    receipt.reconciliation_pending = false;
    result.receipt = std::move(receipt);
    result.evidence = std::move(*evidence);
    result.replayed = false;
    result.effect = std::move(effect);
    return result;
}

Result<world::WorldView> PostgresCellStore::read_world(const world::WorldKey& key,
                                                        PrincipalId reader) {
    if (key.tenant.is_nil() || key.world.is_nil() || reader.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid world read scope"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<world::WorldView> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };

    auto schema = require_world_schema(conn);
    if (!schema) return fail(schema.error());
    auto now = read_db_wall_ms(conn);
    if (!now) return fail(now.error());

    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    auto row = exec_params(conn,
        "SELECT w.tenant_id, w.world_id, w.canon_schema, w.canon_digest, "
        "w.lifecycle::text, w.created_at_ms, w.created_by, h.head_seq, h.state_revision, "
        "h.policy_revision, h.acl_revision, w.partition_id "
        "FROM oly_cell.worlds w JOIN oly_cell.stream_heads h "
        "ON h.tenant_id = w.tenant_id AND h.stream_id = w.world_id "
        "WHERE w.tenant_id = $1 AND w.world_id = $2", params);
    if (!row) return fail(row.error());
    if (PQntuples(*row) == 0) return fail(err("world.not_found"));
    if (PQntuples(*row) != 1) return fail(err("cell.storage_corrupt", "duplicate world row"));

    auto tenant = id_at<TenantId>(row->get(), 0, 0);
    auto world_id = id_at<world::WorldId>(row->get(), 0, 1);
    auto canon_schema = i64_at(row->get(), 0, 2);
    auto canon_digest = content_at(row->get(), 0, 3);
    auto lifecycle = lifecycle_from(text_at(row->get(), 0, 4));
    auto created_at = i64_at(row->get(), 0, 5);
    auto created_by = id_at<PrincipalId>(row->get(), 0, 6);
    auto head_seq = i64_at(row->get(), 0, 7);
    auto state_rev = i64_at(row->get(), 0, 8);
    auto policy_rev = i64_at(row->get(), 0, 9);
    auto acl_rev = i64_at(row->get(), 0, 10);
    auto partition = i64_at(row->get(), 0, 11);
    if (!tenant) return fail(tenant.error());
    if (!world_id) return fail(world_id.error());
    if (!canon_schema) return fail(canon_schema.error());
    if (!canon_digest) return fail(canon_digest.error());
    if (!lifecycle) return fail(err("cell.storage_corrupt", "unknown world lifecycle"));
    if (!created_at) return fail(created_at.error());
    if (!created_by) return fail(created_by.error());
    if (!head_seq) return fail(head_seq.error());
    if (!state_rev) return fail(state_rev.error());
    if (!policy_rev) return fail(policy_rev.error());
    if (!acl_rev) return fail(acl_rev.error());
    if (!partition) return fail(partition.error());
    if (*tenant != key.tenant || *world_id != key.world || *canon_schema <= 0 ||
        *canon_schema > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) ||
        canon_digest->is_nil() || *created_at < 0 || created_by->is_nil() ||
        *head_seq < 0 || *state_rev < 0 || *policy_rev < 0 || *acl_rev < 0 ||
        *partition != static_cast<std::int64_t>(partition_for(world_control_stream(key)).value)) {
        return fail(err("cell.storage_corrupt", "world row failed integrity validation"));
    }

    // Authorize before fetching/hashing up to 4 MiB of canon so unauthorized callers
    // cannot turn repeated reads into an amplification surface.
    auto access = read_world_actor_access(conn, key, reader, UnixMillis{*now});
    if (!access) return fail(access.error());
    if (!world::has_world_permission(access->effective, world::perm_read_world)) {
        return fail(err("world.permission_denied"));
    }

    Params canon_params;
    canon_params.add_id(key.tenant);
    canon_params.add_id(key.world);
    auto canon_row = exec_params(conn,
        "SELECT canon FROM oly_cell.worlds WHERE tenant_id = $1 AND world_id = $2",
        canon_params);
    if (!canon_row) return fail(canon_row.error());
    if (PQntuples(*canon_row) != 1) {
        return fail(err("cell.storage_corrupt", "world canon row disappeared"));
    }
    auto canon = bytea_at(canon_row->get(), 0, 0);
    if (!canon) return fail(canon.error());
    if (canon->size() > world::max_world_canon_bytes || sha256(*canon) != *canon_digest) {
        return fail(err("cell.storage_corrupt", "world canon failed integrity validation"));
    }

    Params owner_params;
    owner_params.add_id(key.tenant);
    owner_params.add_id(key.world);
    auto owner_rows = exec_params(conn,
        "SELECT principal_id, granted_by, created_at_ms FROM oly_cell.world_owners "
        "WHERE tenant_id = $1 AND world_id = $2 ORDER BY principal_id LIMIT 1025", owner_params);
    if (!owner_rows) return fail(owner_rows.error());
    if (PQntuples(*owner_rows) == 0) {
        return fail(err("cell.storage_corrupt", "world has no owners"));
    }
    if (PQntuples(*owner_rows) > static_cast<int>(max_world_read_rows)) {
        return fail(err("world.read_limit_exceeded", "world owners exceed read bound"));
    }
    std::vector<world::OwnerEntry> owners;
    owners.reserve(static_cast<std::size_t>(PQntuples(*owner_rows)));
    for (int i = 0; i < PQntuples(*owner_rows); ++i) {
        auto principal = id_at<PrincipalId>(owner_rows->get(), i, 0);
        auto granted_by = id_at<PrincipalId>(owner_rows->get(), i, 1);
        auto created = i64_at(owner_rows->get(), i, 2);
        if (!principal) return fail(principal.error());
        if (!granted_by) return fail(granted_by.error());
        if (!created) return fail(created.error());
        if (principal->is_nil() || granted_by->is_nil() || *created < 0) {
            return fail(err("cell.storage_corrupt", "invalid world owner row"));
        }
        world::OwnerEntry entry;
        entry.principal = *principal;
        entry.granted_by = *granted_by;
        entry.created_at = UnixMillis{*created};
        owners.push_back(entry);
    }

    world::WorldView view;
    view.world.key = world::WorldKey{*tenant, *world_id};
    view.world.canon = std::move(*canon);
    view.world.canon_schema = static_cast<std::uint32_t>(*canon_schema);
    view.world.canon_digest = *canon_digest;
    view.world.lifecycle = *lifecycle;
    view.world.owners = std::move(owners);
    view.world.created_at = UnixMillis{*created_at};
    view.world.created_by = *created_by;
    view.version = StreamVersion{Sequence{*head_seq}, Revision{*state_rev},
                                 Revision{*policy_rev}, Revision{*acl_rev}};
    view.reader_permissions = access->effective;

    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return view;
}

Result<world::WorldPage> PostgresCellStore::list_worlds(
    const world::WorldListRequest& request) {
    if (request.tenant.is_nil() || request.reader.is_nil() || request.limit == 0 ||
        request.limit > world::max_world_list_limit ||
        (request.after_world && request.after_world->is_nil()) ||
        (request.created_by && request.created_by->is_nil())) {
        return unexpected(err("world.invalid_command", "invalid world list request"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<world::WorldPage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };

    auto schema = require_world_schema(conn);
    if (!schema) return fail(schema.error());
    auto now = read_db_wall_ms(conn);
    if (!now) return fail(now.error());

    // Owner rows carry implicit all-world permissions; otherwise active grants
    // (role revision pinned, revoked_at null, expires_at strictly after DB now) are
    // OR-combined exactly like read_world_actor_access. The outer predicate filters
    // to perm_read_world so unreadable worlds are invisible rather than errors.
    Params params;
    params.add_id(request.tenant);
    if (request.after_world) params.add_id(*request.after_world);
    else params.add_null();
    params.add_id(request.reader);
    params.add_i64(static_cast<std::int64_t>(world::all_world_permissions));
    params.add_i64(*now);
    params.add_i64(static_cast<std::int64_t>(world::perm_read_world));
    params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
    if (request.lifecycle) {
        params.add(std::string{text_of(*request.lifecycle)});
    } else {
        params.add_null();
    }
    if (request.created_by) params.add_id(*request.created_by);
    else params.add_null();
    auto rows = exec_params(conn,
        "SELECT listed.world_id, listed.canon_schema, listed.canon_digest, "
        "listed.lifecycle, listed.created_at_ms, listed.created_by, listed.head_seq, "
        "listed.state_revision, listed.policy_revision, listed.acl_revision, "
        "listed.effective_permissions, listed.partition_id FROM ("
        " SELECT w.world_id, w.canon_schema, w.canon_digest, w.lifecycle::text AS lifecycle, "
        "  w.created_at_ms, w.created_by, h.head_seq, h.state_revision, "
        "  h.policy_revision, h.acl_revision, "
        "  CASE WHEN EXISTS (SELECT 1 FROM oly_cell.world_owners o "
        "    WHERE o.tenant_id = w.tenant_id AND o.world_id = w.world_id "
        "      AND o.principal_id = $3) THEN $4::bigint "
        "   ELSE COALESCE(g.eff, 0::bigint) END AS effective_permissions, "
        "  w.partition_id "
        " FROM oly_cell.worlds w "
        " JOIN oly_cell.stream_heads h ON h.tenant_id = w.tenant_id "
        "  AND h.stream_id = w.world_id "
        " LEFT JOIN LATERAL ("
        "  SELECT bit_or((r.permissions | gr.extra_permissions))::bigint AS eff "
        "  FROM oly_cell.world_grants gr "
        "  JOIN oly_cell.world_roles r ON r.tenant_id = gr.tenant_id "
        "   AND r.world_id = gr.world_id AND r.role_name = gr.role_name "
        "   AND r.revision = gr.role_revision "
        "  WHERE gr.tenant_id = w.tenant_id AND gr.world_id = w.world_id "
        "   AND gr.principal_id = $3 AND gr.revoked_at_ms IS NULL "
        "   AND (gr.expires_at_ms IS NULL OR gr.expires_at_ms > $5)"
        " ) g ON TRUE "
        " WHERE w.tenant_id = $1 AND ($2::bytea IS NULL OR w.world_id > $2::bytea)"
        "  AND ($8::text IS NULL OR w.lifecycle::text = $8)"
        "  AND ($9::bytea IS NULL OR w.created_by = $9::bytea)"
        ") listed WHERE (listed.effective_permissions & $6::bigint) = $6::bigint "
        "ORDER BY listed.world_id LIMIT $7",
        params);
    if (!rows) return fail(rows.error());

    const auto available = static_cast<std::uint64_t>(PQntuples(rows->get()));
    const auto take = static_cast<int>(std::min<std::uint64_t>(available, request.limit));
    world::WorldPage page;
    page.truncated = available > static_cast<std::uint64_t>(take);
    page.worlds.reserve(static_cast<std::size_t>(take));
    for (int i = 0; i < take; ++i) {
        auto world_id = id_at<world::WorldId>(rows->get(), i, 0);
        auto canon_schema = i64_at(rows->get(), i, 1);
        auto canon_digest = content_at(rows->get(), i, 2);
        auto lifecycle = lifecycle_from(text_at(rows->get(), i, 3));
        auto created_at = i64_at(rows->get(), i, 4);
        auto created_by = id_at<PrincipalId>(rows->get(), i, 5);
        auto head_seq = i64_at(rows->get(), i, 6);
        auto state_rev = i64_at(rows->get(), i, 7);
        auto policy_rev = i64_at(rows->get(), i, 8);
        auto acl_rev = i64_at(rows->get(), i, 9);
        auto effective = i64_at(rows->get(), i, 10);
        auto partition = i64_at(rows->get(), i, 11);
        if (!world_id) return fail(world_id.error());
        if (!canon_schema) return fail(canon_schema.error());
        if (!canon_digest) return fail(canon_digest.error());
        if (!lifecycle) {
            return fail(err("cell.storage_corrupt", "unknown world lifecycle"));
        }
        if (!created_at) return fail(created_at.error());
        if (!created_by) return fail(created_by.error());
        if (!head_seq) return fail(head_seq.error());
        if (!state_rev) return fail(state_rev.error());
        if (!policy_rev) return fail(policy_rev.error());
        if (!acl_rev) return fail(acl_rev.error());
        if (!effective) return fail(effective.error());
        if (!partition) return fail(partition.error());
        const auto key = world::WorldKey{request.tenant, *world_id};
        const auto expected_partition =
            static_cast<std::int64_t>(partition_for(world_control_stream(key)).value);
        if (world_id->is_nil() ||
            (request.after_world && !(*request.after_world < *world_id)) ||
            *canon_schema <= 0 ||
            *canon_schema > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) ||
            canon_digest->is_nil() || *created_at < 0 || created_by->is_nil() ||
            *head_seq < 0 || *state_rev < 0 || *policy_rev < 0 || *acl_rev < 0 ||
            *effective < 0 ||
            !world::is_known_world_permission_mask(
                static_cast<world::PermissionMask>(*effective)) ||
            !world::has_world_permission(
                static_cast<world::PermissionMask>(*effective), world::perm_read_world) ||
            *partition != expected_partition) {
            return fail(err("cell.storage_corrupt",
                            "world list row failed integrity validation"));
        }
        world::WorldSummary summary;
        summary.key = key;
        summary.canon_schema = static_cast<std::uint32_t>(*canon_schema);
        summary.canon_digest = *canon_digest;
        summary.lifecycle = *lifecycle;
        summary.created_at = UnixMillis{*created_at};
        summary.created_by = *created_by;
        summary.version = StreamVersion{Sequence{*head_seq}, Revision{*state_rev},
                                        Revision{*policy_rev}, Revision{*acl_rev}};
        summary.reader_permissions =
            static_cast<world::PermissionMask>(*effective);
        page.worlds.push_back(std::move(summary));
    }
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return page;
}

Result<world::RolePage> PostgresCellStore::list_world_roles(
    const world::RoleListRequest& request) {
    if (request.key.tenant.is_nil() || request.key.world.is_nil() ||
        request.reader.is_nil() || request.limit == 0 ||
        request.limit > world::max_world_role_list_limit ||
        (request.after_role && !world::valid_role_name(*request.after_role)) ||
        (request.name_prefix && !world::valid_role_name_prefix(*request.name_prefix))) {
        return unexpected(err("world.invalid_command", "invalid world role list request"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<world::RolePage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };

    auto schema = require_world_schema(conn);
    if (!schema) return fail(schema.error());
    auto now = read_db_wall_ms(conn);
    if (!now) return fail(now.error());
    auto permissions = require_world_read_access(
        conn, request.key, request.reader, UnixMillis{*now});
    if (!permissions) return fail(permissions.error());

    Params params;
    params.add_id(request.key.tenant);
    params.add_id(request.key.world);
    if (request.after_role) params.add(std::string{*request.after_role});
    else params.add_null();
    if (request.name_prefix) params.add(std::string{*request.name_prefix});
    else params.add_null();
    params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
    auto rows = exec_params(conn,
        "SELECT DISTINCT ON (role_name) role_name, revision, permissions, "
        "max_delegation_depth, created_at_ms, created_by FROM oly_cell.world_roles "
        "WHERE tenant_id = $1 AND world_id = $2 "
        "AND ($3::text IS NULL OR role_name > $3::text) "
        "AND ($4::text IS NULL OR starts_with(role_name, $4::text)) "
        "ORDER BY role_name, revision DESC LIMIT $5", params);
    if (!rows) return fail(rows.error());

    const int count = PQntuples(*rows);
    if (count > static_cast<int>(request.limit) + 1) {
        return fail(err("cell.storage_corrupt", "world role page exceeds lookahead"));
    }
    world::RolePage page;
    page.truncated = count > static_cast<int>(request.limit);
    const int take = page.truncated ? static_cast<int>(request.limit) : count;
    page.roles.reserve(static_cast<std::size_t>(take));
    for (int i = 0; i < take; ++i) {
        const std::string name = text_at(rows->get(), i, 0);
        auto revision = i64_at(rows->get(), i, 1);
        auto role_permissions = i64_at(rows->get(), i, 2);
        auto depth = i64_at(rows->get(), i, 3);
        auto created = i64_at(rows->get(), i, 4);
        auto created_by = id_at<PrincipalId>(rows->get(), i, 5);
        if (!world::valid_role_name(name)) {
            return fail(err("cell.storage_corrupt", "invalid stored world role name"));
        }
        if (!revision) return fail(revision.error());
        if (!role_permissions) return fail(role_permissions.error());
        if (!depth) return fail(depth.error());
        if (!created) return fail(created.error());
        if (!created_by) return fail(created_by.error());
        if (*revision <= 0 ||
            *revision > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) ||
            *role_permissions <= 0 ||
            !world::valid_world_permission_mask(
                static_cast<world::PermissionMask>(*role_permissions)) ||
            *depth < 0 ||
            *depth > static_cast<std::int64_t>(world::max_world_delegation_depth) ||
            *created < 0 || created_by->is_nil()) {
            return fail(err("cell.storage_corrupt", "invalid world role row"));
        }
        if (!page.roles.empty() && !(page.roles.back().policy.name < name)) {
            return fail(err("cell.storage_corrupt", "world role page is not ordered"));
        }
        world::RoleView view;
        view.policy.name = name;
        view.policy.revision = static_cast<std::uint32_t>(*revision);
        view.policy.permissions = static_cast<world::PermissionMask>(*role_permissions);
        view.policy.max_delegation_depth = static_cast<std::uint8_t>(*depth);
        view.created_at = UnixMillis{*created};
        view.created_by = *created_by;
        page.roles.push_back(std::move(view));
    }
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return page;
}

Result<world::GrantPage> PostgresCellStore::list_world_grants(
    const world::GrantListRequest& request) {
    if (request.key.tenant.is_nil() || request.key.world.is_nil() ||
        request.reader.is_nil() || request.limit == 0 ||
        request.limit > world::max_world_grant_list_limit ||
        (request.after_grant && request.after_grant->is_nil()) ||
        !world::valid_grant_state(request.state) ||
        (request.principal && request.principal->is_nil()) ||
        (request.role_name && !world::valid_role_name(*request.role_name))) {
        return unexpected(err("world.invalid_command", "invalid world grant list request"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<world::GrantPage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };

    auto schema = require_world_schema(conn);
    if (!schema) return fail(schema.error());
    auto now = read_db_wall_ms(conn);
    if (!now) return fail(now.error());
    auto permissions = require_world_read_access(
        conn, request.key, request.reader, UnixMillis{*now});
    if (!permissions) return fail(permissions.error());

    Params params;
    params.add_id(request.key.tenant);
    params.add_id(request.key.world);
    if (request.after_grant) params.add_id(*request.after_grant);
    else params.add_null();
    params.add(std::string{world::grant_state_name(request.state)});
    if (request.principal) params.add_id(*request.principal);
    else params.add_null();
    params.add_i64(*now);
    if (request.role_name) params.add(std::string{*request.role_name});
    else params.add_null();
    params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
    auto rows = exec_params(conn,
        "SELECT g.grant_id, g.principal_id, g.role_name, g.role_revision, "
        "g.extra_permissions, g.parent_grant_id, g.delegation_depth, g.remaining_delegation, "
        "g.granted_by, g.issued_at_ms, g.expires_at_ms, g.revoked_at_ms, r.permissions "
        "FROM oly_cell.world_grants g JOIN oly_cell.world_roles r "
        "ON r.tenant_id = g.tenant_id AND r.world_id = g.world_id "
        "AND r.role_name = g.role_name AND r.revision = g.role_revision "
        "WHERE g.tenant_id = $1 AND g.world_id = $2 "
        "AND ($3::bytea IS NULL OR g.grant_id > $3::bytea) "
        "AND ($4::text = 'all' "
        "OR ($4::text = 'active' AND g.revoked_at_ms IS NULL "
        "AND (g.expires_at_ms IS NULL OR g.expires_at_ms > $6)) "
        "OR ($4::text = 'expired' AND g.revoked_at_ms IS NULL "
        "AND g.expires_at_ms IS NOT NULL AND g.expires_at_ms <= $6) "
        "OR ($4::text = 'revoked' AND g.revoked_at_ms IS NOT NULL)) "
        "AND ($5::bytea IS NULL OR g.principal_id = $5::bytea) "
        "AND ($7::text IS NULL OR g.role_name = $7::text) "
        "ORDER BY g.grant_id LIMIT $8", params);
    if (!rows) return fail(rows.error());

    const int count = PQntuples(*rows);
    if (count > static_cast<int>(request.limit) + 1) {
        return fail(err("cell.storage_corrupt", "world grant page exceeds lookahead"));
    }
    world::GrantPage page;
    page.truncated = count > static_cast<int>(request.limit);
    const int take = page.truncated ? static_cast<int>(request.limit) : count;
    page.grants.reserve(static_cast<std::size_t>(take));
    for (int i = 0; i < take; ++i) {
        auto grant_id = id_at<world::GrantId>(rows->get(), i, 0);
        auto principal = id_at<PrincipalId>(rows->get(), i, 1);
        const std::string role_name = text_at(rows->get(), i, 2);
        auto role_revision = i64_at(rows->get(), i, 3);
        auto extra = i64_at(rows->get(), i, 4);
        auto depth = i64_at(rows->get(), i, 6);
        auto remaining = i64_at(rows->get(), i, 7);
        auto granted_by = id_at<PrincipalId>(rows->get(), i, 8);
        auto issued = i64_at(rows->get(), i, 9);
        auto expires = optional_i64_at(rows->get(), i, 10);
        auto revoked = optional_i64_at(rows->get(), i, 11);
        auto role_permissions = i64_at(rows->get(), i, 12);
        if (!grant_id) return fail(grant_id.error());
        if (!principal) return fail(principal.error());
        if (!role_revision) return fail(role_revision.error());
        if (!extra) return fail(extra.error());
        if (!depth) return fail(depth.error());
        if (!remaining) return fail(remaining.error());
        if (!granted_by) return fail(granted_by.error());
        if (!issued) return fail(issued.error());
        if (!expires) return fail(expires.error());
        if (!revoked) return fail(revoked.error());
        if (!role_permissions) return fail(role_permissions.error());

        std::optional<world::GrantId> parent;
        if (!PQgetisnull(rows->get(), i, 5)) {
            auto parsed = id_at<world::GrantId>(rows->get(), i, 5);
            if (!parsed) return fail(parsed.error());
            if (parsed->is_nil()) {
                return fail(err("cell.storage_corrupt", "nil parent grant identifier"));
            }
            parent = *parsed;
        }
        if (grant_id->is_nil() || principal->is_nil() || granted_by->is_nil() ||
            !world::valid_role_name(role_name) || *role_revision <= 0 ||
            *role_revision > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) ||
            *extra < 0 ||
            !world::is_known_world_permission_mask(
                static_cast<world::PermissionMask>(*extra)) ||
            *depth < 0 ||
            *depth > static_cast<std::int64_t>(world::max_world_delegation_depth) ||
            *remaining < 0 ||
            *remaining > static_cast<std::int64_t>(world::max_world_delegation_depth) ||
            *issued < 0 || (*expires && **expires < 0) || (*revoked && **revoked < 0) ||
            *role_permissions <= 0 ||
            !world::valid_world_permission_mask(
                static_cast<world::PermissionMask>(*role_permissions))) {
            return fail(err("cell.storage_corrupt", "invalid world grant view row"));
        }
        if (!page.grants.empty() && !(page.grants.back().grant.id < *grant_id)) {
            return fail(err("cell.storage_corrupt", "world grant page is not ordered"));
        }

        world::Grant grant;
        grant.id = *grant_id;
        grant.principal = *principal;
        grant.role_name = role_name;
        grant.role_revision = static_cast<std::uint32_t>(*role_revision);
        grant.extra_permissions = static_cast<world::PermissionMask>(*extra);
        grant.parent_grant_id = parent;
        grant.delegation_depth = static_cast<std::uint8_t>(*depth);
        grant.remaining_delegation = static_cast<std::uint8_t>(*remaining);
        grant.granted_by = *granted_by;
        grant.issued_at = UnixMillis{*issued};
        if (*expires) grant.expires_at = UnixMillis{**expires};
        if (*revoked) grant.revoked_at = UnixMillis{**revoked};

        world::GrantView view;
        view.grant = grant;
        view.role_permissions = static_cast<world::PermissionMask>(*role_permissions);
        if (grant.revoked_at ||
            (grant.expires_at && grant.expires_at->value <= *now)) {
            view.effective_permissions = 0;
        } else {
            view.effective_permissions = world::combine_grant_permissions(
                view.role_permissions, grant.extra_permissions);
        }
        page.grants.push_back(std::move(view));
    }
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return page;
}

Result<world::OwnerPage> PostgresCellStore::list_world_owners(
    const world::OwnerListRequest& request) {
    if (request.key.tenant.is_nil() || request.key.world.is_nil() ||
        request.reader.is_nil() || request.limit == 0 ||
        request.limit > world::max_world_owner_list_limit ||
        (request.after_principal && request.after_principal->is_nil())) {
        return unexpected(err("world.invalid_command", "invalid world owner list request"));
    }

    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<world::OwnerPage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };

    auto schema = require_world_schema(conn);
    if (!schema) return fail(schema.error());
    auto now = read_db_wall_ms(conn);
    if (!now) return fail(now.error());
    auto permissions = require_world_read_access(
        conn, request.key, request.reader, UnixMillis{*now});
    if (!permissions) return fail(permissions.error());

    Params params;
    params.add_id(request.key.tenant);
    params.add_id(request.key.world);
    if (request.after_principal) params.add_id(*request.after_principal);
    else params.add_null();
    params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
    auto rows = exec_params(conn,
        "SELECT principal_id, granted_by, created_at_ms FROM oly_cell.world_owners "
        "WHERE tenant_id = $1 AND world_id = $2 "
        "AND ($3::bytea IS NULL OR principal_id > $3::bytea) "
        "ORDER BY principal_id LIMIT $4", params);
    if (!rows) return fail(rows.error());

    const int count = PQntuples(*rows);
    if (count > static_cast<int>(request.limit) + 1) {
        return fail(err("cell.storage_corrupt", "world owner page exceeds lookahead"));
    }
    world::OwnerPage page;
    page.truncated = count > static_cast<int>(request.limit);
    const int take = page.truncated ? static_cast<int>(request.limit) : count;
    page.owners.reserve(static_cast<std::size_t>(take));
    for (int i = 0; i < take; ++i) {
        auto principal = id_at<PrincipalId>(rows->get(), i, 0);
        auto granted_by = id_at<PrincipalId>(rows->get(), i, 1);
        auto created = i64_at(rows->get(), i, 2);
        if (!principal) return fail(principal.error());
        if (!granted_by) return fail(granted_by.error());
        if (!created) return fail(created.error());
        if (principal->is_nil() || granted_by->is_nil() || *created < 0) {
            return fail(err("cell.storage_corrupt", "invalid world owner row"));
        }
        if (!page.owners.empty() && !(page.owners.back().principal < *principal)) {
            return fail(err("cell.storage_corrupt", "world owner page is not ordered"));
        }
        world::OwnerEntry entry;
        entry.principal = *principal;
        entry.granted_by = *granted_by;
        entry.created_at = UnixMillis{*created};
        page.owners.push_back(entry);
    }
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return page;
}

scene::ScenePresenceOutcome PostgresCellStore::enter_scene(const scene::SceneEnterRequest& request) {
    auto key_ok = validate_scene_key(request.key);
    if (!key_ok) return NotCommitted{key_ok.error()};
    auto command_ok = validate_scene_command(request.key, request.principal, request.command,
                                             "scene.enter");
    if (!command_ok) return NotCommitted{command_ok.error()};
    auto digest_ok = validate_scene_digest(request.digest);
    if (!digest_ok) return NotCommitted{digest_ok.error()};
    if (!scene::valid_scene_lease_ttl_ms(request.ttl_ms)) {
        return NotCommitted{err("scene.invalid_lease_ttl")};
    }
    auto guard_ok = validate_scene_guard(request.key, request.guard);
    if (!guard_ok) return NotCommitted{guard_ok.error()};

    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> scene::ScenePresenceOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> scene::ScenePresenceOutcome {
        return UnknownCommit{request.command, std::move(error)};
    };

    auto schema = require_scene_schema(conn);
    if (!schema) return reject(schema.error());
    auto partition_ok = lock_scene_partition(conn, request.guard);
    if (!partition_ok) return reject(partition_ok.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return reject(now_value.error());
    const std::int64_t now = *now_value;
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{request.key.tenant, request.key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, request.key, expected_partition, SceneRowLock::update);
    if (!scene_row) return reject(scene_row.error());
    if (scene_row->lifecycle != Lifecycle::active) return reject(err("scene.lifecycle_denied"));
    auto allowed = require_scene_enter_access(conn, request.key, request.principal,
                                              UnixMillis{now}, scene::scene_perm_enter);
    if (!allowed) return reject(allowed.error());
    auto expiry = scene_lease_expiry(now, request.ttl_ms);
    if (!expiry) return reject(expiry.error());

    auto participant = read_scene_participant(conn, request.key, request.principal, true);
    if (!participant) return reject(participant.error());
    auto presence = read_scene_presence(conn, request.key, request.principal, true);
    if (!presence) return reject(presence.error());
    const bool participant_exists = participant && participant->has_value();
    const bool participant_present = participant_exists && (*participant)->present;
    const bool presence_exists = presence && presence->has_value();

    if (participant_present && presence_exists && (*presence)->expires_at_ms > now) {
        if ((*participant)->join_command == request.command.command &&
            (*participant)->join_digest_version ==
                static_cast<std::int64_t>(request.digest.version) &&
            (*participant)->join_digest_hash == request.digest.hash) {
            scene::ScenePresenceResult result;
            result.presence.key = request.key;
            result.presence.principal = request.principal;
            result.presence.generation = (*presence)->generation;
            result.presence.last_heartbeat_at = UnixMillis{(*presence)->last_heartbeat_ms};
            result.presence.expires_at = UnixMillis{(*presence)->expires_at_ms};
            result.replayed = true;
            auto attempt = try_commit(conn);
            if (attempt.drop_connection) lease->drop_connection();
            if (attempt.observation == PgCommitObservation::confirmed) return result;
            if (attempt.observation == PgCommitObservation::not_committed) {
                return NotCommitted{std::move(attempt.error)};
            }
            return unknown(std::move(attempt.error));
        }
        if ((*participant)->join_command == request.command.command) {
            return reject(err("cell.identity_conflict"));
        }
        return reject(err("scene.already_present"));
    }

    {
        Params count_params;
        count_params.add_id(request.key.tenant);
        count_params.add_id(request.key.world);
        count_params.add_id(request.key.scene);
        count_params.add_id(request.principal);
        count_params.add_i64(now);
        auto counted = exec_params(conn,
            "SELECT count(*) FROM oly_cell.scene_participants p "
            "WHERE p.tenant_id = $1 AND p.world_id = $2 AND p.scene_id = $3 "
            "AND p.state = 'present' AND p.principal_id <> $4 "
            "AND EXISTS (SELECT 1 FROM oly_cell.scene_presence pr "
            "WHERE pr.tenant_id = p.tenant_id AND pr.world_id = p.world_id "
            "AND pr.scene_id = p.scene_id AND pr.principal_id = p.principal_id "
            "AND pr.expires_at_ms > $5)",
            count_params);
        if (!counted) return reject(counted.error());
        if (PQntuples(*counted) != 1) {
            return reject(err("cell.storage_corrupt", "scene capacity count failed"));
        }
        auto active_count = i64_at(counted->get(), 0, 0);
        if (!active_count) return reject(active_count.error());
        if (*active_count < 0) {
            return reject(err("cell.storage_corrupt", "negative scene capacity count"));
        }
        if (static_cast<std::uint64_t>(*active_count) >=
            static_cast<std::uint64_t>(scene_row->capacity)) {
            return reject(err("scene.capacity_exceeded"));
        }
    }

    if (!participant_exists) {
        Params insert;
        insert.add_id(request.key.tenant);
        insert.add_id(request.key.world);
        insert.add_id(request.key.scene);
        insert.add_id(request.principal);
        insert.add_id(request.command.command);
        insert.add_i64(static_cast<std::int64_t>(request.digest.version));
        insert.add_content(request.digest.hash);
        insert.add_i64(now);
        auto inserted = exec_params(conn,
            "INSERT INTO oly_cell.scene_participants (tenant_id, world_id, scene_id, principal_id, "
            "state, join_command_id, join_digest_version, join_digest_hash, joined_at_ms, "
            "left_command_id, left_digest_version, left_digest_hash, left_at_ms, updated_at_ms) "
            "VALUES ($1, $2, $3, $4, 'present', $5, $6, $7, $8, NULL, NULL, NULL, NULL, $8)",
            insert);
        if (!inserted) return reject(inserted.error());
    } else if (participant_present) {
        Params transition;
        transition.add_id(request.key.tenant);
        transition.add_id(request.key.world);
        transition.add_id(request.key.scene);
        transition.add_id(request.principal);
        transition.add_id(request.command.command);
        transition.add_i64(static_cast<std::int64_t>(request.digest.version));
        transition.add_content(request.digest.hash);
        transition.add_i64(now);
        transition.add_i64(now);
        auto left = exec_params(conn,
            "UPDATE oly_cell.scene_participants SET state = 'left', left_command_id = $5, "
            "left_digest_version = $6, left_digest_hash = $7, left_at_ms = $8, "
            "updated_at_ms = $9 WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 "
            "AND principal_id = $4 AND state = 'present' RETURNING 1",
            transition);
        if (!left) return reject(left.error());
        if (PQntuples(*left) != 1) {
            return reject(err("cell.storage_corrupt",
                              "scene participant rejoin boundary failed"));
        }
        Params rejoin;
        rejoin.add_id(request.key.tenant);
        rejoin.add_id(request.key.world);
        rejoin.add_id(request.key.scene);
        rejoin.add_id(request.principal);
        rejoin.add_id(request.command.command);
        rejoin.add_i64(static_cast<std::int64_t>(request.digest.version));
        rejoin.add_content(request.digest.hash);
        rejoin.add_i64(now);
        auto rejoined = exec_params(conn,
            "UPDATE oly_cell.scene_participants SET state = 'present', "
            "join_command_id = $5, join_digest_version = $6, join_digest_hash = $7, "
            "joined_at_ms = $8, left_command_id = NULL, left_digest_version = NULL, "
            "left_digest_hash = NULL, left_at_ms = NULL, updated_at_ms = $8 "
            "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND principal_id = $4 "
            "AND state = 'left' RETURNING 1",
            rejoin);
        if (!rejoined) return reject(rejoined.error());
        if (PQntuples(*rejoined) != 1) {
            return reject(err("cell.storage_corrupt", "scene participant rejoin failed"));
        }
    } else {
        Params rejoin;
        rejoin.add_id(request.key.tenant);
        rejoin.add_id(request.key.world);
        rejoin.add_id(request.key.scene);
        rejoin.add_id(request.principal);
        rejoin.add_id(request.command.command);
        rejoin.add_i64(static_cast<std::int64_t>(request.digest.version));
        rejoin.add_content(request.digest.hash);
        rejoin.add_i64(now);
        auto rejoined = exec_params(conn,
            "UPDATE oly_cell.scene_participants SET state = 'present', "
            "join_command_id = $5, join_digest_version = $6, join_digest_hash = $7, "
            "joined_at_ms = $8, left_command_id = NULL, left_digest_version = NULL, "
            "left_digest_hash = NULL, left_at_ms = NULL, updated_at_ms = $8 "
            "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND principal_id = $4 "
            "AND state = 'left' RETURNING 1",
            rejoin);
        if (!rejoined) return reject(rejoined.error());
        if (PQntuples(*rejoined) != 1) {
            return reject(err("cell.storage_corrupt", "scene participant rejoin failed"));
        }
    }

    const std::uint64_t previous_generation = presence_exists ? (*presence)->generation : 0;
    if (previous_generation >=
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return reject(err("scene.lease_generation_exhausted"));
    }
    const std::uint64_t new_generation = previous_generation + 1;
    if (presence_exists) {
        Params update;
        update.add_id(request.key.tenant);
        update.add_id(request.key.world);
        update.add_id(request.key.scene);
        update.add_id(request.principal);
        update.add_i64(static_cast<std::int64_t>(new_generation));
        update.add_i64(now);
        update.add_i64(*expiry);
        auto updated = exec_params(conn,
            "UPDATE oly_cell.scene_presence SET generation = $5, last_heartbeat_ms = $6, "
            "expires_at_ms = $7, last_heartbeat_command_id = NULL, "
            "last_heartbeat_digest_version = NULL, last_heartbeat_digest_hash = NULL "
            "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 "
            "AND principal_id = $4 RETURNING generation",
            update);
        if (!updated) return reject(updated.error());
        if (PQntuples(*updated) != 1) {
            return reject(err("cell.storage_corrupt", "scene presence update failed"));
        }
        auto stored_generation = i64_at(updated->get(), 0, 0);
        if (!stored_generation) return reject(stored_generation.error());
        if (static_cast<std::uint64_t>(*stored_generation) != new_generation) {
            return reject(err("cell.storage_corrupt", "scene presence generation mismatch"));
        }
    } else {
        Params insert;
        insert.add_id(request.key.tenant);
        insert.add_id(request.key.world);
        insert.add_id(request.key.scene);
        insert.add_id(request.principal);
        insert.add_i64(static_cast<std::int64_t>(new_generation));
        insert.add_i64(now);
        insert.add_i64(*expiry);
        auto inserted = exec_params(conn,
            "INSERT INTO oly_cell.scene_presence (tenant_id, world_id, scene_id, principal_id, "
            "generation, last_heartbeat_ms, expires_at_ms) VALUES ($1, $2, $3, $4, $5, $6, $7)",
            insert);
        if (!inserted) return reject(inserted.error());
    }

    scene::ScenePresenceResult result;
    result.presence.key = request.key;
    result.presence.principal = request.principal;
    result.presence.generation = new_generation;
    result.presence.last_heartbeat_at = UnixMillis{now};
    result.presence.expires_at = UnixMillis{*expiry};
    result.replayed = false;
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }
    return result;
}

scene::ScenePresenceOutcome PostgresCellStore::heartbeat_scene(
    const scene::SceneHeartbeatRequest& request) {
    auto key_ok = validate_scene_key(request.key);
    if (!key_ok) return NotCommitted{key_ok.error()};
    auto command_ok = validate_scene_command(request.key, request.principal, request.command,
                                             "scene.heartbeat");
    if (!command_ok) return NotCommitted{command_ok.error()};
    auto digest_ok = validate_scene_digest(request.digest);
    if (!digest_ok) return NotCommitted{digest_ok.error()};
    if (!scene::valid_scene_lease_ttl_ms(request.ttl_ms)) {
        return NotCommitted{err("scene.invalid_lease_ttl")};
    }
    auto guard_ok = validate_scene_guard(request.key, request.guard);
    if (!guard_ok) return NotCommitted{guard_ok.error()};

    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> scene::ScenePresenceOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> scene::ScenePresenceOutcome {
        return UnknownCommit{request.command, std::move(error)};
    };

    auto schema = require_scene_schema(conn);
    if (!schema) return reject(schema.error());
    auto partition_ok = lock_scene_partition(conn, request.guard);
    if (!partition_ok) return reject(partition_ok.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return reject(now_value.error());
    const std::int64_t now = *now_value;
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{request.key.tenant, request.key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, request.key, expected_partition, SceneRowLock::share);
    if (!scene_row) return reject(scene_row.error());
    if (scene_row->lifecycle != Lifecycle::active) return reject(err("scene.lifecycle_denied"));
    auto allowed = require_scene_enter_access(conn, request.key, request.principal,
                                              UnixMillis{now}, scene::scene_perm_enter);
    if (!allowed) return reject(allowed.error());

    auto participant = read_scene_participant(conn, request.key, request.principal, false);
    if (!participant) return reject(participant.error());
    if (!participant || !*participant || !(*participant)->present) {
        return reject(err("scene.not_present"));
    }
    auto presence = read_scene_presence(conn, request.key, request.principal, true);
    if (!presence) return reject(presence.error());
    if (!presence || !*presence) return reject(err("scene.lease_expired"));
    const ScenePresenceRow& current = **presence;
    if (current.last_heartbeat_command &&
        *current.last_heartbeat_command == request.command.command) {
        const bool same_digest =
            current.last_heartbeat_digest_version &&
            *current.last_heartbeat_digest_version ==
                static_cast<std::int64_t>(request.digest.version) &&
            current.last_heartbeat_digest_hash &&
            *current.last_heartbeat_digest_hash == request.digest.hash;
        if (!same_digest) return reject(err("scene.identity_conflict"));
        scene::ScenePresenceResult result;
        result.presence.key = request.key;
        result.presence.principal = request.principal;
        result.presence.generation = current.generation;
        result.presence.last_heartbeat_at = UnixMillis{current.last_heartbeat_ms};
        result.presence.expires_at = UnixMillis{current.expires_at_ms};
        result.replayed = true;
        auto attempt = try_commit(conn);
        if (attempt.drop_connection) lease->drop_connection();
        if (attempt.observation == PgCommitObservation::confirmed) return result;
        if (attempt.observation == PgCommitObservation::not_committed) {
            return NotCommitted{std::move(attempt.error)};
        }
        return unknown(std::move(attempt.error));
    }
    if (current.generation != request.expected_generation) {
        return reject(err("scene.stale_lease"));
    }
    if (current.expires_at_ms <= now) return reject(err("scene.lease_expired"));
    if (current.generation >=
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return reject(err("scene.lease_generation_exhausted"));
    }
    auto expiry = scene_lease_expiry(now, request.ttl_ms);
    if (!expiry) return reject(expiry.error());
    const std::uint64_t new_generation = current.generation + 1;
    Params update;
    update.add_id(request.key.tenant);
    update.add_id(request.key.world);
    update.add_id(request.key.scene);
    update.add_id(request.principal);
    update.add_i64(static_cast<std::int64_t>(new_generation));
    update.add_i64(now);
    update.add_i64(*expiry);
    update.add_id(request.command.command);
    update.add_i64(static_cast<std::int64_t>(request.digest.version));
    update.add_content(request.digest.hash);
    update.add_i64(static_cast<std::int64_t>(current.generation));
    auto updated = exec_params(conn,
        "UPDATE oly_cell.scene_presence SET generation = $5, last_heartbeat_ms = $6, "
        "expires_at_ms = $7, last_heartbeat_command_id = $8, "
        "last_heartbeat_digest_version = $9, last_heartbeat_digest_hash = $10 "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 "
        "AND principal_id = $4 AND generation = $11 "
        "RETURNING generation, last_heartbeat_ms, expires_at_ms",
        update);
    if (!updated) return reject(updated.error());
    if (PQntuples(*updated) != 1) {
        return reject(err("cell.storage_corrupt", "scene heartbeat update failed"));
    }
    auto stored_generation = i64_at(updated->get(), 0, 0);
    auto stored_last = i64_at(updated->get(), 0, 1);
    auto stored_expires = i64_at(updated->get(), 0, 2);
    if (!stored_generation) return reject(stored_generation.error());
    if (!stored_last) return reject(stored_last.error());
    if (!stored_expires) return reject(stored_expires.error());
    if (static_cast<std::uint64_t>(*stored_generation) != new_generation ||
        *stored_last != now || *stored_expires != *expiry) {
        return reject(err("cell.storage_corrupt", "scene heartbeat update mismatch"));
    }

    scene::ScenePresenceResult result;
    result.presence.key = request.key;
    result.presence.principal = request.principal;
    result.presence.generation = new_generation;
    result.presence.last_heartbeat_at = UnixMillis{now};
    result.presence.expires_at = UnixMillis{*expiry};
    result.replayed = false;
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }
    return result;
}

scene::SceneLeaveOutcome PostgresCellStore::leave_scene(const scene::SceneLeaveRequest& request) {
    auto key_ok = validate_scene_key(request.key);
    if (!key_ok) return NotCommitted{key_ok.error()};
    auto command_ok = validate_scene_command(request.key, request.principal, request.command,
                                             "scene.leave");
    if (!command_ok) return NotCommitted{command_ok.error()};
    auto digest_ok = validate_scene_digest(request.digest);
    if (!digest_ok) return NotCommitted{digest_ok.error()};
    auto guard_ok = validate_scene_guard(request.key, request.guard);
    if (!guard_ok) return NotCommitted{guard_ok.error()};

    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> scene::SceneLeaveOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> scene::SceneLeaveOutcome {
        return UnknownCommit{request.command, std::move(error)};
    };

    auto schema = require_scene_schema(conn);
    if (!schema) return reject(schema.error());
    auto partition_ok = lock_scene_partition(conn, request.guard);
    if (!partition_ok) return reject(partition_ok.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return reject(now_value.error());
    const std::int64_t now = *now_value;
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{request.key.tenant, request.key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, request.key, expected_partition, SceneRowLock::update);
    if (!scene_row) return reject(scene_row.error());
    if (scene_row->lifecycle != Lifecycle::active) return reject(err("scene.lifecycle_denied"));
    auto allowed = require_scene_enter_access(conn, request.key, request.principal,
                                              UnixMillis{now}, scene::scene_perm_enter);
    if (!allowed) return reject(allowed.error());

    auto participant = read_scene_participant(conn, request.key, request.principal, true);
    if (!participant) return reject(participant.error());
    if (!participant || !*participant) return reject(err("scene.not_present"));
    const SceneParticipantRow& p = **participant;
    if (!p.present) {
        if (p.left_command && *p.left_command == request.command.command &&
            p.left_digest_version &&
            *p.left_digest_version == static_cast<std::int64_t>(request.digest.version) &&
            p.left_digest_hash && *p.left_digest_hash == request.digest.hash) {
            scene::SceneLeaveResult result;
            result.replayed = true;
            auto attempt = try_commit(conn);
            if (attempt.drop_connection) lease->drop_connection();
            if (attempt.observation == PgCommitObservation::confirmed) return result;
            if (attempt.observation == PgCommitObservation::not_committed) {
                return NotCommitted{std::move(attempt.error)};
            }
            return unknown(std::move(attempt.error));
        }
        if (p.left_command && *p.left_command == request.command.command) {
            return reject(err("cell.identity_conflict"));
        }
        return reject(err("scene.not_present"));
    }

    Params delete_params;
    delete_params.add_id(request.key.tenant);
    delete_params.add_id(request.key.world);
    delete_params.add_id(request.key.scene);
    delete_params.add_id(request.principal);
    auto deleted = exec_params(conn,
        "DELETE FROM oly_cell.scene_presence WHERE tenant_id = $1 AND world_id = $2 "
        "AND scene_id = $3 AND principal_id = $4",
        delete_params);
    if (!deleted) return reject(deleted.error());

    Params update;
    update.add_id(request.key.tenant);
    update.add_id(request.key.world);
    update.add_id(request.key.scene);
    update.add_id(request.principal);
    update.add_id(request.command.command);
    update.add_i64(static_cast<std::int64_t>(request.digest.version));
    update.add_content(request.digest.hash);
    update.add_i64(now);
    auto updated = exec_params(conn,
        "UPDATE oly_cell.scene_participants SET state = 'left', left_command_id = $5, "
        "left_digest_version = $6, left_digest_hash = $7, left_at_ms = $8, updated_at_ms = $8 "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND principal_id = $4 "
        "AND state = 'present' RETURNING 1",
        update);
    if (!updated) return reject(updated.error());
    if (PQntuples(*updated) != 1) {
        return reject(err("cell.storage_corrupt", "scene participant leave update failed"));
    }
    scene::SceneLeaveResult result;
    result.replayed = false;
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }
    return result;
}

scene::SceneMessageOutcome PostgresCellStore::send_scene_message(
    const scene::SceneMessageSendRequest& request) {
    auto key_ok = validate_scene_key(request.key);
    if (!key_ok) return NotCommitted{key_ok.error()};
    auto command_ok = validate_scene_command(request.key, request.sender, request.command,
                                             "scene.message.send");
    if (!command_ok) return NotCommitted{command_ok.error()};
    auto digest_ok = validate_scene_digest(request.digest);
    if (!digest_ok) return NotCommitted{digest_ok.error()};
    if (request.body.size() > scene::max_scene_message_body_bytes) {
        return NotCommitted{err("scene.invalid_message")};
    }
    auto guard_ok = validate_scene_guard(request.key, request.guard);
    if (!guard_ok) return NotCommitted{guard_ok.error()};
    auto message_id = scene::scene_message_id_for(request.command);
    if (!message_id) return NotCommitted{message_id.error()};

    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> scene::SceneMessageOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> scene::SceneMessageOutcome {
        return UnknownCommit{request.command, std::move(error)};
    };

    auto schema = require_scene_schema(conn);
    if (!schema) return reject(schema.error());
    auto partition_ok = lock_scene_partition(conn, request.guard);
    if (!partition_ok) return reject(partition_ok.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return reject(now_value.error());
    const std::int64_t now = *now_value;
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{request.key.tenant, request.key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, request.key, expected_partition, SceneRowLock::update);
    if (!scene_row) return reject(scene_row.error());
    if (scene_row->lifecycle != Lifecycle::active) return reject(err("scene.lifecycle_denied"));
    auto allowed = require_scene_enter_access(conn, request.key, request.sender,
                                              UnixMillis{now}, scene::scene_perm_speak);
    if (!allowed) return reject(allowed.error());

    auto participant = read_scene_participant(conn, request.key, request.sender, false);
    if (!participant) return reject(participant.error());
    if (!participant || !*participant || !(*participant)->present) {
        return reject(err("scene.presence_required"));
    }
    auto presence = read_scene_presence(conn, request.key, request.sender, false);
    if (!presence) return reject(presence.error());
    if (!presence || !*presence || (*presence)->expires_at_ms <= now) {
        return reject(err("scene.presence_required"));
    }

    Params existing_params;
    existing_params.add_id(request.key.tenant);
    existing_params.add_id(request.key.world);
    existing_params.add_id(request.key.scene);
    existing_params.add_id(request.command.command);
    existing_params.add_id(*message_id);
    auto existing = exec_params(conn,
        "SELECT seq, message_id, sender_principal_id, command_id, digest_version, digest_hash, "
        "body, created_at_ms FROM oly_cell.scene_messages "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 "
        "AND (command_id = $4 OR message_id = $5) ORDER BY seq LIMIT 2",
        existing_params);
    if (!existing) return reject(existing.error());
    const int existing_count = PQntuples(*existing);
    if (existing_count > 1) return reject(err("scene.identity_conflict"));
    if (existing_count == 1) {
        const PGresult* r = existing->get();
        auto stored_seq = i64_at(r, 0, 0);
        auto stored_id = id_at<scene::SceneMessageId>(r, 0, 1);
        auto stored_sender = id_at<PrincipalId>(r, 0, 2);
        auto stored_command = id_at<CommandId>(r, 0, 3);
        auto stored_version = i64_at(r, 0, 4);
        auto stored_hash = content_at(r, 0, 5);
        auto stored_body = bytea_at(r, 0, 6);
        auto stored_created = i64_at(r, 0, 7);
        if (!stored_seq) return reject(stored_seq.error());
        if (!stored_id) return reject(stored_id.error());
        if (!stored_sender) return reject(stored_sender.error());
        if (!stored_command) return reject(stored_command.error());
        if (!stored_version) return reject(stored_version.error());
        if (!stored_hash) return reject(stored_hash.error());
        if (!stored_body) return reject(stored_body.error());
        if (!stored_created) return reject(stored_created.error());
        if (*stored_seq <= 0 || stored_id->is_nil() || stored_sender->is_nil() ||
            stored_command->is_nil() || *stored_version <= 0 || stored_hash->is_nil() ||
            *stored_created < 0 || stored_body->size() > scene::max_scene_message_body_bytes) {
            return reject(err("cell.storage_corrupt", "invalid scene message row"));
        }
        const bool matches =
            *stored_id == *message_id && *stored_sender == request.sender &&
            *stored_command == request.command.command &&
            *stored_version == static_cast<std::int64_t>(request.digest.version) &&
            *stored_hash == request.digest.hash && *stored_body == request.body;
        if (!matches) return reject(err("scene.identity_conflict"));
        scene::SceneMessageResult result;
        result.message.id = *stored_id;
        result.message.key = request.key;
        result.message.seq = static_cast<std::uint64_t>(*stored_seq);
        result.message.sender = *stored_sender;
        result.message.body = std::move(*stored_body);
        result.message.created_at = UnixMillis{*stored_created};
        result.replayed = true;
        auto attempt = try_commit(conn);
        if (attempt.drop_connection) lease->drop_connection();
        if (attempt.observation == PgCommitObservation::confirmed) return result;
        if (attempt.observation == PgCommitObservation::not_committed) {
            return NotCommitted{std::move(attempt.error)};
        }
        return unknown(std::move(attempt.error));
    }

    if (scene_row->next_message_seq >=
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return reject(err("scene.sequence_exhausted"));
    }
    const std::uint64_t next_seq = scene_row->next_message_seq + 1;
    Params seq_update;
    seq_update.add_id(request.key.tenant);
    seq_update.add_id(request.key.world);
    seq_update.add_id(request.key.scene);
    seq_update.add_i64(static_cast<std::int64_t>(next_seq));
    seq_update.add_i64(static_cast<std::int64_t>(scene_row->next_message_seq));
    auto seq_updated = exec_params(conn,
        "UPDATE oly_cell.scenes SET next_message_seq = $4 "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND next_message_seq = $5 "
        "RETURNING next_message_seq",
        seq_update);
    if (!seq_updated) return reject(seq_updated.error());
    if (PQntuples(*seq_updated) != 1) {
        return reject(err("cell.storage_corrupt", "scene message sequence update failed"));
    }
    auto stored_next = i64_at(seq_updated->get(), 0, 0);
    if (!stored_next) return reject(stored_next.error());
    if (static_cast<std::uint64_t>(*stored_next) != next_seq) {
        return reject(err("cell.storage_corrupt", "scene message sequence mismatch"));
    }

    Params insert;
    insert.add_id(request.key.tenant);
    insert.add_id(request.key.world);
    insert.add_id(request.key.scene);
    insert.add_i64(static_cast<std::int64_t>(next_seq));
    insert.add_id(*message_id);
    insert.add_id(request.sender);
    insert.add_id(request.command.command);
    insert.add_i64(static_cast<std::int64_t>(request.digest.version));
    insert.add_content(request.digest.hash);
    insert.add_bytes(request.body);
    insert.add_i64(now);
    auto inserted = exec_params(conn,
        "INSERT INTO oly_cell.scene_messages (tenant_id, world_id, scene_id, seq, message_id, "
        "sender_principal_id, command_id, digest_version, digest_hash, body, created_at_ms) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11)",
        insert);
    if (!inserted) {
        if (inserted.error().code == "scene.identity_conflict") {
            return reject(err("scene.identity_conflict"));
        }
        return reject(inserted.error());
    }

    scene::SceneMessageResult result;
    result.message.id = *message_id;
    result.message.key = request.key;
    result.message.seq = next_seq;
    result.message.sender = request.sender;
    result.message.body = request.body;
    result.message.created_at = UnixMillis{now};
    result.replayed = false;
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }
    return result;
}

Result<scene::SceneView> PostgresCellStore::get_scene(const scene::SceneKey& key,
                                                      PrincipalId reader) {
    auto key_ok = validate_scene_key(key);
    if (!key_ok) return unexpected(key_ok.error());
    if (reader.is_nil()) return unexpected(err("scene.invalid_command"));
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<scene::SceneView> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto schema = require_scene_schema(conn);
    if (!schema) return fail(schema.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return fail(now_value.error());
    auto allowed = require_scene_read_access(conn, key, reader, UnixMillis{*now_value});
    if (!allowed) return fail(allowed.error());
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{key.tenant, key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, key, expected_partition, SceneRowLock::none);
    if (!scene_row) return fail(scene_row.error());
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return std::move(*scene_row);
}

Result<scene::ScenePage> PostgresCellStore::list_scenes(
    const scene::SceneListRequest& request) {
    const world::WorldKey& key = request.world;
    const PrincipalId reader = request.reader;
    if (key.tenant.is_nil() || key.world.is_nil() || reader.is_nil() ||
        request.limit == 0 || request.limit > scene::max_scene_list_limit ||
        (request.after_scene && request.after_scene->is_nil()) ||
        (request.lifecycle &&
         (static_cast<int>(*request.lifecycle) < static_cast<int>(cell::Lifecycle::active) ||
          static_cast<int>(*request.lifecycle) > static_cast<int>(cell::Lifecycle::archived))) ||
        (request.title_prefix && !scene::valid_scene_title(*request.title_prefix))) {
        return unexpected(err("scene.invalid_scene"));
    }
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<scene::ScenePage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto schema = require_scene_schema(conn);
    if (!schema) return fail(schema.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return fail(now_value.error());
    const world::PermissionMask allowed_mask =
        world::perm_read_world | world::perm_create_scene | world::perm_enter_scene;
    auto allowed = require_scene_world_access(conn, key, reader, UnixMillis{*now_value},
                                              allowed_mask);
    if (!allowed) return fail(allowed.error());
    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    if (request.after_scene) params.add_id(*request.after_scene);
    else params.add_null();
    if (request.lifecycle) params.add(std::string{text_of(*request.lifecycle)});
    else params.add_null();
    if (request.title_prefix) params.add(std::string{*request.title_prefix});
    else params.add_null();
    params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
    auto rows = exec_params(conn,
        "SELECT scene_id, partition_id, title, capacity, lifecycle::text, revision, "
        "next_message_seq, created_at_ms, created_by, updated_at_ms, updated_by "
        "FROM oly_cell.scenes WHERE tenant_id = $1 AND world_id = $2 "
        "AND ($3::bytea IS NULL OR scene_id > $3::bytea) "
        "AND ($4::text IS NULL OR lifecycle::text = $4) "
        "AND ($5::text IS NULL OR starts_with(title, $5::text)) "
        "ORDER BY scene_id LIMIT $6",
        params);
    if (!rows) return fail(rows.error());
    const int count = PQntuples(*rows);
    if (static_cast<std::uint64_t>(count) >
        static_cast<std::uint64_t>(request.limit) + 1) {
        return fail(err("cell.storage_corrupt", "scene list row count exceeds limit"));
    }
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(key)).value);
    scene::ScenePage page;
    page.truncated = static_cast<std::uint64_t>(count) > request.limit;
    const int take = static_cast<int>(
        std::min<std::uint64_t>(static_cast<std::uint64_t>(count), request.limit));
    page.scenes.reserve(static_cast<std::size_t>(take));
    for (int i = 0; i < take; ++i) {
        auto scene_id = id_at<scene::SceneId>(rows->get(), i, 0);
        if (!scene_id) return fail(scene_id.error());
        if (scene_id->is_nil()) {
            return fail(err("cell.storage_corrupt", "nil scene identifier"));
        }
        if (request.after_scene && !(*request.after_scene < *scene_id)) {
            return fail(err("cell.storage_corrupt", "scene list cursor order violated"));
        }
        const scene::SceneKey row_key{key.tenant, key.world, *scene_id};
        auto view = parse_scene_view_row(rows->get(), i, row_key, expected_partition);
        if (!view) return fail(view.error());
        page.scenes.push_back(std::move(*view));
    }
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return page;
}

Result<scene::SceneParticipantPage> PostgresCellStore::list_scene_participants(
    const scene::SceneParticipantListRequest& request) {
    const scene::SceneKey& key = request.key;
    auto key_ok = validate_scene_key(key);
    if (!key_ok) return unexpected(key_ok.error());
    if (request.reader.is_nil() || request.limit == 0 ||
        request.limit > scene::max_scene_member_list_limit ||
        (request.after_principal && request.after_principal->is_nil())) {
        return unexpected(err("cell.invalid_command", "invalid scene participant list request"));
    }
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<scene::SceneParticipantPage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto schema = require_scene_schema(conn);
    if (!schema) return fail(schema.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return fail(now_value.error());
    const std::int64_t now = *now_value;
    auto allowed = require_scene_read_access(conn, key, request.reader, UnixMillis{now});
    if (!allowed) return fail(allowed.error());
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{key.tenant, key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, key, expected_partition, SceneRowLock::none);
    if (!scene_row) return fail(scene_row.error());

    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    params.add_id(key.scene);
    params.add_i64(now);
    if (request.after_principal) params.add_id(*request.after_principal);
    else params.add_null();
    params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
    auto rows = exec_params(conn,
        "SELECT p.principal_id, p.state::text, p.joined_at_ms, p.left_at_ms, "
        "pr.generation, pr.last_heartbeat_ms, pr.expires_at_ms "
        "FROM oly_cell.scene_participants p "
        "LEFT JOIN oly_cell.scene_presence pr ON pr.tenant_id = p.tenant_id "
        "AND pr.world_id = p.world_id AND pr.scene_id = p.scene_id "
        "AND pr.principal_id = p.principal_id AND pr.expires_at_ms > $4 "
        "WHERE p.tenant_id = $1 AND p.world_id = $2 AND p.scene_id = $3 "
        "AND ($5::bytea IS NULL OR p.principal_id > $5::bytea) "
        "ORDER BY p.principal_id LIMIT $6",
        params);
    if (!rows) return fail(rows.error());
    const int count = PQntuples(*rows);
    if (count > static_cast<int>(request.limit) + 1) {
        return fail(err("cell.storage_corrupt", "scene participant page exceeds lookahead"));
    }
    scene::SceneParticipantPage page;
    page.truncated = count > static_cast<int>(request.limit);
    const int take = page.truncated ? static_cast<int>(request.limit) : count;
    page.participants.reserve(static_cast<std::size_t>(take));
    for (int i = 0; i < take; ++i) {
        auto principal = id_at<PrincipalId>(rows->get(), i, 0);
        const std::string state = text_at(rows->get(), i, 1);
        auto joined_at = i64_at(rows->get(), i, 2);
        auto left_at = optional_i64_at(rows->get(), i, 3);
        auto generation = optional_i64_at(rows->get(), i, 4);
        auto last_heartbeat = optional_i64_at(rows->get(), i, 5);
        auto expires = optional_i64_at(rows->get(), i, 6);
        if (!principal) return fail(principal.error());
        if (!joined_at) return fail(joined_at.error());
        if (!left_at) return fail(left_at.error());
        if (!generation) return fail(generation.error());
        if (!last_heartbeat) return fail(last_heartbeat.error());
        if (!expires) return fail(expires.error());
        if (principal->is_nil() || *joined_at < 0 ||
            (state != "present" && state != "left")) {
            return fail(err("cell.storage_corrupt", "invalid scene participant view row"));
        }
        if (!page.participants.empty() &&
            !(page.participants.back().principal < *principal)) {
            return fail(err("cell.storage_corrupt", "scene participant page is not ordered"));
        }
        const bool present = state == "present";
        if (present) {
            if (left_at->has_value()) {
                return fail(err("cell.storage_corrupt",
                                "present participant has leave timestamp"));
            }
        } else if (!left_at->has_value() || **left_at < *joined_at) {
            return fail(err("cell.storage_corrupt", "left participant lacks valid leave timestamp"));
        }
        std::optional<scene::ScenePresenceView> presence;
        const bool any_presence = generation->has_value() || last_heartbeat->has_value() ||
                                  expires->has_value();
        if (any_presence) {
            if (!generation->has_value() || !last_heartbeat->has_value() ||
                !expires->has_value()) {
                return fail(err("cell.storage_corrupt", "partial scene presence columns"));
            }
            if (**generation <= 0 || **last_heartbeat < 0 || **expires < 0 ||
                **expires <= **last_heartbeat) {
                return fail(err("cell.storage_corrupt", "invalid scene presence view row"));
            }
            if (present) {
                scene::ScenePresenceView presence_view;
                presence_view.key = key;
                presence_view.principal = *principal;
                presence_view.generation = static_cast<std::uint64_t>(**generation);
                presence_view.last_heartbeat_at = UnixMillis{**last_heartbeat};
                presence_view.expires_at = UnixMillis{**expires};
                presence = presence_view;
            }
        }
        scene::SceneParticipantView view;
        view.key = key;
        view.principal = *principal;
        // A stored 'present' participant is only actively present while its lease is live.
        view.present = present && presence.has_value();
        view.joined_at = UnixMillis{*joined_at};
        if (left_at->has_value()) view.left_at = UnixMillis{**left_at};
        view.presence = presence;
        page.participants.push_back(std::move(view));
    }
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return page;
}

Result<scene::ScenePresencePage> PostgresCellStore::list_scene_presence(
    const scene::ScenePresenceListRequest& request) {
    const scene::SceneKey& key = request.key;
    auto key_ok = validate_scene_key(key);
    if (!key_ok) return unexpected(key_ok.error());
    if (request.reader.is_nil() || request.limit == 0 ||
        request.limit > scene::max_scene_member_list_limit ||
        (request.after_principal && request.after_principal->is_nil())) {
        return unexpected(err("cell.invalid_command", "invalid scene presence list request"));
    }
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<scene::ScenePresencePage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto schema = require_scene_schema(conn);
    if (!schema) return fail(schema.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return fail(now_value.error());
    const std::int64_t now = *now_value;
    auto allowed = require_scene_read_access(conn, key, request.reader, UnixMillis{now});
    if (!allowed) return fail(allowed.error());
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{key.tenant, key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, key, expected_partition, SceneRowLock::none);
    if (!scene_row) return fail(scene_row.error());

    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    params.add_id(key.scene);
    params.add_i64(now);
    if (request.after_principal) params.add_id(*request.after_principal);
    else params.add_null();
    params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
    auto rows = exec_params(conn,
        "SELECT pr.principal_id, pr.generation, pr.last_heartbeat_ms, pr.expires_at_ms "
        "FROM oly_cell.scene_presence pr JOIN oly_cell.scene_participants p "
        "ON p.tenant_id = pr.tenant_id AND p.world_id = pr.world_id "
        "AND p.scene_id = pr.scene_id AND p.principal_id = pr.principal_id "
        "WHERE pr.tenant_id = $1 AND pr.world_id = $2 AND pr.scene_id = $3 "
        "AND p.state = 'present' AND pr.expires_at_ms > $4 "
        "AND ($5::bytea IS NULL OR pr.principal_id > $5::bytea) "
        "ORDER BY pr.principal_id LIMIT $6",
        params);
    if (!rows) return fail(rows.error());
    const int count = PQntuples(*rows);
    if (count > static_cast<int>(request.limit) + 1) {
        return fail(err("cell.storage_corrupt", "scene presence page exceeds lookahead"));
    }
    scene::ScenePresencePage page;
    page.truncated = count > static_cast<int>(request.limit);
    const int take = page.truncated ? static_cast<int>(request.limit) : count;
    page.presence.reserve(static_cast<std::size_t>(take));
    for (int i = 0; i < take; ++i) {
        auto principal = id_at<PrincipalId>(rows->get(), i, 0);
        auto generation = i64_at(rows->get(), i, 1);
        auto last_heartbeat = i64_at(rows->get(), i, 2);
        auto expires = i64_at(rows->get(), i, 3);
        if (!principal) return fail(principal.error());
        if (!generation) return fail(generation.error());
        if (!last_heartbeat) return fail(last_heartbeat.error());
        if (!expires) return fail(expires.error());
        if (principal->is_nil() || *generation <= 0 || *last_heartbeat < 0 || *expires < 0 ||
            *expires <= *last_heartbeat) {
            return fail(err("cell.storage_corrupt", "invalid scene presence view row"));
        }
        if (!page.presence.empty() && !(page.presence.back().principal < *principal)) {
            return fail(err("cell.storage_corrupt", "scene presence page is not ordered"));
        }
        scene::ScenePresenceView view;
        view.key = key;
        view.principal = *principal;
        view.generation = static_cast<std::uint64_t>(*generation);
        view.last_heartbeat_at = UnixMillis{*last_heartbeat};
        view.expires_at = UnixMillis{*expires};
        page.presence.push_back(std::move(view));
    }
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return page;
}

Result<scene::SceneVisitorPage> PostgresCellStore::list_scene_visitors(
    const scene::SceneVisitorListRequest& request) {
    const scene::SceneKey& key = request.key;
    auto key_ok = validate_scene_key(key);
    if (!key_ok) return unexpected(key_ok.error());
    if (request.reader.is_nil() || request.limit == 0 ||
        request.limit > scene::max_scene_member_list_limit ||
        !scene::valid_scene_visitor_state(request.state) ||
        (request.after_grant && request.after_grant->is_nil()) ||
        (request.principal && request.principal->is_nil())) {
        return unexpected(err("cell.invalid_command", "invalid scene visitor list request"));
    }
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<scene::SceneVisitorPage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto schema = require_scene_schema(conn);
    if (!schema) return fail(schema.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return fail(now_value.error());
    const std::int64_t now = *now_value;
    auto allowed = require_scene_world_access(
        conn, world::WorldKey{key.tenant, key.world}, request.reader, UnixMillis{now},
        world::perm_create_scene);
    if (!allowed) return fail(allowed.error());
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{key.tenant, key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, key, expected_partition, SceneRowLock::none);
    if (!scene_row) return fail(scene_row.error());

    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    params.add_id(key.scene);
    if (request.after_grant) params.add_id(*request.after_grant);
    else params.add_null();
    params.add(std::string{scene::scene_visitor_state_name(request.state)});
    if (request.principal) params.add_id(*request.principal);
    else params.add_null();
    params.add_i64(now);
    params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
    auto rows = exec_params(conn,
        "SELECT grant_id, principal_id, permissions, issued_by, issued_at_ms, expires_at_ms, "
        "revoked_at_ms FROM oly_cell.scene_visitor_grants "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 "
        "AND ($4::bytea IS NULL OR grant_id > $4::bytea) "
        "AND ($5::text = 'all' "
        "OR ($5::text = 'active' AND revoked_at_ms IS NULL "
        "AND (expires_at_ms IS NULL OR expires_at_ms > $7)) "
        "OR ($5::text = 'expired' AND revoked_at_ms IS NULL "
        "AND expires_at_ms IS NOT NULL AND expires_at_ms <= $7) "
        "OR ($5::text = 'revoked' AND revoked_at_ms IS NOT NULL)) "
        "AND ($6::bytea IS NULL OR principal_id = $6::bytea) "
        "ORDER BY grant_id LIMIT $8",
        params);
    if (!rows) return fail(rows.error());
    const int count = PQntuples(*rows);
    if (count > static_cast<int>(request.limit) + 1) {
        return fail(err("cell.storage_corrupt", "scene visitor page exceeds lookahead"));
    }
    scene::SceneVisitorPage page;
    page.truncated = count > static_cast<int>(request.limit);
    const int take = page.truncated ? static_cast<int>(request.limit) : count;
    page.visitors.reserve(static_cast<std::size_t>(take));
    for (int i = 0; i < take; ++i) {
        auto grant_id = id_at<scene::SceneVisitorGrantId>(rows->get(), i, 0);
        auto principal = id_at<PrincipalId>(rows->get(), i, 1);
        auto permissions = i64_at(rows->get(), i, 2);
        auto issued_by = id_at<PrincipalId>(rows->get(), i, 3);
        auto issued_at = i64_at(rows->get(), i, 4);
        auto expires = optional_i64_at(rows->get(), i, 5);
        auto revoked = optional_i64_at(rows->get(), i, 6);
        if (!grant_id) return fail(grant_id.error());
        if (!principal) return fail(principal.error());
        if (!permissions) return fail(permissions.error());
        if (!issued_by) return fail(issued_by.error());
        if (!issued_at) return fail(issued_at.error());
        if (!expires) return fail(expires.error());
        if (!revoked) return fail(revoked.error());
        if (grant_id->is_nil() || principal->is_nil() || issued_by->is_nil() ||
            *permissions <= 0 ||
            !scene::valid_scene_permission_mask(
                static_cast<scene::ScenePermissionMask>(*permissions)) ||
            *issued_at < 0 || (*expires && **expires <= *issued_at) ||
            (*revoked && **revoked < *issued_at)) {
            return fail(err("cell.storage_corrupt", "invalid scene visitor grant view row"));
        }
        if (!page.visitors.empty() && !(page.visitors.back().id < *grant_id)) {
            return fail(err("cell.storage_corrupt", "scene visitor page is not ordered"));
        }
        scene::SceneVisitorGrantView view;
        view.id = *grant_id;
        view.key = key;
        view.principal = *principal;
        view.permissions = static_cast<scene::ScenePermissionMask>(*permissions);
        view.issued_by = *issued_by;
        view.issued_at = UnixMillis{*issued_at};
        if (*expires) view.expires_at = UnixMillis{**expires};
        if (*revoked) view.revoked_at = UnixMillis{**revoked};
        page.visitors.push_back(std::move(view));
    }
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return page;
}

struct SceneModerationEventRow {
    std::uint64_t seq{};
    std::uint64_t revision{};
    scene::SceneModerationAction action{scene::SceneModerationAction::hide};
    std::string reason;
    PrincipalId actor;
    CommandId command;
    std::int64_t digest_version{};
    ContentId digest_hash;
    std::int64_t created_at_ms{};
};

Result<SceneModerationEventRow> parse_moderation_event_row(const PGresult* result, int row) {
    auto seq = i64_at(result, row, 0);
    auto revision = i64_at(result, row, 1);
    std::string action_text = text_at(result, row, 2);
    auto action = scene::scene_moderation_action_from_name(action_text);
    std::string reason = text_at(result, row, 3);
    auto actor = id_at<PrincipalId>(result, row, 4);
    auto command = id_at<CommandId>(result, row, 5);
    auto digest_version = i64_at(result, row, 6);
    auto digest_hash = content_at(result, row, 7);
    auto created_at = i64_at(result, row, 8);
    if (!seq) return unexpected(seq.error());
    if (!revision) return unexpected(revision.error());
    if (!action) return unexpected(err("cell.storage_corrupt", "invalid moderation action row"));
    if (!actor) return unexpected(actor.error());
    if (!command) return unexpected(command.error());
    if (!digest_version) return unexpected(digest_version.error());
    if (!digest_hash) return unexpected(digest_hash.error());
    if (!created_at) return unexpected(created_at.error());
    if (*seq <= 0 || *revision <= 0 || !scene::valid_scene_moderation_reason(reason) ||
        actor->is_nil() || command->is_nil() || *digest_version <= 0 ||
        digest_hash->is_nil() || *created_at < 0) {
        return unexpected(err("cell.storage_corrupt", "invalid scene moderation event row"));
    }
    SceneModerationEventRow parsed;
    parsed.seq = static_cast<std::uint64_t>(*seq);
    parsed.revision = static_cast<std::uint64_t>(*revision);
    parsed.action = *action;
    parsed.reason = std::move(reason);
    parsed.actor = *actor;
    parsed.command = *command;
    parsed.digest_version = *digest_version;
    parsed.digest_hash = *digest_hash;
    parsed.created_at_ms = *created_at;
    return parsed;
}

scene::SceneMessageModerationView moderation_event_view(const scene::SceneKey& key,
                                                        const SceneModerationEventRow& row) {
    scene::SceneMessageModerationView view;
    view.key = key;
    view.seq = row.seq;
    view.revision = row.revision;
    view.action = row.action;
    view.state = row.action == scene::SceneModerationAction::hide
                     ? scene::SceneMessageState::hidden
                     : scene::SceneMessageState::visible;
    view.reason = row.reason;
    view.actor = row.actor;
    view.command = row.command;
    view.created_at = UnixMillis{row.created_at_ms};
    return view;
}

struct SceneRetentionRow {
    std::int64_t retention_ms{};
    std::uint64_t revision{};
    PrincipalId actor;
    CommandId command;
    std::int64_t digest_version{};
    ContentId digest_hash;
    std::int64_t created_at_ms{};
};

Result<SceneRetentionRow> parse_retention_row(const PGresult* result, int row) {
    auto retention_ms = i64_at(result, row, 0);
    auto revision = i64_at(result, row, 1);
    auto actor = id_at<PrincipalId>(result, row, 2);
    auto command = id_at<CommandId>(result, row, 3);
    auto digest_version = i64_at(result, row, 4);
    auto digest_hash = content_at(result, row, 5);
    auto created_at = i64_at(result, row, 6);
    if (!retention_ms) return unexpected(retention_ms.error());
    if (!revision) return unexpected(revision.error());
    if (!actor) return unexpected(actor.error());
    if (!command) return unexpected(command.error());
    if (!digest_version) return unexpected(digest_version.error());
    if (!digest_hash) return unexpected(digest_hash.error());
    if (!created_at) return unexpected(created_at.error());
    if (!scene::valid_scene_message_retention_ms(*retention_ms) || *revision <= 0 ||
        actor->is_nil() || command->is_nil() || *digest_version <= 0 ||
        digest_hash->is_nil() || *created_at < 0) {
        return unexpected(err("cell.storage_corrupt", "invalid scene retention policy row"));
    }
    SceneRetentionRow parsed;
    parsed.retention_ms = *retention_ms;
    parsed.revision = static_cast<std::uint64_t>(*revision);
    parsed.actor = *actor;
    parsed.command = *command;
    parsed.digest_version = *digest_version;
    parsed.digest_hash = *digest_hash;
    parsed.created_at_ms = *created_at;
    return parsed;
}

scene::SceneRetentionPolicyView retention_policy_view(const scene::SceneKey& key,
                                                      const SceneRetentionRow& row) {
    scene::SceneRetentionPolicyView view;
    view.key = key;
    view.retention_ms = row.retention_ms;
    view.revision = row.revision;
    view.updated_by = row.actor;
    view.command = row.command;
    view.updated_at = UnixMillis{row.created_at_ms};
    return view;
}

scene::SceneModerationOutcome PostgresCellStore::moderate_scene_message(
    const scene::SceneMessageModerationRequest& request) {
    auto key_ok = validate_scene_key(request.key);
    if (!key_ok) return NotCommitted{key_ok.error()};
    auto command_ok = validate_scene_command(request.key, request.actor, request.command,
                                             "scene.message.moderate");
    if (!command_ok) return NotCommitted{command_ok.error()};
    auto digest_ok = validate_scene_digest(request.digest);
    if (!digest_ok) return NotCommitted{digest_ok.error()};
    if (request.seq == 0 ||
        request.seq >
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return NotCommitted{err("scene.invalid_seq",
                                "scene message seq must be a positive integer")};
    }
    if (request.action != scene::SceneModerationAction::hide &&
        request.action != scene::SceneModerationAction::restore) {
        return NotCommitted{
            err("scene.invalid_moderation_action", "action must be hide or restore")};
    }
    if (!scene::valid_scene_moderation_reason(request.reason)) {
        return NotCommitted{
            err("scene.invalid_reason",
                "reason must be <= 200 UTF-8 bytes without control characters")};
    }
    auto guard_ok = validate_scene_guard(request.key, request.guard);
    if (!guard_ok) return NotCommitted{guard_ok.error()};

    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> scene::SceneModerationOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> scene::SceneModerationOutcome {
        return UnknownCommit{request.command, std::move(error)};
    };

    auto schema = require_scene_schema(conn);
    if (!schema) return reject(schema.error());
    auto governance = require_scene_governance_schema(conn);
    if (!governance) return reject(governance.error());
    auto partition_ok = lock_scene_partition(conn, request.guard);
    if (!partition_ok) return reject(partition_ok.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return reject(now_value.error());
    const std::int64_t now = *now_value;
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{request.key.tenant, request.key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, request.key, expected_partition,
                                    SceneRowLock::update);
    if (!scene_row) return reject(scene_row.error());
    if (scene_row->lifecycle != Lifecycle::active) {
        return reject(err("scene.lifecycle_denied"));
    }
    auto moderator = require_scene_moderator_access(conn, request.key, request.actor,
                                                    UnixMillis{now});
    if (!moderator) return reject(moderator.error());

    Params message_params;
    message_params.add_id(request.key.tenant);
    message_params.add_id(request.key.world);
    message_params.add_id(request.key.scene);
    message_params.add_i64(static_cast<std::int64_t>(request.seq));
    auto message_row = exec_params(conn,
        "SELECT 1 FROM oly_cell.scene_messages WHERE tenant_id = $1 AND world_id = $2 "
        "AND scene_id = $3 AND seq = $4",
        message_params);
    if (!message_row) return reject(message_row.error());
    if (PQntuples(*message_row) == 0) {
        return reject(err("scene.message_not_found", "scene message does not exist"));
    }
    if (PQntuples(*message_row) != 1) {
        return reject(err("cell.storage_corrupt", "duplicate scene message row"));
    }

    // Replay is checked by command id before state transitions so an exact retry keeps
    // returning its original decision even after later moderation changes.
    Params replay_params;
    replay_params.add_id(request.key.tenant);
    replay_params.add_id(request.key.world);
    replay_params.add_id(request.key.scene);
    replay_params.add_id(request.command.command);
    auto replay_rows = exec_params(conn,
        "SELECT seq, revision, action::text, reason, actor_id, command_id, "
        "digest_version, digest_hash, created_at_ms "
        "FROM oly_cell.scene_message_moderation_events "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND command_id = $4",
        replay_params);
    if (!replay_rows) return reject(replay_rows.error());
    if (PQntuples(*replay_rows) > 1) {
        return reject(err("cell.storage_corrupt", "duplicate moderation command evidence"));
    }
    if (PQntuples(*replay_rows) == 1) {
        auto stored = parse_moderation_event_row(replay_rows->get(), 0);
        if (!stored) return reject(stored.error());
        const bool matches =
            stored->seq == request.seq && stored->action == request.action &&
            stored->reason == request.reason && stored->actor == request.actor &&
            stored->command == request.command.command &&
            stored->digest_version == static_cast<std::int64_t>(request.digest.version) &&
            stored->digest_hash == request.digest.hash;
        if (!matches) {
            return reject(err("scene.identity_conflict",
                              "same moderation command with a different request"));
        }
        scene::SceneMessageModerationResult result{
            moderation_event_view(request.key, *stored), true};
        auto attempt = try_commit(conn);
        if (attempt.drop_connection) lease->drop_connection();
        if (attempt.observation == PgCommitObservation::confirmed) return result;
        if (attempt.observation == PgCommitObservation::not_committed) {
            return NotCommitted{std::move(attempt.error)};
        }
        return unknown(std::move(attempt.error));
    }

    Params latest_params;
    latest_params.add_id(request.key.tenant);
    latest_params.add_id(request.key.world);
    latest_params.add_id(request.key.scene);
    latest_params.add_i64(static_cast<std::int64_t>(request.seq));
    auto latest = exec_params(conn,
        "SELECT action::text, revision FROM oly_cell.scene_message_moderation_events "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND seq = $4 "
        "ORDER BY revision DESC LIMIT 1",
        latest_params);
    if (!latest) return reject(latest.error());
    bool currently_hidden = false;
    std::int64_t latest_revision = 0;
    if (PQntuples(*latest) == 1) {
        const std::string latest_action = text_at(latest->get(), 0, 0);
        auto parsed_action = scene::scene_moderation_action_from_name(latest_action);
        auto revision = i64_at(latest->get(), 0, 1);
        if (!parsed_action || !revision || *revision <= 0) {
            return reject(err("cell.storage_corrupt", "invalid moderation latest row"));
        }
        currently_hidden = *parsed_action == scene::SceneModerationAction::hide;
        latest_revision = *revision;
    } else if (PQntuples(*latest) > 1) {
        return reject(err("cell.storage_corrupt", "duplicate moderation latest row"));
    }
    if (request.action == scene::SceneModerationAction::hide && currently_hidden) {
        return reject(err("scene.moderation_conflict", "scene message is already hidden"));
    }
    if (request.action == scene::SceneModerationAction::restore && !currently_hidden) {
        return reject(err("scene.moderation_conflict", "scene message is already visible"));
    }
    if (latest_revision >= std::numeric_limits<std::int64_t>::max()) {
        return reject(err("scene.revision_exhausted"));
    }
    const std::uint64_t next_revision =
        static_cast<std::uint64_t>(latest_revision) + 1;

    Params insert;
    insert.add_id(request.key.tenant);
    insert.add_id(request.key.world);
    insert.add_id(request.key.scene);
    insert.add_i64(static_cast<std::int64_t>(request.seq));
    insert.add_i64(static_cast<std::int64_t>(next_revision));
    insert.add(std::string{scene::scene_moderation_action_name(request.action)});
    insert.add(request.reason);
    insert.add_id(request.actor);
    insert.add_id(request.command.command);
    insert.add_i64(static_cast<std::int64_t>(request.digest.version));
    insert.add_content(request.digest.hash);
    insert.add_i64(now);
    auto inserted = exec_params(conn,
        "INSERT INTO oly_cell.scene_message_moderation_events "
        "(tenant_id, world_id, scene_id, seq, revision, action, reason, actor_id, "
        "command_id, digest_version, digest_hash, created_at_ms) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12)",
        insert);
    if (!inserted) return reject(inserted.error());

    SceneModerationEventRow stored_row;
    stored_row.seq = request.seq;
    stored_row.revision = next_revision;
    stored_row.action = request.action;
    stored_row.reason = request.reason;
    stored_row.actor = request.actor;
    stored_row.command = request.command.command;
    stored_row.digest_version = static_cast<std::int64_t>(request.digest.version);
    stored_row.digest_hash = request.digest.hash;
    stored_row.created_at_ms = now;
    scene::SceneMessageModerationResult result{
        moderation_event_view(request.key, stored_row), false};
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }
    return result;
}

scene::SceneRetentionOutcome PostgresCellStore::set_scene_message_retention(
    const scene::SceneRetentionPolicyRequest& request) {
    auto key_ok = validate_scene_key(request.key);
    if (!key_ok) return NotCommitted{key_ok.error()};
    auto command_ok = validate_scene_command(request.key, request.actor, request.command,
                                             "scene.retention.set");
    if (!command_ok) return NotCommitted{command_ok.error()};
    auto digest_ok = validate_scene_digest(request.digest);
    if (!digest_ok) return NotCommitted{digest_ok.error()};
    if (!scene::valid_scene_message_retention_ms(request.retention_ms)) {
        return NotCommitted{err("scene.invalid_retention",
                                "retention_ms must be 0 or 100..315360000000")};
    }
    auto guard_ok = validate_scene_guard(request.key, request.guard);
    if (!guard_ok) return NotCommitted{guard_ok.error()};

    auto lease = impl_->acquire();
    if (!lease) return NotCommitted{lease.error()};
    auto connected = lease->ensure_connected();
    if (!connected) return NotCommitted{connected.error()};
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), false);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{begin.error()};
    }
    const auto reject = [&](Error error) -> scene::SceneRetentionOutcome {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return NotCommitted{std::move(error)};
    };
    const auto unknown = [&](Error error) -> scene::SceneRetentionOutcome {
        return UnknownCommit{request.command, std::move(error)};
    };

    auto schema = require_scene_schema(conn);
    if (!schema) return reject(schema.error());
    auto governance = require_scene_governance_schema(conn);
    if (!governance) return reject(governance.error());
    auto partition_ok = lock_scene_partition(conn, request.guard);
    if (!partition_ok) return reject(partition_ok.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return reject(now_value.error());
    const std::int64_t now = *now_value;
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{request.key.tenant, request.key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, request.key, expected_partition,
                                    SceneRowLock::update);
    if (!scene_row) return reject(scene_row.error());
    if (scene_row->lifecycle != Lifecycle::active) {
        return reject(err("scene.lifecycle_denied"));
    }
    auto moderator = require_scene_moderator_access(conn, request.key, request.actor,
                                                    UnixMillis{now});
    if (!moderator) return reject(moderator.error());

    Params replay_params;
    replay_params.add_id(request.key.tenant);
    replay_params.add_id(request.key.world);
    replay_params.add_id(request.key.scene);
    replay_params.add_id(request.command.command);
    auto replay_rows = exec_params(conn,
        "SELECT retention_ms, revision, actor_id, command_id, digest_version, "
        "digest_hash, created_at_ms FROM oly_cell.scene_message_retention_policies "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND command_id = $4",
        replay_params);
    if (!replay_rows) return reject(replay_rows.error());
    if (PQntuples(*replay_rows) > 1) {
        return reject(err("cell.storage_corrupt", "duplicate retention command evidence"));
    }
    if (PQntuples(*replay_rows) == 1) {
        auto stored = parse_retention_row(replay_rows->get(), 0);
        if (!stored) return reject(stored.error());
        const bool matches =
            stored->retention_ms == request.retention_ms &&
            stored->actor == request.actor &&
            stored->command == request.command.command &&
            stored->digest_version == static_cast<std::int64_t>(request.digest.version) &&
            stored->digest_hash == request.digest.hash;
        if (!matches) {
            return reject(err("scene.identity_conflict",
                              "same retention command with a different request"));
        }
        scene::SceneRetentionResult result{retention_policy_view(request.key, *stored),
                                           true};
        auto attempt = try_commit(conn);
        if (attempt.drop_connection) lease->drop_connection();
        if (attempt.observation == PgCommitObservation::confirmed) return result;
        if (attempt.observation == PgCommitObservation::not_committed) {
            return NotCommitted{std::move(attempt.error)};
        }
        return unknown(std::move(attempt.error));
    }

    Params latest_params;
    latest_params.add_id(request.key.tenant);
    latest_params.add_id(request.key.world);
    latest_params.add_id(request.key.scene);
    auto latest = exec_params(conn,
        "SELECT revision FROM oly_cell.scene_message_retention_policies "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 "
        "ORDER BY revision DESC LIMIT 1",
        latest_params);
    if (!latest) return reject(latest.error());
    std::int64_t latest_revision = 0;
    if (PQntuples(*latest) == 1) {
        auto revision = i64_at(latest->get(), 0, 0);
        if (!revision || *revision <= 0) {
            return reject(err("cell.storage_corrupt", "invalid retention revision row"));
        }
        latest_revision = *revision;
    } else if (PQntuples(*latest) > 1) {
        return reject(err("cell.storage_corrupt", "duplicate retention revision row"));
    }
    if (latest_revision >= std::numeric_limits<std::int64_t>::max()) {
        return reject(err("scene.revision_exhausted"));
    }
    const std::uint64_t next_revision =
        static_cast<std::uint64_t>(latest_revision) + 1;

    Params insert;
    insert.add_id(request.key.tenant);
    insert.add_id(request.key.world);
    insert.add_id(request.key.scene);
    insert.add_i64(static_cast<std::int64_t>(next_revision));
    insert.add_i64(request.retention_ms);
    insert.add_id(request.actor);
    insert.add_id(request.command.command);
    insert.add_i64(static_cast<std::int64_t>(request.digest.version));
    insert.add_content(request.digest.hash);
    insert.add_i64(now);
    auto inserted = exec_params(conn,
        "INSERT INTO oly_cell.scene_message_retention_policies "
        "(tenant_id, world_id, scene_id, revision, retention_ms, actor_id, command_id, "
        "digest_version, digest_hash, created_at_ms) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10)",
        insert);
    if (!inserted) return reject(inserted.error());

    SceneRetentionRow stored_row;
    stored_row.retention_ms = request.retention_ms;
    stored_row.revision = next_revision;
    stored_row.actor = request.actor;
    stored_row.command = request.command.command;
    stored_row.digest_version = static_cast<std::int64_t>(request.digest.version);
    stored_row.digest_hash = request.digest.hash;
    stored_row.created_at_ms = now;
    scene::SceneRetentionResult result{retention_policy_view(request.key, stored_row),
                                       false};
    auto attempt = try_commit(conn);
    if (attempt.drop_connection) lease->drop_connection();
    if (attempt.observation == PgCommitObservation::not_committed) {
        return NotCommitted{std::move(attempt.error)};
    }
    if (attempt.observation == PgCommitObservation::unknown) {
        return unknown(std::move(attempt.error));
    }
    return result;
}

Result<scene::SceneMessagePage> PostgresCellStore::list_scene_messages(
    const scene::SceneKey& key, PrincipalId reader, std::uint64_t after_seq,
    std::uint32_t limit, std::uint32_t max_bytes, bool include_hidden) {
    auto key_ok = validate_scene_key(key);
    if (!key_ok) return unexpected(key_ok.error());
    if (reader.is_nil()) return unexpected(err("scene.invalid_command"));
    if (limit == 0 || limit > scene::max_scene_message_page_rows ||
        max_bytes == 0 || max_bytes > scene::max_scene_message_page_bytes ||
        after_seq >
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("scene.page_bound_invalid"));
    }
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<scene::SceneMessagePage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto schema = require_scene_schema(conn);
    if (!schema) return fail(schema.error());
    auto governance = require_scene_governance_schema(conn);
    if (!governance) return fail(governance.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return fail(now_value.error());
    const std::int64_t now = *now_value;
    auto allowed = require_scene_read_access(conn, key, reader, UnixMillis{now});
    if (!allowed) return fail(allowed.error());
    if (include_hidden) {
        auto moderator = require_scene_moderator_access(conn, key, reader, UnixMillis{now});
        if (!moderator) return fail(moderator.error());
    }
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{key.tenant, key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, key, expected_partition, SceneRowLock::none);
    if (!scene_row) return fail(scene_row.error());

    Params retention_params;
    retention_params.add_id(key.tenant);
    retention_params.add_id(key.world);
    retention_params.add_id(key.scene);
    auto retention_rows = exec_params(conn,
        "SELECT retention_ms FROM oly_cell.scene_message_retention_policies "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 "
        "ORDER BY revision DESC LIMIT 1",
        retention_params);
    if (!retention_rows) return fail(retention_rows.error());
    std::int64_t retention_ms = 0;
    if (PQntuples(*retention_rows) == 1) {
        auto value = i64_at(retention_rows->get(), 0, 0);
        if (!value || !scene::valid_scene_message_retention_ms(*value)) {
            return fail(err("cell.storage_corrupt", "invalid scene retention policy row"));
        }
        retention_ms = *value;
    } else if (PQntuples(*retention_rows) > 1) {
        return fail(err("cell.storage_corrupt", "duplicate scene retention policy row"));
    }
    std::optional<std::int64_t> cutoff;
    if (retention_ms > 0) cutoff = now - retention_ms;

    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    params.add_id(key.scene);
    params.add_i64(static_cast<std::int64_t>(after_seq));
    std::string sql =
        "SELECT m.seq, m.message_id, m.sender_principal_id, m.body, m.created_at_ms, "
        "mod.action::text "
        "FROM oly_cell.scene_messages m "
        "LEFT JOIN LATERAL ("
        " SELECT e.action FROM oly_cell.scene_message_moderation_events e "
        " WHERE e.tenant_id = m.tenant_id AND e.world_id = m.world_id "
        " AND e.scene_id = m.scene_id AND e.seq = m.seq "
        " ORDER BY e.revision DESC LIMIT 1"
        ") mod ON true "
        "WHERE m.tenant_id = $1 AND m.world_id = $2 AND m.scene_id = $3 AND m.seq > $4 ";
    if (!include_hidden) {
        sql += "AND (mod.action IS NULL OR mod.action <> 'hide') ";
        if (cutoff) {
            params.add_i64(*cutoff);
            sql += "AND m.created_at_ms > $" + std::to_string(params.size()) + " ";
        }
    }
    sql += "ORDER BY m.seq LIMIT $" + std::to_string(params.size() + 1);
    params.add_i64(static_cast<std::int64_t>(limit) + 1);
    auto rows = exec_params(conn, sql.c_str(), params);
    if (!rows) return fail(rows.error());

    scene::SceneMessagePage page;
    page.upper_seq = after_seq;
    std::size_t bytes = 0;
    std::int64_t last_seq = 0;
    const int count = PQntuples(*rows);
    for (int i = 0; i < count; ++i) {
        if (page.messages.size() >= static_cast<std::size_t>(limit)) {
            page.more = true;
            break;
        }
        auto seq = i64_at(rows->get(), i, 0);
        auto message_id = id_at<scene::SceneMessageId>(rows->get(), i, 1);
        auto sender = id_at<PrincipalId>(rows->get(), i, 2);
        auto body = bytea_at(rows->get(), i, 3);
        auto created_at = i64_at(rows->get(), i, 4);
        if (!seq) return fail(seq.error());
        if (!message_id) return fail(message_id.error());
        if (!sender) return fail(sender.error());
        if (!body) return fail(body.error());
        if (!created_at) return fail(created_at.error());
        if (*seq <= 0 || *seq <= static_cast<std::int64_t>(after_seq) ||
            *seq <= last_seq || message_id->is_nil() || sender->is_nil() ||
            *created_at < 0 || body->size() > scene::max_scene_message_body_bytes) {
            return fail(err("cell.storage_corrupt", "invalid scene message row"));
        }
        scene::SceneMessageState state = scene::SceneMessageState::visible;
        if (!PQgetisnull(rows->get(), i, 5)) {
            const std::string action_text = text_at(rows->get(), i, 5);
            if (action_text == "hide") {
                state = scene::SceneMessageState::hidden;
            } else if (action_text != "restore") {
                return fail(err("cell.storage_corrupt", "invalid moderation action row"));
            }
        }
        if (state != scene::SceneMessageState::hidden && cutoff &&
            *created_at <= *cutoff) {
            state = scene::SceneMessageState::expired;
        }
        if (page.messages.empty() &&
            body->size() > static_cast<std::size_t>(max_bytes)) {
            return fail(err("scene.page_bound_invalid",
                            "first scene message exceeds max_bytes bound"));
        }
        if (!page.messages.empty() &&
            body->size() > static_cast<std::size_t>(max_bytes) - bytes) {
            page.more = true;
            break;
        }
        bytes += body->size();
        last_seq = *seq;
        scene::SceneMessageView view;
        view.id = *message_id;
        view.key = key;
        view.seq = static_cast<std::uint64_t>(*seq);
        view.sender = *sender;
        view.body = std::move(*body);
        view.created_at = UnixMillis{*created_at};
        view.state = state;
        page.upper_seq = view.seq;
        page.messages.push_back(std::move(view));
    }
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return page;
}

Result<scene::SceneRetentionPolicyView> PostgresCellStore::get_scene_message_retention(
    const scene::SceneKey& key, PrincipalId reader) {
    auto key_ok = validate_scene_key(key);
    if (!key_ok) return unexpected(key_ok.error());
    if (reader.is_nil()) return unexpected(err("scene.invalid_command"));
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<scene::SceneRetentionPolicyView> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto schema = require_scene_schema(conn);
    if (!schema) return fail(schema.error());
    auto governance = require_scene_governance_schema(conn);
    if (!governance) return fail(governance.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return fail(now_value.error());
    auto allowed = require_scene_read_access(conn, key, reader, UnixMillis{*now_value});
    if (!allowed) return fail(allowed.error());
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{key.tenant, key.world}))
                                      .value);
    auto scene_row = load_scene_row(conn, key, expected_partition, SceneRowLock::none);
    if (!scene_row) return fail(scene_row.error());

    Params params;
    params.add_id(key.tenant);
    params.add_id(key.world);
    params.add_id(key.scene);
    auto rows = exec_params(conn,
        "SELECT retention_ms, revision, actor_id, command_id, digest_version, "
        "digest_hash, created_at_ms FROM oly_cell.scene_message_retention_policies "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 "
        "ORDER BY revision DESC LIMIT 1",
        params);
    if (!rows) return fail(rows.error());
    scene::SceneRetentionPolicyView view;
    view.key = key;
    if (PQntuples(*rows) == 1) {
        auto stored = parse_retention_row(rows->get(), 0);
        if (!stored) return fail(stored.error());
        view = retention_policy_view(key, *stored);
    } else if (PQntuples(*rows) > 1) {
        return fail(err("cell.storage_corrupt", "duplicate retention policy row"));
    }
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return view;
}

Result<scene::SceneModerationPage> PostgresCellStore::list_scene_message_moderation(
    const scene::SceneModerationReadRequest& request) {
    auto key_ok = validate_scene_key(request.key);
    if (!key_ok) return unexpected(key_ok.error());
    if (request.reader.is_nil()) return unexpected(err("scene.invalid_command"));
    if (request.seq == 0 ||
        request.seq >
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("scene.invalid_seq"));
    }
    if (request.after_revision >
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("scene.invalid_after_revision"));
    }
    if (request.limit == 0 || request.limit > scene::max_scene_moderation_page_rows) {
        return unexpected(err("scene.page_bound_invalid"));
    }
    auto lease = impl_->acquire();
    if (!lease) return unexpected(lease.error());
    auto connected = lease->ensure_connected();
    if (!connected) return unexpected(connected.error());
    PgConn& conn = lease->connection();
    auto begin = begin_transaction(conn, lease->options(), true);
    if (!begin) {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(begin.error());
    }
    const auto fail = [&](Error error) -> Result<scene::SceneModerationPage> {
        abort_transaction(conn);
        if (conn.unusable || PQstatus(conn.raw) != CONNECTION_OK) lease->drop_connection();
        return unexpected(std::move(error));
    };
    auto schema = require_scene_schema(conn);
    if (!schema) return fail(schema.error());
    auto governance = require_scene_governance_schema(conn);
    if (!governance) return fail(governance.error());
    auto now_value = read_db_wall_ms(conn);
    if (!now_value) return fail(now_value.error());
    const UnixMillis now{*now_value};
    auto allowed = require_scene_read_access(conn, request.key, request.reader, now);
    if (!allowed) return fail(allowed.error());
    auto moderator =
        require_scene_moderator_access(conn, request.key, request.reader, now);
    if (!moderator) return fail(moderator.error());
    const std::int32_t expected_partition =
        static_cast<std::int32_t>(partition_for(world_control_stream(
            world::WorldKey{request.key.tenant, request.key.world}))
                                      .value);
    auto scene_row =
        load_scene_row(conn, request.key, expected_partition, SceneRowLock::none);
    if (!scene_row) return fail(scene_row.error());

    Params message_params;
    message_params.add_id(request.key.tenant);
    message_params.add_id(request.key.world);
    message_params.add_id(request.key.scene);
    message_params.add_i64(static_cast<std::int64_t>(request.seq));
    auto message_row = exec_params(conn,
        "SELECT 1 FROM oly_cell.scene_messages WHERE tenant_id = $1 AND world_id = $2 "
        "AND scene_id = $3 AND seq = $4",
        message_params);
    if (!message_row) return fail(message_row.error());
    if (PQntuples(*message_row) == 0) {
        return fail(err("scene.message_not_found", "scene message does not exist"));
    }

    Params params;
    params.add_id(request.key.tenant);
    params.add_id(request.key.world);
    params.add_id(request.key.scene);
    params.add_i64(static_cast<std::int64_t>(request.seq));
    params.add_i64(static_cast<std::int64_t>(request.after_revision));
    params.add_i64(static_cast<std::int64_t>(request.limit) + 1);
    auto rows = exec_params(conn,
        "SELECT seq, revision, action::text, reason, actor_id, command_id, "
        "digest_version, digest_hash, created_at_ms "
        "FROM oly_cell.scene_message_moderation_events "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3 AND seq = $4 "
        "AND revision > $5 ORDER BY revision ASC LIMIT $6",
        params);
    if (!rows) return fail(rows.error());

    scene::SceneModerationPage page;
    std::uint64_t last_revision = request.after_revision;
    const int count = PQntuples(*rows);
    for (int i = 0; i < count; ++i) {
        if (page.events.size() >= static_cast<std::size_t>(request.limit)) {
            page.truncated = true;
            break;
        }
        auto stored = parse_moderation_event_row(rows->get(), i);
        if (!stored) return fail(stored.error());
        if (stored->seq != request.seq || stored->revision <= last_revision) {
            return fail(err("cell.storage_corrupt", "invalid moderation page order"));
        }
        last_revision = stored->revision;
        page.events.push_back(moderation_event_view(request.key, *stored));
    }
    auto finished = finish_read_transaction(conn);
    if (!finished) return fail(finished.error());
    return page;
}

} // namespace oly::cell
