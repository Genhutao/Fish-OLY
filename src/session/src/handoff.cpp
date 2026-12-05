#include "oly/session/handoff.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"
#include "oly/session/migration.hpp"

#include <bit>
#include <cstddef>

namespace oly::session::handoff {

namespace {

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
    return std::move(e).take();
}

std::optional<State> decode(std::span<const std::byte> raw) {
    codec::Decoder d{raw};
    State s;
    s.plan.cutoff_seq = d.u64();
    s.plan.state_digest.bytes = d.content();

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
    if (!d.ok() || d.remaining() != 0) return std::nullopt;

    // 端到端核对：解码出的状态重算指纹必须与载荷内逐字相同。
    // 指纹只覆盖关键字段，驱动身份表另行核对（调用方负责）。
    const auto recomputed = transport_digest(st);
    if (recomputed != s.plan.state_digest) return std::nullopt;
    return s;
}

}   // namespace oly::session::handoff
