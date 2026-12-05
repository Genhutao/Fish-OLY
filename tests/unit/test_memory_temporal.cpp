// P35 双时态 / P06 定点融合 / N4 硬过滤（docs/04-engineering.md M2-4 记忆目标态）。
// 三块验收：
//   P35 —— ADD-only 失效链（新条声明取代旧条，旧条不可变）+ 时间旅行语义
//          （后继未观测/已失效时旧条仍权威）+ 环防御；
//   P06 —— Q16.16 定点五信号融合：候选投递顺序打乱后 TopK 逐条不变；
//   N4  —— 作用域是硬过滤，先于融合且不参与加权（不在座主体零泄露，pin 也不豁免）。
#include <oly/core/id.hpp>
#include <oly/memory/memory.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <vector>

using namespace oly;

namespace {

const auto kOwner = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();     // 用户
const auto kPersona = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();   // 角色
const auto kStranger = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FCX").value();  // 丙（非归属）
const auto kSession = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();

// 候选的内容寻址 id = 指纹前 16 字节（与 Store::submit_candidates 同规则）
MemoryId id_of(const memory::LongTermEntry& e) {
    const auto fp = memory::fingerprint(e);
    Ulid::Bytes b{};
    std::copy_n(fp.bytes.begin(), 16, b.begin());
    return MemoryId::from_bytes(b);
}

memory::LongTermEntry fact(const std::string& content, const uint64_t seq0, const double imp) {
    memory::LongTermEntry e;
    e.owner = kOwner;
    e.persona = kPersona;
    e.session = kSession;
    e.kind = memory::EntryKind::Fact;
    e.content = content;
    e.importance = imp;
    e.source_seqs = {seq0, seq0 + 1};
    e.valid = memory::TimeRange{seq0, ~0ull};
    e.observed_seq = seq0;
    return e;
}

}   // namespace

TEST_CASE("P35 失效链：ADD-only 取代 + 时间旅行语义 + 环防御", "[unit][memory][p35]") {
    const PrincipalId in_room[] = {kOwner};

    // ── ① 后继在查询位点有效且已观测 → 旧条不召回（"被改写"）──
    {
        memory::Store st;
        const auto a = fact("铜锁为旧制。", 1, 0.5);
        const auto aid = id_of(a);
        auto b = fact("铁锁为新制。", 20, 0.5);
        b.supersedes = aid;   // ADD-only：只新增一条声明取代，A 本身不可变
        b.observed_seq = 20;
        const std::vector<memory::LongTermEntry> batch{a, b};
        REQUIRE(st.submit_candidates(batch) == 2);
        st.publish();

        std::vector<memory::Recalled> hits;
        st.view()->recall(kPersona, in_room, "铜锁", 99, 10, hits);
        REQUIRE(hits.empty());   // 99 位点：A 已被 B 取代

        // ── ② 后继尚未观测（查询 10 < observed 20）→ 旧条仍权威（不污染过去）──
        st.view()->recall(kPersona, in_room, "铜锁", 10, 10, hits);
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].content == "铜锁为旧制。");
        REQUIRE(hits[0].superseded_by == id_of(b));   // "将于更晚位点被改写"
        REQUIRE(hits[0].observed_seq == 1);
    }

    // ── ③ 失效链传递：A←B←C 时 A、B 同时退出 ──
    {
        memory::Store st;
        const auto a = fact("铜锁为旧制。", 1, 0.5);
        auto b = fact("铁锁为新制。", 20, 0.5);
        b.supersedes = id_of(a);
        b.observed_seq = 20;
        auto c = fact("银锁为今制。", 40, 0.5);
        c.supersedes = id_of(b);
        c.observed_seq = 40;
        const std::vector<memory::LongTermEntry> batch{a, b, c};
        REQUIRE(st.submit_candidates(batch) == 3);
        st.publish();

        std::vector<memory::Recalled> hits;
        st.view()->recall(kPersona, in_room, "铜锁 铁锁", 99, 10, hits);
        REQUIRE(hits.empty());   // A 由 B 退出、B 由 C 退出（整链收敛到最新条）

        // 位点 30：C 尚未观测（40）→ B 仍权威 → A 由 B 退出
        st.view()->recall(kPersona, in_room, "铜锁 铁锁", 30, 10, hits);
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].content == "铁锁为新制。");
        REQUIRE(hits[0].superseded_by == id_of(c));
    }

    // ── ④ 后继在查询位点已失效时继续上溯（历史区间裁决）──
    {
        memory::Store st;
        const auto a = fact("铜锁为旧制。", 1, 0.5);
        auto b = fact("铁锁为新制。", 20, 0.5);
        b.supersedes = id_of(a);
        b.observed_seq = 20;
        b.valid = memory::TimeRange{20, 25};   // B 只在 [20,25] 成立
        auto c = fact("银锁为今制。", 40, 0.5);
        c.supersedes = id_of(b);
        c.observed_seq = 40;
        const std::vector<memory::LongTermEntry> batch{a, b, c};
        REQUIRE(st.submit_candidates(batch) == 3);
        st.publish();

        std::vector<memory::Recalled> hits;
        // 位点 30：B 已过有效期 → 上溯看 C，但 C 未观测（40 > 30）→ A 仍权威
        st.view()->recall(kPersona, in_room, "铜锁", 30, 10, hits);
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].content == "铜锁为旧制。");
        // 位点 99：C 有效且已观测 → A 退出（即便中间 B 已失效）
        st.view()->recall(kPersona, in_room, "铜锁", 99, 10, hits);
        REQUIRE(hits.empty());
    }

    // ── ⑤ 环防御：互相取代不得挂死，且结果确定 ──
    {
        memory::Store st;
        auto a = fact("铜锁为旧制。", 1, 0.5);
        auto b = fact("铁锁为新制。", 20, 0.5);
        a.supersedes = id_of(b);   // 人为构造 A←B←A
        b.supersedes = id_of(a);
        const std::vector<memory::LongTermEntry> batch{a, b};
        REQUIRE(st.submit_candidates(batch) == 2);
        st.publish();
        std::vector<memory::Recalled> hits;
        // 直接后继有效即判"已被取代" → 两条互指都退出（不依赖遍历顺序）
        st.view()->recall(kPersona, in_room, "铜锁 铁锁", 99, 10, hits);
        REQUIRE(hits.empty());
        std::vector<memory::Recalled> again;
        st.view()->recall(kPersona, in_room, "铜锁 铁锁", 99, 10, again);
        REQUIRE(again.size() == hits.size());
    }
}

TEST_CASE("P06 定点融合：投递顺序打乱后 TopK 逐条不变", "[unit][memory][p06]") {
    const PrincipalId in_room[] = {kOwner};
    auto mk = [](const std::string& content, const double imp, const double conf,
                 const uint64_t obs, const uint64_t seq0) {
        auto e = fact(content, seq0, imp);
        e.confidence = conf;
        e.observed_seq = obs;
        return e;
    };
    const std::vector<memory::LongTermEntry> entries{
        mk("锚点与古井的旧约。", 0.50, 0.60, 1, 1),
        mk("锚点旁的石阶已生苔。", 0.20, 0.90, 40, 40),
        mk("锚点之下埋着一枚铜铃。", 0.80, 1.00, 80, 80),
        mk("锚点之外别无他物。", 0.30, 0.50, 100, 100),
        mk("锚点与月影相伴。", 0.60, 0.95, 200, 200),
        mk("锚点之约不可忘。", 0.70, 0.40, 300, 300),
    };

    const auto top3 = [&](const std::vector<std::size_t>& order) {
        memory::Store st;
        std::vector<memory::LongTermEntry> batch;
        batch.reserve(order.size());
        for (const auto i : order) batch.push_back(entries[i]);
        REQUIRE(st.submit_candidates(batch) == entries.size());
        st.publish();
        std::vector<memory::Recalled> hits;
        st.view()->recall(kPersona, in_room, "锚点", 300, 3, hits);
        REQUIRE(hits.size() == 3);
        std::vector<MemoryId> ids;
        ids.reserve(hits.size());
        for (const auto& h : hits) ids.push_back(h.id);
        return ids;
    };

    const auto base = top3({0, 1, 2, 3, 4, 5});
    REQUIRE(top3({5, 4, 3, 2, 1, 0}) == base);   // 逆序投递
    REQUIRE(top3({2, 5, 0, 3, 1, 4}) == base);   // 乱序投递
    REQUIRE(top3({0, 1, 2, 3, 4, 5}) == base);   // 同输入重复：定点打分无累加序依赖
}

TEST_CASE("N4 作用域硬过滤先于融合：不在座主体的记忆零泄露", "[unit][memory][n4]") {
    const PrincipalId in_room[] = {kOwner};
    memory::Store st;
    auto secret = fact("铜锁的钥匙埋在丙的花圃。", 1, 1.0);   // 满分重要度
    secret.owner = kStranger;
    secret.confidence = 1.0;
    const std::vector<memory::LongTermEntry> batch{secret};
    REQUIRE(st.submit_candidates(batch) == 1);
    // 即便钉定（唯一强制浮现通道），作用域仍是硬过滤：不在座即出册
    {
        memory::Review r;
        r.op = memory::ReviewOp::PinImportance;
        r.by = kStranger;
        r.importance = 1.0;
        REQUIRE(st.review(memory::fingerprint(secret), r).has_value());
    }
    st.publish();

    std::vector<memory::Recalled> hits;
    st.view()->recall(kPersona, in_room, "铜锁 钥匙", 99, 10, hits);
    REQUIRE(hits.empty());   // 丙不在座 → 零召回（权重再高也不进入融合）
    const PrincipalId with_stranger[] = {kOwner, kStranger};
    st.view()->recall(kPersona, with_stranger, "铜锁 钥匙", 99, 10, hits);
    REQUIRE(hits.size() == 1);   // 在座才出册
    REQUIRE(hits[0].owner == kStranger);
}
