#include "oly/session/migration.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/hash.hpp"

#include <bit>
#include <cstddef>

namespace oly::session::migration {

std::vector<std::byte> encode_out(const OutPayload& p) {
    codec::Encoder e;
    e.u64(p.cutoff_seq);
    e.u32(p.target_loop);
    e.content(p.state_digest.bytes);
    return std::move(e).take();
}

std::vector<std::byte> encode_in(const InPayload& p) {
    codec::Encoder e;
    e.u64(p.cutoff_seq);
    e.u32(p.from_loop);
    e.content(p.state_digest.bytes);
    return std::move(e).take();
}

std::optional<OutPayload> decode_out(const std::span<const std::byte> raw) {
    codec::Decoder d{raw};
    OutPayload p;
    p.cutoff_seq = d.u64();
    p.target_loop = d.u32();
    p.state_digest.bytes = d.content();
    // 尾部多余字节视为损坏：规范编码的长度是确定的，多出来的字节说明写端与
    // 读端不是同一版本——宁可判坏，也不要读一半就当成功。
    if (!d.ok() || d.remaining() != 0) return std::nullopt;
    return p;
}

std::optional<InPayload> decode_in(const std::span<const std::byte> raw) {
    codec::Decoder d{raw};
    InPayload p;
    p.cutoff_seq = d.u64();
    p.from_loop = d.u32();
    p.state_digest.bytes = d.content();
    if (!d.ok() || d.remaining() != 0) return std::nullopt;
    return p;
}

ContentId digest_migratable(const MigratableState& s) {
    codec::Encoder e;
    // 幂等集：有序（FIFO 淘汰语义即顺序），逐条 16 字节
    e.u32(static_cast<uint32_t>(s.seen.size()));
    for (const auto& id : s.seen) e.ulid(id.bytes());
    // 两道队列：命令身份 + 决定其效果的载荷字段
    const auto put_cmd = [&e](const Command& c) {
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
        // 位模式而非十进制定点：指纹只关心"值是否逐位相同"，四舍五入会掩盖差异
        e.u64(std::bit_cast<uint64_t>(c.memory_review.importance));
        e.u8(static_cast<uint8_t>(c.inbox_target));
    };
    e.u32(static_cast<uint32_t>(s.queued_interactive.size()));
    for (const auto& c : s.queued_interactive) put_cmd(c);
    e.u32(static_cast<uint32_t>(s.queued_background.size()));
    for (const auto& c : s.queued_background) put_cmd(c);
    // 记忆侧：只取"位置与条数"，正文属记忆册（跨流共享，不在交接范围内）
    e.u32(static_cast<uint32_t>(s.reflection.size()));
    for (const auto& rc : s.reflection) {
        e.ulid(rc.persona.bytes());
        e.u64(static_cast<uint64_t>(rc.full));
        e.u64(static_cast<uint64_t>(rc.last_tail_count_));
        e.u64(static_cast<uint64_t>(rc.fact_count_));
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
    // 生命周期与游标
    e.u32(static_cast<uint32_t>(s.turn_inbox.size()));
    for (const auto seq : s.turn_inbox) e.u64(seq);
    e.u32(static_cast<uint32_t>(s.step_inbox.size()));
    for (const auto seq : s.step_inbox) e.u64(seq);
    e.u64(s.context_only);
    e.u64(s.turn);
    e.u32(s.step);
    e.u8(s.manual_step ? 1 : 0);
    // 时钟（含虚拟拍与速率；余数 acc_ 不影响"该走多远"的账本，只影响下一拍进位）
    e.u64(s.clock.virtual_tick());
    e.u32(s.clock.rate_milli());
    e.u64(s.clock.skipped_total());
    e.u8(static_cast<uint8_t>(s.clock.scope()));
    // 时间点与感知分界
    e.u64(s.now_ms);
    e.u64(s.last_activity_ms);
    e.u8(s.activity_pending ? 1 : 0);
    e.u64(s.perceived_seq);
    // 装配物：驱动身份表。策略对象内部状态无法规范化编码（各实现自定义），
    // 但"哪些角色该主动开口"完全决定迁移后的行为——丢了不会崩，只会静默。
    // 所以数量与身份必须进指纹，让"驱动没搬"成为可断言的失败。
    e.u32(static_cast<uint32_t>(s.drivers.size()));
    for (const auto& [pid, drv] : s.drivers) {
        e.ulid(pid.bytes());
        e.u8(drv != nullptr ? 1 : 0);
    }
    e.u8(s.pre_step ? 1 : 0);
    const auto bytes = std::move(e).take();
    return sha256(bytes);
}

}   // namespace oly::session::migration
