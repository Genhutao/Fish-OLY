// 轮式调度器：到期批 / 幂等重排 / 摘除 / 过期插入 / 溢出表回收 / 时钟不回拨
#include <oly/exec/beat_pump.hpp>
#include <oly/exec/tick_wheel.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <vector>

namespace {
bool contains(const std::vector<uint64_t>& v, uint64_t k) {
    return std::find(v.begin(), v.end(), k) != v.end();
}
}   // namespace

TEST_CASE("到期会话整批返回且一拍只出现一次", "[exec][wheel]") {
    oly::exec::TickWheel w;

    w.insert(1, 400);   // 4 拍后到期
    w.insert(2, 400);
    w.insert(3, 700);

    auto due = w.advance(400);
    REQUIRE(due.size() == 2);
    REQUIRE(contains(due, 1));
    REQUIRE(contains(due, 2));
    REQUIRE_FALSE(contains(due, 3));

    // 同拍再推进：无重复
    REQUIRE(w.advance(450).empty());

    auto due2 = w.advance(700);
    REQUIRE(due2.size() == 1);
    REQUIRE(contains(due2, 3));
    REQUIRE(w.size() == 0);   // 到期即出索引
}

TEST_CASE("幂等重排：旧截止作废", "[exec][wheel]") {
    oly::exec::TickWheel w;
    w.insert(9, 5000);
    w.insert(9, 1200);   // 重排提前

    REQUIRE(w.advance(1500).size() == 1);   // 在 1200 拍到期
    REQUIRE(w.advance(5500).empty());       // 5000 拍不再触发
}

TEST_CASE("remove 摘除（导演暂停 = 摘槽）", "[exec][wheel]") {
    oly::exec::TickWheel w;
    w.insert(7, 600);
    w.remove(7);
    REQUIRE_FALSE(w.scheduled(7));
    REQUIRE(w.advance(1000).empty());
}

TEST_CASE("过期插入立即返回", "[exec][wheel]") {
    oly::exec::TickWheel w;
    w.advance(1000);   // 推进至 1000ms
    w.insert(5, 200);  // deadline 已过 → 立即到期
    auto due = w.advance(1001);
    REQUIRE(due.size() == 1);
    REQUIRE(contains(due, 5));
}

TEST_CASE("溢出表：窗口外截止时间自动回收", "[exec][wheel]") {
    oly::exec::TickWheel w;   // 2048 槽 × 100ms = 204.8s 窗口
    w.insert(8, 500'000);     // ~500s，远超窗口
    REQUIRE(w.advance(400'000).empty());
    auto due = w.advance(500'100);
    REQUIRE(due.size() == 1);
    REQUIRE(contains(due, 8));
}

TEST_CASE("时钟回拨被忽略", "[exec][wheel]") {
    oly::exec::TickWheel w;
    w.insert(4, 1000);
    REQUIRE(w.advance(1100).size() == 1);
    REQUIRE(w.advance(500).empty());   // 回拨：无操作
}

TEST_CASE("规模冒烟：20 万会话插入与推进", "[exec][wheel][perf]") {
    oly::exec::TickWheel w;
    uint64_t now = 0;
    for (uint64_t k = 0; k < 200'000; ++k) w.insert(k, now + 4000 + (k % 5) * 100);
    REQUIRE(w.size() == 200'000);

    std::size_t total = 0;
    for (int beat = 0; beat < 5; ++beat) {
        now += 1000;
        total += w.advance(now).size();
    }
    REQUIRE(total == 200'000);
}

// 拍泵的单拍逻辑走同步直调：不建 io_context、不造假 timer、不 sleep，
// 避免测试里出现第二套调度语义（上一版正是因此死等）。
TEST_CASE("拍位点与计数", "[exec][beat]") {
    const auto t0 = std::chrono::steady_clock::time_point{};
    oly::exec::BeatStats stats;
    std::vector<uint64_t> seen;
    auto on_beat = [&seen](uint64_t now_ms) { seen.push_back(now_ms); };

    REQUIRE(oly::exec::beat_once(t0, t0 + std::chrono::milliseconds(0), on_beat, stats) == 0u);
    REQUIRE(oly::exec::beat_once(t0, t0 + std::chrono::milliseconds(100), on_beat, stats) == 100u);
    REQUIRE(oly::exec::beat_once(t0, t0 + std::chrono::milliseconds(250), on_beat, stats) == 250u);

    REQUIRE(seen.size() == 3);
    REQUIRE(seen[0] == 0u);
    REQUIRE(seen[1] == 100u);
    REQUIRE(seen[2] == 250u);
    REQUIRE(stats.beats == 3);
    REQUIRE(stats.faults == 0);
}

TEST_CASE("回调异常不杀拍", "[exec][beat]") {
    const auto t0 = std::chrono::steady_clock::time_point{};
    oly::exec::BeatStats stats;
    std::vector<uint64_t> seen;
    int calls = 0;
    auto on_beat = [&calls, &seen](uint64_t now_ms) {
        ++calls;
        if (calls == 2) throw std::runtime_error("宿主处理器抛错");   // 第二拍模拟宿主失败
        seen.push_back(now_ms);
    };

    for (int k = 0; k < 4; ++k) {
        const auto now = t0 + std::chrono::milliseconds(100 * k);
        REQUIRE(oly::exec::beat_once(t0, now, on_beat, stats) == static_cast<std::uint64_t>(100 * k));
    }

    REQUIRE(calls == 4);        // 异常拍之后拍泵继续
    REQUIRE(stats.beats == 4);  // 异常拍也计入总拍数
    REQUIRE(stats.faults == 1);
    REQUIRE(seen.size() == 3);  // 抛错那拍不记位点
    REQUIRE(seen[1] == 200u);    // 第 3、4 拍位点不受异常影响
    REQUIRE(seen[2] == 300u);
}

TEST_CASE("慢拍不叠拍", "[exec][beat]") {
    const auto t0 = std::chrono::steady_clock::time_point{};
    oly::exec::BeatStats stats;
    bool inside = false;
    uint64_t work = 0;
    auto on_beat = [&inside, &work](uint64_t) {
        // 断言失败会以异常形式抛出，被 beat_once 吞成 fault；故下方同时校 faults == 0
        REQUIRE_FALSE(inside);
        inside = true;
        for (int k = 0; k < 1000; ++k) ++work;   // 拍内耗时（同步累加，不 sleep）
        inside = false;
    };

    for (int k = 0; k < 5; ++k) {
        oly::exec::beat_once(t0, t0 + std::chrono::milliseconds(100 * k), on_beat, stats);
    }

    REQUIRE_FALSE(inside);
    REQUIRE(work == 5000u);     // 每拍都完整跑完
    REQUIRE(stats.beats == 5);
    REQUIRE(stats.faults == 0);   // 零重入
}

TEST_CASE("faults 计数只增不减", "[exec][beat]") {
    const auto t0 = std::chrono::steady_clock::time_point{};
    oly::exec::BeatStats stats;
    int calls = 0;
    auto on_beat = [&calls](uint64_t) {
        ++calls;
        if (calls <= 3) throw std::runtime_error("连续失败");
    };

    for (int k = 0; k < 4; ++k) {
        oly::exec::beat_once(t0, t0 + std::chrono::milliseconds(50 * k), on_beat, stats);
    }

    REQUIRE(stats.faults == 3);
    REQUIRE(stats.beats == 4);   // 3 拍异常 + 1 拍正常，计数不清零
}
