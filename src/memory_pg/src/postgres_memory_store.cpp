// OLY · memory_pg: short PostgreSQL transactions for explicitly scoped memory.
// Authority revisions/overlays/bindings/receipts are immutable; heads and the
// scope watermark serialize each mutation. Search tables are derived and rebuilt
// from authority only. A COMMIT with no definite reply remains unknown.
#include "oly/memory_pg/postgres_memory_store.hpp"

#include <libpq-fe.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#endif

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::memory_pg {
using namespace oly::memory;
using oly::MemoryId;
namespace {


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

Error sanitized_error(std::string_view operation, PGresult* result) {
    const auto state = sqlstate_of(result);
    std::string code = "memory.storage_error";
    if (state == "40001" || state == "40P01") {
        code = "memory.serialization_failure";
    } else if (state == "42501") {
        code = "memory.permission_denied";
    } else if (state == "57014") {
        code = "memory.timeout";
    } else if (state.size() >= 2 && state.substr(0, 2) == "08") {
        code = "memory.storage_unavailable";
    } else if (state == "23505") {
        code = "memory.constraint_violation";
    } else if (state == "23503" || state == "23514") {
        code = "memory.constraint_violation";
    } else if (state == "22P02" || state == "22001") {
        code = "memory.invalid_input";
    }
    std::string message = "memory PostgreSQL operation failed";
    if (!state.empty()) message += " (sqlstate " + state + ")";
    if (!operation.empty()) message += ": " + std::string(operation);
    return err(code, message);
}

bool class_08(PGresult* result) {
    const auto state = sqlstate_of(result);
    return state.size() >= 2 && state.substr(0, 2) == "08";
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
    template <typename Id>
    void add_id(const Id& id) {
        static constexpr char digits[] = "0123456789abcdef";
        std::string text = "\\x";
        text.reserve(2 + 32);
        for (const std::byte byte : id.bytes()) {
            const auto value = std::to_integer<unsigned>(byte);
            text.push_back(digits[value >> 4]);
            text.push_back(digits[value & 0x0f]);
        }
        add(std::move(text));
    }
    void add_content(const ContentId& content) {
        static constexpr char digits[] = "0123456789abcdef";
        std::string text = "\\x";
        text.reserve(66);
        for (const std::byte byte : content.bytes) {
            const auto value = std::to_integer<unsigned>(byte);
            text.push_back(digits[value >> 4]);
            text.push_back(digits[value & 0x0f]);
        }
        add(std::move(text));
    }
    int size() const { return static_cast<int>(values_.size()); }
    const char* const* data() const { return values_.data(); }

private:
    std::deque<std::string> owned_;
    std::vector<const char*> values_;
};

Result<PgResult> execute(PGconn* conn, const std::string& sql, const Params& params,
                        std::string_view operation = "query") {
    PGresult* raw = PQexecParams(conn, sql.c_str(), params.size(), nullptr, params.data(),
                                 nullptr, nullptr, 0);
    PgResult result{raw};
    if (!raw || !ok_status(raw)) {
        return unexpected(sanitized_error(operation, raw));
    }
    return result;
}

Result<PgResult> execute_simple(PGconn* conn, const char* sql) {
    PGresult* raw = PQexec(conn, sql);
    PgResult result{raw};
    if (!raw || !ok_status(raw)) {
        return unexpected(sanitized_error("statement", raw));
    }
    return result;
}

Result<void> rollback(PGconn* conn) {
    PGresult* raw = PQexec(conn, "ROLLBACK");
    PgResult result{raw};
    if (!raw) return unexpected(err("memory.storage_unavailable", "rollback lost connection"));
    return {};
}

// COMMIT is the only declaration point. A missing/empty/transport failure reply is
// unknown; the caller must reconcile with the same command identity.
Result<void> commit_transaction(PGconn* conn) {
    PGresult* raw = PQexec(conn, "COMMIT");
    PgResult result{raw};
    if (!raw) {
        return unexpected(err("memory.commit_unknown",
                              "memory COMMIT reply was not observed"));
    }
    const auto status = PQresultStatus(raw);
    if (status == PGRES_COMMAND_OK) return {};
    if (status == PGRES_FATAL_ERROR && class_08(raw)) {
        return unexpected(err("memory.commit_unknown",
                              "memory COMMIT connection outcome unknown"));
    }
    const Error failure = sanitized_error("commit", raw);
    const auto rollback_result = rollback(conn);
    (void)rollback_result;
    return unexpected(failure);
}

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
        const int hi = hex_digit(text[i]);
        const int lo = hex_digit(text[i + 1]);
        if (hi < 0 || lo < 0) return {};
        out.push_back(static_cast<std::byte>((hi << 4) | lo));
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

std::optional<std::string> optional_text_at(PGresult* result, int row, int column) {
    if (null_at(result, row, column)) return std::nullopt;
    return text_at(result, row, column);
}

bool valid_options(const PostgresMemoryStoreOptions& options) {
    return !options.connection_string.empty() && options.connect_timeout_seconds >= 1 &&
           options.statement_timeout_ms >= 0 && options.lock_timeout_ms >= 0 &&
           options.client_query_timeout_ms > 0 && options.pool_size >= 1 &&
           options.pool_size <= 16 && options.pool_acquire_timeout_ms > 0;
}

struct RevisionData {
    MemoryKind kind{MemoryKind::fact};
    std::string content;
    std::optional<MemoryStructure> structure;
    std::int64_t valid_from_ms{0};
    std::optional<std::int64_t> valid_to_ms;
    std::int64_t observed_at_ms{0};
    double confidence{1};
    double importance{0};
    std::int64_t decay_half_life_ms{0};
    std::uint64_t source_seq{1};
    std::string inducer_version{"v1"};
};

std::optional<MemoryStructure> structure_from(PGresult* result, int row, int schema_column) {
    if (i64_at(result, row, schema_column) != 1) return std::nullopt;
    MemoryStructure structure;
    structure.lexicon_version = text_at(result, row, schema_column + 1);
    structure.subject = text_at(result, row, schema_column + 2);
    structure.predicate = text_at(result, row, schema_column + 3);
    structure.object = text_at(result, row, schema_column + 4);
    const std::int64_t object_type = i64_at(result, row, schema_column + 5);
    if (object_type == 1) structure.object_type = MemoryObjectType::entity;
    else if (object_type == 2) structure.object_type = MemoryObjectType::literal;
    else if (object_type == 3) structure.object_type = MemoryObjectType::time;
    else return std::nullopt;
    return structure;
}

void append_scope_params(Params& params, const MemoryScope& scope) {
    params.add_id(scope.tenant);
    params.add_id(scope.world);
    params.add_id(scope.owner);
    params.add_id(scope.persona);
    params.add_id(scope.session);
}

Params scope_params(const MemoryScope& scope) {
    Params params;
    append_scope_params(params, scope);
    return params;
}

std::string scope_clause() {
    return "tenant_id = $1 AND world_id = $2 AND owner_id = $3 AND persona_id = $4 "
           "AND session_id = $5";
}

Result<void> begin_transaction(PGconn* conn) {
    auto begun = execute_simple(conn, "BEGIN");
    if (!begun) return unexpected(begun.error());
    return {};
}

Result<std::uint64_t> lock_scope(PGconn* conn, const MemoryScope& scope,
                                 std::int64_t now_ms) {
    Params insert = scope_params(scope);
    insert.add_i64(0);
    insert.add_i64(now_ms);
    const std::string sql =
        "INSERT INTO oly_cell.memory_scopes (tenant_id, world_id, owner_id, persona_id, "
        "session_id, next_watermark, updated_at_ms) VALUES ($1,$2,$3,$4,$5,$6,$7) "
        "ON CONFLICT (tenant_id, world_id, owner_id, persona_id, session_id) DO NOTHING";
    auto inserted = execute(conn, sql, insert);
    if (!inserted) return unexpected(inserted.error());
    Params select = scope_params(scope);
    auto rows = execute(conn,
        "SELECT next_watermark FROM oly_cell.memory_scopes WHERE " + scope_clause() +
            " FOR UPDATE",
        select);
    if (!rows || PQntuples(rows->get()) != 1) {
        return unexpected(err("memory.storage_corrupt", "scope row missing after insert"));
    }
    return u64_at(rows->get(), 0, 0);
}

void append_structure_params(Params& params, const std::optional<MemoryStructure>& structure) {
    if (!structure) {
        params.add_i64(0);
        params.add(std::string{});
        params.add(std::string{});
        params.add(std::string{});
        params.add(std::string{});
        params.add_i64(0);
        return;
    }
    params.add_i64(1);
    params.add(structure->lexicon_version);
    params.add(structure->subject);
    params.add(structure->predicate);
    params.add(structure->object);
    params.add_i64(static_cast<std::int64_t>(structure->object_type));
}

Result<void> update_meta(PGconn* conn, const MemoryScope& scope, std::uint64_t watermark,
                         std::int64_t now_ms) {
    Params count_params = scope_params(scope);
    auto count_rows = execute(conn,
        "SELECT count(*) FROM oly_cell.memory_search_docs WHERE " + scope_clause(),
        count_params);
    if (!count_rows) return unexpected(count_rows.error());
    const std::uint64_t active = u64_at(count_rows->get(), 0, 0);
    Params upsert = scope_params(scope);
    upsert.add_i64(1);
    upsert.add_u64(watermark);
    upsert.add_u64(active);
    upsert.add_i64(now_ms);
    const std::string sql =
        "INSERT INTO oly_cell.memory_index_meta (tenant_id, world_id, owner_id, persona_id, "
        "session_id, index_version, watermark, active_docs, updated_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9) "
        "ON CONFLICT (tenant_id, world_id, owner_id, persona_id, session_id) DO UPDATE "
        "SET index_version = EXCLUDED.index_version, watermark = EXCLUDED.watermark, "
        "active_docs = EXCLUDED.active_docs, updated_at_ms = EXCLUDED.updated_at_ms";
    auto upserted = execute(conn, sql, upsert);
    if (!upserted) return unexpected(upserted.error());
    return {};
}

Result<void> require_not_forgotten(PGconn* conn, const MemoryScope& scope,
                                   MemoryId memory) {
    Params params = scope_params(scope);
    params.add_id(memory);
    auto rows = execute(conn,
        "SELECT 1 FROM oly_cell.memory_forgets WHERE " + scope_clause() +
            " AND memory_id = $6",
        params, "forget.guard");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 1) {
        return unexpected(err("memory.forgotten_terminal",
                              "forgotten memory rejects further writes"));
    }
    return {};
}

Result<std::int64_t> latest_retention_ms(PGconn* conn, const MemoryScope& scope) {
    Params params = scope_params(scope);
    auto rows = execute(conn,
        "SELECT COALESCE((SELECT retention_ms FROM "
        "oly_cell.memory_scope_retention_policies WHERE " + scope_clause() +
            " ORDER BY revision DESC LIMIT 1), 0)",
        params, "retention.latest");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) != 1) {
        return unexpected(err("memory.storage_corrupt", "retention policy lookup failed"));
    }
    return i64_at(rows->get(), 0, 0);
}

Result<std::int64_t> current_wall_ms(PGconn* conn) {
    Params params;
    auto rows = execute(conn, "SELECT oly_cell.wall_ms()", params, "wall.now");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) != 1) {
        return unexpected(err("memory.storage_corrupt", "database clock failed"));
    }
    return i64_at(rows->get(), 0, 0);
}

Result<MemoryRetentionState> retention_state_at(PGconn* conn, const MemoryScope& scope,
                                                MemoryId memory,
                                                std::uint64_t latest_revision) {
    Params params = scope_params(scope);
    params.add_id(memory);
    params.add_u64(latest_revision);
    auto rows = execute(conn,
        "SELECT EXISTS (SELECT 1 FROM oly_cell.memory_forgets f WHERE f.tenant_id = $1 "
        "AND f.world_id = $2 AND f.owner_id = $3 AND f.persona_id = $4 "
        "AND f.session_id = $5 AND f.memory_id = $6), "
        "COALESCE((SELECT p.retention_ms FROM oly_cell.memory_scope_retention_policies p "
        "WHERE p.tenant_id = $1 AND p.world_id = $2 AND p.owner_id = $3 "
        "AND p.persona_id = $4 AND p.session_id = $5 ORDER BY p.revision DESC LIMIT 1), 0), "
        "(SELECT r.recorded_at_ms FROM oly_cell.memory_revisions r WHERE r.tenant_id = $1 "
        "AND r.world_id = $2 AND r.owner_id = $3 AND r.persona_id = $4 "
        "AND r.session_id = $5 AND r.memory_id = $6 AND r.revision = $7), "
        "oly_cell.wall_ms()",
        params, "retention.state");
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) != 1) {
        return unexpected(err("memory.storage_corrupt", "retention state lookup failed"));
    }
    PGresult* row = rows->get();
    return compute_memory_retention_state(bool_at(row, 0, 0), i64_at(row, 0, 1),
                                          i64_at(row, 0, 2), i64_at(row, 0, 3));
}

Result<void> insert_projection(PGconn* conn, const MemoryScope& scope,
                               const MemoryId& memory, const RevisionData& revision,
                               const MemoryOverlayState& overlay,
                               MemoryEffectiveState effective, std::uint64_t candidate_revision,
                               std::uint64_t watermark, std::int64_t now_ms) {
    if (effective != MemoryEffectiveState::active) return {};
    const std::string content = overlay.edited_content ? *overlay.edited_content
                                                       : revision.content;
    Params doc = scope_params(scope);
    doc.add_id(memory);
    doc.add_u64(candidate_revision);
    doc.add_u64(overlay.revision);
    doc.add_u64(overlay.base_candidate_revision);
    doc.add(std::string{memory_effective_state_name(effective)});
    doc.add(content);
    append_structure_params(doc, revision.structure);
    doc.add_i64(revision.valid_from_ms);
    doc.add_optional_i64(revision.valid_to_ms);
    doc.add_i64(revision.observed_at_ms);
    doc.add_double(revision.confidence);
    doc.add_double(revision.importance);
    doc.add_optional_double(overlay.importance);
    doc.add_i64(revision.decay_half_life_ms);
    doc.add_u64(revision.source_seq);
    doc.add_i64(static_cast<std::int64_t>(revision.kind));
    doc.add(revision.inducer_version);
    doc.add_u64(watermark);
    doc.add_i64(now_ms);
    const std::string sql =
        "INSERT INTO oly_cell.memory_search_docs (tenant_id, world_id, owner_id, persona_id, "
        "session_id, memory_id, candidate_revision, overlay_revision, overlay_base_revision, "
        "state, content, structure_schema, lexicon_version, subject, predicate, object_value, "
        "object_type, valid_from_ms, valid_to_ms, observed_at_ms, candidate_confidence, "
        "candidate_importance, overlay_importance, decay_half_life_ms, source_seq, kind, "
        "inducer_version, index_watermark, updated_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19,$20,"
        "$21,$22,$23,$24,$25,$26,$27,$28,$29)";
    auto inserted = execute(conn, sql, doc);
    if (!inserted) return unexpected(inserted.error());
    auto terms = memory_document_terms(content);
    if (!terms) return unexpected(terms.error());
    for (const auto& term : *terms) {
        Params term_params = scope_params(scope);
        term_params.add_id(memory);
        term_params.add(term.term);
        term_params.add_i64(term.tf);
        term_params.add_u64(candidate_revision);
        term_params.add_u64(overlay.revision);
        auto term_row = execute(conn,
            "INSERT INTO oly_cell.memory_search_terms (tenant_id, world_id, owner_id, "
            "persona_id, session_id, memory_id, term, tf, candidate_revision, "
            "overlay_revision) VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10)",
            term_params);
        if (!term_row) return unexpected(term_row.error());
    }
    if (revision.structure) {
        for (const auto role : {1, 2}) {
            const std::string& value =
                role == 1 ? revision.structure->subject : revision.structure->object;
            Params entity = scope_params(scope);
            entity.add_id(memory);
            entity.add_i64(role);
            entity.add(value);
            auto entity_row = execute(conn,
                "INSERT INTO oly_cell.memory_entities (tenant_id, world_id, owner_id, "
                "persona_id, session_id, memory_id, role, value) "
                "VALUES ($1,$2,$3,$4,$5,$6,$7,$8)",
                entity);
            if (!entity_row) return unexpected(entity_row.error());
        }
        Params predicate = scope_params(scope);
        predicate.add_id(memory);
        predicate.add(revision.structure->lexicon_version);
        predicate.add(revision.structure->predicate);
        auto predicate_row = execute(conn,
            "INSERT INTO oly_cell.memory_predicates (tenant_id, world_id, owner_id, "
            "persona_id, session_id, memory_id, lexicon_version, predicate) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7,$8)",
            predicate);
        if (!predicate_row) return unexpected(predicate_row.error());
    }
    return {};
}

Result<void> replace_projection(PGconn* conn, const MemoryScope& scope,
                                const MemoryId& memory, const RevisionData& revision,
                                const MemoryOverlayState& overlay,
                                MemoryEffectiveState effective, std::uint64_t candidate_revision,
                                std::uint64_t watermark, std::int64_t now_ms) {
    for (const auto* table : {"memory_search_terms", "memory_entities",
                              "memory_predicates", "memory_search_docs"}) {
        Params params = scope_params(scope);
        params.add_id(memory);
        auto removed = execute(conn, "DELETE FROM oly_cell." + std::string(table) +
                                         " WHERE " + scope_clause() + " AND memory_id = $6",
                               params);
        if (!removed) return unexpected(removed.error());
    }
    return insert_projection(conn, scope, memory, revision, overlay, effective,
                             candidate_revision, watermark, now_ms);
}

RevisionData revision_from_put(const MemoryRevisionInput& input) {
    RevisionData revision;
    revision.kind = input.kind;
    revision.content = input.content;
    revision.structure = input.structure;
    revision.valid_from_ms = input.valid_from_ms;
    revision.valid_to_ms = input.valid_to_ms;
    revision.observed_at_ms = input.observed_at_ms;
    revision.confidence = input.confidence;
    revision.importance = input.importance;
    revision.decay_half_life_ms = input.decay_half_life_ms;
    revision.source_seq = input.source_seq;
    revision.inducer_version = input.inducer_version;
    return revision;
}

struct StoredHead {
    std::uint64_t latest_revision{};
    MemoryOverlayState overlay;
    MemoryEffectiveState effective{MemoryEffectiveState::active};
};

Result<StoredHead> read_head(PGresult* rows, int row) {
    StoredHead head;
    head.latest_revision = u64_at(rows, row, 0);
    head.overlay.revision = u64_at(rows, row, 1);
    head.overlay.base_candidate_revision = u64_at(rows, row, 2);
    if (const auto op = optional_text_at(rows, row, 3)) {
        if (const auto parsed = memory_overlay_op_from_name(*op)) head.overlay.last_op = *parsed;
    }
    head.overlay.deleted = bool_at(rows, row, 4);
    head.overlay.edited_content = optional_text_at(rows, row, 5);
    head.overlay.merge_target = id_at<MemoryId>(rows, row, 6);
    if (!null_at(rows, row, 7)) head.overlay.importance = double_at(rows, row, 7);
    const auto state = text_at(rows, row, 8);
    if (state == "deleted") head.effective = MemoryEffectiveState::deleted;
    else if (state == "merged") head.effective = MemoryEffectiveState::merged;
    else head.effective = MemoryEffectiveState::active;
    return head;
}

std::string head_columns() {
    return "latest_revision, latest_overlay_revision, overlay_base_revision, overlay_op, "
           "overlay_deleted, overlay_content, overlay_merge_target, overlay_importance, "
           "effective_state";
}

Result<RevisionData> read_revision(PGconn* conn, const MemoryScope& scope,
                                   const MemoryId& memory, std::uint64_t revision) {
    Params params = scope_params(scope);
    params.add_id(memory);
    params.add_u64(revision);
    auto rows = execute(conn,
        "SELECT kind, content, structure_schema, lexicon_version, subject, predicate, "
        "object_value, object_type, valid_from_ms, valid_to_ms, observed_at_ms, confidence, "
        "importance, decay_half_life_ms, source_seq, inducer_version "
        "FROM oly_cell.memory_revisions WHERE " + scope_clause() +
            " AND memory_id = $6 AND revision = $7",
        params);
    if (!rows || PQntuples(rows->get()) != 1) {
        return unexpected(err("memory.not_found", "memory revision not found"));
    }
    PGresult* row = rows->get();
    RevisionData data;
    const std::int64_t kind = i64_at(row, 0, 0);
    data.kind = kind == 2 ? MemoryKind::summary
                          : (kind == 3 ? MemoryKind::episode : MemoryKind::fact);
    data.content = text_at(row, 0, 1);
    data.structure = structure_from(row, 0, 2);
    data.valid_from_ms = i64_at(row, 0, 8);
    if (!null_at(row, 0, 9)) data.valid_to_ms = i64_at(row, 0, 9);
    data.observed_at_ms = i64_at(row, 0, 10);
    data.confidence = double_at(row, 0, 11);
    data.importance = double_at(row, 0, 12);
    data.decay_half_life_ms = i64_at(row, 0, 13);
    data.source_seq = u64_at(row, 0, 14);
    data.inducer_version = text_at(row, 0, 15);
    return data;
}

struct StoredReceipt {
    std::uint64_t candidate_revision{};
    std::uint64_t overlay_revision{};
    std::uint64_t overlay_base_revision{};
    MemoryOverlayState overlay;
    MemoryEffectiveState effective{MemoryEffectiveState::active};
    MemoryId memory;
};

Result<StoredReceipt> read_receipt(PGresult* rows) {
    StoredReceipt receipt;
    receipt.memory = *id_at<MemoryId>(rows, 0, 0);
    receipt.candidate_revision = u64_at(rows, 0, 1);
    receipt.overlay_revision = u64_at(rows, 0, 2);
    receipt.overlay_base_revision = u64_at(rows, 0, 3);
    if (const auto op = optional_text_at(rows, 0, 4)) {
        if (const auto parsed = memory_overlay_op_from_name(*op)) {
            receipt.overlay.last_op = *parsed;
        }
    }
    receipt.overlay.revision = receipt.overlay_revision;
    receipt.overlay.base_candidate_revision = receipt.overlay_base_revision;
    receipt.overlay.deleted = bool_at(rows, 0, 5);
    receipt.overlay.edited_content = optional_text_at(rows, 0, 6);
    receipt.overlay.merge_target = id_at<MemoryId>(rows, 0, 7);
    if (!null_at(rows, 0, 8)) receipt.overlay.importance = double_at(rows, 0, 8);
    const auto state = text_at(rows, 0, 9);
    if (state == "deleted") receipt.effective = MemoryEffectiveState::deleted;
    else if (state == "merged") receipt.effective = MemoryEffectiveState::merged;
    else receipt.effective = MemoryEffectiveState::active;
    return receipt;
}

Result<std::optional<StoredReceipt>> lookup_receipt(PGconn* conn, const MemoryScope& scope,
                                                    std::string_view action,
                                                    const CommandId& command,
                                                    const cell::RequestDigest& digest) {
    Params params = scope_params(scope);
    params.add(std::string(action));
    params.add_id(command);
    auto rows = execute(conn,
        "SELECT memory_id, candidate_revision, overlay_revision, overlay_base_revision, "
        "overlay_op, overlay_deleted, overlay_edited_content, overlay_merge_target, "
        "overlay_importance, effective_state, digest_version, digest_hash "
        "FROM oly_cell.memory_commands WHERE " + scope_clause() +
            " AND action = $6 AND command_id = $7",
        params);
    if (!rows) return unexpected(rows.error());
    if (PQntuples(rows->get()) == 0) return std::optional<StoredReceipt>{};
    PGresult* row = rows->get();
    const std::int64_t version = i64_at(row, 0, 10);
    const auto hash_bytes = bytea_at(row, 0, 11);
    if (version != static_cast<std::int64_t>(digest.version) || hash_bytes.size() != 32 ||
        !std::equal(hash_bytes.begin(), hash_bytes.end(), digest.hash.bytes.begin())) {
        return unexpected(err("memory.identity_conflict",
                              "command key reused with different request digest"));
    }
    auto receipt = read_receipt(row);
    if (!receipt) return unexpected(receipt.error());
    return std::optional<StoredReceipt>{*receipt};
}

Result<void> write_receipt(PGconn* conn, const MemoryScope& scope, std::string_view action,
                           const CommandId& command, const cell::RequestDigest& digest,
                           const MemoryId& memory, std::uint64_t candidate_revision,
                           const MemoryOverlayState& overlay, MemoryEffectiveState effective,
                           std::int64_t now_ms) {
    Params params = scope_params(scope);
    params.add(std::string(action));
    params.add_id(command);
    params.add_i64(static_cast<std::int64_t>(digest.version));
    params.add_content(digest.hash);
    params.add_id(memory);
    params.add_u64(candidate_revision);
    params.add_u64(overlay.revision);
    params.add_u64(overlay.base_candidate_revision);
    params.add(std::string{overlay.revision == 0 ? "" : memory_overlay_op_name(overlay.last_op)});
    params.add_bool(overlay.deleted);
    if (overlay.edited_content) params.add(*overlay.edited_content);
    else params.add_null();
    if (overlay.merge_target) params.add_id(*overlay.merge_target);
    else params.add_null();
    params.add_optional_double(overlay.importance);
    params.add(std::string{memory_effective_state_name(effective)});
    params.add_i64(now_ms);
    const std::string sql =
        "INSERT INTO oly_cell.memory_commands (tenant_id, world_id, owner_id, persona_id, "
        "session_id, action, command_id, digest_version, digest_hash, memory_id, "
        "candidate_revision, overlay_revision, overlay_base_revision, overlay_op, "
        "overlay_deleted, overlay_edited_content, overlay_merge_target, overlay_importance, "
        "effective_state, recorded_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19,$20)";
    auto inserted = execute(conn, sql, params);
    if (!inserted) return unexpected(inserted.error());
    return {};
}

Result<void> cleanup_failed(PGconn* conn) {
    (void)rollback(conn);
    return {};
}

} // namespace

struct PostgresMemoryStore::Impl {
    explicit Impl(PostgresMemoryStoreOptions options_in) : options(std::move(options_in)) {}

    PostgresMemoryStoreOptions options;
    std::mutex pool_mutex;
    std::condition_variable pool_cv;
    std::vector<PGconn*> connections;
    std::vector<bool> busy;

    PGconn* open_connection() {
        PGconn* conn = PQconnectdb(options.connection_string.c_str());
        if (!conn || PQstatus(conn) != CONNECTION_OK) {
            if (conn) PQfinish(conn);
            return nullptr;
        }
        if (options.statement_timeout_ms > 0) {
            const std::string statement = "SET statement_timeout = " +
                                          std::to_string(options.statement_timeout_ms);
            PGresult* set_result = PQexec(conn, statement.c_str());
            if (set_result) PQclear(set_result);
        }
        if (options.lock_timeout_ms > 0) {
            const std::string lock = "SET lock_timeout = " +
                                     std::to_string(options.lock_timeout_ms);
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
                std::lock_guard<std::mutex> lock(owner->pool_mutex);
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

    Result<Lease> acquire() {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(options.pool_acquire_timeout_ms);
        std::unique_lock<std::mutex> lock(pool_mutex);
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
                    return unexpected(err("memory.storage_unavailable",
                                          "cannot open PostgreSQL connection"));
                }
                busy[i] = true;
                return Lease{this, conn, i};
            }
            if (pool_cv.wait_until(lock, deadline) == std::cv_status::timeout) {
                return unexpected(err("memory.pool_exhausted",
                                      "memory connection pool is exhausted"));
            }
        }
    }

    void close_all() {
        std::lock_guard<std::mutex> lock(pool_mutex);
        for (PGconn*& conn : connections) {
            if (conn) PQfinish(conn);
            conn = nullptr;
        }
        busy.assign(connections.size(), false);
    }

    Result<MemoryRevisionResult> put_revision(const MemoryPutRevisionRequest& request) {
        auto valid = validate_memory_put_revision_request(request);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        auto begun = begin_transaction(lease->conn);
        if (!begun) return unexpected(begun.error());
        const auto now = request.identity.issued_at.value;
        auto watermark = lock_scope(lease->conn, request.scope, now);
        if (!watermark) {
            (void)cleanup_failed(lease->conn);
            return unexpected(watermark.error());
        }
        auto guarded = require_not_forgotten(lease->conn, request.scope, request.memory);
        if (!guarded) {
            (void)cleanup_failed(lease->conn);
            return unexpected(guarded.error());
        }
        auto existing = lookup_receipt(lease->conn, request.scope, memory_revision_put_action,
                                       request.identity.key.command, request.digest);
        if (!existing) {
            (void)cleanup_failed(lease->conn);
            return unexpected(existing.error());
        }
        if (*existing) {
            MemoryRevisionResult replayed;
            replayed.scope = request.scope;
            replayed.memory = (*existing)->memory;
            replayed.revision = (*existing)->candidate_revision;
            replayed.overlay = (*existing)->overlay;
            replayed.overlay_revision = (*existing)->overlay_revision;
            replayed.overlay_base_revision = (*existing)->overlay_base_revision;
            replayed.effective_state = (*existing)->effective;
            replayed.replayed = true;
            auto committed = commit_transaction(lease->conn);
            if (!committed) return unexpected(committed.error());
            return replayed;
        }
        Params head_params = scope_params(request.scope);
        head_params.add_id(request.memory);
        auto heads = execute(lease->conn,
            "SELECT " + head_columns() + " FROM oly_cell.memory_heads WHERE " +
                scope_clause() + " AND memory_id = $6 FOR UPDATE",
            head_params);
        if (!heads) {
            (void)cleanup_failed(lease->conn);
            return unexpected(heads.error());
        }
        StoredHead head;
        const bool has_head = PQntuples(heads->get()) == 1;
        if (has_head) {
            auto parsed = read_head(heads->get(), 0);
            if (!parsed) {
                (void)cleanup_failed(lease->conn);
                return unexpected(parsed.error());
            }
            head = *parsed;
        }
        if (request.expected_revision != head.latest_revision) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.revision_conflict",
                                  "expected revision does not match current head"));
        }
        const std::uint64_t revision = head.latest_revision + 1;
        if (revision >= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.revision_exhausted", "revision overflow"));
        }
        const auto revision_input = request.input;
        Params insert_revision = scope_params(request.scope);
        insert_revision.add_id(request.memory);
        insert_revision.add_u64(revision);
        insert_revision.add_i64(static_cast<std::int64_t>(revision_input.kind));
        insert_revision.add(revision_input.content);
        insert_revision.add_content(memory_content_digest(revision_input.content));
        append_structure_params(insert_revision, revision_input.structure);
        insert_revision.add_i64(revision_input.valid_from_ms);
        insert_revision.add_optional_i64(revision_input.valid_to_ms);
        insert_revision.add_i64(revision_input.observed_at_ms);
        insert_revision.add_double(revision_input.confidence);
        insert_revision.add_double(revision_input.importance);
        insert_revision.add_i64(revision_input.decay_half_life_ms);
        insert_revision.add_u64(revision_input.source_seq);
        insert_revision.add(revision_input.inducer_version);
        insert_revision.add_i64(now);
        const std::string revision_sql =
            "INSERT INTO oly_cell.memory_revisions (tenant_id, world_id, owner_id, persona_id, "
            "session_id, memory_id, revision, kind, content, content_digest, structure_schema, "
            "lexicon_version, subject, predicate, object_value, object_type, valid_from_ms, "
            "valid_to_ms, observed_at_ms, confidence, importance, decay_half_life_ms, "
            "source_seq, inducer_version, recorded_at_ms) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19,"
            "$20,$21,$22,$23,$24,$25)";
        auto stored_revision = execute(lease->conn, revision_sql, insert_revision);
        if (!stored_revision) {
            (void)cleanup_failed(lease->conn);
            return unexpected(stored_revision.error());
        }
        if (has_head) {
            Params update_head = scope_params(request.scope);
            update_head.add_id(request.memory);
            update_head.add_u64(revision);
            update_head.add_i64(now);
            auto updated = execute(lease->conn,
                "UPDATE oly_cell.memory_heads SET latest_revision = $7, updated_at_ms = $8 "
                "WHERE " + scope_clause() + " AND memory_id = $6",
                update_head);
            if (!updated) {
                (void)cleanup_failed(lease->conn);
                return unexpected(updated.error());
            }
        } else {
            Params insert_head = scope_params(request.scope);
            insert_head.add_id(request.memory);
            insert_head.add_u64(revision);
            insert_head.add_i64(now);
            auto inserted_head = execute(lease->conn,
                "INSERT INTO oly_cell.memory_heads (tenant_id, world_id, owner_id, persona_id, "
                "session_id, memory_id, latest_revision, updated_at_ms) "
                "VALUES ($1,$2,$3,$4,$5,$6,$7,$8)",
                insert_head);
            if (!inserted_head) {
                (void)cleanup_failed(lease->conn);
                return unexpected(inserted_head.error());
            }
        }
        const std::uint64_t next_watermark = *watermark + 1;
        Params bump = scope_params(request.scope);
        bump.add_u64(next_watermark);
        bump.add_i64(now);
        auto bumped = execute(lease->conn,
            "UPDATE oly_cell.memory_scopes SET next_watermark = $6, updated_at_ms = $7 "
            "WHERE " + scope_clause(),
            bump);
        if (!bumped) {
            (void)cleanup_failed(lease->conn);
            return unexpected(bumped.error());
        }
        const RevisionData projection_revision = revision_from_put(revision_input);
        auto projected = replace_projection(lease->conn, request.scope, request.memory,
                                            projection_revision, head.overlay, head.effective,
                                            revision, next_watermark, now);
        if (!projected) {
            (void)cleanup_failed(lease->conn);
            return unexpected(projected.error());
        }
        auto meta = update_meta(lease->conn, request.scope, next_watermark, now);
        if (!meta) {
            (void)cleanup_failed(lease->conn);
            return unexpected(meta.error());
        }
        auto receipt = write_receipt(lease->conn, request.scope, memory_revision_put_action,
                                     request.identity.key.command, request.digest,
                                     request.memory, revision, head.overlay, head.effective, now);
        if (!receipt) {
            (void)cleanup_failed(lease->conn);
            return unexpected(receipt.error());
        }
        auto committed = commit_transaction(lease->conn);
        if (!committed) return unexpected(committed.error());
        MemoryRevisionResult result;
        result.scope = request.scope;
        result.memory = request.memory;
        result.revision = revision;
        result.overlay = head.overlay;
        result.overlay_revision = head.overlay.revision;
        result.overlay_base_revision = head.overlay.base_candidate_revision;
        result.effective_state = head.effective;
        return result;
    }

    Result<MemoryReviewResult> review(const MemoryReviewRequest& request) {
        auto valid = validate_memory_review_request(request);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        auto begun = begin_transaction(lease->conn);
        if (!begun) return unexpected(begun.error());
        const auto now = request.identity.issued_at.value;
        auto watermark = lock_scope(lease->conn, request.scope, now);
        if (!watermark) {
            (void)cleanup_failed(lease->conn);
            return unexpected(watermark.error());
        }
        auto guarded = require_not_forgotten(lease->conn, request.scope, request.memory);
        if (!guarded) {
            (void)cleanup_failed(lease->conn);
            return unexpected(guarded.error());
        }
        auto existing = lookup_receipt(lease->conn, request.scope, memory_review_action,
                                       request.identity.key.command, request.digest);
        if (!existing) {
            (void)cleanup_failed(lease->conn);
            return unexpected(existing.error());
        }
        if (*existing) {
            MemoryReviewResult replayed;
            replayed.scope = request.scope;
            replayed.memory = (*existing)->memory;
            replayed.candidate_revision = (*existing)->candidate_revision;
            replayed.overlay = (*existing)->overlay;
            replayed.overlay_revision = (*existing)->overlay_revision;
            replayed.overlay_base_revision = (*existing)->overlay_base_revision;
            replayed.effective_state = (*existing)->effective;
            replayed.replayed = true;
            auto committed = commit_transaction(lease->conn);
            if (!committed) return unexpected(committed.error());
            return replayed;
        }
        Params head_params = scope_params(request.scope);
        head_params.add_id(request.memory);
        auto heads = execute(lease->conn,
            "SELECT " + head_columns() + " FROM oly_cell.memory_heads WHERE " +
                scope_clause() + " AND memory_id = $6 FOR UPDATE",
            head_params);
        if (!heads || PQntuples(heads->get()) != 1) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.review_target_missing", "memory head not found"));
        }
        auto parsed_head = read_head(heads->get(), 0);
        if (!parsed_head) {
            (void)cleanup_failed(lease->conn);
            return unexpected(parsed_head.error());
        }
        StoredHead head = *parsed_head;
        if (head.latest_revision != request.expected_candidate_revision) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.review_candidate_conflict",
                                  "candidate revision does not match head"));
        }
        if (head.overlay.revision != request.expected_overlay_revision) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.review_overlay_conflict",
                                  "overlay revision does not match head"));
        }
        if (request.op == MemoryOverlayOp::Merge) {
            Params target = scope_params(request.scope);
            target.add_id(request.merge_target);
            auto found = execute(lease->conn,
                "SELECT 1 FROM oly_cell.memory_heads WHERE " + scope_clause() +
                    " AND memory_id = $6",
                target);
            if (!found || PQntuples(found->get()) != 1) {
                (void)cleanup_failed(lease->conn);
                return unexpected(err("memory.review_merge_target_missing",
                                      "merge target not found in scope"));
            }
            auto target_guard =
                require_not_forgotten(lease->conn, request.scope, request.merge_target);
            if (!target_guard) {
                (void)cleanup_failed(lease->conn);
                return unexpected(target_guard.error());
            }
        }
        auto folded = fold_memory_overlay(head.overlay, request);
        if (!folded) {
            (void)cleanup_failed(lease->conn);
            return unexpected(folded.error());
        }
        if (folded->revision != request.expected_overlay_revision + 1) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.review_overlay_conflict",
                                  "overlay revision did not advance by one"));
        }
        const auto candidate_revision = head.latest_revision;
        auto revision_data = read_revision(lease->conn, request.scope, request.memory,
                                           candidate_revision);
        if (!revision_data) {
            (void)cleanup_failed(lease->conn);
            return unexpected(revision_data.error());
        }
        MemoryOverlayState overlay = *folded;
        overlay.revision = request.expected_overlay_revision + 1;
        overlay.base_candidate_revision = request.expected_candidate_revision;
        Params overlay_params = scope_params(request.scope);
        overlay_params.add_id(request.memory);
        overlay_params.add_u64(overlay.revision);
        overlay_params.add_u64(overlay.base_candidate_revision);
        overlay_params.add(std::string{memory_overlay_op_name(request.op)});
        overlay_params.add_id(request.identity.key.principal);
        overlay_params.add_id(request.identity.key.command);
        overlay_params.add(std::string{request.op == MemoryOverlayOp::Edit ? request.content
                                                                         : std::string{}});
        overlay_params.add_double(request.op == MemoryOverlayOp::PinImportance
                                      ? request.importance
                                      : 0.0);
        if (request.op == MemoryOverlayOp::Merge) {
            overlay_params.add_id(request.merge_target);
        } else {
            overlay_params.add_null();
        }
        overlay_params.add_i64(now);
        const std::string overlay_sql =
            "INSERT INTO oly_cell.memory_overlays (tenant_id, world_id, owner_id, persona_id, "
            "session_id, memory_id, overlay_revision, base_candidate_revision, op, operator_id, "
            "command_id, content, importance, merge_target, recorded_at_ms) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15)";
        auto stored_overlay = execute(lease->conn, overlay_sql, overlay_params,
                                      "review.overlay_insert");
        if (!stored_overlay) {
            (void)cleanup_failed(lease->conn);
            return unexpected(stored_overlay.error());
        }
        const auto effective = effective_memory_state(overlay);
        Params update_head = scope_params(request.scope);
        update_head.add_id(request.memory);
        update_head.add_u64(overlay.revision);
        update_head.add_u64(overlay.base_candidate_revision);
        update_head.add(std::string{memory_overlay_op_name(overlay.last_op)});
        update_head.add_bool(overlay.deleted);
        if (overlay.edited_content) update_head.add(*overlay.edited_content);
        else update_head.add_null();
        if (overlay.merge_target) update_head.add_id(*overlay.merge_target);
        else update_head.add_null();
        update_head.add_optional_double(overlay.importance);
        update_head.add_id(request.identity.key.principal);
        update_head.add(std::string{memory_effective_state_name(effective)});
        update_head.add_i64(now);
        auto updated_head = execute(lease->conn,
            "UPDATE oly_cell.memory_heads SET latest_overlay_revision = $7, "
            "overlay_base_revision = $8, overlay_op = $9, overlay_deleted = $10, "
            "overlay_content = $11, overlay_merge_target = $12, overlay_importance = $13, "
            "overlay_operator_id = $14, effective_state = $15, updated_at_ms = $16 "
            "WHERE " + scope_clause() + " AND memory_id = $6",
            update_head);
        if (!updated_head) {            (void)cleanup_failed(lease->conn);
            return unexpected(updated_head.error());
        }
        const std::uint64_t next_watermark = *watermark + 1;
        Params bump = scope_params(request.scope);
        bump.add_u64(next_watermark);
        bump.add_i64(now);
        auto bumped = execute(lease->conn,
            "UPDATE oly_cell.memory_scopes SET next_watermark = $6, updated_at_ms = $7 "
            "WHERE " + scope_clause(),
            bump);
        if (!bumped) {
            (void)cleanup_failed(lease->conn);
            return unexpected(bumped.error());
        }
        auto projected = replace_projection(lease->conn, request.scope, request.memory,
                                            *revision_data, overlay, effective,
                                            candidate_revision, next_watermark, now);
        if (!projected) {
            (void)cleanup_failed(lease->conn);
            return unexpected(projected.error());
        }
        auto meta = update_meta(lease->conn, request.scope, next_watermark, now);
        if (!meta) {
            (void)cleanup_failed(lease->conn);
            return unexpected(meta.error());
        }
        auto receipt = write_receipt(lease->conn, request.scope, memory_review_action,
                                     request.identity.key.command, request.digest,
                                     request.memory, candidate_revision, overlay, effective,
                                     now);
        if (!receipt) {
            (void)cleanup_failed(lease->conn);
            return unexpected(receipt.error());
        }
        auto committed = commit_transaction(lease->conn);
        if (!committed) return unexpected(committed.error());
        MemoryReviewResult result;
        result.scope = request.scope;
        result.memory = request.memory;
        result.candidate_revision = candidate_revision;
        result.overlay = overlay;
        result.overlay_revision = overlay.revision;
        result.overlay_base_revision = overlay.base_candidate_revision;
        result.effective_state = effective;
        return result;
    }

    Result<MemoryLegacyBindingResult> bind_legacy(const MemoryLegacyBindRequest& request) {
        auto valid = validate_memory_legacy_bind_request(request);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        auto begun = begin_transaction(lease->conn);
        if (!begun) return unexpected(begun.error());
        const auto now = request.identity.issued_at.value;
        auto watermark = lock_scope(lease->conn, request.scope, now);
        if (!watermark) {
            (void)cleanup_failed(lease->conn);
            return unexpected(watermark.error());
        }
        auto guarded = require_not_forgotten(lease->conn, request.scope, request.memory);
        if (!guarded) {
            (void)cleanup_failed(lease->conn);
            return unexpected(guarded.error());
        }
        auto existing = lookup_receipt(lease->conn, request.scope, memory_legacy_bind_action,
                                       request.identity.key.command, request.digest);
        if (!existing) {
            (void)cleanup_failed(lease->conn);
            return unexpected(existing.error());
        }
        if (*existing) {
            MemoryLegacyBindingResult replayed;
            replayed.scope = request.scope;
            replayed.legacy_fingerprint = request.legacy_fingerprint;
            replayed.memory = (*existing)->memory;
            replayed.candidate_revision = (*existing)->candidate_revision;
            replayed.replayed = true;
            auto committed = commit_transaction(lease->conn);
            if (!committed) return unexpected(committed.error());
            return replayed;
        }
        Params target = scope_params(request.scope);
        target.add_id(request.memory);
        target.add_u64(request.candidate_revision);
        auto target_rows = execute(lease->conn,
            "SELECT 1 FROM oly_cell.memory_revisions WHERE " + scope_clause() +
                " AND memory_id = $6 AND revision = $7",
            target);
        if (!target_rows || PQntuples(target_rows->get()) != 1) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.legacy_target_missing",
                                  "legacy binding target revision not found"));
        }
        Params fingerprint_params = scope_params(request.scope);
        fingerprint_params.add_content(request.legacy_fingerprint);
        auto fingerprint_rows = execute(lease->conn,
            "SELECT memory_id, candidate_revision FROM oly_cell.memory_legacy_bindings "
            "WHERE " + scope_clause() + " AND legacy_fingerprint = $6",
            fingerprint_params);
        if (!fingerprint_rows) {
            (void)cleanup_failed(lease->conn);
            return unexpected(fingerprint_rows.error());
        }
        if (PQntuples(fingerprint_rows->get()) == 1) {
            const auto bound_memory = id_at<MemoryId>(fingerprint_rows->get(), 0, 0);
            const auto bound_revision = u64_at(fingerprint_rows->get(), 0, 1);
            if (!bound_memory || *bound_memory != request.memory ||
                bound_revision != request.candidate_revision) {
                (void)cleanup_failed(lease->conn);
                return unexpected(err("memory.legacy_binding_conflict",
                                      "legacy fingerprint already bound to another target"));
            }
        }
        Params reverse_params = scope_params(request.scope);
        reverse_params.add_id(request.memory);
        reverse_params.add_u64(request.candidate_revision);
        auto reverse_rows = execute(lease->conn,
            "SELECT legacy_fingerprint FROM oly_cell.memory_legacy_bindings WHERE " +
                scope_clause() + " AND memory_id = $6 AND candidate_revision = $7",
            reverse_params);
        if (!reverse_rows) {
            (void)cleanup_failed(lease->conn);
            return unexpected(reverse_rows.error());
        }
        if (PQntuples(reverse_rows->get()) == 1) {
            const auto bound_fp = bytea_at(reverse_rows->get(), 0, 0);
            if (bound_fp.size() != 32 ||
                !std::equal(bound_fp.begin(), bound_fp.end(),
                            request.legacy_fingerprint.bytes.begin())) {
                (void)cleanup_failed(lease->conn);
                return unexpected(err("memory.legacy_binding_conflict",
                                      "target revision already bound to another fingerprint"));
            }
        }
        const bool inserted = PQntuples(fingerprint_rows->get()) == 0 &&
                              PQntuples(reverse_rows->get()) == 0;
        if (inserted) {
            Params bind_params = scope_params(request.scope);
            bind_params.add_content(request.legacy_fingerprint);
            bind_params.add_id(request.memory);
            bind_params.add_u64(request.candidate_revision);
            bind_params.add_i64(now);
            auto inserted_binding = execute(lease->conn,
                "INSERT INTO oly_cell.memory_legacy_bindings (tenant_id, world_id, owner_id, "
                "persona_id, session_id, legacy_fingerprint, memory_id, candidate_revision, "
                "bound_at_ms) VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9)",
                bind_params);
            if (!inserted_binding) {
                (void)cleanup_failed(lease->conn);
                return unexpected(err("memory.legacy_binding_conflict",
                                      "legacy binding conflict"));
            }
        }
        const std::uint64_t next_watermark = *watermark + (inserted ? 1 : 0);
        if (inserted) {
            Params bump = scope_params(request.scope);
            bump.add_u64(next_watermark);
            bump.add_i64(now);
            auto bumped = execute(lease->conn,
                "UPDATE oly_cell.memory_scopes SET next_watermark = $6, updated_at_ms = $7 "
                "WHERE " + scope_clause(),
                bump);
            if (!bumped) {
                (void)cleanup_failed(lease->conn);
                return unexpected(bumped.error());
            }
        }
        auto meta = update_meta(lease->conn, request.scope, next_watermark, now);
        if (!meta) {
            (void)cleanup_failed(lease->conn);
            return unexpected(meta.error());
        }
        MemoryOverlayState overlay;
        MemoryEffectiveState effective = MemoryEffectiveState::active;
        Params head = scope_params(request.scope);
        head.add_id(request.memory);
        auto head_rows = execute(lease->conn,
            "SELECT " + head_columns() + " FROM oly_cell.memory_heads WHERE " +
                scope_clause() + " AND memory_id = $6",
            head);
        if (!head_rows) {
            (void)cleanup_failed(lease->conn);
            return unexpected(head_rows.error());
        }
        if (PQntuples(head_rows->get()) == 1) {
            auto parsed = read_head(head_rows->get(), 0);
            if (parsed) {
                overlay = parsed->overlay;
                effective = parsed->effective;
            }
        }
        auto receipt = write_receipt(lease->conn, request.scope, memory_legacy_bind_action,
                                     request.identity.key.command, request.digest,
                                     request.memory, request.candidate_revision, overlay,
                                     effective, now);
        if (!receipt) {
            (void)cleanup_failed(lease->conn);
            return unexpected(receipt.error());
        }
        auto committed = commit_transaction(lease->conn);
        if (!committed) return unexpected(committed.error());
        MemoryLegacyBindingResult result;
        result.scope = request.scope;
        result.legacy_fingerprint = request.legacy_fingerprint;
        result.memory = request.memory;
        result.candidate_revision = request.candidate_revision;
        return result;
    }

    Result<MemoryLegacyBindingResult> resolve_legacy(
        const MemoryLegacyResolveRequest& request) {
        auto scope = validate_memory_scope(request.scope);
        if (!scope) return unexpected(scope.error());
        if (request.legacy_fingerprint.is_nil()) {
            return unexpected(err("memory.invalid_legacy_fingerprint",
                                  "legacy fingerprint must be non-zero"));
        }
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Params params = scope_params(request.scope);
        params.add_content(request.legacy_fingerprint);
        auto rows = execute(lease->conn,
            "SELECT memory_id, candidate_revision FROM oly_cell.memory_legacy_bindings "
            "WHERE " + scope_clause() + " AND legacy_fingerprint = $6",
            params);
        if (!rows) return unexpected(rows.error());
        if (PQntuples(rows->get()) != 1) {
            return unexpected(err("memory.legacy_fingerprint_unknown",
                                  "legacy fingerprint is not mapped"));
        }
        MemoryLegacyBindingResult result;
        result.scope = request.scope;
        result.legacy_fingerprint = request.legacy_fingerprint;
        result.memory = *id_at<MemoryId>(rows->get(), 0, 0);
        result.candidate_revision = u64_at(rows->get(), 0, 1);
        return result;
    }

    Result<MemoryRetentionResult> set_retention(
        const MemorySetRetentionRequest& request) {
        auto valid = validate_memory_set_retention_request(request);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        auto begun = begin_transaction(lease->conn);
        if (!begun) return unexpected(begun.error());
        const auto now = request.identity.issued_at.value;
        auto watermark = lock_scope(lease->conn, request.scope, now);
        if (!watermark) {
            (void)cleanup_failed(lease->conn);
            return unexpected(watermark.error());
        }
        Params existing_params = scope_params(request.scope);
        existing_params.add_id(request.identity.key.command);
        auto existing = execute(lease->conn,
            "SELECT revision, retention_ms, actor_id, command_id, digest_version, "
            "digest_hash, created_at_ms FROM "
            "oly_cell.memory_scope_retention_policies WHERE " + scope_clause() +
                " AND command_id = $6",
            existing_params, "retention.replay");
        if (!existing) {
            (void)cleanup_failed(lease->conn);
            return unexpected(existing.error());
        }
        if (PQntuples(existing->get()) > 1) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.storage_corrupt",
                                  "duplicate retention policy command"));
        }
        if (PQntuples(existing->get()) == 1) {
            PGresult* row = existing->get();
            const auto stored_hash = bytea_at(row, 0, 5);
            const bool digest_match =
                i64_at(row, 0, 4) == static_cast<std::int64_t>(request.digest.version) &&
                stored_hash.size() == 32 &&
                std::equal(stored_hash.begin(), stored_hash.end(),
                           request.digest.hash.bytes.begin());
            if (!digest_match) {
                (void)cleanup_failed(lease->conn);
                return unexpected(err("memory.identity_conflict",
                                      "command key reused with different retention request"));
            }
            MemoryRetentionResult replayed;
            replayed.policy.scope = request.scope;
            replayed.policy.revision = u64_at(row, 0, 0);
            replayed.policy.retention_ms = i64_at(row, 0, 1);
            replayed.policy.updated_by = *id_at<PrincipalId>(row, 0, 2);
            replayed.policy.command = *id_at<CommandId>(row, 0, 3);
            replayed.policy.updated_at_ms = i64_at(row, 0, 6);
            replayed.replayed = true;
            auto committed = commit_transaction(lease->conn);
            if (!committed) return unexpected(committed.error());
            return replayed;
        }
        Params latest_params = scope_params(request.scope);
        auto latest = execute(lease->conn,
            "SELECT COALESCE(MAX(revision), 0) FROM "
            "oly_cell.memory_scope_retention_policies WHERE " + scope_clause(),
            latest_params, "retention.latest_revision");
        if (!latest) {
            (void)cleanup_failed(lease->conn);
            return unexpected(latest.error());
        }
        if (PQntuples(latest->get()) != 1) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.storage_corrupt",
                                  "retention revision lookup failed"));
        }
        const std::uint64_t revision = u64_at(latest->get(), 0, 0) + 1;
        if (revision >= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.revision_exhausted",
                                  "retention policy revision overflow"));
        }
        Params insert = scope_params(request.scope);
        insert.add_u64(revision);
        insert.add_i64(request.retention_ms);
        insert.add_id(request.identity.key.principal);
        insert.add_id(request.identity.key.command);
        insert.add_i64(static_cast<std::int64_t>(request.digest.version));
        insert.add_content(request.digest.hash);
        insert.add_i64(now);
        auto inserted = execute(lease->conn,
            "INSERT INTO oly_cell.memory_scope_retention_policies (tenant_id, world_id, "
            "owner_id, persona_id, session_id, revision, retention_ms, actor_id, command_id, "
            "digest_version, digest_hash, created_at_ms) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12)",
            insert, "retention.insert");
        if (!inserted) {
            (void)cleanup_failed(lease->conn);
            return unexpected(inserted.error());
        }
        auto committed = commit_transaction(lease->conn);
        if (!committed) return unexpected(committed.error());
        MemoryRetentionResult result;
        result.policy.scope = request.scope;
        result.policy.revision = revision;
        result.policy.retention_ms = request.retention_ms;
        result.policy.updated_by = request.identity.key.principal;
        result.policy.command = request.identity.key.command;
        result.policy.updated_at_ms = now;
        return result;
    }

    Result<MemoryRetentionPolicyView> get_retention(const MemoryScope& scope) {
        auto valid = validate_memory_scope(scope);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Params params = scope_params(scope);
        auto rows = execute(lease->conn,
            "SELECT revision, retention_ms, actor_id, command_id, created_at_ms FROM "
            "oly_cell.memory_scope_retention_policies WHERE " + scope_clause() +
                " ORDER BY revision DESC LIMIT 1",
            params, "retention.get");
        if (!rows) return unexpected(rows.error());
        MemoryRetentionPolicyView view;
        view.scope = scope;
        if (PQntuples(rows->get()) == 1) {
            PGresult* row = rows->get();
            view.revision = u64_at(row, 0, 0);
            view.retention_ms = i64_at(row, 0, 1);
            view.updated_by = *id_at<PrincipalId>(row, 0, 2);
            view.command = *id_at<CommandId>(row, 0, 3);
            view.updated_at_ms = i64_at(row, 0, 4);
        }
        return view;
    }

    Result<MemoryForgetResult> forget(const MemoryForgetRequest& request) {
        auto valid = validate_memory_forget_request(request);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        auto begun = begin_transaction(lease->conn);
        if (!begun) return unexpected(begun.error());
        const auto now = request.identity.issued_at.value;
        auto watermark = lock_scope(lease->conn, request.scope, now);
        if (!watermark) {
            (void)cleanup_failed(lease->conn);
            return unexpected(watermark.error());
        }
        Params command_params = scope_params(request.scope);
        command_params.add_id(request.identity.key.command);
        auto replayed_rows = execute(lease->conn,
            "SELECT memory_id, reason, actor_id, command_id, digest_version, digest_hash, "
            "forgotten_at_ms FROM oly_cell.memory_forgets WHERE " + scope_clause() +
                " AND command_id = $6",
            command_params, "forget.replay");
        if (!replayed_rows) {
            (void)cleanup_failed(lease->conn);
            return unexpected(replayed_rows.error());
        }
        if (PQntuples(replayed_rows->get()) > 1) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.storage_corrupt", "duplicate forget command"));
        }
        if (PQntuples(replayed_rows->get()) == 1) {
            PGresult* row = replayed_rows->get();
            const auto stored_hash = bytea_at(row, 0, 5);
            const bool digest_match =
                i64_at(row, 0, 4) == static_cast<std::int64_t>(request.digest.version) &&
                stored_hash.size() == 32 &&
                std::equal(stored_hash.begin(), stored_hash.end(),
                           request.digest.hash.bytes.begin());
            if (!digest_match) {
                (void)cleanup_failed(lease->conn);
                return unexpected(err("memory.identity_conflict",
                                      "command key reused with different forget request"));
            }
            MemoryForgetResult replayed;
            replayed.forget.scope = request.scope;
            replayed.forget.memory = *id_at<MemoryId>(row, 0, 0);
            replayed.forget.reason = text_at(row, 0, 1);
            replayed.forget.actor = *id_at<PrincipalId>(row, 0, 2);
            replayed.forget.command = *id_at<CommandId>(row, 0, 3);
            replayed.forget.forgotten_at_ms = i64_at(row, 0, 6);
            replayed.replayed = true;
            auto committed = commit_transaction(lease->conn);
            if (!committed) return unexpected(committed.error());
            return replayed;
        }
        Params head_params = scope_params(request.scope);
        head_params.add_id(request.memory);
        auto head_rows = execute(lease->conn,
            "SELECT latest_revision FROM oly_cell.memory_heads WHERE " + scope_clause() +
                " AND memory_id = $6 FOR UPDATE",
            head_params, "forget.head");
        if (!head_rows) {
            (void)cleanup_failed(lease->conn);
            return unexpected(head_rows.error());
        }
        if (PQntuples(head_rows->get()) != 1) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.not_found", "memory not found"));
        }
        Params existing_params = scope_params(request.scope);
        existing_params.add_id(request.memory);
        auto existing = execute(lease->conn,
            "SELECT 1 FROM oly_cell.memory_forgets WHERE " + scope_clause() +
                " AND memory_id = $6",
            existing_params, "forget.existing");
        if (!existing) {
            (void)cleanup_failed(lease->conn);
            return unexpected(existing.error());
        }
        if (PQntuples(existing->get()) != 0) {
            (void)cleanup_failed(lease->conn);
            return unexpected(err("memory.forget_conflict",
                                  "memory is already permanently forgotten"));
        }
        Params insert = scope_params(request.scope);
        insert.add_id(request.memory);
        insert.add(request.reason);
        insert.add_id(request.identity.key.principal);
        insert.add_id(request.identity.key.command);
        insert.add_i64(static_cast<std::int64_t>(request.digest.version));
        insert.add_content(request.digest.hash);
        insert.add_i64(now);
        auto inserted = execute(lease->conn,
            "INSERT INTO oly_cell.memory_forgets (tenant_id, world_id, owner_id, persona_id, "
            "session_id, memory_id, reason, actor_id, command_id, digest_version, "
            "digest_hash, forgotten_at_ms) VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12)",
            insert, "forget.insert");
        if (!inserted) {
            (void)cleanup_failed(lease->conn);
            return unexpected(inserted.error());
        }
        // Derived projection rows carry content copies; forgetting removes them so no
        // searchable derived data survives while authority evidence stays intact.
        for (const auto* table : {"memory_search_terms", "memory_entities",
                                  "memory_predicates", "memory_search_docs"}) {
            Params params = scope_params(request.scope);
            params.add_id(request.memory);
            auto removed = execute(lease->conn,
                "DELETE FROM oly_cell." + std::string(table) + " WHERE " + scope_clause() +
                    " AND memory_id = $6",
                params, "forget.projection");
            if (!removed) {
                (void)cleanup_failed(lease->conn);
                return unexpected(removed.error());
            }
        }
        const std::uint64_t next_watermark = *watermark + 1;
        Params bump = scope_params(request.scope);
        bump.add_u64(next_watermark);
        bump.add_i64(now);
        auto bumped = execute(lease->conn,
            "UPDATE oly_cell.memory_scopes SET next_watermark = $6, updated_at_ms = $7 "
            "WHERE " + scope_clause(),
            bump, "forget.watermark");
        if (!bumped) {
            (void)cleanup_failed(lease->conn);
            return unexpected(bumped.error());
        }
        auto meta = update_meta(lease->conn, request.scope, next_watermark, now);
        if (!meta) {
            (void)cleanup_failed(lease->conn);
            return unexpected(meta.error());
        }
        auto committed = commit_transaction(lease->conn);
        if (!committed) return unexpected(committed.error());
        MemoryForgetResult result;
        result.forget.scope = request.scope;
        result.forget.memory = request.memory;
        result.forget.reason = request.reason;
        result.forget.actor = request.identity.key.principal;
        result.forget.command = request.identity.key.command;
        result.forget.forgotten_at_ms = now;
        return result;
    }

    Result<MemoryForgetView> get_forget(const MemoryScope& scope, MemoryId memory) {
        auto valid = validate_memory_scope(scope);
        if (!valid) return unexpected(valid.error());
        if (memory.is_nil()) {
            return unexpected(err("memory.invalid_memory", "memory id must be non-nil"));
        }
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Params params = scope_params(scope);
        params.add_id(memory);
        auto rows = execute(lease->conn,
            "SELECT memory_id, reason, actor_id, command_id, forgotten_at_ms FROM "
            "oly_cell.memory_forgets WHERE " + scope_clause() + " AND memory_id = $6",
            params, "forget.get");
        if (!rows) return unexpected(rows.error());
        if (PQntuples(rows->get()) != 1) {
            return unexpected(err("memory.forget_not_found",
                                  "memory has not been forgotten in this scope"));
        }
        PGresult* row = rows->get();
        MemoryForgetView view;
        view.scope = scope;
        view.memory = *id_at<MemoryId>(row, 0, 0);
        view.reason = text_at(row, 0, 1);
        view.actor = *id_at<PrincipalId>(row, 0, 2);
        view.command = *id_at<CommandId>(row, 0, 3);
        view.forgotten_at_ms = i64_at(row, 0, 4);
        return view;
    }

    Result<MemoryRecordView> get(const MemoryGetRequest& request) {
        auto scope = validate_memory_scope(request.scope);
        if (!scope) return unexpected(scope.error());
        if (request.memory.is_nil()) {
            return unexpected(err("memory.invalid_memory", "memory id must be non-nil"));
        }
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Params params = scope_params(request.scope);
        params.add_id(request.memory);
        auto rows = execute(lease->conn,
            "SELECT h.latest_revision, h.latest_overlay_revision, h.overlay_base_revision, "
            "h.overlay_op, h.overlay_deleted, h.overlay_content, h.overlay_merge_target, "
            "h.overlay_importance, h.effective_state, r.kind, r.content, r.structure_schema, "
            "r.lexicon_version, r.subject, r.predicate, r.object_value, r.object_type, "
            "r.valid_from_ms, r.valid_to_ms, r.observed_at_ms, r.confidence, r.importance, "
            "r.decay_half_life_ms, r.source_seq, r.inducer_version "
            "FROM oly_cell.memory_heads h JOIN oly_cell.memory_revisions r "
            "ON r.tenant_id = h.tenant_id AND r.world_id = h.world_id "
            "AND r.owner_id = h.owner_id AND r.persona_id = h.persona_id "
            "AND r.session_id = h.session_id AND r.memory_id = h.memory_id "
            "AND r.revision = h.latest_revision WHERE h.tenant_id = $1 "
            "AND h.world_id = $2 AND h.owner_id = $3 AND h.persona_id = $4 "
            "AND h.session_id = $5 AND h.memory_id = $6",
            params);
        if (!rows || PQntuples(rows->get()) != 1) {
            return unexpected(err("memory.not_found", "memory not found"));
        }
        PGresult* row = rows->get();
        MemoryRecordView view;
        view.scope = request.scope;
        view.memory = request.memory;
        view.candidate_revision = u64_at(row, 0, 0);
        view.overlay.revision = u64_at(row, 0, 1);
        view.overlay.base_candidate_revision = u64_at(row, 0, 2);
        if (const auto op = optional_text_at(row, 0, 3)) {
            if (const auto parsed = memory_overlay_op_from_name(*op)) view.overlay.last_op = *parsed;
        }
        view.overlay.deleted = bool_at(row, 0, 4);
        view.overlay.edited_content = optional_text_at(row, 0, 5);
        view.overlay.merge_target = id_at<MemoryId>(row, 0, 6);
        if (!null_at(row, 0, 7)) view.overlay.importance = double_at(row, 0, 7);
        const auto state = text_at(row, 0, 8);
        if (state == "deleted") view.effective_state = MemoryEffectiveState::deleted;
        else if (state == "merged") view.effective_state = MemoryEffectiveState::merged;
        const std::int64_t kind = i64_at(row, 0, 9);
        view.revision.kind = kind == 2 ? MemoryKind::summary
                                       : (kind == 3 ? MemoryKind::episode : MemoryKind::fact);
        view.revision.content = text_at(row, 0, 10);
        view.revision.structure = structure_from(row, 0, 11);
        view.revision.valid_from_ms = i64_at(row, 0, 17);
        if (!null_at(row, 0, 18)) view.revision.valid_to_ms = i64_at(row, 0, 18);
        view.revision.observed_at_ms = i64_at(row, 0, 19);
        view.revision.confidence = double_at(row, 0, 20);
        view.revision.importance = double_at(row, 0, 21);
        view.revision.decay_half_life_ms = i64_at(row, 0, 22);
        view.revision.source_seq = u64_at(row, 0, 23);
        view.revision.inducer_version = text_at(row, 0, 24);
        view.effective_content = view.overlay.edited_content ? *view.overlay.edited_content
                                                            : view.revision.content;
        view.effective_importance = view.overlay.importance ? *view.overlay.importance
                                                            : view.revision.importance;
        view.reviewed = view.overlay.revision > 0;
        auto retention = retention_state_at(lease->conn, request.scope, request.memory,
                                            view.candidate_revision);
        if (!retention) return unexpected(retention.error());
        view.retention_state = *retention;
        return view;
    }

    struct Evaluation {
        MemoryRecallResult recall;
        std::vector<std::string> terms;
        std::vector<lineage::Segment> segments;
    };

    struct ScopeFreshness {
        std::uint64_t watermark{};
        std::uint32_t index_version{memory_index_version};
    };

    Result<ScopeFreshness> check_freshness(PGconn* conn, const MemoryScope& scope) {
        ScopeFreshness freshness;
        Params params = scope_params(scope);
        auto rows = execute(conn,
            "SELECT next_watermark FROM oly_cell.memory_scopes WHERE " + scope_clause(),
            params);
        if (!rows) return unexpected(rows.error());
        if (PQntuples(rows->get()) == 0) {
            return freshness;
        }
        freshness.watermark = u64_at(rows->get(), 0, 0);
        Params meta_params = scope_params(scope);
        auto meta = execute(conn,
            "SELECT index_version, watermark FROM oly_cell.memory_index_meta WHERE " +
                scope_clause(),
            meta_params);
        if (!meta) return unexpected(meta.error());
        if (PQntuples(meta->get()) != 1) {
            return unexpected(err("memory.index_stale", "projection metadata is missing"));
        }
        freshness.index_version = static_cast<std::uint32_t>(i64_at(meta->get(), 0, 0));
        if (u64_at(meta->get(), 0, 1) != freshness.watermark) {
            return unexpected(err("memory.index_stale", "projection watermark is stale"));
        }
        return freshness;
    }

    std::string candidate_sql(Params& params, const MemoryScope& scope,
                              const lineage::Segment& segment,
                              const MemoryRecallRequest& request,
                              const std::vector<std::string>& terms,
                              std::uint32_t row_limit, std::int64_t retention_ms,
                              std::int64_t retention_now_ms) {
        params = Params{};
        append_scope_params(params, scope);
        params.add_u64(segment.from_seq);
        params.add_u64(segment.to_seq);
        std::string sql =
            "SELECT d.session_id, d.memory_id, d.candidate_revision, d.overlay_revision, "
            "d.overlay_base_revision, d.state, d.content, d.structure_schema, "
            "d.lexicon_version, d.subject, d.predicate, d.object_value, d.object_type, "
            "d.valid_from_ms, d.valid_to_ms, d.observed_at_ms, d.candidate_confidence, "
            "d.candidate_importance, d.overlay_importance, d.decay_half_life_ms, "
            "d.source_seq, d.kind, d.inducer_version, h.overlay_op, h.overlay_deleted, "
            "h.overlay_content, h.overlay_merge_target, h.overlay_importance "
            "FROM oly_cell.memory_search_docs d JOIN oly_cell.memory_heads h "
            "ON h.tenant_id = d.tenant_id AND h.world_id = d.world_id "
            "AND h.owner_id = d.owner_id AND h.persona_id = d.persona_id "
            "AND h.session_id = d.session_id AND h.memory_id = d.memory_id "
            "WHERE d.tenant_id = $1 AND d.world_id = $2 AND d.owner_id = $3 "
            "AND d.persona_id = $4 AND d.session_id = $5 AND d.source_seq >= $6 "
            "AND d.source_seq <= $7 AND d.state = 'active' AND h.effective_state = 'active' "
            "AND h.latest_revision = d.candidate_revision "
            "AND h.latest_overlay_revision = d.overlay_revision";
        const auto next = [&params]() { return params.size() + 1; };
        sql += " AND NOT EXISTS (SELECT 1 FROM oly_cell.memory_forgets f "
               "WHERE f.tenant_id = d.tenant_id AND f.world_id = d.world_id "
               "AND f.owner_id = d.owner_id AND f.persona_id = d.persona_id "
               "AND f.session_id = d.session_id AND f.memory_id = d.memory_id)";
        if (retention_ms > 0) {
            const int slot = next();
            sql += " AND (SELECT r.recorded_at_ms FROM oly_cell.memory_revisions r "
                   "WHERE r.tenant_id = h.tenant_id AND r.world_id = h.world_id "
                   "AND r.owner_id = h.owner_id AND r.persona_id = h.persona_id "
                   "AND r.session_id = h.session_id AND r.memory_id = h.memory_id "
                   "AND r.revision = h.latest_revision) > $" + std::to_string(slot);
            params.add_i64(retention_now_ms - retention_ms);
        }
        if (request.valid_at_ms) {
            const int slot = next();
            sql += " AND d.valid_from_ms <= $" + std::to_string(slot) +
                   " AND (d.valid_to_ms IS NULL OR d.valid_to_ms > $" +
                   std::to_string(slot) + ")";
            params.add_i64(*request.valid_at_ms);
        }
        if (request.as_of_ms) {
            const int slot = next();
            sql += " AND d.observed_at_ms <= $" + std::to_string(slot);
            params.add_i64(*request.as_of_ms);
        }
        if (request.subject) {
            const int slot = next();
            sql += " AND d.structure_schema = 1 AND d.subject = $" + std::to_string(slot);
            sql += " AND EXISTS (SELECT 1 FROM oly_cell.memory_entities e "
                   "WHERE e.tenant_id = d.tenant_id AND e.world_id = d.world_id "
                   "AND e.owner_id = d.owner_id AND e.persona_id = d.persona_id "
                   "AND e.session_id = d.session_id AND e.memory_id = d.memory_id "
                   "AND e.role = 1 AND e.value = $" + std::to_string(slot) + ")";
            params.add(*request.subject);
        }
        if (request.predicate) {
            const int slot = next();
            sql += " AND d.structure_schema = 1 AND d.predicate = $" + std::to_string(slot);
            sql += " AND EXISTS (SELECT 1 FROM oly_cell.memory_predicates p "
                   "WHERE p.tenant_id = d.tenant_id AND p.world_id = d.world_id "
                   "AND p.owner_id = d.owner_id AND p.persona_id = d.persona_id "
                   "AND p.session_id = d.session_id AND p.memory_id = d.memory_id "
                   "AND p.predicate = $" + std::to_string(slot) + ")";
            params.add(*request.predicate);
        }
        if (request.object) {
            const int slot = next();
            sql += " AND d.structure_schema = 1 AND d.object_value = $" + std::to_string(slot);
            sql += " AND EXISTS (SELECT 1 FROM oly_cell.memory_entities e "
                   "WHERE e.tenant_id = d.tenant_id AND e.world_id = d.world_id "
                   "AND e.owner_id = d.owner_id AND e.persona_id = d.persona_id "
                   "AND e.session_id = d.session_id AND e.memory_id = d.memory_id "
                   "AND e.role = 2 AND e.value = $" + std::to_string(slot) + ")";
            params.add(*request.object);
        }
        if (!terms.empty()) {
            std::string list;
            for (const auto& term : terms) {
                const int slot = next();
                if (!list.empty()) list.push_back(',');
                list += "$" + std::to_string(slot);
                params.add(term);
            }
            sql += " AND EXISTS (SELECT 1 FROM oly_cell.memory_search_terms t "
                   "WHERE t.tenant_id = d.tenant_id AND t.world_id = d.world_id "
                   "AND t.owner_id = d.owner_id AND t.persona_id = d.persona_id "
                   "AND t.session_id = d.session_id AND t.memory_id = d.memory_id "
                   "AND t.term IN (" + list + "))";
        }
        const int limit_slot = next();
        sql += " ORDER BY d.observed_at_ms DESC, d.memory_id ASC, d.session_id ASC LIMIT $" +
               std::to_string(limit_slot);
        params.add_u64(row_limit);
        return sql;
    }

    Result<MemoryRecordView> candidate_view(PGresult* rows, int row,
                                            const MemoryScope& request_scope) {
        MemoryRecordView view;
        const auto session = id_at<SessionId>(rows, row, 0);
        const auto memory = id_at<MemoryId>(rows, row, 1);
        if (!session || !memory) {
            return unexpected(err("memory.storage_corrupt", "candidate identity is invalid"));
        }
        view.scope = request_scope;
        view.scope.session = *session;
        view.memory = *memory;
        view.candidate_revision = u64_at(rows, row, 2);
        view.overlay.revision = u64_at(rows, row, 3);
        view.overlay.base_candidate_revision = u64_at(rows, row, 4);
        const auto state = text_at(rows, row, 5);
        if (state == "deleted") view.effective_state = MemoryEffectiveState::deleted;
        else if (state == "merged") view.effective_state = MemoryEffectiveState::merged;
        view.revision.content = text_at(rows, row, 6);
        view.revision.structure = structure_from(rows, row, 7);
        view.revision.valid_from_ms = i64_at(rows, row, 13);
        if (!null_at(rows, row, 14)) view.revision.valid_to_ms = i64_at(rows, row, 14);
        view.revision.observed_at_ms = i64_at(rows, row, 15);
        view.revision.confidence = double_at(rows, row, 16);
        view.revision.importance = double_at(rows, row, 17);
        if (!null_at(rows, row, 18)) view.overlay.importance = double_at(rows, row, 18);
        view.revision.decay_half_life_ms = i64_at(rows, row, 19);
        view.revision.source_seq = u64_at(rows, row, 20);
        const std::int64_t kind = i64_at(rows, row, 21);
        view.revision.kind = kind == 2 ? MemoryKind::summary
                                       : (kind == 3 ? MemoryKind::episode : MemoryKind::fact);
        view.revision.inducer_version = text_at(rows, row, 22);
        if (const auto op = optional_text_at(rows, row, 23)) {
            if (const auto parsed = memory_overlay_op_from_name(*op)) view.overlay.last_op = *parsed;
        }
        view.overlay.deleted = bool_at(rows, row, 24);
        view.overlay.edited_content = optional_text_at(rows, row, 25);
        view.overlay.merge_target = id_at<MemoryId>(rows, row, 26);
        if (!null_at(rows, row, 27)) view.overlay.importance = double_at(rows, row, 27);
        view.effective_content = text_at(rows, row, 6);
        view.effective_importance = view.overlay.importance ? *view.overlay.importance
                                                            : view.revision.importance;
        view.reviewed = view.overlay.revision > 0;
        return view;
    }

    Result<Evaluation> evaluate(const MemoryRecallRequest& request) {
        auto valid = validate_memory_recall_request(request);
        if (!valid) return unexpected(valid.error());
        auto terms = memory_query_terms(request.query);
        if (!terms) return unexpected(terms.error());
        auto segments = memory_visibility_segments(request);
        if (!segments) return unexpected(segments.error());
        Evaluation eval;
        eval.terms = *terms;
        eval.segments = *segments;
        eval.recall.stats.visible_scopes = static_cast<std::uint32_t>(segments->size());
        eval.recall.stats.query_terms = static_cast<std::uint32_t>(terms->size());
        if (segments->empty()) return eval;
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        auto begun = execute_simple(lease->conn,
                                    "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY");
        if (!begun) return unexpected(begun.error());
        auto wall = current_wall_ms(lease->conn);
        if (!wall) {
            (void)cleanup_failed(lease->conn);
            return unexpected(wall.error());
        }
        const std::int64_t retention_now = *wall;
        std::vector<MemoryRecordView> candidates;
        std::uint32_t index_version = memory_index_version;
        std::uint64_t max_watermark = 0;
        bool truncated = false;
        for (const auto& segment : *segments) {
            MemoryScope scope = request.scope;
            scope.session = segment.session;
            auto freshness = check_freshness(lease->conn, scope);
            if (!freshness) {
                (void)cleanup_failed(lease->conn);
                return unexpected(freshness.error());
            }
            max_watermark = std::max(max_watermark, freshness->watermark);
            index_version = std::max(index_version, freshness->index_version);
            auto retention_ms = latest_retention_ms(lease->conn, scope);
            if (!retention_ms) {
                (void)cleanup_failed(lease->conn);
                return unexpected(retention_ms.error());
            }
            Params params;
            const std::uint32_t row_limit = request.candidate_limit + 1;
            const std::string sql =
                candidate_sql(params, scope, segment, request, *terms, row_limit,
                              *retention_ms, retention_now);
            auto rows = execute(lease->conn, sql, params);
            if (!rows) {
                (void)cleanup_failed(lease->conn);
                return unexpected(rows.error());
            }
            const int count = PQntuples(rows->get());
            const int used = std::min<int>(count, static_cast<int>(request.candidate_limit));
            if (count > used) truncated = true;
            for (int row = 0; row < used; ++row) {
                auto view = candidate_view(rows->get(), row, request.scope);
                if (!view) {
                    (void)cleanup_failed(lease->conn);
                    return unexpected(view.error());
                }
                candidates.push_back(std::move(*view));
            }
        }
        auto ended = execute_simple(lease->conn, "COMMIT");
        if (!ended) return unexpected(ended.error());
        if (candidates.size() > request.candidate_limit) {
            std::sort(candidates.begin(), candidates.end(),
                      [](const MemoryRecordView& a, const MemoryRecordView& b) {
                          if (a.revision.observed_at_ms != b.revision.observed_at_ms) {
                              return a.revision.observed_at_ms > b.revision.observed_at_ms;
                          }
                          if (a.memory != b.memory) return a.memory < b.memory;
                          return a.scope.session < b.scope.session;
                      });
            candidates.resize(request.candidate_limit);
            truncated = true;
        }
        std::vector<MemoryHit> hits;
        for (const auto& candidate : candidates) {
            auto score = score_memory_record(candidate, request, eval.terms);
            if (!score) return unexpected(score.error());
            MemoryHit hit;
            hit.scope = candidate.scope;
            hit.memory = candidate.memory;
            hit.candidate_revision = candidate.candidate_revision;
            hit.overlay_revision = candidate.overlay.revision;
            hit.overlay_base_revision = candidate.overlay.base_candidate_revision;
            hit.content = candidate.effective_content;
            hit.effective_importance = candidate.effective_importance;
            hit.state = candidate.effective_state;
            hit.reviewed = candidate.reviewed;
            hit.score = *score;
            hits.push_back(std::move(hit));
        }
        std::sort(hits.begin(), hits.end(), [](const MemoryHit& a, const MemoryHit& b) {
            if (a.score.total_q16 != b.score.total_q16) {
                return a.score.total_q16 > b.score.total_q16;
            }
            if (a.memory != b.memory) return a.memory < b.memory;
            if (a.scope.session != b.scope.session) return a.scope.session < b.scope.session;
            return a.candidate_revision < b.candidate_revision;
        });
        if (hits.size() > request.limit) hits.resize(request.limit);
        eval.recall.hits = std::move(hits);
        eval.recall.stats.index_version = index_version;
        eval.recall.stats.watermark = max_watermark;
        eval.recall.stats.candidates_considered = candidates.size();
        eval.recall.stats.truncated = truncated;
        return eval;
    }

    Result<MemoryRecallResult> recall(const MemoryRecallRequest& request) {
        auto eval = evaluate(request);
        if (!eval) return unexpected(eval.error());
        return std::move(eval->recall);
    }

    Result<MemoryExplainResult> explain(const MemoryRecallRequest& request) {
        auto eval = evaluate(request);
        if (!eval) return unexpected(eval.error());
        MemoryExplainResult result;
        result.recall = std::move(eval->recall);
        result.query_terms = std::move(eval->terms);
        result.visibility = std::move(eval->segments);
        result.candidate_limit = request.candidate_limit;
        return result;
    }

    Result<MemoryRebuildResult> rebuild_scope(const MemoryScope& scope) {
        auto valid = validate_memory_scope(scope);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        auto begun = begin_transaction(lease->conn);
        if (!begun) return unexpected(begun.error());
        Params lock_params = scope_params(scope);
        auto scope_rows = execute(lease->conn,
            "SELECT next_watermark FROM oly_cell.memory_scopes WHERE " + scope_clause() +
                " FOR UPDATE",
            lock_params);
        if (!scope_rows) {
            (void)cleanup_failed(lease->conn);
            return unexpected(scope_rows.error());
        }
        std::uint64_t watermark = 0;
        if (PQntuples(scope_rows->get()) == 1) {
            watermark = u64_at(scope_rows->get(), 0, 0);
        }
        for (const auto* table : {"memory_search_terms", "memory_entities",
                                  "memory_predicates", "memory_search_docs"}) {
            Params params = scope_params(scope);
            auto removed = execute(lease->conn, "DELETE FROM oly_cell." + std::string(table) +
                                                     " WHERE " + scope_clause(),
                                   params);
            if (!removed) {
                (void)cleanup_failed(lease->conn);
                return unexpected(removed.error());
            }
        }
        Params heads_params = scope_params(scope);
        auto heads = execute(lease->conn,
            "SELECT h.memory_id, " + head_columns() + ", r.kind, r.content, "
            "r.structure_schema, r.lexicon_version, r.subject, r.predicate, r.object_value, "
            "r.object_type, r.valid_from_ms, r.valid_to_ms, r.observed_at_ms, r.confidence, "
            "r.importance, r.decay_half_life_ms, r.source_seq, r.inducer_version, "
            "r.recorded_at_ms "
            "FROM oly_cell.memory_heads h JOIN oly_cell.memory_revisions r "
            "ON r.tenant_id = h.tenant_id AND r.world_id = h.world_id "
            "AND r.owner_id = h.owner_id AND r.persona_id = h.persona_id "
            "AND r.session_id = h.session_id AND r.memory_id = h.memory_id "
            "AND r.revision = h.latest_revision WHERE h.tenant_id = $1 "
            "AND h.world_id = $2 AND h.owner_id = $3 AND h.persona_id = $4 "
            "AND h.session_id = $5 ORDER BY h.memory_id",
            heads_params);
        if (!heads) {
            (void)cleanup_failed(lease->conn);
            return unexpected(heads.error());
        }
        Params wall_params;
        auto wall = execute(lease->conn, "SELECT oly_cell.wall_ms()", wall_params);
        if (!wall) {
            (void)cleanup_failed(lease->conn);
            return unexpected(wall.error());
        }
        const auto now = i64_at(wall->get(), 0, 0);
        auto retention_ms = latest_retention_ms(lease->conn, scope);
        if (!retention_ms) {
            (void)cleanup_failed(lease->conn);
            return unexpected(retention_ms.error());
        }
        Params forget_params = scope_params(scope);
        auto forget_rows = execute(lease->conn,
            "SELECT memory_id FROM oly_cell.memory_forgets WHERE " + scope_clause(),
            forget_params, "rebuild.forgets");
        if (!forget_rows) {
            (void)cleanup_failed(lease->conn);
            return unexpected(forget_rows.error());
        }
        std::set<MemoryId> forgotten;
        for (int row = 0; row < PQntuples(forget_rows->get()); ++row) {
            if (const auto id = id_at<MemoryId>(forget_rows->get(), row, 0)) {
                forgotten.insert(*id);
            }
        }
        std::uint64_t rebuilt = 0;
        std::uint64_t active = 0;
        for (int row = 0; row < PQntuples(heads->get()); ++row) {
            PGresult* head_row = heads->get();
            const auto memory = id_at<MemoryId>(head_row, row, 0);
            if (!memory) {
                (void)cleanup_failed(lease->conn);
                return unexpected(err("memory.storage_corrupt", "head identity invalid"));
            }
            ++rebuilt;
            if (compute_memory_retention_state(forgotten.contains(*memory), *retention_ms,
                                               i64_at(head_row, row, 26), now) !=
                MemoryRetentionState::retained) {
                continue;
            }
            StoredHead head;
            head.latest_revision = u64_at(head_row, row, 1);
            head.overlay.revision = u64_at(head_row, row, 2);
            head.overlay.base_candidate_revision = u64_at(head_row, row, 3);
            if (const auto op = optional_text_at(head_row, row, 4)) {
                if (const auto parsed = memory_overlay_op_from_name(*op)) {
                    head.overlay.last_op = *parsed;
                }
            }
            head.overlay.deleted = bool_at(head_row, row, 5);
            head.overlay.edited_content = optional_text_at(head_row, row, 6);
            head.overlay.merge_target = id_at<MemoryId>(head_row, row, 7);
            head.overlay.importance.reset();
            if (!null_at(head_row, row, 8)) head.overlay.importance = double_at(head_row, row, 8);
            const auto state = text_at(head_row, row, 9);
            if (state == "deleted") head.effective = MemoryEffectiveState::deleted;
            else if (state == "merged") head.effective = MemoryEffectiveState::merged;
            else head.effective = MemoryEffectiveState::active;
            RevisionData revision;
            const std::int64_t kind = i64_at(head_row, row, 10);
            revision.kind = kind == 2 ? MemoryKind::summary
                                      : (kind == 3 ? MemoryKind::episode : MemoryKind::fact);
            revision.content = text_at(head_row, row, 11);
            revision.structure = structure_from(head_row, row, 12);
            revision.valid_from_ms = i64_at(head_row, row, 18);
            if (!null_at(head_row, row, 19)) revision.valid_to_ms = i64_at(head_row, row, 19);
            revision.observed_at_ms = i64_at(head_row, row, 20);
            revision.confidence = double_at(head_row, row, 21);
            revision.importance = double_at(head_row, row, 22);
            revision.decay_half_life_ms = i64_at(head_row, row, 23);
            revision.source_seq = u64_at(head_row, row, 24);
            revision.inducer_version = text_at(head_row, row, 25);
            auto inserted = insert_projection(lease->conn, scope, *memory, revision,
                                              head.overlay, head.effective,
                                              head.latest_revision, watermark, now);
            if (!inserted) {
                (void)cleanup_failed(lease->conn);
                return unexpected(inserted.error());
            }
            if (head.effective == MemoryEffectiveState::active) ++active;
        }
        auto meta = update_meta(lease->conn, scope, watermark, now);
        if (!meta) {
            (void)cleanup_failed(lease->conn);
            return unexpected(meta.error());
        }
        auto committed = commit_transaction(lease->conn);
        if (!committed) return unexpected(committed.error());
        MemoryRebuildResult result;
        result.scope = scope;
        result.rebuilt_records = rebuilt;
        result.active_docs = active;
        result.watermark = watermark;
        return result;
    }

    Result<MemoryIndexStats> index_stats(const MemoryScope& scope) {
        auto valid = validate_memory_scope(scope);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Params params = scope_params(scope);
        auto rows = execute(lease->conn,
            "SELECT index_version, watermark, active_docs FROM oly_cell.memory_index_meta "
            "WHERE " + scope_clause(),
            params);
        if (!rows) return unexpected(rows.error());
        MemoryIndexStats stats;
        if (PQntuples(rows->get()) == 1) {
            stats.index_version = static_cast<std::uint32_t>(i64_at(rows->get(), 0, 0));
            stats.watermark = u64_at(rows->get(), 0, 1);
            stats.active_docs = u64_at(rows->get(), 0, 2);
        }
        return stats;
    }
};

PostgresMemoryStore::PostgresMemoryStore(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
PostgresMemoryStore::~PostgresMemoryStore() { if (impl_) impl_->close_all(); }

Result<std::unique_ptr<PostgresMemoryStore>> PostgresMemoryStore::open(
    PostgresMemoryStoreOptions options) {
    if (!valid_options(options)) {
        return unexpected(err("memory.invalid_options", "invalid PostgreSQL memory options"));
    }
    auto impl = std::make_unique<Impl>(std::move(options));
    impl->connections.resize(static_cast<std::size_t>(impl->options.pool_size), nullptr);
    impl->busy.assign(impl->connections.size(), false);
    PGconn* first = impl->open_connection();
    if (!first) {
        return unexpected(err("memory.storage_unavailable",
                              "cannot open PostgreSQL connection"));
    }
    impl->connections[0] = first;
    Params version_params;
    auto migration = execute(first,
        "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 33",
        version_params);
    if (!migration || PQntuples(migration->get()) != 1 ||
        text_at(migration->get(), 0, 0) != "0033_memory_forget") {
        impl->close_all();
        return unexpected(err("memory.schema_upgrade_required",
                              "migration 0033_memory_forget is required"));
    }
    return std::unique_ptr<PostgresMemoryStore>(
        new PostgresMemoryStore(std::move(impl)));
}

Result<memory::MemoryRevisionResult> PostgresMemoryStore::put_revision(
    const memory::MemoryPutRevisionRequest& request) {
    return impl_->put_revision(request);
}

Result<memory::MemoryReviewResult> PostgresMemoryStore::review(
    const memory::MemoryReviewRequest& request) {
    return impl_->review(request);
}

Result<memory::MemoryLegacyBindingResult> PostgresMemoryStore::bind_legacy(
    const memory::MemoryLegacyBindRequest& request) {
    return impl_->bind_legacy(request);
}

Result<memory::MemoryRetentionResult> PostgresMemoryStore::set_retention(
    const memory::MemorySetRetentionRequest& request) {
    return impl_->set_retention(request);
}

Result<memory::MemoryRetentionPolicyView> PostgresMemoryStore::get_retention(
    const memory::MemoryScope& scope) {
    return impl_->get_retention(scope);
}

Result<memory::MemoryForgetResult> PostgresMemoryStore::forget(
    const memory::MemoryForgetRequest& request) {
    return impl_->forget(request);
}

Result<memory::MemoryForgetView> PostgresMemoryStore::get_forget(
    const memory::MemoryScope& scope, oly::MemoryId memory) {
    return impl_->get_forget(scope, memory);
}

Result<memory::MemoryLegacyBindingResult> PostgresMemoryStore::resolve_legacy(
    const memory::MemoryLegacyResolveRequest& request) {
    return impl_->resolve_legacy(request);
}

Result<memory::MemoryRecordView> PostgresMemoryStore::get(
    const memory::MemoryGetRequest& request) {
    return impl_->get(request);
}

Result<memory::MemoryRecallResult> PostgresMemoryStore::recall(
    const memory::MemoryRecallRequest& request) {
    return impl_->recall(request);
}

Result<memory::MemoryExplainResult> PostgresMemoryStore::explain(
    const memory::MemoryRecallRequest& request) {
    return impl_->explain(request);
}

Result<memory::MemoryRebuildResult> PostgresMemoryStore::rebuild_scope(
    const memory::MemoryScope& scope) {
    return impl_->rebuild_scope(scope);
}

Result<memory::MemoryIndexStats> PostgresMemoryStore::index_stats(
    const memory::MemoryScope& scope) {
    return impl_->index_stats(scope);
}

} // namespace oly::memory_pg
