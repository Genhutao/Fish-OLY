#include "oly/memory/memory_writer.hpp"

#include "oly/log/log.hpp"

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
        Item it;
        it.kind = Item::Kind::Batch;
        it.batch = batch;
        q_.push_back(std::move(it));
    }
    accepted_.fetch_add(1, std::memory_order_relaxed);
    cv_pop_.notify_one();
    return true;
}

bool MemoryWriter::try_review(const ContentId& target, const Review& r) {
    {
        std::lock_guard lk(mu_);
        if (stopping_ || q_.size() >= opt_.capacity) {
            overflows_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        Item it;
        it.kind = Item::Kind::Review;
        it.target = target;
        it.review = r;
        q_.push_back(std::move(it));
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
        Item item;
        {
            std::unique_lock lk(mu_);
            cv_pop_.wait(lk, [&] { return stopping_ || !q_.empty(); });
            if (stopping_ && q_.empty()) return;
            item = std::move(q_.front());
            q_.pop_front();
            busy_ = true;
        }

        // 只在真正改变册时发布：重复窗口（重启重建 / 重投递）与非法审阅都不该
        // 触发整册重制。
        bool changed = false;
        if (item.kind == Item::Kind::Batch) {
            changed = !item.batch.empty() && store_.submit_candidates(item.batch) != 0;
        } else {
            changed = store_.review(item.target, item.review).has_value();
            if (!changed) {
                OLY_LOG_WARN(memory, "mem review rejected target_nil={}",
                             item.target.is_nil());
            }
        }
        if (changed) {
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
