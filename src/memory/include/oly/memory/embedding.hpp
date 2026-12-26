// OLY · memory: external dense embedding provider port and model-output journal types.
//
// Embeddings are produced OUTSIDE write transactions and recorded once in the
// append-only memory_embedding_records journal. That journal is the replayable model
// output; rebuilds and recall read recorded vectors and never invoke models during
// index rebuild (07 §3.3, §8.1.46+).
#pragma once

#include "oly/memory/scoped_memory.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace oly::memory {

inline constexpr std::uint32_t default_memory_embedding_batch = 16;
inline constexpr std::uint32_t max_memory_embedding_batch = 32;
inline constexpr std::size_t max_embedding_request_texts = max_memory_embedding_batch;

class MemoryEmbeddingProvider {
public:
    virtual ~MemoryEmbeddingProvider() = default;
    virtual MemoryEmbeddingProfile profile() const = 0;
    // Synchronous inference outside DB transactions. Never logs text or API keys.
    virtual Result<std::vector<std::vector<double>>> embed(
        std::span<const std::string_view> texts) const = 0;
};

struct HttpEmbeddingOptions {
    std::string url;  // full /v1/embeddings URL; http only for loopback hosts
    std::string model_id;
    std::string model_version{"v1"};
    std::uint32_t dimensions{0};
    std::string api_key;  // optional; sent as Authorization: Bearer <key>, never logged
    std::filesystem::path ca_file;
    std::chrono::milliseconds timeout{5000};
    std::size_t max_response_bytes{4u << 20};
    std::uint32_t max_batch{default_memory_embedding_batch};
};

Result<void> validate_http_embedding_options(const HttpEmbeddingOptions& options);

class HttpMemoryEmbeddingProvider final : public MemoryEmbeddingProvider {
public:
    explicit HttpMemoryEmbeddingProvider(HttpEmbeddingOptions options);

    MemoryEmbeddingProfile profile() const override { return profile_; }
    Result<std::vector<std::vector<double>>> embed(
        std::span<const std::string_view> texts) const override;

private:
    HttpEmbeddingOptions options_;
    MemoryEmbeddingProfile profile_;
};

// Pending active retained memory document lacking a current model embedding.
struct MemoryEmbeddingPendingQuery {
    cell::TenantId tenant;
    std::optional<world::WorldId> world;
    MemoryEmbeddingProfile profile;
    std::uint32_t limit{default_memory_embedding_batch};
};

struct MemoryEmbeddingSample {
    MemoryScope scope;
    MemoryId memory;
    std::uint64_t candidate_revision{};
    std::uint64_t overlay_revision{};
    std::string content;
};

struct MemoryEmbeddingRecord {
    MemoryScope scope;
    MemoryId memory;
    std::uint64_t candidate_revision{};
    std::uint64_t overlay_revision{};
    MemoryEmbeddingProfile profile;
    std::string content;  // used by the store to compute and bind content_digest
    std::vector<double> values;
};

struct MemoryEmbeddingRecordResult {
    std::uint64_t inserted{};
    std::uint64_t deduplicated{};
};

Result<void> validate_memory_embedding_pending_query(
    const MemoryEmbeddingPendingQuery& query);
Result<void> validate_memory_embedding_record(const MemoryEmbeddingRecord& record);

// Resolve (profile, query_vector) for a vector/hybrid recall BEFORE opening any DB
// transaction: uses precomputed query_embedding when present, else provider->embed.
Result<std::pair<MemoryEmbeddingProfile, std::vector<double>>> resolve_recall_query_vector(
    const MemoryRecallRequest& request,
    const std::shared_ptr<const MemoryEmbeddingProvider>& provider);

// IEEE-754 float32 little-endian byte encoding (cross-endian stable; float32 rounding
// is applied identically before storage so PG and reference stores match bit-for-bit).
Result<std::vector<std::byte>> pack_embedding_f32_le(const std::vector<double>& values,
                                                     std::uint32_t dimensions);
Result<std::vector<double>> unpack_embedding_f32_le(std::span<const std::byte> bytes);

} // namespace oly::memory
