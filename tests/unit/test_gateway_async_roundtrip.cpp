// A-EX 项 1：一次往返完成「受理 + 驱动」（网关 submit+pump 合并）。
//
// 背景：DeliberationDriver::async_tick 原为 async_submit 后紧跟 async_pump，
// 两次 drive = 两个 channel + 两个协程帧 + 两份 std::function 分配，每拍每角色
// 各来一遍。而「提交后立刻驱动」本就是同一个原子动作（同步通路 submit();pump();
// 也是连着写的），拆成两趟没有任何语义收益。
//
// 可证伪性：
//   ① 语义等价——rejected / result 与「async_submit 后 async_pump」逐项一致；
//   ② 拒绝与超时可区分——调用方要能分辨「我不该发」与「发了没回应」；
//   ③ 拒绝分支不驱动（同同步通路语义），故 completed 只计受理成功的那件。
//
// ⚠️ 协程写法纪律：**不得用捕获型协程 lambda**
//   `co_spawn(ctx, [&]() -> awaitable<void>{...}(), detached)` 里的临时 lambda
//   在 co_spawn 表达式结束后即销毁，协程帧保存的 `this` 随之悬垂——Release O2 下
//   必踩内存（本文件曾因此稳定 SIGSEGV）。协程一律用**自由函数按值收参**：
//   参数被拷进协程帧，生命周期与帧一致；需要引用的长寿命对象显式传引用，
//   且调用方保证 join 在对象析构之前。
#include <oly/gateway/async.hpp>
#include <oly/gateway/gateway.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <utility>

using namespace oly;
using namespace oly::gateway;

namespace {

using TripResult = std::pair<int, bool>;   // (ec.value, rejected)

boost::asio::awaitable<void> roundtrip_once(boost::asio::any_io_executor gw_ex, Gateway& gw,
                                            std::shared_ptr<std::promise<TripResult>> done_p) {
    CompletionRequest r;
    r.priority = Priority::P0_Interactive;
    r.prompt = "合并往返测试";
    auto trip = co_await GatewayAsync::async_submit_pump(gw_ex, gw, std::move(r), 0);
    const int ec = trip.ec ? trip.ec.value() : 0;
    if (!trip.ec && !trip.rejected) {
        REQUIRE(trip.result.has_value());
        REQUIRE(trip.result->ok);
        REQUIRE_FALSE(trip.result->text.empty());
    }
    done_p->set_value({ec, trip.rejected});
}

boost::asio::awaitable<void> roundtrip_reject(boost::asio::any_io_executor gw_ex, Gateway& gw,
                                              std::shared_ptr<std::promise<bool>> done_p) {
    // ① 不需要能力 → 受理并完成
    CompletionRequest a;
    a.priority = Priority::P0_Interactive;
    a.prompt = "第一件";
    auto t1 = co_await GatewayAsync::async_submit_pump(gw_ex, gw, std::move(a), 0);
    REQUIRE_FALSE(t1.ec);
    REQUIRE_FALSE(t1.rejected);
    REQUIRE(t1.result.has_value());

    // ② 需要 Vision → 不受理：rejected=true 且 ec 为空（不是超时）
    CompletionRequest b;
    b.priority = Priority::P0_Interactive;
    b.prompt = "第二件";
    b.need.need(CapKind::Vision);
    auto t2 = co_await GatewayAsync::async_submit_pump(gw_ex, gw, std::move(b), 0);
    REQUIRE_FALSE(t2.ec);   // 拒绝不是超时
    REQUIRE(t2.rejected);   // 且被明确标记
    REQUIRE_FALSE(t2.result.has_value());
    done_p->set_value(t2.rejected);
}

}   // namespace

TEST_CASE("A-EX：async_submit_pump 一次往返（受理+驱动合并）", "[gateway-async][aex]") {
    FakeProvider prov;
    Gateway gw(prov);
    boost::asio::io_context gw_ctx, caller_ctx;
    const auto gw_ex = gw_ctx.get_executor();

    auto done_p = std::make_shared<std::promise<TripResult>>();
    auto done_f = done_p->get_future();
    boost::asio::co_spawn(caller_ctx, roundtrip_once(gw_ex, gw, done_p),
                          boost::asio::detached);

    auto gw_guard = boost::asio::make_work_guard(gw_ctx);
    auto caller_guard = boost::asio::make_work_guard(caller_ctx);
    std::thread gw_thread([&] { gw_ctx.run(); });
    std::thread caller_thread([&] { caller_ctx.run(); });
    REQUIRE(done_f.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    const auto [ec_val, rejected] = done_f.get();
    caller_guard.reset();
    gw_guard.reset();
    caller_thread.join();
    gw_thread.join();

    REQUIRE(ec_val == 0);
    REQUIRE_FALSE(rejected);
    REQUIRE(gw.counters().submitted == 1);
    REQUIRE(gw.counters().completed == 1);
    REQUIRE(prov.calls() == 1);
}

TEST_CASE("A-EX：async_submit_pump 拒绝分支与超时可区分", "[gateway-async][aex]") {
    FakeProvider prov;
    // 用能力闸制造确定性拒绝：Vision 声明 Unavailable，需要 Vision 的调用必被
    // fail-closed 拒（P07）。不用车道满——async_submit_pump 提交后立刻 pump，
    // 车道随即清空，下一件照样能进，制造不出稳定拒绝。
    ProviderCaps caps;
    caps.set(CapKind::Vision, CapLevel::Unavailable);
    prov.set_caps(caps);
    Gateway gw(prov);
    boost::asio::io_context gw_ctx, caller_ctx;
    const auto gw_ex = gw_ctx.get_executor();

    auto done_p = std::make_shared<std::promise<bool>>();   // 第二件的 rejected
    auto done_f = done_p->get_future();
    boost::asio::co_spawn(caller_ctx, roundtrip_reject(gw_ex, gw, done_p),
                          boost::asio::detached);

    auto gw_guard = boost::asio::make_work_guard(gw_ctx);
    auto caller_guard = boost::asio::make_work_guard(caller_ctx);
    std::thread gw_thread([&] { gw_ctx.run(); });
    std::thread caller_thread([&] { caller_ctx.run(); });
    REQUIRE(done_f.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    REQUIRE(done_f.get());
    caller_guard.reset();
    gw_guard.reset();
    caller_thread.join();
    gw_thread.join();

    REQUIRE(gw.counters().capability_denied == 1);
    REQUIRE(gw.counters().completed == 1);   // 被拒的那件不驱动
}
