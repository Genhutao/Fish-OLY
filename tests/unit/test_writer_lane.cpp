// E3.1 writer 车道地基单测（M2-2）：完成槽幂等、在途完成可达、有界背压、
// 停机收尾可证伪。批完成回投与停机 quiesce 竞逐时，on_commit 只外送一次。
#include <oly/exec/writer_lane.hpp>
#include <oly/events/envelope.hpp>
#include <oly/logdb/store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace oly;

namespace {

events::StreamRef make_stream() {
    events::StreamRef s;
    s.kind = events::StreamKind::Session;
    s.id = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value().bytes();
    return s;
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-writer-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::shared_ptr<exec::BatchSlot> make_slot(uint64_t seq = 0) {
    auto slot = std::make_shared<exec::BatchSlot>();
    slot->payload = std::make_shared<std::vector<events::EventEnvelope>>(1);
    slot->payload->front().type = "message.appended";
    slot->payload->front().seq = seq;
    return slot;
}

bool taken_by_writer(exec::WriterLane& lane) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (lane.queued() != 0) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    return true;
}

}   // namespace

TEST_CASE("writer 车道：完成槽幂等（回投与收束竞逐只外送一次）", "[exec][writer]") {
    exec::BatchSlot slot;
    int sends = 0;
    auto claim = [&] { return !slot.claimed.exchange(true); };

    // 模拟两条完成路径竞逐：两条都观察到 done，只有一条抢到 claimed
    slot.done.store(true, std::memory_order_release);
    for (int i = 0; i < 2; ++i) {
        std::thread([&] {
            if (claim()) ++sends;
        }).join();
    }
    REQUIRE(sends == 1);
}

TEST_CASE("writer 车道：有界背压 + 在途批完成可达 + wait_idle 收口", "[exec][writer]") {
    const TempDir dir("bounded");
    auto open = logdb::SegmentStore::open(dir.path, make_stream(), 0);
    REQUIRE(open.has_value());
    logdb::SegmentStore store(std::move(open.value()));

    exec::WriterLane lane({/*capacity=*/2, /*coalesce_ms=*/0});
    REQUIRE(lane.queued() == 0);

    // 造一批合法事实（seq 由 store 分配）
    std::vector<events::EventEnvelope> facts(3);
    for (auto& e : facts) {
        e.type = "message.appended";
        e.seq = 0;
    }

    auto slot = std::make_shared<exec::BatchSlot>();
    slot->payload = std::make_shared<std::vector<events::EventEnvelope>>(facts);
    exec::WriteBatch b{&store, exec::WriteTier::Durable, 0, slot};
    REQUIRE(lane.try_submit(std::move(b)));

    // 等完成（writer 线置位，notify 可选；此处直接观察 slot）
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    std::thread waiter([&] {
        std::unique_lock lk(m);
        cv.wait(lk, [&] { return done; });
    });
    while (!slot->done.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    {
        std::lock_guard lk(m);
        done = true;
    }
    cv.notify_all();
    waiter.join();

    REQUIRE(slot->ok);
    lane.wait_idle();
    REQUIRE(lane.queued() == 0);

    // 收口后读回：事实确已落盘（停机不丢的可证伪断言）
    auto read = store.read_range(0, 16);
    REQUIRE(read.has_value());
    REQUIRE(read->size() == facts.size());
    REQUIRE(read->front().type == "message.appended");
}

TEST_CASE("writer 车道：在途容量与按 owner 一次性额度通知", "[exec][writer][credit]") {
    const TempDir dir("credit");
    auto open = logdb::SegmentStore::open(dir.path, make_stream(), 0);
    REQUIRE(open.has_value());
    logdb::SegmentStore store(std::move(open.value()));
    const auto first = make_slot();
    const auto next = make_slot();
    const auto rejected = make_slot();
    std::size_t throwing_calls = 0;
    std::size_t peer_calls = 0;
    std::size_t accepted_calls = 0;
    std::size_t notified_lane = 0;
    bool published = false;
    first->notify = [] { throw std::runtime_error("completion receiver stopped"); };
    const auto throwing = std::make_shared<exec::WriterCreditWaiter>(exec::WriterCreditWaiter{
        0, [&](std::size_t) {
            ++throwing_calls;
            throw std::runtime_error("credit receiver stopped");
        }});
    const auto peer = std::make_shared<exec::WriterCreditWaiter>(exec::WriterCreditWaiter{
        1, [&](std::size_t index) {
            ++peer_calls;
            notified_lane = index;
            published = first->done.load(std::memory_order_acquire) && first->ok &&
                        store.durable_seq() == first->last_seq;
        }});
    const auto accepted = std::make_shared<exec::WriterCreditWaiter>(exec::WriterCreditWaiter{
        2, [&](std::size_t) { ++accepted_calls; }});

    exec::WriterLane lane({/*capacity=*/2, /*coalesce_ms=*/0, /*group_max=*/64,
                           /*credit_owners=*/3}, 7);
    // writer 取走首批后卡在发布结果，容量里同时有 1 active + 1 queued。
    std::unique_lock gate(first->mu);
    REQUIRE(lane.try_submit({&store, exec::WriteTier::Durable, 0, first}));
    REQUIRE(taken_by_writer(lane));
    REQUIRE(lane.try_submit({&store, exec::WriteTier::Durable, 0, next, accepted}));
    REQUIRE(lane.queued() == 1);
    for (int i = 0; i < 2; ++i) {
        REQUIRE_FALSE(lane.try_submit({&store, exec::WriteTier::Durable, 0, rejected, throwing}));
        REQUIRE_FALSE(lane.try_submit({&store, exec::WriteTier::Durable, 0, rejected, peer}));
    }
    REQUIRE_FALSE(first->done.load(std::memory_order_acquire));
    gate.unlock();
    lane.wait_idle();

    REQUIRE(lane.overflows() == 4);
    REQUIRE(throwing_calls == 1);
    REQUIRE(peer_calls == 1);
    REQUIRE(accepted_calls == 0);
    REQUIRE(notified_lane == lane.lane_of(&store));
    REQUIRE(published);
    REQUIRE(next->done.load(std::memory_order_acquire));
    REQUIRE(next->ok);
    REQUIRE_FALSE(rejected->done.load(std::memory_order_acquire));
    REQUIRE(lane.try_submit({&store, exec::WriteTier::Durable, 0, rejected}));
    lane.wait_idle();
    REQUIRE(rejected->ok);
    REQUIRE(peer_calls == 1);
}

TEST_CASE("writer 车道：已有工作按 FIFO 合批，失败不串到别的 store", "[exec][writer][group]") {
    const TempDir good_dir("group-good");
    const TempDir bad_dir("group-bad");
    auto good = logdb::SegmentStore::open(good_dir.path, make_stream(), 0);
    auto bad = logdb::SegmentStore::open(bad_dir.path, make_stream(), 0);
    REQUIRE(good.has_value());
    REQUIRE(bad.has_value());
    const auto first = make_slot();
    const auto a = make_slot();
    const auto b = make_slot(99);   // 非法序号，不能让其它 store 的批失败
    const auto c = make_slot();
    exec::WriterLane lane({/*capacity=*/4, /*coalesce_ms=*/0, /*group_max=*/3});

    // 用结果发布作闸门，确保后三批已在队列里，不假定它们恰好到达定时窗。
    std::unique_lock gate(first->mu);
    REQUIRE(lane.try_submit({&*good, exec::WriteTier::Durable, 0, first}));
    REQUIRE(taken_by_writer(lane));
    REQUIRE(lane.try_submit({&*good, exec::WriteTier::Shadow, 0, a}));
    REQUIRE(lane.try_submit({&*bad, exec::WriteTier::Durable, 0, b}));
    REQUIRE(lane.try_submit({&*good, exec::WriteTier::Durable, 0, c}));
    gate.unlock();
    lane.wait_idle();

    REQUIRE(a->ok);
    REQUIRE(a->last_seq == 1);
    REQUIRE_FALSE(b->ok);
    REQUIRE_FALSE(b->error.empty());
    REQUIRE(c->ok);
    REQUIRE(c->last_seq == 2);
    REQUIRE(good->durable_seq() == c->last_seq);
    REQUIRE_FALSE(bad->durable_seq().has_value());
    const auto stats = lane.stats();
    REQUIRE(stats.groups == 2);
    REQUIRE(stats.batches == 4);
    REQUIRE(stats.syncs == 2);   // 首批 1 次，后三批只在有成功写入的 store 上调用 1 次
}
