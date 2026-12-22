// OLY · pg —— shared libpq plumbing implementation.
#include "oly/pg/libpq.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <system_error>

namespace oly::pg {

bool ok_status(PGresult* result) {
    const auto status = PQresultStatus(result);
    return status == PGRES_TUPLES_OK || status == PGRES_COMMAND_OK;
}

bool tuples_or_command(PGresult* result) {
    const auto status = PQresultStatus(result);
    return status == PGRES_TUPLES_OK || status == PGRES_COMMAND_OK;
}

std::string sqlstate_of(PGresult* result) {
    const char* state = result ? PQresultErrorField(result, PG_DIAG_SQLSTATE) : nullptr;
    return state ? std::string{state} : std::string{};
}

Error sanitized_error(const ErrorProfile& profile, std::string_view operation,
                      PGresult* result) {
    const std::string prefix{profile.prefix};
    const std::string state = sqlstate_of(result);
    std::string code = prefix + ".storage_error";
    if (state == "40001" || state == "40P01") {
        code = prefix + ".serialization_failure";
    } else if (state == "42501") {
        code = prefix + ".permission_denied";
    } else if (state == "57014" || (profile.map_lock_not_available && state == "55P03")) {
        code = prefix + ".timeout";
    } else if (state.rfind("08", 0) == 0) {
        code = prefix + ".storage_unavailable";
    } else if (state == "23505" || state == "23503" || state == "23514") {
        code = prefix + ".constraint_violation";
    } else if (state == "22P02" || state == "22001" ||
               (profile.map_numeric_range && state == "22003")) {
        code = prefix + ".invalid_input";
    } else if (profile.policy_codes && state == "P0001") {
        code = prefix + ".policy_rejected";
    }
    bool policy_code = false;
    if (profile.policy_codes && result) {
        const char* primary = PQresultErrorField(result, PG_DIAG_MESSAGE_PRIMARY);
        if (primary) {
            const std::string_view text{primary};
            if (text.size() > prefix.size() + 1 && text.size() <= 96 &&
                text.rfind(prefix, 0) == 0 && text[prefix.size()] == '.') {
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
    std::string message = policy_code ? prefix + " policy rejected the operation"
                                      : prefix + " PostgreSQL operation failed";
    if (!policy_code && !state.empty()) message += " (sqlstate " + state + ")";
    if (!operation.empty()) message += ": " + std::string{operation};
    return err(std::move(code), std::move(message));
}

Result<PgResult> Sql::run(const std::string& statement, const Params& params,
                          std::string_view operation) {
    auto remaining = deadline.remaining_ms();
    if (!remaining) {
        return unexpected(err(std::string{profile.prefix} + ".timeout",
                              std::string{profile.prefix} + " query budget exhausted"));
    }
    int budget = *remaining;
    if (statement_timeout_cap_ms > 0 && statement_timeout_cap_ms < budget) {
        budget = statement_timeout_cap_ms;
    }
    const std::string set_timeout = "SET LOCAL statement_timeout = " + std::to_string(budget);
    PGresult* raw_timeout = PQexec(conn, set_timeout.c_str());
    PgResult timeout_result{raw_timeout};
    if (!raw_timeout || !ok_status(raw_timeout)) {
        return unexpected(sanitized_error(profile, "set deadline", raw_timeout));
    }
    PGresult* raw = PQexecParams(conn, statement.c_str(), params.size(), nullptr, params.data(),
                                 nullptr, nullptr, 0);
    PgResult result{raw};
    if (!raw || !ok_status(raw)) {
        return unexpected(sanitized_error(profile, operation, raw));
    }
    return result;
}

Result<PgResult> execute_simple(const ErrorProfile& profile, PGconn* conn,
                                const char* statement) {
    PGresult* raw = PQexec(conn, statement);
    PgResult result{raw};
    if (!raw || !ok_status(raw)) return unexpected(sanitized_error(profile, "statement", raw));
    return result;
}

Result<PgResult> execute_params(const ErrorProfile& profile, PGconn* conn,
                                const std::string& statement, const Params& params,
                                std::string_view operation) {
    PGresult* raw = PQexecParams(conn, statement.c_str(), params.size(), nullptr, params.data(),
                                 nullptr, nullptr, 0);
    PgResult result{raw};
    if (!raw || !ok_status(raw)) {
        return unexpected(sanitized_error(profile, operation, raw));
    }
    return result;
}

Result<void> begin_transaction(const ErrorProfile& profile, PGconn* conn) {
    auto begun = execute_simple(profile, conn, "BEGIN");
    if (!begun) return unexpected(begun.error());
    return {};
}

Result<void> rollback_transaction(const ErrorProfile& profile, PGconn* conn) {
    PGresult* raw = PQexec(conn, "ROLLBACK");
    PgResult result{raw};
    if (!raw) {
        return unexpected(err(std::string{profile.prefix} + ".storage_unavailable",
                              "rollback lost connection"));
    }
    return {};
}

Result<void> commit_transaction(const ErrorProfile& profile, PGconn* conn) {
    PGresult* raw = PQexec(conn, "COMMIT");
    PgResult result{raw};
    if (!raw) {
        return unexpected(err(std::string{profile.prefix} + ".commit_unknown",
                              std::string{profile.prefix} +
                                  " COMMIT reply was not observed"));
    }
    const auto status = PQresultStatus(raw);
    if (status == PGRES_COMMAND_OK) return {};
    if (status == PGRES_FATAL_ERROR && sqlstate_of(raw).rfind("08", 0) == 0) {
        return unexpected(err(std::string{profile.prefix} + ".commit_unknown",
                              std::string{profile.prefix} +
                                  " COMMIT connection outcome unknown"));
    }
    const Error failure = sanitized_error(profile, "commit", raw);
    (void)rollback_transaction(profile, conn);
    return unexpected(failure);
}

// ── Result column accessors ──────────────────────────────────────────────────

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

double double_at(PGresult* result, int row, int column) {
    const auto text = text_at(result, row, column);
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str()) return 0;
    return value;
}

std::optional<std::int64_t> optional_i64_at(PGresult* result, int row, int column) {
    if (null_at(result, row, column)) return std::nullopt;
    return i64_at(result, row, column);
}

std::optional<std::string> optional_text_at(PGresult* result, int row, int column) {
    if (null_at(result, row, column)) return std::nullopt;
    return text_at(result, row, column);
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

std::uint64_t affected_rows(PGresult* result) {
    const char* tuples = PQcmdTuples(result);
    if (!tuples || *tuples == '\0') return 0;
    std::uint64_t value{};
    const auto text = std::string_view{tuples};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} ? value : 0;
}

std::optional<IdBytes> id_bytes_at(PGresult* result, int row, int column) {
    if (null_at(result, row, column)) return std::nullopt;
    const auto bytes = bytea_at(result, row, column);
    if (bytes.size() != 16) return std::nullopt;
    IdBytes out{};
    std::copy(bytes.begin(), bytes.end(), out.begin());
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

} // namespace oly::pg
