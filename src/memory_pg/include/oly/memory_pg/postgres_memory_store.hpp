// OLY · memory_pg: PostgreSQL adapter for the explicitly scoped memory port.
// Authority rows (immutable revisions/overlays/bindings/receipts and mutable heads)
// are the durable source of truth; search documents/postings are derived and can be
// rebuilt without changing memory semantics. Every query is scope-partitioned by the
// complete owner/privacy key, and COMMIT ambiguity is never reported as failure.
#pragma once

#include "oly/memory/scoped_memory_store.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace oly::memory_pg {

struct PostgresMemoryStoreOptions {
    // libpq conninfo or URI. Never logged or echoed.
    std::string connection_string;
    int connect_timeout_seconds{10};
    int statement_timeout_ms{30000};
    int lock_timeout_ms{5000};
    // Positive per-query budget. COMMIT sent but unreplied remains unknown.
    int client_query_timeout_ms{30000};
    // Fixed slot bound (1..16). Each operation exclusively leases one connection.
    int pool_size{4};
    int pool_acquire_timeout_ms{5000};
    // Optional query-embedding provider used outside DB transactions when recall
    // request.mode is hybrid/vector and request does not supply query_embedding.
    std::shared_ptr<const memory::MemoryEmbeddingProvider> embedding_provider;
};

class PostgresMemoryStore final : public memory::ScopedMemoryStore {
public:
    static Result<std::unique_ptr<PostgresMemoryStore>> open(PostgresMemoryStoreOptions options);

    ~PostgresMemoryStore() override;
    PostgresMemoryStore(const PostgresMemoryStore&) = delete;
    PostgresMemoryStore& operator=(const PostgresMemoryStore&) = delete;

    Result<memory::MemoryRevisionResult> put_revision(
        const memory::MemoryPutRevisionRequest& request) override;
    Result<memory::MemoryReviewResult> review(
        const memory::MemoryReviewRequest& request) override;
    Result<memory::MemoryLegacyBindingResult> bind_legacy(
        const memory::MemoryLegacyBindRequest& request) override;
    Result<memory::MemoryRetentionResult> set_retention(
        const memory::MemorySetRetentionRequest& request) override;
    Result<memory::MemoryRetentionPolicyView> get_retention(
        const memory::MemoryScope& scope) override;
    Result<memory::MemoryForgetResult> forget(
        const memory::MemoryForgetRequest& request) override;
    Result<memory::MemoryForgetView> get_forget(const memory::MemoryScope& scope,
                                                oly::MemoryId memory) override;
    Result<memory::MemoryLegacyBindingResult> resolve_legacy(
        const memory::MemoryLegacyResolveRequest& request) override;
    Result<memory::MemoryRecordView> get(const memory::MemoryGetRequest& request) override;
    Result<memory::MemoryListPage> list(const memory::MemoryListRequest& request) override;
    Result<memory::MemoryRecallResult> recall(
        const memory::MemoryRecallRequest& request) override;
    Result<memory::MemoryExplainResult> explain(
        const memory::MemoryRecallRequest& request) override;
    Result<memory::MemoryRebuildResult> rebuild_scope(
        const memory::MemoryScope& scope) override;
    Result<memory::MemoryIndexStats> index_stats(const memory::MemoryScope& scope) override;
    Result<memory::MemoryShareResult> issue_share(
        const memory::MemoryShareIssueRequest& request) override;
    Result<memory::MemoryShareResult> revoke_share(
        const memory::MemoryShareRevokeRequest& request) override;
    Result<memory::MemoryShareGrant> get_share(
        const memory::MemoryShareGetRequest& request) override;
    Result<memory::MemorySharePage> list_shares(
        const memory::MemoryShareListRequest& request) override;
    Result<std::vector<memory::MemoryEmbeddingSample>> list_pending_embeddings(
        const memory::MemoryEmbeddingPendingQuery& query) override;
    Result<memory::MemoryEmbeddingRecordResult> record_embeddings(
        const std::vector<memory::MemoryEmbeddingRecord>& records) override;
    void set_embedding_provider(
        std::shared_ptr<const memory::MemoryEmbeddingProvider> provider) override;
    Result<memory::MemoryContextView> materialize_memory_context(
        const memory::MemoryContextPinRequest& request) override;
    Result<memory::MemoryContextView> get_memory_context(
        const memory::GetMemoryContextRequest& request) override;
    Result<std::uint32_t> gc_expired_memory_contexts(const cell::TenantId& tenant,
                                                     std::uint32_t limit) override;

private:
    struct Impl;
    explicit PostgresMemoryStore(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::memory_pg
