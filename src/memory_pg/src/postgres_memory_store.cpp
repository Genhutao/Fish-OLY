// OLY · memory_pg: short PostgreSQL transactions for explicitly scoped memory.
// Authority revisions/overlays/bindings/receipts are immutable; heads and the
// scope watermark serialize each mutation. Search tables are derived and rebuilt
// from authority only. A COMMIT with no definite reply remains unknown.
#include "oly/memory_pg/postgres_memory_store.hpp"

#include "oly/pg/libpq.hpp"
#include "oly/pg/pool.hpp"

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
#include <tuple>
#include <utility>
#include <vector>

namespace oly::memory_pg {
using namespace oly::memory;
using oly::MemoryId;
namespace {


// ── Shared libpq plumbing bindings ─────────────────────────────────────────

// Memory keeps its original mapping: no policy-code extraction, 55P03 stays a
// generic storage error and 22003 is not classified as invalid input.
constexpr pg::ErrorProfile kErrorProfile{"memory", false, false, false};
// Policy-code extraction enabled so trigger RAISE 'memory.share_*' surfaces its exact
// stable machine code without leaking row data or SQL text.
constexpr pg::ErrorProfile kShareErrorProfile{"memory", true, false, false};

using pg::PgResult;
using pg::Params;
using pg::text_at;
using pg::null_at;
using pg::i64_at;
using pg::u64_at;
using pg::bool_at;
using pg::double_at;
using pg::optional_i64_at;
using pg::optional_text_at;
using pg::bytea_at;
using pg::id_at;

Result<PgResult> execute(PGconn* conn, const std::string& sql, const Params& params,
                         std::string_view operation = "query") {
    return pg::execute_params(kErrorProfile, conn, sql, params, operation);
}

Result<PgResult> execute_simple(PGconn* conn, const char* sql) {
    return pg::execute_simple(kErrorProfile, conn, sql);
}

Result<void> rollback(PGconn* conn) {
    return pg::rollback_transaction(kErrorProfile, conn);
}

Result<void> commit_transaction(PGconn* conn) {
    return pg::commit_transaction(kErrorProfile, conn);
}

constexpr const char* kShareColumns =
    "grant_id, grantor_id, grantee_id, persona_id, session_id, permissions, "
    "issued_at_ms, expires_at_ms, revoked_at_ms, issue_command_id, digest_version, "
    "digest_hash, revoke_command_id, revoke_digest_version, revoke_digest_hash";

Result<PgResult> execute_share(PGconn* conn, const std::string& sql, const Params& params,
                               std::string_view operation = "share.query") {
    return pg::execute_params(kShareErrorProfile, conn, sql, params, operation);
}

Result<MemoryShareGrant> share_from_row(PGresult* res, int row, const cell::TenantId& tenant,
                                        const world::WorldId& world) {
    MemoryShareGrant g;
    g.tenant = tenant;
    g.world = world;
    const auto grant = id_at<MemoryShareId>(res, row, 0);
    const auto grantor = id_at<PrincipalId>(res, row, 1);
    const auto grantee = id_at<PrincipalId>(res, row, 2);
    const auto persona = id_at<PrincipalId>(res, row, 3);
    if (!grant || !grantor || !grantee || !persona || grant->is_nil() || grantor->is_nil() ||
        grantee->is_nil() || persona->is_nil() || grantor->is_nil() || *grantor == *grantee) {
        return unexpected(err("memory.storage_corrupt", "share row identifiers are invalid"));
    }
    g.grant = *grant;
    g.grantor = *grantor;
    g.grantee = *grantee;
    g.persona = *persona;
    if (!null_at(res, row, 4)) {
        const auto sid = id_at<SessionId>(res, row, 4);
        if (!sid || sid->is_nil()) {
            return unexpected(err("memory.storage_corrupt", "share session id is invalid"));
        }
        g.session = *sid;
    }
    const auto perm = u64_at(res, row, 5);
    if (!valid_memory_share_permissions(perm)) {
        return unexpected(err("memory.storage_corrupt", "share permissions invalid"));
    }
    g.permissions = perm;
    g.issued_at_ms = i64_at(res, row, 6);
    if (!null_at(res, row, 7)) g.expires_at_ms = i64_at(res, row, 7);
    if (!null_at(res, row, 8)) g.revoked_at_ms = i64_at(res, row, 8);
    const auto icmd = id_at<CommandId>(res, row, 9);
    if (!icmd || icmd->is_nil()) {
        return unexpected(err("memory.storage_corrupt", "share issue command invalid"));
    }
    g.issue_command = *icmd;
    if (!null_at(res, row, 12)) {
        const auto rcmd = id_at<CommandId>(res, row, 12);
        if (!rcmd || rcmd->is_nil() || !g.revoked_at_ms.has_value() ||
            null_at(res, row, 13) || null_at(res, row, 14)) {
            return unexpected(err("memory.storage_corrupt", "share revoke fields incomplete"));
        }
        g.revoke_command = *rcmd;
    } else if (g.revoked_at_ms.has_value() || !null_at(res, row, 13) ||
               !null_at(res, row, 14)) {
        return unexpected(err("memory.storage_corrupt", "share revoke columns inconsistent"));
    }
    if (g.expires_at_ms && *g.expires_at_ms <= g.issued_at_ms) {
        return unexpected(err("memory.storage_corrupt", "share expiry not after issue time"));
    }
    return g;
}

struct ReadTxGuard {
    PGconn* conn{nullptr};
    bool active{false};
    ~ReadTxGuard() {
        if (active && conn) {
            PgResult ignored{PQexec(conn, "ROLLBACK")};
            (void)ignored;
        }
    }
    Result<void> commit() {
        if (!active) return {};
        auto ended = execute_simple(conn, "COMMIT");
        active = false;
        if (!ended) return unexpected(ended.error());
        return {};
    }
};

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
    explicit Impl(PostgresMemoryStoreOptions options_in)
        : options(std::move(options_in)),
          pool(pg::PoolOptions{options.connection_string, options.statement_timeout_ms,
                               options.lock_timeout_ms, options.pool_size,
                               options.pool_acquire_timeout_ms},
               pg::PoolVocabulary{"memory.storage_unavailable",
                                  "cannot open PostgreSQL connection",
                                  "memory.pool_exhausted",
                                  "memory connection pool is exhausted",
                                  "", ""},
               pg::PoolMode::lazy) {}

    PostgresMemoryStoreOptions options;
    pg::ConnectionPool pool;

    PGconn* open_connection() { return pool.open_connection(); }
    Result<pg::ConnectionPool::Lease> acquire() { return pool.acquire(); }
    void close_all() { pool.close_all(); }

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

    Result<MemoryShareGrant> load_active_share(PGconn* conn, const cell::TenantId& tenant,
                                               const world::WorldId& world,
                                               const PrincipalId& owner,
                                               const PrincipalId& requester,
                                               const MemoryShareId& share_id,
                                               std::uint64_t required_permission,
                                               std::int64_t now_ms) {
        Params params;
        params.add_id(tenant);
        params.add_id(world);
        params.add_id(share_id);
        auto rows = execute_share(conn,
            std::string{"SELECT "} + kShareColumns + " FROM oly_cell.memory_shares "
            "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3",
            params, "share.authorize");
        if (!rows) return unexpected(rows.error());
        if (PQntuples(rows->get()) != 1) {
            return unexpected(err("memory.permission_denied",
                                  "share grant does not exist or is not valid"));
        }
        auto g = share_from_row(rows->get(), 0, tenant, world);
        if (!g) return unexpected(g.error());
        const auto& v = *g;
        if (v.grantor != owner || v.grantee != requester || v.revoked_at_ms.has_value() ||
            (v.expires_at_ms && now_ms >= *v.expires_at_ms) ||
            (v.permissions & required_permission) != required_permission) {
            return unexpected(err("memory.permission_denied",
                                  "share grant does not authorize this read"));
        }
        return v;
    }

    Result<MemoryShareResult> issue_share(const MemoryShareIssueRequest& request) {
        auto valid = validate_memory_share_issue_request(request);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        if (auto b = begin_transaction(lease->conn); !b) return unexpected(b.error());
        const auto fail_tx = [&lease](const oly::Error& e) {
            (void)cleanup_failed(lease->conn);
            return unexpected(e);
        };
        auto wall = current_wall_ms(lease->conn);
        if (!wall) return fail_tx(wall.error());
        const std::int64_t now = *wall;
        if (request.expires_at_ms && *request.expires_at_ms <= now) {
            return fail_tx(err("memory.invalid_share", "share expiry must be in the future"));
        }

        auto replay_cmd = [&]() -> Result<std::optional<MemoryShareResult>> {
            Params q;
            q.add_id(request.tenant);
            q.add_id(request.world);
            q.add_id(request.identity.key.command);
            auto rows = execute_share(lease->conn,
                std::string{"SELECT "} + kShareColumns + " FROM oly_cell.memory_shares "
                "WHERE tenant_id = $1 AND world_id = $2 AND issue_command_id = $3",
                q, "share.issue_replay");
            if (!rows) return unexpected(rows.error());
            if (PQntuples(rows->get()) == 0) return std::optional<MemoryShareResult>{};
            if (PQntuples(rows->get()) != 1) {
                return unexpected(err("memory.storage_corrupt", "duplicate share issue command"));
            }
            PGresult* r = rows->get();
            const auto stored_hash = bytea_at(r, 0, 11);
            if (i64_at(r, 0, 10) != static_cast<std::int64_t>(request.digest.version) ||
                stored_hash.size() != 32 ||
                !std::equal(stored_hash.begin(), stored_hash.end(),
                            request.digest.hash.bytes.begin())) {
                return unexpected(err("memory.identity_conflict",
                                      "share issue command reused with different digest"));
            }
            auto g = share_from_row(r, 0, request.tenant, request.world);
            if (!g) return unexpected(g.error());
            if (!(g->grant == request.grant_id)) {
                return unexpected(err("memory.identity_conflict",
                                      "share command maps to different grant id"));
            }
            return std::optional<MemoryShareResult>{MemoryShareResult{*g, true}};
        };
        auto rep = replay_cmd();
        if (!rep) return fail_tx(rep.error());
        if (*rep) {
            auto c = commit_transaction(lease->conn);
            if (!c) return unexpected(c.error());
            return **rep;
        }

        Params ins;
        ins.add_id(request.tenant);
        ins.add_id(request.world);
        ins.add_id(request.grant_id);
        ins.add_id(request.grantor);
        ins.add_id(request.grantee);
        ins.add_id(request.persona);
        if (request.session) ins.add_id(*request.session);
        else ins.add_null();
        ins.add_u64(request.permissions);
        ins.add_i64(now);
        if (request.expires_at_ms) ins.add_i64(*request.expires_at_ms);
        else ins.add_null();
        ins.add_id(request.identity.key.command);
        ins.add_i64(static_cast<std::int64_t>(request.digest.version));
        ins.add_content(request.digest.hash);
        auto inserted = execute_share(lease->conn,
            "INSERT INTO oly_cell.memory_shares (tenant_id, world_id, grant_id, grantor_id, "
            "grantee_id, persona_id, session_id, permissions, issued_at_ms, expires_at_ms, "
            "issue_command_id, digest_version, digest_hash) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13)",
            ins, "share.insert");
        if (!inserted) return fail_tx(inserted.error());
        auto committed = commit_transaction(lease->conn);
        if (!committed) return unexpected(committed.error());
        MemoryShareGrant g;
        g.tenant = request.tenant;
        g.world = request.world;
        g.grant = request.grant_id;
        g.grantor = request.grantor;
        g.grantee = request.grantee;
        g.persona = request.persona;
        g.session = request.session;
        g.permissions = request.permissions;
        g.issued_at_ms = now;
        g.expires_at_ms = request.expires_at_ms;
        g.issue_command = request.identity.key.command;
        return MemoryShareResult{g, false};
    }

    Result<MemoryShareResult> revoke_share(const MemoryShareRevokeRequest& request) {
        auto valid = validate_memory_share_revoke_request(request);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        if (auto b = begin_transaction(lease->conn); !b) return unexpected(b.error());
        const auto fail_tx = [&lease](const oly::Error& e) {
            (void)cleanup_failed(lease->conn);
            return unexpected(e);
        };
        // Receipt-first replay by revoke_command_id (survives state changes).
        {
            Params rq;
            rq.add_id(request.tenant);
            rq.add_id(request.world);
            rq.add_id(request.identity.key.command);
            auto replay = execute_share(lease->conn,
                std::string{"SELECT "} + kShareColumns + " FROM oly_cell.memory_shares "
                "WHERE tenant_id = $1 AND world_id = $2 AND revoke_command_id = $3",
                rq, "share.revoke_replay");
            if (!replay) return fail_tx(replay.error());
            if (PQntuples(replay->get()) == 1) {
                PGresult* r = replay->get();
                const auto stored_hash = bytea_at(r, 0, 14);
                auto row_grant = id_at<MemoryShareId>(r, 0, 0);
                if (!row_grant || *row_grant != request.grant ||
                    i64_at(r, 0, 13) != static_cast<std::int64_t>(request.digest.version) ||
                    stored_hash.size() != 32 ||
                    !std::equal(stored_hash.begin(), stored_hash.end(),
                                request.digest.hash.bytes.begin())) {
                    return fail_tx(err("memory.identity_conflict",
                                       "share revoke command reused with different digest"));
                }
                auto g = share_from_row(r, 0, request.tenant, request.world);
                if (!g) return fail_tx(g.error());
                auto c = commit_transaction(lease->conn);
                if (!c) return unexpected(c.error());
                return MemoryShareResult{*g, true};
            }
            if (PQntuples(replay->get()) > 1) {
                return fail_tx(err("memory.storage_corrupt", "duplicate revoke command"));
            }
        }

        Params q;
        q.add_id(request.tenant);
        q.add_id(request.world);
        q.add_id(request.grant);
        auto rows = execute_share(lease->conn,
            std::string{"SELECT "} + kShareColumns + " FROM oly_cell.memory_shares "
            "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3 FOR UPDATE",
            q, "share.revoke_lock");
        if (!rows) return fail_tx(rows.error());
        if (PQntuples(rows->get()) != 1) {
            return fail_tx(err("memory.share_not_found", "share grant not found"));
        }
        auto existing = share_from_row(rows->get(), 0, request.tenant, request.world);
        if (!existing) return fail_tx(existing.error());
        if (existing->grantor != request.grantor) {
            return fail_tx(err("memory.permission_denied",
                               "only grantor may revoke a memory share"));
        }
        if (existing->revoked_at_ms.has_value()) {
            return fail_tx(err("memory.share_already_revoked",
                               "share grant is already revoked"));
        }
        auto wall = current_wall_ms(lease->conn);
        if (!wall) return fail_tx(wall.error());
        const std::int64_t now = std::max(*wall, existing->issued_at_ms);
        Params upd;
        upd.add_id(request.tenant);
        upd.add_id(request.world);
        upd.add_id(request.grant);
        upd.add_i64(now);
        upd.add_id(request.identity.key.command);
        upd.add_i64(static_cast<std::int64_t>(request.digest.version));
        upd.add_content(request.digest.hash);
        auto updated = execute_share(lease->conn,
            "UPDATE oly_cell.memory_shares SET revoked_at_ms = $4, revoke_command_id = $5, "
            "revoke_digest_version = $6, revoke_digest_hash = $7 WHERE tenant_id = $1 "
            "AND world_id = $2 AND grant_id = $3",
            upd, "share.revoke_update");
        if (!updated) return fail_tx(updated.error());
        existing->revoked_at_ms = now;
        existing->revoke_command = request.identity.key.command;
        auto committed = commit_transaction(lease->conn);
        if (!committed) return unexpected(committed.error());
        return MemoryShareResult{*existing, false};
    }

    Result<MemoryShareGrant> get_share(const MemoryShareGetRequest& request) {
        auto valid = validate_memory_share_get_request(request);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Params q;
        q.add_id(request.tenant);
        q.add_id(request.world);
        q.add_id(request.grant);
        auto rows = execute_share(lease->conn,
            std::string{"SELECT "} + kShareColumns + " FROM oly_cell.memory_shares "
            "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3",
            q, "share.get");
        if (!rows) return unexpected(rows.error());
        if (PQntuples(rows->get()) != 1) {
            return unexpected(err("memory.share_not_found", "share grant not found"));
        }
        auto g = share_from_row(rows->get(), 0, request.tenant, request.world);
        if (!g) return unexpected(g.error());
        if (g->grantor != request.requester && g->grantee != request.requester) {
            return unexpected(err("memory.permission_denied",
                                  "requester is not a party to this share grant"));
        }
        return *g;
    }

    Result<MemorySharePage> list_shares(const MemoryShareListRequest& request) {
        auto valid = validate_memory_share_list_request(request);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Params q;
        q.add_id(request.tenant);
        q.add_id(request.world);
        q.add_id(request.requester);
        if (request.counterparty) q.add_id(*request.counterparty);
        else q.add_null();
        if (request.after_grant) q.add_id(*request.after_grant);
        else q.add_null();
        q.add(std::string{memory_share_state_name(request.state)});
        q.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
        const std::string party_col = request.direction == MemoryShareDirection::issued
                                          ? "grantor_id" : "grantee_id";
        const std::string other_col = request.direction == MemoryShareDirection::issued
                                          ? "grantee_id" : "grantor_id";
        std::string sql =
            "WITH clock AS (SELECT oly_cell.wall_ms() AS now_ms) "
            "SELECT " + std::string{kShareColumns} + " FROM oly_cell.memory_shares s "
            "CROSS JOIN clock c WHERE s.tenant_id = $1 AND s.world_id = $2 "
            "AND s." + party_col + " = $3 AND ($4::bytea IS NULL OR s." + other_col +
            " = $4::bytea) AND ($5::bytea IS NULL OR s.grant_id > $5::bytea)";
        sql += " AND (CASE $6::text WHEN 'active' THEN (s.revoked_at_ms IS NULL AND "
               "(s.expires_at_ms IS NULL OR s.expires_at_ms > c.now_ms)) WHEN 'expired' THEN "
               "(s.revoked_at_ms IS NULL AND s.expires_at_ms IS NOT NULL AND "
               "s.expires_at_ms <= c.now_ms) WHEN 'revoked' THEN (s.revoked_at_ms IS NOT NULL) "
               "ELSE TRUE END)";
        sql += " ORDER BY s.grant_id ASC LIMIT $7";
        auto rows = execute_share(lease->conn, sql, q, "share.list");
        if (!rows) return unexpected(rows.error());
        PGresult* r = rows->get();
        const int n = PQntuples(r);
        MemorySharePage page;
        for (int i = 0; i < n; ++i) {
            if (page.grants.size() == request.limit) {
                page.truncated = true;
                break;
            }
            auto g = share_from_row(r, i, request.tenant, request.world);
            if (!g) return unexpected(g.error());
            page.grants.push_back(std::move(*g));
        }
        return page;
    }

    Result<MemoryRecordView> get(const MemoryGetRequest& request) {
        auto scope = validate_memory_scope(request.scope);
        if (!scope) return unexpected(scope.error());
        if (request.memory.is_nil()) {
            return unexpected(err("memory.invalid_memory", "memory id must be non-nil"));
        }
        auto requester = resolve_memory_requester(request.scope, request.requester,
                                                  request.share_grant);
        if (!requester) return unexpected(requester.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        ReadTxGuard read_tx{lease->conn, false};
        if (*requester != request.scope.owner) {
            auto b = execute_simple(lease->conn,
                                    "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY");
            if (!b) return unexpected(b.error());
            read_tx.active = true;
            auto wall = current_wall_ms(lease->conn);
            if (!wall) return unexpected(wall.error());
            auto share = load_active_share(lease->conn, request.scope.tenant,
                                           request.scope.world, request.scope.owner,
                                           *requester, *request.share_grant,
                                           memory_share_perm_read, *wall);
            if (!share) return unexpected(share.error());
            if (!memory_share_covers_scope(*share, request.scope, memory_share_perm_read,
                                           *wall)) {
                return unexpected(err("memory.permission_denied",
                                      "share grant does not cover this memory scope"));
            }
        }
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
        if (auto c = read_tx.commit(); !c) return unexpected(c.error());
        return view;
    }

    Result<MemoryListPage> list_rows(PGconn* conn, const MemoryListRequest& request) {
        Params params;
        params.add_id(request.scope.tenant);
        params.add_id(request.scope.world);
        params.add_id(request.scope.owner);
        if (request.scope.persona) params.add_id(*request.scope.persona);
        else params.add_null();
        if (request.scope.session) params.add_id(*request.scope.session);
        else params.add_null();
        const bool composite_cursor = request.after_persona.has_value();
        if (composite_cursor) {
            params.add_id(*request.after_persona);
            params.add_id(*request.after_session);
            params.add_id(*request.after_memory);
        }
        const auto slot = [&params]() { return params.size(); };
        // One statement/one snapshot: clock CTE reads wall_ms() once so the SQL retention
        // filter and the shared C++ classifier below see the exact same now_ms.
        std::string inner =
            "SELECT h.memory_id, h.latest_revision, h.latest_overlay_revision, "
            "h.overlay_base_revision, h.overlay_op, h.overlay_deleted, h.overlay_content, "
            "h.overlay_merge_target, h.overlay_importance, h.effective_state, r.kind, "
            "r.content, r.structure_schema, r.lexicon_version, r.subject, r.predicate, "
            "r.object_value, r.object_type, r.valid_from_ms, r.valid_to_ms, "
            "r.observed_at_ms, r.confidence, r.importance, r.decay_half_life_ms, "
            "r.source_seq, r.inducer_version, "
            "EXISTS (SELECT 1 FROM oly_cell.memory_forgets f "
            "WHERE f.tenant_id = h.tenant_id AND f.world_id = h.world_id "
            "AND f.owner_id = h.owner_id AND f.persona_id = h.persona_id "
            "AND f.session_id = h.session_id AND f.memory_id = h.memory_id) AS forgotten, "
            "COALESCE((SELECT p.retention_ms FROM oly_cell.memory_scope_retention_policies p "
            "WHERE p.tenant_id = h.tenant_id AND p.world_id = h.world_id "
            "AND p.owner_id = h.owner_id AND p.persona_id = h.persona_id "
            "AND p.session_id = h.session_id ORDER BY p.revision DESC LIMIT 1), 0) "
            "AS retention_ms, "
            "r.recorded_at_ms, c.now_ms, h.persona_id, h.session_id "
            "FROM oly_cell.memory_heads h "
            "JOIN oly_cell.memory_revisions r ON r.tenant_id = h.tenant_id "
            "AND r.world_id = h.world_id AND r.owner_id = h.owner_id "
            "AND r.persona_id = h.persona_id AND r.session_id = h.session_id "
            "AND r.memory_id = h.memory_id AND r.revision = h.latest_revision "
            "CROSS JOIN clock c "
            "WHERE h.tenant_id = $1 AND h.world_id = $2 AND h.owner_id = $3 "
            "AND ($4::bytea IS NULL OR h.persona_id = $4::bytea) "
            "AND ($5::bytea IS NULL OR h.session_id = $5::bytea)";
        if (composite_cursor) {
            inner += " AND (h.persona_id, h.session_id, h.memory_id) > "
                     "($6::bytea, $7::bytea, $8::bytea)";
        } else if (request.after_memory) {
            params.add_id(*request.after_memory);
            inner += " AND h.memory_id > $" + std::to_string(slot()) + "::bytea";
        }
        std::string sql = "WITH clock AS (SELECT oly_cell.wall_ms() AS now_ms), listed AS (" +
                          inner + ") SELECT * FROM listed WHERE true";
        if (request.kind) {
            params.add_i64(static_cast<std::int64_t>(*request.kind));
            sql += " AND kind = $" + std::to_string(slot());
        }
        if (request.effective_state) {
            params.add(std::string{memory_effective_state_name(*request.effective_state)});
            sql += " AND effective_state = $" + std::to_string(slot());
        }
        if (request.retention_state) {
            switch (*request.retention_state) {
                case MemoryRetentionState::forgotten:
                    sql += " AND forgotten";
                    break;
                case MemoryRetentionState::expired:
                    sql += " AND NOT forgotten AND retention_ms > 0 "
                           "AND now_ms >= recorded_at_ms "
                           "AND now_ms - recorded_at_ms >= retention_ms";
                    break;
                case MemoryRetentionState::retained:
                    sql += " AND NOT forgotten AND (retention_ms <= 0 "
                           "OR now_ms < recorded_at_ms "
                           "OR now_ms - recorded_at_ms < retention_ms)";
                    break;
            }
        }
        sql += " ORDER BY persona_id ASC, session_id ASC, memory_id ASC LIMIT $";
        params.add_u64(static_cast<std::uint64_t>(request.limit) + 1);
        sql += std::to_string(slot());
        auto rows = execute(conn, sql, params, "memory.list");
        if (!rows) return unexpected(rows.error());
        PGresult* row = rows->get();
        const int total = PQntuples(row);
        MemoryListPage page;
        for (int i = 0; i < total; ++i) {
            if (page.memories.size() == request.limit) {
                page.truncated = true;
                break;
            }
            const auto memory = id_at<MemoryId>(row, i, 0);
            if (!memory || memory->is_nil()) {
                return unexpected(err("memory.storage_corrupt",
                                      "listed memory identity is invalid"));
            }
            const auto row_persona = id_at<PrincipalId>(row, i, 30);
            const auto row_session = id_at<SessionId>(row, i, 31);
            if (!row_persona || !row_session || row_persona->is_nil() ||
                row_session->is_nil()) {
                return unexpected(err("memory.storage_corrupt",
                                      "listed memory scope identifiers are invalid"));
            }
            MemoryRecordView view;
            view.scope = MemoryScope{request.scope.tenant, request.scope.world,
                                     request.scope.owner, *row_persona, *row_session};
            view.memory = *memory;
            view.candidate_revision = u64_at(row, i, 1);
            view.overlay.revision = u64_at(row, i, 2);
            view.overlay.base_candidate_revision = u64_at(row, i, 3);
            if (const auto op = optional_text_at(row, i, 4)) {
                if (const auto parsed = memory_overlay_op_from_name(*op)) {
                    view.overlay.last_op = *parsed;
                }
            }
            view.overlay.deleted = bool_at(row, i, 5);
            view.overlay.edited_content = optional_text_at(row, i, 6);
            view.overlay.merge_target = id_at<MemoryId>(row, i, 7);
            if (!null_at(row, i, 8)) view.overlay.importance = double_at(row, i, 8);
            const auto state = text_at(row, i, 9);
            if (state == "deleted") view.effective_state = MemoryEffectiveState::deleted;
            else if (state == "merged") view.effective_state = MemoryEffectiveState::merged;
            const std::int64_t kind = i64_at(row, i, 10);
            view.revision.kind = kind == 2 ? MemoryKind::summary
                                           : (kind == 3 ? MemoryKind::episode
                                                        : MemoryKind::fact);
            view.revision.content = text_at(row, i, 11);
            view.revision.structure = structure_from(row, i, 12);
            view.revision.valid_from_ms = i64_at(row, i, 18);
            if (!null_at(row, i, 19)) view.revision.valid_to_ms = i64_at(row, i, 19);
            view.revision.observed_at_ms = i64_at(row, i, 20);
            view.revision.confidence = double_at(row, i, 21);
            view.revision.importance = double_at(row, i, 22);
            view.revision.decay_half_life_ms = i64_at(row, i, 23);
            view.revision.source_seq = u64_at(row, i, 24);
            view.revision.inducer_version = text_at(row, i, 25);
            view.effective_content = view.overlay.edited_content
                                         ? *view.overlay.edited_content
                                         : view.revision.content;
            view.effective_importance = view.overlay.importance
                                            ? *view.overlay.importance
                                            : view.revision.importance;
            view.reviewed = view.overlay.revision > 0;
            view.retention_state = compute_memory_retention_state(
                bool_at(row, i, 26), i64_at(row, i, 27), i64_at(row, i, 28),
                i64_at(row, i, 29));
            if ((request.kind && view.revision.kind != *request.kind) ||
                (request.effective_state &&
                 view.effective_state != *request.effective_state) ||
                (request.retention_state &&
                 view.retention_state != *request.retention_state) ||
                (request.scope.persona && view.scope.persona != *request.scope.persona) ||
                (request.scope.session && view.scope.session != *request.scope.session)) {
                return unexpected(err("memory.storage_corrupt",
                                      "listed memory disagrees with its filter"));
            }
            if (!page.memories.empty()) {
                const auto& prev = page.memories.back();
                const auto prev_key = std::tie(prev.scope.persona, prev.scope.session,
                                               prev.memory);
                const auto cur_key = std::tie(view.scope.persona, view.scope.session,
                                              view.memory);
                if (!(prev_key < cur_key)) {
                    return unexpected(err("memory.storage_corrupt",
                                          "listed memory page order violated"));
                }
            }
            page.memories.push_back(std::move(view));
        }
        return page;
    }

    Result<MemoryListPage> list(const MemoryListRequest& request) {
        auto valid = validate_memory_list_request(request);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        MemoryListRequest effective = request;
        ReadTxGuard read_tx{lease->conn, false};
        const PrincipalId req = request.requester.is_nil() ? request.scope.owner
                                                           : request.requester;
        if (req != request.scope.owner) {
            auto b = execute_simple(lease->conn,
                                    "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY");
            if (!b) return unexpected(b.error());
            read_tx.active = true;
            auto wall = current_wall_ms(lease->conn);
            if (!wall) return unexpected(wall.error());
            auto share = load_active_share(lease->conn, request.scope.tenant,
                                           request.scope.world, request.scope.owner,
                                           req, *request.share_grant,
                                           memory_share_perm_read, *wall);
            if (!share) return unexpected(share.error());
            if (request.scope.persona && *request.scope.persona != share->persona) {
                return unexpected(err("memory.permission_denied",
                                      "persona filter outside share grant boundary"));
            }
            if (share->session && request.scope.session &&
                *request.scope.session != *share->session) {
                return unexpected(err("memory.permission_denied",
                                      "session filter outside share grant boundary"));
            }
            effective.scope.persona = share->persona;
            if (share->session) effective.scope.session = share->session;
        }
        auto page = list_rows(lease->conn, effective);
        if (!page) return unexpected(page.error());
        if (auto c = read_tx.commit(); !c) return unexpected(c.error());
        return *page;
    }

    struct Evaluation {
        MemoryRecallResult recall;
        std::vector<std::string> terms;
        std::vector<lineage::Segment> segments;
    };

    struct ScopeFreshnessRow {
        std::uint64_t scope_watermark{};
        bool has_meta{false};
        std::uint64_t meta_watermark{};
        std::uint32_t index_version{memory_index_version};
    };

    std::string candidate_sql(Params& params, const MemoryScope& scope,
                              const lineage::Segment& segment,
                              const MemoryRecallRequest& request,
                              const std::vector<std::string>& terms,
                              std::uint32_t row_limit, std::int64_t retention_ms,
                              std::int64_t retention_now_ms,
                              const MemoryEmbeddingProfile* vector_profile = nullptr) {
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
            "h.overlay_content, h.overlay_merge_target, h.overlay_importance ";
        if (vector_profile != nullptr) sql += ", e.vector ";
        sql += "FROM oly_cell.memory_search_docs d JOIN oly_cell.memory_heads h "
               "ON h.tenant_id = d.tenant_id AND h.world_id = d.world_id "
               "AND h.owner_id = d.owner_id AND h.persona_id = d.persona_id "
               "AND h.session_id = d.session_id AND h.memory_id = d.memory_id ";
        if (vector_profile != nullptr) {
            const std::size_t m1 = params.size() + 1;
            params.add(vector_profile->model_id);
            const std::size_t m2 = params.size() + 1;
            params.add(vector_profile->model_version);
            sql += "JOIN oly_cell.memory_embedding_records e ON e.tenant_id = d.tenant_id "
                   "AND e.world_id = d.world_id AND e.owner_id = d.owner_id "
                   "AND e.persona_id = d.persona_id AND e.session_id = d.session_id "
                   "AND e.memory_id = d.memory_id "
                   "AND e.candidate_revision = d.candidate_revision "
                   "AND e.overlay_revision = d.overlay_revision "
                   "AND e.model_id = $" + std::to_string(m1) +
                   " AND e.model_version = $" + std::to_string(m2) + " ";
        }
        sql += "WHERE d.tenant_id = $1 AND d.world_id = $2 AND d.owner_id = $3 "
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
        if (request.kind) {
            const int slot = next();
            sql += " AND d.kind = $" + std::to_string(slot);
            params.add_i64(static_cast<std::int64_t>(*request.kind));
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

    void set_embedding_provider(std::shared_ptr<const MemoryEmbeddingProvider> provider) {
        options.embedding_provider = std::move(provider);
    }

    Result<std::vector<MemoryEmbeddingSample>> list_pending_embeddings(
        const MemoryEmbeddingPendingQuery& query) {
        auto valid = validate_memory_embedding_pending_query(query);
        if (!valid) return unexpected(valid.error());
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        Params params;
        params.add_id(query.tenant);
        if (query.world) params.add_id(*query.world);
        else params.add_null();
        params.add(query.profile.model_id);
        params.add(query.profile.model_version);
        params.add_u64(query.limit);
        const std::string sql =
            "WITH clock AS (SELECT oly_cell.wall_ms() AS now_ms), cand AS ("
            "SELECT d.tenant_id, d.world_id, d.owner_id, d.persona_id, d.session_id, "
            "d.memory_id, d.candidate_revision, d.overlay_revision, d.content, "
            "d.updated_at_ms, r.recorded_at_ms, c.now_ms, "
            "COALESCE((SELECT p.retention_ms FROM oly_cell.memory_scope_retention_policies p "
            "WHERE p.tenant_id = d.tenant_id AND p.world_id = d.world_id "
            "AND p.owner_id = d.owner_id AND p.persona_id = d.persona_id "
            "AND p.session_id = d.session_id ORDER BY p.revision DESC LIMIT 1), 0) AS ret_ms "
            "FROM oly_cell.memory_search_docs d "
            "JOIN oly_cell.memory_heads h ON h.tenant_id = d.tenant_id "
            "AND h.world_id = d.world_id AND h.owner_id = d.owner_id "
            "AND h.persona_id = d.persona_id AND h.session_id = d.session_id "
            "AND h.memory_id = d.memory_id "
            "AND h.latest_revision = d.candidate_revision "
            "AND h.latest_overlay_revision = d.overlay_revision "
            "JOIN oly_cell.memory_revisions r ON r.tenant_id = d.tenant_id "
            "AND r.world_id = d.world_id AND r.owner_id = d.owner_id "
            "AND r.persona_id = d.persona_id AND r.session_id = d.session_id "
            "AND r.memory_id = d.memory_id AND r.revision = h.latest_revision "
            "CROSS JOIN clock c "
            "WHERE d.tenant_id = $1 AND ($2::bytea IS NULL OR d.world_id = $2::bytea) "
            "AND d.state = 'active' AND h.effective_state = 'active' "
            "AND NOT EXISTS (SELECT 1 FROM oly_cell.memory_forgets f "
            "WHERE f.tenant_id = d.tenant_id AND f.world_id = d.world_id "
            "AND f.owner_id = d.owner_id AND f.persona_id = d.persona_id "
            "AND f.session_id = d.session_id AND f.memory_id = d.memory_id) "
            "AND NOT EXISTS (SELECT 1 FROM oly_cell.memory_embedding_records j "
            "WHERE j.tenant_id = d.tenant_id AND j.world_id = d.world_id "
            "AND j.owner_id = d.owner_id AND j.persona_id = d.persona_id "
            "AND j.session_id = d.session_id AND j.memory_id = d.memory_id "
            "AND j.candidate_revision = d.candidate_revision "
            "AND j.overlay_revision = d.overlay_revision "
            "AND j.model_id = $3 AND j.model_version = $4)"
            ") SELECT tenant_id, world_id, owner_id, persona_id, session_id, memory_id, "
            "candidate_revision, overlay_revision, content FROM cand "
            "WHERE ret_ms = 0 OR recorded_at_ms > now_ms - ret_ms "
            "ORDER BY updated_at_ms ASC, session_id ASC, memory_id ASC LIMIT $5";
        auto rows = execute(lease->conn, sql, params, "embedding.pending");
        if (!rows) return unexpected(rows.error());
        PGresult* r = rows->get();
        const int n = PQntuples(r);
        std::vector<MemoryEmbeddingSample> out;
        out.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            MemoryEmbeddingSample s;
            s.scope.tenant = *id_at<cell::TenantId>(r, i, 0);
            s.scope.world = *id_at<world::WorldId>(r, i, 1);
            s.scope.owner = *id_at<PrincipalId>(r, i, 2);
            s.scope.persona = *id_at<PrincipalId>(r, i, 3);
            s.scope.session = *id_at<SessionId>(r, i, 4);
            const auto mid = id_at<MemoryId>(r, i, 5);
            if (!mid || mid->is_nil() || s.scope.tenant.is_nil() || s.scope.world.is_nil() ||
                s.scope.owner.is_nil() || s.scope.persona.is_nil() ||
                s.scope.session.is_nil()) {
                return unexpected(err("memory.storage_corrupt", "pending embedding ids invalid"));
            }
            s.memory = *mid;
            s.candidate_revision = u64_at(r, i, 6);
            s.overlay_revision = u64_at(r, i, 7);
            s.content = text_at(r, i, 8);
            out.push_back(std::move(s));
        }
        return out;
    }

    Result<MemoryEmbeddingRecordResult> record_embeddings(
        const std::vector<MemoryEmbeddingRecord>& records_in) {
        if (records_in.size() > 64) {
            return unexpected(err("memory.invalid_limit", "embedding record batch must be <=64"));
        }
        for (const auto& rec : records_in) {
            auto valid = validate_memory_embedding_record(rec);
            if (!valid) return unexpected(valid.error());
        }
        MemoryEmbeddingRecordResult result;
        if (records_in.empty()) return result;
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        if (auto b = begin_transaction(lease->conn); !b) return unexpected(b.error());
        const auto fail_tx = [&lease](const oly::Error& e) {
            (void)cleanup_failed(lease->conn);
            return unexpected(e);
        };
        auto wall = current_wall_ms(lease->conn);
        if (!wall) return fail_tx(wall.error());
        for (const auto& rec : records_in) {
            auto packed = pack_embedding_f32_le(rec.values, rec.profile.dimensions);
            if (!packed) return fail_tx(packed.error());
            Params ins = scope_params(rec.scope);
            ins.add_id(rec.memory);
            ins.add_u64(rec.candidate_revision);
            ins.add_u64(rec.overlay_revision);
            ins.add_content(memory_content_digest(rec.content));
            ins.add(rec.profile.model_id);
            ins.add(rec.profile.model_version);
            ins.add_i64(static_cast<std::int64_t>(rec.profile.dimensions));
            ins.add_bytes(*packed);
            ins.add_i64(*wall);
            auto inserted = execute_share(lease->conn,
                "INSERT INTO oly_cell.memory_embedding_records (tenant_id, world_id, "
                "owner_id, persona_id, session_id, memory_id, candidate_revision, "
                "overlay_revision, content_digest, model_id, model_version, dimensions, "
                "vector, created_at_ms) SELECT "
                "$1::oly_cell.id16,$2::oly_cell.id16,$3::oly_cell.id16,"
                "$4::oly_cell.id16,$5::oly_cell.id16,$6::oly_cell.id16,$7::bigint,"
                "$8::bigint,$9::oly_cell.digest32,$10::text,$11::text,$12::integer,"
                "$13::bytea,$14::bigint WHERE NOT EXISTS ("
                "SELECT 1 FROM oly_cell.memory_forgets f "
                "WHERE f.tenant_id=$1::oly_cell.id16 AND f.world_id=$2::oly_cell.id16 "
                "AND f.owner_id=$3::oly_cell.id16 AND f.persona_id=$4::oly_cell.id16 "
                "AND f.session_id=$5::oly_cell.id16 AND f.memory_id=$6::oly_cell.id16) "
                "ON CONFLICT DO NOTHING",
                ins, "embedding.insert");
            if (!inserted) return fail_tx(inserted.error());
            const char* tuples = PQcmdTuples(inserted->get());
            if (tuples != nullptr && std::string_view{tuples} == "1") ++result.inserted;
            else ++result.deduplicated;
        }
        auto committed = commit_transaction(lease->conn);
        if (!committed) return unexpected(committed.error());
        return result;
    }

    static constexpr const char* context_columns =
        "tenant_id, world_id, context_id, binding_key, policy_digest, context_digest, "
        "session_id, turn_seq, requester_id, recall_mode, origin, policy_label, "
        "query_text, item_count, created_at_ms, expires_at_ms";
    static constexpr const char* context_item_columns =
        "ordinal, owner_id, persona_id, session_id, memory_id, candidate_revision, "
        "overlay_revision, share_grant_id, content, score_total_q16, "
        "score_base_total_q16, score_vector_q16, score_rrf_q16";

    static std::optional<ContentId> context_digest_at(PGresult* r, int row, int col) {
        const auto b = bytea_at(r, row, col);
        if (b.size() != 32) return std::nullopt;
        ContentId out{};
        std::copy(b.begin(), b.end(), out.bytes.begin());
        return out;
    }

    Result<MemoryContextHeader> context_header_from_row(PGresult* r, int row) {
        MemoryContextHeader h;
        const auto tid = id_at<cell::TenantId>(r, row, 0);
        const auto wid = id_at<world::WorldId>(r, row, 1);
        const auto cid = id_at<MemoryContextId>(r, row, 2);
        const auto sid = id_at<SessionId>(r, row, 6);
        const auto req = id_at<PrincipalId>(r, row, 8);
        const auto bk = context_digest_at(r, row, 3);
        const auto pd = context_digest_at(r, row, 4);
        const auto cd = context_digest_at(r, row, 5);
        if (!tid || !wid || !cid || !sid || !req || !bk || !pd || !cd || tid->is_nil() ||
            wid->is_nil() || cid->is_nil() || sid->is_nil() || req->is_nil()) {
            return unexpected(err("memory.storage_corrupt", "context header ids invalid"));
        }
        h.tenant = *tid;
        h.world = *wid;
        h.context_id = *cid;
        h.binding_key = *bk;
        h.policy_digest = *pd;
        h.context_digest = *cd;
        h.session = *sid;
        h.turn_seq = u64_at(r, row, 7);
        h.requester = *req;
        const auto mode = i64_at(r, row, 9);
        if (mode == 1) h.mode = MemoryRecallMode::lexical;
        else if (mode == 2) h.mode = MemoryRecallMode::hybrid;
        else if (mode == 3) h.mode = MemoryRecallMode::vector;
        else return unexpected(err("memory.storage_corrupt", "context recall_mode invalid"));
        const auto origin = i64_at(r, row, 10);
        if (origin == 1) h.origin = MemoryContextOrigin::explicit_request;
        else if (origin == 2) h.origin = MemoryContextOrigin::autonomy;
        else return unexpected(err("memory.storage_corrupt", "context origin invalid"));
        h.policy_label = text_at(r, row, 11);
        h.query = text_at(r, row, 12);
        h.item_count = static_cast<std::uint32_t>(u64_at(r, row, 13));
        h.created_at_ms = i64_at(r, row, 14);
        h.expires_at_ms = i64_at(r, row, 15);
        if (h.item_count > max_memory_context_items || h.expires_at_ms <= h.created_at_ms) {
            return unexpected(err("memory.storage_corrupt", "context bounds invalid"));
        }
        return h;
    }

    Result<std::vector<MemoryContextItem>> context_items_from_db(
        PGconn* conn, const MemoryContextHeader& header) {
        Params params;
        params.add_id(header.tenant);
        params.add_id(header.world);
        params.add_id(header.context_id);
        auto rows = execute(conn,
            std::string{"SELECT "} + context_item_columns +
            " FROM oly_cell.memory_context_items WHERE tenant_id = $1 AND world_id = $2 "
            "AND context_id = $3 ORDER BY ordinal ASC",
            params, "context.items");
        if (!rows) return unexpected(rows.error());
        PGresult* r = rows->get();
        const int n = PQntuples(r);
        if (n != static_cast<int>(header.item_count)) {
            return unexpected(err("memory.storage_corrupt",
                                  "context item count mismatch with header"));
        }
        std::vector<MemoryContextItem> items;
        items.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            if (i64_at(r, i, 0) != i) {
                return unexpected(err("memory.storage_corrupt",
                                      "context ordinal sequence corrupt"));
            }
            const auto owner = id_at<PrincipalId>(r, i, 1);
            const auto persona = id_at<PrincipalId>(r, i, 2);
            const auto session = id_at<SessionId>(r, i, 3);
            const auto mid = id_at<MemoryId>(r, i, 4);
            if (!owner || !persona || !session || !mid || owner->is_nil() ||
                persona->is_nil() || session->is_nil() || mid->is_nil()) {
                return unexpected(err("memory.storage_corrupt", "context item id invalid"));
            }
            MemoryContextItem item;
            item.ordinal = static_cast<std::uint32_t>(i);
            item.scope = MemoryScope{header.tenant, header.world, *owner, *persona, *session};
            item.memory = *mid;
            item.candidate_revision = u64_at(r, i, 5);
            item.overlay_revision = u64_at(r, i, 6);
            if (!null_at(r, i, 7)) {
                auto sg = id_at<MemoryShareId>(r, i, 7);
                if (!sg || sg->is_nil()) {
                    return unexpected(err("memory.storage_corrupt", "item share id invalid"));
                }
                item.share_grant = *sg;
            }
            item.content = text_at(r, i, 8);
            if (item.content.empty()) {
                return unexpected(err("memory.storage_corrupt", "context content empty"));
            }
            item.score.total_q16 = static_cast<std::uint32_t>(u64_at(r, i, 9));
            item.score.base_total_q16 = static_cast<std::uint32_t>(u64_at(r, i, 10));
            item.score.vector_q16 = static_cast<std::uint32_t>(u64_at(r, i, 11));
            item.score.rrf_q16 = static_cast<std::uint32_t>(u64_at(r, i, 12));
            items.push_back(std::move(item));
        }
        return items;
    }

    Result<MemoryContextView> context_view_in_snapshot(PGconn* conn,
                                                       MemoryContextHeader header,
                                                       std::int64_t now_ms,
                                                       PrincipalId requester,
                                                       bool replayed) {
        if (requester.is_nil() || requester != header.requester) {
            return unexpected(err("memory.permission_denied",
                                  "context belongs to a different requester"));
        }
        if (now_ms >= header.expires_at_ms) {
            return unexpected(err("memory.context_expired",
                                  "pinned memory context has expired"));
        }
        auto items = context_items_from_db(conn, header);
        if (!items) return unexpected(items.error());
        MemoryContextView out;
        out.header = header;
        out.pinned_item_count = header.item_count;
        out.wall_ms = now_ms;
        out.replayed = replayed;
        out.items.reserve(items->size());
        for (const auto& item : *items) {
            // AuthorizedNow: cross-owner items must still pass the exact capability.
            if (item.scope.owner != requester) {
                if (!item.share_grant) {
                    return unexpected(err("memory.permission_denied",
                                          "cross-owner context item lacks share grant"));
                }
                auto share = load_active_share(conn, header.tenant, header.world,
                                               item.scope.owner, requester,
                                               *item.share_grant,
                                               memory_share_perm_recall, now_ms);
                if (!share ||
                    !memory_share_covers_scope(*share, item.scope,
                                               memory_share_perm_recall, now_ms)) {
                    return unexpected(err("memory.permission_denied",
                                          "cross-owner share grant no longer authorizes replay"));
                }
            }
            // VisibleNow: forgotten, retention-expired, deleted or non-active items are
            // suppressed and counted rather than served from the pinned bytes.
            Params lp;
            lp.add_id(item.scope.tenant);
            lp.add_id(item.scope.world);
            lp.add_id(item.scope.owner);
            lp.add_id(item.scope.persona);
            lp.add_id(item.scope.session);
            lp.add_id(item.memory);
            lp.add_u64(item.candidate_revision);
            lp.add_i64(now_ms);
            auto alive = execute(conn,
                "SELECT (h.effective_state = 'active' AND NOT h.overlay_deleted "
                "AND NOT EXISTS (SELECT 1 FROM oly_cell.memory_forgets f "
                "WHERE f.tenant_id=h.tenant_id AND f.world_id=h.world_id "
                "AND f.owner_id=h.owner_id AND f.persona_id=h.persona_id "
                "AND f.session_id=h.session_id AND f.memory_id=h.memory_id) "
                "AND EXISTS (SELECT 1 FROM oly_cell.memory_revisions r WHERE "
                "r.tenant_id=h.tenant_id AND r.world_id=h.world_id "
                "AND r.owner_id=h.owner_id AND r.persona_id=h.persona_id "
                "AND r.session_id=h.session_id AND r.memory_id=h.memory_id "
                "AND r.revision=$7 AND (COALESCE((SELECT p.retention_ms FROM "
                "oly_cell.memory_scope_retention_policies p WHERE "
                "p.tenant_id=r.tenant_id AND p.world_id=r.world_id "
                "AND p.owner_id=r.owner_id AND p.persona_id=r.persona_id "
                "AND p.session_id=r.session_id ORDER BY p.revision DESC LIMIT 1),0)=0 "
                "OR r.recorded_at_ms + COALESCE((SELECT p.retention_ms FROM "
                "oly_cell.memory_scope_retention_policies p WHERE "
                "p.tenant_id=r.tenant_id AND p.world_id=r.world_id "
                "AND p.owner_id=r.owner_id AND p.persona_id=r.persona_id "
                "AND p.session_id=r.session_id ORDER BY p.revision DESC LIMIT 1),0) > $8))) "
                "AS alive FROM oly_cell.memory_heads h WHERE h.tenant_id=$1 "
                "AND h.world_id=$2 AND h.owner_id=$3 AND h.persona_id=$4 "
                "AND h.session_id=$5 AND h.memory_id=$6",
                lp, "context.liveness");
            if (!alive) return unexpected(alive.error());
            if (PQntuples(alive->get()) != 1 || !bool_at(alive->get(), 0, 0)) {
                ++out.redacted_count;
                continue;
            }
            out.items.push_back(item);
        }
        return out;
    }

    Result<MemoryContextView> read_context_after_pin(
        const cell::TenantId& tenant, const world::WorldId& world,
        const MemoryContextId& context_id, PrincipalId requester, bool replayed) {
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        ReadTxGuard read_tx{lease->conn, false};
        auto b = execute_simple(lease->conn, "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY");
        if (!b) return unexpected(b.error());
        read_tx.active = true;
        auto wall = current_wall_ms(lease->conn);
        if (!wall) return unexpected(wall.error());
        Params params;
        params.add_id(tenant);
        params.add_id(world);
        params.add_id(context_id);
        auto rows = execute(lease->conn,
            std::string{"SELECT "} + context_columns +
            " FROM oly_cell.memory_contexts WHERE tenant_id = $1 AND world_id = $2 "
            "AND context_id = $3",
            params, "context.get");
        if (!rows) return unexpected(rows.error());
        if (PQntuples(rows->get()) != 1) {
            return unexpected(err("memory.context_not_found", "pinned memory context not found"));
        }
        auto header = context_header_from_row(rows->get(), 0);
        if (!header) return unexpected(header.error());
        auto view = context_view_in_snapshot(lease->conn, std::move(*header), *wall,
                                             requester, replayed);
        if (!view) return unexpected(view.error());
        auto ended = read_tx.commit();
        if (!ended) return unexpected(ended.error());
        return std::move(*view);
    }

    Result<MemoryContextView> materialize_memory_context(
        const MemoryContextPinRequest& request) {
        auto valid = validate_memory_context_pin_request(request);
        if (!valid) return unexpected(valid.error());
        const auto& r = request.recall;
        const PrincipalId requester = r.requester.is_nil() ? r.scope.owner : r.requester;
        const auto policy_digest = memory_context_policy_digest(request);
        const auto binding_key = memory_context_binding_key(
            r.scope.tenant, r.scope.world, r.scope.session, request.turn_seq, policy_digest);
        const auto context_id = memory_context_derive_id(
            r.scope.tenant, r.scope.world, binding_key);

        // Check fast-path existing context first without running recall/model at all.
        {
            auto existing = read_context_after_pin(r.scope.tenant, r.scope.world, context_id,
                                                   requester, true);
            if (existing) return existing;
            if (existing.error().code != "memory.context_not_found") {
                return unexpected(existing.error());
            }
        }

        // Compute recall outside any insert transaction (and before acquiring the
        // write lease so pool_size=1 never self-deadlocks).
        auto recalled = recall(r);
        if (!recalled) return unexpected(recalled.error());
        std::vector<MemoryContextItem> items;
        for (const auto& hit : recalled->hits) {
            if (items.size() >= r.limit) break;
            MemoryContextItem item;
            item.ordinal = static_cast<std::uint32_t>(items.size());
            item.scope = hit.scope;
            item.memory = hit.memory;
            item.candidate_revision = hit.candidate_revision;
            item.overlay_revision = hit.overlay_revision;
            if (hit.scope.owner != requester) {
                if (!r.share_grant) {
                    return unexpected(err("memory.permission_denied",
                                          "cross-owner hit without share grant"));
                }
                item.share_grant = r.share_grant;
            }
            item.content = hit.content;
            item.score = hit.score;
            items.push_back(std::move(item));
        }
        const auto context_digest = memory_context_items_digest(items);

        {
            auto lease = acquire();
            if (!lease) return unexpected(lease.error());
            if (auto b = begin_transaction(lease->conn); !b) return unexpected(b.error());
            const auto fail_tx = [&lease](const oly::Error& e) {
                (void)cleanup_failed(lease->conn);
                return unexpected(e);
            };
            auto wall = current_wall_ms(lease->conn);
            if (!wall) return fail_tx(wall.error());
            const auto expires_at = *wall + request.ttl_ms;
            Params hp;
            hp.add_id(r.scope.tenant);
            hp.add_id(r.scope.world);
            hp.add_id(context_id);
            hp.add_content(binding_key);
            hp.add_content(policy_digest);
            hp.add_content(context_digest);
            hp.add_id(r.scope.session);
            hp.add_u64(request.turn_seq);
            hp.add_id(requester);
            hp.add_i64(static_cast<std::int64_t>(r.mode));
            hp.add_i64(static_cast<std::int64_t>(request.origin));
            hp.add(request.policy_label);
            hp.add(r.query);
            hp.add_u64(static_cast<std::uint64_t>(items.size()));
            hp.add_i64(*wall);
            hp.add_i64(expires_at);
            auto ins_h = execute_share(lease->conn,
                "INSERT INTO oly_cell.memory_contexts (tenant_id, world_id, context_id, "
                "binding_key, policy_digest, context_digest, session_id, turn_seq, "
                "requester_id, recall_mode, origin, policy_label, query_text, item_count, "
                "created_at_ms, expires_at_ms) VALUES ($1::oly_cell.id16,$2::oly_cell.id16,"
                "$3::oly_cell.id16,$4::bytea,$5::bytea,$6::bytea,$7::oly_cell.id16,"
                "$8::bigint,$9::oly_cell.id16,$10::smallint,$11::smallint,$12::text,"
                "$13::text,$14::integer,$15::bigint,$16::bigint) "
                "ON CONFLICT (tenant_id, world_id, binding_key) DO NOTHING",
                hp, "context.insert_header");
            if (!ins_h) return fail_tx(ins_h.error());
            const char* tuples = PQcmdTuples(ins_h->get());
            if (tuples != nullptr && std::string_view{tuples} == "1") {
                for (const auto& item : items) {
                    Params ip;
                    ip.add_id(item.scope.tenant);
                    ip.add_id(item.scope.world);
                    ip.add_id(context_id);
                    ip.add_u64(item.ordinal);
                    ip.add_id(item.scope.owner);
                    ip.add_id(item.scope.persona);
                    ip.add_id(item.scope.session);
                    ip.add_id(item.memory);
                    ip.add_u64(item.candidate_revision);
                    ip.add_u64(item.overlay_revision);
                    if (item.share_grant) ip.add_id(*item.share_grant);
                    else ip.add_null();
                    ip.add(item.content);
                    ip.add_u64(item.score.total_q16);
                    ip.add_u64(item.score.base_total_q16);
                    ip.add_u64(item.score.vector_q16);
                    ip.add_u64(item.score.rrf_q16);
                    ip.add_i64(expires_at);
                    auto ins_i = execute_share(lease->conn,
                        "INSERT INTO oly_cell.memory_context_items (tenant_id, world_id, "
                        "context_id, ordinal, owner_id, persona_id, session_id, memory_id, "
                        "candidate_revision, overlay_revision, share_grant_id, content, "
                        "score_total_q16, score_base_total_q16, score_vector_q16, "
                        "score_rrf_q16, expires_at_ms) VALUES ($1::oly_cell.id16,"
                        "$2::oly_cell.id16,$3::oly_cell.id16,$4::integer,$5::oly_cell.id16,"
                        "$6::oly_cell.id16,$7::oly_cell.id16,$8::oly_cell.id16,$9::bigint,"
                        "$10::bigint,$11::oly_cell.id16,$12::text,$13::bigint,$14::bigint,"
                        "$15::bigint,$16::bigint,$17::bigint)",
                        ip, "context.insert_item");
                    if (!ins_i) return fail_tx(ins_i.error());
                }
            }
            auto committed = commit_transaction(lease->conn);
            if (!committed) return unexpected(committed.error());
        }
        return read_context_after_pin(r.scope.tenant, r.scope.world, context_id,
                                      requester, false);
    }

    Result<MemoryContextView> get_memory_context(const GetMemoryContextRequest& request) {
        auto valid = validate_get_memory_context_request(request);
        if (!valid) return unexpected(valid.error());
        MemoryContextId context_id{};
        if (request.context_id) {
            context_id = *request.context_id;
        } else {
            const auto binding_key = memory_context_binding_key(
                request.tenant, request.world, *request.session, request.turn_seq,
                *request.policy_digest);
            context_id = memory_context_derive_id(request.tenant, request.world, binding_key);
        }
        return read_context_after_pin(request.tenant, request.world, context_id,
                                      request.requester, true);
    }

    Result<std::uint32_t> gc_expired_memory_contexts(const cell::TenantId& tenant,
                                                     std::uint32_t limit) {
        if (tenant.is_nil() || limit == 0 || limit > 256) {
            return unexpected(err("memory.invalid_limit", "context gc limit must be 1..256"));
        }
        auto lease = acquire();
        if (!lease) return unexpected(lease.error());
        if (auto b = begin_transaction(lease->conn); !b) return unexpected(b.error());
        const auto fail_tx = [&lease](const oly::Error& e) {
            (void)cleanup_failed(lease->conn);
            return unexpected(e);
        };
        Params sp;
        sp.add_id(tenant);
        sp.add_u64(limit);
        auto expired = execute(lease->conn,
            "SELECT context_id FROM oly_cell.memory_contexts WHERE tenant_id = $1 "
            "AND expires_at_ms <= oly_cell.wall_ms() ORDER BY expires_at_ms ASC "
            "LIMIT $2 FOR UPDATE SKIP LOCKED",
            sp, "context.gc_scan");
        if (!expired) return fail_tx(expired.error());
        std::vector<MemoryContextId> ids;
        for (int i = 0; i < PQntuples(expired->get()); ++i) {
            auto cid = id_at<MemoryContextId>(expired->get(), i, 0);
            if (!cid) return fail_tx(err("memory.storage_corrupt", "gc context id invalid"));
            ids.push_back(*cid);
        }
        std::uint32_t removed{};
        for (const auto& cid : ids) {
            Params dp;
            dp.add_id(tenant);
            dp.add_id(cid);
            auto di = execute_share(lease->conn,
                "DELETE FROM oly_cell.memory_context_items WHERE tenant_id = $1 "
                "AND context_id = $2",
                dp, "context.gc_items");
            if (!di) return fail_tx(di.error());
            auto dh = execute_share(lease->conn,
                "DELETE FROM oly_cell.memory_contexts WHERE tenant_id = $1 "
                "AND context_id = $2",
                dp, "context.gc_header");
            if (!dh) return fail_tx(dh.error());
            const char* tuples = PQcmdTuples(dh->get());
            if (tuples != nullptr && std::string_view{tuples} == "1") ++removed;
        }
        auto committed = commit_transaction(lease->conn);
        if (!committed) return unexpected(committed.error());
        return removed;
    }

    Result<Evaluation> evaluate(const MemoryRecallRequest& request) {
        auto valid = validate_memory_recall_request(request);
        if (!valid) return unexpected(valid.error());
        auto terms = memory_query_terms(request.query);
        if (!terms) return unexpected(terms.error());
        std::optional<std::pair<MemoryEmbeddingProfile, std::vector<double>>> vec_query;
        if (request.mode != MemoryRecallMode::lexical) {
            auto resolved = resolve_recall_query_vector(request, options.embedding_provider);
            if (!resolved) return unexpected(resolved.error());
            vec_query = std::move(*resolved);
        }
        Evaluation eval;
        eval.terms = *terms;
        eval.recall.stats.query_terms = static_cast<std::uint32_t>(terms->size());
        if (!request.include_persona_sessions) {
            auto segments = memory_visibility_segments(request);
            if (!segments) return unexpected(segments.error());
            eval.segments = std::move(*segments);
            eval.recall.stats.visible_scopes =
                static_cast<std::uint32_t>(eval.segments.size());
            if (eval.segments.empty()) return eval;
        }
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
        const auto fail_tx = [&lease](const oly::Error& e) {
            (void)cleanup_failed(lease->conn);
            return unexpected(e);
        };

        std::optional<MemoryShareGrant> cross_share;
        {
            const PrincipalId req = request.requester.is_nil() ? request.scope.owner
                                                               : request.requester;
            if (req != request.scope.owner) {
                auto share = load_active_share(lease->conn, request.scope.tenant,
                                               request.scope.world, request.scope.owner,
                                               req, *request.share_grant,
                                               memory_share_perm_recall, retention_now);
                if (!share) return fail_tx(share.error());
                if (share->persona != request.scope.persona) {
                    return fail_tx(err("memory.permission_denied",
                                       "persona outside share grant boundary"));
                }
                cross_share = *share;
            }
        }

        // Enumerate persona sessions inside the same snapshot when the explicit
        // cross-session pool is requested. Bound sessions to fail closed rather than
        // silently dropping older sessions.
        if (request.include_persona_sessions) {
            Params session_params;
            session_params.add_id(request.scope.tenant);
            session_params.add_id(request.scope.world);
            session_params.add_id(request.scope.owner);
            session_params.add_id(request.scope.persona);
            session_params.add_u64(
                static_cast<std::uint64_t>(max_scoped_memory_persona_sessions) + 1);
            auto session_rows = execute(lease->conn,
                "SELECT session_id FROM oly_cell.memory_scopes WHERE tenant_id = $1 "
                "AND world_id = $2 AND owner_id = $3 AND persona_id = $4 "
                "ORDER BY session_id ASC LIMIT $5",
                session_params);
            if (!session_rows) return fail_tx(session_rows.error());
            const int session_count = PQntuples(session_rows->get());
            if (session_count >
                static_cast<int>(max_scoped_memory_persona_sessions)) {
                return fail_tx(err("memory.visibility_limit_exceeded",
                                   "persona session count exceeds recall visibility bound"));
            }
            std::vector<SessionId> ordered;
            ordered.reserve(static_cast<std::size_t>(session_count));
            for (int i = 0; i < session_count; ++i) {
                auto sid = id_at<SessionId>(session_rows->get(), i, 0);
                if (!sid) return fail_tx(err("memory.storage_corrupt",
                                             "enumerated session id is invalid"));
                ordered.push_back(*sid);
            }
            auto segs = memory_visibility_segments(request, ordered);
            if (!segs) return fail_tx(segs.error());
            eval.segments = std::move(*segs);
            eval.recall.stats.visible_scopes =
                static_cast<std::uint32_t>(eval.segments.size());
            if (eval.segments.empty()) {
                auto empty_end = execute_simple(lease->conn, "COMMIT");
                if (!empty_end) return unexpected(empty_end.error());
                return eval;
            }
        }

        if (cross_share && cross_share->session) {
            std::vector<lineage::Segment> narrowed;
            for (const auto& seg : eval.segments) {
                if (seg.session == *cross_share->session) narrowed.push_back(seg);
            }
            eval.segments = std::move(narrowed);
            eval.recall.stats.visible_scopes =
                static_cast<std::uint32_t>(eval.segments.size());
            if (eval.segments.empty()) {
                auto empty_end = execute_simple(lease->conn, "COMMIT");
                if (!empty_end) return unexpected(empty_end.error());
                return eval;
            }
        }

        // Batched scope freshness and latest retention policy lookups for all sessions
        // of (tenant, world, owner, persona): two queries total instead of three per
        // visible segment. Only segments actually evaluated apply freshness checks so
        // an unrelated sibling scope's projection never blocks exact/lineage recall.
        std::map<SessionId, ScopeFreshnessRow> freshness_map;
        {
            Params fresh_params;
            fresh_params.add_id(request.scope.tenant);
            fresh_params.add_id(request.scope.world);
            fresh_params.add_id(request.scope.owner);
            fresh_params.add_id(request.scope.persona);
            auto fresh_rows = execute(lease->conn,
                "SELECT s.session_id, s.next_watermark, m.watermark, m.index_version "
                "FROM oly_cell.memory_scopes s LEFT JOIN oly_cell.memory_index_meta m "
                "ON m.tenant_id = s.tenant_id AND m.world_id = s.world_id "
                "AND m.owner_id = s.owner_id AND m.persona_id = s.persona_id "
                "AND m.session_id = s.session_id "
                "WHERE s.tenant_id = $1 AND s.world_id = $2 AND s.owner_id = $3 "
                "AND s.persona_id = $4",
                fresh_params);
            if (!fresh_rows) return fail_tx(fresh_rows.error());
            const int n = PQntuples(fresh_rows->get());
            for (int i = 0; i < n; ++i) {
                auto sid = id_at<SessionId>(fresh_rows->get(), i, 0);
                if (!sid) return fail_tx(err("memory.storage_corrupt",
                                             "freshness session id is invalid"));
                ScopeFreshnessRow row;
                row.scope_watermark = u64_at(fresh_rows->get(), i, 1);
                row.has_meta = !null_at(fresh_rows->get(), i, 2);
                if (row.has_meta) {
                    row.meta_watermark = u64_at(fresh_rows->get(), i, 2);
                    row.index_version =
                        static_cast<std::uint32_t>(i64_at(fresh_rows->get(), i, 3));
                }
                freshness_map.insert_or_assign(*sid, row);
            }
        }
        std::map<SessionId, std::int64_t> retention_map;
        {
            Params ret_params;
            ret_params.add_id(request.scope.tenant);
            ret_params.add_id(request.scope.world);
            ret_params.add_id(request.scope.owner);
            ret_params.add_id(request.scope.persona);
            auto ret_rows = execute(lease->conn,
                "SELECT DISTINCT ON (session_id) session_id, retention_ms "
                "FROM oly_cell.memory_scope_retention_policies "
                "WHERE tenant_id = $1 AND world_id = $2 AND owner_id = $3 "
                "AND persona_id = $4 ORDER BY session_id ASC, revision DESC",
                ret_params);
            if (!ret_rows) return fail_tx(ret_rows.error());
            const int n = PQntuples(ret_rows->get());
            for (int i = 0; i < n; ++i) {
                auto sid = id_at<SessionId>(ret_rows->get(), i, 0);
                if (!sid) return fail_tx(err("memory.storage_corrupt",
                                             "retention policy session id is invalid"));
                retention_map.insert_or_assign(*sid, i64_at(ret_rows->get(), i, 1));
            }
        }

        std::uint32_t index_version = memory_index_version;
        std::uint64_t max_watermark = 0;
        for (const auto& segment : eval.segments) {
            std::uint64_t segment_watermark = 0;
            std::uint32_t segment_index_version = memory_index_version;
            const auto fresh_it = freshness_map.find(segment.session);
            if (fresh_it != freshness_map.end()) {
                const ScopeFreshnessRow& row = fresh_it->second;
                if (!row.has_meta) {
                    return fail_tx(err("memory.index_stale",
                                       "projection metadata is missing"));
                }
                if (row.meta_watermark != row.scope_watermark) {
                    return fail_tx(err("memory.index_stale",
                                       "projection watermark is stale"));
                }
                segment_watermark = row.scope_watermark;
                segment_index_version = row.index_version;
            }
            max_watermark = std::max(max_watermark, segment_watermark);
            index_version = std::max(index_version, segment_index_version);
        }

        struct LaneOut {
            std::vector<MemoryRecordView> views;
            std::vector<std::vector<double>> vectors;
            bool truncated{false};
        };
        const auto fetch_lane = [&](const std::vector<std::string>& lane_terms,
                                    std::uint32_t limit,
                                    const MemoryEmbeddingProfile* vprof) -> Result<LaneOut> {
            LaneOut out;
            std::vector<LaneOut> per_seg;
            for (const auto& segment : eval.segments) {
                MemoryScope scope = request.scope;
                scope.session = segment.session;
                std::int64_t retention_ms = 0;
                const auto ret_it = retention_map.find(segment.session);
                if (ret_it != retention_map.end()) retention_ms = ret_it->second;
                Params params;
                const std::uint32_t row_limit = limit + 1;
                const std::string sql = candidate_sql(
                    params, scope, segment, request, lane_terms, row_limit,
                    retention_ms, retention_now, vprof);
                auto rows = execute(lease->conn, sql, params);
                if (!rows) return unexpected(rows.error());
                const int count = PQntuples(rows->get());
                const int used = std::min<int>(count, static_cast<int>(limit));
                if (count > used) out.truncated = true;
                LaneOut seg_out;
                for (int row = 0; row < used; ++row) {
                    auto view = candidate_view(rows->get(), row, request.scope);
                    if (!view) return unexpected(view.error());
                    if (request.kind && view->revision.kind != *request.kind) {
                        return unexpected(err("memory.storage_corrupt",
                                              "candidate kind disagrees with filter"));
                    }
                    if (vprof != nullptr) {
                        const auto raw_vec = bytea_at(rows->get(), row, 28);
                        auto vals = unpack_embedding_f32_le(raw_vec);
                        if (!vals || vals->size() != vprof->dimensions) {
                            return unexpected(err("memory.storage_corrupt",
                                                  "stored embedding vector length invalid"));
                        }
                        seg_out.vectors.push_back(std::move(*vals));
                    }
                    seg_out.views.push_back(std::move(*view));
                }
                per_seg.push_back(std::move(seg_out));
            }
            // Flatten segment order preserving per-segment pre-limit then global order.
            for (auto& so : per_seg) {
                for (std::size_t k = 0; k < so.views.size(); ++k) {
                    out.views.push_back(std::move(so.views[k]));
                    if (vprof != nullptr) out.vectors.push_back(std::move(so.vectors[k]));
                }
            }
            const auto cmp_views = [](const MemoryRecordView& a, const MemoryRecordView& b) {
                if (a.revision.observed_at_ms != b.revision.observed_at_ms) {
                    return a.revision.observed_at_ms > b.revision.observed_at_ms;
                }
                if (a.memory != b.memory) return a.memory < b.memory;
                return a.scope.session < b.scope.session;
            };
            if (out.views.size() > limit) {
                if (vprof != nullptr) {
                    std::vector<std::size_t> order(out.views.size());
                    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
                    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
                        return cmp_views(out.views[a], out.views[b]);
                    });
                    std::vector<MemoryRecordView> v2(limit);
                    std::vector<std::vector<double>> e2(limit);
                    for (std::size_t i = 0; i < limit; ++i) {
                        v2[i] = std::move(out.views[order[i]]);
                        e2[i] = std::move(out.vectors[order[i]]);
                    }
                    out.views = std::move(v2);
                    out.vectors = std::move(e2);
                } else {
                    std::sort(out.views.begin(), out.views.end(), cmp_views);
                    out.views.resize(limit);
                }
                out.truncated = true;
            }
            return out;
        };

        if (request.mode == MemoryRecallMode::lexical) {
            auto lane = fetch_lane(eval.terms, request.candidate_limit, nullptr);
            if (!lane) return fail_tx(lane.error());
            auto ended = execute_simple(lease->conn, "COMMIT");
            if (!ended) return unexpected(ended.error());
            const auto& candidates = lane->views;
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
                hit.kind = candidate.revision.kind;
                hits.push_back(std::move(hit));
            }
            std::sort(hits.begin(), hits.end(), memory_hit_rank_before);
            if (hits.size() > request.limit) hits.resize(request.limit);
            eval.recall.hits = std::move(hits);
            eval.recall.stats.index_version = index_version;
            eval.recall.stats.watermark = max_watermark;
            eval.recall.stats.candidates_considered = candidates.size();
            eval.recall.stats.truncated = lane->truncated;
            return eval;
        }

        // Vector or hybrid mode: compute coverage from journal + heads in same snapshot.
        std::uint64_t total_active = 0;
        std::uint64_t missing_active = 0;
        {
            Params cp;
            cp.add_id(request.scope.tenant);
            cp.add_id(request.scope.world);
            cp.add_id(request.scope.owner);
            cp.add_id(request.scope.persona);
            cp.add(vec_query->first.model_id);
            cp.add(vec_query->first.model_version);
            std::string in_list;
            for (std::size_t i = 0; i < eval.segments.size(); ++i) {
                if (!in_list.empty()) in_list.push_back(',');
                const std::size_t slot = cp.size() + 1;
                cp.add_id(eval.segments[i].session);
                in_list += "$" + std::to_string(slot);
            }
            const std::string cov_sql =
                "SELECT COUNT(*), COUNT(*) FILTER (WHERE j.memory_id IS NULL) "
                "FROM oly_cell.memory_search_docs d "
                "JOIN oly_cell.memory_heads h ON h.tenant_id = d.tenant_id "
                "AND h.world_id = d.world_id AND h.owner_id = d.owner_id "
                "AND h.persona_id = d.persona_id AND h.session_id = d.session_id "
                "AND h.memory_id = d.memory_id "
                "AND h.latest_revision = d.candidate_revision "
                "AND h.latest_overlay_revision = d.overlay_revision "
                "LEFT JOIN oly_cell.memory_embedding_records j "
                "ON j.tenant_id = d.tenant_id AND j.world_id = d.world_id "
                "AND j.owner_id = d.owner_id AND j.persona_id = d.persona_id "
                "AND j.session_id = d.session_id AND j.memory_id = d.memory_id "
                "AND j.candidate_revision = d.candidate_revision "
                "AND j.overlay_revision = d.overlay_revision "
                "AND j.model_id = $5 AND j.model_version = $6 "
                "WHERE d.tenant_id = $1 AND d.world_id = $2 AND d.owner_id = $3 "
                "AND d.persona_id = $4 AND d.state = 'active' "
                "AND h.effective_state = 'active' AND d.session_id IN (" + in_list + ") "
                "AND NOT EXISTS (SELECT 1 FROM oly_cell.memory_forgets f "
                "WHERE f.tenant_id = d.tenant_id AND f.world_id = d.world_id "
                "AND f.owner_id = d.owner_id AND f.persona_id = d.persona_id "
                "AND f.session_id = d.session_id AND f.memory_id = d.memory_id)";
            auto cov_rows = execute(lease->conn, cov_sql, cp, "embedding.coverage");
            if (!cov_rows || PQntuples(cov_rows->get()) != 1) {
                return fail_tx(cov_rows ? err("memory.storage_corrupt", "coverage row missing")
                                        : cov_rows.error());
            }
            total_active = u64_at(cov_rows->get(), 0, 0);
            missing_active = u64_at(cov_rows->get(), 0, 1);
        }

        std::vector<std::string> empty_terms;
        std::vector<MemoryRecordView> lex_views;
        bool lane_truncated = false;
        if (request.mode == MemoryRecallMode::hybrid) {
            auto lex_lane = fetch_lane(eval.terms, request.candidate_limit, nullptr);
            if (!lex_lane) return fail_tx(lex_lane.error());
            lex_views = std::move(lex_lane->views);
            lane_truncated = lane_truncated || lex_lane->truncated;
        }
        auto vec_lane = fetch_lane(empty_terms, request.vector_candidate_limit,
                                   &vec_query->first);
        if (!vec_lane) return fail_tx(vec_lane.error());
        lane_truncated = lane_truncated || vec_lane->truncated;
        auto ended = execute_simple(lease->conn, "COMMIT");
        if (!ended) return unexpected(ended.error());

        auto& stats = eval.recall.stats;
        stats.vector_uncovered_docs = missing_active;
        stats.vector_coverage_q16 =
            total_active == 0
                ? 65536u
                : static_cast<std::uint32_t>(
                      ((total_active - missing_active) * 65536ull + total_active / 2) /
                      total_active);
        if (request.vector_consistency == MemoryVectorConsistency::strict &&
            stats.vector_uncovered_docs > 0) {
            return unexpected(err("memory.vector_index_stale",
                                  "vector embeddings incomplete in visible scopes"));
        }
        std::vector<std::pair<MemoryRecordView, std::vector<double>>> vec_pairs;
        vec_pairs.reserve(vec_lane->views.size());
        for (std::size_t i = 0; i < vec_lane->views.size(); ++i) {
            vec_pairs.emplace_back(std::move(vec_lane->views[i]),
                                   std::move(vec_lane->vectors[i]));
        }
        auto fused = fuse_memory_vector_lanes(lex_views, vec_pairs, vec_query->second, request);
        if (!fused) return unexpected(fused.error());
        stats.index_version = index_version;
        stats.watermark = max_watermark;
        stats.candidates_considered = fused->size();
        stats.truncated = lane_truncated || fused->size() > request.limit;
        if (fused->size() > request.limit) fused->resize(request.limit);
        eval.recall.hits = std::move(*fused);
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
    PGconn* first = impl->open_connection();
    if (!first) {
        return unexpected(err("memory.storage_unavailable",
                              "cannot open PostgreSQL connection"));
    }
    impl->pool.adopt_first(first);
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

Result<memory::MemoryListPage> PostgresMemoryStore::list(
    const memory::MemoryListRequest& request) {
    return impl_->list(request);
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

Result<memory::MemoryShareResult> PostgresMemoryStore::issue_share(
    const memory::MemoryShareIssueRequest& request) {
    return impl_->issue_share(request);
}

Result<memory::MemoryShareResult> PostgresMemoryStore::revoke_share(
    const memory::MemoryShareRevokeRequest& request) {
    return impl_->revoke_share(request);
}

Result<memory::MemoryShareGrant> PostgresMemoryStore::get_share(
    const memory::MemoryShareGetRequest& request) {
    return impl_->get_share(request);
}

Result<memory::MemorySharePage> PostgresMemoryStore::list_shares(
    const memory::MemoryShareListRequest& request) {
    return impl_->list_shares(request);
}

Result<std::vector<memory::MemoryEmbeddingSample>> PostgresMemoryStore::list_pending_embeddings(
    const memory::MemoryEmbeddingPendingQuery& query) {
    return impl_->list_pending_embeddings(query);
}

Result<memory::MemoryEmbeddingRecordResult> PostgresMemoryStore::record_embeddings(
    const std::vector<memory::MemoryEmbeddingRecord>& records) {
    return impl_->record_embeddings(records);
}

void PostgresMemoryStore::set_embedding_provider(
    std::shared_ptr<const memory::MemoryEmbeddingProvider> provider) {
    impl_->set_embedding_provider(std::move(provider));
}

Result<memory::MemoryContextView> PostgresMemoryStore::materialize_memory_context(
    const memory::MemoryContextPinRequest& request) {
    return impl_->materialize_memory_context(request);
}

Result<memory::MemoryContextView> PostgresMemoryStore::get_memory_context(
    const memory::GetMemoryContextRequest& request) {
    return impl_->get_memory_context(request);
}

Result<std::uint32_t> PostgresMemoryStore::gc_expired_memory_contexts(
    const cell::TenantId& tenant, std::uint32_t limit) {
    return impl_->gc_expired_memory_contexts(tenant, limit);
}

} // namespace oly::memory_pg
