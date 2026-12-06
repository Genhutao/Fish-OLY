// Gateway coroutine admission, keyed completion, and legacy pump compatibility.
#include <oly/gateway/async.hpp>
#include <oly/gateway/gateway.hpp>

#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <future>
#include <map>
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

namespace {

namespace net = boost::asio;

class ControlledProvider final : public LLMProvider {
public:
    struct Slot {
        Ready ready;
        std::optional<Completion> result;
    };
    std::map<std::string, uint64_t> attempts;
    std::map<uint64_t, Slot> slots;
    int takes = 0;
    int aborts = 0;
    bool native = true;

    std::string name() const override { return "controlled"; }
    Completion complete(const CompletionRequest&) override { return {}; }
    bool notifies_ready() const noexcept override { return native; }
    bool begin(const CompletionRequest& req, uint64_t ref) override {
        return begin_notified(req, ref, {});
    }
    bool begin_notified(const CompletionRequest& req, uint64_t ref, Ready ready) override {
        attempts.emplace(req.prompt, ref);
        slots.emplace(ref, Slot{std::move(ready), std::nullopt});
        return true;
    }
    std::optional<Completion> take(uint64_t ref) override {
        ++takes;
        const auto it = slots.find(ref);
        if (it == slots.end() || !it->second.result) return std::nullopt;
        auto out = std::move(it->second.result);
        slots.erase(it);
        return out;
    }
    void abort(uint64_t ref) override {
        ++aborts;
        slots.erase(ref);
    }
    void reply(const std::string& prompt) {
        auto& s = slots.at(attempts.at(prompt));
        Completion c;
        c.ok = true;
        c.text = prompt;
        c.tokens_in = 2;
        c.tokens_out = 3;
        s.result = std::move(c);
        if (s.ready) s.ready();
    }
};

class CountingGrant final : public quota::GrantMeter {
public:
    int reserves = 0;
    int releases = 0;
    int settles = 0;
    uint64_t used = 0;
    quota::GrantVerdict reserve(uint64_t, uint64_t want) override {
        ++reserves;
        return {quota::GrantVerdict::Code::Ok, want};
    }
    void settle(uint64_t, uint64_t, uint64_t actual) override {
        ++settles;
        used += actual;
    }
    void release(uint64_t, uint64_t) override { ++releases; }
};

CompletionRequest request(std::string prompt) {
    CompletionRequest req;
    req.priority = Priority::P0_Interactive;
    req.prompt = std::move(prompt);
    return req;
}

struct TripCapture {
    std::exception_ptr error;
    std::optional<GatewayAsync::RoundTrip> value;
    auto handler() {
        return [this](std::exception_ptr e, GatewayAsync::RoundTrip trip) {
            error = std::move(e);
            value = std::move(trip);
        };
    }
    const GatewayAsync::RoundTrip& get() const {
        if (error) std::rethrow_exception(error);
        REQUIRE(value);
        return *value;
    }
};

void drain(net::io_context& io) {
    if (io.stopped()) io.restart();
    io.poll();
}

} // namespace

TEST_CASE("Keyed gateway replies can finish in reverse order and bypass manual pump",
          "[gateway-async]") {
    net::io_context owner, caller;
    ControlledProvider prov;
    TripCapture first, second;
    Gateway gw(prov);
    net::co_spawn(caller, GatewayAsync::async_complete(owner.get_executor(), gw, request("A"), 0),
                  first.handler());
    net::co_spawn(caller, GatewayAsync::async_complete(owner.get_executor(), gw, request("B"), 0),
                  second.handler());
    drain(caller);
    drain(owner);
    REQUIRE(prov.attempts.size() == 2);
    REQUIRE(prov.takes == 0);  // Native sends are not polled while pending.

    const auto manual = gw.submit(request("manual"));
    REQUIRE(manual != 0);
    REQUIRE_FALSE(gw.pump(0));  // Begin only the manual request.
    prov.reply("B");
    prov.reply("manual");
    const auto out = gw.pump(0);  // B has arrived but cannot be stolen.
    REQUIRE(out);
    CHECK(out->request_ref == manual);
    CHECK(out->text == "manual");
    drain(owner);
    drain(caller);
    REQUIRE_FALSE(first.value);
    REQUIRE(second.get().result);
    CHECK(second.get().result->text == "B");

    prov.reply("A");
    drain(owner);
    drain(caller);
    REQUIRE(first.get().result);
    CHECK(first.get().result->text == "A");
    CHECK(first.get().request_ref == first.get().result->request_ref);
    CHECK(second.get().request_ref == second.get().result->request_ref);
    CHECK(first.get().request_ref != second.get().request_ref);
    CHECK(gw.counters().completed == 3);
    CHECK_FALSE(gw.pump(0));
}

TEST_CASE("Cancelled keyed caller discards late reply but settles it exactly once",
          "[gateway-async]") {
    net::io_context owner, caller;
    net::cancellation_signal cancel;
    ControlledProvider prov;
    CountingGrant grant;
    quota::Limits limits;
    limits.burst.burst = 1000;
    limits.volume = {1000, 60000};
    quota::Ledger ledger(limits);
    TripCapture done;
    Gateway gw(prov, {}, &ledger, nullptr, &grant);
    auto req = request("late");
    req.on_behalf_of = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    req.deadline_ms = 60000;
    net::co_spawn(caller, GatewayAsync::async_complete(owner.get_executor(), gw, std::move(req), 0),
                  net::bind_cancellation_slot(cancel.slot(), done.handler()));
    drain(caller);
    drain(owner);
    REQUIRE(prov.attempts.contains("late"));
    REQUIRE(grant.reserves == 1);

    cancel.emit(net::cancellation_type::terminal);
    drain(caller);
    CHECK(done.get().ec == net::error::operation_aborted);
    CHECK(done.get().request_ref != 0);
    CHECK_FALSE(done.get().result);
    drain(owner);
    CHECK(grant.settles == 0);
    CHECK(grant.releases == 0);

    prov.reply("late");
    drain(owner);
    drain(caller);
    CHECK(grant.settles == 1);
    CHECK(grant.used == 5);
    CHECK(grant.releases == 0);
    CHECK(gw.counters().completed == 1);
    CHECK_FALSE(gw.pump(0));
    CHECK_FALSE(done.get().result);
}

TEST_CASE("Legacy inflight expiry releases only its own quota reservation", "[gateway-async]") {
    ControlledProvider prov;
    CountingGrant grant;
    quota::Limits limits;
    limits.burst.burst = 1000;
    limits.volume = {1000, 60000};
    quota::Ledger ledger(limits);
    Gateway gw(prov, {}, &ledger, nullptr, &grant);
    auto a = request("A");
    a.on_behalf_of = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    a.max_tokens = 9;
    auto b = a;
    b.prompt = "B";
    a.deadline_ms = 1;
    const auto ref = gw.submit(a, 0);
    REQUIRE(ref != 0);
    REQUIRE(gw.submit(b, 0) != 0);
    REQUIRE_FALSE(gw.pump(0));
    REQUIRE_FALSE(gw.pump(0));

    const auto expired = gw.pump(1);
    REQUIRE(expired);
    CHECK(expired->request_ref == ref);
    CHECK(expired->error_type == "deadline");
    CHECK(prov.aborts == 1);
    CHECK(grant.releases == 1);
    CHECK(grant.settles == 0);
    CHECK(ledger.levels(1, a.on_behalf_of.key(), 0).volume_available == 990);
    prov.reply("B");
    REQUIRE(gw.pump(1));
    CHECK(grant.settles == 1);
    CHECK(ledger.levels(1, a.on_behalf_of.key(), 0).volume_available == 995);
}

TEST_CASE("Keyed legacy adapter only needs gateway fallback progression", "[gateway-async]") {
    using namespace std::chrono_literals;
    net::io_context owner, caller;
    ControlledProvider prov;
    prov.native = false;
    TripCapture done;
    Gateway gw(prov);
    net::co_spawn(caller,
                  GatewayAsync::async_complete(owner.get_executor(), gw, request("legacy"), 0, 5s),
                  done.handler());
    drain(caller);
    drain(owner);
    REQUIRE(prov.attempts.contains("legacy"));
    prov.reply("legacy");
    owner.run_for(250ms);
    drain(caller);
    REQUIRE(done.get().result);
    CHECK(done.get().result->text == "legacy");
    CHECK(owner.stopped());  // No fallback timer remains once the last item settles.
}

TEST_CASE("Destroying a quiescent gateway aborts registered waits", "[gateway-async]") {
    net::io_context owner, caller;
    ControlledProvider prov;
    TripCapture done;
    auto gw = std::make_unique<Gateway>(prov);
    net::co_spawn(caller, GatewayAsync::async_complete(owner.get_executor(), *gw,
                  request("shutdown"), 0), done.handler());
    drain(caller);
    drain(owner);
    REQUIRE(prov.attempts.contains("shutdown"));
    gw.reset();
    drain(owner);
    drain(caller);
    CHECK(done.get().ec == net::error::operation_aborted);
    CHECK(done.get().request_ref != 0);
    CHECK_FALSE(done.get().result);
    CHECK(prov.aborts == 1);
}
