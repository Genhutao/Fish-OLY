// P35 关系路派生索引（M2 可选召回通道）单测。
// 验收：实体命中零关键词重合的事实（保底入册）；作用域硬过滤仍零泄露；
//   N2 删库重建逐位一致；关闭路径逐字节不变。
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include "oly/core/id.hpp"
#include "oly/memory/memory.hpp"
#include "oly/relation/relation.hpp"

#include <string>
#include <vector>

using namespace oly;
using namespace oly::memory;
using namespace oly::relation;

namespace {

// 命名空间级常量在静态初始化期构造——此处不得触碰 Catch2 断言（REQUIRE
// 只在测试体内合法，体外触发即 abort）；字符串合法性与 presence 黄金同源。
PrincipalId make_pid(std::string_view s) {
    return PrincipalId::from_string(s).value();
}
SessionId make_sid(std::string_view s) {
    return SessionId::from_string(s).value();
}

// 合法 Crockford base32 id（同 test_presence 用法）
const PrincipalId kOwner = make_pid("01ARZ3NDEKTSV4RRFFQ69G5FAV");
const PrincipalId kPersona = make_pid("01ARZ3NDEKTSV4RRFFQ69G5FBW");
const PrincipalId kStranger = make_pid("01ARZ3NDEKTSV4RRFFQ69G5FCX");
const SessionId kSession = make_sid("01ARZ3NDEKTSV4RRFFQ69G5FDY");

LongTermEntry fact(const std::string& content, double importance = 0.5,
                   const PrincipalId owner = kOwner) {
    LongTermEntry e;
    e.session = kSession;
    e.owner = owner;
    e.persona = kPersona;
    e.kind = EntryKind::Fact;
    e.content = content;
    e.importance = importance;
    e.observed_seq = 10;
    e.valid = TimeRange{1, ~0ull};
    e.source_seqs = {5, 6, 7, 8};
    return e;
}

LongTermEntry note(const std::string& content) {
    LongTermEntry e;
    e.session = kSession;
    e.owner = kOwner;
    e.persona = kPersona;
    e.kind = EntryKind::Summary;
    e.content = content;
    e.importance = 0.5;
    e.observed_seq = 10;
    e.valid = TimeRange{1, ~0ull};
    e.source_seqs = {1, 2, 3, 4};
    return e;
}

}   // namespace

TEST_CASE("P35 关系路：fact_text 契约与索引重建（N2 逐位一致）", "[p35rel]") {
    CHECK(fact_text("小明", "喜欢", "爬山") == "小明|喜欢|爬山");
    CHECK(fact_text("", "喜欢", "爬山").empty());          // 空段拒绝
    CHECK(fact_text("小|明", "喜欢", "爬山").empty());     // 分隔符冲突拒绝

    Store store;
    const auto f0 = fact("小明|喜欢|爬山");
    const auto n0 = note("（普通摘要）今天的天气很好");
    (void)store.submit_candidates(std::span{&f0, 1});
    (void)store.submit_candidates(std::span{&n0, 1});
    store.publish();
    auto view = store.view();
    REQUIRE(view->entry_count() == 2);

    RelationIndex idx;
    idx.rebuild(*view);
    CHECK(idx.entity_count() == 2);    // 小明 / 爬山（谓词不入字典）
    CHECK(idx.total_postings() == 2);   // 小明×1（主）+ 爬山×1（宾）

    // N2：对同一 View 重建逐位一致
    RelationIndex again;
    again.rebuild(*view);
    CHECK(again.entity_count() == idx.entity_count());
    CHECK(again.total_postings() == idx.total_postings());
    CHECK(again.propose("爬山") == idx.propose("爬山"));
}

TEST_CASE("P35 关系路：改写后内容凭实体保底入册（真实价值场景）", "[p35rel]") {
    // 实体来自候选册原始内容（relation 索引源）——人工 Edit 改写正文后，
    // 查询词与改写文本零二元组重合，但实体仍在字典里：关系路是改写不丢
    // 可发现性的保底通道（正文零重合 → 无提案则零命中）。
    Store store;
    auto f1 = fact("小明|喜欢|爬山");
    (void)store.submit_candidates(std::span{&f1, 1});
    store.publish();
    ContentId target = fingerprint(store.view()->entry_at(0));
    Review edit;
    edit.op = ReviewOp::Edit;
    edit.by = kOwner;
    edit.content = "他从小热爱户外活动";
    REQUIRE(store.review(target, edit).has_value());
    store.publish();
    auto view = store.view();

    // 关闭路径：改写文本与查询零重合 → 零命中（既有行为不变）
    std::vector<Recalled> out;
    view->recall(kPersona, std::span{&kOwner, 1}, "小明最近怎么样", 100, 10, out);
    CHECK(out.empty());

    // 开启路径：实体 小明 命中（来自原始事实）→ 改写后条目浮出
    RelationIndex idx;
    idx.rebuild(*view);
    auto proposer = idx.proposer();
    view->recall(kPersona, std::span{&kOwner, 1}, "小明最近怎么样", 100, 10, out, &proposer);
    REQUIRE(out.size() == 1);
    CHECK(out[0].content == "他从小热爱户外活动");
    CHECK(out[0].kind == EntryKind::Fact);
}

TEST_CASE("P35 关系路：作用域硬过滤不受提案影响（零泄露）", "[p35rel]") {
    Store store;
    auto stranger_fact = fact("小明|喜欢|爬山", 0.9, kStranger);   // 不在座主体的事实
    auto owner_fact = fact("小明|讨厌|加班", 0.3, kOwner);
    (void)store.submit_candidates(std::span{&stranger_fact, 1});
    (void)store.submit_candidates(std::span{&owner_fact, 1});
    store.publish();
    auto view = store.view();

    RelationIndex idx;
    idx.rebuild(*view);
    auto proposer = idx.proposer();
    std::vector<Recalled> out;
    view->recall(kPersona, std::span{&kOwner, 1}, "小明", 100, 10, out, &proposer);
    // N4：不在座主体的记忆不可被引用——提案也不能让它浮现
    REQUIRE(out.size() == 1);
    CHECK(out[0].owner == kOwner);
    CHECK(out[0].content == "小明|讨厌|加班");
}

TEST_CASE("P35 关系路：失效链与时效在关系路同样生效", "[p35rel]") {
    Store store;
    auto old_fact = fact("小明|住在|北京", 0.5);
    old_fact.valid = TimeRange{1, 50};   // 已失效（封闭右端）
    auto new_fact = fact("小明|住在|上海", 0.5);
    new_fact.supersedes = old_fact.id;   // id 由 Store 内容寻址——先提交旧条取 id
    (void)store.submit_candidates(std::span{&old_fact, 1});
    store.publish();
    new_fact.supersedes = store.view()->entry_at(0).id;
    (void)store.submit_candidates(std::span{&new_fact, 1});
    store.publish();
    auto view = store.view();

    RelationIndex idx;
    idx.rebuild(*view);
    auto proposer = idx.proposer();
    std::vector<Recalled> out;
    // at_seq=100：旧条 valid 不覆盖（时效拒绝）；新条经取代链有效 → 召回上海
    view->recall(kPersona, std::span{&kOwner, 1}, "小明住在哪", 100, 10, out, &proposer);
    REQUIRE(out.size() == 1);
    CHECK(out[0].content == "小明|住在|上海");
    // 上海条是链尾后继（无后继）；北京条被有效后继取代不召回
    CHECK(out[0].superseded_by.is_nil());
}

TEST_CASE("P35 关系路：字典最长匹配与多实体并集提案", "[p35rel]") {
    Store store;
    auto f1 = fact("小明|喜欢|爬山");
    auto f2 = fact("爬山俱乐部|聚在|香山");
    (void)store.submit_candidates(std::span{&f1, 1});
    (void)store.submit_candidates(std::span{&f2, 1});
    store.publish();
    auto view = store.view();

    RelationIndex idx;
    idx.rebuild(*view);
    CHECK(idx.entities_in("小明去了爬山俱乐部").size() == 2);   // 小明 + 爬山俱乐部
    const auto ids = idx.propose("小明在香山附近想起来爬山俱乐部的事");
    // 命中实体：爬山俱乐部（最长匹配优先于"爬山"）
    CHECK(idx.entities_in("爬山俱乐部").size() == 1);
    CHECK_FALSE(ids.empty());
}
