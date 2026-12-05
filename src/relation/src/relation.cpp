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

std::string normalize_entity(const std::string_view entity) {
    for (const AliasSpec& spec : kAliases) {
        if (entity == spec.alias) return std::string(spec.canonical);
    }
    return std::string(entity);   // 未登记别名原样返回（不猜前缀、不学习）
}

namespace {

// 语法契约只有一份：解析交给 memory::parse_fact_shape（与 fact_text 互为逆运算）。
// 本模块不另起私有解析——两份实现必然漂移（memory.cpp:113 的同类教训），
// 故收敛到结构层。
bool parse_fact(const std::string_view content, std::string_view& subject,
                std::string_view& predicate, std::string_view& object) {
    const auto sh = memory::parse_fact_shape(content);
    if (!sh.parsed) return false;
    subject = sh.subject;
    predicate = sh.predicate;
    object = sh.object;
    return true;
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
        // 倒排键先规范化：异名与规范名共用同一条 posting（逐位同果）。
        add_posting(postings_, total_, normalize_entity(s), i);   // 主语实体
        add_posting(postings_, total_, normalize_entity(o), i);   // 宾语实体（谓词不入字典：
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
        std::string hit;
        // ① 规范实体字典最长匹配（规范名优先：不把规范名内部字串当别名改写）。
        for (const auto& [entity, list] : postings_) {
            (void)list;
            if (entity.size() > best_len && entity.size() <= query.size() - pos &&
                query.compare(pos, entity.size(), entity) == 0) {
                best_len = entity.size();
                hit = entity;
            }
        }
        // ② 常量别名表最长匹配（严格更长才覆盖规范命中）：对命中的别名
        //    子串调用与 rebuild() 同一个 normalize_entity() 取规范名。
        //    只认显式声明的整条别名，不做前缀猜测或运行期学习。
        for (const AliasSpec& spec : kAliases) {
            if (spec.alias.size() > best_len && spec.alias.size() <= query.size() - pos &&
                query.compare(pos, spec.alias.size(), spec.alias) == 0) {
                best_len = spec.alias.size();
                hit = normalize_entity(query.substr(pos, best_len));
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
        if (out.empty() || out.back() != hit) out.push_back(hit);   // 去重（连续同实体）
        pos += best_len;
    }
    return out;
}

std::vector<std::size_t> RelationIndex::propose(const std::string_view query) const {
    // 并集 + 升序：各倒排表本身升序且不跨表有序 → 归并后排序去重。
    std::vector<std::size_t> out;
    for (const auto& entity : entities_in(query)) {
        // 与 rebuild() 共用规范化（命中结果已是规范名，此处幂等）：异名/规范名同果。
        const auto it = postings_.find(normalize_entity(entity));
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
