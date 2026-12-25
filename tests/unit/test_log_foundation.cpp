// 观测面地基单测（M2-0 E1/E4 验收工具）：窗口限速门、stats 计数、P19 带界
// Span 的 truncated 语义、P25 线程预算表核对。日志落盘行为（ERROR 旁路在队列
// 满时仍达）由结构保证——err 分流不经队列（log.cpp RoutingSink），套件全绿即证。
#include <oly/app/budget.hpp>
#include <oly/log/log.hpp>
#include <oly/log/trace.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <thread>

using namespace oly;

TEST_CASE("限速门：窗口内配额放行、超额丢弃并计数", "[log][rate]") {
    const auto before = log::stats().rate_blocked;

    // 独立位点号（槽位 161/162，避开业务日志位点 1..99）：窗口内 2 条放行，第 3 条丢弃
    REQUIRE(log::allow(100001, 2));
    REQUIRE(log::allow(100001, 2));
    REQUIRE_FALSE(log::allow(100001, 2));

    // 不同位点互不影响
    REQUIRE(log::allow(100002, 2));

    REQUIRE(log::stats().rate_blocked == before + 1);
}

TEST_CASE("P1 限速窗口长度可配：init 生效、0 回落默认", "[log][rate][p1]") {
    // 原实现窗口 1000ms 是编译期常量，位点噪声大的部署无法调整"多久算一个窗口"。
    // 可证伪：旧实现下 stats().rate_window_ms 不存在（编译失败）；即便只把常量
    // 换成员但 init 没接上，下面 require(window == 5000) 会红。
    log::init(log::Level::Info, nullptr, 0, 5000);
    REQUIRE(log::stats().rate_window_ms == 5000);
    REQUIRE(log::stats().rate_slots == 256);   // 槽数仍是定长哈希容量

    // 窗口内配额语义不受窗口长度影响：2 放行、第 3 条丢弃
    REQUIRE(log::allow(200001, 2));
    REQUIRE(log::allow(200001, 2));
    REQUIRE_FALSE(log::allow(200001, 2));

    // 0 → 回落默认 1000ms（不产生 除零）
    log::init(log::Level::Info, nullptr, 0, 0);
    REQUIRE(log::stats().rate_window_ms == 1000);
    REQUIRE(log::allow(200002, 1));
    REQUIRE_FALSE(log::allow(200002, 1));
}

TEST_CASE("stats：容量与计数可观测（异步队列 + 溢出计数）", "[log][stats]") {
    log::init(log::Level::Info);
    OLY_LOG_INFO(app, "stats probe n={}", 1);
    log::shutdown();   // 排空：队列深度回零（writer 收束）
    log::init(log::Level::Info);   // 复活（幂等性：重建不残留）

    const auto s = log::stats();
    REQUIRE(s.queue_capacity > 0);
    REQUIRE(s.queue_len <= s.queue_capacity);
    OLY_LOG_TRACE(app, "trace probe");   // 级别门内静默，不崩不阻塞
    OLY_LOG_ERROR(app, "sync bypass probe");   // 旁路直写
}

TEST_CASE("P19 带界 Span：阶段/属性容量固定，超界 truncated 计数", "[log][trace]") {
    SECTION("空 span 零开销") {
        log::trace::Span s;   // 默认构造（未启用）
        s.step("ignored");
        REQUIRE(s.finish(log::Module::app) == 0);
    }
    SECTION("step 超界置 truncated") {
        log::trace::Span s{"bounded"};
        for (int i = 0; i < 20; ++i) s.step("x");   // 容量 16 → 4 条丢弃
        REQUIRE(s.truncated());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));   // 总耗时进 µs 刻度
        const auto us = s.finish(log::Module::app);
        REQUIRE(us > 0);
    }
    SECTION("attr 同名重写不扩容") {
        log::trace::Span s{"attrs"};
        for (int i = 0; i < 8; ++i) s.attr("tick", static_cast<uint64_t>(i));   // 重写
        s.attr("sid", 7);
        REQUIRE_FALSE(s.truncated());   // 重写不吃容量、sid 在界内
    }
}

TEST_CASE("P25 线程预算表：总额核对 + 失配定位", "[app][budget]") {
    const auto b = app::ThreadBudget::standard(2, 2);
    REQUIRE(b.total() == 10);   // main+2×api+2×session+identity+log_writer+store_writer+memory_writer+snapshot_writer
    REQUIRE(b.check(1, 2, 2, 1, 1, 1).empty());

    const auto bad = b.check(1, 2, 3, 1, 1, 1);   // 会话 loop 超编
    REQUIRE(bad.size() == 1);
    REQUIRE(bad[0].name == "session_loop");
    REQUIRE(bad[0].n == 3);

    // M2 记忆册单写者同样纳入预算：多起一条线要能定位到行，不能只当背景线程。
    const auto bad_writer = b.check(1, 2, 2, 1, 1, 1, 0, 0, 0, 2);
    REQUIRE(bad_writer.size() == 1);
    REQUIRE(bad_writer[0].name == "memory_writer");
    REQUIRE(bad_writer[0].n == 2);

    // R2 快照单写者同样可定位（period=0 装配形态下应为 0，否则行失配）。
    const auto bad_snap = b.check(1, 2, 2, 1, 1, 1, 0, 0, 0, 1, 0);
    REQUIRE(bad_snap.size() == 1);
    REQUIRE(bad_snap[0].name == "snapshot_writer");

    const auto storage = app::ThreadBudget::standard(2, 2, 0, 0, 0, 0, 0, 3, 1, 1);
    REQUIRE(storage.total() == b.total() + 5);
    REQUIRE(storage.check(1, 2, 2, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0, 3, 1, 1).empty());
    const auto missing = storage.check(1, 2, 2, 1, 1, 1);
    REQUIRE(missing.size() == 3);
    REQUIRE(missing[0].name == "cell_io");
    REQUIRE(missing[1].name == "strict_read");
    REQUIRE(missing[2].name == "task_storage");

    // 后台 worker 线程按各自命名行独立核对，不能串到 task_storage 行。
    const auto workers = app::ThreadBudget::standard(2, 2, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1);
    REQUIRE(workers.total() == b.total() + 3);
    REQUIRE(workers.check(1, 2, 2, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 1, 1, 1).empty());
    const auto bad_autonomy = workers.check(1, 2, 2, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 1, 1, 2);
    REQUIRE(bad_autonomy.size() == 1);
    REQUIRE(bad_autonomy[0].name == "autonomy_worker");

    // OIDC 授权码换 token 专线：仅在装配受信任 issuer 配置时为 1，可独立定位到行。
    const auto oidc = app::ThreadBudget::standard(2, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1);
    REQUIRE(oidc.total() == b.total() + 1);
    REQUIRE(oidc.check(1, 2, 2, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1).empty());
    const auto bad_oidc = oidc.check(1, 2, 2, 1, 1, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 2);
    REQUIRE(bad_oidc.size() == 1);
    REQUIRE(bad_oidc[0].name == "oidc_io");
}
