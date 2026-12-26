// OLY · app: bounded background derivation worker that turns committed active F3
// memory documents into recorded dense embedding model outputs.
//
// The worker never embeds inside a memory write transaction. It scans a small batch
// of active, retained, non-forgotten documents that lack a current revision embedding
// for its configured model profile, calls MemoryEmbeddingProvider outside DB
// transactions (and outside its short tick serialization lock is not required — tick
// serialization only bounds one sweep per worker), and appends vectors with
// first-writer-wins ON CONFLICT idempotency into memory_embedding_records.
#pragma once

#include "oly/memory/embedding.hpp"
#include "oly/memory/scoped_memory_store.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace oly::app {

struct MemoryEmbeddingWorkerOptions {
    cell::TenantId tenant;
    std::optional<world::WorldId> world;
    memory::MemoryEmbeddingProfile profile;
    std::uint32_t batch_limit{memory::default_memory_embedding_batch};
    std::chrono::milliseconds interval{1000};
    std::function<void(std::chrono::microseconds)> on_tick;
};

struct MemoryEmbeddingTickResult {
    std::uint32_t items{};
    std::uint32_t embedded{};
    std::uint32_t deduplicated{};
    bool failed{};
    bool provider_failed{};
    std::string error_code;
};

const char* memory_embedding_alert_code(
    const MemoryEmbeddingTickResult& result) noexcept;

struct MemoryEmbeddingWorkerDiagnostics {
    std::uint64_t ticks{};
    std::uint64_t items{};
    std::uint64_t embedded{};
    std::uint64_t deduplicated{};
    std::uint64_t failed{};
    std::uint64_t provider_failures{};
    MemoryEmbeddingTickResult last{};

    bool degraded() const noexcept { return last.failed; }
};

Result<void> validate_memory_embedding_worker_options(
    const MemoryEmbeddingWorkerOptions& options);

class MemoryEmbeddingWorker final {
public:
    MemoryEmbeddingWorker(
        std::shared_ptr<memory::ScopedMemoryStore> store,
        std::shared_ptr<const memory::MemoryEmbeddingProvider> provider,
        MemoryEmbeddingWorkerOptions options);
    ~MemoryEmbeddingWorker();
    MemoryEmbeddingWorker(const MemoryEmbeddingWorker&) = delete;
    MemoryEmbeddingWorker& operator=(const MemoryEmbeddingWorker&) = delete;

    Result<void> start();
    void stop();
    bool running() const noexcept;

    MemoryEmbeddingTickResult run_once();
    MemoryEmbeddingWorkerDiagnostics diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::app
