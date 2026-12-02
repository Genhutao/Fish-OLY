// OLY · exec —— 计算池（18 §5 Wave 1）：固定 M 线程承接 CPU 密集、无状态工作，
// 把 reactor（会话 loop / 网关 loop）从"边跑 I/O 边做重计算"里解放出来。
//
// 纪律（对齐参考项目 compute_pool）：
//   · 固定线程预算，**不随请求/会话增长**（线程门禁登记为常驻角色）；
//   · 有界队列，满即拒（try_submit=false）→ 调用方内联执行（降级，绝不阻塞等待）；
//   · 池只跑纯计算：**不碰会话状态、不做 I/O**——单写者域不被破坏；
//   · `await_compute` 把结果 post 回发起方 executor，协程恢复时仍在原 loop。
//
// 与 WriterLane 的分工：writer 是"单写盘线"（顺序 + fsync），compute 是"多核并行"
// （无顺序要求、纯函数）。二者都不得在热路径自起线程。
#pragma once

#include "oly/core/result.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace oly::exec {

class ComputePool {
public:
    struct Options {
        std::size_t threads = 0;     // 0 = max(1, hardware_concurrency - 1)（给 reactor 留核）
        std::size_t capacity = 256;  // 有界队列（满即拒 = 背压面）
    };

    // 构造期起线程（成员已初始化；地址在 make_shared 分配时即固定）。
    static std::shared_ptr<ComputePool> create(Options opt = {});

    ~ComputePool();
    ComputePool(const ComputePool&) = delete;
    ComputePool& operator=(const ComputePool&) = delete;

    // 非阻塞投递：false = 队列满或已停机（调用方内联回退）。
    bool try_submit(std::function<void()> job);

    // 停机：置停 → 已入队任务照常跑完 → join（幂等）。
    void shutdown() noexcept;

    // ── 观测 ──
    std::size_t threads() const noexcept { return workers_.size(); }
    std::size_t capacity() const noexcept { return capacity_; }
    std::size_t active() const;
    std::size_t pending() const;
    std::uint64_t submitted() const noexcept { return submitted_.load(std::memory_order_relaxed); }
    std::uint64_t rejected() const noexcept { return rejected_.load(std::memory_order_relaxed); }
    std::uint64_t completed() const noexcept { return completed_.load(std::memory_order_relaxed); }

private:
    explicit ComputePool(const Options& opt);
    void run();

    const std::size_t capacity_;
    mutable std::mutex mu_;
    std::condition_variable cv_jobs_;
    std::condition_variable cv_idle_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> workers_;
    bool stopping_ = false;
    std::size_t active_ = 0;
    std::atomic<std::uint64_t> submitted_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::atomic<std::uint64_t> completed_{0};
};

// co_await 适配器：投池执行 f，完成回发起方 executor 恢复协程。
// 池满/停机 → 调用方内联执行（有界降级；绝不阻塞等待）。
// 注意：f 必须是**纯函数**（只读不可变快照）；会写会话状态的工作不得投池。
template <typename F>
boost::asio::awaitable<std::invoke_result_t<F>> await_compute(ComputePool& pool, F f) {
    using R = std::invoke_result_t<F>;
    using Ch = std::conditional_t<
        std::is_void_v<R>,
        boost::asio::experimental::channel<void(boost::system::error_code)>,
        boost::asio::experimental::channel<void(boost::system::error_code, R)>>;

    auto ex = co_await boost::asio::this_coro::executor;
    auto ch = std::make_shared<Ch>(ex, 1);
    // optional 让"投递被拒时内联执行"与"池内执行"共用同一份可调用体，
    // 且只执行一次（两个路径互斥）。
    auto job = std::make_shared<std::optional<F>>(std::move(f));

    const bool accepted = pool.try_submit([ch, job]() mutable {
        if (!job->has_value()) return;
        // ⚠️ asio `experimental::channel` **不是线程安全的**：所有改内部状态的操作
        // （登记接收者 / 投递值）必须序列化在同一 executor 上。此前 worker 线程直接
        // `try_send`，与调用方 loop 上 `async_receive` 的登记形成竞态 —— 实测结果不是
        // 报错而是**丢唤醒**：协程永远等不到结果，`io_context::run()` 不返回（[compute]
        // 标签下约半数运行挂起）。故：计算在 worker 上做，**发送 post 回 channel 的
        // executor**（调用方 loop）串行执行。多一次 post 的代价远小于一次挂起。
        if constexpr (std::is_void_v<R>) {
            (**job)();
            job->reset();
            auto ex2 = ch->get_executor();
            boost::asio::post(ex2, [ch] { (void)ch->try_send(boost::system::error_code{}); });
        } else {
            auto r = std::make_shared<R>((**job)());
            job->reset();
            auto ex2 = ch->get_executor();
            boost::asio::post(ex2, [ch, r] {
                (void)ch->try_send(boost::system::error_code{}, std::move(*r));
            });
        }
    });
    if (!accepted) {
        if constexpr (std::is_void_v<R>) {
            (**job)();
            job->reset();
            co_return;
        } else {
            R r = (**job)();
            job->reset();
            co_return r;
        }
    }

    boost::system::error_code ec;
    if constexpr (std::is_void_v<R>) {
        co_await ch->async_receive(
            boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        co_return;
    } else {
        R r = co_await ch->async_receive(
            boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        co_return r;
    }
}

}   // namespace oly::exec
