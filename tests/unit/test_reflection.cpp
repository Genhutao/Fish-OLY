// 反思管线框架 + LLM 批化抽取（06 §4 / 提案 §6 M2 行）单测。
// 验收：批化 = K 段一次调用；失败整簇保留不半截入册；取代链确定性；
//   背景道满丢新件计数；规则任务分派；重要度反馈回写 touch。
#include <catch2/catch_test_macros.hpp>

#include "oly/core/id.hpp"
#include "oly/memory/memory.hpp"
#include "oly/reflection/reflection.hpp"

#include <string>
#include <vector>

using namespace oly;
using namespace oly::memory;
using namespace oly::reflection;

namespace {

// 静态初始化期构造：不得触碰 Catch2 断言（体外 REQUIRE = abort）
PrincipalId make_pid(std::string_view s) {
    return PrincipalId::from_string(s).value();
}
SessionId make_sid(std::string_view s) {
    return SessionId::from_string(s).value();
}

const PrincipalId kOwner = make_pid("01ARZ3NDEKTSV4RRFFQ69G5FAV");
const PrincipalId kPersona = make_pid("01ARZ3NDEKTSV4RRFFQ69G5FBW");
const SessionId kSession = make_sid("01ARZ3NDEKTSV4RRFFQ69G5FDY");

// 批化观测：记录每次调用收到的分段数
class CountingExtractor final : public FactExtractor {
public:
    Result<std::vector<SpoFact>> extract(std::span<const Segment> batch) override {
        sizes.push_back(batch.size());
        ++calls;
        if (fail_next) return unexpected(err("llm:timeout", "注入失败"));
        std::vector<SpoFact> out;
        for (const auto& seg : batch) {
            out.push_back(SpoFact{seg.text, "喜欢", "爬山", 0.9});
        }
        return out;
    }
    std::vector<std::size_t> sizes;
    std::size_t calls = 0;
    bool fail_next = false;
};

ReflectionHost::Task extract_task(const std::string& text, const uint64_t from,
                                  const uint64_t to) {
    ReflectionHost::Task t;
    t.kind = ReflectionHost::Kind::FactExtraction;
    t.session = kSession;
    t.owner = kOwner;
    t.persona = kPersona;
    t.from_seq = from;
    t.to_seq = to;
    t.text = text;
    t.source_seqs = {from, to};
    return t;
}

LongTermEntry fact_note() {
    LongTermEntry e;
    e.session = kSession;
    e.owner = kOwner;
    e.persona = kPersona;
    e.kind = EntryKind::Summary;
    e.content = "上次的约定是周末去香山";
    e.importance = 0.6;
    e.observed_seq = 20;
    e.valid = TimeRange{1, ~0ull};
    e.source_seqs = {15, 16, 17, 18};
    return e;
}

}   // namespace

TEST_CASE("批化纪律：K 段合并一次调用，跨簇不混批", "[reflection]") {
    ReflectionHost host;
    CountingExtractor ex;
    Store store;

    // 同簇 3 段（k_batch=2 → 2 次调用：2 段 + 1 段）
    for (int i = 0; i < 3; ++i) {
        REQUIRE(host.push(extract_task("小明" + std::to_string(i),
                                       static_cast<uint64_t>(10 * i + 1),
                                       static_cast<uint64_t>(10 * i + 10))));
    }
    // 异簇（不同 owner）不并簇
    auto t = extract_task("异簇", 100, 110);
    t.owner = make_pid("01ARZ3NDEKTSV4RRFFQ69G5FCX");
    REQUIRE(host.push(std::move(t)));

    const auto n = host.run_pending(store, ex, 2, 200);
    CHECK(n == 4);
    REQUIRE(ex.sizes.size() == 3);
    CHECK(ex.sizes[0] == 2);   // 批化：K=2
    CHECK(ex.sizes[1] == 1);
    CHECK(ex.sizes[2] == 1);   // 异簇独立调用
    CHECK(ex.calls == 3);
    CHECK(host.counters().llm_calls == 3);
    CHECK(host.pending() == 0);
}

TEST_CASE("批化失败：整簇保留待重试，绝不半截入册", "[reflection]") {
    ReflectionHost host;
    CountingExtractor ex;
    Store store;

    REQUIRE(host.push(extract_task("甲", 1, 10)));
    REQUIRE(host.push(extract_task("乙", 11, 20)));
    ex.fail_next = true;

    auto n = host.run_pending(store, ex, 2, 100);
    CHECK(n == 0);                            // 未成功处理
    CHECK(store.candidate_count() == 0);      // 半截不得入册
    CHECK(host.pending() == 2);               // 整簇保留
    CHECK(ex.calls == 1);

    ex.fail_next = false;
    n = host.run_pending(store, ex, 2, 100);
    CHECK(n == 2);
    CHECK(store.candidate_count() == 2);      // 重试成功
}

TEST_CASE("事实入册：SPO 成文 + 取代链 + 溯源并集", "[reflection]") {
    ReflectionHost host;
    CountingExtractor ex;
    Store store;

    // 第一轮：小明|喜欢|爬山（observed=100）
    REQUIRE(host.push(extract_task("小明", 1, 10)));
    (void)host.run_pending(store, ex, 4, 100);
    store.publish();
    REQUIRE(store.candidate_count() == 1);
    const auto first_id = store.view()->entry_at(0).id;
    CHECK(store.view()->entry_at(0).content == "小明|喜欢|爬山");
    CHECK(store.view()->entry_at(0).supersedes.is_nil());   // 首条无取代

    // 第二轮：同 (owner,persona,S,P) → supersedes 第一条（确定性取代）
    REQUIRE(host.push(extract_task("小明", 11, 20)));
    (void)host.run_pending(store, ex, 4, 200);
    store.publish();
    REQUIRE(store.candidate_count() == 2);
    // 候选册按指纹序——新旧条的册内位置由哈希决定，按取代边找新条
    const memory::View& v2 = *store.view();
    const bool has_edge = [&] {
        for (std::size_t i = 0; i < v2.entry_count(); ++i) {
            if (v2.entry_at(i).supersedes == first_id) {
                return v2.entry_at(i).observed_seq == 200;
            }
        }
        return false;
    }();
    CHECK(has_edge);
    CHECK(host.counters().superseded == 1);

    // 召回裁决：at=200 时只出新条（旧条被有效后继取代）
    std::vector<Recalled> out;
    store.view()->recall(kPersona, std::span{&kOwner, 1}, "小明 喜欢 爬山", 200, 10, out);
    REQUIRE(out.size() == 1);
    CHECK(out[0].observed_seq == 200);
    // 时间旅行：at=150（后继未观测）→ 旧条仍然权威
    out.clear();
    store.view()->recall(kPersona, std::span{&kOwner, 1}, "小明 喜欢 爬山", 150, 10, out);
    REQUIRE(out.size() == 1);
    CHECK(out[0].observed_seq == 100);
}

TEST_CASE("规则任务分派 + 重要度反馈回写 touch", "[reflection]") {
    ReflectionHost host;
    CountingExtractor ex;
    Store store;

    std::vector<std::string> rule_trace;
    host.set_rule_handler(ReflectionHost::Kind::AgendaRewrite,
                          [&](const ReflectionHost::Task& t) {
                              rule_trace.push_back("agenda:" + t.text);
                          });
    host.set_rule_handler(ReflectionHost::Kind::RelationUpdate,
                          [&](const ReflectionHost::Task& t) {
                              rule_trace.push_back("relation:" + t.text);
                          });

    ReflectionHost::Task a;
    a.kind = ReflectionHost::Kind::AgendaRewrite;
    a.session = kSession;
    a.owner = kOwner;
    a.persona = kPersona;
    a.to_seq = 30;
    a.text = "窗口滚动";
    REQUIRE(host.push(std::move(a)));
    ReflectionHost::Task r = a;
    r.kind = ReflectionHost::Kind::RelationUpdate;
    r.text = "好感+1";
    REQUIRE(host.push(std::move(r)));

    // 重要度反馈：先在册一条记忆，再 touch 它
    auto entry = fact_note();
    (void)store.submit_candidates(std::span{&entry, 1});
    store.publish();
    const auto mid = store.view()->entry_at(0).id;

    ReflectionHost::Task fb;
    fb.kind = ReflectionHost::Kind::ImportanceFeedback;
    fb.session = kSession;
    fb.owner = kOwner;
    fb.persona = kPersona;
    fb.to_seq = 40;
    fb.touched.push_back(mid);
    REQUIRE(host.push(std::move(fb)));

    (void)host.run_pending(store, ex, 4, 40);
    CHECK(rule_trace.size() == 2);
    CHECK(rule_trace[0] == "agenda:窗口滚动");
    CHECK(rule_trace[1] == "relation:好感+1");
    // touch 生效（写端更新；发布后读端可见——单写者纪律，owner 定期 publish）
    store.publish();
    std::vector<Recalled> out;
    store.view()->recall(kPersona, std::span{&kOwner, 1}, "上次的约定", 50, 10, out);
    REQUIRE(out.size() == 1);
    CHECK(out[0].last_seq == 40);
}

TEST_CASE("场景摘要批化：K 段一次折叠、溯源并集入册", "[reflection]") {
    ReflectionHost host;
    CountingExtractor ex;
    Store store;

    host.set_summarizer([](std::span<const std::string> texts) {
        std::string joined;
        for (const auto& t : texts) {
            if (!joined.empty()) joined += "；";
            joined += t;
        }
        return "摘要：" + joined;
    });

    for (int i = 0; i < 2; ++i) {
        ReflectionHost::Task t;
        t.kind = ReflectionHost::Kind::SceneSummary;
        t.session = kSession;
        t.owner = kOwner;
        t.persona = kPersona;
        t.from_seq = static_cast<uint64_t>(30 * i + 1);
        t.to_seq = static_cast<uint64_t>(30 * i + 30);
        t.text = "第" + std::to_string(i) + "段";
        t.source_seqs = {static_cast<uint64_t>(30 * i + 1),
                         static_cast<uint64_t>(30 * i + 30)};
        REQUIRE(host.push(std::move(t)));
    }
    (void)host.run_pending(store, ex, 4, 100);
    CHECK(host.counters().llm_calls == 1);   // 批化：一次调用
    REQUIRE(store.candidate_count() == 1);
    store.publish();   // 写端提交后须发布，读端快照才可见（单写者纪律）
    const auto& e = store.view()->entry_at(0);
    CHECK(e.kind == EntryKind::Summary);
    CHECK(e.content == "摘要：第0段；第1段");
    CHECK(e.source_seqs.size() == 4);        // 溯源并集
}

TEST_CASE("背景道满：丢新件计数（绝不反压）", "[reflection]") {
    ReflectionHost host;
    CountingExtractor ex;
    Store store;
    for (std::size_t i = 0; i < ReflectionHost::kQueueCap + 5; ++i) {
        (void)host.push(extract_task("段" + std::to_string(i), 1, 2));
    }
    CHECK(host.counters().pushed == ReflectionHost::kQueueCap + 5);
    CHECK(host.counters().dropped == 5);     // 优雅降级计数
    CHECK(host.pending() == ReflectionHost::kQueueCap);
}

namespace {

// 抽取器变体：谓词由词表决定语义——mentions 是 multi（历史提及并存），
// 旧实现会对它一刀切取代，把"多次提及"挤成一条。
class MentionsExtractor final : public FactExtractor {
public:
    Result<std::vector<SpoFact>> extract(std::span<const Segment> batch) override {
        std::vector<SpoFact> out;
        for (const auto& seg : batch) {
            out.push_back(SpoFact{seg.text, "mentions", "桂树", 0.9});
        }
        return out;
    }
};

}   // namespace

TEST_CASE("B1 谓词基数：multi 谓词不生成取代边（历史提及并存）", "[reflection][shape]") {
    ReflectionHost host;
    MentionsExtractor ex;
    Store store;

    REQUIRE(host.push(extract_task("千鹤", 1, 10)));
    (void)host.run_pending(store, ex, 4, 100);
    store.publish();
    REQUIRE(store.candidate_count() == 1);

    // 第二轮同 (owner,persona,S,P) —— 旧实现在这里必然 supersedes 第一条
    REQUIRE(host.push(extract_task("千鹤", 11, 20)));
    (void)host.run_pending(store, ex, 4, 200);
    store.publish();

    CHECK(store.candidate_count() == 2);
    CHECK(host.counters().superseded == 0);          // 一条取代边都不该有
    for (std::size_t i = 0; i < store.view()->entry_count(); ++i) {
        CHECK(store.view()->entry_at(i).supersedes.is_nil());
    }
    CHECK(store.view()->dormant_count() == 0);       // 两条都权威

    // 结构读面看到两条并存（与谓词词表一致）
    const PrincipalId room[] = {kOwner};
    const auto hits = store.view()->as_of("千鹤", "mentions", kPersona, room, 200);
    CHECK(hits.size() == 2);
}
