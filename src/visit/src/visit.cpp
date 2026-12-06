#include "oly/visit/visit.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"

#include <algorithm>
#include <map>

namespace oly::visit {
namespace {

void put_grant(codec::Encoder& e, const Grant& g) {
    e.u64(g.fingerprint);
    e.ulid(g.session.bytes());
    e.ulid(g.visitor.bytes());
    e.ulid(g.host.bytes());
    e.u64(g.issued_ms);
    e.u64(g.expires_ms);
    e.u32(g.scene_limit);
}

Grant get_grant(codec::Decoder& d) {
    Grant g;
    g.fingerprint = d.u64();
    g.session = domain::SessionId::from_bytes(d.ulid());
    g.visitor = domain::PrincipalId::from_bytes(d.ulid());
    g.host = domain::PrincipalId::from_bytes(d.ulid());
    g.issued_ms = d.u64();
    g.expires_ms = d.u64();
    g.scene_limit = d.u32();
    return g;
}

}   // namespace

SceneSlice public_scene(const domain::Session& s, const std::size_t limit,
                        const uint64_t seed_seq) {
    SceneSlice out;
    out.session = s.id;
    out.canon = s.canon;
    // 可见表与 WS publish 同源（stream_visible 的消息形态）；不投影成员/presence/
    // 内部事实。seed_seq = 上次访问位点时只取之后的新消息（回归摘要用）。
    // 取"最近 limit 条"：先全量收集 seed 之后的可见行，再截尾窗。
    // 输入是投影数组（按 seq 升序、单写者维护），O(消息数)；limit 是上界。
    for (const auto& m : s.messages) {
        if (m.seq <= seed_seq) continue;
        out.rows.push_back(SceneSlice::Row{m.seq, m.actor, m.text});
    }
    if (out.rows.size() > limit) {
        out.rows.erase(out.rows.begin(),
                       out.rows.begin() + static_cast<std::ptrdiff_t>(out.rows.size() - limit));
    }
    codec::Encoder e;
    e.ulid(s.id.bytes());
    e.text(s.canon);
    e.u64(seed_seq);
    e.u32(static_cast<uint32_t>(out.rows.size()));
    for (const auto& r : out.rows) {
        e.u64(r.seq);
        e.ulid(r.actor.bytes());
        e.text(r.text);
    }
    const auto h = sha256(e.span());
    out.digest = static_cast<uint64_t>(h.bytes[0]) << 56 | static_cast<uint64_t>(h.bytes[1]) << 48 |
                 static_cast<uint64_t>(h.bytes[2]) << 40 | static_cast<uint64_t>(h.bytes[3]) << 32 |
                 static_cast<uint64_t>(h.bytes[4]) << 24 | static_cast<uint64_t>(h.bytes[5]) << 16 |
                 static_cast<uint64_t>(h.bytes[6]) << 8 | static_cast<uint64_t>(h.bytes[7]);
    return out;
}

uint64_t return_digest(const domain::SessionId& sid, const domain::PrincipalId& visitor,
                       const std::vector<uint64_t>& seen_seqs) {
    // 先归一化：去重 + 升序（访问顺序不影响摘要——同一段历史必须同一指纹）。
    std::vector<uint64_t> seqs = seen_seqs;
    std::sort(seqs.begin(), seqs.end());
    seqs.erase(std::unique(seqs.begin(), seqs.end()), seqs.end());
    codec::Encoder e;
    e.ulid(sid.bytes());
    e.ulid(visitor.bytes());
    e.u32(static_cast<uint32_t>(seqs.size()));
    for (const auto seq : seqs) e.u64(seq);
    const auto h = sha256(e.span());
    return static_cast<uint64_t>(h.bytes[0]) << 56 | static_cast<uint64_t>(h.bytes[1]) << 48 |
           static_cast<uint64_t>(h.bytes[2]) << 40 | static_cast<uint64_t>(h.bytes[3]) << 32 |
           static_cast<uint64_t>(h.bytes[4]) << 24 | static_cast<uint64_t>(h.bytes[5]) << 16 |
           static_cast<uint64_t>(h.bytes[6]) << 8 | static_cast<uint64_t>(h.bytes[7]);
}

std::vector<std::byte> encode_granted(const GrantedFact& v) {
    codec::Encoder e;
    e.ulid(v.session.bytes());
    e.ulid(v.visitor.bytes());
    e.ulid(v.host.bytes());
    e.u64(v.fingerprint);
    e.u64(v.issued_ms);
    e.u64(v.expires_ms);
    e.u32(v.scene_limit);
    return std::move(e).take();
}

std::optional<GrantedFact> decode_granted(const std::span<const std::byte> payload) {
    codec::Decoder d(payload);
    GrantedFact v;
    v.session = domain::SessionId::from_bytes(d.ulid());
    v.visitor = domain::PrincipalId::from_bytes(d.ulid());
    v.host = domain::PrincipalId::from_bytes(d.ulid());
    v.fingerprint = d.u64();
    v.issued_ms = d.u64();
    v.expires_ms = d.u64();
    v.scene_limit = d.u32();
    if (!d.ok()) return std::nullopt;
    return v;
}

std::vector<std::byte> encode_returned(const ReturnedFact& v) {
    codec::Encoder e;
    e.ulid(v.session.bytes());
    e.ulid(v.visitor.bytes());
    e.u64(v.digest);
    e.u64(v.rows);
    e.u64(v.returned_ms);
    return std::move(e).take();
}

std::optional<ReturnedFact> decode_returned(const std::span<const std::byte> payload) {
    codec::Decoder d(payload);
    ReturnedFact v;
    v.session = domain::SessionId::from_bytes(d.ulid());
    v.visitor = domain::PrincipalId::from_bytes(d.ulid());
    v.digest = d.u64();
    v.rows = d.u64();
    v.returned_ms = d.u64();
    if (!d.ok()) return std::nullopt;
    return v;
}

Result<void> VisitRegistry::issue(Grant g) {
    const std::scoped_lock lk(write_mu_);
    auto cur = view_.load(std::memory_order_acquire);
    if (cur != nullptr && cur->contains(g.fingerprint)) {
        return unexpected(err("visit:duplicate", "fingerprint already granted"));
    }
    if (cur != nullptr && cur->size() >= capacity_) {
        return unexpected(err("visit:table-full", "visit registry capacity reached"));
    }
    auto next = cur != nullptr ? std::make_shared<Table>(*cur) : std::make_shared<Table>();
    next->emplace(g.fingerprint, std::move(g));
    view_.store(std::move(next), std::memory_order_release);
    issued_.fetch_add(1, std::memory_order_relaxed);
    return {};
}

std::optional<Grant> VisitRegistry::resolve(const uint64_t fingerprint,
                                            const domain::SessionId& session,
                                            const uint64_t now_ms) const {
    const auto cur = view_.load(std::memory_order_acquire);
    if (cur == nullptr) return std::nullopt;
    const auto it = cur->find(fingerprint);
    if (it == cur->end() || it->second.session != session) return std::nullopt;
    if (it->second.expires_ms != 0 && now_ms >= it->second.expires_ms) return std::nullopt;
    return it->second;
}

bool VisitRegistry::revoke(const uint64_t fingerprint) {
    const std::scoped_lock lk(write_mu_);
    auto cur = view_.load(std::memory_order_acquire);
    if (cur == nullptr || !cur->contains(fingerprint)) return false;
    auto next = std::make_shared<Table>(*cur);
    next->erase(fingerprint);
    view_.store(std::move(next), std::memory_order_release);
    revoked_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

VisitRegistry::Status VisitRegistry::status(const uint64_t now_ms) const {
    Status s;
    s.issued = issued_.load(std::memory_order_relaxed);
    s.revoked = revoked_.load(std::memory_order_relaxed);
    s.capacity = capacity_;
    const auto cur = view_.load(std::memory_order_acquire);
    if (cur != nullptr) {
        for (const auto& [fp, g] : *cur) {
            (void)fp;
            if (g.expires_ms != 0 && now_ms >= g.expires_ms) ++s.expired;
            else ++s.active;
        }
    }
    return s;
}

}   // namespace oly::visit
