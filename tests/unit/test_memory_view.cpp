// R1 有效视图（docs/04-engineering.md）：失效条目退出召回索引（publish 成本 ∝ 有效数），
// 但仍在 entries_ 供时间旅行；早于取代位点的查询走 dormant_ 补扫。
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

}   // namespace

TEST_CASE("R1 有效视图：失效条不参与当前召回，回看位点仍可召回", "[memory][view]") {
    memory::Store st;
    auto a = fact("古井边有一片苔痕", 1);
    auto b = fact("古井边有一片苔痕更深了", 5);
    b.supersedes = a.id;
    b.id = id_of(b);
    auto c = fact("古井边苔痕已漫过石阶", 9);
    c.supersedes = b.id;
    c.id = id_of(c);

    const std::vector<memory::LongTermEntry> batch{a, b, c};
    REQUIRE(st.submit_candidates(batch) == 3);
    st.publish();
    const auto view = st.view();
    REQUIRE(view != nullptr);
    REQUIRE(view->entry_count() == 3);     // 全量保留（审计/时间旅行）
    REQUIRE(view->dormant_count() == 2);   // a、b 在当前观测点已被有效后继取代

    const PrincipalId room[]{kOwner};
    std::vector<memory::Recalled> hits;

    // 当前位点：只有 c 权威（a/b 不进候选枚举）。
    view->recall(kPersona, room, "苔痕", 9, 8, hits);
    REQUIRE(hits.size() == 1);
    REQUIRE(hits.front().content == c.content);

    // 时间旅行到 b 之前：a 仍权威（dormant 补扫 + 失效链裁决）。
    view->recall(kPersona, room, "苔痕", 3, 8, hits);
    REQUIRE(hits.size() == 1);
    REQUIRE(hits.front().content == a.content);

    // 时间旅行到 c 之前、b 之后：b 权威。
    view->recall(kPersona, room, "苔痕", 6, 8, hits);
    REQUIRE(hits.size() == 1);
    REQUIRE(hits.front().content == b.content);
}
