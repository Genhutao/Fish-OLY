// 记忆召回的规模基线（v2 提案 M0/M1 的"先量后改"基础设施）。
//
// 本文件**不设性能阈值**——在没有改造前后对比数据前设阈值是拍脑袋。
// 它的职责是：① 用足够规模的数据构造出真实热点；② 记录当前耗时供对比；
// ③ 钉住语义正确性，确保后续索引改造（map → 排序 vector）没有绕过判定逻辑。
#include <oly/core/id.hpp>
#include <oly/memory/memory.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <string>
#include <vector>

using namespace oly;

namespace {

const auto kOwner = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
const auto kPersona = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
const auto kSession = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();

// 造一批事实：12 个两两不共享 bigram 的判别词循环使用。
// 每个 id 由 sources+content 指纹决定，submit_candidates 内部按指纹排序。
std::vector<memory::LongTermEntry> make_batch(const std::size_t n) {
    static const char* kWords[] = {"古井", "石阶", "铜铃", "苔痕", "月影", "桂香",
                                   "残碑", "旧伞", "纸灯", "断弦", "寒钟", "薄雪"};
    std::vector<memory::LongTermEntry> out;
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        memory::LongTermEntry e;
        e.owner = kOwner;
        e.persona = kPersona;
        e.session = kSession;
        e.kind = memory::EntryKind::Fact;
        // 判别词两两不共享 bigram。规模靠 importance/seq 差异制造，
        // 不用数字编号（"0记" 与 "410记" 会共享 "0记" 二元组，判别词不唯一）。
        // 12 个词循环使用：同一判别词有多条候选，正好模拟真实竞争场景。
        e.content = kWords[i % 12];
        e.importance = 0.3 + (i % 7) * 0.1;
        e.source_seqs = {i + 1, i + 2};
        e.valid = memory::TimeRange{i + 1, ~0ull};
        e.observed_seq = i + 1;
        out.push_back(std::move(e));
    }
    return out;
}

}   // namespace

TEST_CASE("规模基线：万级候选的召回耗时与语义不变量", "[unit][memory][scale]") {
    constexpr std::size_t kN = 10000;
    auto batch = make_batch(kN);

    memory::Store st;
    REQUIRE(st.submit_candidates(batch) == kN);
    st.publish();
    const auto view = st.view();
    REQUIRE(view->entry_count() == kN);

    // ── ① 语义不变量：判别词必须命中本词候选（不含其他词）─────────────
    // 这条与 P36 同构，只是规模大三个数量级——若索引改造漏掉候选，这里先红。
    const PrincipalId room[] = {kOwner};
    std::vector<memory::Recalled> hits;
    view->recall(kPersona, room, "古井", 20000, 5, hits);
    REQUIRE_FALSE(hits.empty());
    for (const auto& h : hits) REQUIRE(h.content == "古井");

    // ── ② 记录耗时（不设阈值）────────────────────────────────────────
    // 用多次求和抵消单次抖动；WARN 输出供改造前后人工对比。
    constexpr int kRounds = 50;
    const auto t0 = std::chrono::steady_clock::now();
    std::size_t sink = 0;
    for (int r = 0; r < kRounds; ++r) {
        view->recall(kPersona, room, "古井", 20000, 5, hits);
        sink += hits.size();
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0);
    REQUIRE(sink > 0);   // 防编译器把循环优化掉
    WARN("recall scale baseline: n=" << kN << " rounds=" << kRounds
         << " total_us=" << elapsed.count() << " avg_us=" << (elapsed.count() / kRounds));
}

TEST_CASE("规模基线：失效链查询的正确性（索引改造的语义护栏）", "[unit][memory][scale]") {
    // 构造一条取代链：A ← B ← C。改造 map → 排序 vector 后，上溯裁决必须逐位一致。
    auto batch = make_batch(64);
    memory::Store st;
    REQUIRE(st.submit_candidates(batch) == batch.size());
    st.publish();

    // 取册内前一条作为被取代者。**必须按值拷贝**：后续 submit_candidates 会
    // publish 新 View（整册重制），持有旧 View 的元素引用会悬垂（实测 SIGSEGV）。
    const auto a = st.view()->entry_at(0);
    auto b = a;
    b.content = a.content + "改";
    b.supersedes = a.id;
    b.observed_seq = a.observed_seq + 10;
    b.source_seqs = {900, 901};
    auto c = b;
    c.content = b.content + "再改";
    c.supersedes = b.id;
    c.observed_seq = b.observed_seq + 10;
    c.source_seqs = {902, 903};

    REQUIRE(st.submit_candidates({&b, 1}) == 1);
    REQUIRE(st.submit_candidates({&c, 1}) == 1);
    st.publish();

    const PrincipalId room[] = {kOwner};
    std::vector<memory::Recalled> hits;
    // at_seq 在 c 之前 → a 仍权威（时间旅行）
    st.view()->recall(kPersona, room, a.content, a.observed_seq + 1, 20, hits);
    bool found_a = false;
    for (const auto& h : hits) found_a |= (h.id == a.id);
    REQUIRE(found_a);

    // at_seq 在 c 之后 → a 与 b 都被抑制，只剩 c
    hits.clear();
    st.view()->recall(kPersona, room, c.content, c.observed_seq + 1, 20, hits);
    REQUIRE_FALSE(hits.empty());
    for (const auto& h : hits) {
        REQUIRE(h.id != a.id);
        REQUIRE(h.id != b.id);
    }
}
