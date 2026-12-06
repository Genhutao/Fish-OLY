#include "oly/billing/billing.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <utility>

namespace oly::billing {
namespace {

constexpr uint64_t kMaxGrant = 1'000'000'000'000ULL;   // 与 capacity 相乘不越过 64 位

bool add_checked(const uint64_t a, const uint64_t b, uint64_t& out) {
    if (a > std::numeric_limits<uint64_t>::max() - b) return false;
    out = a + b;
    return true;
}

uint64_t headroom_of(const uint64_t sum, const uint32_t bps) {
    // 先除后乘，避免 sum*bps 中间溢出；余数项最大 bps，安全。
    return (sum / 10000) * bps + (sum % 10000) * bps / 10000;
}

uint64_t fingerprint(std::span<const std::byte> bytes) {
    const auto h = sha256(bytes);
    uint64_t v = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        v = (v << 8) | static_cast<uint64_t>(h.bytes[i]);
    }
    return v;
}

void encode_assignment(codec::Encoder& e, const Assignment& a) {
    e.ulid(a.payer.bytes());
    e.ulid(a.member.bytes());
    e.text(a.tier_id);
    e.u64(a.grant);
    e.u64(a.revision);
    e.u64(a.changed_ms);
}

bool same_member(const Assignment& a, const domain::PrincipalId& member) {
    return a.member == member;
}

}   // namespace

Result<TierCatalog> TierCatalog::create(std::vector<Tier> tiers) {
    std::sort(tiers.begin(), tiers.end(),
              [](const Tier& a, const Tier& b) { return a.id < b.id; });
    for (std::size_t i = 0; i < tiers.size(); ++i) {
        if (tiers[i].id.empty()) return unexpected(err("billing:tier-id", "empty tier id"));
        if (i != 0 && tiers[i].id == tiers[i - 1].id) {
            return unexpected(err("billing:tier-duplicate", "duplicate tier id"));
        }
        if (tiers[i].grant == 0 || tiers[i].grant > kMaxGrant) {
            return unexpected(err("billing:tier-grant", "tier grant out of range"));
        }
        if (tiers[i].period_ms == 0) {
            return unexpected(err("billing:tier-period", "tier period must be > 0"));
        }
    }
    return TierCatalog(std::move(tiers));
}

const Tier* TierCatalog::find(const std::string_view id) const noexcept {
    const auto it = std::lower_bound(
        tiers_.begin(), tiers_.end(), id,
        [](const Tier& t, const std::string_view key) { return t.id < key; });
    if (it == tiers_.end() || it->id != id) return nullptr;
    return &*it;
}

std::vector<std::byte> encode_subscription(const SubscriptionFact& v) {
    codec::Encoder e;
    e.u64(v.revision);
    e.u64(v.changed_ms);
    e.u64(v.digest);
    e.ulid(v.payer.bytes());
    e.ulid(v.member.bytes());
    e.ulid(v.actor.bytes());
    e.text(v.tier_id);
    e.u64(v.grant);
    return std::move(e).take();
}

std::optional<SubscriptionFact> decode_subscription(const std::span<const std::byte> payload) {
    codec::Decoder d(payload);
    SubscriptionFact v;
    v.revision = d.u64();
    v.changed_ms = d.u64();
    v.digest = d.u64();
    v.payer = domain::PrincipalId::from_bytes(d.ulid());
    v.member = domain::PrincipalId::from_bytes(d.ulid());
    v.actor = domain::PrincipalId::from_bytes(d.ulid());
    v.tier_id = d.text();
    v.grant = d.u64();
    if (!d.ok()) return std::nullopt;
    return v;
}

Result<std::unique_ptr<Service>> Service::create(TierCatalog catalog, const Options opts) {
    if (opts.capacity == 0) return unexpected(err("billing:capacity", "capacity must be > 0"));
    if (opts.headroom_bps > 10000) {
        return unexpected(err("billing:headroom", "headroom_bps must be <= 10000"));
    }
    return std::unique_ptr<Service>(new Service(std::move(catalog), opts));
}

Service::Service(TierCatalog catalog, const Options opts)
    : catalog_(std::move(catalog)), opts_(opts) {
    // 空册也有确定的 revision=0 指纹——重放空进程流与"从未订阅"必须同果。
    codec::Encoder e;
    e.u64(0);
    e.u32(0);
    auto snap = std::make_shared<Snapshot>();
    snap->digest = fingerprint(e.span());
    view_.store(std::shared_ptr<const Snapshot>(std::move(snap)), std::memory_order_release);
}

Result<std::shared_ptr<const Service::Snapshot>> Service::build_snapshot(
    const std::vector<Assignment>& next, SubscriptionFact& f) {
    auto snap = std::make_shared<Snapshot>();
    snap->assignments = next;
    std::sort(snap->assignments.begin(), snap->assignments.end(),
              [](const Assignment& a, const Assignment& b) { return a.member < b.member; });

    // 键碰撞在换手前拒绝：64 位键撞了却合并两个主体，是"看起来能跑"的越权。
    for (std::size_t i = 1; i < snap->assignments.size(); ++i) {
        if (snap->assignments[i - 1].member.key() == snap->assignments[i].member.key()) {
            return unexpected(err("billing:key-collision", "principal key collision"));
        }
    }

    std::map<domain::PrincipalId, uint64_t> payer_sum;
    for (const auto& a : snap->assignments) {
        const auto [it, inserted] = payer_sum.emplace(a.payer, 0);
        if (!add_checked(it->second, a.grant, it->second)) {
            return unexpected(err("billing:overflow", "payer grant sum overflow"));
        }
        (void)inserted;
    }

    uint64_t root_sum = 0;
    for (const auto& [payer, sum] : payer_sum) {
        uint64_t limit = 0;
        if (!add_checked(sum, headroom_of(sum, opts_.headroom_bps), limit)) {
            return unexpected(err("billing:overflow", "payer limit overflow"));
        }
        if (!add_checked(root_sum, limit, root_sum)) {
            return unexpected(err("billing:overflow", "root grant sum overflow"));
        }
        payer_sum[payer] = limit;   // 改成含 headroom 的父限额
    }
    uint64_t root_limit = 0;
    if (!add_checked(root_sum, headroom_of(root_sum, opts_.headroom_bps), root_limit)) {
        return unexpected(err("billing:overflow", "root limit overflow"));
    }

    quota::QuotaTree next_tree;
    next_tree.set_root(0, root_limit);
    std::map<domain::PrincipalId, quota::NodeId> payer_node;
    quota::NodeId next_id = 1;
    for (const auto& [payer, limit] : payer_sum) {
        const auto node = next_id++;
        if (auto r = next_tree.add_child(0, node, limit); !r) return unexpected(r.error());
        payer_node.emplace(payer, node);
    }

    const auto old = view();
    for (const auto& a : snap->assignments) {
        const auto node = next_id++;
        if (auto r = next_tree.add_child(payer_node.at(a.payer), node, a.grant); !r) {
            return unexpected(r.error());
        }
        // 换档/重放不得抹掉已消费与在途预留；新额度装不下就整体拒绝。
        SeatSlot slot;
        slot.key = a.member.key();
        slot.limit = a.grant;
        const auto prev = old->slot_of_member.find(a.member);
        if (prev != old->slot_of_member.end()) {
            const auto& old_slot = old->slots[prev->second];
            const auto used = old_slot.consumed->load(std::memory_order_relaxed);
            const auto held = old_slot.committed->load(std::memory_order_relaxed);
            if (a.grant < used || a.grant < held) {
                return unexpected(err("billing:downgrade-below-used",
                                      "new grant below consumed+reserved"));
            }
            slot.consumed->store(used, std::memory_order_relaxed);
            slot.committed->store(held, std::memory_order_relaxed);
        }
        const auto idx = snap->slots.size();
        snap->slots.push_back(std::move(slot));
        snap->slot_of_key.emplace(snap->slots[idx].key, idx);
        snap->slot_of_member.emplace(a.member, idx);
    }

    codec::Encoder e;
    e.u64(f.revision);
    e.u32(static_cast<uint32_t>(snap->assignments.size()));
    for (const auto& a : snap->assignments) encode_assignment(e, a);
    const auto digest = fingerprint(e.span());
    if (f.digest != 0 && f.digest != digest) {
        return unexpected(err("billing:digest-mismatch", "replayed ledger digest differs"));
    }
    f.digest = digest;
    snap->tree = next_tree;
    snap->revision = f.revision;
    snap->digest = digest;
    return std::shared_ptr<const Snapshot>(std::move(snap));
}

// 把一条事实应用到给定的账册副本（订阅/撤销共用；重放走同一路径）。
Result<std::vector<Assignment>> apply_fact(const std::vector<Assignment>& cur,
                                           const SubscriptionFact& f, const Tier* tier,
                                           const std::size_t capacity) {
    auto next = cur;
    std::erase_if(next, [&](const Assignment& a) { return same_member(a, f.member); });
    if (!f.tier_id.empty()) {
        if (tier == nullptr) {
            return unexpected(err("billing:unknown-tier", "tier id not in catalog"));
        }
        next.push_back(Assignment{f.payer, f.member, f.tier_id, f.grant, f.revision,
                                  f.changed_ms});
    }
    if (next.size() > capacity) {
        return unexpected(err("billing:table-full", "assignment set exceeds capacity"));
    }
    return next;
}

Result<SubscriptionFact> Service::subscribe(const domain::PrincipalId payer,
                                            const domain::PrincipalId member,
                                            const std::string_view tier_id,
                                            const domain::PrincipalId actor,
                                            const uint64_t now_ms, const FactSink& sink) {
    if (payer.is_nil() || member.is_nil() || actor.is_nil()) {
        return unexpected(err("billing:validation", "payer/member/actor required"));
    }
    const auto* tier = catalog_.find(tier_id);
    if (tier == nullptr) return unexpected(err("billing:unknown-tier", "tier id not in catalog"));
    if (!sink) return unexpected(err("billing:no-sink", "fact sink required"));
    std::lock_guard lk(write_mu_);
    const auto cur = view();
    if (cur->assignments.size() >= opts_.capacity &&
        std::none_of(cur->assignments.begin(), cur->assignments.end(),
                     [&](const Assignment& a) { return same_member(a, member); })) {
        return unexpected(err("billing:table-full", "subscription table full"));
    }
    SubscriptionFact f;
    f.revision = cur->revision + 1;
    f.changed_ms = now_ms;
    f.payer = payer;
    f.member = member;
    f.actor = actor;
    f.tier_id = std::string(tier_id);
    f.grant = tier->grant;
    auto next = apply_fact(cur->assignments, f, tier, opts_.capacity);
    if (!next) return unexpected(next.error());
    auto staged = build_snapshot(*next, f);
    if (!staged) return unexpected(staged.error());
    // 先落事实后换手：事实失败时内存保持原状（重启不会丢掉"成功的订阅"）。
    if (auto r = sink(f); !r) return unexpected(r.error());
    view_.store(*staged, std::memory_order_release);
    return f;
}

Result<SubscriptionFact> Service::revoke(const domain::PrincipalId member,
                                         const domain::PrincipalId actor,
                                         const uint64_t now_ms, const FactSink& sink) {
    if (member.is_nil() || actor.is_nil()) {
        return unexpected(err("billing:validation", "member/actor required"));
    }
    if (!sink) return unexpected(err("billing:no-sink", "fact sink required"));
    std::lock_guard lk(write_mu_);
    const auto cur = view();
    if (std::none_of(cur->assignments.begin(), cur->assignments.end(),
                     [&](const Assignment& a) { return same_member(a, member); })) {
        return unexpected(err("billing:no-subscription", "member has no subscription"));
    }
    SubscriptionFact f;
    f.revision = cur->revision + 1;
    f.changed_ms = now_ms;
    f.payer = cur->assignments.front().payer;   // 仅占位；撤销事实只用 member 定位
    for (const auto& a : cur->assignments) {
        if (same_member(a, member)) {
            f.payer = a.payer;
            break;
        }
    }
    f.member = member;
    f.actor = actor;
    auto next = apply_fact(cur->assignments, f, nullptr, opts_.capacity);
    if (!next) return unexpected(next.error());
    auto staged = build_snapshot(*next, f);
    if (!staged) return unexpected(staged.error());
    if (auto r = sink(f); !r) return unexpected(r.error());
    view_.store(*staged, std::memory_order_release);
    return f;
}

Result<void> Service::replay_apply(const SubscriptionFact& f) {
    std::lock_guard lk(write_mu_);
    const auto cur = view();
    if (f.revision != cur->revision + 1) {
        return unexpected(err("billing:revision", "non-consecutive subscription revision"));
    }
    const Tier* tier = nullptr;
    if (!f.tier_id.empty()) {
        tier = catalog_.find(f.tier_id);
        if (tier == nullptr) {
            return unexpected(err("billing:unknown-tier", "tier id not in catalog"));
        }
        if (tier->grant != f.grant) {
            return unexpected(err("billing:grant-mismatch", "fact grant differs from catalog"));
        }
    }
    auto next = apply_fact(cur->assignments, f, tier, opts_.capacity);
    if (!next) return unexpected(next.error());
    SubscriptionFact staged_fact = f;
    auto staged = build_snapshot(*next, staged_fact);
    if (!staged) return unexpected(staged.error());
    view_.store(*staged, std::memory_order_release);
    return {};
}

std::optional<SeatView> Service::seat(const domain::PrincipalId member) const {
    const auto snap = view();
    const auto it = snap->slot_of_member.find(member);
    if (it == snap->slot_of_member.end()) return std::nullopt;
    const auto& a = snap->assignments[it->second];
    const auto& slot = snap->slots[it->second];
    SeatView out;
    out.payer = a.payer;
    out.member = a.member;
    out.tier_id = a.tier_id;
    out.key = a.member.key();
    out.quota.limit = slot.limit;
    const auto committed = slot.committed->load(std::memory_order_acquire);
    out.quota.consumed = slot.consumed->load(std::memory_order_acquire);
    out.quota.reserved = committed > out.quota.consumed ? committed - out.quota.consumed : 0;
    out.quota.headroom = 0;   // 席位层没有未授余量；headroom 在父节点
    return out;
}

std::optional<SeatView> Service::seat_by_key(const uint64_t key) const {
    const auto snap = view();
    const auto it = snap->slot_of_key.find(key);
    if (it == snap->slot_of_key.end()) return std::nullopt;
    return seat(snap->assignments[it->second].member);
}

Status Service::status() const {
    const auto snap = view();
    Status out;
    out.revision = snap->revision;
    out.digest = snap->digest;
    out.seats = snap->assignments.size();
    out.capacity = opts_.capacity;
    std::map<domain::PrincipalId, uint64_t> payers;
    for (const auto& a : snap->assignments) {
        payers.emplace(a.payer, 0);
        out.granted += a.grant;
    }
    for (const auto& slot : snap->slots) {
        const auto committed = slot.committed->load(std::memory_order_acquire);
        out.reserved += committed - std::min(committed,
                                             slot.consumed->load(std::memory_order_acquire));
        out.consumed += std::min(committed, slot.consumed->load(std::memory_order_acquire));
    }
    out.payers = payers.size();
    return out;
}

uint64_t Service::digest() const { return view()->digest; }
uint64_t Service::revision() const { return view()->revision; }

namespace {

// 单原子 committed 上做有界加法：limit − consumed − in-flight 的硬闸只在这里。
bool take(std::atomic<uint64_t>& committed, const uint64_t limit, const uint64_t want) {
    auto cur = committed.load(std::memory_order_acquire);
    for (;;) {
        if (cur > limit || limit - cur < want) return false;
        if (committed.compare_exchange_weak(cur, cur + want, std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
            return true;
        }
    }
}

void give_back(std::atomic<uint64_t>& committed, const uint64_t want) {
    auto cur = committed.load(std::memory_order_acquire);
    for (;;) {
        const uint64_t back = std::min(cur, want);
        if (back == 0 ||
            committed.compare_exchange_weak(cur, cur - back, std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
            return;
        }
    }
}

}   // namespace

quota::GrantVerdict Service::reserve(const uint64_t principal_key, const uint64_t want) {
    quota::GrantVerdict out;
    if (want == 0) return out;
    const auto snap = view();
    const auto it = snap->slot_of_key.find(principal_key);
    if (it == snap->slot_of_key.end()) return out;   // 无订阅 = Bypass
    const auto& slot = snap->slots[it->second];
    if (!take(*slot.committed, slot.limit, want)) {
        out.code = quota::GrantVerdict::Code::Exhausted;
        return out;
    }
    out.code = quota::GrantVerdict::Code::Ok;
    out.granted = want;
    return out;
}

void Service::settle(const uint64_t principal_key, const uint64_t reserved,
                     const uint64_t actual) {
    if (reserved == 0 && actual == 0) return;
    const auto snap = view();
    const auto it = snap->slot_of_key.find(principal_key);
    if (it == snap->slot_of_key.end()) return;
    const auto& slot = snap->slots[it->second];
    // 预留已在 committed 里：实际少了就退回差额；多了在余量内补占。
    if (actual < reserved) {
        give_back(*slot.committed, reserved - actual);
    } else if (actual > reserved) {
        // 少补在余量内补占；补不下就只按已占部分记账，绝不把账本推到负余量。
        (void)take(*slot.committed, slot.limit, actual - reserved);
    }
    // consumed 只记账不设闸；用 CAS 钳在 limit 内，避免无界回绕。
    auto used = slot.consumed->load(std::memory_order_acquire);
    for (;;) {
        const uint64_t add = std::min(actual, slot.limit > used ? slot.limit - used : 0);
        if (add == 0 ||
            slot.consumed->compare_exchange_weak(used, used + add, std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
            return;
        }
    }
}

void Service::release(const uint64_t principal_key, const uint64_t want) {
    if (want == 0) return;
    const auto snap = view();
    const auto it = snap->slot_of_key.find(principal_key);
    if (it == snap->slot_of_key.end()) return;
    give_back(*snap->slots[it->second].committed, want);
}

}   // namespace oly::billing
