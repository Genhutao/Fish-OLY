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
        // 成组取工：把队列里**当前已有的**全部工作一次取完，做完后只 publish 一次。
        // 为什么：publish 是 entries_ 的纯函数（整册重制），而中间态对读端
        // 不可见（View 只在 publish 末尾原子换手），因此合并发布与逐条发布**语义等价**。
        // 原实现逐条 publish：启动期 N 个会话逐个挂驱动 = N 次整册重制，
        // 而册随会话数增长 → O(N²) 的 SHA/gram/倒排建立，全在写者线程上。
        std::vector<Item> work;
        {
            std::unique_lock lk(mu_);
            cv_pop_.wait(lk, [&] { return stopping_ || !q_.empty(); });
            if (stopping_ && q_.empty()) return;
            busy_ = true;
            work.reserve(q_.size());
            while (!q_.empty()) {
                work.push_back(std::move(q_.front()));
                q_.pop_front();
            }
        }

        // 只在真正改变册时发布：重复窗口（重启重建 / 重投递）与非法审阅都不该
        // 触发整册重制。FIFO 顺序不变（review 依赖它前面的批）。
        bool changed = false;
        for (auto& item : work) {
            if (item.kind == Item::Kind::Batch) {
                if (!item.batch.empty() && store_.submit_candidates(item.batch) != 0) changed = true;
            } else {
                if (store_.review(item.target, item.review).has_value()) {
                    changed = true;
                } else {
                    OLY_LOG_WARN(memory, "mem review rejected target_nil={}",
                                 item.target.is_nil());
                }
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
