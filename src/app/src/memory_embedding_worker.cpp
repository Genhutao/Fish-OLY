#include "oly/app/memory_embedding_worker.hpp"

#include "oly/log/log.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <utility>

namespace oly::app {

Result<void> validate_memory_embedding_worker_options(
    const MemoryEmbeddingWorkerOptions& options) {
    if (options.tenant.is_nil() || (options.world && options.world->is_nil())) {
        return unexpected(err("memory.invalid_options",
                              "embedding worker tenant/world must be non-nil"));
    }
    auto prof = memory::validate_memory_embedding_profile(options.profile);
    if (!prof) {
        return unexpected(err("memory.invalid_options",
                              "embedding worker profile is invalid"));
    }
    if (options.batch_limit == 0 ||
        options.batch_limit > memory::max_memory_embedding_batch) {
        return unexpected(err("memory.invalid_options",
                              "embedding worker batch_limit must be 1..32"));
    }
    if (options.interval.count() < 10 || options.interval.count() > 3600000) {
        return unexpected(err("memory.invalid_options",
                              "embedding worker interval must be 10..3600000ms"));
    }
    return {};
}

const char* memory_embedding_alert_code(
    const MemoryEmbeddingTickResult& result) noexcept {
    if (!result.failed) return nullptr;
    return result.provider_failed ? "memory.embedding_provider_failed"
                                  : "memory.embedding_store_failed";
}

struct MemoryEmbeddingWorker::Impl {
    Impl(std::shared_ptr<memory::ScopedMemoryStore> store_in,
         std::shared_ptr<const memory::MemoryEmbeddingProvider> provider_in,
         MemoryEmbeddingWorkerOptions options_in)
        : store(std::move(store_in)),
          provider(std::move(provider_in)),
          options(std::move(options_in)),
          options_valid(
              validate_memory_embedding_worker_options(options).has_value()) {}

    std::shared_ptr<memory::ScopedMemoryStore> store;
    std::shared_ptr<const memory::MemoryEmbeddingProvider> provider;
    MemoryEmbeddingWorkerOptions options;
    bool options_valid{};
    std::mutex tick_mutex;
    std::mutex lifecycle_mutex;
    std::condition_variable wake;
    std::thread thread;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> running_flag{false};
    mutable std::mutex stats_mutex;
    MemoryEmbeddingWorkerDiagnostics stats;

    void record_stats(const MemoryEmbeddingTickResult& result) {
        {
            std::lock_guard<std::mutex> lock{stats_mutex};
            ++stats.ticks;
            stats.items += result.items;
            stats.embedded += result.embedded;
            stats.deduplicated += result.deduplicated;
            if (result.failed) ++stats.failed;
            if (result.provider_failed) ++stats.provider_failures;
            stats.last = result;
        }
        if (const char* code = memory_embedding_alert_code(result); code != nullptr) {
            OLY_LOG_WARN_RATE(70, 2, app,
                              "memory embedding worker degraded alert={} reason={} "
                              "provider_failed={} items={}",
                              code, result.error_code, result.provider_failed,
                              result.items);
        }
    }

    MemoryEmbeddingWorkerDiagnostics snapshot_stats() const {
        std::lock_guard<std::mutex> lock{stats_mutex};
        return stats;
    }

    MemoryEmbeddingTickResult tick() {
        MemoryEmbeddingTickResult result;
        std::chrono::microseconds elapsed{0};
        {
            std::lock_guard<std::mutex> serial{tick_mutex};
            const auto started = std::chrono::steady_clock::now();
            result = sweep();
            elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started);
            record_stats(result);
        }
        if (options.on_tick) {
            try {
                options.on_tick(elapsed);
            } catch (...) {
            }
        }
        return result;
    }

    MemoryEmbeddingTickResult sweep() {
        MemoryEmbeddingTickResult result;
        if (!store || !provider) {
            result.failed = true;
            result.provider_failed = !provider;
            result.error_code = "memory.embedding_unavailable";
            return result;
        }
        if (!options_valid) {
            result.failed = true;
            result.error_code = "memory.invalid_options";
            return result;
        }
        memory::MemoryEmbeddingPendingQuery query;
        query.tenant = options.tenant;
        query.world = options.world;
        query.profile = options.profile;
        query.limit = options.batch_limit;
        auto pending = store->list_pending_embeddings(query);
        if (!pending) {
            result.failed = true;
            result.error_code = pending.error().code;
            return result;
        }
        result.items = static_cast<std::uint32_t>(pending->size());
        if (pending->empty()) return result;

        std::vector<std::string_view> texts;
        texts.reserve(pending->size());
        for (const auto& sample : *pending) {
            if (sample.content.empty()) continue;
            texts.push_back(sample.content);
        }
        // Defensive consistency check (list_pending never yields empty content).
        if (texts.size() != pending->size()) {
            result.failed = true;
            result.error_code = "memory.invalid_content";
            return result;
        }

        auto vectors = provider->embed(texts);
        if (!vectors) {
            result.failed = true;
            result.provider_failed = true;
            result.error_code = vectors.error().code;
            return result;
        }
        if (vectors->size() != pending->size()) {
            result.failed = true;
            result.provider_failed = true;
            result.error_code = "memory.embedding_invalid_response";
            return result;
        }

        std::vector<memory::MemoryEmbeddingRecord> records;
        records.reserve(pending->size());
        for (std::size_t i = 0; i < pending->size(); ++i) {
            const auto& s = (*pending)[i];
            memory::MemoryEmbeddingRecord rec;
            rec.scope = s.scope;
            rec.memory = s.memory;
            rec.candidate_revision = s.candidate_revision;
            rec.overlay_revision = s.overlay_revision;
            rec.profile = options.profile;
            rec.content = s.content;
            rec.values = std::move((*vectors)[i]);
            records.push_back(std::move(rec));
        }
        auto recorded = store->record_embeddings(records);
        if (!recorded) {
            result.failed = true;
            result.error_code = recorded.error().code;
            return result;
        }
        result.embedded = static_cast<std::uint32_t>(recorded->inserted);
        result.deduplicated = static_cast<std::uint32_t>(recorded->deduplicated);
        return result;
    }

    void loop() {
        for (;;) {
            (void)tick();
            std::unique_lock<std::mutex> lock{lifecycle_mutex};
            if (stop_requested.load(std::memory_order_acquire)) break;
            wake.wait_for(lock, options.interval, [this] {
                return stop_requested.load(std::memory_order_acquire);
            });
            if (stop_requested.load(std::memory_order_acquire)) break;
        }
        running_flag.store(false, std::memory_order_release);
    }
};

MemoryEmbeddingWorker::MemoryEmbeddingWorker(
    std::shared_ptr<memory::ScopedMemoryStore> store,
    std::shared_ptr<const memory::MemoryEmbeddingProvider> provider,
    MemoryEmbeddingWorkerOptions options)
    : impl_(std::make_unique<Impl>(std::move(store), std::move(provider),
                                   std::move(options))) {}

MemoryEmbeddingWorker::~MemoryEmbeddingWorker() { stop(); }

Result<void> MemoryEmbeddingWorker::start() {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (impl_->running_flag.load(std::memory_order_acquire) ||
        impl_->thread.joinable()) {
        return unexpected(err("memory.embedding_worker_started",
                              "memory embedding worker is already running"));
    }
    if (!impl_->store || !impl_->provider) {
        return unexpected(err("memory.embedding_unavailable",
                              "memory embedding worker requires store and provider"));
    }
    if (auto valid = validate_memory_embedding_worker_options(impl_->options); !valid) {
        return unexpected(valid.error());
    }
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->running_flag.store(true, std::memory_order_release);
    try {
        impl_->thread = std::thread([this] { impl_->loop(); });
    } catch (const std::exception& ex) {
        impl_->running_flag.store(false, std::memory_order_release);
        return unexpected(err("memory.embedding_worker_start_failed", ex.what()));
    }
    return {};
}

void MemoryEmbeddingWorker::stop() {
    {
        std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
        impl_->stop_requested.store(true, std::memory_order_release);
        impl_->wake.notify_all();
    }
    if (impl_->thread.joinable()) impl_->thread.join();
}

bool MemoryEmbeddingWorker::running() const noexcept {
    return impl_->running_flag.load(std::memory_order_acquire);
}

MemoryEmbeddingTickResult MemoryEmbeddingWorker::run_once() {
    return impl_->tick();
}

MemoryEmbeddingWorkerDiagnostics MemoryEmbeddingWorker::diagnostics() const {
    return impl_->snapshot_stats();
}

} // namespace oly::app
