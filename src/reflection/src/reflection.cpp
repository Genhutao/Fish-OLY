#include "oly/reflection/reflection.hpp"

#include "oly/relation/relation.hpp"

#include <algorithm>
#include <deque>

namespace oly::reflection {

bool ReflectionHost::push(Task&& t) {
    ++counters_.pushed;
    if (queue_.size() >= kQueueCap) {
        ++counters_.dropped;   // 背景道丢新件（01 §3）；派生层滞后无害
        return false;
    }
    queue_.push_back(std::move(t));
    return true;
}

void ReflectionHost::set_rule_handler(const Kind kind, RuleHandler h) {
    if (kind == Kind::AgendaRewrite) {
        agenda_ = std::move(h);
    } else if (kind == Kind::RelationUpdate) {
        relation_ = std::move(h);
    }
}

MemoryId ReflectionHost::find_supersede_target(
    const memory::View& view, const PrincipalId owner, const PrincipalId persona,
    const std::string_view subject, const std::string_view predicate) const {
    // 扫候选册（指纹序）：同归属/分册 + Fact + 同 S/P + 至今有效（开放右端）
    // 的既有事实。已被取代的旧事实也会命中——取链尾最新的即可（取代链成链时
    // 新事实应指向链尾，中间节点由 View 的 succ_ 派生自然处理）。
    MemoryId best{};
    for (std::size_t i = 0; i < view.entry_count(); ++i) {
        const auto& e = view.entry_at(i);
        if (e.kind != memory::EntryKind::Fact) continue;
        if (!(e.owner == owner) || !(e.persona == persona)) continue;
        if (e.valid.to_seq != ~0ull) continue;   // 封闭区间 = 已过时，不取代
        const auto p1 = e.content.find('|');
        if (p1 == std::string::npos) continue;
        const auto p2 = e.content.find('|', p1 + 1);
        if (p2 == std::string::npos) continue;
        const std::string_view s(e.content.data(), p1);
        const std::string_view p(e.content.data() + p1 + 1, p2 - p1 - 1);
        if (s != subject || p != predicate) continue;
        best = e.id;   // 指纹序最后一条 = 最新（确定性，与投递顺序无关）
    }
    return best;
}

namespace {

// 聚簇键：批化任务按 (session,owner,persona) 合并——同会话同归属的窗口
// 才能并成一次调用（跨会话混批会让溯源与归属歧义）。
struct ClusterKey {
    SessionId session;
    PrincipalId owner, persona;
    bool operator<(const ClusterKey& rhs) const {
        if (const auto c = session <=> rhs.session; c != 0) return c < 0;
        if (const auto c = owner <=> rhs.owner; c != 0) return c < 0;
        return persona < rhs.persona;
    }
    bool operator==(const ClusterKey& rhs) const {
        return session == rhs.session && owner == rhs.owner && persona == rhs.persona;
    }
};

}   // namespace

std::size_t ReflectionHost::run_pending(memory::Store& store, FactExtractor& extractor,
                                        const std::size_t k_batch, const uint64_t at_seq) {
    std::size_t processed = 0;
    std::deque<Task> retry;   // 抽取失败整簇退回（保序：放回队头之后统一回插）

    while (!queue_.empty()) {
        Task t = std::move(queue_.front());
        queue_.pop_front();
        ++processed;

        switch (t.kind) {
        case Kind::AgendaRewrite:
            if (agenda_) agenda_(t);
            ++counters_.rule_tasks;
            break;
        case Kind::RelationUpdate:
            if (relation_) relation_(t);
            ++counters_.rule_tasks;
            break;
        case Kind::ImportanceFeedback: {
            // 重要度反馈（规则）：被引用 → touch 重提刷新（P34 ②；只前进不后退）
            for (const auto& id : t.touched) (void)store.touch(id, t.to_seq);
            break;
        }
        case Kind::SceneSummary: {
            // 场景摘要（批化）：聚簇同键的后续任务，合并 ≤k_batch 段一次调用。
            // 摘要文本确定折叠 → Summary 候选入册（溯源 = 各段并集）。
            const ClusterKey key{t.session, t.owner, t.persona};
            std::vector<Task> members{std::move(t)};
            while (!queue_.empty() && members.size() < k_batch) {
                const auto& nx = queue_.front();
                if (!(nx.kind == Kind::SceneSummary) ||
                    !(ClusterKey{nx.session, nx.owner, nx.persona} == key)) {
                    break;
                }
                members.push_back(std::move(queue_.front()));
                queue_.pop_front();
                ++processed;
            }
            if (summarizer_) {
                std::vector<std::string> texts;
                texts.reserve(members.size());
                std::vector<uint64_t> sources;
                for (auto& m : members) {
                    texts.push_back(std::move(m.text));
                    sources.insert(sources.end(), m.source_seqs.begin(), m.source_seqs.end());
                }
                const auto body = summarizer_(texts);
                if (!body.empty()) {
                    memory::LongTermEntry e;
                    e.session = key.session;
                    e.owner = key.owner;
                    e.persona = key.persona;
                    e.source_seqs = std::move(sources);
                    e.kind = memory::EntryKind::Summary;
                    e.content = body;
                    e.importance = 0.3;
                    e.observed_seq = members.back().to_seq;
                    e.valid = memory::TimeRange{members.front().from_seq, ~0ull};
                    (void)store.submit_candidates(std::span{&e, 1});
                    ++counters_.summaries;
                }
                ++counters_.llm_calls;   // 摘要与抽取同属批化 LLM 面（确定性折叠器
                                         // 场景下调用数仍按簇计数——批化纪律的断言面）
            }
            break;
        }
        case Kind::FactExtraction: {
            // 事实抽取（批化）：聚簇同键任务 → 一次 extract 调用（LLM 批化进 P3）。
            const ClusterKey key{t.session, t.owner, t.persona};
            std::vector<Task> members{std::move(t)};
            while (!queue_.empty() && members.size() < k_batch) {
                const auto& nx = queue_.front();
                if (!(nx.kind == Kind::FactExtraction) ||
                    !(ClusterKey{nx.session, nx.owner, nx.persona} == key)) {
                    break;
                }
                members.push_back(std::move(queue_.front()));
                queue_.pop_front();
                ++processed;
            }
            std::vector<Segment> batch;
            batch.reserve(members.size());
            for (const auto& m : members) {
                batch.push_back(Segment{m.session, m.owner, m.persona, m.to_seq,
                                        m.source_seqs, m.text});
            }
            auto facts = extractor.extract(std::span{batch.data(), batch.size()});
            if (!facts.has_value()) {
                // 整簇失败：分段退回重试（派生层滞后容忍；绝不半截入册）。
                // 全部簇成员未成功处理 → 计数整簇回退
                for (auto& m : members) retry.push_back(std::move(m));
                processed -= members.size();
                break;
            }
            ++counters_.llm_calls;
            const auto view = store.view();
            std::vector<memory::LongTermEntry> entries;
            for (const auto& f : facts.value()) {
                const auto text =
                    relation::fact_text(f.subject, f.predicate, f.object);
                if (text.empty()) continue;   // 非法事实不成文（宁缺毋歧义）
                memory::LongTermEntry e;
                e.session = key.session;
                e.owner = key.owner;
                e.persona = key.persona;
                e.kind = memory::EntryKind::Fact;
                e.content = text;
                e.confidence = f.confidence;
                e.observed_seq = at_seq;
                e.valid = memory::TimeRange{at_seq, ~0ull};   // 从观测起有效
                // 溯源：簇内各段并集（指纹成分——同溯源同事实 = 同 id，幂等）
                for (const auto& m : members) {
                    e.source_seqs.insert(e.source_seqs.end(), m.source_seqs.begin(),
                                         m.source_seqs.end());
                }
                // P35 取代：同 (owner,persona,S,P) 的既有有效事实 → supersedes
                // view 可能为空（store 尚未首次发布）：空册 = 无取代目标
                MemoryId target{};
                if (view) {
                    target = find_supersede_target(*view, key.owner, key.persona,
                                                   f.subject, f.predicate);
                }
                if (!target.is_nil()) {
                    e.supersedes = target;
                    ++counters_.superseded;
                }
                entries.push_back(std::move(e));
            }
            if (!entries.empty()) {
                counters_.facts += entries.size();
                (void)store.submit_candidates(std::span{entries.data(), entries.size()});
            }
            break;
        }
        }
    }

    // 失败簇回插队头（保序重试）
    for (auto it = retry.rbegin(); it != retry.rend(); ++it) {
        queue_.push_front(std::move(*it));
    }
    return processed;
}

}   // namespace oly::reflection
