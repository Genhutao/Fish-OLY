// 单元：长期记忆册（02 §5 / 03 §6）——候选幂等写入、审阅覆盖、召回规则
// （scope 隐私 / 删除不召回 / 时效 / 打分排序）、重建协议（人工劳动永不丢失）。
#include <oly/core/id.hpp>
#include <oly/memory/memory.hpp>
#include <oly/memory/summarizer.hpp>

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

memory::LongTermEntry cand(const std::string& content, const uint64_t seq0,
                           const double importance) {
    memory::LongTermEntry e;
    e.owner = kOwner;
    e.persona = kPersona;
    e.session = kSession;
    e.kind = memory::EntryKind::Summary;
    e.content = content;
    e.importance = importance;
    e.source_seqs = {seq0, seq0 + 1, seq0 + 2};
    e.valid = memory::TimeRange{seq0, ~0ull};
    return e;
}

// 逐位比较召回投影（含 explain/衰减字段）——用于证明缓存复用没改任何读面值。
bool same_recalled(const std::vector<memory::Recalled>& a,
                   const std::vector<memory::Recalled>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!(a[i].id == b[i].id) || !(a[i].owner == b[i].owner) ||
            !(a[i].persona == b[i].persona) || !(a[i].session == b[i].session) ||
            a[i].source_seqs != b[i].source_seqs || a[i].card_version != b[i].card_version ||
            a[i].kind != b[i].kind || a[i].content != b[i].content ||
            a[i].importance != b[i].importance || a[i].reviewed != b[i].reviewed ||
            a[i].generation != b[i].generation || a[i].confidence != b[i].confidence ||
            a[i].observed_seq != b[i].observed_seq ||
            !(a[i].superseded_by == b[i].superseded_by) ||
            a[i].effective_importance != b[i].effective_importance ||
            a[i].last_seq != b[i].last_seq) {
            return false;
        }
    }
    return true;
}

}   // namespace

TEST_CASE("记忆册：候选幂等 / 覆盖 / 重建", "[unit][memory]") {
    memory::Store st;

    // ── 候选写入 + 幂等（同指纹去重）────────────────────────────
    const auto a = cand("月下初见，谈及锚点。", 1, 0.5);
    const auto b = cand("桂影下共饮，约定再会。", 5, 0.3);
    const std::vector<memory::LongTermEntry> batch{a, b};
    REQUIRE(st.submit_candidates(batch) == 2);
    REQUIRE(st.submit_candidates(batch) == 0);          // 重投递 = 零新增
    REQUIRE(st.candidate_count() == 2);
    st.publish();

    const auto fa = memory::fingerprint(a);
    REQUIRE(fa != memory::fingerprint(b));

    // ── 审阅覆盖：归属校验 / edit / delete ─────────────────────
    {
        memory::Review r;
        r.op = memory::ReviewOp::Edit;
        r.by = kStranger;                               // 非归属主体 → 拒绝（A5）
        r.content = "篡改";
        REQUIRE_FALSE(st.review(fa, r).has_value());
    }
    {
        memory::Review r;
        r.op = memory::ReviewOp::Edit;
        r.by = a.owner;
        r.content = "月下初见，锚点之约。（修订）";
        REQUIRE(st.review(fa, r).has_value());
        r.op = memory::ReviewOp::Delete;
        REQUIRE(st.review(memory::fingerprint(b), r).has_value());
    }
    st.publish();

    // ── 召回：在座 / 删除不召回 / 覆盖生效 ─────────────────────
    const PrincipalId in_room[] = {kOwner};
    {
        const auto view = st.view();
        REQUIRE(view != nullptr);
        std::vector<memory::Recalled> hits;
        view->recall(kPersona, in_room, "锚点 初见", 99, 10, hits);
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].content == "月下初见，锚点之约。（修订）");   // edit 覆盖生效
        REQUIRE(hits[0].reviewed);
        view->recall(kPersona, in_room, "桂影 共饮 再会", 99, 10, hits);   // 已删：即便高匹配
        REQUIRE(hits.empty());
    }

    // ── 隐私 scope：不在座主体分册不可召回（02 §5.3）────────────
    {
        auto priv = cand("私密：与丙的耳语。", 20, 0.5);
        priv.owner = kStranger;
        const std::vector<memory::LongTermEntry> pb{priv};
        REQUIRE(st.submit_candidates(pb) == 1);
        st.publish();
        std::vector<memory::Recalled> hits;
        st.view()->recall(kPersona, in_room, "耳语 私密", 99, 10, hits);   // 丙不在座
        REQUIRE(hits.empty());
        const PrincipalId with_stranger[] = {kOwner, kStranger};
        st.view()->recall(kPersona, with_stranger, "耳语 私密", 99, 10, hits);
        REQUIRE(hits.size() == 1);
    }

    // ── 位域叠加：pin 只改重要度，不隐式复活（复活是显式 Restore）──────
    // 旧实现是"整条替换"：任何新 op 都会把 delete 冲掉，于是 pin 意外复活条目。
    // R21 起每 op 只写自己的位——pin 与 delete 正交，叠加而非覆盖。
    {
        memory::Review r;
        r.op = memory::ReviewOp::PinImportance;
        r.by = b.owner;
        r.importance = 0.9;
        REQUIRE(st.review(memory::fingerprint(b), r).has_value());
    }
    st.publish();
    {
        std::vector<memory::Recalled> hits;
        st.view()->recall(kPersona, in_room, "月下 桂影", 99, 10, hits);
        REQUIRE(hits.size() == 1);   // b 仍被删除：pin 不复活
        REQUIRE(hits[0].content == "月下初见，锚点之约。（修订）");
    }
    // 显式 Restore → 复活；pin 的重要度原样保留（两种人工劳动可叠加）
    {
        memory::Review r;
        r.op = memory::ReviewOp::Restore;
        r.by = b.owner;
        REQUIRE(st.review(memory::fingerprint(b), r).has_value());
    }
    st.publish();
    {
        std::vector<memory::Recalled> hits;
        st.view()->recall(kPersona, in_room, "月下 桂影", 99, 10, hits);
        REQUIRE(hits.size() == 2);
        REQUIRE(hits[0].content == "桂影下共饮，约定再会。");   // pin 0.9 → b 反超居首
        REQUIRE(hits[0].importance == 0.9);                    // 复活后 pin 仍在
        REQUIRE(hits[1].content == "月下初见，锚点之约。（修订）");
    }

    // ── 重建协议：同候选 + 覆盖 → 生效视图一致；人工劳动永不丢失 ──
    {
        const std::vector<std::pair<ContentId, memory::Review>> overlays{
            {fa, {memory::ReviewOp::Edit, a.owner, "月下初见，锚点之约。（修订）", {}, 0.0}},
            {memory::fingerprint(b), {memory::ReviewOp::PinImportance, b.owner, "", {}, 0.9}}};
        const auto reb = memory::Store::rebuild(batch, overlays);
        REQUIRE(reb->candidate_count() == 2);
        REQUIRE(reb->overlay_count() == 2);
        std::vector<memory::Recalled> hits;
        reb->view()->recall(kPersona, in_room, "月下 桂影", 99, 10, hits);
        REQUIRE(hits.size() == 2);
        REQUIRE(hits[0].content == "桂影下共饮，约定再会。");   // pin 0.9 → 居首
        REQUIRE(hits[1].content == "月下初见，锚点之约。（修订）");

        // 待挂覆盖：目标未归纳出也保留；候选恢复后自动复效
        const auto c = cand("尾声：夜阑人静。", 30, 0.4);
        const std::vector<std::pair<ContentId, memory::Review>> pending{
            {memory::fingerprint(c), {memory::ReviewOp::Delete, c.owner}}};
        const auto half = memory::Store::rebuild(batch, pending);
        REQUIRE(half->overlay_count() == 1);            // 覆盖保留（待挂）
        const std::vector<memory::LongTermEntry> cb{c};
        REQUIRE(half->submit_candidates(cb) == 1);      // 候选恢复
        half->publish();
        std::vector<memory::Recalled> hits2;
        half->view()->recall(kPersona, in_room, "夜阑 人静", 99, 10, hits2);
        REQUIRE(hits2.empty());                         // 待挂覆盖自动复效 → 不召回
    }

    // ── 时效：valid 不覆盖查询位点不召回（pin 条目不受相关性闸限制）──
    {
        auto closed = cand("旧事：已了结。", 1, 0.5);
        closed.valid = memory::TimeRange{1, 3};   // 仅 [1,3] 有效
        const std::vector<memory::LongTermEntry> xb{closed};
        REQUIRE(st.submit_candidates(xb) == 1);
        st.publish();
        std::vector<memory::Recalled> hits;
        // 位点 99：closed 失效不召回；仅 pin 的 b 强制浮现
        st.view()->recall(kPersona, in_room, "旧事 了结", 99, 10, hits);
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].content == "桂影下共饮，约定再会。");   // pin 强制浮现
        // 位点 2：closed 有效入册；b 尚未生效（valid 起点 5 > 2）——pin 只豁免
        // 相关性闸，不豁免时效（两轴正交）
        st.view()->recall(kPersona, in_room, "旧事 了结", 2, 10, hits);
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].content == "旧事：已了结。");
    }
}

TEST_CASE("归纳器：确定性折叠 / 追加不改早前窗口", "[unit][memory]") {
    memory::SummarizerConfig cfg;
    cfg.window = 3;
    cfg.max_content = 30;   // 字节上限（多字节字内不劈）

    // 文本驻留（FoldedMessage 持 string_view，不悬垂）
    std::vector<std::string> storage;
    std::vector<memory::FoldedMessage> msgs;
    for (int i = 0; i < 7; ++i) {
        storage.push_back("夜话第" + std::to_string(i + 1) + "回合，桂影摇曳。");
        msgs.push_back({static_cast<uint64_t>(i + 1), kOwner, storage.back()});
    }

    const auto c1 = memory::fold_messages(kSession, kOwner, kPersona, 1, 0, cfg, msgs);
    const auto c2 = memory::fold_messages(kSession, kOwner, kPersona, 1, 0, cfg, msgs);
    REQUIRE(c1.size() == 2);              // 7 条 → 2 完整窗；尾段 1 条不产册
    REQUIRE(c2.size() == c1.size());
    for (std::size_t i = 0; i < c1.size(); ++i) {
        REQUIRE(memory::fingerprint(c1[i]) == memory::fingerprint(c2[i]));   // 逐字节同候选
        REQUIRE(c1[i].content.size() <= 30);
    }
    // 溯源窗口正确：册 1 = seq 1..3，册 2 = seq 4..6
    REQUIRE(c1[0].source_seqs == std::vector<uint64_t>{1, 2, 3});
    REQUIRE(c1[1].source_seqs == std::vector<uint64_t>{4, 5, 6});

    // 追加新消息不改早前候选（追加式流：窗口永不重排 → 覆盖重建可挂）
    storage.push_back("追加一条。");
    msgs.push_back({8, kOwner, storage.back()});
    const auto c3 = memory::fold_messages(kSession, kOwner, kPersona, 1, 0, cfg, msgs);
    REQUIRE(c3.size() == 2);              // 8 条仍只 2 完整窗
    REQUIRE(memory::fingerprint(c3[0]) == memory::fingerprint(c1[0]));

    // 码点边界：中文 3 字节/字——截点必落在字符边界（3 的倍数或短于上限）
    REQUIRE((c1[0].content.size() % 3 == 0 || c1[0].content.size() < 30));
}

TEST_CASE("记忆覆盖：Edit→Delete→Restore 保修订（字段级叠加）", "[unit][memory][review]") {
    // D1 的直接证明：旧实现"整条替换"，Delete 会冲掉 Edit 的修订，Restore 只能退回原文。
    // 字段级折叠后，Delete 只置 deleted 位、不动 content，Restore 只清位——
    // 三种人工劳动可叠加，恢复后内容仍是修订版。
    memory::Store st;
    const auto a = cand("月下初见，谈及锚点。", 1, 0.5);
    REQUIRE(st.submit_candidates(std::vector<memory::LongTermEntry>{a}) == 1);
    st.publish();
    const auto fa = memory::fingerprint(a);
    const PrincipalId in_room[] = {kOwner};

    memory::Review e;
    e.op = memory::ReviewOp::Edit;
    e.by = a.owner;
    e.content = "修订版：月下初见。";
    REQUIRE(st.review(fa, e).has_value());
    memory::Review d;
    d.op = memory::ReviewOp::Delete;
    d.by = a.owner;
    REQUIRE(st.review(fa, d).has_value());
    st.publish();
    {
        std::vector<memory::Recalled> hits;
        st.view()->recall(kPersona, in_room, "月下 初见", 99, 10, hits);
        REQUIRE(hits.empty());                                   // 删除不召回
        REQUIRE(st.view()->state_at(0) == memory::OverlayState::Deleted);
    }

    memory::Review r;
    r.op = memory::ReviewOp::Restore;
    r.by = a.owner;
    REQUIRE(st.review(fa, r).has_value());
    st.publish();
    {
        std::vector<memory::Recalled> hits;
        st.view()->recall(kPersona, in_room, "月下 初见", 99, 10, hits);
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].content == "修订版：月下初见。");          // 修订未丢（D1 修正）
        REQUIRE(hits[0].reviewed);
        REQUIRE(st.view()->state_at(0) == memory::OverlayState::Active);
    }
}

TEST_CASE("记忆覆盖：Edit 与 Pin 正交叠加 / Merge 对端三态", "[unit][memory][review]") {
    memory::Store st;
    const auto a = cand("桂影下共饮。", 1, 0.3);
    const auto b = cand("再会之约，记下。", 5, 0.3);
    const std::vector<memory::LongTermEntry> batch{a, b};
    REQUIRE(st.submit_candidates(batch) == 2);
    st.publish();
    const auto fa = memory::fingerprint(a);
    const auto fb = memory::fingerprint(b);
    const PrincipalId in_room[] = {kOwner};

    // Edit 改文本 + Pin 钉重要度：两种正交劳动同时生效（旧实现会互相清空）
    memory::Review e;
    e.op = memory::ReviewOp::Edit;
    e.by = a.owner;
    e.content = "桂影下共饮，约定再会。（修订）";
    REQUIRE(st.review(fa, e).has_value());
    memory::Review p;
    p.op = memory::ReviewOp::PinImportance;
    p.by = a.owner;
    p.importance = 0.9;
    REQUIRE(st.review(fa, p).has_value());
    // 定位册目：submit 时按内容寻址赋 id，外部 b.id 仍是 nil，须从视图取
    std::size_t ia = 0, ib = 0;
    for (std::size_t i = 0; i < st.view()->entry_count(); ++i) {
        if (st.view()->fingerprint_at(i) == fa) ia = i;
        if (st.view()->fingerprint_at(i) == fb) ib = i;
    }
    // Merge b → a：b 为对端，应隐藏且读面 state=merged
    memory::Review m;
    m.op = memory::ReviewOp::Merge;
    m.by = a.owner;
    m.content = "桂影下共饮，约定再会。（合并）";
    m.merge_with = st.view()->entry_at(ib).id;
    REQUIRE(st.review(fa, m).has_value());
    st.publish();

    std::vector<memory::Recalled> hits;
    st.view()->recall(kPersona, in_room, "桂影 共饮 再会 记下", 99, 10, hits);
    REQUIRE(hits.size() == 1);                               // b 被并入 → 不召回
    REQUIRE(hits[0].content == "桂影下共饮，约定再会。（合并）");   // merge 文本覆盖 edit
    REQUIRE(hits[0].importance == 0.9);                      // pin 未被 merge 清掉

    // 读面三态：a=active（merge 主条），b=merged（对端）
    REQUIRE(st.view()->state_at(ia) == memory::OverlayState::Active);
    REQUIRE(st.view()->state_at(ib) == memory::OverlayState::Merged);
}

TEST_CASE("发布派生缓存：追加只重算新条 / 覆盖改文只重算该条", "[unit][memory][publish]") {
    memory::Store st;
    constexpr std::size_t kN = 12;
    std::vector<memory::LongTermEntry> batch;
    batch.reserve(kN + 1);
    for (std::size_t i = 0; i < kN; ++i) {
        batch.push_back(cand("锚点记录 " + std::to_string(i) + "：月下初见。", 1,
                             0.10 + 0.01 * static_cast<double>(i)));
    }
    REQUIRE(st.submit_candidates(batch) == kN);
    st.publish();
    REQUIRE(st.derived_recomputations() == kN);       // 冷 publish：每条都算一次
    const auto v1 = st.view();
    REQUIRE(v1 != nullptr);
    REQUIRE(v1->entry_count() == kN);

    const PrincipalId in_room[] = {kOwner};
    std::vector<memory::Recalled> top1;
    v1->recall(kPersona, in_room, "锚点", 999, 5, top1);
    REQUIRE(top1.size() == 5);

    std::vector<ContentId> fps1;
    fps1.reserve(kN);
    for (std::size_t i = 0; i < kN; ++i) fps1.push_back(v1->fingerprint_at(i));

    // 追加一条不带查询词的候选：只有它触发派生，旧条目全部命中缓存
    const auto appended = cand("新增一条，夜色如水。", 1, 0.01);
    const std::vector<memory::LongTermEntry> one{appended};
    REQUIRE(st.submit_candidates(one) == 1);
    st.publish();
    REQUIRE(st.derived_recomputations() == 1);
    const auto v2 = st.view();
    REQUIRE(v2->entry_count() == kN + 1);

    // 指纹序：旧条目逐位保留，新增条只插入一处（N2 确定性）
    std::vector<ContentId> fps2;
    fps2.reserve(kN + 1);
    for (std::size_t i = 0; i < v2->entry_count(); ++i) fps2.push_back(v2->fingerprint_at(i));
    const auto fp_new = memory::fingerprint(appended);
    const auto it_new = std::find(fps2.begin(), fps2.end(), fp_new);
    REQUIRE(it_new != fps2.end());
    fps2.erase(it_new);
    REQUIRE(fps2 == fps1);

    // 索引计数：新增 Summary 不改变结构层/失效集
    REQUIRE(v2->structured_count() == v1->structured_count());
    REQUIRE(v2->entity_key_count() == v1->entity_key_count());
    REQUIRE(v2->predicate_key_count() == v1->predicate_key_count());
    REQUIRE(v2->dormant_count() == v1->dormant_count());

    // 召回 top-N 逐位一致（含打分/指纹序/explain 字段）
    std::vector<memory::Recalled> top2;
    v2->recall(kPersona, in_room, "锚点", 999, 5, top2);
    REQUIRE(same_recalled(top1, top2));

    // 删库重建：全量路径与增量缓存路径逐位一致（N2）
    std::vector<memory::LongTermEntry> all = batch;
    all.push_back(appended);
    const std::vector<std::pair<ContentId, memory::Review>> no_overlays;
    const auto rebuilt = memory::Store::rebuild(all, no_overlays);
    REQUIRE(rebuilt->view()->entry_count() == v2->entry_count());
    for (std::size_t i = 0; i < v2->entry_count(); ++i) {
        REQUIRE(rebuilt->view()->fingerprint_at(i) == v2->fingerprint_at(i));
    }
    std::vector<memory::Recalled> top_rebuilt;
    rebuilt->view()->recall(kPersona, in_room, "锚点", 999, 5, top_rebuilt);
    REQUIRE(same_recalled(top2, top_rebuilt));

    // 覆盖改文：只有目标条键变 → 只重算 1 条，且读面生效值立刻改变
    std::size_t target = 0;
    for (std::size_t i = 0; i < v2->entry_count(); ++i) {
        if (v2->fingerprint_at(i) == fps1.front()) { target = i; break; }
    }
    const std::string old_text(v2->effective_content_at(target));
    const std::string edited = "修订锚点：月下再会。";
    memory::Review r;
    r.op = memory::ReviewOp::Edit;
    r.by = kOwner;
    r.content = edited;
    REQUIRE(st.review(fps1.front(), r).has_value());
    st.publish();
    REQUIRE(st.derived_recomputations() == 1);
    const auto v3 = st.view();
    REQUIRE(v3->effective_content_at(target) == edited);
    REQUIRE(v3->effective_content_at(target) != old_text);

    std::vector<memory::Recalled> hits_new;
    v3->recall(kPersona, in_room, "再会", 999, 5, hits_new);
    REQUIRE(hits_new.size() == 1);
    REQUIRE(hits_new[0].id == v2->entry_at(target).id);
    REQUIRE(hits_new[0].content == edited);
    // 旧词不再命中该条：grams 确实随生效文本重算，不是沿用旧派生
    std::vector<memory::Recalled> hits_old;
    v3->recall(kPersona, in_room, "初见", 999, 5, hits_old);
    REQUIRE(std::none_of(hits_old.begin(), hits_old.end(), [&](const auto& h) {
        return h.id == v2->entry_at(target).id;
    }));
}
