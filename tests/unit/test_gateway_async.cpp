// E3.2 异步网关通道（docs/04-engineering.md）：submit/pump awaitable + reply channel，
// 调用方在独立 loop co_await、网关调用发生在网关 loop（会话 loop 零阻塞）；
// P12 取消基础：取消信号打断队列等待，不伪造完成（operation_aborted）。
//
// ⚠️ 协程写法纪律：**不得用捕获型协程 lambda**（理由见 roundtrip 文件头注释）。
// 所有协程一律自由函数按值收参；需要引用的长寿命对象（Gateway）显式传引用，
// 且调用方保证 join 在对象析构之前。
#include <oly/gateway/async.hpp>
#include <oly/gateway/gateway.hpp>

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/cancellation_signal.hpp>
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

boost::asio::awaitable<std::pair<boost::system::error_code, uint64_t>> do_submit(
    boost::asio::any_io_executor gw_ex, Gateway& gw) {
    CompletionRequest r;
    r.priority = Priority::P0_Interactive;
    r.prompt = "异步测试";
    co_return co_await GatewayAsync::async_submit(gw_ex, gw, std::move(r), 0);
}

boost::asio::awaitable<std::pair<boost::system::error_code, std::optional<Completion>>> do_pump(
    boost::asio::any_io_executor gw_ex, Gateway& gw) {
    co_return co_await GatewayAsync::async_pump(gw_ex, gw, 0);
}

// 取消场景：网关 loop 被占用（先 post 一个阻塞件），调用方 co_await 等待 reply；
// cancellation_signal 发出 terminal 取消 → 等待方收到 operation_aborted。
boost::asio::awaitable<std::pair<boost::system::error_code, uint64_t>> do_cancelled_submit(
    boost::asio::any_io_executor gw_ex, Gateway& gw) {
    CompletionRequest r;
    r.priority = Priority::P0_Interactive;
    r.prompt = "取消测试";
    co_return co_await GatewayAsync::async_submit(gw_ex, gw, std::move(r), 0);
}

// ── 四个测试协程（按值收参，不用捕获 lambda）─────────────────────────
boost::asio::awaitable<void> submit_trip(boost::asio::any_io_executor gw_ex, Gateway& gw,
                                         std::shared_ptr<std::promise<uint64_t>> ref_p) {
    auto [ec, ref] = co_await do_submit(gw_ex, gw);
    REQUIRE_FALSE(ec);
    ref_p->set_value(ref);
}

boost::asio::awaitable<void> pump_trip(boost::asio::any_io_executor gw_ex, Gateway& gw,
                                       std::shared_ptr<std::promise<std::string>> text_p) {
    auto [ec, rep] = co_await do_pump(gw_ex, gw);
    REQUIRE_FALSE(ec);
    REQUIRE(rep.has_value());
    text_p->set_value(rep->text);
}

boost::asio::awaitable<void> cancel_trip(boost::asio::any_io_executor gw_ex, Gateway& gw,
                                         std::shared_ptr<std::promise<std::pair<int, uint64_t>>> done_p) {
    auto [ec, ref] = co_await do_cancelled_submit(gw_ex, gw);
    done_p->set_value({ec ? ec.value() : 0, ref});
}

boost::asio::awaitable<void> deadline_trip(boost::asio::any_io_executor gw_ex, Gateway& gw,
                                           std::shared_ptr<std::promise<int>> done_p) {
    CompletionRequest req;
    req.prompt = "test";
    auto [ec, ref] = co_await GatewayAsync::async_submit(
        gw_ex, gw, std::move(req), 0, std::chrono::milliseconds(50));
    done_p->set_value(ec ? ec.value() : 0);
}

boost::asio::awaitable<void> slow_trip(boost::asio::any_io_executor gw_ex, Gateway& gw,
                                      std::shared_ptr<std::promise<void>> done_p) {
    CompletionRequest req;
    req.prompt = "慢往返";
    auto [ec, ref] = co_await GatewayAsync::async_submit(gw_ex, gw, std::move(req), 0);
    REQUIRE_FALSE(ec);
    REQUIRE(ref != 0);
    done_p->set_value();
}

}   // namespace

TEST_CASE("异步网关：submit/pump awaitable 往返（网关 loop 执行）", "[gateway][async]") {
    FakeProvider prov;
    Gateway gw(prov);
    boost::asio::io_context gw_ctx, caller_ctx;
    auto gw_ex = gw_ctx.get_executor();

    auto ref_p = std::make_shared<std::promise<uint64_t>>();
    auto ref_f = ref_p->get_future();
    boost::asio::co_spawn(caller_ctx, submit_trip(gw_ex, gw, ref_p), boost::asio::detached);

    auto gw_guard = boost::asio::make_work_guard(gw_ctx);
    auto caller_guard = boost::asio::make_work_guard(caller_ctx);
    std::thread gw_thread([&] { gw_ctx.run(); });
    std::thread caller_thread([&] { caller_ctx.run(); });
    REQUIRE(ref_f.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    REQUIRE(ref_f.get() != 0);
    caller_guard.reset();
    gw_guard.reset();
    caller_thread.join();
    gw_thread.join();

    // pump 往返
    boost::asio::io_context gw_ctx2, caller_ctx2;
    auto gw_ex2 = gw_ctx2.get_executor();
    auto text_p = std::make_shared<std::promise<std::string>>();
    auto text_f = text_p->get_future();
    boost::asio::co_spawn(caller_ctx2, pump_trip(gw_ex2, gw, text_p), boost::asio::detached);
    auto g2_guard = boost::asio::make_work_guard(gw_ctx2);
    auto c2_guard = boost::asio::make_work_guard(caller_ctx2);
    std::thread g2([&] { gw_ctx2.run(); });
    std::thread c2([&] { caller_ctx2.run(); });
    REQUIRE(text_f.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    REQUIRE_FALSE(text_f.get().empty());
    c2_guard.reset();
    g2_guard.reset();
    c2.join();
    g2.join();
}

TEST_CASE("异步网关：取消信号打断等待（operation_aborted，不伪造完成）", "[gateway][async][cancel]") {
    FakeProvider prov;
    Gateway gw(prov);
    boost::asio::io_context gw_ctx, caller_ctx;
    auto gw_ex = gw_ctx.get_executor();

    // 占用网关 loop：先 post 一个 sleep 件，令 submit 的 reply 延迟
    boost::asio::post(gw_ex, [] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); });

    boost::asio::cancellation_signal sig;
    auto done_p = std::make_shared<std::promise<std::pair<int, uint64_t>>>();
    auto done_f = done_p->get_future();
    boost::asio::co_spawn(
        caller_ctx, cancel_trip(gw_ex, gw, done_p),
        boost::asio::bind_cancellation_slot(sig.slot(), boost::asio::detached));

    auto gw_guard = boost::asio::make_work_guard(gw_ctx);
    auto caller_guard = boost::asio::make_work_guard(caller_ctx);
    std::thread gw_thread([&] { gw_ctx.run(); });
    std::thread caller_thread([&] { caller_ctx.run(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));   // 确保已进入等待
    sig.emit(boost::asio::cancellation_type::terminal);
    REQUIRE(done_f.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    const auto [ec_val, ref] = done_f.get();
    caller_guard.reset();
    gw_guard.reset();
    // 取消打断等待：channel 关闭（channel_error::closed）或 operation_aborted 均可；
    // 关键是 ref == 0（未收到伪造完成），且非 success。
    REQUIRE(ec_val != 0);
    REQUIRE(ref == 0);
    caller_thread.join();
    gw_thread.join();
    // 取消后网关仍执行了 submit（已投递），但调用方未收到伪造完成 → 计数为 1
    REQUIRE(gw.counters().submitted == 1);
}

// A-EX 回归：网关 loop 被长任务占住时，drive 必须靠 deadline 返回 timed_out，
// 而不是永久挂起会话协程。此前注释声称 8s 兜底但实现无 timer——本测试可证伪。
TEST_CASE("A-EX：网关 loop 卡住时 async_submit 靠 deadline 超时返回", "[gateway-async][aex]") {
    boost::asio::io_context gw_ctx;
    boost::asio::io_context caller_ctx;
    FakeProvider prov;
    gateway::Gateway gw(prov);
    const auto gw_ex = gw_ctx.get_executor();

    // 占住网关 loop 250ms；调用方 deadline 仅 50ms → 必然先超时
    boost::asio::post(gw_ex, [] { std::this_thread::sleep_for(std::chrono::milliseconds(250)); });

    auto done_p = std::make_shared<std::promise<int>>();   // ec.value()
    auto done_f = done_p->get_future();
    boost::asio::co_spawn(caller_ctx, deadline_trip(gw_ex, gw, done_p), boost::asio::detached);

    auto gw_guard = boost::asio::make_work_guard(gw_ctx);
    auto caller_guard = boost::asio::make_work_guard(caller_ctx);
    std::thread gw_thread([&] { gw_ctx.run(); });
    std::thread caller_thread([&] { caller_ctx.run(); });

    // 必须在网关占用结束(250ms)之前就返回；给 1.5s 测试上界留出调度余量
    REQUIRE(done_f.wait_for(std::chrono::milliseconds(1500)) == std::future_status::ready);
    const int ec_val = done_f.get();
    CHECK(ec_val == boost::asio::error::timed_out);

    caller_guard.reset();
    gw_guard.reset();
    caller_thread.join();
    gw_thread.join();
}

// R8 埋点自检：慢往返必须**可观测**（计数 + WARN 归因）。
// 防的是"偶发 5s 只有体感没有证据"：网关 loop 被占满时，无 deadline 的调用会
// 一直等到占位结束——这条用例让等待必然超过 kSlowTripMs，断言计数确实增长。
TEST_CASE("R8 埋点：慢往返计数并给出归因", "[gateway-async][aex][slow]") {
    const auto before = GatewayAsync::slow_trips();

    boost::asio::io_context gw_ctx, caller_ctx;
    FakeProvider prov;
    gateway::Gateway gw(prov);
    const auto gw_ex = gw_ctx.get_executor();

    // 占住网关 loop 1.2s（> kSlowTripMs=1000）；调用方无 deadline → 必然等满
    boost::asio::post(gw_ex, [] { std::this_thread::sleep_for(std::chrono::milliseconds(1200)); });

    auto done_p = std::make_shared<std::promise<void>>();
    auto done_f = done_p->get_future();
    boost::asio::co_spawn(caller_ctx, slow_trip(gw_ex, gw, done_p), boost::asio::detached);

    auto gw_guard = boost::asio::make_work_guard(gw_ctx);
    auto caller_guard = boost::asio::make_work_guard(caller_ctx);
    std::thread gw_thread([&] { gw_ctx.run(); });
    std::thread caller_thread([&] { caller_ctx.run(); });

    REQUIRE(done_f.wait_for(std::chrono::seconds(6)) == std::future_status::ready);

    caller_guard.reset();
    gw_guard.reset();
    caller_thread.join();
    gw_thread.join();

    REQUIRE(GatewayAsync::slow_trips() > before);   // 埋点确实记到了这次慢往返
}
