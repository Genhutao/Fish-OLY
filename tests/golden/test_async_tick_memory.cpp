// 异步 tick 的记忆面同构（生产形态防回归）。
//
// 生产分片走 `async_on_tick`，测试长期只走同步 `on_tick`。两者曾悄悄分叉：
// 异步路径漏了 maybe_reflect / flush_pending_reviews / now_ms_ 赋值，结果是
// 运行期记忆增量在真实服务里完全静默——而同步测试全绿。本用例把"异步路径
// 同样入册"钉成断言，任何一边再漏都会红。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/memory/memory.hpp>
#include <oly/memory/memory_writer.hpp>
#include <oly/session/deliberation.hpp>
#include <oly/session/memory_reflection.hpp>
#include <oly/session/shard.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_future.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace oly;

namespace {

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kAlice = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
constexpr const char* kSess = "01ARZ3NDEKTSV4RRFFQ69G5FDY";

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

void build_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    domain::Principal a;
    a.id = pid_of(kAlice);
    a.kind = domain::PrincipalKind::Persona;
    a.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(a).has_value());
    REQUIRE(reg.add_persona(pid_of(kAlice), pid_of(kRoot),
                            domain::CardBody{"苍月千鹤", "锚", ""})
                .has_value());
    domain::Session s;
    s.id = SessionId::from_string(kSess).value();
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院。";
    s.members.push_back(domain::Member{pid_of(kRoot), domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

session::IdentitySource snapshot_of(domain::DomainRegistry& reg) {
    auto snap = std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1));
    return [s = std::move(snap)] { return s; };
}

bool recalled(const memory::Store& store, std::string_view needle) {
    const auto v = store.view();
    if (!v) return false;
    const domain::PrincipalId rooms[]{pid_of(kRoot)};
    std::vector<memory::Recalled> hits;
    v->recall(pid_of(kAlice), rooms, needle, 1000, 8, hits);
    for (const auto& h : hits) {
        if (h.content.find(needle) != std::string::npos) return true;
    }
    return false;
}

bool wait_recall(const memory::Store& store, std::string_view needle) {
    for (int i = 0; i < 150; ++i) {
        if (recalled(store, needle)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

bool send_msg(session::SessionRuntime& rt, std::string_view text, std::string_view cid) {
    session::Command c;
    c.id = CommandId::from_string(cid).value();
    c.actor = pid_of(kRoot);
    c.action = session::CmdAction::SendMessage;
    c.text = std::string(text);
    if (rt.enqueue(std::move(c)) != session::SessionRuntime::Enqueue::Ok) return false;
    return rt.drain(64).has_value();
}

// Worker coroutine must not call Catch2 assertions (the framework is not thread-safe).
// It records the first failure and the test thread asserts after fut.get().
struct AsyncRunState {
    void fail(std::string message) {
        const std::lock_guard lock(mu);
        if (error.empty()) error = std::move(message);
    }
    std::mutex mu;
    std::string error;
};

boost::asio::awaitable<void> run_async_case(session::Host& host, memory::Store& store,
                                            gateway::Gateway& gw,
                                            std::shared_ptr<AsyncRunState> state) {
    const auto sid = SessionId::from_string(kSess).value();
    auto created = host.create_session(sid, 0);
    if (!created) {
        state->fail("create_session: " + created.error().code + " / " + created.error().message);
        co_return;
    }
    auto* rt = *created;
    session::DeliberationConfig cfg;
    cfg.memory = &store;
    auto drv = std::make_unique<session::DeliberationDriver>(
        pid_of(kAlice), gw, std::vector<std::string>{"……"}, cfg);
    if (!host.attach_autonomy(sid, pid_of(kAlice), std::move(drv))) {
        state->fail("attach_autonomy failed");
        co_return;
    }
    if (!send_msg(*rt, "青石上落了一片桂叶。", "01ARZ3NDEKTSV4RRFFQ69G5F01") ||
        !send_msg(*rt, "她说今晚不必点灯。", "01ARZ3NDEKTSV4RRFFQ69G5F02")) {
        state->fail("message enqueue/drain failed");
        co_return;
    }
    // 走**生产**路径：不是 advance_clock → on_tick，而是 co_await async_on_tick。
    (void)co_await rt->async_on_tick(50);
    (void)rt->quiesce();
}

}   // namespace

TEST_CASE("反思：异步 tick 路径同样触发增量入册", "[golden][memory][reflection][async]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-async-refl-" + UlidFactory{}.next().str());
    domain::DomainRegistry reg;
    build_world(reg);
    memory::Store store;
    memory::MemoryWriter writer(store);
    // Mounted drivers borrow the gateway, including beat turns during Host shutdown.
    gateway::FakeProvider prov({"【千鹤】嗯。"});
    gateway::Gateway gw(prov);
    session::ReflectionPolicy rp;
    rp.window_msgs = 2;

    auto pool = exec::LoopPool::create(1);
    REQUIRE(pool.has_value());
    session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, dir / "seg", dir / "snap"};
    hd.memory = &store;
    hd.memory_writer = &writer;
    hd.reflection_policy = rp;
    auto host = session::Host::create(hd);
    REQUIRE(host.has_value());

    // Stop through Host even when fut.get() or a REQUIRE throws. Runtime quiesce
    // waits for slot.done; Host::stop also waits for the writer's later notify.
    struct StopHost {
        session::Host& host;
        ~StopHost() { host.stop(); }
    } stop_host{*host};
    host->start();
    auto state = std::make_shared<AsyncRunState>();
    auto fut = boost::asio::co_spawn(
        pool->at(0), run_async_case(*host, store, gw, state), boost::asio::use_future);
    fut.get();
    host->stop();
    writer.wait_idle();
    REQUIRE(state->error.empty());
    REQUIRE(wait_recall(store, "桂叶"));
    REQUIRE(store.candidate_count() >= 1);
}
