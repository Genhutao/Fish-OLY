// 记忆册容量治理（docs/04-engineering.md 边界③）：残窗每消息入册一条新指纹，册随消息线性
// 增长。GC 只丢**失效条**（时间旅行的考古层），活跃条一条不丢，且必须沿失效链
// 从最旧端成段丢弃——否则被丢掉的"取代者"会让旧条失去取代者而**复活**成当前记忆。
// 这条用例盯的就是这个复活陷阱：断言"GC 之后绝不出现旧内容"。
#include <oly/memory/memory.hpp>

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

memory::LongTermEntry fact(const std::string& content, const uint64_t seq) {
    memory::LongTermEntry e;
    e.owner = kOwner;
    e.persona = kPersona;
    e.session = kSession;
    e.kind = memory::EntryKind::Fact;
    e.content = content;
    e.importance = 0.5;
    e.source_seqs = {seq};
    e.observed_seq = seq;
    e.valid = memory::TimeRange{seq, ~0ull};
    e.id = id_of(e);
    return e;
}

// 三段失效链：a ← b ← c（c 为当前有效条，a/b 为失效条）
std::vector<memory::LongTermEntry> chain() {
    auto a = fact("古井边有一片苔痕", 1);
    auto b = fact("古井边有一片苔痕更深了", 5);
    b.supersedes = a.id;
    b.id = id_of(b);
    auto c = fact("古井边苔痕已漫过石阶", 9);
    c.supersedes = b.id;
    c.id = id_of(c);
    return {a, b, c};
}

}   // namespace

TEST_CASE("容量治理：只丢最旧的失效条，活跃条不动", "[memory][gc]") {
    memory::Store st;
    const auto batch = chain();
    REQUIRE(st.submit_candidates(batch) == 3);
    st.publish();

    // 3 条 → 上界 2：只能丢 1 条，且必须是链最旧的 a（b 的取代者）
    REQUIRE(st.collect(2) == 1);
    REQUIRE(st.candidate_count() == 2);
    st.publish();

    const auto view = st.view();
    REQUIRE(view->entry_count() == 2);
    REQUIRE(view->dormant_count() == 1);   // b 仍失效；c 活跃

    const PrincipalId rooms[]{kOwner};
    std::vector<memory::Recalled> hits;
    view->recall(kPersona, rooms, "苔痕", 9, 8, hits);
    REQUIRE(hits.size() == 1);
    REQUIRE(hits.front().content == "古井边苔痕已漫过石阶");
}

TEST_CASE("容量治理：沿链成段丢弃，旧条不会因失去取代者而复活", "[memory][gc]") {
    memory::Store st;
    const auto batch = chain();
    REQUIRE(st.submit_candidates(batch) == 3);
    st.publish();
    REQUIRE(st.collect(1) == 2);           // a、b 都丢，只留当前有效的 c
    st.publish();

    const auto view = st.view();
    REQUIRE(view->entry_count() == 1);
    REQUIRE(view->dormant_count() == 0);   // 没有"无后继的旧条"残留

    // 关键断言：旧内容不得重新出现在当前召回里（复活即失忆/错记）
    const PrincipalId rooms[]{kOwner};
    std::vector<memory::Recalled> hits;
    view->recall(kPersona, rooms, "苔痕", 9, 8, hits);
    REQUIRE(hits.size() == 1);
    REQUIRE(hits.front().content == "古井边苔痕已漫过石阶");

    // 保留窗外的回看会少召回（GC 的既定取舍：不保证任意久远的考古）
    view->recall(kPersona, rooms, "苔痕", 3, 8, hits);
    REQUIRE(hits.empty());
}

TEST_CASE("容量治理：无失效条可丢时不做无意义丢弃", "[memory][gc]") {
    memory::Store st;
    const std::vector<memory::LongTermEntry> batch{
        fact("第一段独立记忆", 1), fact("第二段独立记忆", 2), fact("第三段独立记忆", 3)};
    REQUIRE(st.submit_candidates(batch) == 3);
    st.publish();

    REQUIRE(st.collect(1) == 0);           // 全是活跃条 → 一条都不能丢
    REQUIRE(st.candidate_count() == 3);
    const auto view = st.view();
    REQUIRE(view->dormant_count() == 0);
}

TEST_CASE("容量治理：publish 按容量自动治理到 3/4（滞回，不逐条触发）", "[memory][gc]") {
    memory::Store st;
    st.set_capacity(4);
    // 五段失效链：a←b←c←d←e（e 当前有效）
    auto a = fact("苔痕一", 1);
    auto b = fact("苔痕二", 3);
    b.supersedes = a.id;
    b.id = id_of(b);
    auto c = fact("苔痕三", 5);
    c.supersedes = b.id;
    c.id = id_of(c);
    auto d = fact("苔痕四", 7);
    d.supersedes = c.id;
    d.id = id_of(d);
    auto e = fact("苔痕五", 9);
    e.supersedes = d.id;
    e.id = id_of(e);

    const std::vector<memory::LongTermEntry> batch{a, b, c, d, e};
    REQUIRE(st.submit_candidates(batch) == 5);
    st.publish();                          // 5 > 4 → 治理到 3（丢 a、b）

    REQUIRE(st.candidate_count() == 3);
    REQUIRE(st.capacity() == 4);

    const auto view = st.view();
    REQUIRE(view->entry_count() == 3);
    REQUIRE(view->dormant_count() == 2);   // c、d 仍失效；e 活跃

    const PrincipalId rooms[]{kOwner};
    std::vector<memory::Recalled> hits;
    view->recall(kPersona, rooms, "苔痕", 9, 8, hits);
    REQUIRE(hits.size() == 1);
    REQUIRE(hits.front().content == "苔痕五");
}
