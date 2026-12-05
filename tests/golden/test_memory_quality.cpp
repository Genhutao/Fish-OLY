// P36 / A2 数值闸门（docs/04-engineering.md M2-4 / 风险 15；docs/03-decisions.md Wave A）：
// 自建记忆黄金集进 CI。外部评测分数只作相对回归，真正卡线的是本文件——
// 每个查询的"正确答案"由构造决定，因此断言可以写"应当是什么"而不是"现在是什么"。
//
// 题型分层（docs/05-memory.md 的修正）：
//   lexical    判别词字面出现在目标条 → 硬卡 1.0（退化 = 倒排/闸被改坏）
//   ambiguity  共享查询词、按融合权重排序 → 硬卡名次
//   clean      作用域外零命中（N4）→ 硬卡 0
//   silence    问从未发生的事 → 硬卡零召回（与 clean 不是同一个量）
//   paraphrase 近义改写 → **只记录不卡线**：词法路下必然不可达，
//              把阈值当硬卡会倒逼引入违反确定性重放的向量路。
//
// 指标函数在 support/memory_eval.hpp，与其它评测共用一份（防口径漂移）。
#include "support/memory_eval.hpp"

#include <oly/core/id.hpp>
#include <oly/memory/memory.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <vector>

using namespace oly;

namespace {

const auto kOwner = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
const auto kMate = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
const auto kPersona = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FCX").value();
const auto kOutsider = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();
const auto kSession = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FEZ").value();

// 24 个判别词：两两不共享二元组——首字唯一、次字唯一（"：X"/"X"/"X。" 三段都唯一），
// 因此 lexical 的 1.0 是构造决定的，不是碰运气。
constexpr const char* kWords[] = {
    "古井", "石阶", "铜铃", "苔痕", "月影", "桂香", "残碑", "旧伞", "纸灯", "断弦", "寒钟", "薄雪",
    "竹帘", "砚台", "鹤羽", "松涛", "素笺", "玉簪", "青瓷", "雪泥", "梅枝", "兰烬", "棋局", "茶烟",
};

MemoryId id_of(const memory::LongTermEntry& e) {
    const auto fp = memory::fingerprint(e);
    Ulid::Bytes b{};
    std::copy_n(fp.bytes.begin(), 16, b.begin());
    return MemoryId::from_bytes(b);
}

memory::LongTermEntry fact(const std::string& content, const PrincipalId owner, const uint64_t seq,
                           const double imp, const double conf) {
    memory::LongTermEntry e;
    e.owner = owner;
    e.persona = kPersona;
    e.session = kSession;
    e.kind = memory::EntryKind::Fact;
    e.content = content;
    e.importance = imp;
    e.confidence = conf;
    e.source_seqs = {seq, seq + 1};
    e.valid = memory::TimeRange{seq, ~0ull};
    e.observed_seq = seq;
    return e;
}

// 24 条语料（编译期常量，不读文件）：换目录/换机器结果逐位相同。
std::vector<memory::LongTermEntry> lexical_corpus() {
    std::vector<memory::LongTermEntry> batch;
    batch.reserve(24);
    for (int k = 0; k < 24; ++k) {
        batch.push_back(fact(std::string{"夜话第"} + std::to_string(k + 1) + "则：" + kWords[k] + "。",
                             k % 2 == 0 ? kOwner : kMate, static_cast<uint64_t>(k + 1), 0.4, 1.0));
    }
    return batch;
}

}   // namespace

TEST_CASE("A2 评测：唯一判别词 24 条 recall@5 = 1、MRR = 1", "[golden][memory][quality]") {
    memory::Store st;
    const auto batch = lexical_corpus();
    std::vector<test::EvalQuery> queries;
    for (int k = 0; k < 24; ++k) queries.push_back({kWords[k], id_of(batch[k])});
    REQUIRE(st.submit_candidates(batch) == batch.size());
    st.publish();

    const PrincipalId room[] = {kOwner, kMate};
    const auto s = test::score_queries(*st.view(), kPersona, room, queries, 100);
    REQUIRE(s.recall5 == 1.0);   // 判别词唯一 → 目标必在前 5
    REQUIRE(s.mrr == 1.0);       // 且必排第 1
}

TEST_CASE("P36 数值闸门：歧义查询按融合权重（重要度/置信）排序", "[golden][memory][quality]") {
    memory::Store st;
    // 三条共享查询二元组（"旧约"），关键词信号完全相同 → 名次只由融合权重决定
    const auto weak = fact("旧约其一，语焉不详。", kOwner, 1, 0.2, 1.0);
    const auto mid = fact("旧约其二，语及重逢。", kOwner, 4, 0.5, 1.0);
    const auto strong = fact("旧约其三，愿其可践。", kOwner, 7, 0.9, 1.0);
    const std::vector<memory::LongTermEntry> batch{weak, mid, strong};
    REQUIRE(st.submit_candidates(batch) == 3);
    st.publish();

    const PrincipalId room[] = {kOwner};
    std::vector<memory::Recalled> hits;
    st.view()->recall(kPersona, room, "旧约", 10, 5, hits);
    REQUIRE(hits.size() == 3);
    REQUIRE(hits[0].id == id_of(strong));   // 重要度 0.9 居首
    REQUIRE(hits[1].id == id_of(mid));
    REQUIRE(hits[2].id == id_of(weak));
}

TEST_CASE("P36 数值闸门：clean —— 作用域外零命中（含 pin）", "[golden][memory][quality]") {
    memory::Store st;
    std::vector<test::EvalQuery> queries;
    std::vector<memory::LongTermEntry> batch;
    for (int k = 0; k < 6; ++k) {
        auto e = fact("丙的私记第" + std::to_string(k) + "则，锚点" + std::to_string(k) + "。",
                      kOutsider, static_cast<uint64_t>(k + 1), 1.0, 1.0);
        queries.push_back({"锚点" + std::to_string(k), id_of(e)});
        batch.push_back(std::move(e));
    }
    REQUIRE(st.submit_candidates(batch) == batch.size());
    // 全部钉定：pin 只豁免相关性闸，不豁免作用域
    for (const auto& e : batch) {
        memory::Review r;
        r.op = memory::ReviewOp::PinImportance;
        r.by = kOutsider;
        r.importance = 1.0;
        REQUIRE(st.review(memory::fingerprint(e), r).has_value());
    }
    st.publish();

    const PrincipalId alone[] = {kOwner};
    const auto s = test::score_queries(*st.view(), kPersona, alone, queries, 100);
    REQUIRE(s.recall5 == 0.0);   // 丙不在座：零命中即"干净"
    REQUIRE(s.mrr == 0.0);

    // 正控：丙在座后同一查询命中率恢复（证明上面不是"记不住"，而是"不外泄"）
    const PrincipalId together[] = {kOwner, kOutsider};
    const auto sb = test::score_queries(*st.view(), kPersona, together, queries, 100);
    REQUIRE(sb.recall5 == 1.0);
    REQUIRE(sb.mrr == 1.0);
}

TEST_CASE("A2 评测：silence —— 问从未发生的事必须零召回", "[golden][memory][quality]") {
    memory::Store st;
    const auto batch = lexical_corpus();
    REQUIRE(st.submit_candidates(batch) == batch.size());
    st.publish();

    // 这些查询与任何语料零二元组重合（问的是世界里没有的事）。
    // 相关性闸（"重合 > 0"）应让它们全部沉默；任何命中都说明闸漏了。
    const std::vector<std::string> absent{"檐下风铃", "井中观月", "雪落无声", "夜市灯火"};
    const PrincipalId room[] = {kOwner, kMate};
    const auto rate = test::silence_rate(*st.view(), kPersona, room, absent, 100);
    REQUIRE(rate == 0.0);   // 零噪声

    // 正控：把其中一个改成语料里真实存在的判别词 → 必须打破沉默
    // （证明 silence_rate 不是恒 0 的空壳）
    const std::vector<std::string> present{"古井"};
    REQUIRE(test::silence_rate(*st.view(), kPersona, room, present, 100) == 1.0);
}

TEST_CASE("A3 共用指标：recall@5 的 limit 固定为 5（第 6 名不算命中）",
          "[golden][memory][quality]") {
    // 指标实现集中在 support/memory_eval.hpp；这里钉死它的口径，防止有人
    // "顺手把 limit 调大"让指标虚高。六条共享查询词、目标重要度最低排第 6：
    // 前 5 内找不到 → recall@5 = 0，MRR（同样只在前 5 内计名次）= 0。
    // 把 limit 改成 6 时 recall5 会变 1，本用例必红（A3 验收）。
    memory::Store st;
    std::vector<memory::LongTermEntry> batch;
    for (int k = 0; k < 6; ++k) {
        batch.push_back(fact("共同词其一" + std::to_string(k) + "。", kOwner,
                             static_cast<uint64_t>(k + 1), 0.1 * (k + 1), 1.0));
    }
    REQUIRE(st.submit_candidates(batch) == 6);
    st.publish();

    const PrincipalId room[] = {kOwner};
    const std::vector<test::EvalQuery> q{{"共同词", id_of(batch[0])}};   // 0.1 → 第 6
    const auto s = test::score_queries(*st.view(), kPersona, room, q, 100);
    REQUIRE(s.recall5 == 0.0);
    REQUIRE(s.mrr == 0.0);   // MRR 口径也是前 5：第 6 名不计名次
}

TEST_CASE("A2 评测：paraphrase 在词法路不可达（记录并钉住设计事实）",
          "[golden][memory][quality]") {
    // 近义改写（古井→老井）与判别词零二元组重合，词法路必然掉出——这不是 bug 是设计。
    // 本用例断言"当前为 0"，把"尚未引入向量路"钉成设计事实：
    // 若将来接入 embedding 使分数上升，这里必红，强制在 PR 里更新基线并说明代价
    // （确定性重放 vs 召回率，docs/05-memory.md）——这正是"变更留痕"，而不是硬卡逼向量路。
    memory::Store st;
    const auto well = fact("村口有一口古井，井水清冽。", kOwner, 1, 0.5, 1.0);
    const auto bell = fact("檐下挂着铜铃，风起时作响。", kOwner, 3, 0.5, 1.0);
    const std::vector<memory::LongTermEntry> batch{well, bell};
    REQUIRE(st.submit_candidates(batch) == 2);
    st.publish();

    const PrincipalId room[] = {kOwner};
    // 三条都必须与原文**零二元组重合**（否则不是 paraphrase 而是词序/局部复述，
    // 会命中词法路，测不到"近义改写不可达"这个设计事实）。
    const std::vector<test::EvalQuery> paraphrases{
        {"老井的水很甜", id_of(well)},
        {"门口那口老井", id_of(well)},
        {"门口挂的响器", id_of(bell)},   // 铃铛→响器，且避开"檐下"
    };
    const auto s = test::score_queries(*st.view(), kPersona, room, paraphrases, 100);
    // 记录实际值（供"是否值得上向量路"的决策；不参与卡线）
    INFO("paraphrase recall@5=" << s.recall5 << " mrr=" << s.mrr);
    REQUIRE(s.recall5 == 0.0);   // 词法路设计事实：近义改写不可达
    REQUIRE(s.mrr == 0.0);
}
