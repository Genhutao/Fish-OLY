// P36 数值闸门（docs/14 §3 M2-4 / 风险 15）：自建记忆黄金集进 CI。
// 外部评测分数只作相对回归，真正卡线的是本文件——每个查询的"正确答案"由构造决定，
// 因此断言可以写"应当是什么"而不是"现在是什么"：
//   recall@5 = 1.0 —— 每问的目标条必须出现在前 5（构造上判别词唯一，无理由缺席）
//   MRR      = 1.0 —— 唯一判别词查询必须排第 1；歧义查询按融合权重（重要度/置信）
//                     也应排第 1
//   clean    = 0   —— 作用域硬过滤：不在座主体的记忆零命中（N4）
// 任何打分权重、过滤顺序、定点化被改坏，这里会按预测原因红（不是快照式断言）。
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

struct Query {
    std::string text;
    MemoryId target;
};

// 跑一组查询，返回 [recall@5, MRR]
std::pair<double, double> score_queries(const memory::View& view, const PrincipalId persona,
                                        const std::span<const PrincipalId> room,
                                        const std::vector<Query>& queries,
                                        const std::size_t at_seq) {
    if (queries.empty()) return {1.0, 1.0};
    std::size_t found = 0;
    double rr = 0.0;
    for (const auto& q : queries) {
        std::vector<memory::Recalled> hits;
        view.recall(persona, room, q.text, at_seq, 5, hits);
        for (std::size_t r = 0; r < hits.size(); ++r) {
            if (hits[r].id == q.target) {
                ++found;
                rr += 1.0 / static_cast<double>(r + 1);
                break;
            }
        }
    }
    return {static_cast<double>(found) / static_cast<double>(queries.size()),
            rr / static_cast<double>(queries.size())};
}

}   // namespace

TEST_CASE("P36 数值闸门：唯一判别词查询 recall@5 = 1、MRR = 1", "[golden][memory][p36]") {
    // 判别词表两两不共享二元组（"锚点3" 与 "锚点13" 会共享 "点3"——前缀式编号
    // 造不出唯一判别，故用互不重叠的词）
    static const char* kWords[] = {"古井", "石阶", "铜铃", "苔痕", "月影", "桂香",
                                   "残碑", "旧伞", "纸灯", "断弦", "寒钟", "薄雪"};
    memory::Store st;
    std::vector<Query> queries;
    std::vector<memory::LongTermEntry> batch;
    for (int k = 0; k < 12; ++k) {
        auto e = fact(std::string{"夜话第"} + std::to_string(k + 1) + "则：" + kWords[k] + "。",
                      k % 2 == 0 ? kOwner : kMate, static_cast<uint64_t>(k + 1), 0.4, 1.0);
        queries.push_back({kWords[k], id_of(e)});
        batch.push_back(std::move(e));
    }
    REQUIRE(st.submit_candidates(batch) == batch.size());
    st.publish();

    const PrincipalId room[] = {kOwner, kMate};
    const auto [r5, mrr] = score_queries(*st.view(), kPersona, room, queries, 100);
    REQUIRE(r5 == 1.0);    // 判别词唯一 → 目标必在前 5
    REQUIRE(mrr == 1.0);   // 且必排第 1（无竞争条共享该二元组）
}

TEST_CASE("P36 数值闸门：歧义查询按融合权重（重要度/置信）排序", "[golden][memory][p36]") {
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

TEST_CASE("P36 数值闸门：clean —— 作用域外零命中（含 pin）", "[golden][memory][p36]") {
    memory::Store st;
    std::vector<Query> queries;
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
    const auto [r5, mrr] = score_queries(*st.view(), kPersona, alone, queries, 100);
    REQUIRE(r5 == 0.0);   // 丙不在座：零命中即"干净"
    REQUIRE(mrr == 0.0);

    // 正控：丙在座后同一查询命中率恢复（证明上面不是"记不住"，而是"不外泄"）
    const PrincipalId together[] = {kOwner, kOutsider};
    const auto [r5b, mrrb] = score_queries(*st.view(), kPersona, together, queries, 100);
    REQUIRE(r5b == 1.0);
    REQUIRE(mrrb == 1.0);
}
