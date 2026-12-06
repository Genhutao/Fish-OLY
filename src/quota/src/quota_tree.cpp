#include "oly/quota/quota_tree.hpp"

#include "oly/core/error.hpp"
#include "oly/log/log.hpp"

#include <algorithm>

namespace oly::quota {

void QuotaTree::set_root(const NodeId id, const uint64_t limit) {
    Node n;
    n.limit = limit;
    nodes_[id] = std::move(n);
    root_ = id;
}

QuotaTree::Node* QuotaTree::find(const NodeId id) {
    const auto it = nodes_.find(id);
    return it == nodes_.end() ? nullptr : &it->second;
}

const QuotaTree::Node* QuotaTree::find(const NodeId id) const {
    const auto it = nodes_.find(id);
    return it == nodes_.end() ? nullptr : &it->second;
}

Result<void> QuotaTree::add_child(const NodeId parent, const NodeId child, const uint64_t limit) {
    auto* p = find(parent);
    if (p == nullptr) return unexpected(err("quota:no_parent", "parent node missing"));
    if (nodes_.contains(child)) return unexpected(err("quota:duplicate", "child already exists"));
    // 授予必须来自父的余量：granted + leased_out + limit ≤ parent.limit
    uint64_t granted = 0;
    for (const auto c : p->children) granted += nodes_[c].limit;
    if (granted + p->leased_out + limit > p->limit) {
        return unexpected(err("quota:no_headroom", "parent headroom insufficient"));
    }
    Node n;
    n.parent = parent;
    n.limit = limit;
    nodes_[child] = std::move(n);
    p->children.push_back(child);
    return {};
}

Result<uint64_t> QuotaTree::borrow(const NodeId child, const uint64_t amount,
                                   const uint64_t now_ms, const uint64_t ttl_ms) {
    auto* c = find(child);
    if (c == nullptr) return unexpected(err("quota:no_node", "child missing"));
    if (amount == 0) return unexpected(err("quota:validation", "borrow amount must be > 0"));
    auto* p = find(c->parent);
    if (p == nullptr) return unexpected(err("quota:no_parent", "parent missing"));

    uint64_t granted = 0;
    for (const auto s : p->children) granted += nodes_[s].limit;
    const uint64_t headroom = p->limit > granted + p->leased_out
                                  ? p->limit - granted - p->leased_out
                                  : 0;
    if (headroom < amount) {
        return unexpected(err("quota:no_headroom", "parent has no headroom to lend"));
    }
    p->leased_out += amount;
    c->leased += amount;
    c->leases.push_back(Lease{amount, ttl_ms == 0 ? 0 : now_ms + ttl_ms});
    OLY_LOG_DEBUG(quota, "quota borrow child={} amount={} headroom_left={}", child, amount,
                  headroom - amount);
    return amount;
}

uint64_t QuotaTree::repay(const NodeId child, const uint64_t amount, const uint64_t /*now_ms*/) {
    auto* c = find(child);
    if (c == nullptr || amount == 0) return 0;
    uint64_t left = std::min(amount, c->leased);
    const uint64_t repaid = left;
    // FIFO 核销：先还最早的租约（最该到期的先结清）
    while (left > 0 && !c->leases.empty()) {
        auto& l = c->leases.front();
        const uint64_t take = std::min(left, l.amount);
        l.amount -= take;
        left -= take;
        if (l.amount == 0) c->leases.erase(c->leases.begin());
    }
    c->leased -= repaid;
    if (auto* p = find(c->parent); p != nullptr && p->leased_out >= repaid) {
        p->leased_out -= repaid;
    }
    if (repaid != 0) OLY_LOG_DEBUG(quota, "quota repay child={} amount={}", child, repaid);
    return repaid;
}

uint64_t QuotaTree::expire(const uint64_t now_ms) {
    uint64_t total = 0;
    for (auto& [id, node] : nodes_) {
        if (node.leases.empty()) continue;
        uint64_t back = 0;
        std::erase_if(node.leases, [&](const Lease& l) {
            // expires_at == 0 = 不过期（显式 repay 才归还）
            if (l.expires_at == 0 || now_ms < l.expires_at) return false;
            back += l.amount;
            return true;
        });
        if (back == 0) continue;
        node.leased -= std::min(back, node.leased);
        if (auto* p = find(node.parent); p != nullptr) {
            p->leased_out -= std::min(back, p->leased_out);
        }
        total += back;
    }
    if (total != 0) OLY_LOG_DEBUG(quota, "quota expire returned={}", total);
    return total;
}

Result<void> QuotaTree::consume(const NodeId child, const uint64_t amount) {
    auto* c = find(child);
    if (c == nullptr) return unexpected(err("quota:no_node", "node missing"));
    const uint64_t avail = available(child);
    if (amount > avail) return unexpected(err("quota:exhausted", "quota exhausted"));
    c->consumed += amount;
    // 消费 EMA（0.9/0.1）：权重来源，只进不退——不回收已消费
    c->ema = 0.9 * c->ema + 0.1 * static_cast<double>(amount);
    return {};
}

Result<void> QuotaTree::reserve(const NodeId child, const uint64_t amount) {
    auto* c = find(child);
    if (c == nullptr) return unexpected(err("quota:no_node", "node missing"));
    if (amount > available(child)) {
        return unexpected(err("quota:exhausted", "quota exhausted by in-flight reserve"));
    }
    c->reserved += amount;
    return {};
}

void QuotaTree::settle(const NodeId child, const uint64_t reserved_amount,
                       const uint64_t actual) {
    auto* c = find(child);
    if (c == nullptr) return;
    const uint64_t released = std::min(reserved_amount, c->reserved);
    c->reserved -= released;
    // 真实用量可能小于预留（多退）也可能略大（少补）。consumed 单调不回退，
    // 超发按上限截断——不能凭一次结算把已授权限额抹掉。
    const uint64_t total = c->limit + c->leased;
    const uint64_t room = total > c->consumed ? total - c->consumed : 0;
    const uint64_t use = std::min(actual, room);
    c->consumed += use;
}

uint64_t QuotaTree::release(const NodeId child, const uint64_t amount) {
    auto* c = find(child);
    if (c == nullptr) return 0;
    const uint64_t back = std::min(amount, c->reserved);
    c->reserved -= back;
    return back;
}

uint64_t QuotaTree::available(const NodeId id) const {
    const auto* c = find(id);
    if (c == nullptr) return 0;
    const uint64_t total = c->limit + c->leased;
    // 先减后比，避免 consumed + reserved 在 64 位上回绕成"还有额度"。
    if (c->consumed > total || c->reserved > total - c->consumed) return 0;
    return total - c->consumed - c->reserved;
}

bool QuotaTree::rebalance(const NodeId parent, const uint64_t now_ms, const uint64_t window_ms) {
    auto* p = find(parent);
    if (p == nullptr || p->children.empty()) return false;
    if (window_ms != 0 && p->last_rebalance_ms != 0 && now_ms - p->last_rebalance_ms < window_ms) {
        return false;   // 窗口未到：空操作（同一窗口内多次调用不改任何额度）
    }
    p->last_rebalance_ms = now_ms;

    // 可再分配的总量 = limit − leased_out（借出去的不能当成自己的）
    // 但已授予的部分保持不动（"不抢已授予"）——再平衡只在**未授予余量**上按 EMA 倾斜。
    uint64_t granted = 0;
    for (const auto c : p->children) granted += nodes_[c].limit;
    const uint64_t pool = p->limit > granted + p->leased_out
                              ? p->limit - granted - p->leased_out
                              : 0;
    if (pool == 0) return false;

    double sum_ema = 0.0;
    for (const auto c : p->children) sum_ema += nodes_[c].ema;
    if (sum_ema <= 0.0) {
        // 无消费历史：均分（余数给插入序靠前者，确定性）
        const uint64_t each = pool / p->children.size();
        const uint64_t rest = pool % p->children.size();
        for (std::size_t i = 0; i < p->children.size(); ++i) {
            nodes_[p->children[i]].limit += each + (i < rest ? 1 : 0);
        }
        return true;
    }
    uint64_t assigned = 0;
    for (std::size_t i = 0; i < p->children.size(); ++i) {
        const auto c = p->children[i];
        uint64_t add = static_cast<uint64_t>(static_cast<double>(pool) * (nodes_[c].ema / sum_ema));
        if (i + 1 == p->children.size()) add = pool - assigned;   // 尾差归最后（不丢额度）
        nodes_[c].limit += add;
        assigned += add;
    }
    OLY_LOG_DEBUG(quota, "quota rebalance parent={} pool={} children={}", parent, pool,
                  p->children.size());
    return true;
}

QuotaTree::View QuotaTree::view(const NodeId id) const {
    View v;
    const auto* n = find(id);
    if (n == nullptr) return v;
    v.limit = n->limit;
    v.consumed = n->consumed;
    v.reserved = n->reserved;
    v.leased = n->leased;
    v.leased_out = n->leased_out;
    v.children = n->children.size();
    v.leases = n->leases.size();
    for (const auto c : n->children) v.granted += nodes_.at(c).limit;
    v.headroom = n->limit > v.granted + n->leased_out ? n->limit - v.granted - n->leased_out : 0;
    return v;
}

}   // namespace oly::quota
