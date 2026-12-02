#include "oly/session/memory_reflection.hpp"

#include <algorithm>
#include <string>

namespace oly::session {

std::size_t full_windows(const std::size_t msg_count,
                         const ReflectionPolicy& policy) noexcept {
    return policy.window_msgs == 0 ? 0 : msg_count / policy.window_msgs;
}

namespace {

// 把一个 [begin, end) 消息区间折成一条 Summary；规则与 M1 一致：
// source_seqs = 区间内全部消息 seq（含空文本，保溯源完整）；
// content = 非空文本按原顺序「；」连接，cap 字节截断且不切 UTF-8 续字节。
// 与 Store::submit_candidates 同一规则：内容寻址 id = 指纹前 16 字节。
MemoryId id_of(const memory::LongTermEntry& e) {
    const auto fp = memory::fingerprint(e);
    Ulid::Bytes idb{};
    std::copy_n(fp.bytes.begin(), 16, idb.begin());
    return MemoryId::from_bytes(idb);
}

bool fold_window(const std::vector<domain::Msg>& msgs, const std::size_t begin,
                 const std::size_t end, const domain::SessionId& session,
                 const domain::PrincipalId persona, const domain::PrincipalId owner,
                 const ReflectionPolicy& policy, memory::LongTermEntry& out) {
    out = {};
    out.session = session;
    out.persona = persona;
    out.owner = owner;
    out.kind = memory::EntryKind::Summary;
    out.source_seqs.reserve(end - begin);
    for (std::size_t i = begin; i < end; ++i) out.source_seqs.push_back(msgs[i].seq);

    std::string content;
    for (std::size_t i = begin; i < end; ++i) {
        const auto& text = msgs[i].text;
        if (text.empty()) continue;
        const std::size_t add = (content.empty() ? 0 : 3) + text.size();   // "；" 3 字节
        if (content.size() + add > policy.cap) break;
        if (!content.empty()) content += "；";
        content += text;
    }
    std::size_t cut = content.size();
    while (cut > 0 && (static_cast<unsigned char>(content[cut - 1]) & 0xC0) == 0x80) --cut;
    content.resize(cut);
    if (content.empty()) return false;
    out.content = std::move(content);
    out.importance = 0.3f;
    out.observed_seq = msgs[end - 1].seq;
    out.valid = memory::TimeRange{msgs[begin].seq, ~0ull};
    return true;
}

}   // namespace

ReflectResult reflect_memory(const std::vector<domain::Msg>& msgs,
                             const domain::SessionId& session,
                             const domain::PrincipalId persona,
                             const domain::PrincipalId owner,
                             const ReflectionPolicy& policy,
                             const std::size_t skip_windows,
                             const MemoryId last_tail,
                             const std::size_t end) {
    ReflectResult r;
    const std::size_t w = policy.window_msgs;
    const std::size_t limit = end == 0 ? msgs.size() : std::min(end, msgs.size());
    if (w == 0 || limit == 0) return r;

    // 完整窗口：每个窗口是独立场景，互不 supersedes。
    const std::size_t nwin = full_windows(limit, policy);
    for (std::size_t k = skip_windows; k < nwin; ++k) {
        memory::LongTermEntry e;
        if (!fold_window(msgs, k * w, (k + 1) * w, session, persona, owner, policy, e)) continue;
        e.id = id_of(e);
        r.entries.push_back(std::move(e));
    }

    // 残窗 = 当前场景的细化。它取代上一次残窗（同一场景的旧版本），
    // 用 ADD-only supersedes，不改写任何既有条目。
    const std::size_t tail_begin = nwin * w;
    if (tail_begin < limit) {
        memory::LongTermEntry e;
        if (fold_window(msgs, tail_begin, limit, session, persona, owner, policy, e)) {
            e.supersedes = last_tail;
            e.id = id_of(e);
            r.tail_id = e.id;
            r.entries.push_back(std::move(e));
        }
    }
    if (r.tail_id.is_nil()) r.tail_id = last_tail;
    return r;
}

std::vector<memory::LongTermEntry> rebuild_reflection(const std::vector<domain::Msg>& msgs,
                                                      const domain::SessionId& session,
                                                      const domain::PrincipalId persona,
                                                      const domain::PrincipalId owner,
                                                      const ReflectionPolicy& policy) {
    std::vector<memory::LongTermEntry> out;
    if (policy.window_msgs == 0 || msgs.empty()) return out;

    // 与运行期同构：每跨一个完整窗口边界触发一次 + 末尾残窗触发一次。
    // 触发点只影响"何时算"，不影响"算什么"——条目集与逐步增量逐位相同。
    const std::size_t w = policy.window_msgs;
    MemoryId tail{};
    std::size_t skip = 0;
    for (std::size_t n = w; n <= msgs.size(); n += w) {
        auto r = reflect_memory(msgs, session, persona, owner, policy, skip, tail, n);
        for (auto& e : r.entries) out.push_back(std::move(e));
        tail = r.tail_id;
        skip = n / w;
    }
    if (skip * w < msgs.size()) {
        auto r = reflect_memory(msgs, session, persona, owner, policy, skip, tail);
        for (auto& e : r.entries) out.push_back(std::move(e));
    }
    return out;
}

std::vector<memory::LongTermEntry> extract_relation_facts(
    const std::span<const domain::Msg> msgs, const domain::SessionId& session,
    const domain::PrincipalId owner, const domain::PrincipalId persona,
    const std::span<const RelationName> names) {
    std::vector<memory::LongTermEntry> out;
    if (msgs.empty() || names.empty()) return out;

    // 按名字字节长降序、同长按 principal 字典序——最长匹配优先，顺序确定。
    struct Entry { RelationName rn; };
    std::vector<Entry> dict;
    dict.reserve(names.size());
    for (const auto& n : names) {
        if (!n.name.empty()) dict.push_back({n});
    }
    std::sort(dict.begin(), dict.end(), [](const Entry& a, const Entry& b) {
        if (a.rn.name.size() != b.rn.name.size()) return a.rn.name.size() > b.rn.name.size();
        return a.rn.id < b.rn.id;
    });

    for (const auto& m : msgs) {
        if (m.text.empty()) continue;
        auto actor = std::find_if(dict.begin(), dict.end(),
                                  [&](const Entry& e) { return e.rn.id == m.actor; });
        if (actor == dict.end()) continue;   // 发言者无名字 → 不成文（不臆造）
        for (const auto& e : dict) {
            if (e.rn.id == m.actor) continue;            // 自指不算关系
            if (m.text.find(e.rn.name) == std::string::npos) continue;
            memory::LongTermEntry f;
            f.session = session;
            f.owner = owner;
            f.persona = persona;
            f.kind = memory::EntryKind::Fact;
            f.content = actor->rn.name + "|mentions|" + e.rn.name;   // canonical SPO
            f.source_seqs.push_back(m.seq);
            f.observed_seq = m.seq;
            f.valid = memory::TimeRange{m.seq, ~0ull};
            f.importance = 0.4f;
            f.id = id_of(f);
            out.push_back(std::move(f));
        }
    }
    return out;
}

}   // namespace oly::session
