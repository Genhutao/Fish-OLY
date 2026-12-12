#include "oly/session/session_runtime.hpp"

#include "oly/log/log.hpp"

#include "oly/domain/permissions.hpp"
#include "oly/core/hash.hpp"
#include "oly/session/admission.hpp"
#include "oly/session/migration.hpp"
#include "oly/session/prompt_board.hpp"
#include "oly/session/replay.hpp"
#include "oly/session/snapshot.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <iterator>
#include <string_view>
#include <utility>

namespace oly::session {

using oly::domain::Action;
using oly::domain::Decision;
using oly::domain::DomainRegistry;
using oly::domain::SessionRole;

namespace {

uint32_t q4(const float v) noexcept {   // 定点 4 位小数（attention/tau 入事实载荷）
    return static_cast<uint32_t>(std::max(0.0f, v) * 10000.0f);
}

// 关系抽取的实体字典：persona 用卡片名（模型与用户可见），其余成员用 ULID。
// 没有可识别名字的成员不臆造别名——名字缺省者不参与命名提及关系。
std::vector<RelationName> relation_names(const domain::Session& sess,
                                         domain::DomainRegistry& reg) {
    std::vector<RelationName> out;
    out.reserve(sess.members.size());
    for (const auto& m : sess.members) {
        const auto* card = reg.persona(m.principal);
        if (card != nullptr && !card->head().name.empty()) {
            out.push_back({m.principal, card->head().name});
        } else {
            out.push_back({m.principal, m.principal.str()});
        }
    }
    return out;
}

}   // namespace

uint64_t SessionRuntime::key(const domain::SessionId id) noexcept {
    // 身份域 64 位桶键：完整 16 字节散列。不能用前 8 字节前缀——同毫秒
    // 批量创建的 ULID 前缀相同，会让不同会话共享轮式/路由键。
    return domain::id_key(id);
}

events::EventEnvelope SessionRuntime::genesis_envelope(const domain::Session& session,
                                                       const uint64_t tick, const bool seal) {
    codec::Encoder p;
    p.text(session.canon);
    p.u32(static_cast<uint32_t>(session.members.size()));
    for (const auto& m : session.members) {
        p.ulid(m.principal.bytes());
        p.u8(static_cast<uint8_t>(m.role));
    }
    events::EventEnvelope e;
    e.stream.kind = events::StreamKind::Session;
    e.stream.id = session.id.bytes();
    e.seq = 0;
    e.tick = tick;
    e.kind = events::EventKind::Fact;
    e.actor = session.owner;
    e.on_behalf_of = session.owner;
    e.type = "session.created";
    e.payload_bin = std::move(p).take();
    if (seal) events::seal(e);
    return e;
}

Result<SessionRuntime> SessionRuntime::create(const domain::SessionId id, const Deps deps,
                                              const uint64_t now_ms) {
    const domain::Session* s = deps.registry.session(id);
    if (s == nullptr) return unexpected(err("session:not-found", "session missing in registry"));
    if (deps.store.stream_ref() != events::StreamRef{events::StreamKind::Session, id.bytes()}) {
        return unexpected(err("session:stream-mismatch", "log stream does not match the session"));
    }
    if (deps.durable_message_receipts && !deps.store.sync_is_durable()) {
        return unexpected(err("session:receipt-fsync", "durable receipts require fsync"));
    }
    if (deps.durable_message_receipts && (s->head_seq != 0 || deps.store.head_seq() != 0)) {
        return unexpected(err("session:receipt-genesis", "new receipt stream must be empty"));
    }

    // Journal-backed stores require the writer lane and the owner-generation gate,
    // independently of durable receipts: grouped session segments may run without
    // receipt persistence in phase 1.
    if (std::holds_alternative<logdb::JournalWriteTarget>(deps.store.write_target()) &&
        (deps.writer == nullptr || deps.shared_owner_open == nullptr ||
         (!deps.live_shared_recovery && deps.shared_owner_open->load(std::memory_order_acquire)))) {
        return unexpected(err("session:journal-offline-only", "journal streams require offline Host bootstrap"));
    }
    SessionRuntime rt;
    rt.id_ = id;
    rt.shared_owner_open_ = deps.shared_owner_open;
    rt.registry_ = &deps.registry;
    rt.store_ = &deps.store;
    rt.durable_message_receipts_ = deps.durable_message_receipts;
    rt.receipt_retryable_drop_ = deps.receipt_retryable_drop;
    rt.on_receipt_ready_ = deps.on_receipt_ready;
    rt.receipt_timing_ = deps.durable_message_receipts && deps.receipt_timing;
    rt.writer_credit_waiter_ = deps.writer_credit_waiter;
    rt.on_writer_parked_ = deps.on_writer_parked;
    rt.wheel_ = &deps.wheel;
    rt.tick_period_ms_ = deps.tick_period_ms;
    rt.snap_dir_ = deps.snapshot_dir;
    rt.identity_src_ = std::move(deps.identity);
    rt.on_commit_ = deps.on_commit;
    rt.artifact_hash_src_ = deps.artifact_set_hash;
    rt.quota_consume_ = deps.quota_consume;   // P28：准入配额租约源
    rt.writer_ = deps.writer;
    rt.post_to_loop_ = deps.post_to_loop;
    rt.shadow_span_ = deps.shadow_span;
    rt.step_trace_ = deps.step_trace;
    rt.canon_switch_enabled_ = deps.canon_switch_enabled;
    rt.canon_ptr_ = canon::Pointer{s->canon};   // P26：指针初始 = created 时 canon
    rt.canon_ptr_.set_enabled(rt.canon_switch_enabled_);   // 产品开关同步到指针状态机
    rt.last_activity_ms_ = now_ms;
    rt.envelope_ = deps.envelope;
    rt.memory_ = deps.memory;
    rt.memory_writer_ = deps.memory_writer;
    rt.tool_executor_ = deps.tool_executor;
    rt.tool_backend_ = deps.tool_backend;
    rt.reflection_policy_ = deps.reflection_policy;
    rt.effective_ = config::finalize(config::Values{}, rt.envelope_);

    // seq 0 = session.created（04 §3 流开篇；prev_hash = 创世常量）
    codec::Encoder p;
    p.text(s->canon);
    p.u32(static_cast<uint32_t>(s->members.size()));
    for (const auto& m : s->members) {
        p.ulid(m.principal.bytes());
        p.u8(static_cast<uint8_t>(m.role));
    }
    rt.emit_fact(events::EventKind::Fact,
                 Command{CommandId{}, s->owner, s->owner, CmdAction::Tick, 0, {}},
                 "session.created", std::move(p).take());
    if (const auto r = rt.store_->append(rt.pending_facts_); !r) {
        return unexpected(r.error());
    }
    if (rt.durable_message_receipts_ && !rt.confirms_durability(0)) {
        return unexpected(err("session:receipt-unconfirmed", "genesis is not durably confirmed"));
    }
    rt.pending_facts_.clear();
    rt.committed_seq_ = rt.store_->committed_seq().value_or(0);

    // 感知游标 = "seq ≤ 游标者已消费"；create 时所有消息（seq ≥ 1）都是新到
    rt.perceived_seq_ = rt.registry_->session(id)->head_seq - 1;
    // 登记首拍：wheel 到期 → advance_clock 重排下一拍（自续）
    rt.wheel_->insert(SessionRuntime::key(id), now_ms + rt.tick_period_ms_);
    return rt;
}

Result<SessionRuntime> SessionRuntime::recover(const domain::SessionId id, Deps deps,
                                               const uint64_t now_ms) {
    return recover_impl(id, std::move(deps), now_ms, nullptr);
}

Result<SessionRuntime> SessionRuntime::recover_impl(const domain::SessionId id, const Deps deps,
                                                   const uint64_t now_ms,
                                                   std::vector<MessageReceipt>* bootstrap_receipts) {
    const domain::Session* s = deps.registry.session(id);
    if (s == nullptr) return unexpected(err("session:not-found", "session missing in registry"));
    if (deps.durable_message_receipts && bootstrap_receipts == nullptr) {
        return unexpected(err("session:receipt-offline-only", "receipt recovery requires offline Host bootstrap"));
    }
    if (deps.store.stream_ref() != events::StreamRef{events::StreamKind::Session, id.bytes()}) {
        return unexpected(err("session:stream-mismatch", "log stream does not match the session"));
    }
    // Journal-backed stores require the writer lane and the owner-generation gate,
    // independently of durable receipts: grouped session segments may run without
    // receipt persistence in phase 1.
    if (std::holds_alternative<logdb::JournalWriteTarget>(deps.store.write_target()) &&
        (deps.writer == nullptr || deps.shared_owner_open == nullptr ||
         (!deps.live_shared_recovery && deps.shared_owner_open->load(std::memory_order_acquire)))) {
        return unexpected(err("session:journal-offline-only", "journal streams require offline Host bootstrap"));
    }
    if (deps.durable_message_receipts) {
        const auto durable = deps.store.durable_seq();
        if (!deps.store.sync_is_durable() || !durable || deps.store.committed_seq() != durable ||
            deps.store.head_seq() != *durable + 1) {
            return unexpected(err("session:receipt-unconfirmed", "recovered prefix is not durably confirmed"));
        }
    }

    // 快照（05 §5）：目录未启用/无快照 → nullopt → 全量重放
    Result<std::optional<SnapshotData>> snap = std::optional<SnapshotData>{};
    if (!deps.snapshot_dir.empty()) {
        snap = load_latest_snapshot(deps.snapshot_dir);
        if (!snap) return unexpected(snap.error());
    }

    auto rec = session::recover(deps.store, snap.value(), deps.durable_message_receipts);
    if (!rec) return unexpected(rec.error());

    // 灌事实侧投影（canon/成员由调用方按身份域先行装配）
    domain::Session* s2 = deps.registry.session(id);
    s2->head_seq = rec->head_seq;
    s2->messages = std::move(rec->messages);
    // P31：在场模式 = 快照锚点态 + 锚后迁移事件（后者覆盖前者）
    if (snap.has_value() && snap.value().has_value()) {
        for (const auto& [key, pr] : snap.value()->presence) {
            s2->presence[key] = pr;
        }
    }
    for (const auto& [key, pr] : rec->presence) s2->presence[key] = pr;
    // P26：锚后发生过 canon 切换 → 注册表 canon 复原到最新目标
    // （历史 message 不携带 canon 字段，provenance 天然不被追改；指针在下方 rt
    // 构造后以 s2->canon 为初始——它已是最新目标）
    const bool canon_switched = rec->canon.has_value();
    if (canon_switched) s2->canon = *rec->canon;

    // Journal-backed stores require the writer lane and the owner-generation gate,
    // independently of durable receipts: grouped session segments may run without
    // receipt persistence in phase 1.
    if (std::holds_alternative<logdb::JournalWriteTarget>(deps.store.write_target()) &&
        (deps.writer == nullptr || deps.shared_owner_open == nullptr ||
         (!deps.live_shared_recovery && deps.shared_owner_open->load(std::memory_order_acquire)))) {
        return unexpected(err("session:journal-offline-only", "journal streams require offline Host bootstrap"));
    }
    SessionRuntime rt;
    rt.id_ = id;
    rt.shared_owner_open_ = deps.shared_owner_open;
    rt.registry_ = &deps.registry;
    rt.store_ = &deps.store;
    rt.durable_message_receipts_ = deps.durable_message_receipts;
    rt.receipt_retryable_drop_ = deps.receipt_retryable_drop;
    rt.on_receipt_ready_ = deps.on_receipt_ready;
    rt.receipt_timing_ = deps.durable_message_receipts && deps.receipt_timing;
    rt.writer_credit_waiter_ = deps.writer_credit_waiter;
    rt.on_writer_parked_ = deps.on_writer_parked;
    rt.wheel_ = &deps.wheel;
    rt.tick_period_ms_ = deps.tick_period_ms;
    rt.snap_dir_ = deps.snapshot_dir;
    rt.identity_src_ = std::move(deps.identity);
    rt.on_commit_ = deps.on_commit;
    rt.artifact_hash_src_ = deps.artifact_set_hash;
    rt.quota_consume_ = deps.quota_consume;   // P28：准入配额租约源
    rt.writer_ = deps.writer;
    rt.post_to_loop_ = deps.post_to_loop;
    rt.shadow_span_ = deps.shadow_span;
    rt.envelope_ = deps.envelope;
    rt.memory_ = deps.memory;
    rt.memory_writer_ = deps.memory_writer;
    rt.tool_executor_ = deps.tool_executor;
    rt.tool_backend_ = deps.tool_backend;
    rt.reflection_policy_ = deps.reflection_policy;
    rt.committed_seq_ = rt.store_->committed_seq().value_or(0);
    rt.durable_head_ = rec->durable_head;   // P23：保留窗锚点随重放复原
    rt.ticks_ = rec->ticks;
    rt.published_ticks_.store(rt.ticks_);
    rt.perceived_seq_ = rec->head_seq - 1;   // 锚内消息已在窗口中，后续增量才属新到
    for (const auto& cid : rec->command_ids) rt.remember(cid);
    for (const auto& receipt : rec->message_receipts) {
        rt.receipt_claims_.emplace(receipt.id, receipt);
    }

    // 配置即内容（08 §1）：补丁依序回放 → 生效配置还原（确定性叙事完整）
    rt.session_values_ = config::Values{};
    for (const auto& [seq, raw] : rec->config_patches) {
        (void)seq;
        rt.session_values_ = config::apply(rt.session_values_, config::decode_patch(raw));
    }
    rt.effective_ = config::finalize(rt.session_values_, rt.envelope_);
    rt.recalled_ = std::move(rec->recalled_seqs);
    // P2：驱动态快照态（锚点值）。驱动由装配方在恢复**之后**挂上来，
    // 所以先存在这里，attach_autonomy 时按 persona 原位回灌。
    if (snap.has_value() && snap.value().has_value()) {
        rt.restored_scoring_ = snap.value()->scoring;
        std::sort(rt.restored_scoring_.begin(), rt.restored_scoring_.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    rt.superseded_from_ = rec->superseded_from;
    rt.has_compaction_ = !rec->shadowed_seqs.empty();   // P05：回滚重建判据随重放复原
    rt.paused_ = rec->paused;
    rt.frozen_ = rec->frozen;
    rt.step_trace_ = deps.step_trace;
    rt.canon_switch_enabled_ = deps.canon_switch_enabled;
    // R8：指针 = **初始 canon + 完整切换历史**（事件流折叠），不是"最新目标"。
    // 只填最新值会让 effective_at 对任何 seq 都返回新 canon——回看历史等于篡改叙事；
    // 且 apply_switch 的位点递增校验在 history 空时形同虚设（可回写更早的 at_seq）。
    // canon_initial 缺失（极旧存储没有 session.created 载荷）→ 回退用当前投影值。
    {
        const std::string initial = rec->canon_initial.empty() ? s2->canon : rec->canon_initial;
        if (auto rr = rt.canon_ptr_.restore(initial, rec->canon_history); !rr) {
            return unexpected(rr.error());
        }
    }
    rt.canon_ptr_.set_enabled(rt.canon_switch_enabled_);   // 产品开关同步到指针状态机
    rt.last_activity_ms_ = now_ms;
    rt.dormant_ = rec->dormant;              // P31：休眠态随重放复原（不重写 dormant_entered）
    rt.dormant_announced_ = rec->dormant;
    // P32：虚拟时钟从事件流复原（rate/skipped/最后锚点）——快进的跳变必须原样
    // 回来，否则重启后"跳过两天"会被误读成"执行了两天"。
    rt.clock_.restore(rec->virtual_tick, rec->rate_milli, rec->skipped_total,
                      static_cast<ClockScope>(rec->clock_scope));

    // 记忆审阅重放（02 §5.4）：作为**待挂覆盖**交给记忆册。候选要等 attach 时的
    // 反思重算才产出，所以此刻只登记覆盖；publish 由写者/attach 后的路径统一做。
    // 走写者队列而不是就地 publish：publish 是整册重制，属单写者域。
    if (rt.memory_ != nullptr && !rec->reviews.empty()) {
        for (const auto& [target, rv] : rec->reviews) {
            if (rt.memory_writer_ != nullptr) {
                if (!rt.memory_writer_->try_review(target, rv)) {
                    rt.pending_reviews_.emplace_back(target, rv);
                }
            } else {
                (void)rt.memory_->review(target, rv);
            }
        }
        if (rt.memory_writer_ == nullptr) rt.memory_->publish();
        OLY_LOG_DEBUG(session, "session recovered_reviews sid={} n={}", id.str(),
                      rec->reviews.size());
    }

    // ── P05 崩溃恢复：有 start 无 end = 上次进程死在压缩中途 ────────────
    // 锁持久化在事件流里，必须显式清：补写一条 board.compact.recovered 并落盘
    // （此后重放不会再判为遗留）。半途已写下的摘要消息要么已被 summary 取代、
    // 要么作为普通消息留在流里——两种形态都由 fold 唯一决定，不需要额外修补。
    if (rec->dangling_compaction != 0) {
        OLY_LOG_WARN(session, "session compact recovered dangling_start={} sid={}",
                     rec->dangling_compaction, id.str());
        codec::Encoder p;
        p.u64(rec->dangling_compaction);
        rt.emit_fact(events::EventKind::Fact,
                     Command{CommandId{}, s->owner, s->owner, CmdAction::Tick, 0, {}},
                     "board.compact.recovered", std::move(p).take());
        if (auto w = rt.store_->append(rt.pending_facts_); !w) return unexpected(w.error());
        rt.committed_seq_ = rt.store_->committed_seq().value_or(0);
        rt.pending_facts_.clear();
        // 恢复动作等于改了流尾：head_seq 由 emit_fact 推进，已与 store 对齐
    }

    if (bootstrap_receipts != nullptr) {
        if (!rt.confirms_durability(rt.committed_seq_) ||
            rt.store_->head_seq() != rt.committed_seq_ + 1) {
            return unexpected(err("session:receipt-unconfirmed", "bootstrap tail is not durably confirmed"));
        }
        *bootstrap_receipts = std::move(rec->message_receipts);
    }
    if (!rt.paused_) rt.wheel_->insert(SessionRuntime::key(id), now_ms + rt.tick_period_ms_);
    return rt;
}

Result<void> SessionRuntime::reproject_from_log() {
    // 与 SessionRuntime::recover 走同一个 session::recover：不新造折叠规则，
    // 否则"运行期投影"与"重启后投影"会分叉（P05 的 effective_view 承诺）。
    // 快照不参与：回滚后的真相只能在日志里（快照可能停在压缩之后）。
    auto rec = session::recover(*store_, std::nullopt);
    if (!rec) return unexpected(rec.error());
    auto* s = registry_->session(id_);
    if (s == nullptr) return unexpected(err("session:not-found", "session missing in registry"));
    s->messages = std::move(rec->messages);
    OLY_LOG_DEBUG(session, "session reproject after rollback msgs={} sid={}", s->messages.size(),
                  id_.str());
    return {};
}

void SessionRuntime::reproject_if_settled() {
    // 跨压缩回滚须重放才能取回被凝练的原文。后续批仍未落盘时，不能用重放覆盖它的投影。
    if (!reproject_pending_ || in_flight_ != nullptr || !pending_facts_.empty()) return;
    reproject_pending_ = false;
    if (auto r = reproject_from_log(); !r) {
        checkpoint_tainted_ = true;
        OLY_LOG_ERROR(session, "session reproject_fail sid={} code={} what={}", id_.str(),
                      r.error().code, r.error().message);
    }
}

void SessionRuntime::remember(const CommandId id) {
    if (id.is_nil() || seen_.contains(id)) return;
    seen_.insert(id);
    seen_order_.push_back(id);
    // B11 无界治理：幂等窗口有界（kSeenCap）；窗口外的重投递视同新命令——
    // 04 §5 恰一次判定的窗口语义（重放/恢复侧 command_ids 全量重建不受影响）
    while (seen_order_.size() > kSeenCap) {
        seen_.erase(seen_order_.front());
        seen_order_.pop_front();
    }
}

SessionRuntime::Enqueue SessionRuntime::enqueue(Command cmd) {
    return enqueue_impl(std::move(cmd), exec::LaneQueue<Command>::Lane::Interactive);
}

SessionRuntime::Enqueue SessionRuntime::enqueue_background(Command cmd) {
    return enqueue_impl(std::move(cmd), exec::LaneQueue<Command>::Lane::Background);
}

SessionRuntime::Enqueue SessionRuntime::enqueue_impl(Command cmd,
                                                      const exec::LaneQueue<Command>::Lane lane) {
    if (migrated_) return Enqueue::Migrated;
    if (shared_owner_closed() || (!durable_message_receipts_ && receipt_write_error_)) {
        return Enqueue::WriterFailed;
    }
    const bool tracked = durable_message_receipts_ && !cmd.receipt_digest.is_nil();
    if (durable_message_receipts_) {
        if (const auto it = receipt_claims_.find(cmd.id); it != receipt_claims_.end()) {
            const auto& receipt = it->second;
            return tracked && cmd.action == CmdAction::SendMessage && cmd.actor == receipt.actor &&
                           cmd.receipt_digest == receipt.digest
                       ? Enqueue::Duplicate : Enqueue::ReceiptConflict;
        }
        if (receipt_write_error_) return Enqueue::WriterFailed;
        if (tracked && (cmd.action != CmdAction::SendMessage || cmd.id.is_nil() || cmd.actor.is_nil())) {
            return Enqueue::ReceiptInvalid;
        }
        if (tracked && receipt_claims_.size() >= kDurableReceiptsPerSession) {
            return Enqueue::ReceiptCapacity;
        }
    }
    if (!tracked && seen_.contains(cmd.id)) return Enqueue::Duplicate;
    const MessageReceipt claim{cmd.id, cmd.actor, cmd.receipt_digest, 0};
    using Queue = exec::LaneQueue<Command>;
    const auto pushed = queue_.push(lane, std::move(cmd));
    if (pushed == Queue::Push::Ok) {
        // Reserve only accepted work. A dropped delivery can immediately be retried with this id.
        if (tracked) receipt_claims_.emplace(claim.id, claim);
        else remember(claim.id);
        return Enqueue::Ok;
    }
    if (pushed == Queue::Push::BackgroundDropped) {
        OLY_LOG_WARN_RATE(42, 4, session, "session bgdrop sid={} total={}", id_.str(),
                          queue_.dropped_background());
        return Enqueue::BackgroundDropped;
    }
    return Enqueue::InteractiveFull;
}

void SessionRuntime::mount_driver(const domain::PrincipalId persona,
                                  std::unique_ptr<AutonomyDriver> driver) {
    // P2：恢复过来的驱动态按 persona 回灌（只回灌有快照条目的角色；
    // 无条目 = 该角色当时没有驱动态，保持驱动自身初值，不臆造）。
    if (driver != nullptr && !restored_scoring_.empty()) {
        for (const auto& [pid, st] : restored_scoring_) {
            if (pid == persona) {
                driver->import_scoring(st);
                break;
            }
        }
    }
    drivers_.emplace_back(persona, std::move(driver));
}

void SessionRuntime::attach_autonomy(const domain::PrincipalId persona,
                                     std::unique_ptr<AutonomyDriver> driver) {
    mount_driver(persona, std::move(driver));

    // 记忆重建（M2）：与运行期增量共用 reflect_memory 纯函数。按**消息条数**
    // 切完整窗口 → 挂驱动折全量历史、运行期只折新增窗口，两路径逐位同构
    // （重启重建出的册 == 重启前的册；记忆是事实流的确定性派生）。
    // 未接记忆册（测试/直连形态）时整段跳过，行为与旧实现一致。
    if (memory_ == nullptr) return;
    const auto* sess = registry_->session(id_);
    if (sess == nullptr) return;

    // 这条 INFO 是运维面：挂驱动时必须能看到"折了多少历史 / 是否被落盘加速"。
    // 没有它时，"记忆面静默不工作"与"真的没有历史"在日志上完全一样。
    OLY_LOG_INFO(session, "mem attach sid={} persona={} msgs={} full_windows={}",
                 id_.str(), persona.str(), sess->messages.size(),
                 full_windows(sess->messages.size(), reflection_policy_));
    // 空历史也必须建游标：否则"先挂驱动、后产生对话"的生产形态下，运行期
    // 新消息永远进不了反思（记忆面再次永久惰性）。这是 M1 接线时埋下的坑。
    ReflectionCursor c{persona, full_windows(sess->messages.size(), reflection_policy_), 0, 0, {}, {}};
    c.last_tail_count_ = sess->messages.size() - c.full * reflection_policy_.window_msgs;
    // R10 启动加速：册里已折到本会话末条消息 ⇒ 历史已在册（落盘恢复），
    // 不必重折。此时只需把**残窗**折一次（< window_msgs 条）就能恢复游标链尾
    // （tail_id 是下一个残窗 supersedes 的目标）。否则后续增量会断链——新残窗
    // 不取代旧残窗，两条同时活着，召回会拿到两份"当前场景"。
    const bool covered =
        !sess->messages.empty() && memory_->covered_seq(id_, persona) >= sess->messages.back().seq;
    if (covered) {
        const auto* pr = registry_->principal(persona);
        const auto owner = pr != nullptr ? pr->owner : persona;
        auto tail = reflect_memory(sess->messages, id_, persona, owner, reflection_policy_,
                                   c.full, {});
        c.tail = tail.tail_id;
        c.fact_count_ = sess->messages.size();
        if (!tail.entries.empty()) {
            if (memory_writer_ != nullptr) {
                if (!memory_writer_->try_submit(tail.entries)) c.pending = std::move(tail.entries);
            } else {
                (void)memory_->submit_candidates(tail.entries);
                memory_->publish();
            }
        }
        reflection_.push_back(std::move(c));
        return;
    }
    if (!sess->messages.empty()) {
        const auto* pr = registry_->principal(persona);
        const auto owner = pr != nullptr ? pr->owner : persona;
        auto batch = rebuild_reflection(sess->messages, id_, persona, owner, reflection_policy_);
        // 确定性 SPO：把所有历史的命名提及折成 Fact 条目（关系路召回的唯一数据源）。
        auto facts = extract_relation_facts(sess->messages, id_, owner, persona,
                                            relation_names(*sess, *registry_));
        batch.insert(batch.end(), std::make_move_iterator(facts.begin()),
                     std::make_move_iterator(facts.end()));
        c.fact_count_ = sess->messages.size();
        if (memory_writer_ != nullptr) {
            // 重建也走同一条单写者路径（不留第二套并发假设）。满 → 保留批，
            // 由后续 maybe_reflect 重试；不阻塞装配、不丢窗口。
            if (!batch.empty() && !memory_writer_->try_submit(batch)) c.pending = std::move(batch);
        } else if (!batch.empty()) {
            // 无写者：装配期同步形态（测试直连），行为与 M1 一致。
            (void)memory_->submit_candidates(batch);
            memory_->publish();   // 召回读的是发布后的不可变 View
        }
    }
    reflection_.push_back(std::move(c));
}

// 被写者拒绝的审阅重试：事实已经落盘（memory.reviewed），效果（覆盖层）只是
// 晚一拍生效——绝不因为一次队列满就丢掉人工修订。
void SessionRuntime::flush_pending_reviews() {
    if (pending_reviews_.empty() || memory_ == nullptr) return;
    if (memory_writer_ == nullptr) {
        for (auto& [target, r] : pending_reviews_) (void)memory_->review(target, r);
        memory_->publish();
        pending_reviews_.clear();
        return;
    }
    std::size_t still = 0;
    for (auto& pr : pending_reviews_) {
        if (memory_writer_->try_review(pr.first, pr.second)) continue;
        pending_reviews_[still++] = std::move(pr);   // 仍满：压紧保留，下拍再来
    }
    pending_reviews_.resize(still);
}

void SessionRuntime::maybe_reflect() {
    if (memory_ == nullptr || reflection_.empty() || reflection_policy_.window_msgs == 0) return;
    const auto* sess = registry_->session(id_);
    if (sess == nullptr) return;
    const auto full = full_windows(sess->messages.size(), reflection_policy_);

    for (auto& c : reflection_) {
        // 上拍被写者拒绝的批先重试：游标尚未前进，它对应同一批窗口。
        if (!c.pending.empty()) {
            if (!memory_writer_->try_submit(c.pending)) continue;
            c.pending.clear();
        }
        // 消息数不变 → 无需重折（残窗内容未变，指纹相同）。
        if (full == c.full && sess->messages.size() ==
                              (c.full * reflection_policy_.window_msgs +
                               c.last_tail_count_)) {
            continue;
        }
        const auto* pr = registry_->principal(c.persona);
        const auto owner = pr != nullptr ? pr->owner : c.persona;
        auto r = reflect_memory(sess->messages, id_, c.persona, owner,
                                reflection_policy_, c.full, c.tail);
        // 增量 Fact：只扫上次之后的新消息（subspan 零拷贝），同指纹由 Store 幂等去重。
        auto facts = extract_relation_facts(std::span(sess->messages).subspan(c.fact_count_),
                                            id_, owner, c.persona,
                                            relation_names(*sess, *registry_));
        r.entries.insert(r.entries.end(), std::make_move_iterator(facts.begin()),
                         std::make_move_iterator(facts.end()));
        auto commit = [&] {
            c.full = full;
            c.tail = r.tail_id;
            c.fact_count_ = sess->messages.size();
            c.last_tail_count_ = sess->messages.size() - full * reflection_policy_.window_msgs;
        };
        if (r.entries.empty()) { commit(); continue; }
        if (memory_writer_ == nullptr) {
            // 同步形态：测试/直连，无写者时保持"新对话即时入册"旧语义。
            (void)memory_->submit_candidates(r.entries);
            memory_->publish();
            commit();
            continue;
        }
        if (!memory_writer_->try_submit(r.entries)) {
            c.pending = std::move(r.entries);   // 满 → 保留，下拍重试
            continue;
        }
        commit();
    }
}

std::size_t SessionRuntime::on_tick(const uint64_t now_ms) {
    // 迁移窗口：不再驱动——自治拍若继续产出命令，会落在这条已交出的流上。
    if (migrated_ || receipt_write_error_ || shared_owner_closed()) return 0;
    run_ready_completions();
    if (receipt_write_error_) return 0;
    // A rejected/in-flight writer batch must not start another fact-producing turn.
    // pending_facts_ is the CURRENT command's batch (e.g. director.step emits its own
    // fact before stepping): it is submitted by drain after this call, so it is not a
    // reason to refuse. Backpressure is represented by in_flight_ and the lane flag.
    if (in_flight_ != nullptr || receipt_writer_backpressured_) {
        if (!paused_) wheel_->insert(key(id_), now_ms + tick_period_ms_);
        return 0;
    }
    ++active_turns_;
    std::size_t produced = 0;
    now_ms_ = now_ms;   // 工具强制点位点（拍域；同步 drain 形态下 0 = 无退避窗）
    maybe_reflect();   // 新完整窗口 → 增量入册（非阻塞投递，不占 loop 做 publish）
    flush_pending_reviews();   // 上拍被写者拒绝的审阅：重试（事实已落，效果不丢）
    open_turn(now_ms, manual_step_);
    manual_step_ = false;
    const auto* s = registry_->session(id_);

        // 感知装配（06 §2：感知输入 = 事实事件与 tick）。E2.1 单源：窗口直接
        // 引用投影尾段（零拷贝驻留），新到 = 消费游标之上的尾部区间。
        TickContext ctx;
        ctx.tick = ticks_;
        ctx.virtual_tick = clock_.virtual_tick();
        ctx.now_ms = now_ms;
        ctx.stream_key = key(id_);
        ctx.registry = registry_;
        ctx.session = s;
        {
            const auto& msgs = s->messages;
            const auto w = std::min<std::size_t>(kPerceiveWindow, msgs.size());
            ctx.window = std::span(msgs).last(w);
            std::size_t begin = msgs.size();
            while (begin > 0 && msgs[begin - 1].seq > perceived_seq_) --begin;
            ctx.new_messages = std::span(msgs).subspan(begin);
            // 游标只推进到**本拍真正看到的最后一条消息**。原实现取 s->head_seq
            // （= 下一个 seq），比已消费位置大 1：赶在拍前落地的那条消息 seq 恰等于
            // 游标，`seq > 游标` 恒假 → 它永远进不了感知窗口（角色对刚说的话无反应）。
            // 用窗口尾 seq 而不是 head_seq，还顺带消除「跨度快照 vs 头部新读」的竞态。
            perceived_seq_ = msgs.empty() ? 0 : msgs.back().seq;
        }

        const Command tick_cmd{CommandId{}, s->owner, s->owner, CmdAction::Tick, ticks_, {}};
        // P31：>24h 无人值守 → 休眠（连漂移也停）。判据是墙钟，不是拍数——
        // 拍周期可配、可暂停，墙钟才是"多久没人来"的真实口径。
        check_dormant(now_ms, tick_cmd);
        // P08：模型可见即已记录（同步路径同构；见 async_on_tick 注释）
        ctx.record_shadow = [this, &tick_cmd](std::string type, std::vector<std::byte> payload) {
            emit_fact(events::EventKind::Fact, tick_cmd, std::move(type), std::move(payload));
        };
        for (auto& [persona, driver] : drivers_) {
            // P31：非 social 的主体**结构性排除**在 attention 候选集之外——连 step
            // 都不开（不是权重调低，不是"少说两句"）。solo 推进个人时间线，
            // dormant 连漂移都停（连"没有对话的生活"也不再发生）。
            const auto mode = presence_of(persona);
            if (mode != domain::PresenceMode::Social) {
                advance_timeline(persona, mode == domain::PresenceMode::Solo);
                continue;
            }
            // P13：step 边界先过 pre_step（可拒绝，拒绝不占号）；step.start 记号在
            // begin_step 内、step.end 在 end_step 内（观测面可关，状态机恒在）。
            StepView view;
            view.turn = turn_;
            view.step = step_;
            view.persona = persona;
            view.virtual_tick = clock_.virtual_tick();
            view.paused = paused_;
            if (!begin_step(persona, tick_cmd, view)) continue;
            auto oc = driver->on_tick(ctx);
            end_step(persona, tick_cmd, view, oc);
            if (oc.speak) ++produced;
            apply_outcome(persona, oc, tick_cmd);
        }
        // 自续拍：下一拍登记（暂停 = 摘除不登记，导演 11 §2；resume/step 回填）
        if (!paused_) wheel_->insert(key(id_), now_ms + tick_period_ms_);
    --active_turns_;
    return produced;
}

void SessionRuntime::apply_outcome(const domain::PrincipalId persona, const TickOutcome& oc,
                                   const Command& tick_cmd) {
    if (oc.speak) {
        Command c;
        c.id = CommandId::from_bytes(
            [this, persona] {   // 确定性命令 ID：hash(stream, tick, persona) —— 重放可复现
                oly::codec::Encoder e;
                e.u64(key(id_));
                e.u64(ticks_);
                e.ulid(persona.bytes());
                const ContentId h = sha256(e.span());
                std::array<std::byte, 16> out{};
                std::copy(h.bytes.begin(), h.bytes.begin() + 16, out.begin());
                return out;
            }());
        c.actor = persona;
        if (const domain::Principal* pr = registry_->principal(persona); pr != nullptr) {
            c.on_behalf_of = pr->owner;
        }
        c.action = CmdAction::SendMessage;
        c.tick = ticks_;
        c.text = oc.text;
        enqueue_background(std::move(c));

        // ── P15/P17：回文闸结果落账 ──────────────────────────────────
        // dropped = shadow 事实（诊断面，零入队——坏调用不烧执行预算）；
        // accepted = ToolInvoke 命令走 NextStep（工具结果回填本步收尾消费）。
        for (std::size_t i = 0; i < oc.tool_dropped.size(); ++i) {
            const auto& dr = oc.tool_dropped[i];
            // 事件载荷只用稳定数值（回放兼容）；人读归因走日志（丢弃原因枚举转字符串，
            // 否则运维只能看到裸数字）。
            OLY_LOG_DEBUG(session, "tool drop name={} reason={} sid={}", dr.call.name,
                          tool::drop_reason_name(dr.reason), id_.str());
            codec::Encoder p;
            p.ulid(persona.bytes());
            p.text(dr.call.name);
            p.u32(static_cast<uint32_t>(dr.reason));
            p.u64(static_cast<uint64_t>(i));
            emit_fact(events::EventKind::Notification, tick_cmd, "tool_call.dropped",
                      std::move(p).take());
        }
        for (std::size_t i = 0; i < oc.tool_calls.size(); ++i) {
            const auto& call = oc.tool_calls[i];
            Command tc;
            // 确定性命令 ID：hash(stream, tick, persona, "tool", 序号)——重放可复现
            tc.id = CommandId::from_bytes([this, persona, i] {
                oly::codec::Encoder e;
                e.u64(key(id_));
                e.u64(ticks_);
                e.ulid(persona.bytes());
                e.text("tool");
                e.u64(static_cast<uint64_t>(i));
                const ContentId h = sha256(e.span());
                std::array<std::byte, 16> out{};
                std::copy(h.bytes.begin(), h.bytes.begin() + 16, out.begin());
                return out;
            }());
            tc.actor = persona;
            if (const domain::Principal* pr = registry_->principal(persona); pr != nullptr) {
                tc.on_behalf_of = pr->owner;
            }
            tc.action = CmdAction::ToolInvoke;
            tc.tick = ticks_;
            tc.text = call.name;            // ToolInvoke 载荷约定：text = 工具名
            tc.director_kind = call.args_json;   // director_kind = 规范化 args JSON
            tc.inbox_target = InboxTarget::NextStep;
            enqueue_background(std::move(tc));
        }
    }
    if (oc.silence_noted) {
        codec::Encoder p;
        p.ulid(persona.bytes());
        p.u32(q4(oc.attention));
        p.u32(q4(oc.tau));
        emit_fact(events::EventKind::Notification, tick_cmd, "autonomy.silent", std::move(p).take());
    }
    if (!oc.model.empty()) {
        codec::Encoder p;
        p.ulid(persona.bytes());
        p.text(oc.model);
        p.u8(oc.speak ? 1 : 0);
        p.u8(oc.fallback ? 1 : 0);
        p.u32(oc.tokens_in);
        p.u32(oc.tokens_out);
        p.u32(q4(oc.attention));
        p.u32(q4(oc.tau));
        p.content(oc.config_id.bytes);
        // P19：五态 + err_type + 换号次数（追加在尾部：不改既有字段偏移，
        // 旧读端忽略尾字节即可；explain 与新读端按此展开"为什么失败/换了几个号"）
        p.u8(static_cast<std::uint8_t>(oc.error_class));
        p.text(oc.error_type);
        p.u32(oc.switch_count);
        // P32：绝对虚拟拍号（追加在尾部；重放取它作时钟锚点，见 replay.cpp）
        p.u64(clock_.virtual_tick());
        // P22：artifact_set_hash（nil = 未接制品库）。重放侧按它取回历史集合，
        // 缺制品显式失败——绝不"用当前版本解释旧决策"。
        p.content(artifact_hash_src_ ? artifact_hash_src_().bytes : ContentId{}.bytes);
        // BYOM / 网关来源归因（追加字段；旧读端忽略尾字节即可）：
        // request_ref(u64) | remote(u8) | credential_id(u64)。
        // 外部应答不可重放，只能记事实：重放时据此回答"这条回复是谁的模型、
        // 经哪条网关请求产出"，绝不重新发起请求。
        p.u64(oc.request_ref);
        p.u8(oc.remote ? 1 : 0);
        p.u64(oc.credential_id);
        emit_fact(events::EventKind::Fact, tick_cmd, "decision.recorded", std::move(p).take());
    }
}

boost::asio::awaitable<std::size_t> SessionRuntime::async_on_tick(const uint64_t now_ms) {
    if (migrated_ || receipt_write_error_ || shared_owner_closed()) co_return 0;
    run_ready_completions();
    if (receipt_write_error_) co_return 0;
    if (in_flight_ != nullptr || receipt_writer_backpressured_ || !pending_facts_.empty()) {
        if (!paused_) wheel_->insert(key(id_), now_ms + tick_period_ms_);
        co_return 0;
    }
    // 拍在挂起前就可能改动 ticks / scoring。仅在正常结束时减计数；中断或异常后不拍快照。
    ++active_turns_;
    std::size_t produced = 0;
    now_ms_ = now_ms;   // 工具强制点位点：与同步 on_tick 同构（漏掉会让强制点恒为 0）
    // 生产走的是这条异步路径。以下两拍必须与同步 on_tick 逐字同构，否则
    // 记忆增量/审阅重试在生产环境静默失效——测试走同步路径永远看不出来。
    maybe_reflect();
    flush_pending_reviews();
    open_turn(now_ms, manual_step_);
    manual_step_ = false;
    const auto* s = registry_->session(id_);

    TickContext ctx;
    ctx.tick = ticks_;
    ctx.virtual_tick = clock_.virtual_tick();
    ctx.now_ms = now_ms;
    ctx.stream_key = key(id_);
    ctx.registry = registry_;
    ctx.session = s;
    std::vector<domain::Msg> turn_messages;
    {
        const auto& msgs = s->messages;
        const auto w = std::min<std::size_t>(kPerceiveWindow, msgs.size());
        std::size_t begin = msgs.size();
        while (begin > 0 && msgs[begin - 1].seq > perceived_seq_) --begin;
        if (!drivers_.empty()) {
            // 用户命令可在模型等待期间改写消息向量。两个视图共用本拍持有的副本。
            const auto first = std::min(begin, msgs.size() - w);
            const auto tail = std::span(msgs).subspan(first);
            turn_messages.assign(tail.begin(), tail.end());
            ctx.window = std::span(turn_messages).last(w);
            ctx.new_messages = std::span(turn_messages).subspan(begin - first);
        }
        // 同同步路径：游标 = 本拍看到的最后一条消息 seq（不是 head_seq，见上）
        perceived_seq_ = msgs.empty() ? 0 : msgs.back().seq;
    }

    const Command tick_cmd{CommandId{}, s->owner, s->owner, CmdAction::Tick, ticks_, {}};
    check_dormant(now_ms, tick_cmd);   // P31：同同步路径
    // P08：模型可见即已记录——驱动在提交给网关之前把提示板落成 shadow 事实
    // （注入点在本拍批内、先于 decision.recorded，故崩溃后仍可回答"模型看到了什么"）
    ctx.record_shadow = [this, &tick_cmd](std::string type, std::vector<std::byte> payload) {
        if (shared_owner_closed()) return;
        emit_fact(events::EventKind::Fact, tick_cmd, std::move(type), std::move(payload));
    };
    for (auto& [persona, driver] : drivers_) {
        const auto mode = presence_of(persona);   // P31：同同步路径的结构性排除
        if (mode != domain::PresenceMode::Social) {
            advance_timeline(persona, mode == domain::PresenceMode::Solo);
            continue;
        }
        StepView view;
        view.turn = turn_;
        view.step = step_;
        view.persona = persona;
        view.virtual_tick = clock_.virtual_tick();
        view.paused = paused_;
        if (!begin_step(persona, tick_cmd, view)) continue;
        auto oc = co_await driver->async_tick(ctx);   // 网关 co_await（会话 loop 不阻塞）
        if (receipt_write_error_ || shared_owner_closed()) {
            // A partial turn must not become a shutdown snapshot even after it unwinds.
            if (shared_owner_closed()) checkpoint_tainted_ = true;
            --active_turns_;
            co_return produced;
        }
        end_step(persona, tick_cmd, view, oc);
        if (oc.speak) ++produced;
        apply_outcome(persona, oc, tick_cmd);
    }
    if (!paused_) wheel_->insert(key(id_), now_ms + tick_period_ms_);
    --active_turns_;
    if (on_receipt_ready_ && receipt_ready_to_drain()) on_receipt_ready_();
    co_return produced;
}

void SessionRuntime::open_turn(const uint64_t now_ms, const bool manual) {
    ++ticks_;
    published_ticks_.store(ticks_);
    ++turn_;
    step_ = 0;                 // 新 turn：步号从 0 起（被 reject 的步不占号，见 begin_step）
    manual_step_ = manual;
    if (activity_pending_) {
        last_activity_ms_ = now_ms;
        activity_pending_ = false;
    }
    // 收件边界（P13）：turn 打开 = next_turn 收件被消费。context_only 永不在此消费
    // ——它只进装配，不推动生命周期（inject 的叙事不该"叫醒"角色）。
    turn_inbox_.clear();
    // P32：一个物理拍 = rate 个虚拟拍（物理频率不变，只是"每拍走多远"可变）
    clock_.on_physical_ticks(1);
}

bool SessionRuntime::begin_step(const domain::PrincipalId persona, const Command& tick_cmd,
                                const StepView& base) {
    (void)persona;
    // pre_step waterfall：拒绝 = 本次不执行、不消耗步号（"拒绝不是执行"）。
    // 拒绝原因落 step.end{rejected}，调用方下次拿到的还是同一个步号。
    if (pre_step_) {
        const auto v = pre_step_(base);
        if (!v.proceed) {
            emit_step("step.end", tick_cmd, base, "rejected",
                      v.reason.empty() ? "pre_step" : v.reason);
            return false;
        }
    }
    step_inbox_.clear();   // 本步开工：next_step 收件被消费
    if (step_trace_) {
        codec::Encoder p;
        p.u64(base.turn);
        p.u32(base.step);
        p.ulid(base.persona.bytes());
        p.u64(base.virtual_tick);
        p.u8(base.paused ? 1 : 0);
        emit_fact(events::EventKind::Notification, tick_cmd, "step.start", std::move(p).take());
    }
    ++step_;
    return true;
}

void SessionRuntime::end_step(const domain::PrincipalId persona, const Command& tick_cmd,
                              const StepView& view, const TickOutcome& oc) {
    (void)persona;
    if (!step_trace_) return;
    codec::Encoder p;
    p.u64(view.turn);
    p.u32(view.step);
    p.ulid(view.persona.bytes());
    p.u64(view.virtual_tick);
    p.text(oc.cancelled ? "cancelled" : "ok");
    p.u8(oc.speak ? 1 : 0);
    p.u8(oc.fallback ? 1 : 0);
    emit_fact(events::EventKind::Notification, tick_cmd, "step.end", std::move(p).take());
}

void SessionRuntime::emit_step(const char* type, const Command& cmd, const StepView& view,
                               std::string status, std::string reason) {
    // 观测面开关（Deps::step_trace）：默认关，理由见头文件——默认落盘会让既有黄金流
    // 的 seq 布局整体平移，锚哈希被迫重新基线化（削弱 Gate A）。
    if (!step_trace_) return;
    codec::Encoder p;
    p.u64(view.turn);
    p.u32(view.step);
    p.ulid(view.persona.bytes());
    p.u64(view.virtual_tick);
    p.text(std::move(status));
    p.text(std::move(reason));
    emit_fact(events::EventKind::Notification, cmd, type, std::move(p).take());
}

domain::PresenceMode SessionRuntime::presence_of(const domain::PrincipalId persona) const noexcept {
    const auto* s = registry_->session(id_);
    return s == nullptr ? domain::PresenceMode::Social : s->presence_of(persona).mode;
}

std::optional<domain::PersonaTimeline> SessionRuntime::persona_timeline(
    const domain::PrincipalId persona) const {
    const auto it = drift_.find(persona);
    if (it == drift_.end()) return std::nullopt;
    return it->second;
}

void SessionRuntime::set_presence(const domain::PrincipalId persona, const domain::PresenceMode mode,
                                  const char* reason, const Command& cmd) {
    auto* s = registry_->session(id_);
    if (s == nullptr) return;
    auto& slot = s->presence_slot(persona);
    if (slot.mode == mode) return;   // 幂等：重复设置不产生事件噪声
    slot.mode = mode;
    slot.since_tick = clock_.virtual_tick();
    codec::Encoder p;
    p.ulid(persona.bytes());
    p.u8(static_cast<std::uint8_t>(mode));
    p.text(reason);
    p.u64(clock_.virtual_tick());
    emit_fact(events::EventKind::Fact, cmd, "presence.mode_changed", std::move(p).take());
    OLY_LOG_DEBUG(session, "session presence persona={} mode={} reason={} sid={}", persona.str(),
                  domain::presence_mode_name(mode), reason, id_.str());
}

void SessionRuntime::advance_timeline(const domain::PrincipalId persona, const bool active) {
    if (!active) return;   // dormant：连漂移也停
    constexpr std::uint64_t kDayTicks = 86400;   // 1 虚拟拍 = 1 秒
    const auto day = clock_.virtual_tick() / kDayTicks;
    auto& t = drift_[persona];
    if (t.agenda_cursor != 0 && t.last_day == day) return;   // 同一天只漂一次（幂等）
    // 种子化漂移：hash(persona, day) 的纯函数——不调模型、同输入同结果，
    // 因此"独处 24h 之后长什么样"在重放里逐字节可复现。
    codec::Encoder e;
    e.ulid(persona.bytes());
    e.u64(day);
    const auto h = sha256(e.span());
    t.last_day = day;
    t.mood = static_cast<std::uint8_t>(std::to_integer<std::uint32_t>(h.bytes[0]) % 8);
    t.position = static_cast<std::uint8_t>(std::to_integer<std::uint32_t>(h.bytes[1]) % 8);
    t.energy_milli = static_cast<std::uint16_t>(
        400 + (std::to_integer<std::uint32_t>(h.bytes[2]) % 6) * 100);
    ++t.agenda_cursor;
}

void SessionRuntime::check_dormant(const std::uint64_t now_ms, const Command& cmd) {
    constexpr std::uint64_t kDormantMs = 24ull * 3600 * 1000;
    if (dormant_) return;
    if (now_ms < last_activity_ms_ || now_ms - last_activity_ms_ < kDormantMs) return;
    dormant_ = true;
    for (auto& [persona, driver] : drivers_) {
        (void)driver;
        set_presence(persona, domain::PresenceMode::Dormant, "24h_unattended", cmd);
    }
    if (!dormant_announced_) {
        dormant_announced_ = true;
        codec::Encoder p;
        p.u64(last_activity_ms_);
        p.u64(now_ms);
        emit_fact(events::EventKind::Fact, cmd, "world.dormant_entered", std::move(p).take());
        OLY_LOG_DEBUG(session, "session dormant entered idle_ms={} sid={}", now_ms - last_activity_ms_,
                      id_.str());
    }
}

void SessionRuntime::wake_on_mention(const Command& cmd, const std::string& text) {
    // 用户回到会话：dormant 一律醒（"有人来了"），solo 只有被点名才醒
    // （没被点名的独处角色不该因为别人说话就结束独处）。
    for (auto& [persona, driver] : drivers_) {
        (void)driver;
        const auto mode = presence_of(persona);
        if (mode == domain::PresenceMode::Dormant) {
            set_presence(persona, domain::PresenceMode::Social, "user_entered", cmd);
            continue;
        }
        if (mode != domain::PresenceMode::Solo) continue;
        const auto* pr = registry_->persona(persona);
        if (pr == nullptr || pr->bodies.empty()) continue;
        const auto& name = pr->head().name;
        if (!name.empty() && text.find(name) != std::string::npos) {
            set_presence(persona, domain::PresenceMode::Social, "mention", cmd);
        }
    }
    // 有人说话 = 会话不再无人值守（下次进入 dormant 需重新计满 24h）
    dormant_ = false;
    dormant_announced_ = false;
}

std::size_t SessionRuntime::advance_clock(const uint64_t now_ms) {
    // 自管模式：轮式到期 → 本会话拍（到期键每拍只消费一次——分片托管下
    // 由 Shard::on_beat 统一摘槽后调 on_tick，不再走此路径）
    std::size_t produced = 0;
    for (const auto due_key : wheel_->advance(now_ms)) {
        if (due_key == key(id_)) produced += on_tick(now_ms);
    }
    return produced;
}

void SessionRuntime::emit_fact(const events::EventKind kind, const Command& cmd, std::string type,
                               std::vector<std::byte> payload) {
    if (receipt_write_error_) return;
    events::EventEnvelope e;
    e.stream.kind = events::StreamKind::Session;
    e.stream.id = id_.bytes();
    auto* reg_sess = registry_->session(id_);
    if (reg_sess->head_seq == 1 && !reg_sess->messages.empty()) {
        OLY_LOG_CRITICAL(session, "seq regression sid={} sess@{:p} msgs={} ticks={}", id_.str(),
                         static_cast<const void*>(reg_sess), reg_sess->messages.size(), ticks_);
    }
    e.seq = reg_sess->head_seq++;
    if (durable_message_receipts_ && !cmd.receipt_digest.is_nil() &&
        (type == "message.appended" || type == "cmd.denied")) {
        receipt_claims_.at(cmd.id).seq = e.seq;
    }
    e.tick = cmd.tick;
    e.kind = kind;
    e.command = cmd.id;
    e.actor = cmd.actor;
    e.on_behalf_of = cmd.on_behalf_of;
    e.type = std::move(type);
    e.payload_bin = std::move(payload);
    events::seal(e);   // store 会续接 prev_hash（链属主，05 §3）
    // P23 完整层：durable 前沿 = 最后一条非观测面事实（shadow 保留窗锚点）。
    // 注意此处用 e.seq（分配后、入批前）——shadow 事件不推进前沿。
    if (!is_shadow_type(e.type)) durable_head_ = e.seq;
    pending_facts_.push_back(std::move(e));
}

Result<uint64_t> SessionRuntime::admit_and_apply(const Command& cmd,
                                                 const exec::LaneQueue<Command>::Lane /*lane*/) {
    // 准入 = 固定七阶段管线：
    //   幂等 → 权限 → 配额租约 → 包络 → 社交保护 → 技能授权 → 应用
    // 顺序与短路由 AdmissionPipeline 结构性保证（乱序注册即失败、缺阶段一律拒绝），
    // 每阶段最多拒绝一次，下游拒绝不覆盖上游归因。
    // 每请求一份配置快照：同一条命令的所有阶段看到同一份配置（不会"权限按旧配置、
    // 包络按新配置"）。
    AdmissionCtx ctx;
    ctx.config_id = effective_.content_id;

    AdmissionPipeline pipe;
    // ① 幂等：命令 ID 去重已在入队完成（04 §5），此阶段只做事实核对
    (void)pipe.add(StageId::Idempotency, [](AdmissionCtx&) { return true; });
    // ② 权限（三源合一，02 §6）
    (void)pipe.add(StageId::Permission, [this, &cmd](AdmissionCtx& c) {
        std::string reason;
        if (auto r = check_permission(cmd, reason); !r) {
            c.denied = true;
            c.denied_at = StageId::Permission;
            c.denial_reason = std::move(reason);
            return false;
        }
        return true;
    });
    // ③ 会话级配额租约（P28）：配额树的会话侧节点在准入时按成本扣减。
    //    未接树（Deps::quota_consume 空）= 旁路，既有黄金流不变。
    //    成本模型（确定性）：SendMessage 按 UTF-8 字节计——确定性重放的关键是
    //    成本只依赖命令本身，不依赖时钟/缓存状态；管理面动作零成本
    //    （说话预算不约束导演/时钟等控制面）。
    //    拒绝归因 quota:lease-denied：树侧具体原因（exhausted/no_headroom）
    //    是部署面细节，会话层只统一"租约未获批"。
    (void)pipe.add(StageId::QuotaLease, [this, &cmd](AdmissionCtx& c) {
        if (!quota_consume_) return true;
        if (cmd.action != CmdAction::SendMessage) return true;
        if (auto r = quota_consume_(cmd.actor, static_cast<std::uint64_t>(cmd.text.size()));
            !r) {
            c.denied = true;
            c.denied_at = StageId::QuotaLease;
            c.denial_reason = "quota:lease-denied";
            return false;
        }
        return true;
    });
    // ④ 包络钳制：本阶段不做判定——config.set 的越界在应用阶段变成 denial。
    // 保留这个位置是为了让"包络校验"有独立归因点；删掉只会让越界归到 apply。
    (void)pipe.add(StageId::Envelope, [](AdmissionCtx&) { return true; });
    // ⑤ 应用（唯一产生事实的阶段）
    (void)pipe.add(StageId::Apply, [this, &cmd](AdmissionCtx& c) {
        auto r = apply_command(cmd);
        if (!r) {
            c.fatal_code = r.error().code;
            c.fatal_message = r.error().message;
            return false;
        }
        c.applied = r.value();
        return true;
    });

    if (!pipe.run(ctx)) {
        if (!ctx.fatal_code.empty()) {
            checkpoint_tainted_ = true;
            auto error = err(ctx.fatal_code, ctx.fatal_message);
            if (durable_message_receipts_) receipt_write_error_ = error;
            return unexpected(std::move(error));
        }
        // 拒绝亦为事实（04 §5：denial 可审计；归因取自首个失败阶段）
        codec::Encoder p;
        p.text(ctx.denial_reason);
        emit_fact(events::EventKind::Denied, cmd, "cmd.denied", std::move(p).take());
        return 0;
    }
    return ctx.applied;
}

Result<void> SessionRuntime::check_permission(const Command& cmd, std::string& reason) const {
    // 权限源双轨（F3）：身份快照源按需读最新版本——快照内的 SessionAccess 与
    // principals/personas 同版本，运行期 add_member/set_role 对既有会话立即可见
    // （修「快照消费链断裂」）；无源/快照内无本会话 → 注册表直查（单 loop 单写者）。
    // 每批读一次：批内权限判定取同一版本，批间自动跟进最新发布。
    const auto snap = identity_src_ ? identity_src_() : nullptr;
    const auto* acc = snap != nullptr ? snap->session(id_) : nullptr;
    const auto judge = [&](const domain::Action action) {
        return acc != nullptr ? domain::check(*snap, *acc, action, cmd.actor)
                              : domain::check(*registry_, action, id_, cmd.actor);
    };
    Decision d;
    switch (cmd.action) {
        case CmdAction::SendMessage:
        case CmdAction::ToolInvoke:   // P15/P17：成员级；实际可调用集由宿主声明闸收窄
        case CmdAction::AdvanceRead:
            d = judge(domain::Action::SendMessage);
            break;
        case CmdAction::ConfigSet:
            d = judge(domain::Action::ConfigSet);
            break;
        case CmdAction::DirectorPause:
        case CmdAction::DirectorResume:
        case CmdAction::DirectorStep:
        case CmdAction::DirectorInject:
            d = judge(domain::Action::DirectorControl);
            break;
        case CmdAction::DirectorRollback:
            d = judge(domain::Action::Rollback);
            break;
        case CmdAction::RecallMessage:
            d = judge(domain::Action::RecallMessage);
            break;
        case CmdAction::CompactBoard:
            d = judge(domain::Action::CompactBoard);
            break;
        case CmdAction::ClockSet:
            // P32 ②：本会话变速 = 导演权（Admin+）；world / principal_attributed
            // 会牵动同 Canon 的他人会话 → 走 ClockControl（当前同为 Admin+，但
            // 拒绝原因与后续跨会话传播检查在此分叉）。
            d = (cmd.text.empty() || cmd.text == "session")
                    ? judge(domain::Action::DirectorControl)
                    : judge(domain::Action::ClockControl);
            break;
        case CmdAction::ClockFastForward:
            d = judge(domain::Action::ClockControl);
            break;
        case CmdAction::PresenceSet:
            // P31：在场模式影响"角色是否出现在 attention 候选集"，属导演权
            d = judge(domain::Action::DirectorControl);
            break;
        case CmdAction::CanonSwitch:
            // P26：canon 切换牵动世界观（Owner/Admin = Admin+ 档，与导演权同级）
            d = judge(domain::Action::DirectorControl);
            break;
        case CmdAction::ReviewMemory:
            // 记忆审阅改的是"角色记得什么"，跨会话长期生效 → Owner（见 permissions）
            d = judge(domain::Action::ReviewMemory);
            break;
        case CmdAction::Tick:
            d = Decision::ok();   // 系统事件（调度器来源）
            break;
    }

    if (!d.allow) {
        reason = d.reason;
        return unexpected(err("session:denied", d.reason));
    }
    return {};
}

Result<uint64_t> SessionRuntime::apply_command(const Command& cmd) {
    uint64_t produced = 0;
    // 应用面用会话单写者域的投影（消息/读游标）；授权面已在准入管线裁决
    auto* s = registry_->session(id_);
    switch (cmd.action) {
        case CmdAction::SendMessage: {
            if (frozen_) {
                // pause(full) = 只读冻结（11 §2）：拒绝一切用户命令准入，denial 可审计
                codec::Encoder p;
                p.text("director:frozen");
                emit_fact(events::EventKind::Denied, cmd, "cmd.denied", std::move(p).take());
                return 0;
            }
            codec::Encoder p;
            p.ulid(cmd.actor.bytes());
            p.text(cmd.text);
            if (durable_message_receipts_ && !cmd.receipt_digest.is_nil()) {
                p.u8(kMessageReceiptVersion);
                p.content(cmd.receipt_digest.bytes);
            }
            emit_fact(events::EventKind::Fact, cmd, "message.appended", std::move(p).take());
            ++produced;
            if (s != nullptr) {
                const auto seq = s->head_seq - 1;
                s->messages.push_back(domain::Msg{seq, cmd.actor, cmd.text});   // 投影更新（单源）
                if (auto* m = s->member(cmd.actor); m != nullptr) m->read_seq = seq;
                // P13 收件边界：消息按目的进入不同消费点。投影一致（都是同一条消息），
                // 差别只在"谁来取它"——next_turn 等 turn 打开，next_step 等本步收尾，
                // context_only 谁也不取（只进装配）。
                switch (cmd.inbox_target) {
                    case InboxTarget::NextTurn: turn_inbox_.push_back(seq); break;
                    case InboxTarget::NextStep: step_inbox_.push_back(seq); break;
                    case InboxTarget::ContextOnly: ++context_only_; break;
                }
            }
            activity_pending_ = true;   // 有人说话 = 活动（P31 dormant 判据在下个 turn 重置）
            // P31：用户进入会话 → dormant 醒；solo 被点名 → 醒（并写 mode_changed 供 explain）
            wake_on_mention(cmd, cmd.text);
            break;
        }
        case CmdAction::AdvanceRead:
            // 读游标推进（10 §4.3 read.advance）：成员本地态，不产生事实事件
            if (s != nullptr) {
                if (auto* m = s->member(cmd.actor); m != nullptr) {
                    m->read_seq = std::max(m->read_seq, cmd.read_seq);
                }
            }
            break;
        case CmdAction::ConfigSet: {
            // 配置即内容（08 §1）：补丁 → 包络裁决（越界拒绝写 denial）→ 应用 → 事件
            const auto patch = config::decode_patch(cmd.config_patch);
            if (patch.empty()) {
                OLY_LOG_WARN(config, "config deny reason=decode sid={}", id_.str());
                codec::Encoder p;
                p.text("config:decode");
                emit_fact(events::EventKind::Denied, cmd, "cmd.denied", std::move(p).take());
                return 0;
            }
            const auto candidate = config::apply(session_values_, patch);
            const auto clamped = config::clamp(candidate, envelope_);
            if (!(candidate == clamped)) {
                // 包络是承诺不是默认值：越界拒绝（历史 blob 越界由合并端钳制兜底）
                OLY_LOG_WARN(config, "config deny reason=envelope sid={}", id_.str());
                codec::Encoder p;
                p.text("config:envelope");
                emit_fact(events::EventKind::Denied, cmd, "cmd.denied", std::move(p).take());
                return 0;
            }
            session_values_ = clamped;
            effective_ = config::finalize(session_values_, envelope_);
            // P03 热调通道：log_level 生效（进程全局，末写者胜；基线装载不改进程级）
            if (effective_.values.log_level != applied_log_level_) {
                applied_log_level_ = effective_.values.log_level;
                log::set_level(static_cast<log::Level>(
                    std::min<uint8_t>(applied_log_level_, 5)));
            }
            OLY_LOG_DEBUG(config, "config accept content_id={} sid={}",
                          effective_.content_id.str(), id_.str());
            // 变更即命令事件：config.set 落会话流（载荷 = 补丁规范编码）→ 重放还原
            emit_fact(events::EventKind::Fact, cmd, "config.set",
                      config::encode_patch(patch));
            return 0;
        }
        case CmdAction::DirectorPause:
            paused_ = true;
            frozen_ = cmd.text == "full";   // mode 复用 text："autonomy"（默认）| "full"
            // P13：暂停 = 不开新 turn + 取消在途 step（11 §2）。两条缺一不可——
            // 只摘槽的话，已经在飞的那一步还会落一条 decision.recorded，
            // 于是"暂停后世界还在动"（半截结果）。
            for (auto& [persona, driver] : drivers_) {
                (void)persona;
                driver->cancel_inflight();
            }
            OLY_LOG_DEBUG(session, "session director op=pause mode={} sid={}",
                          frozen_ ? "full" : "autonomy", id_.str());
            emit_fact(events::EventKind::Fact, cmd, "director.paused", [&] {
                codec::Encoder p;
                p.text(frozen_ ? "full" : "autonomy");
                return std::move(p).take();
            }());
            return 0;
        case CmdAction::DirectorResume:
            paused_ = false;
            frozen_ = false;
            // 槽位回填，虚拟时钟从暂停点继续（不补拍，11 §2；合成拍钟 = 拍号 × 周期）
            emit_fact(events::EventKind::Fact, cmd, "director.resumed", {});
            wheel_->insert(key(id_), (ticks_ + 1) * tick_period_ms_);
            OLY_LOG_DEBUG(session, "session director op=resume sid={}", id_.str());
            return 0;
        case CmdAction::DirectorStep: {
            // 手动投 n 拍（11 §2）：拍完维持暂停——单步调试与逐帧推演基础
            uint64_t produced_steps = 0;
            const auto n = std::clamp<uint64_t>(cmd.read_seq, 1, 16);
            OLY_LOG_DEBUG(session, "session director op=step n={} sid={}", n, id_.str());
            emit_fact(events::EventKind::Fact, cmd, "director.step", [&] {
                codec::Encoder p;
                p.u32(static_cast<uint32_t>(n));
                return std::move(p).take();
            }());
            for (uint64_t i = 0; i < n; ++i) {
                // 合成拍钟（确定性）：拍号 × 周期；paused 下 on_tick 不自续登记。
                // P13：step(n) = 显式开 n 个 turn（不是"补跑 n 拍"——暂停期间
                // 没有时间流逝，这 n 个 turn 是被导演逐个点开的）。
                manual_step_ = true;
                (void)on_tick(ticks_ * tick_period_ms_ + tick_period_ms_);
                ++produced_steps;
            }
            return 0;
        }
        case CmdAction::DirectorInject: {
            // 注入走正常感知-估分（11 §3）：角色可反应可沉默——导演推剧情，
            // 角色仍按人设行动；绝不伪装成角色发言（source=director 独立事实）
            OLY_LOG_DEBUG(session, "session director op=inject kind={} sid={}",
                          cmd.director_kind.empty() ? "narration" : cmd.director_kind.c_str(),
                          id_.str());
            codec::Encoder p;
            p.text(cmd.director_kind.empty() ? std::string{"narration"} : cmd.director_kind);
            p.text(cmd.text);
            emit_fact(events::EventKind::Fact, cmd, "director.injected", std::move(p).take());
            if (auto* s2 = registry_->session(id_); s2 != nullptr) {
                s2->messages.push_back(domain::Msg{s2->head_seq - 1, cmd.actor, cmd.text});
            }
            // P13：注入 = context_only（叙事进上下文，但不"叫醒"角色、不开 turn）；
            // P31：被注入即视为"有人来了"，dormant 计时重置。
            ++context_only_;
            activity_pending_ = true;
            // P31：inject 是导演直接推剧情 → 独处/休眠角色一律切回 social（reason=inject）
            for (auto& [persona, driver] : drivers_) {
                (void)driver;
                set_presence(persona, domain::PresenceMode::Social, "inject", cmd);
            }
            dormant_ = false;
            dormant_announced_ = false;
            return 1;
        }
        case CmdAction::PresenceSet: {
            // P31：显式设置在场模式（运维/导演面；测试与 M3 的个人时间线 API 共用）
            const auto mode = cmd.text == "solo"     ? domain::PresenceMode::Solo
                            : cmd.text == "dormant"  ? domain::PresenceMode::Dormant
                                                     : domain::PresenceMode::Social;
            const auto reason = cmd.director_kind.empty() ? std::string{"explicit"}
                                                          : cmd.director_kind;
            // 目标是行为主体：未指定（nil）= 本会话所有挂驱动的角色
            if (!cmd.on_behalf_of.is_nil()) {
                set_presence(cmd.on_behalf_of, mode, reason.c_str(), cmd);
            } else {
                for (auto& [persona, driver] : drivers_) {
                    (void)driver;
                    set_presence(persona, mode, reason.c_str(), cmd);
                }
            }
            if (mode == domain::PresenceMode::Dormant) {
                dormant_ = true;
            } else if (mode == domain::PresenceMode::Social) {
                dormant_ = false;
                dormant_announced_ = false;
            }
            return 0;
        }
        case CmdAction::CanonSwitch: {
            // ── P26 Canon 版本指针 ────────────────────────────────────
            // 权限已过（Owner/Admin）。flag 关闭 → denial 不产生切换事实
            // （关闭态与既有黄金流逐字节一致）。目标 = text，原因 = director_kind。
            const auto deny = [&](const char* code) {
                codec::Encoder p;
                p.text(code);
                emit_fact(events::EventKind::Denied, cmd, "cmd.denied", std::move(p).take());
                return 0;
            };
            if (!canon_switch_enabled_) return deny("canon:switch-disabled");
            if (cmd.text.empty()) return deny("canon:empty-target");
            // at_seq = 切换前流头；只有 seq > at_seq 的装配用新 canon
            const auto sw = canon_ptr_.apply_switch(s->head_seq, cmd.text,
                                                    cmd.director_kind, cmd.actor);
            if (!sw) return deny(sw.error().code.c_str());
            codec::Encoder p;
            p.text(cmd.text);
            p.text(cmd.director_kind.empty() ? std::string{"operational"} : cmd.director_kind);
            // R8：切换位点随载荷走。只靠事件 seq 无法精确复原"seq > at_seq 才用新
            // canon"的边界（同批多事件时事件 seq-1 可能晚于实际 at_seq）。
            p.u64(s->head_seq);
            emit_fact(events::EventKind::Fact, cmd, "canon.switched", std::move(p).take());
            s->canon = cmd.text;   // 域投影：后续装配用新 canon（历史消息 provenance 不变）
            return 1;
        }
        case CmdAction::ClockSet: {
            // ── P32 ② 导演层变速 ──────────────────────────────────────
            // read_seq = 千分比（4000 = 4×）；text = 作用域。变速不产生拍、
            // 不改拍频、不新增调度器——只改"每物理拍走多远"（余数进位见 VirtualClock）。
            const auto scope = cmd.text == "world" ? ClockScope::World
                              : cmd.text == "principal_attributed"
                                  ? ClockScope::PrincipalAttributed
                                  : ClockScope::Session;
            const auto rate = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(cmd.read_seq, VirtualClock::kMaxRateMilli));
            const auto old = clock_.set_rate(rate, scope);
            OLY_LOG_DEBUG(session, "session clock set_rate {}->{} scope={} sid={}", old,
                          clock_.rate_milli(), clock_scope_name(scope), id_.str());
            codec::Encoder p;
            p.u32(clock_.rate_milli());
            p.u8(static_cast<std::uint8_t>(scope));
            p.u8(static_cast<std::uint8_t>(ClockScope::Session));   // 保留位：旧作用域
            p.u32(old);
            emit_fact(events::EventKind::Fact, cmd, "clock.set_rate", std::move(p).take());
            return 0;
        }
        case CmdAction::ClockFastForward: {
            // ── P32 ③ 用户视图层快进 ──────────────────────────────────
            // 跳变而非逐拍补算：两天的虚拟时间若真的跑两天决策，既烧钱又改世界线。
            // 所以只推进虚拟时钟并记 clock.skipped，**一拍都不执行**。
            const auto delta = cmd.read_seq;
            if (delta == 0) {
                codec::Encoder p;
                p.text("clock:zero-delta");
                emit_fact(events::EventKind::Denied, cmd, "cmd.denied", std::move(p).take());
                return 0;
            }
            const auto [from, to] = clock_.fast_forward(delta);
            OLY_LOG_DEBUG(session, "session clock fast_forward {}->{} reason={} sid={}", from, to,
                          cmd.text, id_.str());
            codec::Encoder p;
            p.u64(from);
            p.u64(to);
            p.text(cmd.text.empty() ? std::string{"user_fast_forward"} : cmd.text);
            emit_fact(events::EventKind::Fact, cmd, "clock.skipped", std::move(p).take());
            return 0;
        }
        case CmdAction::DirectorRollback: {
            // 回滚协议（11 §4）：日志不可变 → 投影层时间线重置（快照+重放同一份代码）
            // B8：全链读须独占 store——在途批未清零前静默重排（下一拍先于新命令）
            if (in_flight_ != nullptr) {
                retry_cmd_ = cmd;
                return 0;
            }
            const uint64_t target = cmd.read_seq;
            if (target == 0 || target >= committed_seq_) {
                codec::Encoder p;
                p.text("rollback:target-out-of-range");
                emit_fact(events::EventKind::Denied, cmd, "cmd.denied", std::move(p).take());
                return 0;
            }
            const auto kept = store_->read_range(0, target + 1);
            if (!kept) return unexpected(kept.error());
            uint64_t max_tick = 0;
            for (const auto& e : kept.value()) max_tick = std::max(max_tick, e.tick);
            ticks_ = max_tick;
            published_ticks_.store(ticks_);
            superseded_from_ = target + 1;   // 有效时间线 = rolled_back 之后；seq 单调不复用
            perceived_seq_ = target;         // 感知消费游标随时间线回拨（≤target 视同已消费）
            // P34：驱动态随投影一起回退——残留 trace/manifest 会把已撤回的决策继续
            // 当作当前归因（explain 编造），EMA/精力也会让后续拍偏离重建语义
            for (auto& [persona, driver] : drivers_) {
                (void)persona;
                driver->reset_for_rollback();
            }
            OLY_LOG_DEBUG(session, "session director op=rollback target={} sid={}", target,
                          id_.str());
            // 投影重置：消息仅保留 ≤ target（superseded 保留在日志中可审计可考古）
            const domain::Session* sk = registry_->session(id_);
            if (sk != nullptr) {
                auto& msgs = registry_->session(id_)->messages;
                msgs.erase(std::remove_if(msgs.begin(), msgs.end(),
                                          [&](const domain::Msg& m) { return m.seq > target; }),
                           msgs.end());
            }
            emit_fact(events::EventKind::Fact, cmd, "session.rolled_back", [&] {
                codec::Encoder p;
                p.u64(target);
                p.u64(target + 1);
                p.u64(kept.value().back().seq + 1);   // at_seq：回滚事实自身将占用的位点
                return std::move(p).take();
            }());
            // P05：压缩过的会话，就地裁剪无法把被凝练的原文还给视图（原文只剩日志里
            // 那一份）——标记待重建，等本批落盘后按日志重放（索引与链已就绪）。
            if (has_compaction_) reproject_pending_ = true;
            return 0;
        }
        case CmdAction::RecallMessage: {
            // message.recall（04 §2）：撤回 = 标记事实，不删除（append-only 纪律）
            const uint64_t seq = cmd.read_seq;
            const bool exists = seq != 0 && seq < registry_->session(id_)->head_seq &&
                                std::any_of(registry_->session(id_)->messages.begin(),
                                            registry_->session(id_)->messages.end(),
                                            [&](const domain::Msg& m) { return m.seq == seq; });
            if (!exists) {
                codec::Encoder p;
                p.text("recall:seq-not-a-message");
                emit_fact(events::EventKind::Denied, cmd, "cmd.denied", std::move(p).take());
                return 0;
            }
            recalled_.insert(seq);
            OLY_LOG_DEBUG(session, "session director op=recall seq={} sid={}", seq, id_.str());
            emit_fact(events::EventKind::Fact, cmd, "message.recalled", [&] {
                codec::Encoder p;
                p.u64(seq);
                return std::move(p).take();
            }());
            return 0;
        }
        case CmdAction::Tick:
            break;   // 拍本身无事实
        case CmdAction::ToolInvoke: {
            // ── P15/P17 工具宿主：过闸调用的事实化 ─────────────────────
            // text = 工具名，director_kind = 规范化 args JSON。事实只声明
            // "已受理这个调用"，不伪造执行结果——结果由执行器（M3）经
            // tool.result 事件回填；声明闸在回文侧已收窄可入队集合。
            codec::Encoder p;
            p.ulid(cmd.actor.bytes());
            p.text(cmd.text);
            p.text(cmd.director_kind);
            emit_fact(events::EventKind::Fact, cmd, "tool_call.invoked", std::move(p).take());

            // ── P15/P17 执行闭环（sandbox 强制点 + 结果事件化）─────────
            // 执行器是纯函数（无 IO 阻塞）：同 (name,args,policy) 同结果、可重放；
            // 沙箱无后端 / Partial+Reject / 熔断 → fail-closed，只落失败事件。
            // 失败也发 tool.result（ok=false）——不留孤儿调用：闸已放行但执行被拒
            // 必须显式归因，供 explain 与提示板配对消费。
            if (tool_executor_ != nullptr) {
                const tool::ToolCall call{cmd.text, cmd.director_kind};
                const auto outcome = tool_executor_->run(call, id_.str(), now_ms_, tool_backend_);
                codec::Encoder r;
                r.text(cmd.text);            // tool name（与 invoked 配对）
                r.ulid(cmd.actor.bytes());
                r.u8(outcome.ok ? 1 : 0);
                r.text(outcome.ok ? outcome.text : outcome.code);
                emit_fact(events::EventKind::Fact, cmd, "tool.result", std::move(r).take());
            }
            break;
        }
        case CmdAction::ReviewMemory: {
            // ── 记忆审阅（02 §5.4 覆盖层 = 人工劳动）────────────────────
            // 校验先于事实：非法载荷落 cmd.denied（可审计），不产生半截覆盖。
            const auto& mr = cmd.memory_review;
            const char* why = nullptr;
            if (mr.target.is_nil()) {
                why = "review:target-required";
            } else if (mr.op == memory::ReviewOp::Edit && cmd.text.empty()) {
                why = "review:content-required";
            } else if (mr.op == memory::ReviewOp::Merge && mr.merge_with.is_nil()) {
                why = "review:merge-target-required";
            } else if (mr.op == memory::ReviewOp::PinImportance &&
                       (mr.importance < 0.0 || mr.importance > 1.0)) {
                why = "review:importance-range";
            }
            if (why != nullptr) {
                codec::Encoder p;
                p.text(why);
                emit_fact(events::EventKind::Denied, cmd, "cmd.denied", std::move(p).take());
                return 0;
            }

            memory::Review r;
            r.op = mr.op;
            r.by = cmd.actor;
            r.content = cmd.text;
            r.merge_with = mr.merge_with;
            r.importance = mr.importance;

            // 事实先落：审阅是人工劳动，必须可重放（重启后覆盖层自动复效）。
            // 完整载荷进事实（目标/op/修订文本/合并端/重要度），重放端不需要读命令侧状态。
            {
                codec::Encoder p;
                p.content(mr.target.bytes);
                p.u8(static_cast<uint8_t>(mr.op));
                p.ulid(cmd.actor.bytes());
                p.text(cmd.text);
                p.ulid(mr.merge_with.bytes());
                p.u64(std::bit_cast<uint64_t>(mr.importance));
                emit_fact(events::EventKind::Fact, cmd, "memory.reviewed", std::move(p).take());
            }
            if (memory_ == nullptr) return 0;   // 记忆面关闭：事实照写（重放时可补应用）
            // 效果由单写者应用（publish 是整册重制，不占 loop）；满则留待下拍重试。
            if (memory_writer_ == nullptr) {
                (void)memory_->review(mr.target, r);
                memory_->publish();
                return 0;
            }
            if (!memory_writer_->try_review(mr.target, r)) {
                pending_reviews_.emplace_back(mr.target, std::move(r));
            }
            return 0;
        }
        case CmdAction::CompactBoard: {
            // ── 压缩事务与 surface replace ────────────────────────────────────────────
            // 事务形态：start（上锁）→ 摘要 message.appended（durable）→
            //           summary（替换声明：shadowed_seqs + 摘要消息引用）→ end（解锁）。
            // 锁持久化在事件流里：start 落盘即锁，end 落盘才解；进程在两者之间死掉，
            // 重启由 recover 检测遗留 start 并补写 board.compact.recovered（一次清锁）。
            // 单写者纪律：摘要与替换在一条命令内完成，期间不装配新 board（同批串行）。
            const auto deny = [&](const std::string& why, const char* log) {
                codec::Encoder p;
                p.text(why);
                emit_fact(events::EventKind::Denied, cmd, "cmd.denied", std::move(p).take());
                OLY_LOG_DEBUG(session, "session compact denied {} sid={}", log, id_.str());
                return std::uint64_t{0};
            };
            if (frozen_) return deny("director:frozen", "frozen");
            if (compact_open_ != 0) return deny("compact:in-progress", "in-progress");
            if (s == nullptr) return deny("compact:no-session", "no-session");
            const std::uint64_t from = cmd.from_seq, to = cmd.read_seq;
            if (to < from) return deny("compact:bad-range", "bad-range");

            // 窗口 = 投影内 [from, to] 的原文（已被上次压缩移除的不在其中——
            // 二次压缩只凝练"当前还看得见"的消息，天然幂等）。
            // 先把 seq 与文本**拷出来**：后面要往 messages 里追加摘要（vector 重分配），
            // 持有元素指针会在重分配后悬垂——这是压缩窗内容错乱的经典入口。
            std::vector<std::uint64_t> win;
            std::vector<std::size_t> bounds;   // 每条消息结束处偏移（原文本）
            std::vector<std::size_t> starts;   // 每条消息开始处偏移（UTF-8 边界）
            struct RoundSpan { std::size_t start; std::size_t end; };
            std::vector<RoundSpan> rounds;     // 完整轮 [start,end)
            std::string text;
            constexpr std::string_view kSep = "；";
            // 轮边界：owner 消息开启一轮，直到下一条 owner 消息之前。窗口可能从"半轮"
            // （上文的角色消息）开始，它不属于任何完整轮——截断时优先丢弃它，而不是把
            // 一问一答拆成两半。
            bool round_open = false;
            std::size_t round_start = 0;
            for (const auto& m : s->messages) {
                if (m.seq < from || m.seq > to) continue;
                const bool is_user = (m.actor == s->owner);
                if (is_user && round_open) {
                    rounds.push_back({round_start, text.size()});   // 分隔符尚未写入
                }
                if (!text.empty()) text += kSep;
                const std::size_t msg_start = text.size();
                starts.push_back(msg_start);
                win.push_back(m.seq);
                text += m.text;
                bounds.push_back(text.size());
                if (is_user) {
                    round_start = msg_start;
                    round_open = true;
                }
            }
            if (round_open) rounds.push_back({round_start, text.size()});   // 末轮闭合
            if (win.empty()) return deny("compact:empty-window", "empty-window");

            // ① 上锁（start 落盘即事实；崩溃检测以它为准）
            {
                codec::Encoder p;
                p.u64(from);
                p.u64(to);
                emit_fact(events::EventKind::Fact, cmd, "board.compact.start",
                          std::move(p).take());
            }
            compact_open_ = pending_facts_.back().seq;

            // 摘要 = 窗口文本确定性折叠（不调模型：同窗同文本，重放零成本；
            // provider 记 "local-fold"，真模型摘要随 P3 批化接网关后换 provider 字段）
            //
            // 截断按三级粒度降档，始终取**后缀**（最新内容优先，docs/03 §22.3）：
            //   ① 从尾向头扩张后缀，保留所有能塞进上限的连续完整轮；
            //   ② 一轮都塞不下（末轮自身超限）→ 退到最新若干完整消息；
            //   ③ 单条消息自身超限 → UTF-8 安全字节后缀（跳续字节，落到首字节）。
            constexpr std::size_t kCompactMax = 240;
            const std::size_t before_bytes = text.size();
            const std::size_t kNoCut = before_bytes;
            std::size_t keep_start = 0;
            if (before_bytes > kCompactMax) {
                keep_start = kNoCut;
                // 从尾向头扩张后缀：只要仍塞得下就继续往前吞一轮，第一次塞不下即可停
                // （更早轮的 start 只会更小、后缀只会更长）。
                for (auto it = rounds.rbegin(); it != rounds.rend(); ++it) {
                    if (before_bytes - it->start > kCompactMax) break;
                    keep_start = it->start;
                }
                if (keep_start == kNoCut) {
                    for (auto it = starts.rbegin(); it != starts.rend(); ++it) {
                        if (before_bytes - *it > kCompactMax) break;
                        keep_start = *it;
                    }
                }
                if (keep_start == kNoCut) {
                    keep_start = before_bytes - kCompactMax;
                    while (keep_start < before_bytes &&
                           (static_cast<std::uint8_t>(text[keep_start]) & 0xC0) == 0x80) {
                        ++keep_start;
                    }
                }
                text.erase(0, keep_start);
            }
            // facts_kept = 与保留后缀有交集的窗口消息数（字节级截断也记那条消息）。
            std::size_t facts_kept = 0;
            for (std::size_t i = 0; i < win.size(); ++i) {
                if (starts[i] >= keep_start || bounds[i] > keep_start) ++facts_kept;
            }
            const std::size_t after_bytes = text.size();
            const std::size_t tokens = estimate_tokens_heuristic(text);

            // ② 摘要消息（durable，进投影 = surface replace 的"新原文"）
            {
                codec::Encoder p;
                p.ulid(cmd.actor.bytes());
                p.text(text);
                emit_fact(events::EventKind::Fact, cmd, "message.appended", std::move(p).take());
            }
            const auto sum_seq = pending_facts_.back().seq;
            const auto sum_idx = pending_facts_.size() - 1;
            s->messages.push_back(domain::Msg{sum_seq, cmd.actor, text});

            // ③ 替换声明：被凝练的原文 seq 全量列出（重放据此 fold(append/replace)）
            {
                codec::Encoder p;
                p.u32(static_cast<std::uint32_t>(win.size()));
                for (const auto sq : win) p.u64(sq);
                p.u64(sum_seq);
                p.u32(static_cast<std::uint32_t>(tokens));
                p.text("local-fold");
                p.text("m1-1");
                p.content(effective_.content_id.bytes);
                // 缩水观测：追加在既有字段之后，旧读端只读前缀即可忽略尾字节。
                p.u64(static_cast<std::uint64_t>(before_bytes));
                p.u64(static_cast<std::uint64_t>(after_bytes));
                p.u32(static_cast<std::uint32_t>(win.size()));   // facts_total
                p.u32(static_cast<std::uint32_t>(facts_kept));
                p.text("local-fold");                            // provider
                emit_fact(events::EventKind::Fact, cmd, "board.compact.summary",
                          std::move(p).take());
            }

            // ④ causes 回填：摘要消息 → summary（"这条摘要为何存在"可从事件链展开）。
            // store 落盘时会按 prev_hash 重新 seal，此处回填只为内存视图一致。
            {
                auto& msg_ev = pending_facts_[sum_idx];
                const auto& sum_hash = pending_facts_.back().hash;
                std::array<std::byte, 16> ref{};
                std::copy_n(sum_hash.bytes.begin(), 16, ref.begin());
                msg_ev.causes.push_back(ref);
                events::seal(msg_ev);
            }

            // ⑤ 投影替换：原文离开视图，摘要留下（日志全量留存，可审计可考古）
            std::erase_if(s->messages, [&](const domain::Msg& m) {
                return m.seq >= from && m.seq <= to;
            });

            // ⑥ 解锁
            {
                codec::Encoder p;
                p.u64(sum_seq);
                emit_fact(events::EventKind::Fact, cmd, "board.compact.end", std::move(p).take());
            }
            compact_open_ = 0;
            has_compaction_ = true;
            OLY_LOG_DEBUG(session, "session compact from={} to={} shadowed={} summary={} sid={}",
                          from, to, win.size(), sum_seq, id_.str());
            return 1;
        }
    }
    return produced;
}

namespace {

// P23 判定表（核心层）：批 tier = 批内最弱层级。叙事/控制/审计/人工事实 = Durable
// （收口持久）；归因/观测面（decision.prepared / decision.recorded / autonomy.silent）
// = Shadow（落页缓存不收口——尾部窗口语义，崩溃最多丢尾部观测面，叙事与审计不丢）。
// 类型表集中在 tier.hpp（P23 完整层的保留窗读面共用同一判定，避免两处漂移）。
exec::WriteTier tier_of(const std::vector<events::EventEnvelope>& facts) {
    for (const auto& e : facts) {
        if (is_shadow_type(e.type)) return exec::WriteTier::Shadow;
    }
    return exec::WriteTier::Durable;
}

}   // namespace

Result<uint64_t> SessionRuntime::drain(const std::size_t max_items) {
    // 阻塞形态（completion_io 空）：完成回调在本调用内收束——drain 返回即已提交
    auto r = drain_impl(max_items, /*block=*/true);
    return r;
}

Result<uint64_t> SessionRuntime::drain_async(const std::size_t max_items) {
    return drain_impl(max_items, /*block=*/false);
}

Result<uint64_t> SessionRuntime::drain_impl(const std::size_t max_items, const bool block) {
    // 迁移窗口：状态已交出，本实例只待回收——执行排队命令会让它们在新落点之外
    // 被消费一次（重复）。
    if (migrated_ || shared_owner_closed()) return uint64_t{0};
    run_ready_completions();
    if (receipt_write_error_) return unexpected(*receipt_write_error_);
    if (in_flight_ != nullptr) return uint64_t{0};

    // B8 静默重试（rollback 等待在途清零）：优先于新命令
    uint64_t facts = 0;
    std::size_t budget = receipt_writer_backpressured_ ? 0 : max_items;
    while (retry_cmd_.has_value() && budget > 0) {
        const auto cmd = std::move(*retry_cmd_);
        retry_cmd_.reset();
        auto r = admit_and_apply(cmd, exec::LaneQueue<Command>::Lane::Interactive);
        if (!r) return unexpected(r.error());
        facts += r.value();
        --budget;
    }

    const auto items = queue_.drain(budget);
    for (const auto& cmd : items) {
        auto r = admit_and_apply(cmd,
                                 cmd.action == CmdAction::Tick
                                     ? exec::LaneQueue<Command>::Lane::Background
                                     : exec::LaneQueue<Command>::Lane::Interactive);
        if (!r) return unexpected(r.error());
        facts += r.value();
    }

    // 提交（E3.1 writer 车道）：有在途批（异步形态）→ 本批留待下一拍（协作背压：
    // writer 慢 = 命令受理变慢 = 上游 429，内存有界）
    if (!pending_facts_.empty() && in_flight_ == nullptr && !shared_owner_closed()) {
        auto slot = std::make_shared<exec::BatchSlot>();
        slot->payload = std::make_shared<std::vector<events::EventEnvelope>>(
            std::move(pending_facts_));
        pending_facts_.clear();
        slot->last_seq = slot->payload->back().seq;
        if (post_to_loop_ != nullptr) {
            // writer 仍可能持有 slot；slot 存活不代表迁移源还在。只在本 loop 检查运行时令牌。
            auto life = async_lifetime();
            std::weak_ptr<exec::BatchSlot> weak = slot;
            slot->notify = [this, life, weak, post = post_to_loop_] {
                post([this, life, weak] {
                    if (life.expired()) return;
                    if (auto s = weak.lock()) complete_batch(std::move(s));
                });
            };
        }
        const auto target = store_->write_target();
        // Journal domains always require Durable, including grouped mode without receipts.
        const auto tier = durable_message_receipts_ ||
                                  std::holds_alternative<logdb::JournalWriteTarget>(target)
                              ? exec::WriteTier::Durable : tier_of(*slot->payload);
        exec::WriteBatch b{target, tier,
                           static_cast<uint64_t>(std::chrono::duration_cast<
                               std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count()),
                           slot, writer_credit_waiter_};
        auto* lane = writer_ != nullptr ? writer_ : &exec::default_writer_lane();
        if (receipt_timing_) slot->submitted_at_us = exec::writer_steady_us();
        if (!lane->try_submit(std::move(b))) {
            pending_facts_ = std::move(*slot->payload);   // 车道满：保留本批，等待 credit 或下一拍
            // Even if the writer released credit during try_submit, its posted handler
            // cannot run on this loop until we have parked the session here.
            set_receipt_writer_backpressured(true);
            return facts;
        }
        in_flight_ = std::move(slot);
        set_receipt_writer_backpressured(false);
        OLY_LOG_DEBUG(session, "session drain sid={} items={} facts={} async={}",
                      id_.str(), items.size(), facts, !block);
        if (block) {   // 阻塞形态（测试直连）：等待 writer 落盘 + 本线程收束完成
            auto slot_to_wait = in_flight_;
            {
                std::unique_lock lk(slot_to_wait->mu);
                slot_to_wait->cv.wait(lk, [&] {
                    return slot_to_wait->done.load(std::memory_order_acquire);
                });
            }
            complete_batch(std::move(slot_to_wait));
            if (receipt_write_error_) return unexpected(*receipt_write_error_);
        }
        return facts;
    }
    OLY_LOG_DEBUG(session, "session drain sid={} items={} facts={}", id_.str(),
                  items.size(), facts);
    return facts;
}

Result<MigratableState> SessionRuntime::export_migratable() const {
    if (durable_message_receipts_) {
        return unexpected(err("session:receipt-offline-only", "migration is disabled for receipt streams"));
    }
    // 在途批不可搬：完成回调绑定在源 loop，搬过去要么重复落盘、要么没人收束。
    if (in_flight_ != nullptr) {
        return unexpected(err("session:migrate-in-flight",
                              "in-flight batch must settle before export"));
    }
    // 待落盘事实也不可搬：它们的 seq 已在源侧分配，搬过去会与目标侧的
    // session.migrate.in 事实争同一个 seq（append 的连续性校验会直接失败）。
    if (!pending_facts_.empty()) {
        return unexpected(err("session:migrate-unsettled",
                              "pending facts must be flushed before export"));
    }
    MigratableState st;
    st.seen.assign(seen_order_.begin(), seen_order_.end());
    auto lanes = queue_.export_lanes();
    st.queued_interactive = std::move(lanes.first);
    st.queued_background = std::move(lanes.second);
    st.pending_facts = pending_facts_;
    st.reflection = reflection_;
    st.pending_reviews = pending_reviews_;
    st.retry_cmd = retry_cmd_;
    st.turn_inbox = turn_inbox_;
    st.step_inbox = step_inbox_;
    st.context_only = context_only_;
    st.turn = turn_;
    st.step = step_;
    st.manual_step = manual_step_;
    st.clock = clock_;   // 整体值拷贝：restore() 会丢千分比余数，时间轴会漂
    st.now_ms = now_ms_;
    st.last_activity_ms = last_activity_ms_;
    st.activity_pending = activity_pending_;
    st.perceived_seq = perceived_seq_;
    return st;
}

Result<void> SessionRuntime::import_migratable(MigratableState state) {
    if (durable_message_receipts_) {
        return unexpected(err("session:receipt-offline-only", "migration is disabled for receipt streams"));
    }
    // ── 阶段一：全量校验（只读；任一项不过都不动目标）────────────────
    if (in_flight_ != nullptr) {
        return unexpected(err("session:migrate-target-busy", "target has an in-flight batch"));
    }
    if (!queue_.empty() || !pending_facts_.empty() || !pending_reviews_.empty() ||
        retry_cmd_.has_value() || !drivers_.empty() || pre_step_) {
        return unexpected(err("session:migrate-target-dirty",
                              "target already holds unsettled work"));
    }
    for (const auto& c : reflection_) {
        if (!c.pending.empty()) {
            return unexpected(err("session:migrate-target-dirty",
                                  "target already holds pending reflection batches"));
        }
    }
    if (state.seen.size() > kSeenCap) {
        return unexpected(err("session:migrate-overflow", "seen set exceeds kSeenCap"));
    }
    {
        std::unordered_set<CommandId> uniq;
        uniq.reserve(state.seen.size());
        for (const auto& id : state.seen) {
            if (id.is_nil()) {
                return unexpected(err("session:migrate-bad-id", "nil command id in seen set"));
            }
            if (!uniq.insert(id).second) {
                return unexpected(err("session:migrate-bad-id", "duplicate command id in seen set"));
            }
        }
    }
    if (state.queued_interactive.size() > queue_.interactive_capacity() ||
        state.queued_background.size() > queue_.background_capacity()) {
        return unexpected(err("session:migrate-overflow", "queued commands exceed lane capacity"));
    }
    if (state.clock.rate_milli() < VirtualClock::kMinRateMilli ||
        state.clock.rate_milli() > VirtualClock::kMaxRateMilli) {
        return unexpected(err("session:migrate-bad-clock", "clock rate out of range"));
    }

    // ── 阶段二：提交（校验全过才动目标；半搬比不搬更糟）──────────────
    if (!queue_.import_lanes(std::move(state.queued_interactive),
                             std::move(state.queued_background))) {
        return unexpected(err("session:migrate-queue-reject", "lane import rejected"));
    }
    seen_.clear();
    seen_order_.assign(state.seen.begin(), state.seen.end());
    for (const auto& id : seen_order_) (void)seen_.insert(id);
    pending_facts_ = std::move(state.pending_facts);
    reflection_ = std::move(state.reflection);
    pending_reviews_ = std::move(state.pending_reviews);
    retry_cmd_ = std::move(state.retry_cmd);
    // 装配物逐个挂回（走 mount_driver 而不是整表赋值：驱动态要按 persona 回灌，
    // 否则迁移后的角色等于"满血重启"，与 P2 的确定性要求冲突）。
    for (auto& [pid, drv] : state.drivers) mount_driver(pid, std::move(drv));
    pre_step_ = std::move(state.pre_step);
    turn_inbox_ = std::move(state.turn_inbox);
    step_inbox_ = std::move(state.step_inbox);
    context_only_ = state.context_only;
    turn_ = state.turn;
    step_ = state.step;
    manual_step_ = state.manual_step;
    clock_ = state.clock;
    now_ms_ = state.now_ms;
    last_activity_ms_ = state.last_activity_ms;
    activity_pending_ = state.activity_pending;
    perceived_seq_ = state.perceived_seq;
    // committed 镜像不搬：store 才是权威（迁移后落点也可能换）。
    committed_seq_ = store_->committed_seq().value_or(0);
    OLY_LOG_INFO(session, "session migrate sid={} seen={} queued={} facts={} perceived={}", id_.str(),
                 seen_order_.size(), queue_.interactive_size() + queue_.background_size(),
                 pending_facts_.size(), perceived_seq_);
    return {};
}

Result<void> SessionRuntime::commit_pending_now() {
    if (pending_facts_.empty()) return {};
    std::vector<events::EventEnvelope> batch = std::move(pending_facts_);
    pending_facts_.clear();
    // 直接走 store（不经 writer 车道）：调用点都在迁移窗口内、且已确认无在途批，
    // 单写者不被打破；返回前必须已落盘，否则"交出状态"没有对应的审计事实。
    if (auto r = store_->append(batch); !r) {
        checkpoint_tainted_ = true;
        return unexpected(r.error());
    }
    committed_seq_ = store_->committed_seq().value_or(committed_seq_);
    return {};
}

Result<MigrationPlan> SessionRuntime::begin_migration(const std::uint32_t target_loop,
                                                     const domain::PrincipalId actor) {
    if (migrated_) {
        return unexpected(err("session:migrate-twice", "session already handed over"));
    }
    if (active_turns_ != 0) {
        return unexpected(err("session:migrate-busy", "session has an unfinished turn"));
    }
    auto st = export_migratable();
    if (!st) return unexpected(st.error());

    MigrationPlan plan;
    plan.state = std::move(*st);
    // 装配物一起交出：驱动是"谁会主动开口"的唯一来源，不搬 = 目标侧静默活着。
    plan.state.drivers = std::move(drivers_);
    plan.state.pre_step = std::move(pre_step_);
    plan.state_digest = migration::digest_migratable(plan.state);
    // cutoff = 迁移窗口的**流尾**，也就是即将写入的 out 事实自身的 seq。
    // 不能取"emit 前的 committed"（那是 out 的前一条），否则目标侧回显时
    // （emit in 之前读 committed）会与源侧差 1，两侧载荷永远对不上。
    plan.cutoff_seq = store_->committed_seq().value_or(0) + 1;

    // out 事实：id 留 nil，不污染幂等集（重放只把非 nil command 收进 command_ids）。
    // 属内部审计面，不外送 WS——订阅者关心的是会话内容，不是它被搬到哪个分片。
    const migration::OutPayload payload{plan.cutoff_seq, target_loop, plan.state_digest};
    Command cmd{};
    cmd.actor = actor;
    cmd.tick = now_ms_;
    emit_fact(events::EventKind::Fact, cmd, migration::kMigrateOut,
              migration::encode_out(payload));
    // 自检：emit 分配的 seq 必须等于交接单里承诺的 cutoff（同一条流、单写者，
    // 不一致 = 有别的写入者插进来，迁移窗口已被破坏，必须停而不是继续）。
    if (pending_facts_.empty() || pending_facts_.back().seq != plan.cutoff_seq) {
        checkpoint_tainted_ = true;
        pending_facts_.clear();
        return unexpected(err("session:migrate-seq-drift",
                              "out fact seq does not match the promised cutoff"));
    }
    auto w = commit_pending_now();
    if (!w) {
        // 落盘失败 = 迁移没有可审计的起点：不冻结、并把装配物搬回源侧，
        // 否则一次磁盘抖动就会让会话原地丢掉全部驱动（活着但没人说话）。
        drivers_ = std::move(plan.state.drivers);
        pre_step_ = std::move(plan.state.pre_step);
        return unexpected(w.error());
    }
    migrated_ = true;   // 冻结：此后受理即双写
    OLY_LOG_INFO(session,
                 "session migrate out sid={} cutoff={} target_loop={} seen={} queued={} digest={}",
                 id_.str(), plan.cutoff_seq, target_loop, plan.state.seen.size(),
                 plan.state.queued_interactive.size() + plan.state.queued_background.size(),
                 plan.state_digest.str().substr(0, 16));
    return plan;
}

Result<void> SessionRuntime::finish_migration(MigratableState state, const std::uint32_t from_loop,
                                             const domain::PrincipalId actor) {
    if (migrated_) {
        return unexpected(err("session:migrate-twice", "session already handed over"));
    }
    // 指纹先算：import 会消费 state，而 in 事实要带的正是这份指纹。
    const ContentId digest = migration::digest_migratable(state);
    auto r = import_migratable(std::move(state));
    if (!r) return unexpected(r.error());   // 校验不过 → 事件不落，不谎报迁移成功

    // cutoff 取 store 的当前提交位点：此时它应仍等于源侧 out 的 cutoff（迁移窗口内
    // 无人写这条流）。两侧载荷逐字相同 = 审计能直接断言"搬的是同一段历史"。
    const migration::InPayload payload{store_->committed_seq().value_or(0), from_loop, digest};
    Command cmd{};
    cmd.actor = actor;
    cmd.tick = now_ms_;
    emit_fact(events::EventKind::Fact, cmd, migration::kMigrateIn, migration::encode_in(payload));
    auto w = commit_pending_now();
    if (!w) {
        // 状态已搬、事实未落：这是迁移窗口里唯一不可恢复的半个状态（窗口不可半开）。
        // 明确 ERROR 并原样返回——调用方应停机排查，而不是重试（会被目标非干净拒绝）。
        OLY_LOG_ERROR(session, "session migrate in_fact_fail sid={} code={} what={}", id_.str(),
                      w.error().code, w.error().message);
        return unexpected(w.error());
    }
    OLY_LOG_INFO(session,
                 "session migrate in sid={} cutoff={} from_loop={} seen={} queued={} digest={}",
                 id_.str(), payload.cutoff_seq, from_loop, seen_order_.size(),
                 queue_.interactive_size() + queue_.background_size(),
                 digest.str().substr(0, 16));
    return {};
}

bool SessionRuntime::confirms_durability(const uint64_t seq) const noexcept {
    const auto durable = store_->durable_seq();
    return store_->sync_is_durable() && durable && *durable >= seq;
}

void SessionRuntime::release_confirmed_denials(const std::vector<events::EventEnvelope>& facts) {
    if (!durable_message_receipts_) return;
    for (const auto& e : facts) {
        if (e.kind != events::EventKind::Denied || e.type != "cmd.denied") continue;
        const auto it = receipt_claims_.find(e.command);
        if (it == receipt_claims_.end() || it->second.seq != e.seq || it->second.actor != e.actor) continue;
        const auto receipt = it->second;
        receipt_claims_.erase(it);
        if (receipt_retryable_drop_) {
            try {
                receipt_retryable_drop_(id_, receipt.id, receipt.actor, receipt.digest);
            } catch (...) {
                OLY_LOG_ERROR(session, "session receipt_drop_sink_threw sid={} seq={}", id_.str(), e.seq);
            }
        }
    }
}

void SessionRuntime::complete_batch(std::shared_ptr<exec::BatchSlot> slot) {
    if (slot == nullptr || slot != in_flight_ || !slot->done.load(std::memory_order_acquire)) return;
    // 回投回调与 quiesce 都可能收束同一 slot；只执行一次（不重复外送 on_commit）。
    if (slot->claimed.exchange(true)) return;
    const bool confirmed = slot->ok &&
        (!durable_message_receipts_ || (slot->payload != nullptr && !slot->payload->empty() &&
          slot->last_seq == slot->payload->back().seq && confirms_durability(slot->last_seq)));
    if (!confirmed) {
        checkpoint_tainted_ = true;
        const auto detail = slot->ok ? "writer acknowledgement did not reach the durable cursor"
                                     : slot->error;
        // A failed prefix cannot be skipped by later writes, in either receipt mode.
        receipt_write_error_ = err(slot->ok ? "session:receipt-unconfirmed" : "logdb:io", detail);
        OLY_LOG_ERROR(session, "session write_fail sid={} code=logdb:io what={}", id_.str(), detail);
    } else {
        committed_seq_ = std::max(committed_seq_, slot->last_seq);   // 镜像游标（时序后移）
        if (on_commit_ && slot->payload != nullptr) {
            try {
                on_commit_(*slot->payload);
            } catch (...) {
                OLY_LOG_ERROR(session, "session commit_sink_threw facts={}..{} still_committed=1",
                              slot->payload->front().seq, slot->payload->back().seq);
            }
        }
        if (receipt_timing_ && slot->submitted_at_us != 0 && slot->started_at_us != 0 &&
            slot->finished_at_us != 0) {
            OLY_LOG_INFO(session, "receipt_batch queue_us={} write_sync_us={} publish_us={} events={}",
                         slot->started_at_us - slot->submitted_at_us,
                         slot->finished_at_us - slot->started_at_us,
                         exec::writer_steady_us() - slot->finished_at_us, slot->payload->size());
        }
        if (slot->payload != nullptr) release_confirmed_denials(*slot->payload);
    }
    in_flight_.reset();
    if (confirmed && !receipt_write_error_) {
        reproject_if_settled();
        if (on_receipt_ready_ && receipt_ready_to_drain()) on_receipt_ready_();
    }
}

bool SessionRuntime::receipt_ready_to_drain() const noexcept {
    // A rejected writer submission waits for lane credit or the beat, not another ready turn.
    return !migrated_ && !receipt_write_error_ && !receipt_writer_backpressured_ &&
           !shared_owner_closed() && in_flight_ == nullptr &&
           (pending() > 0 || !pending_facts_.empty() || retry_cmd_);
}

void SessionRuntime::set_receipt_writer_backpressured(const bool backpressured) {
    if (!backpressured && !receipt_writer_backpressured_) return;
    receipt_writer_backpressured_ = backpressured;
    if (on_writer_parked_) on_writer_parked_(backpressured);
}

void SessionRuntime::run_ready_completions() {
    if (in_flight_ != nullptr) complete_batch(in_flight_);
}

void SessionRuntime::rebind_envelope(config::Envelope env) {
    if (shared_owner_closed()) return;
    envelope_ = env;
    // 收窄边界时已生效的值可能越界：clamp 立即把它们拉回承诺范围内。
    // 注意这不撤销历史 config.set——那时它合法，只是现在的边界更严；语义是
    // "承诺变了，生效视图跟着变"，与"拒绝新写入"是两件事。
    session_values_ = config::clamp(session_values_, envelope_);
    effective_ = config::finalize(session_values_, envelope_);
}

void SessionRuntime::freeze_shared_owner() noexcept {
    shared_frozen_ = true;
    if (active_turns_ != 0) checkpoint_tainted_ = true;
}

bool SessionRuntime::settle_shared_slot() {
    if (!shared_frozen_) return false;
    run_ready_completions();   // claim only; frozen completion cannot schedule another ready turn
    return in_flight_ == nullptr;
}

Result<void> SessionRuntime::quiesce() {
    return quiesce_impl(false);
}

Result<void> SessionRuntime::quiesce_impl(const bool shared_exclusive) {
    if (shared_owner_open_ != nullptr &&
        (!shared_exclusive || !shared_frozen_ || !shared_owner_closed() || in_flight_ != nullptr)) {
        return unexpected(err("session:journal-state", "shared settlement requires Host drain and owner barriers"));
    }
    // 停机收尾（pool.stop 之前、本 loop 线程）：writer 车道仍在运行，可安全同步等待。
    // ① 在途批：等 writer 落盘完成并收束（回投回调本线程执行，claimed 保证不重外送）。
    if (in_flight_ != nullptr) {
        auto& s = *in_flight_;
        std::unique_lock lk(s.mu);
        s.cv.wait(lk, [&s] { return s.done.load(std::memory_order_acquire); });
        lk.unlock();
        complete_batch(in_flight_);
    }
    if (receipt_write_error_) return unexpected(*receipt_write_error_);
    // ② 滞留事实（车道满被拒后保留的本批，或 rollback 重试残留）：直写收口。
    //    此时无在途批，store 独占，append = write_batch + sync 一次完成。
    if (!pending_facts_.empty()) {
        if (const auto r = store_->append(pending_facts_); !r) {
            checkpoint_tainted_ = true;
            if (durable_message_receipts_) receipt_write_error_ = r.error();
            return r;
        }
        if (durable_message_receipts_ && !confirms_durability(pending_facts_.back().seq)) {
            checkpoint_tainted_ = true;
            receipt_write_error_ = err("session:receipt-unconfirmed", "shutdown batch was not durably confirmed");
            return unexpected(*receipt_write_error_);
        }
        committed_seq_ = std::max(committed_seq_, pending_facts_.back().seq);
        if (on_commit_) {
            try {
                on_commit_(pending_facts_);
            } catch (...) {
                OLY_LOG_ERROR(session, "session quiesce_sink_threw sid={} facts={} still_committed=1",
                              id_.str(), pending_facts_.size());
            }
        }
        release_confirmed_denials(pending_facts_);
        OLY_LOG_DEBUG(session, "session quiesce sid={} flushed={}", id_.str(),
                      pending_facts_.size());
        // 跨压缩回滚若尚未重投影，保留标记，停机快照会跳过；此处不新增全链重放。
        pending_facts_.clear();
        set_receipt_writer_backpressured(false);
    }
    return {};
}

SessionRuntime::ShadowRead SessionRuntime::read_window(const uint64_t from_seq,
                                                       const std::size_t limit) const {
    ShadowRead out;
    const auto win = shadow_window();
    out.prune_before = win.prune_before(durable_head_);
    const auto got = store_->read_range(from_seq, limit);
    if (!got) {
        // 读失败不编造：返回空集（调用方按错误语义处理），不臆造 trace
        OLY_LOG_WARN(session, "session shadow_read fail sid={} code={}", id_.str(),
                     got.error().code);
        return out;
    }
    out.events.reserve(got.value().size());
    for (const auto& e : got.value()) {
        if (is_shadow_type(e.type) && win.pruned(e.seq, durable_head_)) {
            ++out.pruned_shadow;
            out.shadow_pruned = true;
            continue;   // 出窗观测面：不返回
        }
        out.events.push_back(e);
    }
    if (out.shadow_pruned) {
        OLY_LOG_DEBUG(session, "session shadow_pruned sid={} before={} n={}", id_.str(),
                      out.prune_before, out.pruned_shadow);
    }
    return out;
}

Result<SnapshotData> SessionRuntime::capture_snapshot() const {
    if (snap_dir_.empty()) return unexpected(err("session:snapshot-off", "snapshot dir not set"));
    if (checkpoint_tainted_) {
        return unexpected(err("session:snapshot-tainted", "checkpoint requires recovery"));
    }
    if (in_flight_ != nullptr || !pending_facts_.empty() || active_turns_ != 0 ||
        compact_open_ != 0 || reproject_pending_ || migrated_) {
        return unexpected(err("session:snapshot-busy", "session projection is not settled"));
    }
    const auto* sess = registry_->session(id_);
    const auto durable = store_->durable_seq();
    // 仅刷新页缓存也会推进 sync 游标；实际 fsync 锚点须同时对齐 loop 确认位点和已应用投影。
    if (!store_->sync_is_durable() || !durable || *durable != committed_seq_ ||
        store_->committed_seq() != durable || sess == nullptr || sess->head_seq != *durable + 1) {
        return unexpected(err("session:snapshot-unconfirmed", "no matching durable projection"));
    }

    SnapshotData s;
    s.seq = *durable;
    s.ticks = ticks_;
    s.messages = sess->messages;
    // P31：在场模式随快照走（锚之前的迁移不会被重放）；排序保证字节稳定
    s.presence.reserve(sess->presence.size());
    for (const auto& [k, pr] : sess->presence) s.presence.emplace_back(k, pr);
    std::sort(s.presence.begin(), s.presence.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    // P2：驱动态随快照物化。不写这一段，恢复后角色就是"满血"——成本项与提示板
    // state 槽一起变，产出的 prompt 与停机前不同（docs/04-engineering.md）。
    s.scoring.reserve(drivers_.size());
    for (const auto& [pid, driver] : drivers_) {
        ScoringState st;
        if (driver != nullptr && driver->export_scoring(st)) {
            s.scoring.emplace_back(pid, st);
        }
    }
    std::sort(s.scoring.begin(), s.scoring.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return s;
}

Result<ContentId> SessionRuntime::snapshot_now() const {
    auto data = capture_snapshot();
    if (!data) return unexpected(data.error());
    return write_snapshot(snap_dir_, *data);
}

const AutonomyDriver* SessionRuntime::autonomy_driver_of(
    const domain::PrincipalId persona) const noexcept {
    for (const auto& [pid, driver] : drivers_) {
        if (pid == persona) return driver.get();
    }
    return nullptr;
}

}   // namespace oly::session
