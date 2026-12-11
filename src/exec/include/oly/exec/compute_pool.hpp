// OLY · exec —— 计算池：固定 M 线程承接 CPU 密集、无状态工作，
// 把 reactor（会话 loop / 网关 loop）从"边跑 I/O 边做重计算"里解放出来。
//
// 纪律（对齐参考项目 compute_pool）：
//   · 固定线程预算，**不随请求/会话增长**（线程门禁登记为常驻角色）；
//   · 有界队列，满即拒（try_submit=false）；不得回 reactor 内联执行重计算；
//   · 池只跑纯计算：**不碰会话状态、不做 I/O**——单写者域不被破坏；
//   · `await_compute` 把结果 post 回发起方 executor，协程恢复时仍在原 loop。
//
// 与 WriterLane 的分工：writer 是"单写盘线"（顺序 + fsync），compute 是"多核并行"
// （无顺序要求、纯函数）。二者都不得在热路径自起线程。
#pragma once

#include "oly/core/result.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/error.hpp>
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
#include <exception>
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

    // 非阻塞投递：false = 队列满或已停机；调用方不得内联执行重计算。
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

// co_await 适配器：计算、异常均回发起方 executor；拒绝时报告容量不足。
// f 必须是纯计算，只读不可变快照；取消等待不撤销已在 worker 上执行的计算。
template <typename F>
boost::asio::awaitable<std::invoke_result_t<F>> await_compute(ComputePool& pool, F f) {
    using R = std::invoke_result_t<F>;
    using Stored = std::conditional_t<std::is_void_v<R>, bool, R>;
    struct Completion {
        std::optional<Stored> value;
        std::exception_ptr error;
    };
    using Ch = boost::asio::experimental::channel<
        void(boost::system::error_code, std::shared_ptr<Completion>)>;

    auto ex = co_await boost::asio::this_coro::executor;
    auto ch = std::make_shared<Ch>(ex, 1);
    auto job = std::make_shared<F>(std::move(f));
    auto result = std::make_shared<Completion>();
    const bool accepted = pool.try_submit([ch, job, result] {
        try {
            if constexpr (std::is_void_v<R>) {
                (*job)();
                result->value.emplace(true);
            } else {
                result->value.emplace((*job)());
            }
        } catch (...) {
            result->error = std::current_exception();
        }
        // channel 只在调用方 executor 上操作，避免与 async_receive 竞争。
        boost::asio::post(ch->get_executor(), [ch, result] {
            (void)ch->try_send(boost::system::error_code{}, result);
        });
    });
    if (!accepted) {
        throw boost::system::system_error(boost::asio::error::no_buffer_space);
    }

    auto completed = co_await ch->async_receive(boost::asio::use_awaitable);
    if (completed->error) std::rethrow_exception(completed->error);
    if constexpr (std::is_void_v<R>) {
        co_return;
    } else {
        co_return std::move(*completed->value);
    }
}

}   // namespace oly::exec
