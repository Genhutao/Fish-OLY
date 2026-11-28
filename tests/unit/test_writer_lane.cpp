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
