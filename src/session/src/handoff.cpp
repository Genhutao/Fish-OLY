#include "oly/session/handoff.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"
#include "oly/events/envelope.hpp"
#include "oly/session/migration.hpp"

#include <bit>
#include <cstddef>
#include <string>

namespace oly::session::handoff {

namespace {

// v2 后缀 magic（固定标签）；与 version 一起标识格式版本。
constexpr uint32_t kSuffixMagic = 0x4F4C5948u;

void put_cmd(codec::Encoder& e, const Command& c) {
    e.ulid(c.id.bytes());
    e.ulid(c.actor.bytes());
    e.ulid(c.on_behalf_of.bytes());
    e.u8(static_cast<uint8_t>(c.action));
    e.u64(c.tick);
    e.text(c.text);
    e.u64(c.read_seq);
    e.u64(c.from_seq);
    e.bytes(c.config_patch);
    e.text(c.director_kind);
    e.content(c.memory_review.target.bytes);
    e.ulid(c.memory_review.merge_with.bytes());
    e.u8(static_cast<uint8_t>(c.memory_review.op));
    e.u64(std::bit_cast<uint64_t>(c.memory_review.importance));
    e.u8(static_cast<uint8_t>(c.inbox_target));
}

Command get_cmd(codec::Decoder& d) {
    Command c;
    c.id = CommandId::from_bytes(d.ulid());
    c.actor = domain::PrincipalId::from_bytes(d.ulid());
    c.on_behalf_of = domain::PrincipalId::from_bytes(d.ulid());
    c.action = static_cast<CmdAction>(d.u8());
    c.tick = d.u64();
    c.text = d.text();
    c.read_seq = d.u64();
    c.from_seq = d.u64();
    c.config_patch = d.bytes();
    c.director_kind = d.text();
    c.memory_review.target.bytes = d.content();
    c.memory_review.merge_with = MemoryId::from_bytes(d.ulid());
    c.memory_review.op = static_cast<memory::ReviewOp>(d.u8());
    c.memory_review.importance = std::bit_cast<double>(d.u64());
    c.inbox_target = static_cast<InboxTarget>(d.u8());
    return c;
}

}   // namespace

// 可传输字段指纹：与 digest_migratable 同字段序，但**不含**驱动身份/pre_step
// （策略对象跨节点不可传递，由目标侧重建后另行核对身份表）。
static ContentId transport_digest(const MigratableState& s) {
    codec::Encoder e;
    e.u32(static_cast<uint32_t>(s.seen.size()));
    for (const auto& id : s.seen) e.ulid(id.bytes());
    e.u32(static_cast<uint32_t>(s.queued_interactive.size()));
    for (const auto& c : s.queued_interactive) put_cmd(e, c);
    e.u32(static_cast<uint32_t>(s.queued_background.size()));
    for (const auto& c : s.queued_background) put_cmd(e, c);
    e.u32(static_cast<uint32_t>(s.reflection.size()));
    for (const auto& rc : s.reflection) {
        e.ulid(rc.persona.bytes());
        e.u64(rc.full);
        e.u64(rc.last_tail_count_);
        e.u64(rc.fact_count_);
        e.ulid(rc.tail.bytes());
        e.u32(static_cast<uint32_t>(rc.pending.size()));
    }
    e.u32(static_cast<uint32_t>(s.pending_reviews.size()));
    for (const auto& [target, review] : s.pending_reviews) {
        e.content(target.bytes);
        e.u8(static_cast<uint8_t>(review.op));
        e.ulid(review.by.bytes());
        e.ulid(review.merge_with.bytes());
    }
    e.u32(static_cast<uint32_t>(s.turn_inbox.size()));
    for (const auto seq : s.turn_inbox) e.u64(seq);
    e.u32(static_cast<uint32_t>(s.step_inbox.size()));
    for (const auto seq : s.step_inbox) e.u64(seq);
    e.u64(s.context_only);
    e.u64(s.turn);
    e.u32(s.step);
    e.u8(s.manual_step ? 1 : 0);
    e.u64(s.clock.virtual_tick());
    e.u32(s.clock.rate_milli());
    e.u64(s.clock.skipped_total());
    e.u8(static_cast<uint8_t>(s.clock.scope()));
    e.u64(s.now_ms);
    e.u64(s.last_activity_ms);
    e.u8(s.activity_pending ? 1 : 0);
    e.u64(s.perceived_seq);
    return sha256(e.span());
}

std::vector<DriverIdentity> driver_identities(const MigratableState& s) {
    std::vector<DriverIdentity> out;
    out.reserve(s.drivers.size());
    for (const auto& [pid, drv] : s.drivers) out.push_back(DriverIdentity{pid, drv != nullptr});
    return out;
}

std::vector<std::byte> encode(const State& s) {
    codec::Encoder e;
    const auto& st = s.plan.state;
    e.u64(s.plan.cutoff_seq);
    e.content(transport_digest(st).bytes);
    e.content(s.source_digest.bytes);

    // 幂等集（有序）
    e.u32(static_cast<uint32_t>(st.seen.size()));
    for (const auto& id : st.seen) e.ulid(id.bytes());
    // 两道队列
    e.u32(static_cast<uint32_t>(st.queued_interactive.size()));
    for (const auto& c : st.queued_interactive) put_cmd(e, c);
    e.u32(static_cast<uint32_t>(st.queued_background.size()));
    for (const auto& c : st.queued_background) put_cmd(e, c);
    // reflection（只取位置与条数；正文属记忆册、跨流共享）
    e.u32(static_cast<uint32_t>(st.reflection.size()));
    for (const auto& rc : st.reflection) {
        e.ulid(rc.persona.bytes());
        e.u64(rc.full);
        e.u64(rc.last_tail_count_);
        e.u64(rc.fact_count_);
        e.ulid(rc.tail.bytes());
        e.u32(static_cast<uint32_t>(rc.pending.size()));
    }
    // pending_reviews
    e.u32(static_cast<uint32_t>(st.pending_reviews.size()));
    for (const auto& [target, review] : st.pending_reviews) {
        e.content(target.bytes);
        e.u8(static_cast<uint8_t>(review.op));
        e.ulid(review.by.bytes());
        e.ulid(review.merge_with.bytes());
        e.u64(std::bit_cast<uint64_t>(review.importance));
        e.text(review.content);
    }
    // 生命周期 / 收件目的
    e.u32(static_cast<uint32_t>(st.turn_inbox.size()));
    for (const auto seq : st.turn_inbox) e.u64(seq);
    e.u32(static_cast<uint32_t>(st.step_inbox.size()));
    for (const auto seq : st.step_inbox) e.u64(seq);
    e.u64(st.context_only);
    e.u64(st.turn);
    e.u32(st.step);
    e.u8(st.manual_step ? 1 : 0);
    // 时钟
    e.u64(st.clock.virtual_tick());
    e.u32(st.clock.rate_milli());
    e.u64(st.clock.skipped_total());
    e.u8(static_cast<uint8_t>(st.clock.scope()));
    // 时间点 / 感知分界
    e.u64(st.now_ms);
    e.u64(st.last_activity_ms);
    e.u8(st.activity_pending ? 1 : 0);
    e.u64(st.perceived_seq);
    // 装配物身份表（目标侧重建后核对）
    e.u32(static_cast<uint32_t>(s.drivers.size()));
    for (const auto& d : s.drivers) {
        e.ulid(d.persona.bytes());
        e.u8(d.mounted ? 1 : 0);
    }
    e.u8(s.pre_step ? 1 : 0);
    // 事件流副本（含源侧 migrate.out 事实）：目标侧据此重建段存储。
    // 每条用段记录 wire（canonical+hash），decode_envelope 会校验单条哈希；
    // 链连续性与 prev_hash 由目标侧 append_replicated 逐条验证。
    e.u32(static_cast<uint32_t>(s.events.size()));
    for (const auto& ev : s.events) e.bytes(events::encode_envelope(ev));
    // 版本后缀（v2）：显式携带源侧写权代次。旧解码器会因尾随字节拒绝 v2；
    // 新解码器对无后缀的 v1 载荷按 epoch=0 接受（见 decode）。
    // 摘要覆盖正文 + 后缀头，epoch 损坏/截断与正文损坏一样不会被静默接受。
    e.u32(kSuffixMagic);
    e.u8(kFormatVersion);
    e.u64(s.epoch);
    e.content(sha256(e.span()).bytes);
    return std::move(e).take();
}

std::optional<State> decode(std::span<const std::byte> raw) {
    codec::Decoder d{raw};
    State s;
    s.plan.cutoff_seq = d.u64();
    s.plan.state_digest.bytes = d.content();
    s.source_digest.bytes = d.content();

    auto& st = s.plan.state;
    const auto seen_n = d.u32();
    for (uint32_t i = 0; i < seen_n && d.ok(); ++i) st.seen.push_back(CommandId::from_bytes(d.ulid()));
    const auto qi_n = d.u32();
    for (uint32_t i = 0; i < qi_n && d.ok(); ++i) st.queued_interactive.push_back(get_cmd(d));
    const auto qb_n = d.u32();
    for (uint32_t i = 0; i < qb_n && d.ok(); ++i) st.queued_background.push_back(get_cmd(d));
    const auto refl_n = d.u32();
    for (uint32_t i = 0; i < refl_n && d.ok(); ++i) {
        ReflectionCursor rc;
        rc.persona = domain::PrincipalId::from_bytes(d.ulid());
        rc.full = d.u64();
        rc.last_tail_count_ = d.u64();
        rc.fact_count_ = d.u64();
        rc.tail = MemoryId::from_bytes(d.ulid());
        const auto pend = d.u32();
        // pending 正文属共享记忆册：交接单只记条数，目标侧不重建（前置要求为空）。
        if (pend != 0) {
            return std::nullopt;   // 非空 pending 不可跨节点搬运 → 显式拒绝
        }
        st.reflection.push_back(std::move(rc));
    }
    const auto rev_n = d.u32();
    for (uint32_t i = 0; i < rev_n && d.ok(); ++i) {
        const auto target = d.content();
        memory::Review r;
        r.op = static_cast<memory::ReviewOp>(d.u8());
        r.by = domain::PrincipalId::from_bytes(d.ulid());
        r.merge_with = MemoryId::from_bytes(d.ulid());
        r.importance = std::bit_cast<double>(d.u64());
        r.content = d.text();
        st.pending_reviews.emplace_back(ContentId{target}, std::move(r));
    }
    const auto ti_n = d.u32();
    for (uint32_t i = 0; i < ti_n && d.ok(); ++i) st.turn_inbox.push_back(d.u64());
    const auto si_n = d.u32();
    for (uint32_t i = 0; i < si_n && d.ok(); ++i) st.step_inbox.push_back(d.u64());
    st.context_only = d.u64();
    st.turn = d.u64();
    st.step = d.u32();
    st.manual_step = d.u8() != 0;
    const auto clk_virtual = d.u64();   // 实参求值顺序未指定：必须逐个读
    const auto clk_rate = d.u32();
    const auto clk_skipped = d.u64();
    const auto clk_scope = static_cast<ClockScope>(d.u8());
    st.clock.restore(clk_virtual, clk_rate, clk_skipped, clk_scope);
    st.now_ms = d.u64();
    st.last_activity_ms = d.u64();
    st.activity_pending = d.u8() != 0;
    st.perceived_seq = d.u64();
    const auto drv_n = d.u32();
    for (uint32_t i = 0; i < drv_n && d.ok(); ++i) {
        s.drivers.push_back(DriverIdentity{domain::PrincipalId::from_bytes(d.ulid()), d.u8() != 0});
    }
    s.pre_step = d.u8() != 0;
    // 事件流副本：逐条解码并校验单条哈希（链校验留给目标侧 append_replicated）
    const auto ev_n = d.u32();
    for (uint32_t i = 0; i < ev_n && d.ok(); ++i) {
        auto ev = events::decode_envelope(d.bytes());
        if (!ev) return std::nullopt;
        s.events.push_back(std::move(ev.value()));
    }
    // 版本后缀：无后缀 = v1 旧载荷（epoch=0）；恰为 kFormatSuffixSize = v2。
    // 其余长度（截断/尾随垃圾）不猜测，直接拒绝。
    const auto tail = d.remaining();
    if (tail == 0) {
        s.epoch = 0;
    } else if (tail == kFormatSuffixSize) {
        const auto magic = d.u32();
        const auto version = d.u8();
        s.epoch = d.u64();
        const auto suffix_digest = d.content();
        if (magic != kSuffixMagic || version != kFormatVersion) return std::nullopt;
        if (sha256(raw.first(raw.size() - 32)).bytes != suffix_digest) return std::nullopt;
    } else {
        return std::nullopt;
    }
    if (!d.ok() || d.remaining() != 0) return std::nullopt;

    // 端到端核对：解码出的状态重算指纹必须与载荷内逐字相同。
    // 指纹只覆盖关键字段，驱动身份表另行核对（调用方负责）。
    const auto recomputed = transport_digest(st);
    if (recomputed != s.plan.state_digest) return std::nullopt;
    // cut off 必须指向流副本内的最后一条（即源侧 out 事实），否则两侧锚点漂移
    if (ev_n != 0 && s.plan.cutoff_seq != s.events.back().seq) return std::nullopt;
    return s;
}

Result<void> check_epoch(const uint64_t payload_epoch, const uint64_t target_epoch) {
    // 0 = 旧载荷/未启用 fencing：按兼容策略放行（不提供 fencing 证明）。
    if (payload_epoch > target_epoch) {
        return unexpected(err("session:handoff-epoch",
                              "payload epoch " + std::to_string(payload_epoch) +
                                  " exceeds target epoch " + std::to_string(target_epoch)));
    }
    return {};
}

std::string to_text(std::span<const std::byte> raw) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(raw.size() * 2);
    for (const auto b : raw) {
        const auto v = std::to_integer<uint8_t>(b);
        out.push_back(kHex[v >> 4]);
        out.push_back(kHex[v & 0x0F]);
    }
    return out;
}

std::optional<std::vector<std::byte>> from_text(std::string_view text) {
    if (text.size() % 2 != 0) return std::nullopt;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<std::byte> out;
    out.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int hi = nibble(text[i]);
        const int lo = nibble(text[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<std::byte>((hi << 4) | lo));
    }
    return out;
}

}   // namespace oly::session::handoff
