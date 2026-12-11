// P8：单槽背压的完成兜底（docs/04-engineering.md）。
//
// 背景：`in_flight_` 是**单槽**——有在途批时不提交新批（协作背压，内存有界）。
// 完成只能由 writer 的 notify 派发（post 回会话 loop）。若这条回投丢失
// （loop 已停 / post 被丢弃 / writer 异常），slot 永不 reset，该会话后续批
// **永久被挡**——不崩溃、不报错，只是从此静默不再落盘。
//
// 救命机制是 `drain_impl` 开头的 `run_ready_completions()`：它轮询 slot 的 done
// 标志。本用例钉住这个机制——任何重构把它删掉，下面的断言必须红。
//
// 判据（可证伪）：
//   ① 通知被丢弃时，首拍 drain 后 committed 镜像**不推进**（证明"丢失"被真实模拟）；
//   ② 但 writer 已把数据落盘（store 前沿推进）；
//   ③ 第二拍 drain 必须收束到 store 前沿（轮询兜底生效）；
//   ④ 单槽已释放：再投一批仍能受理并落盘（"永久被挡"的直接反证）。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/session_runtime.hpp>
#include <oly/session/shard.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <filesystem>
#include <optional>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-drain-" + tag + "-" + UlidFactory{}.next().str())) {}
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

session::Command make_msg(const domain::PrincipalId actor, std::string text) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = actor;
    c.action = session::CmdAction::SendMessage;
    c.text = std::move(text);
    return c;
}

// Deterministic slow writer: accepted batches remain in flight until finish().
// It uses the production WriteBatch/completion/credit contract and the real store;
// no sleeps, polling store state, or synchronous drain on the owner loop.
class HeldWriter final : public exec::WriterSink {
public:
    bool accepting = true;
    std::optional<exec::WriteBatch> active;
    std::shared_ptr<const exec::WriterCreditWaiter> waiter;
    std::vector<std::vector<events::EventEnvelope>> rejected;
    std::size_t submissions = 0;

    bool try_submit(exec::WriteBatch batch) override {
        ++submissions;
        if (!accepting || active) {
            waiter = std::move(batch.credit_waiter);
            rejected.push_back(*batch.slot->payload);
            return false;
        }
        active = std::move(batch);
        return true;
    }

    void release_credit() {
        accepting = true;
        auto notify = std::exchange(waiter, {});
        if (notify) notify->notify(0);
    }

    void finish(const bool fail = false) {
        REQUIRE(active.has_value());
        auto batch = std::move(*active);
        active.reset();
        auto& slot = *batch.slot;
        if (fail) {
            slot.ok = false;
            slot.error = "held writer failure";
        } else {
            auto* store = std::get<logdb::SegmentStore*>(batch.target);
            const auto result = store->append(*slot.payload);
            REQUIRE(result.has_value());
            slot.ok = true;
            slot.last_seq = slot.payload->back().seq;
        }
        slot.done.store(true, std::memory_order_release);
        slot.cv.notify_all();
        if (slot.notify) slot.notify();
        release_credit();
    }

    void wait_idle() override {
        while (active) finish();
    }
};

class AsyncSilentDriver final : public session::AutonomyDriver {
public:
    std::size_t calls = 0;
    session::TickOutcome on_tick(const session::TickContext&) override {
        FAIL("production tick must use async_tick");
        return {};
    }
    boost::asio::awaitable<session::TickOutcome> async_tick(const session::TickContext&) override {
        ++calls;
        co_await boost::asio::post(co_await boost::asio::this_coro::executor, boost::asio::use_awaitable);
        session::TickOutcome outcome;
        outcome.silence_noted = true;
        co_return outcome;
    }
};

struct PressureWorld {
    const domain::PrincipalId owner = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const domain::PrincipalId guest = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    domain::DomainRegistry registry;

    PressureWorld() {
        domain::Principal principal;
        principal.id = principal.owner = owner;
        REQUIRE(registry.add_principal(principal).has_value());
        domain::Principal second;
        second.id = guest;
        second.kind = domain::PrincipalKind::Persona;
        second.owner = owner;
        REQUIRE(registry.add_principal(second).has_value());
    }

    domain::SessionId add_session() {
        const auto id = SessionId::from_bytes(UlidFactory{}.next().bytes());
        domain::Session session;
        session.id = id;
        session.owner = owner;
        session.canon = "writer pressure";
        session.members.push_back({owner, domain::SessionRole::Owner, 0});
        session.members.push_back({guest, domain::SessionRole::Member, 0});
        REQUIRE(registry.create_session(std::move(session)).has_value());
        return id;
    }
};

// A bounded run also detects a ready-queue busy loop while the writer is full.
std::size_t poll_owner(boost::asio::io_context& io, const std::size_t budget = 512) {
    if (io.stopped()) io.restart();
    std::size_t handlers = 0;
    while (handlers < budget && io.poll_one() != 0) ++handlers;
    return handlers;
}

}   // namespace

TEST_CASE("P8 完成兜底：通知丢失时下一拍 drain 仍收束在途批", "[unit][session][drain]") {
    const TempDir dir("poll");
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto alice = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());

    domain::DomainRegistry reg;
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(reg.add_principal(r).has_value());
        domain::Principal p;
        p.id = alice;
        p.kind = domain::PrincipalKind::Persona;
        p.owner = root;
        REQUIRE(reg.add_principal(p).has_value());
        domain::Session s;
        s.id = sid;
        s.owner = root;
        s.canon = "月下庭院。";
        s.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        s.members.push_back(domain::Member{alice, domain::SessionRole::Member, 0});
        REQUIRE(reg.create_session(s).has_value());
    }

    auto opened = logdb::SegmentStore::open(
        dir.path / "seg", events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
    REQUIRE(opened.has_value());
    logdb::SegmentStore store(std::move(opened.value()));

    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, store, wheel};
    deps.tick_period_ms = 1000;
    // 关键：完成回投**故意丢弃**——等价于"post 到已停的 loop"。
    // 异步形态下 drain 不等结果，所以完成只能靠下一拍轮询发现。
    std::atomic<int> dropped{0};
    deps.post_to_loop = [&dropped](std::function<void()> fn) {
        (void)fn;   // 不执行 → notify 丢失
        ++dropped;
    };

    auto created = session::SessionRuntime::create(sid, std::move(deps), 0);
    REQUIRE(created.has_value());
    auto& rt = created.value();

    REQUIRE(rt.enqueue(make_msg(root, "青石上落了一片桂叶。")) ==
            session::SessionRuntime::Enqueue::Ok);

    const auto before = rt.committed_seq();
    const auto f1 = rt.drain_async(8);
    REQUIRE(f1.has_value());
    REQUIRE(*f1 > 0);   // 确实产生了事实

    // ① 通知被丢弃 → 镜像游标不推进（提交是异步的，drain 不等）
    REQUIRE(rt.committed_seq() == before);

    // ② 数据已由 writer 落盘（store 前沿推进）——"丢失的是通知，不是数据"。
    // 注意时序：store 游标在 write_batch 时推进，而 slot->done 在 fsync 收口之后
    // 才置位（"先持久后可见"）。所以要等 notify 被派发（done 必已在其之前置位），
    // 而不是等 store 游标。dropped 是本用例的探针：notify 被调用一次即 +1。
    for (int i = 0; i < 500000 && dropped == 0; ++i) {
        std::this_thread::yield();
    }
    REQUIRE(dropped > 0);   // notify 已派发 → done 必已置位
    const uint64_t store_head = store.committed_seq().value_or(0);
    REQUIRE(store_head > before);

    // ③ 第二拍：drain_impl 开头的 run_ready_completions 必须发现 done 并收束
    const auto f2 = rt.drain_async(8);
    REQUIRE(f2.has_value());
    REQUIRE(rt.committed_seq() == store_head);

    // ④ 单槽已释放：再来一批仍能受理并落盘（"永久被挡"的反证）
    const int dropped_before = dropped;
    REQUIRE(rt.enqueue(make_msg(root, "井水很甜。")) ==
            session::SessionRuntime::Enqueue::Ok);
    const auto f3 = rt.drain_async(8);
    REQUIRE(f3.has_value());
    REQUIRE(*f3 > 0);
    for (int i = 0; i < 500000 && dropped == dropped_before; ++i) {
        std::this_thread::yield();
    }
    REQUIRE(dropped > dropped_before);   // 第二批同样走到了 writer 完成
    REQUIRE(store.committed_seq().value_or(0) > store_head);

    // 再走一拍收束，确认没有残留卡住
    (void)rt.drain_async(8);
    REQUIRE(rt.committed_seq() == store.committed_seq().value_or(0));
}

TEST_CASE("ordinary async writer holds queue and turns behind one in-flight batch",
          "[unit][session][drain][backpressure]") {
    const TempDir dir("inflight-pressure");
    PressureWorld world;
    const auto sid = world.add_session();
    auto opened = logdb::SegmentStore::open(
        dir.path / "seg", events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
    REQUIRE(opened.has_value());
    auto store = std::move(*opened);
    exec::TickWheel wheel;
    boost::asio::io_context io;
    HeldWriter writer;
    session::SessionRuntime::Deps deps{world.registry, store, wheel};
    deps.writer = &writer;
    deps.post_to_loop = [&io](std::function<void()> fn) { boost::asio::post(io, std::move(fn)); };
    std::size_t committed = 0;
    deps.on_commit = [&committed](const auto& facts) { committed += facts.size(); };
    auto created = session::SessionRuntime::create(sid, deps, 0);
    REQUIRE(created.has_value());
    auto& rt = *created;
    using Enqueue = session::SessionRuntime::Enqueue;

    REQUIRE(rt.enqueue(make_msg(world.owner, "first")) == Enqueue::Ok);
    REQUIRE(rt.drain_async(1).value() == 1);
    REQUIRE(writer.active.has_value());
    REQUIRE(committed == 0);
    for (std::size_t i = 0; i < 256; ++i) {
        REQUIRE(rt.enqueue(make_msg(world.owner, "queued")) == Enqueue::Ok);
    }
    const auto retry = make_msg(world.owner, "retry after full");
    REQUIRE(rt.enqueue(retry) == Enqueue::InteractiveFull);
    const auto head = rt.session().head_seq;
    const auto ticks = rt.ticks();
    for (std::size_t i = 0; i < 32; ++i) {
        REQUIRE(rt.drain_async(64).value() == 0);
        REQUIRE(rt.on_tick(1000 + i) == 0);
        auto tick = boost::asio::co_spawn(io, rt.async_on_tick(2000 + i), boost::asio::use_future);
        REQUIRE(poll_owner(io) < 512);
        REQUIRE(tick.get() == 0);
    }
    REQUIRE(rt.pending() == 256);
    REQUIRE(rt.session().head_seq == head);
    REQUIRE(rt.session().messages.size() == 1);
    REQUIRE(rt.ticks() == ticks);
    REQUIRE(writer.submissions == 1);
    REQUIRE(committed == 0);   // receipt mode is off, but visibility still waits for completion

    writer.finish();
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(committed == 1);
    REQUIRE(rt.drain_async(64).value() == 64);
    REQUIRE(rt.pending() == 192);
    REQUIRE(rt.enqueue(retry) == Enqueue::Ok);   // refusal did not poison the idempotency window
    REQUIRE(rt.enqueue(retry) == Enqueue::Duplicate);
    writer.finish();
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(rt.quiesce().has_value());
}

TEST_CASE("ordinary full writer lane retries the retained batch without applying more commands",
          "[unit][session][drain][backpressure]") {
    const TempDir dir("lane-pressure");
    PressureWorld world;
    const auto sid = world.add_session();
    auto opened = logdb::SegmentStore::open(
        dir.path / "seg", events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
    REQUIRE(opened.has_value());
    auto store = std::move(*opened);
    exec::TickWheel wheel;
    boost::asio::io_context io;
    HeldWriter writer;
    writer.accepting = false;
    session::SessionRuntime::Deps deps{world.registry, store, wheel};
    deps.writer = &writer;
    deps.post_to_loop = [&io](std::function<void()> fn) { boost::asio::post(io, std::move(fn)); };
    std::vector<bool> parked;
    deps.on_writer_parked = [&parked](const bool value) { parked.push_back(value); };
    auto created = session::SessionRuntime::create(sid, deps, 0);
    REQUIRE(created.has_value());
    auto& rt = *created;
    using Enqueue = session::SessionRuntime::Enqueue;
    REQUIRE(rt.enqueue(make_msg(world.owner, "retained")) == Enqueue::Ok);
    REQUIRE(rt.drain_async(1).value() == 1);
    REQUIRE(parked == std::vector<bool>{true});
    REQUIRE(writer.rejected.size() == 1);
    const auto first_batch = writer.rejected.front();
    const auto head = rt.session().head_seq;
    for (std::size_t i = 0; i < 256; ++i) {
        REQUIRE(rt.enqueue(make_msg(world.owner, "queued")) == Enqueue::Ok);
    }
    for (std::size_t i = 0; i < 16; ++i) {
        REQUIRE(rt.drain_async(64).value() == 0);
        auto tick = boost::asio::co_spawn(io, rt.async_on_tick(1000 + i), boost::asio::use_future);
        REQUIRE(poll_owner(io) < 512);
        REQUIRE(tick.get() == 0);
        const auto& retried = writer.rejected.back();
        REQUIRE(retried.size() == first_batch.size());
        REQUIRE(retried.front().seq == first_batch.front().seq);
        REQUIRE(retried.front().payload_bin == first_batch.front().payload_bin);
    }
    REQUIRE(rt.pending() == 256);
    REQUIRE(rt.session().head_seq == head);
    REQUIRE(rt.session().messages.size() == 1);
    REQUIRE(rt.ticks() == 0);
    writer.accepting = true;
    REQUIRE(rt.drain_async(64).value() == 0);   // only resubmits the retained batch
    REQUIRE(rt.pending() == 256);
    REQUIRE(writer.active->slot->payload->size() == 1);
    REQUIRE_FALSE(parked.back());
    writer.finish();
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(rt.drain_async(64).value() == 64);
    writer.finish();
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(rt.quiesce().has_value());
}

TEST_CASE("ordinary shard wakes from writer completion and lane credit without waiting for a beat",
          "[unit][session][drain][backpressure]") {
    const TempDir dir("shard-credit");
    PressureWorld world;
    const auto first = world.add_session();
    const auto second = world.add_session();
    boost::asio::io_context io;
    HeldWriter writer;
    session::Shard::Deps deps{io, world.registry, {}, 60'000, dir.path / "seg", {}};
    deps.writer = &writer;
    // durable_message_receipts and receipt_ready_dispatch deliberately keep their defaults.
    auto made = session::Shard::create(deps);
    REQUIRE(made.has_value());
    auto& shard = **made;
    REQUIRE(shard.create_session(first, 0).has_value());
    REQUIRE(shard.create_session(second, 0).has_value());
    using Enqueue = session::SessionRuntime::Enqueue;
    std::vector<Enqueue> admissions;
    const auto admitted = [&admissions](const Enqueue result) { admissions.push_back(result); };

    REQUIRE(shard.post(first, make_msg(world.owner, "first in flight"), false, admitted));
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(writer.active.has_value());
    REQUIRE(shard.post(second, make_msg(world.owner, "second lane full"), false, admitted));
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(writer.waiter != nullptr);   // ordinary mode registered the owner credit token
    REQUIRE(shard.session(second)->committed_seq() == 0);
    const auto retry = make_msg(world.owner, "retry this refusal");
    for (std::size_t i = 0; i < 256; ++i) {
        REQUIRE(shard.post(second, make_msg(world.owner, "queued"), false, admitted));
    }
    REQUIRE(shard.post(second, retry, false, admitted));
    REQUIRE(poll_owner(io) < 512);   // cannot spin while the lane remains full
    REQUIRE(admissions.size() == 259);
    REQUIRE(admissions.back() == Enqueue::InteractiveFull);
    REQUIRE(shard.session(second)->pending() == 256);
    REQUIRE(shard.session(second)->session().messages.size() == 1);

    writer.finish();   // returns lane credit; no on_beat call and the timer is still 60 seconds away
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(writer.active.has_value());
    REQUIRE(writer.active->slot->payload->front().stream.id == second.bytes());
    REQUIRE(writer.active->slot->payload->size() == 1);   // same retained batch, not 257 commands
    REQUIRE(shard.session(second)->pending() == 256);
    writer.finish();   // completion wakes this session's next bounded drain
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(writer.active.has_value());
    REQUIRE(writer.active->slot->payload->size() == 64);
    REQUIRE(shard.session(second)->pending() == 192);
    REQUIRE(shard.post(second, retry, false, admitted));
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(admissions.back() == Enqueue::Ok);
    REQUIRE(shard.session(second)->pending() == 193);

    while (writer.active) {
        writer.finish();
        REQUIRE(poll_owner(io) < 512);
    }
    REQUIRE(shard.session(second)->pending() == 0);
    REQUIRE(shard.session(second)->session().messages.size() == 258);
    REQUIRE(shard.session(second)->committed_seq() == 258);
    REQUIRE(shard.session(first)->ticks() == 0);
    REQUIRE(shard.session(second)->ticks() == 0);
    shard.quiesce();
    io.stop();
}

TEST_CASE("ordinary async autonomy yields, submits on completion, and parks later turns",
          "[unit][session][drain][backpressure]") {
    const TempDir dir("async-turn-pressure");
    PressureWorld world;
    const auto sid = world.add_session();
    boost::asio::io_context io;
    HeldWriter writer;
    session::Shard::Deps deps{io, world.registry, {}, 60'000, dir.path / "seg", {}};
    deps.writer = &writer;
    auto made = session::Shard::create(deps);
    REQUIRE(made.has_value());
    auto& shard = **made;
    auto created = shard.create_session(sid, 0);
    REQUIRE(created.has_value());
    auto driver = std::make_unique<AsyncSilentDriver>();
    auto* probe = driver.get();
    (*created)->attach_autonomy(world.owner, std::move(driver));
    shard.on_beat(60'000);
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(probe->calls == 1);
    REQUIRE(writer.active.has_value());   // async turn tail woke the owner without another beat
    REQUIRE(writer.active->slot->payload->front().type == "autonomy.silent");
    const auto head = (*created)->session().head_seq;
    for (std::uint64_t turn = 2; turn < 18; ++turn) {
        shard.on_beat(60'000 * turn);
        REQUIRE(poll_owner(io) < 512);
        REQUIRE(probe->calls == 1);
        REQUIRE((*created)->ticks() == 1);
        REQUIRE((*created)->session().head_seq == head);
    }
    writer.finish();
    REQUIRE(poll_owner(io) < 512);
    shard.on_beat(60'000 * 18);
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(probe->calls == 2);
    REQUIRE((*created)->ticks() == 2);
    REQUIRE(writer.active.has_value());
    writer.finish();
    REQUIRE(poll_owner(io) < 512);
    shard.quiesce();
    io.stop();
}

TEST_CASE("ordinary background refusal is explicit and can retry the same command id",
          "[unit][session][drain][backpressure]") {
    const TempDir dir("background-full");
    PressureWorld world;
    const auto sid = world.add_session();
    auto opened = logdb::SegmentStore::open(
        dir.path / "seg", events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
    REQUIRE(opened.has_value());
    auto store = std::move(*opened);
    exec::TickWheel wheel;
    boost::asio::io_context io;
    HeldWriter writer;
    session::SessionRuntime::Deps deps{world.registry, store, wheel};
    deps.writer = &writer;
    deps.post_to_loop = [&io](std::function<void()> fn) { boost::asio::post(io, std::move(fn)); };
    auto created = session::SessionRuntime::create(sid, deps, 0);
    REQUIRE(created.has_value());
    auto& rt = *created;
    using Enqueue = session::SessionRuntime::Enqueue;
    for (std::size_t i = 0; i < 1024; ++i) {
        REQUIRE(rt.enqueue_background(make_msg(world.owner, "background")) == Enqueue::Ok);
    }
    const auto retry = make_msg(world.owner, "background retry");
    REQUIRE(rt.enqueue_background(retry) == Enqueue::BackgroundDropped);
    REQUIRE(rt.dropped_background() == 1);
    REQUIRE(rt.pending() == 1024);
    REQUIRE(rt.drain_async(64).value() == 64);
    REQUIRE(rt.enqueue_background(retry) == Enqueue::Ok);
    REQUIRE(rt.enqueue_background(retry) == Enqueue::Duplicate);
    writer.finish();
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(rt.quiesce().has_value());
}

TEST_CASE("ordinary admission observer receives unavailable for missing or shutdown delivery",
          "[unit][session][drain][backpressure]") {
    const TempDir dir("admission-unavailable");
    PressureWorld world;
    const auto sid = world.add_session();
    boost::asio::io_context io;
    HeldWriter writer;
    session::Shard::Deps deps{io, world.registry, {}, 60'000, dir.path / "seg", {}};
    deps.writer = &writer;
    auto made = session::Shard::create(deps);
    REQUIRE(made.has_value());
    auto& shard = **made;
    REQUIRE(shard.create_session(sid, 0).has_value());
    using Enqueue = session::SessionRuntime::Enqueue;
    std::vector<Enqueue> admissions;
    const auto admitted = [&admissions](const Enqueue result) { admissions.push_back(result); };
    const auto missing = SessionId::from_bytes(UlidFactory{}.next().bytes());
    REQUIRE(shard.post(missing, make_msg(world.owner, "missing"), false, admitted));
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(admissions == std::vector<Enqueue>{Enqueue::Unavailable});
    REQUIRE(shard.post(sid, make_msg(world.owner, "shutdown"), false, admitted));
    shard.quiesce();   // delivery is in the bounded inbox and has not entered the runtime
    REQUIRE(admissions.size() == 2);
    REQUIRE(admissions.back() == Enqueue::Unavailable);
    REQUIRE_FALSE(shard.post(sid, make_msg(world.owner, "closed"), false, admitted));
    REQUIRE(poll_owner(io) < 512);
    REQUIRE(admissions.size() == 2);   // immediate refusal is reported by false, not a callback
    REQUIRE(shard.session(sid)->pending() == 0);
    REQUIRE_FALSE(writer.active.has_value());
    io.stop();
}

TEST_CASE("ordinary writer failure stops later writes and rejects fresh admission",
          "[unit][session][drain][backpressure]") {
    const TempDir dir("write-failure");
    PressureWorld world;
    const auto sid = world.add_session();
    auto opened = logdb::SegmentStore::open(
        dir.path / "seg", events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
    REQUIRE(opened.has_value());
    auto store = std::move(*opened);
    exec::TickWheel wheel;
    boost::asio::io_context io;
    HeldWriter writer;
    session::SessionRuntime::Deps deps{world.registry, store, wheel};
    deps.writer = &writer;
    deps.post_to_loop = [&io](std::function<void()> fn) { boost::asio::post(io, std::move(fn)); };
    auto created = session::SessionRuntime::create(sid, deps, 0);
    REQUIRE(created.has_value());
    auto& rt = *created;
    using Enqueue = session::SessionRuntime::Enqueue;
    REQUIRE(rt.enqueue(make_msg(world.owner, "will fail")) == Enqueue::Ok);
    REQUIRE(rt.drain_async(1).value() == 1);
    REQUIRE(rt.enqueue(make_msg(world.owner, "must remain queued")) == Enqueue::Ok);
    writer.finish(true);
    REQUIRE(poll_owner(io) < 512);
    REQUIRE_FALSE(rt.drain_async(64).has_value());
    REQUIRE(rt.pending() == 1);
    REQUIRE(rt.enqueue(make_msg(world.owner, "rejected")) == Enqueue::WriterFailed);
    REQUIRE(rt.committed_seq() == 0);
    REQUIRE(writer.submissions == 1);
    REQUIRE_FALSE(rt.capture_snapshot().has_value());
}
