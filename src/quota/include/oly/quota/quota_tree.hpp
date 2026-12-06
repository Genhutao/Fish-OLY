// OLY · quota —— 配额树与租约再平衡（docs/02-runtime.md）
//
// 静态不变量「Σ children ≤ self」在突发时必然欠用——
//   父的额度全部分出后，某个子突然要得多，只能干看着父池闲置（或全池满而死等）。
// P28 把不变量放宽为「granted + leased_out ≤ self_limit」：子可以在**父的未分配池**
//   里借一段有期限的额度（lease），到期自动归还；窗口边界按消费 EMA 重算权重。
//
// 一处必须写明的约束：
//   父 100 / 两子各 50 已把父的 100
//   授满，headroom = 0；再借 30 会让 granted(100) + leased_out(30) = 130 > limit(100)，
//   直接违反它自己新定义的不变量。本实现**不透支**：借入只能吃 headroom，不足即
//   拒绝（quota:no_headroom）。同结构的验收改成「父 100 / 两子各 40（headroom 20），
//   A 借 20 成功、再借 1 失败，B 的授予上限不受影响」——语义等价、数字自洽。
//   「B 仍 ≥50」的正确读法是"兄弟的授予上限不被借用动摇"，本实现满足该性质。
//
// 其余约束：
//   · 借入带 expires_at；到期（expire）自动归还，归还后 headroom 复原；
//   · 再平衡只在窗口边界发生（同一窗口内多次调用是空操作），且**不回收已消费**——
//     新 limit 一律不小于该子已消费量（否则等于把花掉的账抹了）；
//   · 取消/超时立即归还（repay），不留悬挂；
//   · 世界维度由调用方取 min(树可用, 世界预算剩余)，本模块只管树。
#pragma once

#include "oly/core/result.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace oly::quota {

using NodeId = uint64_t;

// 一条借入租约（借入方持）
struct Lease {
    uint64_t amount = 0;
    uint64_t expires_at = 0;   // 绝对时钟（调用方注入，确定性）
};

class QuotaTree {
public:
    struct View {
        uint64_t limit = 0;        // 本节点上限
        uint64_t granted = 0;      // Σ 子 limit（管理面视角）
        uint64_t consumed = 0;     // 已消费（不回退）
        uint64_t reserved = 0;     // 在途预留（结算/释放后归零）
        uint64_t leased = 0;       // 当前借入（未归还）
        uint64_t leased_out = 0;   // 借出去的额度（父侧视角）
        uint64_t headroom = 0;     // limit − granted − leased_out（可再授予/借出的余量）
        std::size_t children = 0;
        std::size_t leases = 0;    // 未到期租约条数
    };

    // 建树：set_root 必须先行；子节点的 limit 从父的 headroom 里"授予"。
    void set_root(NodeId id, uint64_t limit);
    // 父不存在 / 父余量不足 / 子已存在 → 错误（不静默覆盖）
    Result<void> add_child(NodeId parent, NodeId child, uint64_t limit);

    // 借入：只能吃父的 headroom（不透支）。ttl_ms = 0 表示不自动过期（需显式 repay）。
    Result<uint64_t> borrow(NodeId child, uint64_t amount, uint64_t now_ms, uint64_t ttl_ms);

    // 归还（取消/超时/主动还）：按租约先进先出核销；amount 超过未归还量 → 截断到实际值。
    uint64_t repay(NodeId child, uint64_t amount, uint64_t now_ms);

    // 到期归还：遍历所有租约，返回本次归还总量（每拍调用一次，幂等）
    uint64_t expire(uint64_t now_ms);

    // 消费：可用 = limit + leased − consumed − reserved；不足 → quota:exhausted
    Result<void> consume(NodeId child, uint64_t amount);

    // 预留-结算-释放（09 §3.2 的树形态；计费树按此接入网关）。
    // 与 Ledger 同语义：reserve 先在途占位；settle 多退少补（consumed 只增不减）；
    // release 原额归还。三者只在单写者域调用（计费服务用写锁串行化多分片网关）。
    Result<void> reserve(NodeId child, uint64_t amount);
    void settle(NodeId child, uint64_t reserved_amount, uint64_t actual);
    uint64_t release(NodeId child, uint64_t amount);
    uint64_t available(NodeId id) const;

    // 窗口边界再平衡：按子消费 EMA 重新切分**父的 headroom**（不抢已授予的额度，
    // 不回收已消费——新 limit 不小于 consumed）。窗口未到 → 空操作（返回 false）。
    bool rebalance(NodeId parent, uint64_t now_ms, uint64_t window_ms);

    View view(NodeId id) const;
    bool has(NodeId id) const noexcept { return nodes_.contains(id); }

private:
    struct Node {
        NodeId parent = 0;   // 0 = 根
        uint64_t limit = 0;
        uint64_t consumed = 0;
        uint64_t reserved = 0;
        uint64_t leased = 0;
        uint64_t leased_out = 0;
        double ema = 0.0;              // 消费指数移动平均（权重来源）
        uint64_t last_rebalance_ms = 0;
        std::vector<NodeId> children;  // 稳定顺序（插入序）
        std::vector<Lease> leases;     // 借入租约（FIFO 核销）
    };

    Node* find(NodeId id);
    const Node* find(NodeId id) const;

    std::map<NodeId, Node> nodes_;
    NodeId root_ = 0;
};

}   // namespace oly::quota
