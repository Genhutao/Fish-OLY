// P34 衰减三细节（docs/04-engineering.md M2-4 / 提案 §4.2 P34）：
//   ① decay 从 imp0 起算且**不写回**——写回会让每次召回再衰减一次（自我强化），
//      并把读路径变成写入方；本用例用"连续三次同点召回分数恒等"直接证伪写回。
//   ② 重提刷新 last_seq——旧事被重新提起即重新变"新"；回滚必须把它退回去。
//   ③ 标签只做零重合保底——凭标签入册但不压过正文命中；无标签零重合仍不入册。
// 三条都必须"默认关闭时行为逐位不变"（黄金回放的前提）。
#include <oly/core/id.hpp>
#include <oly/memory/memory.hpp>
#include <oly/memory/summarizer.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <vector>

using namespace oly;

namespace {

const auto kOwner = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
const auto kPersona = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
const auto kSession = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();

MemoryId id_of(const memory::LongTermEntry& e) {
    const auto fp = memory::fingerprint(e);
    Ulid::Bytes b{};
    std::copy_n(fp.bytes.begin(), 16, b.begin());
    return MemoryId::from_bytes(b);
}

memory::LongTermEntry entry(const std::string& content, const uint64_t seq0) {
    memory::LongTermEntry e;
    e.owner = kOwner;
    e.persona = kPersona;
    e.session = kSession;
    e.kind = memory::EntryKind::Fact;
    e.content = content;
    e.importance = 0.3;
    e.source_seqs = {seq0, seq0 + 1};
    e.valid = memory::TimeRange{0, ~0ull};   // 本套用例只测衰减，不测时效区间
    e.observed_seq = seq0;
    return e;
}

std::vector<memory::Recalled> recall_at(const memory::Store& st, const std::string& query,
                                        const uint64_t at_seq) {
    const PrincipalId in_room[] = {kOwner};
    std::vector<memory::Recalled> out;
    st.view()->recall(kPersona, in_room, query, at_seq, 8, out);
    return out;
}

}   // namespace

TEST_CASE("P34 ① 衰减从 imp0 起算，且连续召回不自我衰减（不写回）", "[unit][memory][p34]") {
    auto e = entry("你喜欢安静的地方", 100);
    e.initial_importance = 0.9;
    e.last_seq = 100;   // 起点 = 观测位点（写入侧定型）

    memory::Store st;
    REQUIRE(st.submit_candidates(std::span{&e, 1}) == 1);
    st.publish();

    // 同点召回：无衰减 → 生效重要度 = imp0
    const auto r0 = recall_at(st, "安静", 100);
    REQUIRE(r0.size() == 1);
    const double fresh = r0.front().effective_importance;
    REQUIRE(fresh == Catch::Approx(0.9).margin(1e-3));

    // 不写回：同一 at_seq 连续召回，生效值逐位不变（写回形态会逐次减半）
    for (int i = 0; i < 2; ++i) {
        const auto again = recall_at(st, "安静", 100);
        REQUIRE(again.size() == 1);
        REQUIRE(again.front().effective_importance == fresh);
    }

    // 两个半衰（2048×2）：0.9 × 0.25 = 0.225（地板 0.25）
    const auto r2 = recall_at(st, "安静", 100 + 2048 * 2);
    REQUIRE(r2.size() == 1);
    REQUIRE(r2.front().effective_importance == Catch::Approx(0.225).margin(2e-3));

    // 未来位点（at < last）恒为新鲜：时间旅行不额外衰减
    const auto r3 = recall_at(st, "安静", 50);
    REQUIRE(r3.size() == 1);
    REQUIRE(r3.front().effective_importance == Catch::Approx(0.9).margin(1e-3));
}

TEST_CASE("P34 ① 未设 imp0 的条目沿用常量重要度（默认关闭 = 行为不变）", "[unit][memory][p34]") {
    auto e = entry("你喜欢安静的地方", 100);
    e.importance = 0.7;   // imp0 == 0 → 不启用衰减

    memory::Store st;
    REQUIRE(st.submit_candidates(std::span{&e, 1}) == 1);
    st.publish();

    const auto far = recall_at(st, "安静", 100 + 2048 * 8);
    REQUIRE(far.size() == 1);
    REQUIRE(far.front().effective_importance == Catch::Approx(0.7));   // 远位点也不衰减
}

TEST_CASE("P34 ② 重提刷新 last_seq，回滚（rewind）把它退回去", "[unit][memory][p34]") {
    auto e = entry("你喜欢安静的地方", 100);
    e.initial_importance = 0.8;
    e.last_seq = 100;

    memory::Store st;
    REQUIRE(st.submit_candidates(std::span{&e, 1}) == 1);
    st.publish();
    const auto id = id_of(e);

    const uint64_t at = 100 + 2048 * 3;   // 三个半衰之后：衰减到地板
    const auto stale = recall_at(st, "安静", at);
    REQUIRE(stale.size() == 1);
    REQUIRE(stale.front().effective_importance == Catch::Approx(0.8 * 0.25).margin(2e-3));

    // 重提（最后一条提及在 at-100 处）→ 近因与衰减同时回升
    REQUIRE(st.touch(id, at - 100));
    st.publish();
    const auto touched = recall_at(st, "安静", at);
    REQUIRE(touched.size() == 1);
    REQUIRE(touched.front().last_seq == at - 100);
    REQUIRE(touched.front().effective_importance >
            stale.front().effective_importance);   // 重提即变"新"

    // 回滚到重提之前：last_seq 退回（≤ observed_seq 时归零 = 回落 observed_seq）
    REQUIRE(st.rewind(100));
    st.publish();
    const auto rewound = recall_at(st, "安静", at);
    REQUIRE(rewound.size() == 1);
    REQUIRE(rewound.front().last_seq == 100);
    REQUIRE(rewound.front().effective_importance ==
            Catch::Approx(stale.front().effective_importance).margin(1e-3));
}

TEST_CASE("P34 ② touch 未知 id / 后退时点不生效", "[unit][memory][p34]") {
    auto e = entry("你喜欢安静的地方", 100);
    e.initial_importance = 0.8;
    e.last_seq = 100;

    memory::Store st;
    REQUIRE(st.submit_candidates(std::span{&e, 1}) == 1);
    st.publish();

    REQUIRE_FALSE(st.touch(MemoryId::from_bytes(Ulid::Bytes{}), 500));   // 册内无此 id
    REQUIRE(st.touch(id_of(e), 900));   // 命中 → 前进
    REQUIRE(st.touch(id_of(e), 700));   // 命中但只前进不后退（返回 true = 条目存在）
    st.publish();
    const auto r = recall_at(st, "安静", 900);
    REQUIRE(r.size() == 1);
    REQUIRE(r.front().last_seq == 900);
}

TEST_CASE("P34 ③ 标签只做零重合保底：能入册但压不过正文命中", "[unit][memory][p34]") {    auto by_tag = entry("山间的清晨", 100);   // 正文与查询零重合
    by_tag.tags = {"喜欢"};
    auto by_text = entry("你喜欢吃辣的", 101);   // 正文命中

    memory::Store st;
    const memory::LongTermEntry batch[] = {by_tag, by_text};
    REQUIRE(st.submit_candidates(batch) == 2);
    st.publish();

    const auto got = recall_at(st, "你喜欢吃什么", 200);
    REQUIRE(got.size() == 2);
    REQUIRE(got[0].content == "你喜欢吃辣的");   // 正文命中在前（标签不压过正文）
    REQUIRE(got[1].content == "山间的清晨");     // 标签命中保底入册

    // 对照：同一正文但无标签 → 零重合不入册（旧行为不变）
    auto plain = entry("山间的清晨", 300);
    memory::Store st2;
    REQUIRE(st2.submit_candidates(std::span{&plain, 1}) == 1);
    st2.publish();
    REQUIRE(recall_at(st2, "你喜欢吃什么", 400).empty());
}

TEST_CASE("P34 摘要器：第二人称只改段首，imp0/tags 随候选落册", "[unit][memory][p34]") {
    memory::SummarizerConfig cfg;
    cfg.window = 2;
    cfg.second_person = true;
    cfg.initial_importance = 0.6;
    cfg.tags = {"关系"};

    const memory::FoldedMessage msgs[] = {
        {1, kOwner, "用户喜欢安静"},
        {2, kPersona, "嗯。"},
        {3, kOwner, "该用户讨厌吵闹"},
        {4, kPersona, "好。"},
    };
    const auto out = memory::fold_messages(kSession, kOwner, kPersona, 1, 0, cfg, msgs);
    REQUIRE(out.size() == 2);
    REQUIRE(out[0].content == "你喜欢安静；嗯。");   // 段首"用户"→"你"
    REQUIRE(out[1].content == "你讨厌吵闹；好。");   // 长词"该用户"优先命中（不被"用户"截胡）
    // 写入侧定型：imp0 + last_seq 起点 = 观测位点；标签随候选（不入指纹）
    REQUIRE(out[0].initial_importance == 0.6);
    REQUIRE(out[0].last_seq == 2);
    REQUIRE(out[0].tags == std::vector<std::string>{"关系"});
    // 确定性：同输入同候选（重建协议的前提）
    const auto again = memory::fold_messages(kSession, kOwner, kPersona, 1, 0, cfg, msgs);
    REQUIRE(memory::fingerprint(again[0]) == memory::fingerprint(out[0]));
}

TEST_CASE("P34 摘要器默认关闭：不启用衰减、不改人称（既有行为不变）", "[unit][memory][p34]") {
    memory::SummarizerConfig cfg;
    cfg.window = 2;
    const memory::FoldedMessage msgs[] = {
        {1, kOwner, "用户喜欢安静"},
        {2, kPersona, "嗯。"},
    };
    const auto out = memory::fold_messages(kSession, kOwner, kPersona, 1, 0, cfg, msgs);
    REQUIRE(out.size() == 1);
    REQUIRE(out[0].content == "用户喜欢安静；嗯。");
    REQUIRE(out[0].initial_importance == 0.0);
    REQUIRE(out[0].last_seq == 0);
    REQUIRE(out[0].tags.empty());
}
