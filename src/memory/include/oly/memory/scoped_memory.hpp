// OLY · memory: F3 explicit scoped memory domain types, versioned candidate revisions,
// independent overlay revisions, legacy fingerprint bindings, and deterministic
// structured/temporal/lineage-aware retrieval contracts.
//
// Authority is split into immutable candidate revisions and immutable overlay history;
// content hashes and legacy fingerprints never serve as the stable identity. Pure
// evaluation and scoring are exported so the in-memory reference store and the
// PostgreSQL adapter share one deterministic implementation.
#pragma once

#include "oly/cell/command_identity.hpp"
#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/lineage/lineage.hpp"
#include "oly/world/world.hpp"

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace oly::memory {

// The stable memory identity lives in the shared strong-typed ID namespace; expose it
// here for callers that already operate inside oly::memory.
using oly::MemoryId;

inline constexpr const char* memory_revision_put_action = "memory.revision.put";
inline constexpr const char* memory_review_action = "memory.review";
inline constexpr const char* memory_legacy_bind_action = "memory.legacy.bind";
inline constexpr const char* memory_retention_set_action = "memory.retention.set";
inline constexpr const char* memory_forget_action = "memory.forget";
inline constexpr const char* memory_share_issue_action = "memory.share.issue";
inline constexpr const char* memory_share_revoke_action = "memory.share.revoke";

// Cross-owner read capability bits (never world permissions, never write):
// bit0 read = get/list; bit1 recall = recall/explain.
inline constexpr std::uint64_t memory_share_perm_read = 1ull;
inline constexpr std::uint64_t memory_share_perm_recall = 2ull;
inline constexpr std::uint64_t memory_share_all_permissions =
    memory_share_perm_read | memory_share_perm_recall;
inline constexpr std::uint32_t default_memory_share_list_limit = 64;
inline constexpr std::uint32_t max_memory_share_list_limit = 256;

struct TagMemoryShare {};
using MemoryShareId = UlidId<TagMemoryShare>;

inline constexpr std::int64_t min_scoped_memory_retention_ms = 100;
inline constexpr std::int64_t max_scoped_memory_retention_ms =
    10ll * 365 * 24 * 3600 * 1000;
inline constexpr std::size_t max_scoped_memory_forget_reason_bytes = 200;

inline constexpr std::uint32_t memory_index_version = 1;
inline constexpr std::size_t max_scoped_memory_content = 65536;
inline constexpr std::size_t max_scoped_memory_query = 4096;
inline constexpr std::size_t max_scoped_memory_lexicon_version = 32;
inline constexpr std::size_t max_scoped_memory_subject = 256;
inline constexpr std::size_t max_scoped_memory_predicate = 64;
inline constexpr std::size_t max_scoped_memory_object = 1024;
inline constexpr std::size_t max_scoped_memory_inducer_version = 64;
inline constexpr std::int64_t max_scoped_memory_decay_half_life_ms =
    10ll * 365 * 24 * 3600 * 1000;
inline constexpr std::int64_t default_scoped_memory_recency_window_ms =
    30ll * 24 * 3600 * 1000;
inline constexpr std::uint32_t max_scoped_memory_result_limit = 64;
inline constexpr std::uint32_t max_scoped_memory_candidate_limit = 1024;
// Maximum distinct sessions a single include_persona_sessions recall may span; beyond
// this the query fails closed with memory.visibility_limit_exceeded rather than
// silently returning a partial persona pool.
inline constexpr std::uint32_t max_scoped_memory_persona_sessions = 64;
// Bounded scope enumeration page sizes (same 64-row ceiling as recall so a page can
// never carry more content than one recall response).
inline constexpr std::uint32_t default_scoped_memory_list_limit = 32;
inline constexpr std::uint32_t max_scoped_memory_list_limit = 64;

inline constexpr std::uint32_t memory_weight_lexical_q16 = 19661;
inline constexpr std::uint32_t memory_weight_importance_q16 = 26214;
inline constexpr std::uint32_t memory_weight_recency_q16 = 6554;
inline constexpr std::uint32_t memory_weight_confidence_q16 = 6554;
inline constexpr std::uint32_t memory_weight_structure_q16 = 6553;
static_assert(memory_weight_lexical_q16 + memory_weight_importance_q16 +
                      memory_weight_recency_q16 + memory_weight_confidence_q16 +
                      memory_weight_structure_q16 ==
                  65536);

// Explicit owner/privacy scope. owner is the authenticated interacting subject;
// persona is the interaction target; session is the provenance/viewer branch point.
struct MemoryScope {
    cell::TenantId tenant;
    world::WorldId world;
    PrincipalId owner;
    PrincipalId persona;
    SessionId session;

    friend bool operator==(const MemoryScope&, const MemoryScope&) = default;
    friend auto operator<=>(const MemoryScope&, const MemoryScope&) = default;
};

struct MemoryScopeHash {
    std::size_t operator()(const MemoryScope& scope) const noexcept;
};

enum class MemoryKind : std::uint8_t { fact = 1, summary = 2, episode = 3 };
const char* memory_kind_name(MemoryKind kind) noexcept;

// Retrieval algebra lane selection. lexical is the default and keeps the original
// five-signal formula byte-identical; hybrid fuses lexical and dense vector lanes via
// integer Q16.16 RRF and a deterministic rerank blend; vector ranks purely by cosine.
enum class MemoryRecallMode : std::uint8_t { lexical = 1, hybrid = 2, vector = 3 };
const char* memory_recall_mode_name(MemoryRecallMode mode) noexcept;
std::optional<MemoryRecallMode> memory_recall_mode_from_name(std::string_view name) noexcept;

enum class MemoryVectorConsistency : std::uint8_t { best_effort = 1, strict = 2 };
const char* memory_vector_consistency_name(MemoryVectorConsistency value) noexcept;
std::optional<MemoryVectorConsistency> memory_vector_consistency_from_name(
    std::string_view name) noexcept;

// Versioned embedding model identity; dimension count is fixed per profile.
struct MemoryEmbeddingProfile {
    std::string model_id;
    std::string model_version{"v1"};
    std::uint32_t dimensions{256};

    friend bool operator==(const MemoryEmbeddingProfile&, const MemoryEmbeddingProfile&) =
        default;
};

inline constexpr std::uint32_t default_memory_rrf_k = 60;
inline constexpr std::uint32_t min_memory_embedding_dimensions = 8;
inline constexpr std::uint32_t max_memory_embedding_dimensions = 4096;
// Rerank v1 hybrid blend weights (sum to 65536): RRF prior, dense cosine, base 5-signal.
inline constexpr std::uint32_t memory_rerank_w_rrf_q16 = 32768;
inline constexpr std::uint32_t memory_rerank_w_vector_q16 = 16384;
inline constexpr std::uint32_t memory_rerank_w_base_q16 = 16384;
static_assert(memory_rerank_w_rrf_q16 + memory_rerank_w_vector_q16 +
                      memory_rerank_w_base_q16 ==
                  65536);
enum class MemoryObjectType : std::uint8_t { entity = 1, literal = 2, time = 3 };

// Versioned structured payload. lexicon_version binds the predicate vocabulary;
// v1 explicitly permits unknown predicates as future-compatible facts.
struct MemoryStructure {
    std::string lexicon_version{"v1"};
    std::string subject;
    std::string predicate;
    std::string object;
    MemoryObjectType object_type{MemoryObjectType::literal};

    friend bool operator==(const MemoryStructure&, const MemoryStructure&) = default;
};

enum class MemoryOverlayOp : std::uint8_t {
    Accept = 1,
    Edit = 2,
    Merge = 3,
    Delete = 4,
    PinImportance = 5,
    Restore = 6,
};

const char* memory_overlay_op_name(MemoryOverlayOp op) noexcept;
std::optional<MemoryOverlayOp> memory_overlay_op_from_name(std::string_view name) noexcept;

enum class MemoryEffectiveState : std::uint8_t { active = 1, deleted = 2, merged = 3 };
const char* memory_effective_state_name(MemoryEffectiveState state) noexcept;

// Read-time retention classification computed from the authoritative forget
// marker and the latest scope retention policy. It never mutates folded state.
enum class MemoryRetentionState : std::uint8_t {
    retained = 1,
    expired = 2,
    forgotten = 3,
};
const char* memory_retention_state_name(MemoryRetentionState state) noexcept;

// Folded overlay state at a head; every overlay op appends a new revision history
// row and records the candidate revision it was based on.
struct MemoryOverlayState {
    std::uint64_t revision{};
    std::uint64_t base_candidate_revision{};
    MemoryOverlayOp last_op{MemoryOverlayOp::Accept};
    std::optional<std::string> edited_content;
    bool deleted{false};
    std::optional<MemoryId> merge_target;
    std::optional<double> importance;

    friend bool operator==(const MemoryOverlayState&, const MemoryOverlayState&) = default;
};

MemoryEffectiveState effective_memory_state(const MemoryOverlayState& overlay) noexcept;

struct MemoryRevisionInput {
    MemoryKind kind{MemoryKind::fact};
    std::string content;
    std::optional<MemoryStructure> structure;
    std::int64_t valid_from_ms{0};
    std::optional<std::int64_t> valid_to_ms;
    std::int64_t observed_at_ms{0};
    double confidence{1.0};
    double importance{0.0};
    std::int64_t decay_half_life_ms{0};
    std::uint64_t source_seq{1};
    std::string inducer_version{"v1"};

    friend bool operator==(const MemoryRevisionInput&, const MemoryRevisionInput&) = default;
};

struct MemoryPutRevisionRequest {
    MemoryScope scope;
    MemoryId memory;
    std::uint64_t expected_revision{0};
    MemoryRevisionInput input;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct MemoryRevisionResult {
    MemoryScope scope;
    MemoryId memory;
    std::uint64_t revision{};
    std::uint64_t overlay_revision{};
    std::uint64_t overlay_base_revision{};
    MemoryOverlayState overlay;
    MemoryEffectiveState effective_state{MemoryEffectiveState::active};
    bool replayed{false};

    friend bool operator==(const MemoryRevisionResult&, const MemoryRevisionResult&) = default;
};

struct MemoryReviewRequest {
    MemoryScope scope;
    MemoryId memory;
    std::uint64_t expected_candidate_revision{};
    std::uint64_t expected_overlay_revision{};
    MemoryOverlayOp op{MemoryOverlayOp::Accept};
    std::string content;
    double importance{0.0};
    MemoryId merge_target;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct MemoryReviewResult {
    MemoryScope scope;
    MemoryId memory;
    std::uint64_t candidate_revision{};
    std::uint64_t overlay_revision{};
    std::uint64_t overlay_base_revision{};
    MemoryOverlayState overlay;
    MemoryEffectiveState effective_state{MemoryEffectiveState::active};
    bool replayed{false};

    friend bool operator==(const MemoryReviewResult&, const MemoryReviewResult&) = default;
};

struct MemoryLegacyBindRequest {
    MemoryScope scope;
    ContentId legacy_fingerprint;
    MemoryId memory;
    std::uint64_t candidate_revision{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct MemoryLegacyResolveRequest {
    MemoryScope scope;
    ContentId legacy_fingerprint;
};

struct MemoryLegacyBindingResult {
    MemoryScope scope;
    ContentId legacy_fingerprint;
    MemoryId memory;
    std::uint64_t candidate_revision{};
    bool replayed{false};

    friend bool operator==(const MemoryLegacyBindingResult&,
                           const MemoryLegacyBindingResult&) = default;
};

// Cross-owner read access on domain read requests: requester is the authenticated
// caller (nil keeps legacy store callers as scope.owner); scope.owner is the data
// owner being addressed. When requester != scope.owner an explicit share_grant handle
// is required and verified inside the same database snapshot against live clock.
struct MemoryGetRequest {
    MemoryScope scope;
    MemoryId memory;
    PrincipalId requester{};
    std::optional<MemoryShareId> share_grant;
};

// Append-only scope retention policy revision. A zero revision is the implicit
// default (retention_ms = 0, expiry disabled) and is never materialized.
struct MemorySetRetentionRequest {
    MemoryScope scope;
    std::int64_t retention_ms{0};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct MemoryRetentionPolicyView {
    MemoryScope scope;
    std::uint64_t revision{};
    std::int64_t retention_ms{0};
    PrincipalId updated_by;
    CommandId command;
    std::int64_t updated_at_ms{};

    friend bool operator==(const MemoryRetentionPolicyView&,
                           const MemoryRetentionPolicyView&) = default;
};

struct MemoryRetentionResult {
    MemoryRetentionPolicyView policy;
    bool replayed{false};

    friend bool operator==(const MemoryRetentionResult&, const MemoryRetentionResult&) = default;
};

// Irreversible terminal forget marker for one memory. The authority rows stay as
// audit evidence without disclosure through ordinary recall; no later write or
// restore can revive the memory.
struct MemoryForgetRequest {
    MemoryScope scope;
    MemoryId memory;
    std::string reason;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct MemoryForgetView {
    MemoryScope scope;
    MemoryId memory;
    std::string reason;
    PrincipalId actor;
    CommandId command;
    std::int64_t forgotten_at_ms{};

    friend bool operator==(const MemoryForgetView&, const MemoryForgetView&) = default;
};

struct MemoryForgetResult {
    MemoryForgetView forget;
    bool replayed{false};

    friend bool operator==(const MemoryForgetResult&, const MemoryForgetResult&) = default;
};

// Dedicated cross-owner read capability model. grantor is always the authenticated
// issuing principal; grantee is the only principal that may use the grant; grants are
// non-delegable and read-only. session == nullopt covers every session of persona.
enum class MemoryShareState : std::uint8_t { active = 1, expired = 2, revoked = 3, all = 4 };
const char* memory_share_state_name(MemoryShareState state) noexcept;
std::optional<MemoryShareState> memory_share_state_from_name(std::string_view name) noexcept;

enum class MemoryShareDirection : std::uint8_t { issued = 1, received = 2 };

struct MemoryShareGrant {
    cell::TenantId tenant;
    world::WorldId world;
    MemoryShareId grant;
    PrincipalId grantor;
    PrincipalId grantee;
    PrincipalId persona;
    std::optional<SessionId> session;
    std::uint64_t permissions{memory_share_perm_read};
    std::int64_t issued_at_ms{};
    std::optional<std::int64_t> expires_at_ms;
    std::optional<std::int64_t> revoked_at_ms;
    CommandId issue_command;
    std::optional<CommandId> revoke_command;

    friend bool operator==(const MemoryShareGrant&, const MemoryShareGrant&) = default;
};

struct MemoryShareIssueRequest {
    cell::TenantId tenant;
    world::WorldId world;
    PrincipalId grantor;
    PrincipalId grantee;
    PrincipalId persona;
    std::optional<SessionId> session;
    std::uint64_t permissions{memory_share_perm_read};
    std::optional<std::int64_t> expires_at_ms;
    MemoryShareId grant_id;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct MemoryShareRevokeRequest {
    cell::TenantId tenant;
    world::WorldId world;
    MemoryShareId grant;
    PrincipalId grantor;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct MemoryShareResult {
    MemoryShareGrant grant;
    bool replayed{false};

    friend bool operator==(const MemoryShareResult&, const MemoryShareResult&) = default;
};

struct MemoryShareGetRequest {
    cell::TenantId tenant;
    world::WorldId world;
    MemoryShareId grant;
    PrincipalId requester;
};

struct MemoryShareListRequest {
    cell::TenantId tenant;
    world::WorldId world;
    PrincipalId requester;
    MemoryShareDirection direction{MemoryShareDirection::issued};
    MemoryShareState state{MemoryShareState::active};
    std::uint32_t limit{default_memory_share_list_limit};
    std::optional<MemoryShareId> after_grant;
    std::optional<PrincipalId> counterparty;
};

struct MemorySharePage {
    std::vector<MemoryShareGrant> grants;
    bool truncated{false};
};

struct MemoryRecordView {
    MemoryScope scope;
    MemoryId memory;
    std::uint64_t candidate_revision{};
    MemoryRevisionInput revision;
    MemoryOverlayState overlay;
    MemoryEffectiveState effective_state{MemoryEffectiveState::active};
    std::string effective_content;
    // Overlay importance if pinned, otherwise candidate importance (pre-decay).
    double effective_importance{};
    bool reviewed{false};
    // Forget wins over expiry; policy expiry is evaluated against database time.
    MemoryRetentionState retention_state{MemoryRetentionState::retained};

    friend bool operator==(const MemoryRecordView&, const MemoryRecordView&) = default;
};

// Scope selector for memory listing. tenant/world/owner are mandatory and owner is
// always the authenticated caller; optional persona/session narrow the listing, while
// nullopt widens it to every caller-owned scope in that world. Constructing from an
// exact MemoryScope preserves the legacy exact-scope listing semantics.
struct MemoryListScope {
    cell::TenantId tenant;
    world::WorldId world;
    PrincipalId owner;
    std::optional<PrincipalId> persona;
    std::optional<SessionId> session;

    MemoryListScope() = default;
    MemoryListScope(cell::TenantId t, world::WorldId w, PrincipalId o)
        : tenant(t), world(w), owner(o) {}
    MemoryListScope(const MemoryScope& exact)
        : tenant(exact.tenant), world(exact.world), owner(exact.owner),
          persona(exact.persona), session(exact.session) {}
    friend bool operator==(const MemoryListScope&, const MemoryListScope&) = default;
};

inline bool operator==(const MemoryScope& lhs, const MemoryListScope& rhs) {
    return lhs.tenant == rhs.tenant && lhs.world == rhs.world &&
           lhs.owner == rhs.owner &&
           (!rhs.persona || lhs.persona == *rhs.persona) &&
           (!rhs.session || lhs.session == *rhs.session);
}
inline bool operator==(const MemoryListScope& lhs, const MemoryScope& rhs) {
    return rhs == lhs;
}

// Bounded memory enumeration for operator/review read faces within one owner's
// (tenant, world, owner) boundary. Optional persona/session filters narrow scope;
// rows are ordered by (persona_id, session_id, memory_id) ascending. Keyset cursor is
// (after_persona, after_session, after_memory) all together; after_memory alone remains
// valid only when both persona and session filters are exact. Filters default to the
// live recallable set (active overlay state + retained) and can be widened to any
// overlay state or retention class; a nullopt filter means "any".
struct MemoryListRequest {
    MemoryListScope scope;
    std::optional<MemoryKind> kind;
    std::optional<MemoryEffectiveState> effective_state{MemoryEffectiveState::active};
    std::optional<MemoryRetentionState> retention_state{MemoryRetentionState::retained};
    std::uint32_t limit{default_scoped_memory_list_limit};
    std::optional<PrincipalId> after_persona;
    std::optional<SessionId> after_session;
    std::optional<MemoryId> after_memory;
    PrincipalId requester{};
    std::optional<MemoryShareId> share_grant;
};

struct MemoryListPage {
    std::vector<MemoryRecordView> memories;
    bool truncated{false};
};

struct MemoryRecallRequest {
    MemoryScope scope;
    std::string query;
    std::optional<std::string> subject;
    std::optional<std::string> predicate;
    std::optional<std::string> object;
    std::optional<std::int64_t> valid_at_ms;
    std::optional<std::int64_t> as_of_ms;
    std::int64_t reference_time_ms{0};
    std::int64_t recency_window_ms{default_scoped_memory_recency_window_ms};
    std::uint32_t limit{10};
    std::uint32_t candidate_limit{256};
    // Explicit F5 ancestor-visibility switch. It is only satisfied by a resolved
    // `lineage` graph for this scope's session; the domain never dereferences storage and
    // a request that sets it without a lineage keeps F3's exact-session visibility.
    bool include_ancestors{false};
    const lineage::Lineage* lineage{nullptr};
    // Optional hard kind filter applied before scoring and candidate_limit.
    std::optional<MemoryKind> kind;
    // Explicit opt-in recall across every session of the same (tenant, world, owner,
    // persona) privacy boundary. Never crosses owner/persona; mutually exclusive with
    // include_ancestors/lineage so fork-cutoff segments and flat session pools are never
    // mixed. Scope.session still names a valid non-nil session for scope identity.
    bool include_persona_sessions{false};
    // Authenticated requester for cross-owner reads (nil defaults to scope.owner).
    // scope.owner is always the data owner being queried.
    PrincipalId requester{};
    std::optional<MemoryShareId> share_grant;
    // Vector/hybrid retrieval options (mode=lexical keeps all of these inert).
    MemoryRecallMode mode{MemoryRecallMode::lexical};
    MemoryVectorConsistency vector_consistency{MemoryVectorConsistency::best_effort};
    std::optional<MemoryEmbeddingProfile> embedding_profile;
    // Optional precomputed query vector (avoids provider call when supplied).
    std::optional<std::vector<double>> query_embedding;
    std::uint32_t rrf_k{default_memory_rrf_k};
    std::uint32_t vector_candidate_limit{256};
    std::uint32_t lexical_weight_q16{32768};
};

struct MemoryTermFrequency {
    std::string term;
    std::int32_t tf{1};
    friend bool operator==(const MemoryTermFrequency&, const MemoryTermFrequency&) = default;
};

struct MemoryScoreBreakdown {
    std::uint32_t lexical_q16{};
    // Effective importance after candidate decay or overlay pin override.
    std::uint32_t importance_q16{};
    std::uint32_t decay_factor_q16{65536};
    std::uint32_t recency_q16{};
    std::uint32_t confidence_q16{};
    std::uint32_t structure_q16{};
    std::uint32_t total_q16{};
    std::vector<std::string> matched_terms;
    // Vector/hybrid fields (all zero/default in pure lexical mode; base_total_q16 always
    // equals the original five-signal total).
    std::uint32_t base_total_q16{};
    std::uint32_t vector_q16{};
    std::int32_t lexical_rank{};
    std::int32_t vector_rank{};
    std::uint32_t rrf_q16{};

    friend bool operator==(const MemoryScoreBreakdown&, const MemoryScoreBreakdown&) = default;
};

struct MemoryHit {
    MemoryScope scope;
    MemoryId memory;
    std::uint64_t candidate_revision{};
    std::uint64_t overlay_revision{};
    std::uint64_t overlay_base_revision{};
    std::string content;
    double effective_importance{};
    MemoryEffectiveState state{MemoryEffectiveState::active};
    bool reviewed{false};
    MemoryScoreBreakdown score;
    MemoryKind kind{MemoryKind::fact};

    friend bool operator==(const MemoryHit&, const MemoryHit&) = default;
};

struct MemoryQueryStats {
    std::uint32_t index_version{memory_index_version};
    std::uint64_t watermark{};
    std::uint64_t projection_lag{};
    std::uint32_t visible_scopes{};
    std::uint32_t query_terms{};
    std::uint64_t candidates_considered{};
    std::uint64_t rejected_scope{};
    std::uint64_t rejected_lineage{};
    std::uint64_t rejected_hidden{};
    std::uint64_t rejected_temporal{};
    std::uint64_t rejected_structure{};
    std::uint64_t rejected_retention{};
    bool truncated{false};
    std::uint64_t rejected_kind{};
    std::uint32_t vector_coverage_q16{65536};
    std::uint64_t vector_uncovered_docs{};

    friend bool operator==(const MemoryQueryStats&, const MemoryQueryStats&) = default;
};

struct MemoryRecallResult {
    std::vector<MemoryHit> hits;
    MemoryQueryStats stats;

    friend bool operator==(const MemoryRecallResult&, const MemoryRecallResult&) = default;
};

struct MemoryExplainResult {
    MemoryRecallResult recall;
    std::vector<std::string> query_terms;
    std::vector<lineage::Segment> visibility;
    std::uint32_t candidate_limit{};

    friend bool operator==(const MemoryExplainResult&, const MemoryExplainResult&) = default;
};

struct MemoryRebuildResult {
    MemoryScope scope;
    std::uint64_t rebuilt_records{};
    std::uint64_t active_docs{};
    std::uint64_t watermark{};

    friend bool operator==(const MemoryRebuildResult&, const MemoryRebuildResult&) = default;
};

struct MemoryIndexStats {
    std::uint32_t index_version{memory_index_version};
    std::uint64_t watermark{};
    std::uint64_t active_docs{};
    std::uint64_t last_update_changed_records{};
    std::uint64_t last_update_terms_added{};
    std::uint64_t last_update_terms_removed{};
    std::uint64_t last_rebuild_records{};

    friend bool operator==(const MemoryIndexStats&, const MemoryIndexStats&) = default;
};

// ── Validation, canonical digests and shared deterministic helpers ────────────

Result<void> validate_memory_scope(const MemoryScope& scope);
Result<void> validate_memory_mutation_identity(const MemoryScope& scope,
                                               const cell::CommandIdentity& identity,
                                               std::string_view expected_action);

Result<cell::RequestDigest> digest_memory_put_revision(const MemoryPutRevisionRequest& request);
Result<cell::RequestDigest> digest_memory_review(const MemoryReviewRequest& request);
Result<cell::RequestDigest> digest_memory_legacy_bind(
    const MemoryLegacyBindRequest& request);
Result<cell::RequestDigest> digest_memory_set_retention(
    const MemorySetRetentionRequest& request);
Result<cell::RequestDigest> digest_memory_forget(const MemoryForgetRequest& request);

Result<void> validate_memory_put_revision_request(const MemoryPutRevisionRequest& request);
Result<void> validate_memory_review_request(const MemoryReviewRequest& request);
Result<void> validate_memory_legacy_bind_request(const MemoryLegacyBindRequest& request);
Result<void> validate_memory_set_retention_request(
    const MemorySetRetentionRequest& request);
Result<void> validate_memory_forget_request(const MemoryForgetRequest& request);

// Deterministic control session used as the command resource stream for share
// issue/revoke commands of (tenant, world, grantor). Never an ordinary timeline
// session; domain-separated from all other derived stream IDs.
SessionId memory_share_control_session(cell::TenantId tenant, world::WorldId world,
                                       PrincipalId grantor);
MemoryShareId memory_share_derive_id(cell::TenantId tenant, world::WorldId world,
                                     PrincipalId grantor, CommandId command);
bool valid_memory_share_permissions(std::uint64_t permissions) noexcept;
// Returns effective requester (nil requester -> scope.owner) or error if cross-owner
// without an explicit non-nil share handle, or if any supplied ID is nil.
Result<PrincipalId> resolve_memory_requester(const MemoryScope& scope,
                                             PrincipalId requester,
                                             const std::optional<MemoryShareId>& share_grant);

Result<cell::RequestDigest> digest_memory_share_issue(
    const MemoryShareIssueRequest& request);
Result<cell::RequestDigest> digest_memory_share_revoke(
    const MemoryShareRevokeRequest& request);
Result<void> validate_memory_share_issue_request(
    const MemoryShareIssueRequest& request);
Result<void> validate_memory_share_revoke_request(
    const MemoryShareRevokeRequest& request);
Result<void> validate_memory_share_get_request(const MemoryShareGetRequest& request);
Result<void> validate_memory_share_list_request(const MemoryShareListRequest& request);
// Pure scope containment check of an active grant against a single memory's scope.
bool memory_share_covers_scope(const MemoryShareGrant& grant, const MemoryScope& scope,
                               std::uint64_t required_permission, std::int64_t now_ms) noexcept;
Result<void> validate_memory_recall_request(const MemoryRecallRequest& request);
Result<void> validate_memory_list_request(const MemoryListRequest& request);
Result<void> validate_memory_retention_reason(std::string_view reason);
bool valid_memory_retention_ms(std::int64_t retention_ms) noexcept;

// Deterministic read-time retention classification shared by the in-memory
// reference store and PostgreSQL. Forgotten always wins; otherwise a positive
// retention window expires a record once database/clock time has advanced by at
// least retention_ms past its latest candidate recorded_at_ms.
MemoryRetentionState compute_memory_retention_state(bool forgotten,
                                                    std::int64_t retention_ms,
                                                    std::int64_t recorded_at_ms,
                                                    std::int64_t now_ms) noexcept;

// Applies one validated overlay operation to the previous folded state.
Result<MemoryOverlayState> fold_memory_overlay(const MemoryOverlayState& current,
                                                const MemoryReviewRequest& request);

ContentId memory_content_digest(std::string_view content);

// Deterministic lexical analyzer: lowercase ASCII alphanumeric words, plus
// non-ASCII UTF-8 codepoint unigram/bigram tokens. Rejects invalid UTF-8 and
// bounds unique document terms to 128 and query terms to 64.
Result<std::vector<MemoryTermFrequency>> memory_document_terms(std::string_view text);
Result<std::vector<std::string>> memory_query_terms(std::string_view text);

// Hard visibility segments. With lineage==nullptr (and include_persona_sessions=false)
// the viewer sees only its exact session (source_seq 1..max). With lineage, viewer must
// be registered and the result is replay_chain(viewer.session): fork cutoffs and sibling
// isolation apply. With include_persona_sessions=true, the caller supplies store-enumerated
// session ids sorted strictly ascending within (tenant, world, owner, persona); pure
// validation may pass an empty span.
Result<std::vector<lineage::Segment>> memory_visibility_segments(
    const MemoryRecallRequest& request,
    std::span<const SessionId> enumerated_sessions = {});

// Deterministic Q16.16 five-signal scoring for one candidate. Callers apply hard
// scope/lineage/state/temporal/structure filters before invoking it.
// Validate profile / finite float vector constraints shared by stores and providers.
Result<void> validate_memory_embedding_profile(const MemoryEmbeddingProfile& profile);
Result<void> validate_embedding_values(const std::vector<double>& values,
                                       std::uint32_t dimensions);
// Unit cosine mapped to [0, 65536] (cos=-1 -> 0, cos=0 -> 32768, cos=+1 -> 65536) via
// fixed-order double accumulation and deterministic integer rounding.
Result<std::uint32_t> memory_cosine_unit_q16(const std::vector<double>& a,
                                             const std::vector<double>& b);
// Pure integer Q16.16 reciprocal-rank fusion normalized to [0, 65536] (lane rank 0 = absent).
std::uint32_t memory_rrf_score_q16(std::int32_t lexical_rank, std::int32_t vector_rank,
                                   std::uint32_t lexical_weight_q16,
                                   std::uint32_t vector_weight_q16, std::uint32_t rrf_k);
std::uint32_t memory_rerank_total_q16(MemoryRecallMode mode, std::uint32_t rrf_q16,
                                      std::uint32_t vector_q16, std::uint32_t base_total_q16);
// Deterministic hit comparator shared by in-memory and PostgreSQL recall/explain.
bool memory_hit_rank_before(const MemoryHit& a, const MemoryHit& b) noexcept;

// Pure shared RRF + deterministic rerank fusion over pre-hard-filtered candidate lists.
// Returns ranked union WITHOUT applying request.limit (caller sets stats/resizes).
Result<std::vector<MemoryHit>> fuse_memory_vector_lanes(
    const std::vector<MemoryRecordView>& lexical_cands,
    const std::vector<std::pair<MemoryRecordView, std::vector<double>>>& vector_cands,
    const std::vector<double>& query_vec, const MemoryRecallRequest& request);

Result<MemoryScoreBreakdown> score_memory_record(const MemoryRecordView& record,
                                                  const MemoryRecallRequest& request,
                                                  const std::vector<std::string>& query_terms);

} // namespace oly::memory
