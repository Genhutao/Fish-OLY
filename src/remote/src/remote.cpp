#include "oly/remote/remote.hpp"

#include "oly/log/log.hpp"

#include <algorithm>
#include <cstring>
#include <deque>

namespace oly::remote {
namespace {

// 递推到 2 的幂并取出掩码（构造期算一次，热路径只用 mask）。
std::size_t mask_of(const std::size_t n) noexcept {
    std::size_t c = 6;   // 最小 64 槽
    while (c < n) c <<= 1;
    return c - 1;
}

}   // namespace

// ── Registry ────────────────────────────────────────────────────────────
Registry::Registry() : table_(std::make_shared<const Table>()) {}

void Registry::bind(std::string client_id, std::shared_ptr<Outbox> box, const Caps caps) {
    if (client_id.empty()) return;
    // 换表：CAS 循环。并发 bind 不丢更新——每次重试都从**当前**快照重放本次改动，
    // 因此最终表等价于所有成功改动的一个串行化。表是连接数级的，复制可忽略。
    // 读侧单次 load 即得整份一致版本（不会"拿到 outbox 但能力是旧声明"）。
    for (;;) {
        auto cur = table_.load(std::memory_order_acquire);
        auto next = std::make_shared<Table>(*cur);
        // 关键：insert_or_assign 的两个实参必须每轮重试都从**原值**复制。
        // 若在循环内 move，首次 CAS 失败后 client_id/box 已空，重试会插入空 key
        // 与空 outbox（并发 bind 时才触发，单测难复现）。
        next->clients.insert_or_assign(client_id, std::make_pair(box, caps));
        auto expected = cur;
        if (table_.compare_exchange_strong(expected, std::move(next), std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
            return;
        }
    }
}

void Registry::unbind(const std::string_view client_id) {
    const std::string key{client_id};
    for (;;) {
        auto cur = table_.load(std::memory_order_acquire);
        if (cur->clients.find(key) == cur->clients.end()) return;   // 已不在表中
        auto next = std::make_shared<Table>(*cur);
        next->clients.erase(key);
        auto expected = cur;
        if (table_.compare_exchange_strong(expected, std::move(next), std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
            return;
        }
    }
}

std::shared_ptr<Outbox> Registry::find(const std::string_view client_id) const {
    const auto t = snapshot();
    const auto it = t->clients.find(client_id);
    if (it == t->clients.end()) return nullptr;
    return it->second.first;
}

std::optional<Caps> Registry::caps_of(const std::string_view client_id) const {
    const auto t = snapshot();
    const auto it = t->clients.find(client_id);
    if (it == t->clients.end()) return std::nullopt;
    return it->second.second;
}

std::size_t Registry::client_count() const {
    return snapshot()->clients.size();
}

// ── Broker ──────────────────────────────────────────────────────────────
Broker::Broker(Registry& reg, const std::size_t slots)
    : reg_(reg), mask_(mask_of(slots)), slots_(mask_ + 1) {}

Broker::Open Broker::open(const uint64_t ref, Route route, std::string model_id,
                          std::string prompt, const uint32_t max_tokens,
                          const uint64_t deadline_ms, const uint64_t now_ms) {
    // ── 坏请求先拒（不占任何资源，也不产生 pending 表条目）──────────────
    if (route.client_id.empty() || prompt.empty()) {
        ++c_.rejected_bad_request;
        return Open::BadRequest;
    }
    const auto box = reg_.find(route.client_id);
    if (box == nullptr) {
        ++c_.rejected_no_client;
        OLY_LOG_DEBUG(remote, "byom reject kind=no_client ref={} client={}", ref,
                      route.client_id);
        return Open::NoClient;
    }
    if (pending_.size() >= slots_.size()) {
        ++c_.rejected_full;
        return Open::MailboxFull;
    }

    // ── 投递转发包（客户端拉取太慢 → 拒，不无界堆积）───────────────────
    Outbound out;
    out.request_ref = ref;
    out.protocol = kProtocol;
    out.client_id = route.client_id;
    out.model_id = std::move(model_id);
    out.prompt = std::move(prompt);
    out.max_tokens = max_tokens;
    out.deadline_ms = deadline_ms;
    if (!box->try_push(std::move(out))) {
        ++c_.rejected_outbox_full;
        OLY_LOG_WARN_RATE(31, 4, remote, "byom reject kind=outbox_full client={} depth={}",
                          route.client_id, box->size_approx());
        return Open::OutboxFull;
    }

    // ── 定槽：先清再装（清 claimed 在前，装 meta 在后；deliver 侧有 CAS 后复核）──
    auto& slot = slots_[ref & mask_];
    slot.claimed.store(0, std::memory_order_release);
    slot.reply.store(nullptr, std::memory_order_release);
    slot.meta.store(std::make_shared<const Meta>(Meta{ref, route.client_id}),
                    std::memory_order_release);

    pending_.emplace(ref, Pending{std::move(route), deadline_ms, now_ms});
    fifo_.push_back(ref);
    deadlines_.emplace(deadline_ms, ref);
    ++c_.opened;
    OLY_LOG_DEBUG(remote, "byom open ref={} client={} deadline={} pending={}", ref,
                  pending_[ref].route.client_id, deadline_ms, pending_.size());
    return Open::Ok;
}

Broker::Deliver Broker::deliver(const uint64_t ref, const std::string_view client_id, Reply r) {
    auto& slot = slots_[ref & mask_];

    // ① 身份核对（未取到或 ref 不符 = 槽已被回收 → Stale，正常竞态）
    auto meta = slot.meta.load(std::memory_order_acquire);
    if (meta == nullptr || meta->ref != ref) {
        ++c_.stale;
        return Deliver::Stale;
    }
    // ② 归属核对：另一客户端实例不得代答（越权，单独计数）
    if (meta->client_id != client_id) {
        ++c_.wrong_client;
        OLY_LOG_WARN_RATE(32, 4, remote, "byom reply kind=wrong_client ref={} expect={} got={}",
                          ref, meta->client_id, client_id);
        return Deliver::WrongClient;
    }
    // ③ 体积上限：text 与 error 都来自对方，合计受限（不能只防 text 不防 error）
    if (r.text.size() > kMaxReplyBytes ||
        r.error.size() > kMaxReplyBytes - r.text.size()) {
        ++c_.reply_too_large;
        return Deliver::TooLarge;
    }
    // ④ 认领（CAS）：恰一次
    uint64_t expect = 0;
    if (!slot.claimed.compare_exchange_strong(expect, ref, std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
        ++c_.duplicate;
        return Deliver::Duplicate;
    }
    // ⑤ CAS 后复核：槽可能在 ① 与 ④ 之间被回收并装入了新请求（新 ref）。
    //    此时认领落到了别人的槽上——撤销并当 Stale（纯竞态，非越权）。
    const auto after = slot.meta.load(std::memory_order_acquire);
    if (after == nullptr || after->ref != ref) {
        slot.claimed.store(0, std::memory_order_release);
        ++c_.stale;
        return Deliver::Stale;
    }
    slot.reply.store(std::make_shared<const Reply>(std::move(r)), std::memory_order_release);
    ++c_.replied;
    return Deliver::Accepted;
}

std::optional<Broker::Settled> Broker::poll(const uint64_t now_ms) {
    // ① 超时先收（deadline 索引有序 → 只看队头，不扫全表）
    while (!deadlines_.empty() && deadlines_.begin()->first <= now_ms) {
        const uint64_t ref = deadlines_.begin()->second;
        deadlines_.erase(deadlines_.begin());
        const auto it = pending_.find(ref);
        if (it == pending_.end()) continue;   // 已被完成路径结算（惰性删除）

        Settled s;
        s.ref = ref;
        s.route = std::move(it->second.route);
        s.timed_out = true;
        s.waited_ms = now_ms >= it->second.opened_ms ? now_ms - it->second.opened_ms : 0;
        clear_slot(ref);
        pending_.erase(it);
        ++c_.timed_out;
        ++c_.settled;
        OLY_LOG_WARN(remote, "byom timeout ref={} client={} waited_ms={}", ref, s.route.client_id,
                     s.waited_ms);
        return s;
    }

    // ② 到货领取：FIFO 从头扫，遇空即停（同客户端在途数很小，均摊 O(1)）。
    //    惰性删除：已结算的 ref 仍留在 fifo_，扫到即跳过——超时从中间结算后
    //    不必做 O(n) 的随机删除。
    while (!fifo_.empty()) {
        const uint64_t ref = fifo_.front();
        const auto it = pending_.find(ref);
        if (it == pending_.end()) {
            fifo_.pop_front();   // 已结算（超时路径），惰性清掉
            continue;
        }
        auto payload = slots_[ref & mask_].reply.load(std::memory_order_acquire);
        if (payload == nullptr) break;   // 队头未到货：保持 FIFO，不插队

        Settled s;
        s.ref = ref;
        s.route = std::move(it->second.route);
        s.timed_out = false;
        s.reply = *payload;
        s.waited_ms = now_ms >= it->second.opened_ms ? now_ms - it->second.opened_ms : 0;
        // 从 deadline 索引摘除（同 ref 的唯一条目）
        const auto range = deadlines_.equal_range(it->second.deadline_ms);
        for (auto d = range.first; d != range.second; ++d) {
            if (d->second == ref) {
                deadlines_.erase(d);
                break;
            }
        }
        clear_slot(ref);
        pending_.erase(it);
        fifo_.pop_front();
        ++c_.settled;
        return s;
    }
    return std::nullopt;
}

void Broker::clear_slot(const uint64_t ref) {
    auto& slot = slots_[ref & mask_];
    slot.meta.store(nullptr, std::memory_order_release);
    slot.reply.store(nullptr, std::memory_order_release);
    slot.claimed.store(0, std::memory_order_release);
}

std::vector<Outbound> Broker::take_outbound(const std::string_view client_id,
                                            const std::size_t max) {
    std::vector<Outbound> out;
    const auto box = reg_.find(client_id);
    if (box == nullptr) return out;
    const std::size_t batch = max == 0 ? kOutboxCapacity : max;
    out.reserve(std::min(batch, kOutboxCapacity));
    while (out.size() < batch) {
        auto item = box->try_pop();
        if (!item.has_value()) break;
        out.push_back(std::move(*item));
    }
    return out;
}

}   // namespace oly::remote
