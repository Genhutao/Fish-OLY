#include "oly/lineage/lineage.hpp"

#include <algorithm>

namespace oly::lineage {

Result<void> Lineage::register_root(const SessionId id, const SessionId canon) {
    if (nodes_.count(id) != 0)
        return unexpected(err("lineage:duplicate", "会话已登记"));
    Node n;
    n.id = id;
    n.origin.parent = id;   // 根：parent 指自身（is_ancestor 边界一致）
    n.origin.offset_seq = 0;
    n.canon = canon;
    n.committed_seq = 0;
    n.depth = 0;
    nodes_.emplace(id, n);
    return {};
}

Result<void> Lineage::advance(const SessionId id, const uint64_t committed_seq) {
    const auto it = nodes_.find(id);
    if (it == nodes_.end()) return unexpected(err("lineage:no-session", "会话未登记"));
    if (committed_seq < it->second.committed_seq)
        return unexpected(err("lineage:watermark-regress", "提交水位倒退"));
    it->second.committed_seq = committed_seq;
    return {};
}

Result<Node> Lineage::fork(const SessionId parent, const uint64_t offset_seq,
                           const SessionId new_id, const std::optional<SessionId> new_canon,
                           const bool sandbox) {
    const auto it = nodes_.find(parent);
    if (it == nodes_.end()) return unexpected(err("lineage:no-session", "父会话未登记"));
    if (it->second.sealed)
        return unexpected(err("lineage:sealed", "父会话已封存，不可分叉"));
    if (nodes_.count(new_id) != 0)
        return unexpected(err("lineage:duplicate", "新会话 id 已登记"));
    if (it->second.depth >= kMaxDepth)
        return unexpected(err("lineage:too-deep", "重放链深度超限（03 §4）"));
    if (offset_seq > it->second.committed_seq)
        return unexpected(err("lineage:future-offset", "分叉位点越过父已提交水位（不写未来）"));
    // 继承前缀只属于非根分支：根会话 origin.offset_seq=0 但没有继承段，
    // 空根在位点 0 分叉是合法形态。否则 REST 乐观 202 后 apply 必失败，
    // 谱系节点永不出现（静默失败）。
    if (it->second.origin.parent != parent &&
        offset_seq <= it->second.origin.offset_seq)
        return unexpected(err("lineage:fork-into-prefix",
                              "分叉位点落在父的继承前缀内——那段历史属于祖先，应直接 fork 祖先"));

    Node n;
    n.id = new_id;
    n.origin.parent = parent;
    n.origin.offset_seq = offset_seq;
    n.canon = new_canon.value_or(it->second.canon);
    n.committed_seq = offset_seq;   // 新会话从分叉点起算自有水位
    n.depth = it->second.depth + 1;
    n.sandbox = sandbox;
    nodes_.emplace(new_id, n);
    children_.emplace(parent, new_id);
    return n;
}

Result<Node> Lineage::sandbox_trial(const SessionId parent, const uint64_t offset_seq,
                                    const SessionId trial_id) {
    return fork(parent, offset_seq, trial_id, std::nullopt, true);
}

Result<std::size_t> Lineage::discard(const SessionId branch) {
    const auto it = nodes_.find(branch);
    if (it == nodes_.end()) return unexpected(err("lineage:no-session", "会话未登记"));
    if (it->second.depth == 0)
        return unexpected(err("lineage:root-protected", "根会话不可撤回"));
    std::size_t n = 0;
    // 子孙全封存（append-only：标记不删除，审计与"考古"保留）
    std::vector<SessionId> queue{branch};
    while (!queue.empty()) {
        const SessionId cur = queue.back();
        queue.pop_back();
        auto nit = nodes_.find(cur);
        if (nit == nodes_.end() || nit->second.sealed) continue;
        nit->second.sealed = true;
        ++n;
        ++sealed_;
        for (auto [begin, end] = children_.equal_range(cur); begin != end; ++begin) {
            queue.push_back(begin->second);
        }
    }
    return n;
}

std::vector<Segment> Lineage::replay_chain(const SessionId id) const {
    auto it = nodes_.find(id);
    if (it == nodes_.end()) return {};
    const Node* leaf = &it->second;
    // 根会话：重放链 = 自有事件全集
    if (leaf->origin.parent == leaf->id) {
        std::vector<Segment> out;
        if (leaf->committed_seq >= 1)
            out.push_back(Segment{leaf->id, 1, leaf->committed_seq});
        return out;
    }
    // 自底向上收集分叉位点，再自顶向下切段。
    std::vector<ForkPoint> ups;
    const uint64_t leaf_committed = leaf->committed_seq;
    for (const Node* n = leaf; n->origin.parent != n->id; n = &nodes_.at(n->origin.parent)) {
        ups.push_back(n->origin);
    }
    // ups[0] = 叶的 origin … ups.back() = 根子节点 origin
    std::vector<Segment> out;
    out.reserve(ups.size() + 1);
    // 根段：[1, ups.back().offset_seq]（根的 committed ≥ 该位点——fork 校验保证）
    const SessionId root_id = ups.back().parent;
    const uint64_t root_end = ups.back().offset_seq;
    if (root_end >= 1) out.push_back(Segment{root_id, 1, root_end});
    // 中间段：区间 [ups[i].offset+1, ups[i-1].offset] 属于会话 ups[i-1].parent
    // （ups[i] 描述的是"从 ups[i].parent 在 offset 处分叉出的节点"——该节点的
    // 自有事件从 offset+1 起，即它的 id 记在下一段的 parent 字段上）。
    for (std::size_t i = ups.size() - 1; i >= 1; --i) {
        const SessionId seg_id = ups[i - 1].parent;
        const uint64_t seg_from = ups[i].offset_seq + 1;
        const uint64_t seg_to = ups[i - 1].offset_seq;
        if (seg_to >= seg_from) out.push_back(Segment{seg_id, seg_from, seg_to});
    }
    // 叶段：[分叉位点+1, committed]
    const uint64_t leaf_from = ups.front().offset_seq + 1;
    if (leaf_committed >= leaf_from) out.push_back(Segment{leaf->id, leaf_from, leaf_committed});
    return out;
}

Result<std::vector<Segment>> Lineage::flatten(const SessionId id) const {
    std::vector<Segment> chain = replay_chain(id);
    if (chain.empty()) return unexpected(err("lineage:no-session", "会话未登记"));
    // 连续性校验：段与段首尾相接（物化前缀无空洞）。第一段从 1 起。
    uint64_t expect_from = 1;
    for (const Segment& s : chain) {
        if (s.from_seq != expect_from)
            return unexpected(err("lineage:flatten-gap",
                                  "物化链断裂：" + std::to_string(s.from_seq) + " != 期望 " +
                                      std::to_string(expect_from)));
        if (s.to_seq < s.from_seq)
            return unexpected(err("lineage:flatten-gap", "物化段空区间"));
        expect_from = s.to_seq + 1;
    }
    return chain;
}

bool Lineage::is_ancestor(const SessionId ancestor, const SessionId of) const {
    auto it = nodes_.find(of);
    if (it == nodes_.end()) return false;
    for (const Node* n = &it->second;; n = &nodes_.at(n->origin.parent)) {
        if (n->id == ancestor) return true;      // 含自身
        if (n->origin.parent == n->id) return false;   // 走到根仍无命中
    }
}

bool Lineage::memory_visible(const SessionId viewer, const SessionId provenance_session) const {
    return is_ancestor(provenance_session, viewer);
}

std::optional<Node> Lineage::node(const SessionId id) const {
    const auto it = nodes_.find(id);
    if (it == nodes_.end()) return std::nullopt;
    return it->second;
}

}   // namespace oly::lineage
