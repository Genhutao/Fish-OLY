#include "oly/relation/relation.hpp"

#include <algorithm>

namespace oly::relation {

std::string fact_text(const std::string_view subject, const std::string_view predicate,
                      const std::string_view object) {
    if (subject.empty() || predicate.empty() || object.empty()) return {};
    if (subject.find('|') != std::string_view::npos ||
        predicate.find('|') != std::string_view::npos ||
        object.find('|') != std::string_view::npos) {
        return {};   // 分隔符冲突 → 不成文（宁缺毋造歧义事实）
    }
    std::string out;
    out.reserve(subject.size() + predicate.size() + object.size() + 2);
    out.append(subject).push_back('|');
    out.append(predicate).push_back('|');
    out.append(object);
    return out;
}

namespace {

// 拆 canonical "S|P|O"；不合法格式返回 false（两段分隔符恰好一个，段非空）。
bool parse_fact(const std::string_view content, std::string_view& subject,
                std::string_view& predicate, std::string_view& object) {
    const auto p1 = content.find('|');
    if (p1 == std::string_view::npos) return false;
    const auto p2 = content.find('|', p1 + 1);
    if (p2 == std::string_view::npos) return false;
    if (content.find('|', p2 + 1) != std::string_view::npos) return false;
    subject = content.substr(0, p1);
    predicate = content.substr(p1 + 1, p2 - p1 - 1);
    object = content.substr(p2 + 1);
    return !subject.empty() && !predicate.empty() && !object.empty();
}

void add_posting(std::map<std::string, std::vector<std::size_t>>& postings,
                 std::size_t& total, const std::string_view entity,
                 const std::size_t idx) {
    std::string key(entity);
    auto it = postings.find(key);
    if (it == postings.end()) {
        it = postings.emplace(std::move(key), std::vector<std::size_t>{}).first;
    }
    auto& list = it->second;
    if (list.empty() || list.back() != idx) {   // 同条目同实体只记一次
        list.push_back(idx);
        ++total;
    }
}

}   // namespace

void RelationIndex::rebuild(const memory::View& view) {
    postings_.clear();
    total_ = 0;
    // 指纹序遍历（View 候选册冻结序）→ 下标升序自然成立，倒排无需再排。
    for (std::size_t i = 0; i < view.entry_count(); ++i) {
        const auto& e = view.entry_at(i);
        if (e.kind != memory::EntryKind::Fact) continue;
        std::string_view s, p, o;
        if (!parse_fact(e.content, s, p, o)) continue;
        add_posting(postings_, total_, s, i);   // 主语实体
        add_posting(postings_, total_, o, i);   // 宾语实体（谓词不入字典：
                                                // 关系词表是查询意图，不是实体）
    }
}

std::vector<std::string> RelationIndex::entities_in(const std::string_view query) const {
    std::vector<std::string> out;
    // 字典最长匹配：逐码点位置尝试全部实体前缀，取该位置最长命中。
    // 字典规模 = 实体数（派生层，通常百级）；M1-1 规模下线性扫足够，
    // Aho-Corasick 是规模化换型点（注释即契约）。
    for (std::size_t pos = 0; pos < query.size();) {
        std::size_t best_len = 0;
        for (const auto& [entity, list] : postings_) {
            (void)list;
            if (entity.size() > best_len && entity.size() <= query.size() - pos &&
                query.compare(pos, entity.size(), entity) == 0) {
                best_len = entity.size();
            }
        }
        if (best_len == 0) {
            // 未命中：按 UTF-8 码点边界步进（劈开的中间字节不会构成假命中——
            // 字典键全等匹配；只可能漏掉极端跨界对齐，换取零依赖与确定性）
            const auto lead = static_cast<unsigned char>(query[pos]);
            std::size_t step = 1;
            if ((lead & 0xE0) == 0xC0) step = 2;
            else if ((lead & 0xF0) == 0xE0) step = 3;
            else if ((lead & 0xF8) == 0xF0) step = 4;
            pos += step;
            continue;
        }
        const std::string hit(query.substr(pos, best_len));
        if (out.empty() || out.back() != hit) out.push_back(hit);   // 去重（连续同实体）
        pos += best_len;
    }
    return out;
}

std::vector<std::size_t> RelationIndex::propose(const std::string_view query) const {
    // 并集 + 升序：各倒排表本身升序且不跨表有序 → 归并后排序去重。
    std::vector<std::size_t> out;
    for (const auto& entity : entities_in(query)) {
        const auto it = postings_.find(entity);
        if (it == postings_.end()) continue;
        out.insert(out.end(), it->second.begin(), it->second.end());
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

memory::View::CandidateProposer RelationIndex::proposer() const {
    return [this](const std::string_view query) { return propose(query); };
}

}   // namespace oly::relation
