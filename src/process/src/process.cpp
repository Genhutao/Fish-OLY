#include "oly/process/process.hpp"

#include "oly/core/hash.hpp"
#include "oly/core/ulid.hpp"
#include "oly/log/log.hpp"

#include <algorithm>

namespace oly::process {
namespace {

// 进程节点流 id：装配期生成一次并随 store 目录固定（单进程形态；跨实例用
// 不同 store_root 隔离）。这里不引入配置字段——进程流的身份由存储目录界定。
events::StreamRef make_stream(const std::filesystem::path& dir) {
    events::StreamRef s;
    s.kind = events::StreamKind::Process;
    // 目录名的哈希作流 id：同一 store_root 恒定，避免重启换 id 导致链断裂。
    const auto path = dir.string();
    const auto h = sha256(std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(path.data()), path.size()});
    s.id = std::array<std::byte, 16>{};
    std::copy_n(h.bytes.begin(), 16, s.id.begin());
    return s;
}

}   // namespace

std::vector<std::byte> encode_config_patched(const ConfigPatched& v) {
    codec::Encoder e;
    e.u64(v.revision);
    e.ulid(v.actor.bytes());
    e.text(v.scope);
    e.u32(static_cast<uint32_t>(v.keys.size()));
    for (const auto& k : v.keys) e.text(k);
    return std::move(e).take();
}

std::optional<ConfigPatched> decode_config_patched(const std::span<const std::byte> payload) {
    codec::Decoder d(payload);
    ConfigPatched out;
    out.revision = d.u64();
    const auto actor = d.ulid();
    out.actor = domain::PrincipalId::from_bytes(actor);
    out.scope = d.text();
    const auto n = d.u32();
    if (!d.ok() || n > 4096) return std::nullopt;   // 防御：键数上界，防损坏载荷爆内存
    out.keys.reserve(n);
    for (uint32_t i = 0; i < n && d.ok(); ++i) out.keys.push_back(d.text());
    if (!d.ok()) return std::nullopt;
    return out;
}

std::vector<std::byte> encode_envelope_applied(const EnvelopeApplied& v) {
    codec::Encoder e;
    e.u64(v.revision);
    e.ulid(v.actor.bytes());
    e.u64(v.digest);
    e.u32(static_cast<uint32_t>(v.keys.size()));
    for (const auto& k : v.keys) e.text(k);
    return std::move(e).take();
}

std::optional<EnvelopeApplied> decode_envelope_applied(const std::span<const std::byte> payload) {
    codec::Decoder d(payload);
    EnvelopeApplied out;
    out.revision = d.u64();
    const auto actor = d.ulid();
    out.actor = domain::PrincipalId::from_bytes(actor);
    out.digest = d.u64();
    const auto n = d.u32();
    if (!d.ok() || n > 64) return std::nullopt;   // 包络只有 8 个字段：上界远小于 config 的键数
    out.keys.reserve(n);
    for (uint32_t i = 0; i < n && d.ok(); ++i) out.keys.push_back(d.text());
    if (!d.ok()) return std::nullopt;
    return out;
}

Result<ProcessStream> ProcessStream::open(const std::filesystem::path& dir) {
    ProcessStream ps;
    ps.stream_ = make_stream(dir);
    auto s = logdb::SegmentStore::open(dir, ps.stream_, 0);
    if (!s) return unexpected(s.error());
    ps.store_ = std::make_unique<logdb::SegmentStore>(std::move(*s));
    ps.writable_ = true;
    return ps;
}

Result<ProcessStream> ProcessStream::open_read_only(const std::filesystem::path& dir) {
    ProcessStream ps;
    ps.stream_ = make_stream(dir);
    auto s = logdb::SegmentStore::open(dir, ps.stream_, 0);
    if (!s) return unexpected(s.error());
    ps.store_ = std::make_unique<logdb::SegmentStore>(std::move(*s));
    ps.writable_ = false;
    return ps;
}

Result<uint64_t> ProcessStream::append_fact(const std::string_view type,
                                            const domain::PrincipalId actor,
                                            std::vector<std::byte> payload) {
    if (!writable_ || store_ == nullptr)
        return unexpected(err("process:read-only", "process stream opened read-only"));
    std::lock_guard<std::mutex> lk(append_mu_);   // 进程级单写者短临界区

    events::EventEnvelope e;
    e.stream = stream_;
    e.seq = store_->head_seq();   // 写端游标唯一真相源；append 会校验连续
    e.tick = 0;                   // 进程流无会话拍
    e.kind = events::EventKind::Fact;
    e.command = CommandId::from_bytes(UlidFactory{}.next().bytes());
    e.actor = actor;
    e.type = std::string{type};
    e.payload_bin = std::move(payload);
    events::seal(e);

    std::vector<events::EventEnvelope> batch;
    batch.push_back(std::move(e));
    const auto seq = batch.front().seq;
    if (auto r = store_->append(batch); !r) return unexpected(r.error());
    return seq;   // store 内部 head_seq_ 已随 append 前进，本类不缓存
}

Result<uint64_t> ProcessStream::append_config_patched(const ConfigPatched& v) {
    return append_fact(kConfigPatched, v.actor, encode_config_patched(v));
}

Result<uint64_t> ProcessStream::append_envelope_applied(const EnvelopeApplied& v) {
    return append_fact(kEnvelopeApplied, v.actor, encode_envelope_applied(v));
}

Result<uint64_t> ProcessStream::append_visit_granted(const visit::GrantedFact& v) {
    return append_fact(visit::kVisitGranted, v.host, visit::encode_granted(v));
}

Result<uint64_t> ProcessStream::append_visit_returned(const visit::ReturnedFact& v) {
    return append_fact(visit::kVisitReturned, v.visitor, visit::encode_returned(v));
}

Result<uint64_t> ProcessStream::append_subscription_changed(
    const billing::SubscriptionFact& v) {
    return append_fact(billing::kSubscriptionChanged, v.actor,
                       billing::encode_subscription(v));
}

Result<std::vector<events::EventEnvelope>> ProcessStream::replay(const uint64_t since,
                                                                  const std::size_t limit) const {
    if (store_ == nullptr) return unexpected(err("process:not-open", "process stream not open"));
    std::lock_guard<std::mutex> lk(append_mu_);   // 与 append 互斥（防 index_ 并发读写）
    auto events = store_->read_range(since, limit == 0 ? 1 : limit);
    if (!events) return unexpected(events.error());
    std::vector<events::EventEnvelope> out;
    out.reserve(events->size());
    for (auto& e : *events) {
        if (e.seq < since) continue;
        out.push_back(std::move(e));
    }
    return out;
}

uint64_t ProcessStream::committed_seq() const {
    if (store_ == nullptr) return 0;
    std::lock_guard<std::mutex> lk(append_mu_);   // 与 append 互斥（committed_ 非原子）
    return store_->committed_seq().value_or(0);
}

std::optional<uint64_t> ProcessStream::durable_seq() const {
    if (store_ == nullptr) return std::nullopt;
    // 游标投影是原子的（store 单写者发布，读侧无锁）；与 append 不构成数据竞争。
    return store_->durable_seq();
}

}   // namespace oly::process
