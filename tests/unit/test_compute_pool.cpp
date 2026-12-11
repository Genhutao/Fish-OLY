// 计算池（18 §5 Wave 1）：把 CPU 密集的纯计算从 reactor 线程挪走。
//
// 判据（可证伪）：
//   ① 池内工作**不在调用线程执行**——否则"offload"是假的（reactor 仍被占）；
//   ② 池满/停机 → try_submit=false，await_compute 明确报容量不足；不在 reactor 内联重计算；
//   ③ 停机排空：已入队任务照常跑完，不丢任务；
//   ④ await_compute 的结果回发起方 executor（协程恢复后在原 loop）。
#include <oly/exec/compute_pool.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <optional>
#include <stdexcept>
#include <thread>

using namespace oly;

TEST_CASE("计算池：工作在线程池执行，不在调用线程", "[exec][compute]") {
    auto pool = exec::ComputePool::create({/*threads=*/2, /*capacity=*/16});
    REQUIRE(pool->threads() == 2);

    const auto caller = std::this_thread::get_id();
    std::atomic<bool> ran_elsewhere{false};
    std::atomic<bool> done{false};
    REQUIRE(pool->try_submit([&] {
        ran_elsewhere.store(std::this_thread::get_id() != caller, std::memory_order_relaxed);
        done.store(true, std::memory_order_release);
    }));
    while (!done.load(std::memory_order_acquire)) std::this_thread::yield();
    REQUIRE(ran_elsewhere.load());
    pool->shutdown();
}

TEST_CASE("计算池：有界队列满即拒（不内联重计算）", "[exec][compute]") {
    // 单 worker + 容量 1 + 一个占住 worker 的任务 → 后续投递必被拒。
    auto pool = exec::ComputePool::create({/*threads=*/1, /*capacity=*/1});
    std::atomic<bool> release{false};
    std::atomic<bool> started{false};
    REQUIRE(pool->try_submit([&] {
        started.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) std::this_thread::sleep_for(
            std::chrono::microseconds(200));
    }));
    while (!started.load(std::memory_order_acquire)) std::this_thread::yield();

    // 队列空位 1：第一件入队成功，第二件必被拒。
    REQUIRE(pool->try_submit([] {}));
    REQUIRE_FALSE(pool->try_submit([] {}));
    REQUIRE(pool->rejected() >= 1);

    release.store(true);
    pool->shutdown();   // 排空
    REQUIRE(pool->pending() == 0);
}

TEST_CASE("计算池：停机排空，已入队任务不丢", "[exec][compute]") {
    auto pool = exec::ComputePool::create({/*threads=*/2, /*capacity=*/64});
    std::atomic<int> ran{0};
    for (int i = 0; i < 32; ++i) REQUIRE(pool->try_submit([&] { ++ran; }));
    pool->shutdown();
    REQUIRE(ran.load() == 32);
    REQUIRE(pool->completed() == 32);
}

namespace {

// 自由函数协程（按值收参）：捕获型协程 lambda 的临时对象在 co_spawn 后销毁，
// 协程帧的 this 悬垂（Release O2 踩内存）。见 gateway-async 测试头注释。
using WorkGuard = boost::asio::executor_work_guard<boost::asio::io_context::executor_type>;

boost::asio::awaitable<void> await_sum(exec::ComputePool& pool,
                                       std::shared_ptr<std::atomic<int>> result,
                                       std::shared_ptr<std::atomic<bool>> resumed_on_caller,
                                       const std::thread::id caller) {
    const int v = co_await exec::await_compute(pool, [] {
        int sum = 0;
        for (int i = 0; i < 1000; ++i) sum += i;
        return sum;
    });
    result->store(v, std::memory_order_relaxed);
    resumed_on_caller->store(std::this_thread::get_id() == caller, std::memory_order_relaxed);
}

boost::asio::awaitable<void> await_after_stop(exec::ComputePool& pool,
                                              std::shared_ptr<std::optional<int>> out,
                                              std::shared_ptr<std::atomic<bool>> refused,
                                              std::shared_ptr<WorkGuard> guard) {
    try {
        *out = co_await exec::await_compute(pool, [] { return 42; });
    } catch (const boost::system::system_error&) {
        refused->store(true, std::memory_order_relaxed);
    }
    guard->reset();
}

boost::asio::awaitable<void> await_throws(exec::ComputePool& pool,
                                          std::shared_ptr<std::atomic<bool>> failed,
                                          std::shared_ptr<WorkGuard> guard) {
    try {
        co_await exec::await_compute(pool, []() -> int { throw std::runtime_error("job"); });
    } catch (const std::runtime_error&) {
        failed->store(true, std::memory_order_relaxed);
    }
    guard->reset();
}

}   // namespace

TEST_CASE("计算池：await_compute 结果回发起方 executor", "[exec][compute]") {
    auto pool = exec::ComputePool::create({/*threads=*/2, /*capacity=*/16});
    boost::asio::io_context caller_ctx;
    const auto caller = std::this_thread::get_id();

    auto result = std::make_shared<std::atomic<int>>(0);
    auto resumed_on_caller = std::make_shared<std::atomic<bool>>(false);
    boost::asio::co_spawn(caller_ctx, await_sum(*pool, result, resumed_on_caller, caller),
                          boost::asio::detached);

    caller_ctx.run();   // 单线程跑完：协程恢复点必须回到本线程
    REQUIRE(result->load() == 499500);
    REQUIRE(resumed_on_caller->load());
    pool->shutdown();
}

TEST_CASE("计算池：停机后 await_compute 明确拒绝，不在 reactor 内联执行", "[exec][compute]") {
    auto pool = exec::ComputePool::create({/*threads=*/1, /*capacity=*/4});
    pool->shutdown();   // 已停：try_submit 必被拒

    boost::asio::io_context ctx;
    auto guard = std::make_shared<WorkGuard>(boost::asio::make_work_guard(ctx));
    auto value = std::make_shared<std::optional<int>>();
    auto refused = std::make_shared<std::atomic<bool>>(false);
    boost::asio::co_spawn(ctx, await_after_stop(*pool, value, refused, guard), boost::asio::detached);
    ctx.run();   // 拒绝路径立即完成 → run 返回

    REQUIRE_FALSE(value->has_value());
    REQUIRE(refused->load());
    REQUIRE(pool->rejected() > 0);   // 确系投递被拒，不是池内执行
}

TEST_CASE("计算池：worker 异常回传调用方，不永久挂起", "[exec][compute]") {
    auto pool = exec::ComputePool::create({/*threads=*/1, /*capacity=*/4});
    boost::asio::io_context ctx;
    auto guard = std::make_shared<WorkGuard>(boost::asio::make_work_guard(ctx));
    auto failed = std::make_shared<std::atomic<bool>>(false);
    boost::asio::co_spawn(ctx, await_throws(*pool, failed, guard), boost::asio::detached);
    ctx.run();
    REQUIRE(failed->load());
    pool->shutdown();
}

TEST_CASE("计算池：全量并发吞吐基线", "[exec][compute][scale]") {
    constexpr int kJobs = 2000;
    auto pool = exec::ComputePool::create({/*threads=*/4, /*capacity=*/4096});
    std::atomic<int> done{0};
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kJobs; ++i) {
        REQUIRE(pool->try_submit([&] {
            volatile std::uint64_t x = 0;
            for (std::uint64_t k = 0; k < 20000; ++k) x += k;
            (void)x;
            done.fetch_add(1, std::memory_order_relaxed);
        }));
    }
    pool->shutdown();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    REQUIRE(done.load() == kJobs);
    WARN("compute pool baseline: jobs=" << kJobs << " threads=4 total_us=" << us
                                        << " per_job_us=" << (us / kJobs));
}
