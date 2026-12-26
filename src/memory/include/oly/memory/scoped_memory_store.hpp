// OLY · memory: persistence/retrieval port for explicitly scoped memories.
// Implementations own the authority rows and derived projections; callers supply
// authenticated command identities and complete scopes. The in-memory reference
// store uses the same deterministic validation/scoring helpers as PostgreSQL.
#pragma once

#include "oly/memory/scoped_memory.hpp"
#include "oly/memory/embedding.hpp"
#include "oly/memory/memory_context.hpp"

#include <functional>
#include <memory>

namespace oly::memory {

class ScopedMemoryStore {
public:
    virtual ~ScopedMemoryStore() = default;

    // Mutations persist command receipts and reject stale expected revisions,
    // mismatched digests and conflicting legacy bindings. Same command + digest
    // replays the original result with replayed=true.
    virtual Result<MemoryRevisionResult> put_revision(
        const MemoryPutRevisionRequest& request) = 0;
    virtual Result<MemoryReviewResult> review(const MemoryReviewRequest& request) = 0;
    virtual Result<MemoryLegacyBindingResult> bind_legacy(
        const MemoryLegacyBindRequest& request) = 0;

    // Append-only scope retention policy and irreversible terminal forget.
    // set_retention/get_retention are idempotent per command; forget rejects any
    // later write or re-forget with a conflicting command. Same command + digest
    // replays the original result with replayed=true.
    virtual Result<MemoryRetentionResult> set_retention(
        const MemorySetRetentionRequest& request) = 0;
    virtual Result<MemoryRetentionPolicyView> get_retention(
        const MemoryScope& scope) = 0;
    virtual Result<MemoryForgetResult> forget(const MemoryForgetRequest& request) = 0;
    virtual Result<MemoryForgetView> get_forget(const MemoryScope& scope,
                                                MemoryId memory) = 0;

    // Exact full 32-byte fingerprint resolution only; never prefix matching.
    virtual Result<MemoryLegacyBindingResult> resolve_legacy(
        const MemoryLegacyResolveRequest& request) = 0;
    virtual Result<MemoryRecordView> get(const MemoryGetRequest& request) = 0;
    // Bounded exact-scope enumeration ordered by MemoryId with explicit overlay-state
    // and retention-class filters; never crosses the owner/privacy scope boundary.
    virtual Result<MemoryListPage> list(const MemoryListRequest& request) = 0;

    // Recall and explain must share one evaluation path/index version/watermark.
    virtual Result<MemoryRecallResult> recall(const MemoryRecallRequest& request) = 0;
    virtual Result<MemoryExplainResult> explain(const MemoryRecallRequest& request) = 0;

    // Trusted maintenance. Rebuilds only the derived projection of one exact scope
    // from authority rows; it never invokes models, tools or external effects.
    virtual Result<MemoryRebuildResult> rebuild_scope(const MemoryScope& scope) = 0;
    virtual Result<MemoryIndexStats> index_stats(const MemoryScope& scope) = 0;

    // Cross-owner read capability grants. Non-pure defaults keep existing test doubles
    // source-compatible and fail closed with memory.unsupported.
    virtual Result<MemoryShareResult> issue_share(const MemoryShareIssueRequest&) {
        return unexpected(err("memory.unsupported", "memory shares are not supported"));
    }
    virtual Result<MemoryShareResult> revoke_share(const MemoryShareRevokeRequest&) {
        return unexpected(err("memory.unsupported", "memory shares are not supported"));
    }
    virtual Result<MemoryShareGrant> get_share(const MemoryShareGetRequest&) {
        return unexpected(err("memory.unsupported", "memory shares are not supported"));
    }
    virtual Result<MemorySharePage> list_shares(const MemoryShareListRequest&) {
        return unexpected(err("memory.unsupported", "memory shares are not supported"));
    }

    // Dense embedding model-output journal and query-embedding provider injection.
    virtual Result<std::vector<MemoryEmbeddingSample>> list_pending_embeddings(
        const MemoryEmbeddingPendingQuery&) {
        return unexpected(err("memory.unsupported", "memory embeddings are not supported"));
    }
    virtual Result<MemoryEmbeddingRecordResult> record_embeddings(
        const std::vector<MemoryEmbeddingRecord>&) {
        return unexpected(err("memory.unsupported", "memory embeddings are not supported"));
    }
    virtual void set_embedding_provider(std::shared_ptr<const MemoryEmbeddingProvider>) {}

    // RMContext immutable pinned recall context ledger with current-state redaction.
    // Non-pure defaults keep custom test doubles source-compatible.
    virtual Result<MemoryContextView> materialize_memory_context(
        const MemoryContextPinRequest&) {
        return unexpected(err("memory.unsupported", "memory contexts are not supported"));
    }
    virtual Result<MemoryContextView> get_memory_context(const GetMemoryContextRequest&) {
        return unexpected(err("memory.unsupported", "memory contexts are not supported"));
    }
    virtual Result<std::uint32_t> gc_expired_memory_contexts(const cell::TenantId&,
                                                             std::uint32_t) {
        return unexpected(err("memory.unsupported", "memory contexts are not supported"));
    }
};

// Reference single-process implementation. Not thread-safe; callers serialize it.
class InMemoryScopedMemoryStore final : public ScopedMemoryStore {
public:
    InMemoryScopedMemoryStore();
    // Reference stores use the injected millisecond clock for policy expiry and
    // retention/forget timestamps; default follows system_clock.
    explicit InMemoryScopedMemoryStore(std::function<std::int64_t()> clock_ms);
    ~InMemoryScopedMemoryStore() override;

    InMemoryScopedMemoryStore(const InMemoryScopedMemoryStore&) = delete;
    InMemoryScopedMemoryStore& operator=(const InMemoryScopedMemoryStore&) = delete;

    Result<MemoryRevisionResult> put_revision(
        const MemoryPutRevisionRequest& request) override;
    Result<MemoryReviewResult> review(const MemoryReviewRequest& request) override;
    Result<MemoryLegacyBindingResult> bind_legacy(
        const MemoryLegacyBindRequest& request) override;
    Result<MemoryRetentionResult> set_retention(
        const MemorySetRetentionRequest& request) override;
    Result<MemoryRetentionPolicyView> get_retention(const MemoryScope& scope) override;
    Result<MemoryForgetResult> forget(const MemoryForgetRequest& request) override;
    Result<MemoryForgetView> get_forget(const MemoryScope& scope,
                                        MemoryId memory) override;
    Result<MemoryLegacyBindingResult> resolve_legacy(
        const MemoryLegacyResolveRequest& request) override;
    Result<MemoryRecordView> get(const MemoryGetRequest& request) override;
    Result<MemoryListPage> list(const MemoryListRequest& request) override;
    Result<MemoryRecallResult> recall(const MemoryRecallRequest& request) override;
    Result<MemoryExplainResult> explain(const MemoryRecallRequest& request) override;
    Result<MemoryRebuildResult> rebuild_scope(const MemoryScope& scope) override;
    Result<MemoryIndexStats> index_stats(const MemoryScope& scope) override;
    Result<MemoryShareResult> issue_share(
        const MemoryShareIssueRequest& request) override;
    Result<MemoryShareResult> revoke_share(
        const MemoryShareRevokeRequest& request) override;
    Result<MemoryShareGrant> get_share(const MemoryShareGetRequest& request) override;
    Result<MemorySharePage> list_shares(
        const MemoryShareListRequest& request) override;
    Result<std::vector<MemoryEmbeddingSample>> list_pending_embeddings(
        const MemoryEmbeddingPendingQuery& query) override;
    Result<MemoryEmbeddingRecordResult> record_embeddings(
        const std::vector<MemoryEmbeddingRecord>& records) override;
    void set_embedding_provider(std::shared_ptr<const MemoryEmbeddingProvider> provider) override;
    Result<MemoryContextView> materialize_memory_context(
        const MemoryContextPinRequest& request) override;
    Result<MemoryContextView> get_memory_context(
        const GetMemoryContextRequest& request) override;
    Result<std::uint32_t> gc_expired_memory_contexts(const cell::TenantId& tenant,
                                                     std::uint32_t limit) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::memory
