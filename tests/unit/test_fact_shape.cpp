// 单元：结构层（B1，docs/05-memory.md）—— canonical S|P|O 解析、谓词词表、发布期派生索引、
// as_of 结构查询（与召回同源的失效链判据）、时间旅行补扫、作用域零泄露、重建确定性。
//
// 核心纪律：结构是**只读投影**。不写回条目、不进指纹、不新增事件——
// 因此每个用例都从"候选 × 覆盖"出发验证，而不是从某个结构字段出发。
#include <oly/core/id.hpp>
#include <oly/memory/fact_shape.hpp>
#include <oly/memory/memory.hpp>
#include <oly/relation/relation.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

using namespace oly;

namespace {

const auto kOwner = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
const auto kPersona = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
const auto kOther = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FCX").value();
const auto kSession = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();

memory::LongTermEntry fact(const std::string& content, const uint64_t seq,
                           const double importance = 0.4) {
    memory::LongTermEntry e;
    e.owner = kOwner;
    e.persona = kPersona;
    e.session = kSession;
    e.kind = memory::EntryKind::Fact;
    e.content = content;
    e.importance = importance;
    e.source_seqs = {seq};
    e.observed_seq = seq;
    e.valid = memory::TimeRange{seq, ~0ull};
    return e;
}

memory::LongTermEntry summary(const std::string& content, const uint64_t seq) {
    auto e = fact(content, seq, 0.3);
    e.kind = memory::EntryKind::Summary;
    return e;
}

std::size_t index_of(const memory::View& v, const std::string_view content) {
    for (std::size_t i = 0; i < v.entry_count(); ++i) {
        if (v.entry_at(i).content == content) return i;
    }
    return v.entry_count();   // 未找到哨兵
}

std::string content_at(const memory::View& v, const std::size_t i) {
    return i < v.entry_count() ? v.entry_at(i).content : std::string{"<oob>"};
}

}   // namespace

TEST_CASE("B1 解析：canonical S|P|O 边界，宁缺不猜", "[unit][memory][shape]") {
    // ── 合法三段 ──────────────────────────────────────────────
    const auto a = memory::parse_fact_shape("小明|mentions|小红");
    REQUIRE(a.parsed);
    CHECK(a.subject == "小明");
    CHECK(a.predicate == "mentions");
    CHECK(a.object == "小红");
    CHECK(a.otype == memory::ObjType::Entity);   // 词表登记为实体宾语

    const auto b = memory::parse_fact_shape("小明|prefers|喝浓茶");
    REQUIRE(b.parsed);
    CHECK(b.otype == memory::ObjType::Literal);   // 词表登记为字面量宾语

    // 未登记谓词：仍解析（语法与语义解耦），宾语类保守取 Literal
    const auto c = memory::parse_fact_shape("小明|喜欢|爬山");
    REQUIRE(c.parsed);
    CHECK(c.predicate == "喜欢");
    CHECK(c.otype == memory::ObjType::Literal);

    // ── 不合法的形态一律 parsed=false（猜错会产出"看似结构化"的假事实）──
    CHECK_FALSE(memory::parse_fact_shape("A|b|c|d").parsed);   // 四段
    CHECK_FALSE(memory::parse_fact_shape("A|b").parsed);       // 两段
    CHECK_FALSE(memory::parse_fact_shape("A").parsed);         // 无分隔
    CHECK_FALSE(memory::parse_fact_shape("|b|c").parsed);      // 空主语
    CHECK_FALSE(memory::parse_fact_shape("A||c").parsed);      // 空谓词
    CHECK_FALSE(memory::parse_fact_shape("A|b|").parsed);      // 空宾语
    CHECK_FALSE(memory::parse_fact_shape("月下庭院，石上落桂叶。").parsed);   // 散文

    // 与 relation 的成文契约互为逆运算（两份语法必须同一份实现）
    const auto text = relation::fact_text("小明", "knows", "小红");
    const auto rt = memory::parse_fact_shape(text);
    REQUIRE(rt.parsed);
    CHECK(rt.subject == "小明");
    CHECK(rt.predicate == "knows");
    CHECK(rt.object == "小红");
}

TEST_CASE("B1 词表：multi 谓词不得取代，single/未登记沿用取代", "[unit][memory][shape]") {
    // 词表职责是**显式豁免**历史型谓词，而不是重新发明默认值：
    // 未登记谓词在生产上一直按 (S,P) 取代运行，改成不取代会静默改变既有名次。
    CHECK_FALSE(memory::supersedes_by_cardinality("mentions"));   // multi：历史提及并存
    CHECK_FALSE(memory::supersedes_by_cardinality("knows"));
    CHECK_FALSE(memory::supersedes_by_cardinality("met"));
    CHECK(memory::supersedes_by_cardinality("located_at"));        // single：状态单值
    CHECK(memory::supersedes_by_cardinality("prefers"));
    CHECK(memory::supersedes_by_cardinality("喜欢"));              // 未登记 = 沿用旧语义

    REQUIRE(memory::predicate_spec("located_at") != nullptr);
    CHECK(memory::predicate_spec("located_at")->temporal == memory::Temporality::State);
    CHECK(memory::predicate_spec("mentions")->temporal == memory::Temporality::Instant);
}

TEST_CASE("U4 词表不可被 canon 改写：叙事文本永不成为谓词表键", "[unit][memory][shape][u4]") {
    // 裁决（docs/03-decisions.md）：谓词表是代码常量，canon 只能引用既有谓词。
    // 若将来有人把 canon 里的自然语言谓词注册进表，下面的断言会立刻红。
    CHECK(memory::predicate_spec("喜欢") == nullptr);
    CHECK(memory::predicate_spec("月下庭院，石上落桂叶。") == nullptr);
    // 解析未登记谓词只产出只读投影，不向词表写入任何条目。
    const auto canon_fact = memory::parse_fact_shape("小明|喜欢|爬山");
    REQUIRE(canon_fact.parsed);
    CHECK(memory::predicate_spec(canon_fact.predicate) == nullptr);
    // 已知常量名仍可解析：防"为了拦 canon 把整张表清空"这种假通过。
    CHECK(memory::predicate_spec("mentions") != nullptr);
}

TEST_CASE("B1 索引：只为 alive 建，as_of 与召回同源（V2/V5）", "[unit][memory][shape]") {
    memory::Store st;
    auto old_fact = fact("千鹤|located_at|东厢", 1);
    REQUIRE(st.submit_candidates(std::span{&old_fact, 1}) == 1);
    st.publish();
    const auto old_id = st.view()->entry_at(index_of(*st.view(), "千鹤|located_at|东厢")).id;
    REQUIRE_FALSE(old_id.is_nil());

    auto new_fact = fact("千鹤|located_at|西厢", 2);
    new_fact.supersedes = old_id;   // 状态单值：新位置取代旧位置
    REQUIRE(st.submit_candidates(std::span{&new_fact, 1}) == 1);
    st.publish();

    const auto v = st.view();
    REQUIRE(v->entry_count() == 2);
    CHECK(v->dormant_count() == 1);          // 旧条已被有效后继取代
    CHECK(v->structured_count() == 1);       // 结构索引只为 alive 条付成本

    const PrincipalId room[] = {kOwner};
    // 当前位点：只剩新值（若索引把失效条也收进来，这里会是 2）
    const auto now = v->as_of("千鹤", "located_at", kPersona, room, 2);
    REQUIRE(now.size() == 1);
    CHECK(content_at(*v, now[0]) == "千鹤|located_at|西厢");

    // V6 时间旅行：取 sed 位点 1 —— 失效条当时仍权威，必须补扫 dormant 才拿得到
    const auto past = v->as_of("千鹤", "located_at", kPersona, room, 1);
    REQUIRE(past.size() == 1);
    CHECK(content_at(*v, past[0]) == "千鹤|located_at|东厢");
}

TEST_CASE("B1 词表生效：multi 谓词三条历史提及并存（V11）", "[unit][memory][shape]") {
    memory::Store st;
    std::vector<memory::LongTermEntry> batch{
        fact("千鹤|mentions|桂树", 1),
        fact("千鹤|mentions|石灯", 2),
        fact("千鹤|mentions|长廊", 3),
    };
    REQUIRE(st.submit_candidates(batch) == 3);
    st.publish();

    const auto v = st.view();
    CHECK(v->dormant_count() == 0);       // mentions 是 multi，一条都不该被取代
    const PrincipalId room[] = {kOwner};
    const auto hits = v->as_of("千鹤", "mentions", kPersona, room, 3);
    CHECK(hits.size() == 3);
    CHECK(v->predicate_key_count() == 1);
    CHECK(v->entity_key_count() == 4);    // 千鹤 / 桂树 / 石灯 / 长廊
}

TEST_CASE("B1 结构从生效文本派生：Edit 改写后旧三元组失效（V4/V10）", "[unit][memory][shape]") {
    memory::Store st;
    auto a = fact("小明|mentions|小红", 1);
    REQUIRE(st.submit_candidates(std::span{&a, 1}) == 1);
    st.publish();

    const auto v1 = st.view();
    const auto fp = v1->fingerprint_at(index_of(*v1, "小明|mentions|小红"));
    REQUIRE_FALSE(fp.is_nil());

    // 人工修订把宾语换成"阿青"
    memory::Review r;
    r.op = memory::ReviewOp::Edit;
    r.by = kOwner;
    r.content = "小明|mentions|阿青";
    REQUIRE(st.review(fp, r).has_value());
    st.publish();

    const auto v = st.view();
    const PrincipalId room[] = {kOwner};
    // 结构描述"改写后的事实"：新实体命中、旧实体失效（否则结构在描述已被改掉的旧事实）
    CHECK(v->entries_with_entity("阿青", kPersona, room, 1).size() == 1);
    CHECK(v->entries_with_entity("小红", kPersona, room, 1).empty());
    const auto hits = v->as_of("小明", "mentions", kPersona, room, 1);
    REQUIRE(hits.size() == 1);
    CHECK(v->shape_at(hits[0]).object == "阿青");
    CHECK(v->effective_content_at(hits[0]) == "小明|mentions|阿青");

    // 改成散文 → 结构降级（parsed=false），但不报错、不影响候选存在（V10）
    memory::Review r2;
    r2.op = memory::ReviewOp::Edit;
    r2.by = kOwner;
    r2.content = "小明提起过阿青，语气很轻。";
    REQUIRE(st.review(fp, r2).has_value());
    st.publish();
    const auto v2 = st.view();
    CHECK(v2->structured_count() == 0);
    CHECK(v2->as_of("小明", "mentions", kPersona, room, 1).empty());
}

TEST_CASE("B1 作用域是硬过滤：结构读面不得绕过 N4", "[unit][memory][shape]") {
    memory::Store st;
    auto a = fact("千鹤|owns|旧钥匙", 1);
    REQUIRE(st.submit_candidates(std::span{&a, 1}) == 1);
    st.publish();

    const auto v = st.view();
    const PrincipalId room[] = {kOwner};
    const PrincipalId outsider[] = {kOther};
    CHECK(v->as_of("千鹤", "owns", kPersona, room, 1).size() == 1);
    CHECK(v->as_of("千鹤", "owns", kPersona, outsider, 1).empty());   // 归属主体不在座
    CHECK(v->as_of("千鹤", "owns", kOther, room, 1).empty());         // 不是本 persona 分册
}

TEST_CASE("B1 非 Fact 条目不进结构索引（Summary 常态）", "[unit][memory][shape]") {
    memory::Store st;
    auto s = summary("月下庭院，石上落了一片桂叶。", 1);
    REQUIRE(st.submit_candidates(std::span{&s, 1}) == 1);
    st.publish();

    const auto v = st.view();
    CHECK(v->structured_count() == 0);
    CHECK(v->shape_at(0).parsed == false);
    const PrincipalId room[] = {kOwner};
    CHECK(v->as_of("月下庭院", "x", kPersona, room, 1).empty());
}

TEST_CASE("B1 确定性：同册重建索引逐位一致（V12）", "[unit][memory][shape]") {
    std::vector<memory::LongTermEntry> batch{
        fact("千鹤|located_at|西厢", 1),
        fact("千鹤|mentions|桂树", 2),
        fact("小明|knows|千鹤", 3),
    };

    const auto snapshot = [&](memory::Store& st) {
        st.publish();
        const auto v = st.view();
        const PrincipalId room[] = {kOwner};
        std::vector<std::size_t> a = v->as_of("千鹤", "located_at", kPersona, room, 3);
        std::vector<std::size_t> b = v->as_of("千鹤", "mentions", kPersona, room, 3);
        std::vector<std::size_t> c = v->entries_with_entity("千鹤", kPersona, room, 3);
        std::vector<std::string> out;
        out.push_back(std::to_string(v->structured_count()) + "/" +
                      std::to_string(v->entity_key_count()) + "/" +
                      std::to_string(v->predicate_key_count()));
        for (const auto i : a) out.push_back(content_at(*v, i));
        for (const auto i : b) out.push_back(content_at(*v, i));
        for (const auto i : c) out.push_back(content_at(*v, i));
        return out;
    };

    memory::Store s1;
    REQUIRE(s1.submit_candidates(batch) == 3);
    const auto snap1 = snapshot(s1);
    const auto snap2 = snapshot(s1);   // 同一册重复发布

    memory::Store s2;
    REQUIRE(s2.submit_candidates(batch) == 3);   // 换一个 Store（= 删库重建）
    const auto snap3 = snapshot(s2);

    CHECK(snap1 == snap2);
    CHECK(snap1 == snap3);
    CHECK(snap1.size() > 1);
}
