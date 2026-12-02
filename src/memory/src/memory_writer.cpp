#include "oly/memory/memory_writer.hpp"

namespace oly::memory {

MemoryWriter::MemoryWriter(Store& store, const Options opt) : store_(store), opt_(opt) {
    worker_ = std::thread([this] { run(); });
}

MemoryWriter::~MemoryWriter() { shutdown(); }

bool MemoryWriter::try_submit(const std::vector<LongTermEntry>& batch) {
    {
        std::lock_guard lk(mu_);
        if (stopping_ || q_.size() >= opt_.capacity) {
            overflows_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        q_.push_back(batch);
    }
    accepted_.fetch_add(1, std::memory_order_relaxed);
    cv_pop_.notify_one();
    return true;
}

void MemoryWriter::wait_idle() {
    std::unique_lock lk(mu_);
    cv_idle_.wait(lk, [&] { return (stopping_ || q_.empty()) && !busy_; });
}

void MemoryWriter::shutdown() noexcept {
    {
        std::lock_guard lk(mu_);
        if (stopping_) return;
        stopping_ = true;
    }
    cv_pop_.notify_all();
    cv_idle_.notify_all();
    if (worker_.joinable()) worker_.join();
}

std::size_t MemoryWriter::queued() const noexcept {
    std::lock_guard lk(mu_);
    return q_.size();
}

void MemoryWriter::run() {
    for (;;) {
        std::vector<LongTermEntry> batch;
        {
            std::unique_lock lk(mu_);
            cv_pop_.wait(lk, [&] { return stopping_ || !q_.empty(); });
            if (stopping_ && q_.empty()) return;
            batch = std::move(q_.front());
            q_.pop_front();
            busy_ = true;
        }

        // 只在真正新增时发布：重复窗口（重启重建 / 重投递）不该触发整册重制。
        if (!batch.empty() && store_.submit_candidates(batch) != 0) {
            store_.publish();
            published_.fetch_add(1, std::memory_order_relaxed);
            // 派生索引只读新 View，在写者线程重建 → 无锁读端拿原子快照即可。
            if (on_publish_) on_publish_(*store_.view());
        }

        {
            std::lock_guard lk(mu_);
            busy_ = false;
        }
        cv_idle_.notify_all();
    }
}

}   // namespace oly::memory
