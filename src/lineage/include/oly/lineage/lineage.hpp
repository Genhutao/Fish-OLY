// OLY · lineage —— 会话分叉谱系：fork/flatten + 沙盒试演 + 祖先链记忆过滤
// 谱系开放面：fork 保存父链前缀（docs/01-architecture.md）。
//
// 模型（03 §4）：
//   fork(S, offset E, canon') → S'：S'.parent = (S, E)；S' 只存自有事件；
//   重放链 = S' 自有事件 ∪ 沿 parent 链到根（每段按分叉位点截断）；
//   深度上限（默认 8）；发布时 flatten 物化父前缀。
//
// 设计落点：
//   · **offset 不写未来**：父会话的已提交水位（advance 登记）必须 ≥ 分叉位点——
//     分叉不存在的父前缀等于虚构历史。
//   · **明确不支持分支合并**：时间线合并造成记忆归属歧义；本模块没有任何合并路径。
//   · **同一 (S,E) 可分叉 N 条互不可见分支**——同一剧情不同结果；兄弟分支
//     互不在对方祖先链上（记忆过滤自然隔离）。
//   · **撤回（沙盒试演丢弃）**：封存分支 + 全部子孙（append-only：不删记录，
//     封存节点不得再分叉、不得复活进入调度）。"分叉推演可撤回" = 封存动作
//     完整传播且不影响兄弟支。
//   · **祖先链记忆过滤**（接 P35）：记忆条目 provenance.session ∈ viewer 的
//     祖先链（含自身）才可见——分叉前共享历史，分叉后各分支独立积累。
//   · **flatten 校验**：物化父前缀前先验证段连续性——每段的起点必须 = 
//     父段分叉位点 + 1（哈希链接续的前提），断链宁拒勿猜。
//   · 沙盒试演（03 §5）= fork + 封存 + 记忆过滤的组合：绑定=草案版本由
//     身份层携带（本模块只提供 fork(sandbox) 与 discard，试聊 K 轮的调度
//     与 share.offered 属身份流/调度层）。
//
// 线程契约：谱系属一个 loop（同 OlyContext 约定），串行访问零锁。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace oly::lineage {

constexpr std::size_t kMaxDepth = 8;   // 重放链深度上限（默认，03 §4）

struct ForkPoint {
    SessionId parent{};
    uint64_t offset_seq = 0;   // 分叉位点（父时间线 seq；根 = 0）
};

struct Node {
    SessionId id{};
    ForkPoint origin{};             // 根会话 origin.parent == 自身、offset 0
    SessionId canon{};              // 世界观指针（分叉可换 canon，P26 指针模型的fork 面）
    uint64_t committed_seq = 0;     // 已提交水位（advance 登记；offset 校验依据）
    uint64_t depth = 0;             // 距根深度（根 0，≤ kMaxDepth）
    bool sandbox = false;           // 沙盒试演分支
    bool sealed = false;            // 封存（撤回/归档；不得分叉不得复活）
};

// 重放链一段：[from_seq, to_seq] 闭区间，按祖先顺序 root → leaf
struct Segment {
    SessionId session{};
    uint64_t from_seq = 0;
    uint64_t to_seq = 0;            // 叶段 = 叶节点 committed_seq
};

class Lineage {
public:
    // 登记根会话（depth 0，无父）
    Result<void> register_root(SessionId id, SessionId canon);
    // 登记已提交水位（事件提交后调用；水位只进不退——回滚由会话层管理，
    // 这里放宽为"允许任意调低"会破坏 offset 校验根基，故单调）
    Result<void> advance(SessionId id, uint64_t committed_seq);

    // fork：新节点 id 必须未登记；offset ≤ 父 committed（不写未来）；
    // 深度 ≤ kMaxDepth；父不得封存。canon 缺省继承父节点。
    Result<Node> fork(SessionId parent, uint64_t offset_seq, SessionId new_id,
                      std::optional<SessionId> new_canon = std::nullopt, bool sandbox = false);

    // 沙盒试演（03 §5）：fork(sandbox=true)。返回节点带 sandbox 标记；
    // 试聊 K 轮（advance）→ 证据上交 → discard 撤回，本体零污染。
    Result<Node> sandbox_trial(SessionId parent, uint64_t offset_seq, SessionId trial_id);

    // 撤回：封存分支 + 全部子孙。返回封存节点数（含自身）。根不可撤。
    Result<std::size_t> discard(SessionId branch);

    // 重放链：root → leaf 各段（每段按下一级分叉位点截断；叶段到 committed）。
    // 封存节点同样可取链（审计需要）。
    std::vector<Segment> replay_chain(SessionId id) const;

    // flatten：物化父前缀。校验：段连续（每段 from = 上一级分叉位点 + 1）、
    // 段序 root→leaf、叶段 to = 叶 committed。断链显式失败。
    Result<std::vector<Segment>> flatten(SessionId id) const;

    // 祖先链记忆过滤（接 P35）：provenance.session ∈ viewer 祖先链 ∪ {viewer}。
    // 兄弟分支/旁支记忆一律不可见（分叉前共享、分叉后隔离）。
    bool memory_visible(SessionId viewer, SessionId provenance_session) const;

    // 观测
    std::optional<Node> node(SessionId id) const;
    bool is_ancestor(SessionId ancestor, SessionId of) const;   // 含自身（of == ancestor → true）
    std::size_t size() const noexcept { return nodes_.size(); }
    std::size_t sealed_count() const noexcept { return sealed_; }

private:
    std::map<SessionId, Node> nodes_;       // id 有序；祖先判定沿 parent 指针
    std::multimap<SessionId, SessionId> children_;   // parent → children（撤回传播用）
    std::size_t sealed_ = 0;
};

}   // namespace oly::lineage
