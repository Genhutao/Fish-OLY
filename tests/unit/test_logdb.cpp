// 段存储：写读往返 / 完成游标 / 滚动 / CRC 与哈希链损坏检测
#include <oly/core/id.hpp>
#include <oly/events/envelope.hpp>
#include <oly/logdb/store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

namespace {

oly::events::StreamRef make_stream() {
    oly::events::StreamRef s;
    s.kind = oly::events::StreamKind::Session;
    s.id = oly::SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value().bytes();
    return s;
}

oly::events::EventEnvelope make_event(oly::UlidFactory& f, const std::string& type, const uint64_t v) {
    oly::events::EventEnvelope e;
    e.type = type;
    e.command = oly::CommandId::from_bytes(f.next().bytes());
    oly::codec::Encoder p;
    p.u64(v);
    e.payload_bin = std::move(p).take();
    return e;
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-logdb-" + tag + "-" + oly::UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}   // namespace

TEST_CASE("写读往返 + 完成游标 + 哈希链全校验", "[logdb]") {
    const TempDir dir("basic");
    uint64_t clock = 1000;
    oly::UlidFactory f([&] { return clock++; });

    auto store = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0);
    REQUIRE(store.has_value());

    oly::events::StreamRef st = make_stream();
    std::vector<oly::events::EventEnvelope> batch;
    for (uint64_t i = 1; i <= 12; ++i) {
        batch.push_back(make_event(f, "message.appended", i));
    }
    REQUIRE(store->append(batch).has_value());
    REQUIRE(store->committed_seq() == std::optional<uint64_t>{11});

    auto back = store->read_range(0, 100);
    REQUIRE(back.has_value());
    REQUIRE(back->size() == 12);
    for (std::size_t i = 0; i < back->size(); ++i) {
        REQUIRE((*back)[i].seq == i);   // seq 从 0 起（0 号留给 created 事件）
        REQUIRE((*back)[i].type == "message.appended");
        REQUIRE((*back)[i].payload_bin == batch[i].payload_bin);
        REQUIRE((*back)[i].command == batch[i].command);
        REQUIRE((*back)[i].hash == batch[i].hash);
    }

    // 部分区间
    auto tail = store->read_range(10, 2);
    REQUIRE(tail.has_value());
    REQUIRE(tail->size() == 2);
    REQUIRE((*tail)[0].seq == 10);
}

TEST_CASE("重复 seq 被拒绝（无空洞纪律）", "[logdb]") {
    const TempDir dir("seqgap");
    oly::UlidFactory f([] { return 7; });

    auto store = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0);
    REQUIRE(store.has_value());

    std::vector<oly::events::EventEnvelope> first;
    first.push_back(make_event(f, "a", 1));
    REQUIRE(store->append(first).has_value());

    std::vector<oly::events::EventEnvelope> dup;
    dup.push_back(make_event(f, "b", 2));
    dup[0].seq = 5;   // 流头期望 1，显式错序 → 拒绝
    auto r = store->append(dup);
    REQUIRE_FALSE(r.has_value());
    REQUIRE(r.error().code == "logdb:seq-mismatch");
}

TEST_CASE("按大小滚动为多段，读取仍一致", "[logdb]") {
    const TempDir dir("roll");
    oly::UlidFactory f([] { return 55; });

    oly::logdb::StoreOptions opts;
    opts.max_segment_bytes = 256;   // 极小值强制滚动
    auto store = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0, opts);
    REQUIRE(store.has_value());

    // 按真实节奏提交：每拍一批（5 条 × 4 拍），批次尺寸超过阈值触发段滚动
    std::vector<oly::events::EventEnvelope> all;
    for (int b = 0; b < 4; ++b) {
        std::vector<oly::events::EventEnvelope> batch;
        for (int i = 0; i < 5; ++i) batch.push_back(make_event(f, "tick", b * 5 + i + 1));
        REQUIRE(store->append(batch).has_value());   // 先提交（store 接链并 seal）
        all.insert(all.end(), batch.begin(), batch.end());   // 再留档（含 seal 后哈希）
    }

    std::size_t segs = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir.path)) {
        if (entry.path().extension() == ".log") ++segs;
    }
    REQUIRE(segs >= 2);

    auto back = store->read_range(0, 1000);
    REQUIRE(back.has_value());
    REQUIRE(back->size() == 20);
    REQUIRE((*back)[19].hash == all[19].hash);
}

TEST_CASE("事件解码拒绝越界 causes 数量和尾随数据", "[logdb][framing]") {
    oly::UlidFactory ids([] { return 11; });
    auto event = make_event(ids, "message.appended", 3);
    event.causes.push_back(ids.next().bytes());
    oly::events::seal(event);
    const auto wire = oly::events::encode_envelope(event);
    REQUIRE(oly::events::decode_envelope(wire).has_value());

    auto with_trailing = wire;
    with_trailing.push_back(std::byte{0});
    const auto trailing = oly::events::decode_envelope(with_trailing);
    REQUIRE_FALSE(trailing.has_value());
    REQUIRE(trailing.error().code == "events:framing");

    auto with_bad_count = wire;
    constexpr std::size_t kCauseCountOffset = 2 + 16 + 3 * 8 + 16;
    for (std::size_t i = 0; i < 4; ++i) with_bad_count[kCauseCountOffset + i] = std::byte{0xff};
    const auto bad_count = oly::events::decode_envelope(with_bad_count);
    REQUIRE_FALSE(bad_count.has_value());
    REQUIRE(bad_count.error().code == "events:framing");
}

TEST_CASE("组末同步前滚段只先确认旧段", "[logdb][rollover]") {
    const TempDir dir("dirty-roll");
    oly::UlidFactory f([] { return 91; });
    oly::logdb::StoreOptions opts;
    opts.max_segment_bytes = 1;
    auto store = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0, opts);
    REQUIRE(store.has_value());

    std::vector<oly::events::EventEnvelope> first{make_event(f, "first", 1)};
    std::vector<oly::events::EventEnvelope> next{make_event(f, "next", 2)};
    REQUIRE(store->write_batch(first, false).has_value());
    REQUIRE_FALSE(store->durable_seq().has_value());
    REQUIRE(store->write_batch(next, false).has_value());
    REQUIRE(store->committed_seq() == std::optional<uint64_t>{1});
    REQUIRE(store->durable_seq() == std::optional<uint64_t>{0});
    REQUIRE(store->sync().has_value());
    REQUIRE(store->durable_seq() == std::optional<uint64_t>{1});
}

TEST_CASE("字节损坏在读端被发现", "[logdb]") {
    const TempDir dir("corrupt");
    oly::UlidFactory f([] { return 9; });

    auto store = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0);
    REQUIRE(store.has_value());
    std::vector<oly::events::EventEnvelope> batch;
    for (uint64_t i = 1; i <= 4; ++i) batch.push_back(make_event(f, "m", i));
    REQUIRE(store->append(batch).has_value());

    // 定位段文件并翻转记录区中的一个字节
    std::filesystem::path seg;
    for (const auto& entry : std::filesystem::directory_iterator(dir.path)) {
        if (entry.path().extension() == ".log") seg = entry.path();
    }
    {
        std::fstream io(seg, std::ios::in | std::ios::out | std::ios::binary);
        REQUIRE(io.is_open());
        const auto size = std::filesystem::file_size(seg);
        io.seekg(static_cast<std::streamoff>(size - 10));   // 打进记录区尾部
        char c = 0;
        io.read(&c, 1);
        io.seekg(static_cast<std::streamoff>(size - 10));
        io.put(static_cast<char>(static_cast<uint8_t>(c) ^ 0xFFu));
        io.flush();
    }

    auto back = store->read_range(0, 100);
    REQUIRE_FALSE(back.has_value());
    REQUIRE(back.error().code == "logdb:corrupt");
}

// ── E2.5（M2-3）：批次边界索引 → from_seq 直接 seek，跳过前置全链解码 ──
// 正确性判据：索引路径的任意 (from, limit) 结果 == 全链读出后的切片。
TEST_CASE("E2.5 段索引：seek 读取与全扫切片一致（含跨段与重开重建）", "[unit][logdb][e25]") {
    const TempDir dir("index");
    uint64_t clock = 5000;
    oly::UlidFactory f([&] { return clock++; });

    // 小段上限强制滚动：6 批 × 4 条，跨多个段文件
    oly::logdb::StoreOptions opts;
    opts.max_segment_bytes = 700;
    constexpr std::size_t kBatches = 6, kPerBatch = 4, kTotal = kBatches * kPerBatch;

    const auto write_all = [&](oly::logdb::SegmentStore& st) {
        for (std::size_t b = 0; b < kBatches; ++b) {
            std::vector<oly::events::EventEnvelope> batch;
            for (std::size_t i = 0; i < kPerBatch; ++i) {
                batch.push_back(make_event(f, "message.appended", b * 100 + i));
            }
            REQUIRE(st.append(batch).has_value());
        }
    };

    // 参考切片：全链读出（from=0 走冷路径）
    const auto check_all = [](oly::logdb::SegmentStore& st) {
        auto all = st.read_range(0, kTotal + 10);
        REQUIRE(all.has_value());
        REQUIRE(all->size() == kTotal);
        REQUIRE(st.index_batches() == kBatches);   // 一批一条索引（含滚动段）

        for (uint64_t from = 0; from <= kTotal + 1; ++from) {
            for (const std::size_t limit : {std::size_t{1}, std::size_t{3}, std::size_t{7},
                                            std::size_t{1000}}) {
                const auto got = st.read_range(from, limit);
                REQUIRE(got.has_value());
                std::vector<uint64_t> want;
                for (const auto& e : all.value()) {
                    if (e.seq >= from && want.size() < limit) want.push_back(e.seq);
                }
                REQUIRE(got->size() == want.size());
                for (std::size_t i = 0; i < want.size(); ++i) {
                    REQUIRE(got.value()[i].seq == want[i]);
                }
            }
        }
    };

    {
        auto store = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0, opts);
        REQUIRE(store.has_value());
        write_all(*store);
        check_all(*store);
    }
    // 重开：索引在 open() 全册重建（派生层），结果一致
    {
        auto store = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0, opts);
        REQUIRE(store.has_value());
        check_all(*store);
    }
}


// ── P6 断电演练：半写截断的显式契约 ────────────────────────────────
// 设计意图（store.cpp:120 注释）：open 全链校验，任何损坏即拒——写端不跨损坏续写；
// 「残批丢弃/截尾修复属恢复矩阵，交由运维显式决策」。
// 本用例把该契约固化为可证伪断言，避免日后有人「顺手放宽」open 而不自知：
//   1) 半写（尾部截断）文件 → open 拒绝（不静默接受脏数据）；
//   2) 截尾修复到完整批边界后 → open 成功、完好前缀可读、可继续续写；
//   3) 读端 read_range 对末段残缺宽松（返回完好前缀），与 open 的严格分工不冲突。
TEST_CASE("P6 断电演练：半写文件 open 拒绝，截尾修复后可用", "[logdb][p6]") {
    const TempDir dir("torn");
    oly::UlidFactory f([] { return 7; });

    std::filesystem::path seg;
    uintmax_t good_bytes = 0;
    {
        auto store = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0);
        REQUIRE(store.has_value());
        std::vector<oly::events::EventEnvelope> first;
        for (uint64_t i = 1; i <= 4; ++i) first.push_back(make_event(f, "first", i));
        REQUIRE(store->append(first).has_value());   // 含 fsync 收口
        for (const auto& entry : std::filesystem::directory_iterator(dir.path)) {
            if (entry.path().extension() == ".log") seg = entry.path();
        }
        REQUIRE(!seg.empty());
        good_bytes = std::filesystem::file_size(seg);   // 4 条完整批的字节边界

        // 再追加第 5 条但不 fsync（模拟「断电时正在写」的半写：数据未必全落盘）
        std::vector<oly::events::EventEnvelope> tail;
        tail.push_back(make_event(f, "half", 5));
        // 直接 write_batch + 不 sync：页缓存里有、磁盘可能只有一半
        REQUIRE(store->write_batch(tail, false).has_value());
    }   // store 析构：若未 sync，末尾批就是不完整的

    const auto full = std::filesystem::file_size(seg);
    std::filesystem::resize_file(seg, full - 16);   // 强制半写（断电态）

    // 判据 1：open 拒绝——写端不跨损坏续写
    auto rejected = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0);
    REQUIRE_FALSE(rejected.has_value());

    // 判据 2：运维截尾修复到完整批边界 → open 成功、前缀可读、可续写
    std::filesystem::resize_file(seg, good_bytes);
    auto fixed = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0);
    REQUIRE(fixed.has_value());
    auto readable = fixed->read_range(0, 100);
    REQUIRE(readable.has_value());
    REQUIRE(readable->size() == 4);
    for (std::size_t i = 0; i < readable->size(); ++i) REQUIRE(readable.value()[i].seq == i);

    std::vector<oly::events::EventEnvelope> more;
    more.push_back(make_event(f, "after", 5));
    REQUIRE(fixed->append(more).has_value());
    auto reread = fixed->read_range(0, 200);
    REQUIRE(reread.has_value());
    REQUIRE(reread->size() == 5);
    REQUIRE(reread->back().seq == 4);   // 续写后 seq 连续（0..4）
}

TEST_CASE("P1 尾读：只解码末尾若干批，窗口与全量切片逐位一致", "[unit][logdb][tail]") {
    const TempDir dir("tail");
    oly::UlidFactory f([] { return 77; });

    oly::logdb::StoreOptions opts;
    opts.max_segment_bytes = 512;   // 强制多段：跨段倒走也要正确
    auto store = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0, opts);
    REQUIRE(store.has_value());

    // 30 批 × 3 条 = 90 条；其中第 3 条为 message.appended，其余为 tick（模拟真实事件构成）
    for (int b = 0; b < 30; ++b) {
        std::vector<oly::events::EventEnvelope> batch;
        batch.push_back(make_event(f, "message.appended", static_cast<uint64_t>(b * 3 + 1)));
        batch.push_back(make_event(f, "tick", static_cast<uint64_t>(b * 3 + 2)));
        batch.push_back(make_event(f, "tick", static_cast<uint64_t>(b * 3 + 3)));
        REQUIRE(store->append(batch).has_value());
    }
    auto all = store->read_range(0, 1000);
    REQUIRE(all.has_value());
    REQUIRE(all->size() == 90);

    // ① 不限类型：最后 5 条 == 全量的末尾 5 条（逐位：seq + hash）
    auto tail = store->read_tail(~0ull, 5);
    REQUIRE(tail.has_value());
    REQUIRE_FALSE(tail->truncated);
    REQUIRE(tail->events.size() == 5);
    for (std::size_t i = 0; i < 5; ++i) {
        const auto& want = (*all)[all->size() - 5 + i];
        REQUIRE(tail->events[i].seq == want.seq);
        REQUIRE(tail->events[i].hash == want.hash);
    }

    // ② 类型过滤：最后 4 条 message.appended（每批恰 1 条 → 跨 4 批倒走）
    auto msgs = store->read_tail(~0ull, 4, "message.appended");
    REQUIRE(msgs.has_value());
    REQUIRE(msgs->events.size() == 4);
    REQUIRE(msgs->events.back().seq == 87);   // 第 30 批的首条（b=29 → 87；seq 从 0 起）
    REQUIRE(msgs->events.front().seq == 78);  // b=26 → 78
    for (const auto& e : msgs->events) REQUIRE(e.type == "message.appended");

    // ③ before_seq 是**排他**上界：窗口必须整体早于它
    auto before = store->read_tail(10, 100);
    REQUIRE(before.has_value());
    REQUIRE(before->events.size() == 10);   // seq 0..9
    REQUIRE(before->events.back().seq == 9);
    REQUIRE(before->events.front().seq == 0);

    // ④ 记录预算：给 3 条预算即停，并显式置 truncated（"没读完" ≠ "没有更多"）
    auto budgeted = store->read_tail(~0ull, 100, {}, 3);
    REQUIRE(budgeted.has_value());
    REQUIRE(budgeted->truncated);
    REQUIRE(budgeted->events.size() == 3);

    // ⑤ 重开后（索引重建）尾读与内存实例一致
    // 已有流：start_seq 传**该流创世起点**（0），续写位置由 open 自行扫描决定
    auto reopened = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0, opts);
    INFO("reopen error: " << (reopened.has_value() ? std::string{} : reopened.error().message));
    REQUIRE(reopened.has_value());
    auto again = reopened->read_tail(~0ull, 5);
    REQUIRE(again.has_value());
    REQUIRE(again->events.size() == 5);
    for (std::size_t i = 0; i < 5; ++i) {
        REQUIRE(again->events[i].hash == tail->events[i].hash);
    }
}

TEST_CASE("持久游标：committed 先于 sync 推进，durable 只在收口后推进", "[logdb][durable]") {
    const TempDir dir("durable");
    uint64_t clock = 5000;
    oly::UlidFactory f([&] { return clock++; });
    auto store = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0);
    REQUIRE(store.has_value());

    std::vector<oly::events::EventEnvelope> b1;
    for (uint64_t i = 0; i < 4; ++i) b1.push_back(make_event(f, "message.appended", i));
    REQUIRE(store->append(b1).has_value());
    CHECK(store->committed_seq() == std::optional<uint64_t>{3});
    CHECK(store->durable_seq() == std::optional<uint64_t>{3});   // append = 落盘+收口

    std::vector<oly::events::EventEnvelope> b2;
    for (uint64_t i = 0; i < 4; ++i) b2.push_back(make_event(f, "message.appended", 100 + i));
    REQUIRE(store->write_batch(b2, /*page_flush=*/true).has_value());
    CHECK(store->committed_seq() == std::optional<uint64_t>{7});   // 可见
    CHECK(store->durable_seq() == std::optional<uint64_t>{3});     // 未收口 → 不可归档

    REQUIRE(store->sync().has_value());
    CHECK(store->durable_seq() == std::optional<uint64_t>{7});

    // 重开：盘上记录数即持久前缀
    auto reopened = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0);
    REQUIRE(reopened.has_value());
    CHECK(reopened->committed_seq() == std::optional<uint64_t>{7});
    CHECK(reopened->durable_seq() == std::optional<uint64_t>{7});
}

TEST_CASE("恢复确认：独占重开后重新同步每个已验证段", "[logdb][durable]") {
    const TempDir dir("recovered-sync");
    uint64_t clock = 5000;
    oly::UlidFactory f([&] { return clock++; });
    oly::logdb::StoreOptions opts;
    opts.max_segment_bytes = 256;
    {
        auto writer = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0, opts);
        REQUIRE(writer.has_value());
        for (uint64_t i = 0; i < 3; ++i) {
            std::vector batch{make_event(f, "message.appended", i)};
            REQUIRE(writer->append(batch).has_value());
        }
        std::vector tail{make_event(f, "message.appended", 3)};
        REQUIRE(writer->write_batch(tail, true).has_value());
        REQUIRE(writer->durable_seq() == std::optional<uint64_t>{2});
        REQUIRE_FALSE(writer->sync_recovered_prefix().has_value());
    }
    REQUIRE(std::filesystem::is_regular_file(dir.path / "seg-00000002.log"));
    {
        auto reopened = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0, opts);
        REQUIRE(reopened.has_value());
        REQUIRE(reopened->sync_recovered_prefix().has_value());
        const auto events = reopened->read_range(0, 10);
        REQUIRE(events.has_value());
        REQUIRE(events->size() == 4);
        REQUIRE(events->back().seq == 3);

        // 旧句柄在另一写者开启前已经校验；前缀变化不能用旧检查点冒充确认。
        {
            auto intervening = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0, opts);
            REQUIRE(intervening.has_value());
            std::vector batch{make_event(f, "message.appended", 4)};
            REQUIRE(intervening->append(batch).has_value());
        }
        const auto stale = reopened->sync_recovered_prefix();
        REQUIRE_FALSE(stale.has_value());
        REQUIRE(stale.error().code == "logdb:recovery-sync");
    }
    opts.fsync_on_commit = false;
    auto weak = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0, opts);
    REQUIRE(weak.has_value());
    REQUIRE_FALSE(weak->sync_recovered_prefix().has_value());
}

TEST_CASE("跨线程读面：写者 append 与读者 read_range 并发（索引/游标无撕裂）",
          "[logdb][concurrency]") {
    const TempDir dir("concurrent");
    uint64_t clock = 9000;
    oly::UlidFactory f([&] { return clock++; });
    auto store = oly::logdb::SegmentStore::open(dir.path, make_stream(), 0);
    REQUIRE(store.has_value());

    constexpr uint64_t kBatches = 120;
    constexpr uint64_t kPer = 4;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> bad{0};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            // 与写者并发：索引在追加、磁盘在增长——不得撕裂/失败/读到错序
            auto r = store->read_range(0, 100000);
            if (!r.has_value()) {
                bad.fetch_add(1);
                continue;
            }
            uint64_t expect = 0;
            for (const auto& e : r.value()) {
                if (e.seq != expect) {
                    bad.fetch_add(1);
                    break;
                }
                ++expect;
            }
            const auto next = store->durable_seq();
            if (next) {
                const auto tail = store->read_tail(*next + 1, 8, "message.appended");
                if (!tail || tail->events.empty() || tail->events.back().seq != *next) {
                    bad.fetch_add(1);
                }
            }
            (void)store->index_batches();
        }
    });
    for (uint64_t b = 0; b < kBatches; ++b) {
        std::vector<oly::events::EventEnvelope> batch;
        for (uint64_t i = 0; i < kPer; ++i) {
            batch.push_back(make_event(f, "message.appended", b * kPer + i));
        }
        REQUIRE(store->append(batch).has_value());
    }
    stop.store(true);
    reader.join();

    CHECK(bad.load() == 0);
    auto all = store->read_range(0, 100000);
    REQUIRE(all.has_value());
    CHECK(all->size() == kBatches * kPer);
    CHECK(store->durable_seq() == std::optional<uint64_t>{kBatches * kPer - 1});
}

TEST_CASE("复制接入：验证对端已封链记录（seq/prev_hash/hash），不重封", "[logdb][replica]") {
    const TempDir dir("replicated");
    uint64_t clock = 7000;
    oly::UlidFactory f([&] { return clock++; });
    auto primary = oly::logdb::SegmentStore::open(dir.path / "primary", make_stream(), 0);
    REQUIRE(primary.has_value());
    std::vector<oly::events::EventEnvelope> batch;
    for (uint64_t i = 0; i < 3; ++i) {
        batch.push_back(make_event(f, "message.appended", i));
    }
    REQUIRE(primary->append(batch).has_value());
    auto sealed = primary->read_range(0, 10);   // 非 const：append_replicated 的 span 形参
    REQUIRE(sealed.has_value());
    REQUIRE(sealed->size() == 3);

    // ① seq 缺口：不是"本地补一条"，而是整批拒绝
    {
        auto bad = *sealed;
        bad[1].seq = 5;
        auto st = oly::logdb::SegmentStore::open(dir.path / "gap", make_stream(), 0);
        REQUIRE(st.has_value());
        const auto r = st->append_replicated(bad, /*fsync_tail=*/false);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == "replica:seq-mismatch");
        CHECK(st->committed_seq() == std::nullopt);   // 一条都没进
    }

    // ② 链断裂：prev_hash 接不上本地链头 → 拒绝（不能静默重封成另一条链）
    {
        auto bad = *sealed;
        bad[1].prev_hash = oly::events::genesis_prev_hash;
        auto st = oly::logdb::SegmentStore::open(dir.path / "chain", make_stream(), 0);
        REQUIRE(st.has_value());
        const auto r = st->append_replicated(bad, /*fsync_tail=*/false);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == "replica:chain-mismatch");
        CHECK(st->committed_seq() == std::nullopt);
    }

    // ③ hash 与规范字节不一致（内容被改过）→ 拒绝
    {
        auto bad = *sealed;
        bad[0].type = "forged.event";   // 未重算 hash
        auto st = oly::logdb::SegmentStore::open(dir.path / "hash", make_stream(), 0);
        REQUIRE(st.has_value());
        const auto r = st->append_replicated(bad, /*fsync_tail=*/false);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == "replica:hash-mismatch");
    }

    // ④ 正常接入：记录原样落盘（seq/hash 与源逐字相同），回执不推进持久游标
    {
        auto st = oly::logdb::SegmentStore::open(dir.path / "replica", make_stream(), 0);
        REQUIRE(st.has_value());
        REQUIRE(st->append_replicated(*sealed, /*fsync_tail=*/false).has_value());
        CHECK(st->committed_seq() == std::optional<uint64_t>{2});
        CHECK(st->durable_seq() == std::nullopt);   // 页缓存可见 ≠ 已持久
        REQUIRE(st->sync().has_value());
        CHECK(st->durable_seq() == std::optional<uint64_t>{2});

        const auto back = st->read_range(0, 10);
        REQUIRE(back.has_value());
        REQUIRE(back->size() == 3);
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK((*back)[i].hash == (*sealed)[i].hash);
            CHECK((*back)[i].seq == (*sealed)[i].seq);
            CHECK((*back)[i].type == (*sealed)[i].type);
        }

        // 重开（= 备份重启）：链与游标都从盘上派生
        auto again = oly::logdb::SegmentStore::open(dir.path / "replica", make_stream(), 0);
        REQUIRE(again.has_value());
        CHECK(again->durable_seq() == std::optional<uint64_t>{2});
    }
}
