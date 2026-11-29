// P14 宿主级持久排程的验收测试。
// 提案验收：时钟跳跃与重启，投递次数/回执/任务状态一致；读任务不唤醒会话。
// 另覆盖：停机错过间隔合并为一次最新投递、乐观并发、归档归属不变、
// 编解码往返与损坏拒绝。
#include <oly/schedule/schedule.hpp>

#include <catch2/catch_test_macros.hpp>

#include <set>

using namespace oly;
using namespace oly::schedule;

namespace {

Task cmd_task(std::string owner, Timing timing, std::string payload = "narration") {
    return Task{.id = 0,
                .owner = std::move(owner),
                .timing = timing,
                .kind = TaskKind::Command,
                .payload = std::move(payload),
                .revision = 0,
                .last_delivered = 0,
                .cancelled = false};
}

Timing at(uint64_t tick) { return Timing{.type = TimeType::AtTick, .at_tick = tick, .every_ticks = 0, .from_tick = 0}; }
Timing every(uint64_t interval, uint64_t anchor = 0) {
    return Timing{.type = TimeType::EveryTicks, .at_tick = 0, .every_ticks = interval, .from_tick = anchor};
}

std::set<uint64_t> due_ticks(const std::vector<Receipt>& rs) {
    std::set<uint64_t> out;
    for (const auto& r : rs) out.insert(r.due_tick);
    return out;
}

}   // namespace

TEST_CASE("P14 AtTick：到点投一次，时钟跳跃逐个投递", "[p14]") {
    ScheduleHost host;
    auto t1 = host.add(cmd_task("sess:a", at(10)));
    auto t2 = host.add(cmd_task("sess:a", at(20)));
    auto t3 = host.add(cmd_task("sess:b", at(30)));
    REQUIRE(t1.has_value());   // Catch2 断言内禁 &&（分解写）
    REQUIRE(t2.has_value());
    REQUIRE(t3.has_value());

    // 未到点不投
    CHECK(host.run_due(9).empty());
    // 到点 10：恰好一次
    auto r = host.run_due(10);
    REQUIRE(r.size() == 1);
    CHECK(r[0].task_id == 1);
    CHECK(r[0].due_tick == 10);
    CHECK(r[0].wake);   // 命令任务唤醒会话
    // 同拍再跑：不重发（回执=入队确认，投递幂等）
    CHECK(host.run_due(10).empty());

    // 时钟跳跃：10 → 35 一次跨越 20/30 两个绝对到点，各投一次
    auto jumped = host.run_due(35);
    REQUIRE(jumped.size() == 2);
    CHECK(due_ticks(jumped) == std::set<uint64_t>{20, 30});
    // 已到点的绝对任务再跑为空
    CHECK(host.run_due(100).empty());

    // 回执 = "命令已入会话队列"，与模型回复无关：模块层只产出回执，不追决策
    CHECK(host.find(3)->owner == "sess:b");   // 归属保留（迁移/归档不改 owner）
}

TEST_CASE("P14 EveryTicks：停机错过的间隔合并为一次最新投递，网格不漂移", "[p14]") {
    ScheduleHost host;
    auto t = host.add(cmd_task("sess:a", every(10, 0)));   // 网格 10,20,30,...
    REQUIRE(t.has_value());

    // 正常逐拍
    auto r10 = host.run_due(10);
    REQUIRE(r10.size() == 1);
    CHECK(r10[0].due_tick == 10);
    CHECK(host.run_due(15).empty());   // 半格不投

    // 时钟大跳：10 → 97，错过 20/30/.../90，合并为一条 due=90（网格最新）
    auto jumped = host.run_due(97);
    REQUIRE(jumped.size() == 1);
    CHECK(jumped[0].due_tick == 90);
    // 不补发历史间隔：再跑为空
    CHECK(host.run_due(97).empty());

    // 之后恢复网格：100 到点（不漂移到 97+10）
    auto r100 = host.run_due(100);
    REQUIRE(r100.size() == 1);
    CHECK(r100[0].due_tick == 100);
    CHECK(host.run_due(109).empty());
    auto r110 = host.run_due(110);
    REQUIRE(r110.size() == 1);
    CHECK(r110[0].due_tick == 110);
}

TEST_CASE("P14 读任务不唤醒会话", "[p14]") {
    ScheduleHost host;
    Task read = cmd_task("sess:a", every(5));
    read.kind = TaskKind::Read;
    read.payload = "metrics.snapshot";
    auto t = host.add(read);
    REQUIRE(t.has_value());

    auto r = host.run_due(5);
    REQUIRE(r.size() == 1);
    CHECK_FALSE(r[0].wake);   // 读任务：随拍投递，不开新拍
    CHECK(host.run_due(10)[0].wake == false);
}

TEST_CASE("P14 乐观并发与作废", "[p14]") {
    ScheduleHost host;
    auto t = host.add(cmd_task("sess:a", every(10)));
    REQUIRE(t.has_value());
    const uint64_t id = t->id;
    const uint64_t rev0 = t->revision;

    // revision 不符拒绝
    auto stale = host.update_timing(id, rev0 + 99, every(20));
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error().code == "schedule:stale-revision");

    // 成功变更：revision+1，网格按新间隔走
    auto ok = host.update_timing(id, rev0, every(20));
    REQUIRE(ok.has_value());
    CHECK(ok->revision == rev0 + 1);
    CHECK(host.run_due(20).size() == 1);   // 新网格 20 到点
    CHECK(host.run_due(25).empty());       // 旧网格 30 不再投

    // 作废后再变更拒绝；作废后不投递
    const uint64_t rev1 = host.find(id)->revision;
    auto c = host.cancel(id, rev1);
    REQUIRE(c.has_value());
    auto after = host.update_timing(id, c->revision, every(30));
    REQUIRE_FALSE(after.has_value());
    CHECK(after.error().code == "schedule:cancelled");
    CHECK(host.run_due(100).empty());
    CHECK(host.live_count() == 0);   // 作废不计活任务（条目保留在表里）

    // 作废重复拒绝
    auto twice = host.cancel(id, c->revision);
    REQUIRE_FALSE(twice.has_value());
    CHECK(twice.error().code == "schedule:cancelled");
}

TEST_CASE("P14 重启恢复：游标随表走，投递次数跨重启一致", "[p14]") {
    // 参照：全程直跑的投递序列
    ScheduleHost ref;
    REQUIRE(ref.add(cmd_task("sess:a", at(15))).has_value());
    REQUIRE(ref.add(cmd_task("sess:b", every(10, 5))).has_value());   // 网格 15,25,35,...
    std::vector<uint64_t> ref_d;
    for (uint64_t now = 1; now <= 60; ++now) {
        for (const auto& r : ref.run_due(now)) ref_d.push_back(r.due_tick);
    }
    REQUIRE_FALSE(ref_d.empty());

    // 中途重启：跑到 37 收集前半段，快照，重建，跑完后半段
    ScheduleHost host;
    REQUIRE(host.add(cmd_task("sess:a", at(15))).has_value());
    REQUIRE(host.add(cmd_task("sess:b", every(10, 5))).has_value());
    std::vector<uint64_t> first_half;
    for (uint64_t now = 1; now <= 37; ++now) {
        for (const auto& r : host.run_due(now)) first_half.push_back(r.due_tick);
    }

    auto restored = ScheduleHost::restore(host.encode_state());
    REQUIRE(restored.has_value());
    CHECK(restored->live_count() == 2);
    CHECK(restored->next_id() == host.next_id());

    // 恢复后重跑已投区间：零重发（游标持久化的意义）
    for (uint64_t now = 1; now <= 37; ++now) CHECK(restored->run_due(now).empty());

    std::vector<uint64_t> second_half;
    for (uint64_t now = 38; now <= 60; ++now) {
        for (const auto& r : restored->run_due(now)) second_half.push_back(r.due_tick);
    }
    // 前半 + 后半 = 参照全程（次数与内容一致）
    std::vector<uint64_t> combined = first_half;
    combined.insert(combined.end(), second_half.begin(), second_half.end());
    REQUIRE(combined.size() == ref_d.size());
    for (std::size_t i = 0; i < combined.size(); ++i) {
        CHECK(combined[i] == ref_d[i]);
    }
}

TEST_CASE("P14 编解码损坏拒绝 + 归档归属不变", "[p14]") {
    ScheduleHost host;
    auto t = host.add(cmd_task("sess:a", at(42)));
    REQUIRE(t.has_value());
    REQUIRE(host.add(cmd_task("sess:b", every(7, 3))).has_value());
    REQUIRE(host.cancel(t->id, t->revision).has_value());

    // 作废条目也持久化（审计保留），恢复后不投递
    auto back = ScheduleHost::restore(host.encode_state());
    REQUIRE(back.has_value());
    CHECK(back->find(t->id)->cancelled);
    CHECK(back->live_count() == 1);
    // 间隔任务网格 = 3+7k：首拍 10 未到不投；101 在网格上（94 之前的错过区间合并）
    CHECK(back->run_due(9).empty());
    auto r = back->run_due(101);
    REQUIRE(r.size() == 1);
    CHECK(r[0].owner == "sess:b");              // 归属跨重启不变
    CHECK(r[0].due_tick == 101);

    // 截断状态 → 拒绝（宁拒勿猜）
    auto full = host.encode_state();
    auto truncated = ScheduleHost::restore(std::span(full.data(), full.size() / 2));
    REQUIRE_FALSE(truncated.has_value());
    CHECK(truncated.error().code == "schedule:corrupt-state");

    // 非法任务拒绝：空 owner / 空 payload / 0 间隔
    auto bad1 = host.add(cmd_task("", at(1)));
    auto bad2 = host.add(cmd_task("s", at(1), ""));
    auto bad3 = host.add(cmd_task("s", every(0)));
    CHECK_FALSE(bad1.has_value());
    CHECK_FALSE(bad2.has_value());
    CHECK_FALSE(bad3.has_value());
}

TEST_CASE("P14 next_due_tick 供调度器排程", "[p14]") {
    ScheduleHost host;
    CHECK(host.next_due_tick().has_value() == false);
    REQUIRE(host.add(cmd_task("s", at(50))).has_value());
    REQUIRE(host.add(cmd_task("s", every(10, 5))).has_value());   // 首拍 15
    CHECK(host.next_due_tick() == 15);
    (void)host.run_due(15);
    CHECK(host.next_due_tick() == 25);
    // AtTick 投完即完；EveryTicks 活任务恒有下期（55 已投，下期 65）
    (void)host.run_due(60);
    CHECK(host.next_due_tick() == 65);
}
