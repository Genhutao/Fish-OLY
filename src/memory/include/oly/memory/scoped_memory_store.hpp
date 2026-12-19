// OLY · memory: persistence/retrieval port for explicitly scoped memories.
// Implementations own the authority rows and derived projections; callers supply
// authenticated command identities and complete scopes. The in-memory reference
// store uses the same deterministic validation/scoring helpers as PostgreSQL.
#pragma once

#include "oly/memory/scoped_memory.hpp"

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

    // Exact full 32-byte fingerprint resolution only; never prefix matching.
    virtual Result<MemoryLegacyBindingResult> resolve_legacy(
        const MemoryLegacyResolveRequest& request) = 0;
    virtual Result<MemoryRecordView> get(const MemoryGetRequest& request) = 0;

    // Recall and explain must share one evaluation path/index version/watermark.
    virtual Result<MemoryRecallResult> recall(const MemoryRecallRequest& request) = 0;
    virtual Result<MemoryExplainResult> explain(const MemoryRecallRequest& request) = 0;

    // Trusted maintenance. Rebuilds only the derived projection of one exact scope
    // from authority rows; it never invokes models, tools or external effects.
    virtual Result<MemoryRebuildResult> rebuild_scope(const MemoryScope& scope) = 0;
    virtual Result<MemoryIndexStats> index_stats(const MemoryScope& scope) = 0;
};

// Reference single-process implementation. Not thread-safe; callers serialize it.
class InMemoryScopedMemoryStore final : public ScopedMemoryStore {
public:
    InMemoryScopedMemoryStore();
    ~InMemoryScopedMemoryStore() override;

    InMemoryScopedMemoryStore(const InMemoryScopedMemoryStore&) = delete;
    InMemoryScopedMemoryStore& operator=(const InMemoryScopedMemoryStore&) = delete;

    Result<MemoryRevisionResult> put_revision(
        const MemoryPutRevisionRequest& request) override;
    Result<MemoryReviewResult> review(const MemoryReviewRequest& request) override;
    Result<MemoryLegacyBindingResult> bind_legacy(
        const MemoryLegacyBindRequest& request) override;
    Result<MemoryLegacyBindingResult> resolve_legacy(
        const MemoryLegacyResolveRequest& request) override;
    Result<MemoryRecordView> get(const MemoryGetRequest& request) override;
    Result<MemoryRecallResult> recall(const MemoryRecallRequest& request) override;
    Result<MemoryExplainResult> explain(const MemoryRecallRequest& request) override;
    Result<MemoryRebuildResult> rebuild_scope(const MemoryScope& scope) override;
    Result<MemoryIndexStats> index_stats(const MemoryScope& scope) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::memory
