// 单元：两层桶（09 §3.1）——突发桶/体量窗口、预留-结算-释放（09 §3.2）、
// 世界第二维度（09 §2 min 语义 + 原子回滚）、水位（07 §4 闭环输入）。
#include <oly/quota/quota.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <thread>

using namespace oly::quota;

namespace {
constexpr uint64_t kUser = 101;
constexpr uint64_t kWorld = 202;
}

TEST_CASE("配额：突发桶——满桶起步 / 耗尽限流 / 速率回复", "[unit][quota]") {
    Ledger l(Limits{.burst = {.rate_per_s = 100.0, .burst = 50.0},
                    .volume = {.cap = 1e12, .window_ms = 1000},
                    .world = {.cap = 1e12, .window_ms = 1000}});
    // 满桶起步：首用即有突发额度
    REQUIRE(l.reserve(0, kUser, 0, 50.0).code == Verdict::Code::Ok);
    // 桶空 → 限流（reset_ms = 恢复时刻）
    const auto v = l.reserve(0, kUser, 0, 10.0);
    REQUIRE(v.code == Verdict::Code::BurstLimited);
    REQUIRE(v.reset_ms == Catch::Approx(100.0).margin(1.0));   // 10 token ÷ 100/s
    // 时间流逝 → 速率回复（100/s × 0.5s = 50）
    REQUIRE(l.reserve(500, kUser, 0, 50.0).code == Verdict::Code::Ok);
}

TEST_CASE("配额：体量窗口——耗尽即停 / 窗口滚动重置 / reset_ms", "[unit][quota]") {
    Ledger l(Limits{.burst = {1e9, 1e9},
                    .volume = {.cap = 100.0, .window_ms = 1000},
                    .world = {.cap = 1e12, .window_ms = 1000}});
    REQUIRE(l.reserve(0, kUser, 0, 60.0).code == Verdict::Code::Ok);
    REQUIRE(l.reserve(0, kUser, 0, 40.0).code == Verdict::Code::Ok);   // 恰好到顶
    const auto v = l.reserve(500, kUser, 0, 1.0);   // 窗口内耗尽
    REQUIRE(v.code == Verdict::Code::VolumeExhausted);
    REQUIRE(v.reset_ms == 1000);   // 下一窗口起点（retry-after 原料）
    REQUIRE(l.reserve(999, kUser, 0, 1.0).code == Verdict::Code::VolumeExhausted);
    REQUIRE(l.reserve(1000, kUser, 0, 100.0).code == Verdict::Code::Ok);   // 滚动重置
}

TEST_CASE("配额：世界第二维度——min 裁决 / 原子回滚", "[unit][quota]") {
    Ledger l(Limits{.burst = {1e9, 1e9},
                    .volume = {.cap = 1000.0, .window_ms = 1000},
                    .world = {.cap = 100.0, .window_ms = 1000}});
    // 世界先触顶 → WorldExhausted（主体未动）
    REQUIRE(l.reserve(0, kUser, kWorld, 60.0).code == Verdict::Code::Ok);
    REQUIRE(l.reserve(0, kUser, kWorld, 50.0).code == Verdict::Code::WorldExhausted);
    REQUIRE(l.world_pressure(0, 0, 0) == Catch::Approx(0.0f).margin(0.01));
    REQUIRE(l.world_pressure(0, kUser, kWorld) > 0.5f);
    // 世界余 40 → 主体桶不受影响（独立窗口账）
    const auto v = l.reserve(0, kUser, kWorld, 40.0);
    REQUIRE(v.code == Verdict::Code::Ok);
    // min 裁决：主体余 900、世界余 0 → 世界先拒
    REQUIRE(l.reserve(0, kUser, kWorld, 1.0).code == Verdict::Code::WorldExhausted);
}

TEST_CASE("配额：预留-结算-释放——多退少补 / 少补追缴 / deadline 释放", "[unit][quota]") {
    Ledger l(Limits{.burst = {1e9, 1e9},
                    .volume = {.cap = 100.0, .window_ms = 1000},
                    .world = {.cap = 100.0, .window_ms = 1000}});
    // 预留 100、实耗 60 → 多退 40（净耗 60 → 水位 0.6）
    REQUIRE(l.reserve(0, kUser, kWorld, 100.0).code == Verdict::Code::Ok);
    l.settle(0, kUser, kWorld, 100.0, 60.0);
    REQUIRE(l.world_pressure(0, kUser, kWorld) == Catch::Approx(0.6).margin(0.01));
    // 退额可再预留
    REQUIRE(l.reserve(0, kUser, kWorld, 30.0).code == Verdict::Code::Ok);   // used 90
    // 少补：预留 30、实耗 45 → 追缴 15（used 105 → 余量 -5，任何正预留被拒；
    // 世界维先行裁决 → 报 WorldExhausted）
    l.settle(0, kUser, kWorld, 30.0, 45.0);
    REQUIRE(l.world_pressure(0, kUser, kWorld) == Catch::Approx(1.0).margin(0.01));
    REQUIRE(l.reserve(0, kUser, kWorld, 1.0).code == Verdict::Code::WorldExhausted);
    // deadline 释放 30 → used 75 → 水位 0.75（无悬挂占用，07 §3）
    l.release(kUser, kWorld, 30.0);
    REQUIRE(l.world_pressure(0, kUser, kWorld) == Catch::Approx(0.75).margin(0.01));
}

TEST_CASE("配额：主体触顶 → 世界预留原子回滚（不悬挂占用）", "[unit][quota]") {
    Ledger l(Limits{.burst = {1e9, 1e9},
                    .volume = {.cap = 50.0, .window_ms = 1000},
                    .world = {.cap = 100.0, .window_ms = 1000}});
    REQUIRE(l.reserve(0, kUser, kWorld, 40.0).code == Verdict::Code::Ok);
    // 世界余 60 ≥ 30 可预留，但主体余仅 10 → 主体拒 + 世界预留回滚
    REQUIRE(l.reserve(0, kUser, kWorld, 30.0).code == Verdict::Code::VolumeExhausted);
    // 世界回滚（40/100）+ 主体已耗（40/50）→ 水位取 max = 0.8
    REQUIRE(l.world_pressure(0, 0, kWorld) == Catch::Approx(0.4).margin(0.01));   // 世界回滚
    REQUIRE(l.world_pressure(0, kUser, 0) == Catch::Approx(0.8).margin(0.01));
    REQUIRE(l.reserve(0, kUser, kWorld, 10.0).code == Verdict::Code::Ok);   // 主体余恰够
}

TEST_CASE("配额：D8 原子快照读——写侧变更后读侧可见 / 并发读零竞态", "[unit][quota][d8]") {
    Ledger l(Limits{.burst = {1e9, 1e9},
                    .volume = {.cap = 100.0, .window_ms = 1000},
                    .world = {.cap = 100.0, .window_ms = 1000}});
    REQUIRE(l.world_pressure(0, kUser, kWorld) == Catch::Approx(0.0f).margin(0.01));
    // 写侧预留 60 → 发布快照 → 读侧立即见 0.6（不读写侧 buckets_）
    REQUIRE(l.reserve(0, kUser, kWorld, 60.0).code == Verdict::Code::Ok);
    REQUIRE(l.world_pressure(0, kUser, kWorld) == Catch::Approx(0.6).margin(0.01));
    // 释放 → 再发布 → 读到 0.3
    l.release(kUser, kWorld, 30.0);
    REQUIRE(l.world_pressure(0, kUser, kWorld) == Catch::Approx(0.3).margin(0.01));

    // 并发：写侧反复预留/释放，读侧只读快照；断言值恒在 [0,1]（TSan 下验证零竞态）
    std::atomic<bool> stop{false};
    std::atomic<bool> bad{false};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const float p = l.world_pressure(0, kUser, kWorld);
            if (p < 0.0f || p > 1.0f) bad.store(true, std::memory_order_relaxed);
        }
    });
    for (int i = 0; i < 2000; ++i) {
        l.reserve(0, kUser, kWorld, 1.0);
        l.release(kUser, kWorld, 1.0);
    }
    stop.store(true, std::memory_order_relaxed);
    reader.join();
    REQUIRE_FALSE(bad.load(std::memory_order_relaxed));
}

TEST_CASE("配额水位读面：余量/重置/降级原因，且读路径零副作用", "[unit][quota]") {
    Ledger l(Limits{.burst = {.rate_per_s = 1000.0, .burst = 1000.0},
                    .volume = {.cap = 100.0, .window_ms = 1000},
                    .world = {.cap = 50.0, .window_ms = 2000}});

    // 首用：没有 bucket ≠ 已耗尽——必须回报满额（否则运营会把"还没跑过"读成"被限流"）
    {
        const auto lv = l.levels(0, kUser, kWorld);
        REQUIRE(lv.volume_available == Catch::Approx(100.0));
        REQUIRE(lv.world_available == Catch::Approx(50.0));
        REQUIRE(lv.burst_available == Catch::Approx(1000.0));
        REQUIRE_FALSE(lv.limited());
        REQUIRE(std::string(lv.degraded_reason()).empty());
    }

    // 世界维 cap=50 小于请求 60 → 世界先触顶（09 §2 min 语义）；主体维仍有余量
    REQUIRE(l.reserve(0, kUser, 0, 60.0).code == Verdict::Code::Ok);
    {
        const auto lv = l.levels(0, kUser, 0);
        REQUIRE(lv.volume_available == Catch::Approx(40.0));
        REQUIRE_FALSE(lv.volume_limited);
        REQUIRE_FALSE(lv.limited());
    }
    Ledger w(Limits{.burst = {.rate_per_s = 1000.0, .burst = 1000.0},
                    .volume = {.cap = 1000.0, .window_ms = 1000},
                    .world = {.cap = 50.0, .window_ms = 2000}});
    REQUIRE(w.reserve(0, kUser, kWorld, 50.0).code == Verdict::Code::Ok);
    {
        const auto lv = w.levels(0, kUser, kWorld);
        REQUIRE(lv.world_available == Catch::Approx(0.0));
        REQUIRE(lv.world_limited);
        REQUIRE(std::string(lv.degraded_reason()) == "quota:world-exhausted");
        REQUIRE(lv.reset_ms == 2000);   // 世界窗口下一轮
    }

    // 读零副作用：连续读不改变任何状态
    const auto a = w.levels(0, kUser, kWorld);
    const auto b = w.levels(0, kUser, kWorld);
    REQUIRE(a.volume_available == Catch::Approx(b.volume_available));
    REQUIRE(a.world_available == Catch::Approx(b.world_available));
    REQUIRE(a.limited() == b.limited());
}

TEST_CASE("配额水位：窗口滚动后恢复、主体维归因优先于突发", "[unit][quota]") {
    Ledger l(Limits{.burst = {.rate_per_s = 1.0, .burst = 10.0},
                    .volume = {.cap = 10.0, .window_ms = 1000},
                    .world = {.cap = 0.0, .window_ms = 0}});   // 世界维未启用
    REQUIRE(l.reserve(0, kUser, 0, 10.0).code == Verdict::Code::Ok);
    {
        const auto lv = l.levels(0, kUser, 0);
        REQUIRE(lv.volume_limited);   // 窗口耗尽
        REQUIRE(lv.burst_limited);    // 突发桶也见底
        REQUIRE(std::string(lv.degraded_reason()) == "quota:volume-exhausted");   // 归因确定
        REQUIRE(lv.reset_ms == 1000);
    }
    {
        const auto lv = l.levels(1000, kUser, 0);   // 窗口滚动 + 突发按速率回复
        REQUIRE(lv.volume_available == Catch::Approx(10.0));
        REQUIRE_FALSE(lv.volume_limited);
        REQUIRE_FALSE(lv.limited());
    }
    {
        // 世界维未启用时不得报 world_limited（否则读面永远显示降级）
        const auto lv = l.levels(0, kUser, kWorld);
        REQUIRE(lv.world_capacity == 0.0);
        REQUIRE_FALSE(lv.world_limited);
    }
}
