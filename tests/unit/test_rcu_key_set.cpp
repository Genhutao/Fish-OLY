// exec::RcuKeySet —— 驻留/迁移读面的底层结构。
//
// 它是"读多写少"的 membership 集合，但**允许多写者**（迁移窗口里源 loop 置位、
// 目标 loop 清除）。并发 CAS 丢更新是这类结构最典型的 bug：两个写者各自基于
// 同一份快照构造新集合并发布，后发布的会覆盖先发布的（丢 key）。下面的压力
// 用例就是针对这一点——单写者永远测不出来。
#include <oly/exec/rcu_key_set.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

using namespace oly;

TEST_CASE("RcuKeySet：基本语义", "[unit][exec][rcu]") {
    exec::RcuKeySet s;
    CHECK(s.size() == 0);
    CHECK_FALSE(s.contains(7));

    CHECK(s.insert(7));
    CHECK(s.contains(7));
    CHECK(s.size() == 1);

    // 重复插入不发布新快照、返回 false（调用方据此判断"是否真的改变了集合"）
    CHECK_FALSE(s.insert(7));
    CHECK(s.size() == 1);

    CHECK(s.insert(3));
    CHECK(s.insert(9));
    CHECK(s.size() == 3);
    // 有序性由二分查找隐式验证：乱序插入后仍能命中
    CHECK(s.contains(3));
    CHECK(s.contains(7));
    CHECK(s.contains(9));

    CHECK(s.erase(7));
    CHECK_FALSE(s.contains(7));
    CHECK(s.size() == 2);
    CHECK_FALSE(s.erase(7));   // 删除不存在：false，不发布新快照
    CHECK(s.size() == 2);

    // 空集合删到空不是错误
    CHECK(s.erase(3));
    CHECK(s.erase(9));
    CHECK(s.size() == 0);
    CHECK_FALSE(s.erase(9));
}

TEST_CASE("RcuKeySet：万级 key 分桶后仍精确", "[unit][exec][rcu]") {
    exec::RcuKeySet s;
    constexpr uint64_t kN = 20'000;
    for (uint64_t i = 0; i < kN; ++i) {
        REQUIRE(s.insert(i * 0x9E3779B97F4A7C15ull + i));
    }
    CHECK(s.size() == kN);
    for (uint64_t i = 0; i < kN; ++i) {
        CHECK(s.contains(i * 0x9E3779B97F4A7C15ull + i));
    }
    // 删除一半：分桶后每桶独立发布，size 在串行路径上仍精确。
    for (uint64_t i = 0; i < kN; i += 2) {
        CHECK(s.erase(i * 0x9E3779B97F4A7C15ull + i));
    }
    CHECK(s.size() == kN / 2);
    CHECK_FALSE(s.contains(0));
    CHECK(s.contains(1 * 0x9E3779B97F4A7C15ull + 1));
}

TEST_CASE("RcuKeySet：十万级插入/摘除基线", "[unit][exec][rcu][bench]") {
    exec::RcuKeySet s;
    constexpr uint64_t kN = 100'000;
    const auto key_of = [](const uint64_t i) { return i * 0x9E3779B97F4A7C15ull + i; };

    const auto t0 = std::chrono::steady_clock::now();
    for (uint64_t i = 0; i < kN; ++i) {
        REQUIRE(s.insert(key_of(i)));
    }
    const auto t1 = std::chrono::steady_clock::now();
    CHECK(s.size() == kN);
    for (uint64_t i = 0; i < kN; ++i) {
        REQUIRE(s.erase(key_of(i)));
    }
    const auto t2 = std::chrono::steady_clock::now();
    CHECK(s.size() == 0);
    WARN("rcu bucket baseline n="
         << kN << " insert_us="
         << std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()
         << " erase_us="
         << std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count());
}

TEST_CASE("RcuKeySet：多写者并发不丢更新", "[unit][exec][rcu]") {
    constexpr int kWriters = 4;
    constexpr int kPerWriter = 50;
    exec::RcuKeySet s;

    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    threads.reserve(kWriters);
    for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&s, &start, w] {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < kPerWriter; ++i) {
                (void)s.insert(static_cast<uint64_t>(w) * kPerWriter + static_cast<uint64_t>(i));
            }
        });
    }
    // 并发读：读者看到的是某个一致的快照，允许看到中间态，但绝不能崩
    std::atomic<bool> stop_read{false};
    std::thread reader([&s, &start, &stop_read] {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        uint64_t seen_total = 0;
        while (!stop_read.load(std::memory_order_acquire)) {
            // 每次读都是一份快照：size 与 contains 之间允许变化，不跨调用断言一致
            (void)s.contains(static_cast<uint64_t>(seen_total % 200));
            (void)s.size();
            ++seen_total;
        }
    });

    start.store(true, std::memory_order_release);
    for (auto& t : threads) t.join();
    stop_read.store(true, std::memory_order_release);
    reader.join();

    // 4 写者 × 50 = 200 个互不相同的 key，一个都不能丢（CAS 覆盖写会丢）
    CHECK(s.size() == kWriters * kPerWriter);
    for (int w = 0; w < kWriters; ++w) {
        for (int i = 0; i < kPerWriter; ++i) {
            CHECK(s.contains(static_cast<uint64_t>(w) * kPerWriter + static_cast<uint64_t>(i)));
        }
    }
}

TEST_CASE("RcuKeySet：并发插入/摘除/读取不丢最终状态", "[unit][exec][rcu]") {
    constexpr int kWriters = 4;
    constexpr int kPerWriter = 256;
    constexpr int kRounds = 200;
    exec::RcuKeySet s;
    std::atomic<bool> start{false};
    std::atomic<bool> stop_read{false};

    std::vector<std::thread> writers;
    writers.reserve(kWriters);
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&s, &start, w] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            const uint64_t base = static_cast<uint64_t>(w) * kPerWriter;
            for (int round = 0; round < kRounds; ++round) {
                for (int i = 0; i < kPerWriter; ++i) {
                    const uint64_t key = base + static_cast<uint64_t>(i);
                    (void)s.insert(key);
                    (void)s.erase(key);
                    (void)s.insert(key);
                }
            }
        });
    }
    std::thread reader([&s, &start, &stop_read] {
        while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
        uint64_t probe = 0;
        while (!stop_read.load(std::memory_order_acquire)) {
            (void)s.contains(probe++ % (kWriters * kPerWriter));
            (void)s.size();
        }
    });

    start.store(true, std::memory_order_release);
    for (auto& t : writers) t.join();
    stop_read.store(true, std::memory_order_release);
    reader.join();

    CHECK(s.size() == static_cast<std::size_t>(kWriters * kPerWriter));
    for (int w = 0; w < kWriters; ++w) {
        for (int i = 0; i < kPerWriter; ++i) {
            CHECK(s.contains(static_cast<uint64_t>(w) * kPerWriter + static_cast<uint64_t>(i)));
        }
    }
}
