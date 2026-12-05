// OLY · memory —— 记忆册专用单写者（docs/04-engineering.md M2）。
//
// 为什么需要它：运行期反思把新对话折进册，若 submit + publish 在会话 loop 内联，
// publish 是**整册重制**（逐条 SHA-256 + bigram/倒排 + 失效链派生），册越大越慢，
// 并发会话数一多就变成 reactor 上的串行阻塞点——与 §8「全链条无主线程阻塞」冲突。
//
// 做法对齐 exec::WriterLane：固定 1 线程 + 有界队列，满即拒（try_submit=false），
// 提交方保留批、下拍重试（**不推进游标 → 不丢窗口**），绝不阻塞等待、绝不无界占内存。
// 单写者纪律由"只有这个线程写 Store"结构性保证；读端仍是无锁 atomic View。
//
// 与 ComputePool 的分工：compute 跑**无副作用的纯计算**；写 Store 有副作用，
// 不能投 compute（多 worker 会破坏单写者）。故写侧用专用 lane 而非计算池。
#pragma once

#include "oly/memory/memory.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace oly::memory {

class MemoryWriter final {
public:
    struct Options {
        std::size_t capacity = 256;   // 在途批上界（背压面）
    };

    // 发布后钩子（writer 线程调用，回调只读 View）：派生索引（关系路倒排）随
    // View 换手重建并原子发布。空 = 不重建。回调不得做阻塞 IO。
    using OnPublish = std::function<void(const View&)>;
    void set_on_publish(OnPublish cb) { on_publish_ = std::move(cb); }

    explicit MemoryWriter(Store& store, Options opt = {});
    ~MemoryWriter();
    MemoryWriter(const MemoryWriter&) = delete;
    MemoryWriter& operator=(const MemoryWriter&) = delete;

    // 非阻塞受理：false = 队列满或已停机，提交方保留批并下拍重试。
    // 按 const& 接收：受理时复制一份入队，提交方始终持有原批——拒绝路径不会
    // 因 move 而把批掏空（那是"满即拒+重试"纪律的命门）。
    bool try_submit(const std::vector<LongTermEntry>& batch);

    // 记忆审阅（覆盖层）：与候选同走单写者——review 之后必须 publish 才可见，
    // 而 publish 是整册重制（O(有效条) 的 SHA-256/bigram/倒排），不能落在会话 loop。
    // 返回 false = 队列满/已停机，调用方保留（事实已落，下拍重试）。
    bool try_review(const ContentId& target, const Review& r);

    // 排空：停机序 = 先停提交方 loop → wait_idle → 析构 store 属主。
    void wait_idle();
    void shutdown() noexcept;

    std::size_t queued() const noexcept;
    std::uint64_t published() const noexcept { return published_.load(std::memory_order_relaxed); }
    std::uint64_t accepted() const noexcept { return accepted_.load(std::memory_order_relaxed); }
    std::uint64_t overflows() const noexcept { return overflows_.load(std::memory_order_relaxed); }

private:
    void run();

    // 队列条目：候选批 或 单条审阅（两类工作都要 publish，故同队列 = 同一单写者）。
    struct Item {
        enum class Kind : std::uint8_t { Batch = 0, Review = 1 };
        Kind kind = Kind::Batch;
        std::vector<LongTermEntry> batch;
        ContentId target{};
        Review review{};
    };

    Store& store_;
    const Options opt_;
    mutable std::mutex mu_;   // queued() 为 const 观测面
    std::condition_variable cv_pop_;
    std::condition_variable cv_idle_;
    std::deque<Item> q_;
    std::thread worker_;
    bool stopping_ = false;
    bool busy_ = false;
    std::atomic<std::uint64_t> published_{0};
    std::atomic<std::uint64_t> accepted_{0};
    std::atomic<std::uint64_t> overflows_{0};
    OnPublish on_publish_;   // 装配期设置，运行期只读（writer 线程）
};

}   // namespace oly::memory
