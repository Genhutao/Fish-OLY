// OLY · exec —— 计算池实现（18 §5 Wave 1）。
#include "oly/exec/compute_pool.hpp"

#include <algorithm>

namespace oly::exec {
namespace {

std::size_t resolve_threads(const std::size_t configured) noexcept {
    if (configured > 0) return std::min<std::size_t>(configured, 64);
    const auto hw = std::thread::hardware_concurrency();
    // 给 reactor 与 writer 留核：至少 1，至多 hw-1。
    return hw <= 2 ? 1 : static_cast<std::size_t>(hw) - 1;
}

}   // namespace

std::shared_ptr<ComputePool> ComputePool::create(Options opt) {
    return std::shared_ptr<ComputePool>(new ComputePool(opt));
}

ComputePool::ComputePool(const Options& opt)
    : capacity_(opt.capacity == 0 ? 256 : opt.capacity) {
    const auto n = resolve_threads(opt.threads);
    workers_.reserve(n);
    // 线程在构造函数体内启动：成员已就绪，对象地址在 new 时固定。
    for (std::size_t i = 0; i < n; ++i) {
        workers_.emplace_back([this] { run(); });
    }
}

ComputePool::~ComputePool() { shutdown(); }

bool ComputePool::try_submit(std::function<void()> job) {
    {
        std::lock_guard lk(mu_);
        if (stopping_ || queue_.size() >= capacity_) {
            rejected_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        queue_.push_back(std::move(job));
    }
    submitted_.fetch_add(1, std::memory_order_relaxed);
    cv_jobs_.notify_one();
    return true;
}

void ComputePool::shutdown() noexcept {
    {
        std::lock_guard lk(mu_);
        if (stopping_ && workers_.empty()) return;
        stopping_ = true;
    }
    cv_jobs_.notify_all();
    for (auto& t : workers_) {
        if (t.joinable()) t.join();
    }
    workers_.clear();
    cv_idle_.notify_all();
}

void ComputePool::run() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lk(mu_);
            cv_jobs_.wait(lk, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty() && stopping_) return;   // 停机且已排空
            job = std::move(queue_.front());
            queue_.pop_front();
            ++active_;
        }
        // 任务异常必须吞掉：worker 线程崩溃会带走整个进程（池里跑的是纯计算，
        // 调用方通过结果通道感知失败；异常只在测试/缺陷形态出现）。
        try {
            job();
        } catch (...) {
            // 无恢复动作：计数仍前进，调用方的 channel 会因无发送而由上层超时兜底
        }
        {
            std::lock_guard lk(mu_);
            --active_;
            completed_.fetch_add(1, std::memory_order_relaxed);
        }
        cv_idle_.notify_all();
    }
}

std::size_t ComputePool::active() const {
    std::lock_guard lk(mu_);
    return active_;
}

std::size_t ComputePool::pending() const {
    std::lock_guard lk(mu_);
    return queue_.size();
}

}   // namespace oly::exec
