// oly_bench —— 五层基准骨架（P30，docs/14 §2 E4；13 §1 分层基准）。
//   本骨架承载 CI 小规格（每批必跑）的四条基线工作负载：
//     logdb.append    事件落盘批 append（先持久后可见路径的吞吐面）
//     codec.hash      规范编码 + SHA-256（每事件流水线的纯 CPU 段）
//     memory.recall   千册召回（相关性闸 + 排序）
//     wheel.advance   轮式调度推进（512 键多拍推进）
//   结果 = stdout key=value 表 + bench/results/baseline.json 落盘（首跑记录，
//   后续跑输出与基线的比值——nightly L3/L4 曲线与发布门禁随 M2 后续批接入）。
//   用法：oly_bench；规格固定为 CI 小规格（全程 <5s）。
//   注：Measure 使用 std::function 以便工作负载即插即用（热路径与基准无关）。
#include <oly/codec/codec.hpp>
#include <oly/core/hash.hpp>
#include <oly/core/ulid.hpp>
#include <oly/events/envelope.hpp>
#include <oly/logdb/store.hpp>
#include <oly/memory/memory.hpp>
#include <oly/exec/tick_wheel.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <vector>

using namespace oly;
namespace fs = std::filesystem;

namespace {

struct BenchResult {
    std::string name;
    std::size_t iters = 0;
    double total_us = 0.0;
    double p50_us = 0.0;
    double p99_us = 0.0;
    double ops_per_s = 0.0;
};

// fn(it) 执行第 it 次操作；骨架按次采样（µs），次数由工作负载语义给定
BenchResult measure(const std::string& name, const std::size_t iters,
               const std::function<void(std::size_t)>& fn) {
    BenchResult r;
    r.name = name;
    r.iters = iters;
    std::vector<double> us;
    us.reserve(iters);
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < iters; ++i) {
        const auto a = std::chrono::steady_clock::now();
        fn(i);
        const auto b = std::chrono::steady_clock::now();
        us.push_back(std::chrono::duration<double, std::micro>(b - a).count());
    }
    const auto t1 = std::chrono::steady_clock::now();
    r.total_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
    std::sort(us.begin(), us.end());
    const auto pct = [&](double p) {
        const auto idx = static_cast<std::size_t>(p * static_cast<double>(us.size() - 1) + 0.5);
        return us[idx < us.size() ? idx : us.size() - 1];
    };
    r.p50_us = pct(0.50);
    r.p99_us = pct(0.99);
    r.ops_per_s = r.total_us > 0.0 ? static_cast<double>(iters) * 1e6 / r.total_us : 0.0;
    return r;
}

events::EventEnvelope synth_event(const uint64_t seq) {
    events::EventEnvelope e;
    e.stream.kind = events::StreamKind::Session;
    e.stream.id = UlidFactory{}.next().bytes();
    e.seq = seq;
    e.tick = seq;
    e.type = "message.appended";
    codec::Encoder p;
    p.ulid(UlidFactory{}.next().bytes());
    p.text(" bench event payload —— 规范编码基准负载 ");
    e.payload_bin = std::move(p).take();
    events::seal(e);
    return e;
}

std::map<std::string, double> load_or_make_baseline(const std::vector<BenchResult>& results,
                                                    const fs::path& file) {
    std::map<std::string, double> base;
    std::ifstream in(file);
    if (in) {
        // 行式 "name p99_us"（骨架级 JSON-free 落盘；分层报告随 nightly 接入）
        std::string name;
        double v = 0.0;
        while (in >> name >> v) base[name] = v;
        in.close();
    }
    const bool write = base.empty();
    for (const auto& r : results) {
        if (write) base[r.name] = r.p99_us;
    }
    if (write) {
        std::ofstream out(file);
        for (const auto& [n, v] : base) out << n << " " << v << "\n";
    }
    return base;
}

}   // namespace

int main() {
    std::vector<BenchResult> results;

    // ── 1) logdb.append：批落盘（CI 小规格：2000 事件 × 批 64）──────────
    {
        const auto dir = fs::temp_directory_path() /
                         ("oly-bench-logdb-" + UlidFactory{}.next().str());
        constexpr uint64_t kEvents = 2000;
        constexpr std::size_t kBatch = 64;
        auto store = logdb::SegmentStore::open(
            dir, events::StreamRef{events::StreamKind::Session,
                                   UlidFactory{}.next().bytes()},
            0);
        if (!store) {
            std::fprintf(stderr, "bench logdb open failed\n");
            return 1;
        }
        uint64_t seq = 0;
        const auto r = measure("logdb.append", kEvents / kBatch, [&](std::size_t) {
            std::vector<events::EventEnvelope> batch;
            batch.reserve(kBatch);
            for (std::size_t i = 0; i < kBatch; ++i) batch.push_back(synth_event(seq++));
            (void)store->append(batch);
        });
        results.push_back(r);
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // ── 2) codec.hash：规范编码 + SHA-256（每事件 CPU 段）───────────────
    {
        constexpr std::size_t kIters = 20000;
        const auto r = measure("codec.hash", kIters, [&](std::size_t i) {
            auto e = synth_event(i);
            (void)sha256(events::canonical_bytes(e));
        });
        results.push_back(r);
    }

    // ── 3) memory.recall：千册召回（10 人 × 100 条）────────────────────
    {
        memory::Store mem;
        std::vector<memory::LongTermEntry> batch;
        for (int p = 0; p < 10; ++p) {
            for (int i = 0; i < 100; ++i) {
                memory::LongTermEntry e;
                e.owner = PrincipalId::from_bytes(UlidFactory{}.next().bytes());
                e.persona = e.owner;
                e.session = SessionId::from_bytes(UlidFactory{}.next().bytes());
                e.kind = memory::EntryKind::Summary;
                e.content = "月下庭院 锚点" + std::to_string(i % 7) + " 夜话";
                e.importance = 0.3 + 0.05 * (i % 8);
                e.source_seqs = {static_cast<uint64_t>(i + 1)};
                e.valid = memory::TimeRange{1, ~0ull};
                batch.push_back(std::move(e));
            }
        }
        (void)mem.submit_candidates(batch);
        mem.publish();
        const auto view = mem.view();
        std::vector<memory::Recalled> out;
        constexpr std::size_t kQueries = 200;
        const auto r = measure("memory.recall", kQueries, [&](std::size_t i) {
            std::vector<PrincipalId> members{batch[i % batch.size()].owner};
            view->recall(batch[i % batch.size()].persona, members,
                         "锚点" + std::to_string(i % 7), ~0ull, 8, out);
        });
        results.push_back(r);
    }

    // ── 4) wheel.advance：512 键轮式推进（自续登记形态）────────────────
    {
        exec::TickWheel wheel;
        constexpr std::size_t kKeys = 512;
        constexpr int kTicks = 200;
        for (std::size_t i = 0; i < kKeys; ++i) {
            wheel.insert(0x1000 + i, static_cast<uint64_t>(i % kTicks) + 1);
        }
        const auto r = measure("wheel.advance", kTicks, [&](std::size_t t) {
            for (const auto due : wheel.advance(static_cast<uint64_t>(t) + 1)) {
                (void)due;
            }
            for (std::size_t i = 0; i < kKeys; ++i) {
                wheel.insert(0x1000 + i, static_cast<uint64_t>(t) + 1 + kTicks);
            }
        });
        results.push_back(r);
    }

    // ── 报告 + 基线落盘/对比 ───────────────────────────────────────────
    std::error_code mkc;
    fs::create_directories("bench/results", mkc);
    const auto base = load_or_make_baseline(results, "bench/results/baseline.json");

    for (const auto& r : results) {
        std::printf("bench name=%s iters=%zu p50_us=%.2f p99_us=%.2f ops_per_s=%.0f",
                    r.name.c_str(), r.iters, r.p50_us, r.p99_us, r.ops_per_s);
        if (const auto it = base.find(r.name); it != base.end() && it->second > 0.0) {
            std::printf(" vs_baseline=%.2fx", r.p99_us / it->second);
        }
        std::printf("\n");
    }
    return 0;
}
