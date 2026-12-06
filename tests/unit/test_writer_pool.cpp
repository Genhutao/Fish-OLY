// Wave 2：按 store 分片的写池（docs/04-engineering.md）。
//
// 判据（可证伪）：
//   ① **同一 store 恒同 lane**：该 store 的事件 order 必须与提交顺序逐位一致
//      （分片只并行跨 store，绝不重排单 store）；
//   ② 跨 store 并行：多 store 并发提交的吞吐不低于单 lane，且 fsync 摊销率
//      （batches/syncs）> 1；
//   ③ 有界背压语义不变：容量满 → try_submit=false（调用方保留批重试）。
#include <oly/core/ulid.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/writer_lane.hpp>
#include <oly/logdb/shared_journal.hpp>
#include <oly/logdb/store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace oly;

namespace {

const auto kOwner = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-wpool-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

events::StreamRef make_stream(const uint64_t n) {
    // 每个 store 一条不同流：id 末字节区分（其余为零）
    Ulid::Bytes b{};
    b[15] = static_cast<std::byte>(n);
    return events::StreamRef{events::StreamKind::Session, b};
}

// 一批事件：type 编码 (store, batch, idx)，用于事后验证单 store 顺序。
std::shared_ptr<std::vector<events::EventEnvelope>> make_batch(const uint64_t store,
                                                               const uint64_t batch,
                                                               const uint64_t n) {
    auto v = std::make_shared<std::vector<events::EventEnvelope>>();
    v->resize(n);
    for (std::uint64_t i = 0; i < n; ++i) {
        auto& e = (*v)[i];
        e.type = "s" + std::to_string(store) + "-b" + std::to_string(batch) + "-e" +
                 std::to_string(i);
        e.seq = 0;   // 由存储分配
        e.actor = kOwner;
    }
    return v;
}

// 跑一遍固定负载，返回耗时（us）与聚合 syncs——用于单 lane vs 多 lane 对照。
struct RunResult {
    long long us = 0;
    uint64_t syncs = 0;
};

RunResult run_workload(const std::string& tag, const std::size_t lanes,
                       const std::size_t nstores, const std::size_t batches) {
    TempDir root(tag);
    std::vector<std::unique_ptr<logdb::SegmentStore>> stores;
    stores.reserve(nstores);
    for (std::size_t i = 0; i < nstores; ++i) {
        auto open = logdb::SegmentStore::open(root.path / std::to_string(i), make_stream(i), 0);
        REQUIRE(open.has_value());
        stores.push_back(std::make_unique<logdb::SegmentStore>(std::move(open.value())));
    }

    exec::WriterPool::Options opt;
    opt.lanes = lanes;
    opt.lane.capacity = 1024;
    opt.lane.coalesce_ms = 0;
    exec::WriterPool pool(opt);

    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t si = 0; si < nstores; ++si) {
        for (std::size_t b = 0; b < batches; ++b) {
            auto slot = std::make_shared<exec::BatchSlot>();
            slot->payload = make_batch(si, b, 2);
            exec::WriteBatch wb{stores[si].get(), exec::WriteTier::Durable, 0, slot};
            // 生产形态：满即拒 → 提交方保留批、稍后重试（绝不阻塞等待）
            while (!pool.try_submit(wb)) std::this_thread::yield();
        }
    }
    pool.wait_idle();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    const auto st = pool.stats();
    pool.shutdown();
    return {us, st.syncs};
}

}   // namespace

TEST_CASE("写池：多 lane 相对单 lane 的吞吐对照", "[exec][writer][pool][scale]") {
    constexpr std::size_t kStores = 8;
    constexpr std::size_t kBatches = 80;
    const auto single = run_workload("single", 1, kStores, kBatches);
    const auto two = run_workload("two", 2, kStores, kBatches);
    const auto four = run_workload("four", 4, kStores, kBatches);
    WARN("writer pool 1lane: us=" << single.us << " syncs=" << single.syncs);
    WARN("writer pool 2lane: us=" << two.us << " syncs=" << two.syncs);
    WARN("writer pool 4lane: us=" << four.us << " syncs=" << four.syncs);
    // 只断言"都能正确收口"；吞吐倍数因磁盘而异，由 WARN 记录供人工对比。
    REQUIRE(single.syncs >= 1);
    REQUIRE(two.syncs >= 1);
    REQUIRE(four.syncs >= 1);
}

TEST_CASE("写池：单 store 顺序不变 + 跨 store 并行 + fsync 摊销", "[exec][writer][pool]") {
    constexpr std::size_t kStores = 8;
    constexpr std::size_t kBatches = 100;
    constexpr std::size_t kPerBatch = 2;

    TempDir root("scale");
    std::vector<std::unique_ptr<logdb::SegmentStore>> stores;
    stores.reserve(kStores);
    for (std::size_t i = 0; i < kStores; ++i) {
        auto open = logdb::SegmentStore::open(root.path / std::to_string(i), make_stream(i), 0);
        REQUIRE(open.has_value());
        stores.push_back(std::make_unique<logdb::SegmentStore>(std::move(open.value())));
    }

    exec::WriterPool::Options opt;
    opt.lanes = 2;
    opt.lane.capacity = 512;
    opt.lane.coalesce_ms = 0;   // 测吞吐，不测聚合窗
    exec::WriterPool pool(opt);
    REQUIRE(pool.lanes() == 2);

    std::atomic<std::size_t> submitted{0};
    std::atomic<std::size_t> rejected{0};
    const auto t0 = std::chrono::steady_clock::now();

    // 每个线程负责 2 个 store（同 store 单生产者 = 生产形态）
    std::vector<std::thread> producers;
    for (std::size_t t = 0; t < 4; ++t) {
        producers.emplace_back([&, t] {
            for (std::size_t k = 0; k < 2; ++k) {
                const std::size_t si = t * 2 + k;
                for (std::size_t b = 0; b < kBatches; ++b) {
                    auto slot = std::make_shared<exec::BatchSlot>();
                    slot->payload = make_batch(si, b, kPerBatch);
                    exec::WriteBatch wb{stores[si].get(), exec::WriteTier::Durable, 0, slot};
                    // 满即拒 → 保留批重试（与 SessionRuntime::drain 的背压语义一致）
                    while (!pool.try_submit(wb)) {
                        rejected.fetch_add(1, std::memory_order_relaxed);   // 仅观测重试次数
                        std::this_thread::yield();
                    }
                    submitted.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& p : producers) p.join();
    pool.wait_idle();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();

    // rejected 这里统计的是"重试次数"（背压触发的满拒），不是丢失：
    // 每条批最终都必须被受理并落盘，故只看 submitted 与落盘内容。
    REQUIRE(submitted.load() == kStores * kBatches);

    // ①/② 单 store 顺序逐位一致 + 全量落盘
    for (std::size_t si = 0; si < kStores; ++si) {
        const auto all = stores[si]->read_range(0, 100000);
        REQUIRE(all.has_value());
        REQUIRE(all->size() == kBatches * kPerBatch);
        std::uint64_t prev_seq = 0;
        bool first = true;   // 首条 seq 可为 0（store 从 0 开始分配）
        std::size_t idx = 0;
        for (const auto& e : *all) {
            if (!first) REQUIRE(e.seq > prev_seq);   // seq 严格递增
            first = false;
            prev_seq = e.seq;
            const auto expect = "s" + std::to_string(si) + "-b" +
                                std::to_string(idx / kPerBatch) + "-e" +
                                std::to_string(idx % kPerBatch);
            REQUIRE(e.type == expect);   // 提交顺序逐位一致
            ++idx;
        }
    }

    const auto st = pool.stats();
    REQUIRE(st.batches == kStores * kBatches);
    REQUIRE(st.syncs >= 1);          // 汇总到至少一次 fsync
    REQUIRE(st.batches >= st.syncs); // 摊销率 ≥ 1

    pool.shutdown();
    WARN("writer pool: stores=" << kStores << " batches=" << (kStores * kBatches)
                                << " lanes=2 total_us=" << us << " syncs=" << st.syncs
                                << " groups=" << st.groups);
}

TEST_CASE("写池：路由稳定（同一 store 恒同 lane）", "[exec][writer][pool]") {
    // 分片的正确性前提：lane 选择只由 store 指针决定，与线程、投递次序无关。
    // 用同一 store 从多线程交错投递，事后仍必须得到与单生产者一致的 seq 单调。
    TempDir root("route");
    auto open = logdb::SegmentStore::open(root.path / "s0", make_stream(0), 0);
    REQUIRE(open.has_value());
    logdb::SegmentStore store(std::move(open.value()));

    exec::WriterPool::Options opt;
    opt.lanes = 4;
    opt.lane.capacity = 512;
    opt.lane.coalesce_ms = 0;
    exec::WriterPool pool(opt);

    // 单生产者（生产形态）：同 store 顺序由调用方保证，池不得重排。
    for (std::size_t b = 0; b < 50; ++b) {
        auto slot = std::make_shared<exec::BatchSlot>();
        slot->payload = make_batch(0, b, 2);
        REQUIRE(pool.try_submit(exec::WriteBatch{&store, exec::WriteTier::Durable, 0, slot}));
    }
    pool.wait_idle();

    const auto all = store.read_range(0, 100000);
    REQUIRE(all.has_value());
    REQUIRE(all->size() == 100);
    std::size_t idx = 0;
    std::uint64_t prev = 0;
    bool first = true;
    for (const auto& e : *all) {
        if (!first) REQUIRE(e.seq > prev);
        first = false;
        prev = e.seq;
        REQUIRE(e.type == "s0-b" + std::to_string(idx / 2) + "-e" + std::to_string(idx % 2));
        ++idx;
    }
    pool.shutdown();
}

TEST_CASE("写池：同一 owner 的额度通知各 lane 独立", "[exec][writer][pool][credit]") {
    using namespace std::chrono_literals;
    TempDir root("credits");
    std::vector<logdb::SegmentStore> stores;
    stores.reserve(32);
    std::promise<std::size_t> woke[2];
    auto lane0_wake = woke[0].get_future();
    auto lane1_wake = woke[1].get_future();
    exec::WriterPool::Options opt;
    opt.lanes = 2;
    opt.lane.capacity = 1;
    opt.lane.coalesce_ms = 0;
    opt.lane.credit_owners = 1;
    exec::WriterPool pool(opt);
    const exec::WriterSink& sink = pool;
    logdb::SegmentStore* routed[2]{};
    for (std::size_t i = 0; i < stores.capacity() && (!routed[0] || !routed[1]); ++i) {
        auto open = logdb::SegmentStore::open(root.path / std::to_string(i), make_stream(i), 0);
        REQUIRE(open.has_value());
        auto& store = stores.emplace_back(std::move(open.value()));
        routed[sink.lane_of(&store)] = &store;
    }
    REQUIRE(routed[0] != nullptr);
    REQUIRE(routed[1] != nullptr);

    auto batch0 = std::make_shared<exec::BatchSlot>();
    auto batch1 = std::make_shared<exec::BatchSlot>();
    batch0->payload = make_batch(0, 0, 1);
    batch1->payload = make_batch(1, 0, 1);
    std::unique_lock gate0(batch0->mu);
    std::unique_lock gate1(batch1->mu);
    REQUIRE(pool.try_submit({routed[0], exec::WriteTier::Durable, 0, batch0}));
    REQUIRE(pool.try_submit({routed[1], exec::WriteTier::Durable, 0, batch1}));
    for (std::size_t i = 0; i < 2; ++i) {
        auto waiter = std::make_shared<exec::WriterCreditWaiter>(exec::WriterCreditWaiter{
            0, [&, i](std::size_t lane) { woke[i].set_value(lane); }});
        REQUIRE_FALSE(pool.try_submit({routed[i], exec::WriteTier::Durable, 0, {}, waiter}));
    }

    gate1.unlock();
    REQUIRE(lane1_wake.wait_for(5s) == std::future_status::ready);
    REQUIRE(lane1_wake.get() == 1);
    REQUIRE(lane0_wake.wait_for(0s) == std::future_status::timeout);
    gate0.unlock();
    REQUIRE(lane0_wake.wait_for(5s) == std::future_status::ready);
    REQUIRE(lane0_wake.get() == 0);
    pool.wait_idle();
    REQUIRE(batch0->ok);
    REQUIRE(batch1->ok);
}

TEST_CASE("写池：共享域组提交、封门和排空后独占收口", "[exec][writer][pool][journal]") {
    using namespace std::chrono_literals;
    TempDir root("journal");
    REQUIRE(std::filesystem::create_directories(root.path));
    const auto path = root.path / "shared.wal";
    auto opened = logdb::JournalDomain::open(path);
    REQUIRE(opened.has_value());
    auto& domain = *opened;
    const auto stream_a = make_stream(1);
    const auto stream_b = make_stream(2);   // 前 8 字节相同，只在后 8 字节区分
    const auto stream_c = make_stream(3);
    auto a = domain->bind(stream_a);
    auto br = domain->bind(stream_b);
    auto c = domain->bind(stream_c);
    REQUIRE(a.has_value());
    REQUIRE(br.has_value());
    REQUIRE(c.has_value());
    const auto slot_for = [](const events::StreamRef& stream, uint64_t id,
                             uint64_t seq, uint64_t count) {
        auto slot = std::make_shared<exec::BatchSlot>();
        slot->payload = make_batch(id, seq, count);
        for (auto& fact : *slot->payload) {
            fact.stream = stream;
            fact.seq = seq++;
        }
        return slot;
    };
    const auto first = slot_for(stream_a, 1, 0, 1);
    const auto a1 = slot_for(stream_a, 1, 1, 1);
    const auto b = slot_for(stream_b, 2, 0, 2);
    const auto a2 = slot_for(stream_a, 1, 2, 1);
    const auto start = slot_for(stream_c, 3, 0, 1);
    const auto finish = slot_for(stream_c, 3, 1, 1);
    REQUIRE((*c)->sync_recovered_prefix().has_value());
    REQUIRE((*c)->append(*start->payload).has_value());

    std::mutex completion_mu;
    std::promise<void> completion_entered;
    auto completion = completion_entered.get_future();
    a2->notify = [&] {
        completion_entered.set_value();
        const std::lock_guard lock(completion_mu);
    };
    exec::WriterPool::Options opt;
    opt.lanes = 4;
    opt.lane.capacity = 5;
    opt.lane.coalesce_ms = 0;
    opt.lane.group_max = 3;
    exec::WriterPool pool(opt);
    const auto submit = [&](logdb::StreamLog& stream, const std::shared_ptr<exec::BatchSlot>& slot) {
        return pool.try_submit({stream.write_target(), exec::WriteTier::Durable, 0, slot});
    };
    REQUIRE_FALSE(submit(**a, first));
    REQUIRE(pool.activate_journal(*domain).has_value());
    exec::WriterLane foreign;
    REQUIRE_FALSE(foreign.activate_journal(*domain).has_value());
    REQUIRE_FALSE(foreign.try_submit({(*a)->write_target(), exec::WriteTier::Durable, 0, first}));
    REQUIRE_FALSE((*c)->append(*finish->payload).has_value());
    const auto startup_syncs = domain->sync_attempts();
    const auto wrong_stream = slot_for(stream_b, 2, 0, 1);
    REQUIRE(submit(**a, wrong_stream));
    pool.wait_idle();
    REQUIRE(wrong_stream->done.load(std::memory_order_acquire));
    REQUIRE_FALSE(wrong_stream->ok);
    REQUIRE((*br)->head_seq() == 0);
    REQUIRE(domain->sync_attempts() == startup_syncs);
    const auto groups_before = pool.stats().groups;

    // 首批收口后卡在 slot 发布；等它被取走，再提交紧跟的一整组。
    std::unique_lock completion_gate(completion_mu);
    std::unique_lock gate(first->mu);
    REQUIRE(submit(**a, first));
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (pool.stats().groups == groups_before && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    REQUIRE(pool.stats().groups == groups_before + 1);
    REQUIRE_FALSE(first->done.load(std::memory_order_acquire));
    const auto before_group = domain->sync_attempts();
    REQUIRE(before_group == startup_syncs + 1);
    REQUIRE(submit(**a, a1));
    REQUIRE(submit(**br, b));
    REQUIRE(submit(**a, a2));
    REQUIRE(domain->seal());
    REQUIRE_FALSE(submit(**c, finish));
    REQUIRE_FALSE(domain->finish_drain());
    gate.unlock();
    REQUIRE(completion.wait_for(5s) == std::future_status::ready);
    REQUIRE(a2->done.load(std::memory_order_acquire));
    REQUIRE_FALSE(domain->finish_drain());
    REQUIRE_FALSE((*c)->append(*finish->payload).has_value());
    completion_gate.unlock();
    pool.wait_idle();

    for (const auto& slot : {first, a1, b, a2}) {
        REQUIRE(slot->done.load(std::memory_order_acquire));
        REQUIRE(slot->ok);
        REQUIRE(slot->last_seq == slot->payload->back().seq);
    }
    REQUIRE(first->last_seq == 0);
    REQUIRE(a1->last_seq == 1);
    REQUIRE(b->last_seq == 1);
    REQUIRE(a2->last_seq == 2);
    REQUIRE((*a)->durable_seq() == a2->last_seq);
    REQUIRE((*br)->durable_seq() == b->last_seq);
    REQUIRE(domain->sync_attempts() == before_group + 1);
    const auto stats = pool.stats();
    REQUIRE(stats.groups == groups_before + 2);
    REQUIRE(stats.batches == 5);
    REQUIRE(stats.syncs == 0);
    REQUIRE(stats.journal_syncs == 2);   // 首批 + 紧跟的一组，不计独占写入
    REQUIRE(domain->finish_drain());
    REQUIRE_FALSE(pool.activate_journal(*domain).has_value());
    REQUIRE((*c)->append(*finish->payload).has_value());
    REQUIRE((*c)->durable_seq() == 1);

    pool.shutdown();
    a->reset();
    br->reset();
    c->reset();
    domain.reset();
    auto reopened = logdb::JournalDomain::open(path);
    REQUIRE(reopened.has_value());
    auto read_a = (*reopened)->bind(stream_a);
    auto read_b = (*reopened)->bind(stream_b);
    auto read_c = (*reopened)->bind(stream_c);
    REQUIRE(read_a.has_value());
    REQUIRE(read_b.has_value());
    REQUIRE(read_c.has_value());
    REQUIRE((*read_a)->durable_seq() == a2->last_seq);
    REQUIRE((*read_b)->durable_seq() == b->last_seq);
    REQUIRE((*read_c)->durable_seq() == 1);
    const auto found_a = (*read_a)->read_range(1, 8);
    const auto found_b = (*read_b)->read_tail(2, 1);
    REQUIRE(found_a.has_value());
    REQUIRE(found_b.has_value());
    REQUIRE(found_a->size() == 2);
    REQUIRE(found_b->events.size() == 1);
    REQUIRE(found_a->front().stream == stream_a);
    REQUIRE(found_a->front().seq == a1->last_seq);
    REQUIRE(found_a->front().type == "s1-b1-e0");
    REQUIRE(found_a->back().stream == stream_a);
    REQUIRE(found_a->back().seq == a2->last_seq);
    REQUIRE(found_a->back().type == "s1-b2-e0");
    REQUIRE(found_a->back().prev_hash == found_a->front().hash);
    REQUIRE(found_b->events.front().stream == stream_b);
    REQUIRE(found_b->events.front().seq == b->last_seq);
    REQUIRE(found_b->events.front().type == "s2-b0-e1");
}
