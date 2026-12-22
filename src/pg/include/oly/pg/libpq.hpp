// OLY · pg —— shared libpq plumbing for the PostgreSQL authority adapters.
//
// The modules under src/*_pg each own their schema, row mapping and lock protocol,
// but the result wrapper, parameter encoding, absolute query deadline, column
// accessors and diagnostic-free error classification are identical. Keeping one
// implementation here avoids behavioural drift between adapters: credential-free
// messages, deterministic bytea hex encoding and the monotonic budget semantics are
// defined once and reused everywhere.
#pragma once

#include "oly/cell/command_identity.hpp"
#include "oly/core/error.hpp"
#include "oly/core/id.hpp"
#include "oly/core/result.hpp"

#include <libpq-fe.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace oly::pg {

// ── Result wrapper ───────────────────────────────────────────────────────────

// Small RAII wrapper that converts implicitly to PGresult* so row-inspection helpers
// remain terse while ownership stays with the adapter.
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

bool ok_status(PGresult* result);
bool tuples_or_command(PGresult* result);
std::string sqlstate_of(PGresult* result);

// Stable, credential-free error mapping. Each adapter supplies its code prefix and
// the subset of SQLSTATE categories it classifies; a trigger/function that raises a
// bare `<prefix>.<token>` primary message is surfaced as that code, everything else
// (including raw libpq text) collapses to a category so no server detail or DSN
// reaches callers.
struct ErrorProfile {
    std::string_view prefix;
    bool map_lock_not_available{true};
    bool map_numeric_range{true};
    bool policy_codes{true};
};

Error sanitized_error(const ErrorProfile& profile, std::string_view operation,
                      PGresult* result);

// ── Parameter encoding ───────────────────────────────────────────────────────

// Ordered text-format parameters bound to $1..$n. All binary identifiers are sent as
// PostgreSQL hex bytea (`\x...`); values never outlive the deque element that owns
// them, so deque references stay stable across push_back.
class Params {
public:
    void add(std::string value) {
        owned_.push_back(std::move(value));
        values_.push_back(owned_.back().c_str());
    }
    void add(const char* value) { add(std::string{value}); }
    void add_i32(std::int32_t value) { add(std::to_string(value)); }
    void add_i64(std::int64_t value) { add(std::to_string(value)); }
    void add_u64(std::uint64_t value) { add(std::to_string(value)); }
    void add_bool(bool value) { add(value ? "true" : "false"); }
    void add_null() { values_.push_back(nullptr); }
    void add_optional_i64(const std::optional<std::int64_t>& value) {
        if (value) add_i64(*value);
        else add_null();
    }
    void add_optional_double(const std::optional<double>& value) {
        if (value) add_double(*value);
        else add_null();
    }
    void add_double(double value) {
        char buffer[32]{};
        const auto converted = std::to_chars(buffer, buffer + sizeof(buffer), value,
                                             std::chars_format::general,
                                             std::numeric_limits<double>::max_digits10);
        if (converted.ec != std::errc{}) {
            add(std::string{"0"});
            return;
        }
        add(std::string(buffer, static_cast<std::size_t>(converted.ptr - buffer)));
    }
    void add_bytea(const std::byte* data, std::size_t size) {
        add(hex_of(std::span<const std::byte>{data, size}));
    }
    void add_bytes(const std::vector<std::byte>& bytes) {
        add_bytea(bytes.data(), bytes.size());
    }
    template <typename Id>
    void add_id(const Id& id) {
        add(hex_of(id.bytes()));
    }
    void add_digest(const cell::RequestDigest& digest) {
        add(hex_of(std::span<const std::byte>{digest.hash.bytes.data(),
                                             digest.hash.bytes.size()}));
    }
    void add_request_digest(const cell::RequestDigest& digest) { add_digest(digest); }
    void add_content(const ContentId& content) {
        add(hex_of(std::span<const std::byte>{content.bytes.data(), content.bytes.size()}));
    }
    void add_content_id(const ContentId& content) { add_content(content); }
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
    std::deque<std::string> owned_; // deque references are stable across push_back
    std::vector<const char*> values_;
};

// ── Query deadline and transaction session ───────────────────────────────────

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

// One leased connection plus its operation budget/statement cap. The profile keeps
// the module-specific error prefix while the mechanics stay shared.
struct Sql {
    PGconn* conn{};
    Deadline deadline;
    int statement_timeout_cap_ms{0};

    Sql(PGconn* connection, int client_budget_ms, int cap_ms, ErrorProfile profile)
        : conn(connection), deadline(client_budget_ms), statement_timeout_cap_ms(cap_ms),
          profile(profile) {}

    Result<PgResult> run(const std::string& statement, const Params& params,
                         std::string_view operation);

private:
    ErrorProfile profile;
};

// ── Transaction and statement helpers ────────────────────────────────────────

Result<PgResult> execute_simple(const ErrorProfile& profile, PGconn* conn,
                                const char* statement);
Result<PgResult> execute_params(const ErrorProfile& profile, PGconn* conn,
                                const std::string& statement, const Params& params,
                                std::string_view operation = "query");
Result<void> begin_transaction(const ErrorProfile& profile, PGconn* conn);
Result<void> rollback_transaction(const ErrorProfile& profile, PGconn* conn);
// COMMIT is the only declaration point. A missing/empty/transport failure reply is
// unknown: the caller must reconcile the same command identity and never treat it as
// a definite failure.
Result<void> commit_transaction(const ErrorProfile& profile, PGconn* conn);

// ── Result column accessors ──────────────────────────────────────────────────

std::string text_at(PGresult* result, int row, int column);
bool null_at(PGresult* result, int row, int column);
std::int64_t i64_at(PGresult* result, int row, int column);
std::uint64_t u64_at(PGresult* result, int row, int column);
bool bool_at(PGresult* result, int row, int column);
double double_at(PGresult* result, int row, int column);
std::optional<std::int64_t> optional_i64_at(PGresult* result, int row, int column);
std::optional<std::string> optional_text_at(PGresult* result, int row, int column);
std::vector<std::byte> bytea_at(PGresult* result, int row, int column);
std::uint64_t affected_rows(PGresult* result);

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

std::optional<IdBytes> id_bytes_at(PGresult* result, int row, int column);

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

std::optional<cell::RequestDigest> digest_at(PGresult* result, int row, int column);
std::optional<ContentId> content_id_at(PGresult* result, int row, int column);

} // namespace oly::pg
