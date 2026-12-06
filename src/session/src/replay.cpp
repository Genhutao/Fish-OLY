#include "oly/session/replay.hpp"

#include "oly/config/config.hpp"
#include "oly/codec/codec.hpp"
#include "oly/log/log.hpp"
#include "oly/log/trace.hpp"
#include "oly/session/tier.hpp"

#include <algorithm>
#include <limits>

namespace oly::session {

namespace {

Result<std::optional<ContentId>> decode_receipt_trailer(const events::EventEnvelope& e,
                                                        const Ulid::Bytes& actor,
                                                        codec::Decoder& d) {
    if (!d.ok()) return unexpected(err("session:corrupt", "bad message.appended payload"));
    if (d.remaining() == 0) return std::optional<ContentId>{};
    const auto version = d.u8();
    const auto digest = ContentId::from_bytes(d.content());
    if (!d.ok() || d.remaining() != 0 || version != kMessageReceiptVersion || digest.is_nil() ||
        e.kind != events::EventKind::Fact || e.command.is_nil() || e.actor.is_nil() ||
        e.actor.bytes() != actor) {
        return unexpected(err("session:receipt-corrupt", "bad message receipt trailer or identity"));
    }
    return std::optional<ContentId>{digest};
}

// 唯一的 fold 实现：recover() 与 recover_at() 都走这里，保证"恢复态"与
// "历史投影"逐字节同源。at_seq 为空 = 常规恢复（带快照、锚校验）；
// 非空 = 时间旅行（忽略快照、只折 seq<=at_seq、不锚校验）。
Result<Recovered> recover_impl(const logdb::StreamReader& store,
                               const std::optional<SnapshotData>& snap,
                               const std::optional<uint64_t> upto,
                               const uint64_t committed,
                               const bool durable_message_receipts) {
    log::trace::Span span{upto.has_value() ? "recover_at" : "recover"};
    Recovered r;
    uint64_t from = 0;
    // 时间旅行忽略快照：快照是"当前"投影，含 upto 之后的消息/在场，折进去会
    // 把未来态混进历史答案。upto 模式一律从创世全量 fold。
    if (snap.has_value() && !upto.has_value()) {
        from = snap->seq + 1;
        r.messages = std::move(snap->messages);
        r.ticks = snap->ticks;
    }
    const uint64_t upper = upto.value_or(std::numeric_limits<uint64_t>::max());

    // 全流读回（读端本就自创世走全链校验）：投影只折锚后事件，幂等集折全流 ——
    // 快照锚前的命令 ID 同样要参与恰一次判定（04 §5 跨重启）
    auto events = store.read_range(0, std::numeric_limits<std::size_t>::max());
    if (!events) return unexpected(events.error());
    span.step("load");
    span.attr("events", events.value().size());
    std::unordered_set<CommandId> receipt_ids;
    if (durable_message_receipts) {
        if (events->empty() || events->front().seq != 0 ||
            events->front().type != "session.created" ||
            events->front().kind != events::EventKind::Fact) {
            return unexpected(err("session:receipt-genesis", "a confirmed stream requires genesis"));
        }
    }

    // P05：压缩窗账（summary_seq → 被凝练的原文 seq）。回滚时按 summary_seq 撤销，
    // fold 末尾统一过滤——见循环内注释。
    std::vector<std::pair<uint64_t, std::vector<uint64_t>>> compactions;

    for (auto& e : events.value()) {
        // 时间旅行截断：事件按 seq 升序，越过 at_seq 即停（后续字段全部不折）。
        if (e.seq > upper) break;
        if (e.type == "session.created") {
            // 流开篇（seq 0）带初始 canon：它是 Pointer 的 initial_，
            // 不折的话"早于第一次切换"的位点无从解释（R8）。
            codec::Decoder d(e.payload_bin);
            auto canon0 = d.text();
            if (d.ok()) r.canon_initial = std::move(canon0);
        }
        if (e.type == "message.appended" && (e.seq >= from || durable_message_receipts)) {
            codec::Decoder d(e.payload_bin);
            const auto actor = d.ulid();
            std::string text;
            if (e.seq >= from) text = d.text();
            else (void)d.raw(d.u32());   // Receipts before a snapshot do not need the text.
            if (!d.ok()) return unexpected(err("session:corrupt", "bad message.appended payload"));
            if (durable_message_receipts) {
                const auto digest = decode_receipt_trailer(e, actor, d);
                if (!digest) return unexpected(digest.error());
                if (*digest) {
                    if (receipt_ids.contains(e.command)) {
                        return unexpected(err("session:receipt-duplicate", "repeated durable receipt identity"));
                    }
                    if (receipt_ids.size() >= kDurableReceiptsPerSession) {
                        return unexpected(err("session:receipt-capacity", "durable receipt limit exceeded"));
                    }
                    receipt_ids.insert(e.command);
                    r.message_receipts.push_back({e.command, e.actor, **digest, e.seq});
                }
            }
            if (e.seq >= from) {
                r.messages.push_back(domain::Msg{e.seq, domain::PrincipalId::from_bytes(actor),
                                                 std::move(text)});
            }
        }
        if (e.type == "config.set") {
            // 配置即内容（08 §1）：补丁事件依序折叠 → 重放自动还原历史配置；
            // (seq, patch) 标签使回滚可剔除 superseded 区间的补丁
            r.config_patches.emplace_back(e.seq, e.payload_bin);
        }
        if (e.type == "director.injected" && e.seq >= from) {
            // 注入与普通消息一样，锚前内容已包含在快照中。
            codec::Decoder d(e.payload_bin);
            (void)d.text();   // kind（narration/ambient）
            const auto text = d.text();
            if (d.ok()) {
                r.messages.push_back(domain::Msg{e.seq, e.actor, std::move(text)});
            }
        }
        if (e.type == "message.recalled") {
            codec::Decoder d(e.payload_bin);
            r.recalled_seqs.insert(d.u64());
        }
        // ── P05 压缩事务（观测面事件；投影替换由 summary 一条裁定）──────────
        // 事务形态：start → 摘要 message.appended → summary{shadowed_seqs} → end。
        // fold 先记账不算账：压缩窗累积成 compactions，fold 末尾统一过滤投影。
        // 推迟的理由是回滚——回滚到压缩之前必须把被凝练的原文"还给"视图，
        // 边读边删就还不回来了（原文只在日志里，投影已丢）。
        if (e.type == "board.compact.start") {
            r.dangling_compaction = e.seq;
        }
        if (e.type == "board.compact.end" || e.type == "board.compact.recovered") {
            r.dangling_compaction = 0;
        }
        if (e.type == "board.compact.summary" && e.seq >= from) {
            codec::Decoder d(e.payload_bin);
            const auto n = d.u32();
            std::vector<uint64_t> replaced;
            replaced.reserve(n);
            for (uint32_t i = 0; i < n && d.ok(); ++i) replaced.push_back(d.u64());
            if (!d.ok()) {
                return unexpected(err("session:corrupt", "bad board.compact.summary payload"));
            }
            compactions.emplace_back(e.seq, std::move(replaced));
            OLY_LOG_DEBUG(replay, "fold compact seq={} window={}", e.seq, n);
        }
        if (e.type == "director.paused" || e.type == "director.resumed") {
            codec::Decoder d(e.payload_bin);
            const auto mode = d.text();
            r.paused = e.type == "director.paused";
            r.frozen = r.paused && mode == "full";
        }
        // ── P32 虚拟时钟 ──────────────────────────────────────────────
        // 变速只影响"每拍走多远"，不产生拍；快进是显式跳变，必须原样复原，
        // 否则重启后"跳过两天"会被当成"执行了两天"（模型调用记录会对不上账）。
        if (e.type == "clock.set_rate") {
            codec::Decoder d(e.payload_bin);
            r.rate_milli = d.u32();
            r.clock_scope = d.u8();
        }
        if (e.type == "clock.skipped") {
            codec::Decoder d(e.payload_bin);
            const auto skip_from = d.u64();
            const auto skip_to = d.u64();
            (void)d.text();   // reason（审计用，恢复态不需要）
            if (d.ok()) {
                r.skipped_total += skip_to > skip_from ? skip_to - skip_from : 0;
                r.virtual_tick = skip_to;   // 绝对锚点：比逐拍累加更可信
            }
        }
        // ── P31 在场模式 ──────────────────────────────────────────────
        // presence 本身是快照态（不是事件溯源），但**迁移**写成事件，重放据此复原。
        // 只折迁移的好处：没有"presence 全表快照"这种会随时间膨胀的载荷。
        if (e.type == "presence.mode_changed") {
            codec::Decoder d(e.payload_bin);
            const auto who = d.ulid();
            const auto mode = d.u8();
            const auto reason = d.text();   // explain 用；同时判"休眠是否已结束"
            const auto since = d.u64();
            if (d.ok()) {
                const auto pid = domain::PrincipalId::from_bytes(who);
                r.presence[domain::ulid_key(pid)] =
                    domain::Presence{static_cast<domain::PresenceMode>(mode), since};
                // 任何非"进入休眠"的迁移都意味着有人把角色唤醒过 → 会话不再休眠
                if (reason != "24h_unattended") r.dormant = false;
            }
        }
        if (e.type == "world.dormant_entered") {
            r.dormant = true;
        }
        // ── P26 Canon 版本指针 ────────────────────────────────────────
        // 折叠最后一次切换目标即可（指针历史属观测面，恢复态只需要"现在生效的
        // 是哪一版"）；历史 message 不携带 canon 字段，provenance 不被追改。
        // ── 记忆审阅（memory.reviewed）：人工覆盖层 ─────────────────────
        // 只记账不改候选：覆盖的目标是**内容指纹**，而候选由 attach 时的反思重算
        // 产出——此刻强行应用会变成"对空册审阅"。交给恢复方作为待挂覆盖入册。
        if (e.type == "memory.reviewed") {
            codec::Decoder d(e.payload_bin);
            const auto target = d.content();
            const auto op = d.u8();
            const auto by = d.ulid();
            auto content = d.text();
            const auto merge_with = d.ulid();
            const auto imp_bits = d.u64();
            if (d.ok()) {
                memory::Review rv;
                rv.op = static_cast<memory::ReviewOp>(op);
                rv.by = domain::PrincipalId::from_bytes(by);
                rv.content = std::move(content);
                rv.merge_with = MemoryId::from_bytes(merge_with);
                rv.importance = std::bit_cast<double>(imp_bits);
                r.reviews.emplace_back(ContentId::from_bytes(target), std::move(rv));
            }
        }
        if (e.type == "canon.switched") {
            codec::Decoder d(e.payload_bin);
            auto target = d.text();
            auto reason = d.text();
            if (!d.ok()) continue;   // 载荷坏：不猜（宁可历史缺一条，也不写错位点）
            // P26+（R8）：位点随载荷走。旧事件没有该字段（d.ok() 会失败）→
            // 退化用 e.seq-1（切换事件的写入 seq 前一位），同批多事件时略有偏差，
            // 但比"没有历史"准确得多；有字段时精确。
            const auto at_field = d.u64();
            const uint64_t at_seq = d.ok() ? at_field : (e.seq > 0 ? e.seq - 1 : 0);
            r.canon = target;
            r.canon_history.push_back(
                canon::SwitchRecord{at_seq, std::move(target), std::move(reason), e.actor});
        }
        if (e.type == "decision.recorded") {            // 尾部携带绝对虚拟拍号（P32 追加字段；旧读端忽略尾字节）。只作锚点，
            // 不做逐拍推算——中间被取消的拍没有 decision，推不出来也不该编造。
            codec::Decoder d(e.payload_bin);
            (void)d.ulid();      // persona
            (void)d.text();      // model
            (void)d.u8();
            (void)d.u8();
            (void)d.u32();
            (void)d.u32();
            (void)d.u32();
            (void)d.u32();
            (void)d.content();   // config_id
            (void)d.u8();        // P19 error_class
            (void)d.text();      // P19 err_type
            (void)d.u32();       // P19 switch_count
            const auto vt = d.u64();
            if (d.ok()) r.virtual_tick = vt;
        }
        if (e.type == "session.rolled_back") {
            // 回滚 = 投影层时间线重置（11 §4）：superseded 区间保留日志、不进投影
            codec::Decoder d(e.payload_bin);
            const auto target = d.u64();
            r.superseded_from = d.u64();
            const auto cut_pair = [&](auto& vec) {   // messages: Msg.seq
                vec.erase(std::remove_if(vec.begin(), vec.end(),
                                         [&](const domain::Msg& m) { return m.seq > target; }),
                          vec.end());
            };
            cut_pair(r.messages);
            r.config_patches.erase(std::remove_if(r.config_patches.begin(),
                                                  r.config_patches.end(),
                                                  [&](const auto& cp) {
                                                      return cp.first > target;
                                                  }),
                                   r.config_patches.end());
            std::erase_if(r.recalled_seqs, [&](const auto& sq) { return sq > target; });
            // P05：回滚到压缩之前 → 撤销那次替换（原文回到视图），摘要消息本身
            // 随上面的 cut_pair 一起出去（seq > target）。
            std::erase_if(compactions,
                          [&](const auto& c) { return c.first > target; });
            r.tick_seq.erase(std::remove_if(r.tick_seq.begin(), r.tick_seq.end(),
                                            [&](const auto& ts) { return ts.second > target; }),
                             r.tick_seq.end());
            r.ticks = 0;
            for (const auto [t, seq] : r.tick_seq) r.ticks = std::max(r.ticks, t);
        }
        r.tick_seq.emplace_back(e.tick, e.seq);
        if (e.tick > r.ticks) r.ticks = e.tick;
        if (!e.command.is_nil()) r.command_ids.push_back(e.command);
        // P23 完整层：durable 前沿 = 最后一条非观测面事实的位点（shadow 保留窗锚点）。
        // 重放必须复原它，否则"窗口外已剪除"在多报/少报之间漂移。
        if (!is_shadow_type(e.type)) r.durable_head = e.seq;
    }

    // P05 收账：有效压缩窗 → 从投影移除被凝练的原文（摘要消息保留在流里）。
    // 顺序无关：win 累积集与移除顺序无关；shadowed_seqs 排序后供记忆过滤（02 §5.3 规则 5）稳定。
    {
        std::unordered_set<uint64_t> shadowed;
        for (const auto& [summary_seq, replaced] : compactions) {
            (void)summary_seq;
            for (const auto sq : replaced) shadowed.insert(sq);
        }
        if (!shadowed.empty()) {
            r.shadowed_seqs.assign(shadowed.begin(), shadowed.end());
            std::sort(r.shadowed_seqs.begin(), r.shadowed_seqs.end());
            const auto before = r.messages.size();
            std::erase_if(r.messages, [&](const domain::Msg& m) { return shadowed.contains(m.seq); });
            OLY_LOG_DEBUG(replay, "fold compact replace shadowed={} msgs={}->{}", shadowed.size(),
                          before, r.messages.size());
        }
    }

    // 头游标锚定：必须严格续接完成游标（快照超前/落后于日志 = 锚不一致）
    // 时间旅行例外：历史位点本就落后于完成游标，head 取"实际折到的最后 seq + 1"，
    // 不做 committed 校验——否则任何 at_seq < 流尾都会被误判为锚不一致。
    if (upto.has_value()) {
        // 折到的最后一条 = 第一个 > upper 的事件的位点的前一位；用 events 里
        // <= upper 的最大 seq（升序，故是 break 前的最后一条）算 head。
        uint64_t last_folded = 0;
        for (const auto& e : events.value()) {
            if (e.seq > upper) break;
            last_folded = e.seq;
        }
        r.head_seq = last_folded + 1;
    } else {
        r.head_seq = events.value().empty() ? (snap.has_value() ? snap->seq + 1 : 0)
                                            : events.value().back().seq + 1;
        span.step("fold");
        if (r.head_seq != committed + 1) {
            return unexpected(err("session:anchor-mismatch",
                                  "recovered head_seq " + std::to_string(r.head_seq) +
                                      " != committed " + std::to_string(committed) + " + 1"));
        }
    }
    span.attr("msgs", r.messages.size());
    span.step("anchor");
    span.finish(log::Module::replay);   // E1.3：recover 各阶段耗时（DEBUG 单行）
    return r;
}

}   // namespace

Result<std::optional<ContentId>> decode_message_receipt(const events::EventEnvelope& e) {
    if (e.type != "message.appended") return std::optional<ContentId>{};
    codec::Decoder d(e.payload_bin);
    const auto actor = d.ulid();
    (void)d.raw(d.u32());
    return decode_receipt_trailer(e, actor, d);
}

Result<Recovered> recover(const logdb::StreamLog& store, const std::optional<SnapshotData> snap,
                          const bool durable_message_receipts) {
    return recover_impl(store, snap, std::nullopt, store.committed_seq().value_or(0),
                        durable_message_receipts);
}

Result<Recovered> recover_at(const logdb::StreamReader& store, const uint64_t at_seq) {
    return recover_impl(store, std::nullopt, at_seq, /*committed=*/0, false);
}

}   // namespace oly::session
