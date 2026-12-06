// P28 配额租约再平衡（docs/04-engineering.md M2-5 / 提案 §4.3 P28）。
// 不变量：granted + leased_out ≤ self_limit（借入只能吃父的未分配池，不透支）。
// 验收：
//   ① 授予用尽 → 借入被拒（quota:no_headroom），兄弟的授予上限不受影响；
//   ② 租约到期自动归还，归还后 headroom 复原；
//   ③ 消费受 limit + leased 约束，先借后花不越界；
//   ④ 再平衡只在窗口边界发生，且只动未授予余量、不回收已消费。
#include <oly/quota/quota_tree.hpp>

#include <catch2/catch_test_macros.hpp>

using namespace oly;
using namespace oly::quota;

namespace {

constexpr NodeId kRoot = 1;
constexpr NodeId kA = 2;
constexpr NodeId kB = 3;

QuotaTree tree_100_with_40_40() {
    QuotaTree t;
    t.set_root(kRoot, 100);
    REQUIRE(t.add_child(kRoot, kA, 40).has_value());
    REQUIRE(t.add_child(kRoot, kB, 40).has_value());
    return t;
}

}   // namespace

TEST_CASE("P28 授予必须来自父余量（不透支）", "[quota][p28]") {
    QuotaTree t;
    t.set_root(kRoot, 100);
    REQUIRE(t.add_child(kRoot, kA, 60).has_value());
    REQUIRE(t.add_child(kRoot, kB, 40).has_value());
    REQUIRE(t.view(kRoot).headroom == 0);
    // 第三个子要 1 都不行：不变量 granted + leased_out ≤ limit
    REQUIRE_FALSE(t.add_child(kRoot, 99, 1).has_value());
}

TEST_CASE("P28 借入：吃父的未分配池，兄弟授予上限不动", "[quota][p28]") {
    auto t = tree_100_with_40_40();   // 授予 80，headroom 20
    REQUIRE(t.view(kRoot).headroom == 20);

    // A 借 20：成功（正好吃满 headroom）
    REQUIRE(t.borrow(kA, 20, 0, 60'000).has_value());
    REQUIRE(t.view(kA).leased == 20);
    REQUIRE(t.view(kRoot).leased_out == 20);
    REQUIRE(t.view(kRoot).headroom == 0);

    // 再借 1：拒绝（不透支——这是与提案数字那处矛盾的裁决点）
    const auto again = t.borrow(kA, 1, 0, 60'000);
    REQUIRE_FALSE(again.has_value());
    REQUIRE(again.error().code == "quota:no_headroom");

    // B 的授予上限完全没被动（"B 仍 ≥50"的正确读法：兄弟上限不被借用动摇）
    REQUIRE(t.view(kB).limit == 40);
    REQUIRE(t.borrow(kB, 1, 0, 60'000).has_value() == false);
}

TEST_CASE("P28 租约到期自动归还，headroom 复原", "[quota][p28]") {
    auto t = tree_100_with_40_40();
    REQUIRE(t.borrow(kA, 20, 1000, 5000).has_value());   // 到期 = 6000
    REQUIRE(t.view(kRoot).headroom == 0);

    REQUIRE(t.expire(5999) == 0);   // 未到期：不归还
    REQUIRE(t.view(kA).leased == 20);
    REQUIRE(t.expire(6000) == 20);   // 到期：归还
    REQUIRE(t.view(kA).leased == 0);
    REQUIRE(t.view(kRoot).leased_out == 0);
    REQUIRE(t.view(kRoot).headroom == 20);   // 复原
    REQUIRE(t.borrow(kB, 20, 6000, 5000).has_value());
}

TEST_CASE("P28 消费受 limit + leased 约束（先借后花不越界）", "[quota][p28]") {
    auto t = tree_100_with_40_40();
    REQUIRE(t.available(kA) == 40);
    REQUIRE(t.borrow(kA, 20, 0, 0).has_value());   // ttl=0：不自动过期
    REQUIRE(t.available(kA) == 60);

    REQUIRE(t.consume(kA, 55).has_value());
    REQUIRE(t.available(kA) == 5);
    const auto over = t.consume(kA, 10);
    REQUIRE_FALSE(over.has_value());
    REQUIRE(over.error().code == "quota:exhausted");
    REQUIRE(t.consume(kA, 5).has_value());
    REQUIRE(t.available(kA) == 0);
}

TEST_CASE("P28 主动归还（取消/超时）：按 FIFO 核销，不留悬挂", "[quota][p28]") {
    auto t = tree_100_with_40_40();
    REQUIRE(t.borrow(kA, 8, 0, 0).has_value());
    REQUIRE(t.borrow(kA, 12, 0, 0).has_value());
    REQUIRE(t.view(kA).leased == 20);
    REQUIRE(t.view(kA).leases == 2);

    REQUIRE(t.repay(kA, 10, 0) == 10);   // 先还掉第一笔 8，再啃第二笔 2
    REQUIRE(t.view(kA).leased == 10);
    REQUIRE(t.view(kA).leases == 1);
    REQUIRE(t.view(kRoot).leased_out == 10);
    REQUIRE(t.repay(kA, 99, 0) == 10);   // 超还截断到实际未归还量
    REQUIRE(t.view(kA).leased == 0);
    REQUIRE(t.view(kRoot).headroom == 20);
}

TEST_CASE("P28 再平衡只在窗口边界发生，只动未授予余量、不回收已消费", "[quota][p28]") {
    auto t = tree_100_with_40_40();
    // A 先花 30（消费 EMA 上来了），B 没花
    REQUIRE(t.consume(kA, 30).has_value());

    // 首次 rebalance（last=0）→ 执行：pool 20 全给 A（B 的 EMA 为 0）
    REQUIRE(t.rebalance(kRoot, 1000, 10'000));
    REQUIRE(t.view(kA).limit == 60);
    REQUIRE(t.view(kB).limit == 40);
    REQUIRE(t.view(kA).limit >= t.view(kA).consumed);   // 不回收已消费

    // 同一窗口内再调用：空操作（额度不再漂移）
    const auto before_a = t.view(kA).limit;
    REQUIRE_FALSE(t.rebalance(kRoot, 5000, 10'000));
    REQUIRE(t.view(kA).limit == before_a);

    // 下一个窗口：pool 已为 0（全授予）→ 空操作
    REQUIRE_FALSE(t.rebalance(kRoot, 20'000, 10'000));
    REQUIRE(t.view(kA).limit == 60);
}

TEST_CASE("P28 无消费历史时均分余量（确定性：余数给插入序靠前）", "[quota][p28]") {
    QuotaTree t;
    t.set_root(kRoot, 100);
    REQUIRE(t.add_child(kRoot, kA, 20).has_value());
    REQUIRE(t.add_child(kRoot, kB, 20).has_value());
    REQUIRE(t.add_child(kRoot, 99, 20).has_value());   // 授予 60，余 40
    REQUIRE(t.rebalance(kRoot, 0, 1000));              // 40 / 3 = 13 余 1
    REQUIRE(t.view(kA).limit == 34);   // 20+13+1（余数给插入序第一个）
    REQUIRE(t.view(kB).limit == 33);
    REQUIRE(t.view(99).limit == 33);
    REQUIRE(t.view(kRoot).headroom == 0);   // 34+33+33 = 100（不丢额度）
}

TEST_CASE("P28 预留-结算-释放：在途占额不透支，结算不回退已消费", "[quota][p28]") {
    QuotaTree t;
    t.set_root(kRoot, 100);
    REQUIRE(t.add_child(kRoot, kA, 100).has_value());

    REQUIRE(t.reserve(kA, 60).has_value());
    CHECK(t.available(kA) == 40);
    CHECK_FALSE(t.reserve(kA, 50).has_value());   // 在途也算占用

    t.settle(kA, 60, 40);                         // 多退
    CHECK(t.view(kA).consumed == 40);
    CHECK(t.view(kA).reserved == 0);
    CHECK(t.available(kA) == 60);

    REQUIRE(t.reserve(kA, 50).has_value());
    CHECK(t.release(kA, 20) == 20);
    CHECK(t.view(kA).reserved == 30);
    CHECK(t.view(kA).consumed == 40);             // 释放不抹消费
    CHECK(t.available(kA) == 30);
    CHECK(t.release(kA, 999) == 30);              // 超额归还截断到实际
    CHECK(t.view(kA).reserved == 0);
}
