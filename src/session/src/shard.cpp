#include "oly/session/shard.hpp"

#include "oly/session/handoff.hpp"
#include "oly/session/migration.hpp"

#include "oly/codec/codec.hpp"

#include "oly/replica/replica.hpp"
#include "oly/tier/service.hpp"
#include "oly/tier/tier.hpp"

#include "oly/exec/beat_pump.hpp"
#include "oly/log/log.hpp"
#include "oly/logdb/journal_domain.hpp"
#include "oly/logdb/group_segment_log.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>

#include <algorithm>
#include <future>
#include <limits>
#include <utility>

namespace oly::session {
namespace {

// 拍延迟周期汇报节拍（E1.3 DEBUG 汇报）
constexpr uint64_t kBeatReportEvery = 512;
// Bound owner time per wake, even when producers continuously refill the inbox.
constexpr std::size_t kReadyInboxBudget = 64;
constexpr std::size_t kReadySessionBudget = 64;
constexpr std::size_t kWriterCreditBudget = 64;
constexpr std::size_t kDrainBudget = 64;
constexpr std::size_t kMaxPendingCreates = 64;
// 按需激活的全局上界（每分片）：键数限制恢复次数，命令数限制内存。
constexpr std::size_t kMaxActivationKeys = 1024;
constexpr std::size_t kMaxActivationDeliveries = 8192;
constexpr auto kCreateRetry = std::chrono::milliseconds(10);

// 停机收尾的单分片等待上界（秒）。正常路径是毫秒级（等一次在途批落盘）；
// 超时只可能意味着 loop 卡住，此时报 ERROR 继续停机——绝不把"杀不掉进程"当默认行为。
constexpr int kQuiesceWaitS = 10;

bool valid_shared_journal(const std::shared_ptr<logdb::JournalDomain>& journal,
                          const bool durable, const exec::WriterSink* writer,
                          const tier::TierService* tier, const replica::ReplicaService* replica) {
    return !journal || (durable && writer != nullptr && tier == nullptr && replica == nullptr);
}

// Control-plane rendezvous. A late handler may not start work after expiry; in
// the exclusive phase the shard also rechecks permission before every session.
template<class Work>
bool run_shared_owner(boost::asio::io_context& io, Work work) {
    if (io.stopped() || io.get_executor().running_in_this_thread()) return false;
    struct Barrier {
        std::promise<bool> result;
        std::atomic<bool> cancelled{false};
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kQuiesceWaitS);
    auto barrier = std::make_shared<Barrier>();
    auto done = barrier->result.get_future();
    boost::asio::post(io, [&io, barrier, deadline, work = std::move(work)] {
        const auto permitted = [&] {
            return !barrier->cancelled.load(std::memory_order_acquire) && !io.stopped() &&
                   std::chrono::steady_clock::now() < deadline;
        };
        try {
            barrier->result.set_value(permitted() && work(permitted));
        } catch (...) {
            barrier->result.set_exception(std::current_exception());
        }
    });
    if (done.wait_until(deadline) != std::future_status::ready) {
        barrier->cancelled.store(true, std::memory_order_release);
        return false;
    }
    return done.get();
}

// 单会话一拍 = 一个协程。**必须是自由函数按值收参，不能写成捕获型协程 lambda**：
// 捕获型 lambda 作为 co_spawn 的实参时是临时对象，表达式结束后即销毁；协程帧
// 保存的是指向它的 `this`——协程恢复时通过悬垂 `this` 读捕获变量，O2 下踩内存
// （Release 独有 SIGSEGV 的根因，详见 docs/04-engineering.md）。按值参数会被拷进协程帧，
// 生命周期与帧一致。门禁令牌见 tests/gate/gate_scan.hpp。
boost::asio::awaitable<void> tick_session(SessionRuntime* rt, std::weak_ptr<const bool> life,
                                           const uint64_t now_ms) {
    if (life.expired()) co_return;
    (void)co_await rt->async_on_tick(now_ms);
}

// 迁移窗口标记：构造置位、析构清除。两个阶段（源 loop / 目标 loop）的 lambda
// 共持同一个实例，最后一持者销毁时清除——失败路径因此不必逐个 done 前手工
// erase（漏一处就会留下永久的"搬迁中"，客户端永远重试不成功）。
struct MigrationMark {
    std::shared_ptr<exec::RcuKeySet> set;
    uint64_t key = 0;
    MigrationMark(std::shared_ptr<exec::RcuKeySet> s, const uint64_t k)
        : set(std::move(s)), key(k) {
        if (set != nullptr) (void)set->insert(key);
    }
    ~MigrationMark() {
        if (set != nullptr) (void)set->erase(key);
    }
    MigrationMark(const MigrationMark&) = delete;
    MigrationMark& operator=(const MigrationMark&) = delete;
};

}   // namespace

Result<std::unique_ptr<Shard>> Shard::create(const Deps deps) {
    if (!valid_shared_journal(deps.shared_session_journal, deps.durable_message_receipts,
                              deps.writer, deps.tier, deps.replica)) {
        return unexpected(err("session:journal-profile", "shared journal requires durable receipts, a writer and no legacy attach services"));
    }
    if (deps.group_session_journal &&
        (deps.shared_session_journal || deps.durable_message_receipts || deps.writer == nullptr ||
         deps.tier != nullptr || deps.replica != nullptr)) {
        return unexpected(err("session:journal-profile",
                              "grouped journal requires a writer, no durable receipts and no legacy attach services"));
    }
    // 堆式构造：拍泵协程捕获 this，地址必须稳定
    std::unique_ptr<Shard> s(
        new Shard(deps, Channel(deps.io.get_executor(), deps.inbox_capacity)));
    boost::asio::co_spawn(deps.io,
                          exec::beat_loop(std::chrono::milliseconds(deps.tick_period_ms),
                                          [raw = s.get(), life = std::weak_ptr{s->callback_life_}]
                                          (const uint64_t now) {
                                              if (!life.expired()) raw->on_beat(now);
                                          }),
                          boost::asio::detached);
    return s;
}

Shard::Shard(const Deps deps, Channel&& ch)
    : io_(deps.io),
      wheel_(),
      registry_(&deps.registry),
      identity_src_(std::move(deps.identity)),
      period_ms_(deps.tick_period_ms),
      store_root_(deps.store_root),
      snapshot_root_(deps.snapshot_root),
      shared_session_journal_(deps.shared_session_journal),
      group_session_journal_(deps.group_session_journal),
      replica_epoch_(deps.replica_epoch),
      inbox_(std::move(ch)),
      deps_writer_(deps.writer),
      envelope_(deps.envelope),
      memory_(deps.memory),
      memory_writer_(deps.memory_writer),
      reflection_policy_(deps.reflection_policy),
      tool_executor_(deps.tool_executor),
      tool_backend_(deps.tool_backend),
      snapshot_writer_(deps.snapshot_writer),
      snapshot_period_ms_(deps.snapshot_period_ms),
      quota_consume_(std::move(deps.quota_consume)),
      sink_(std::move(deps.sink)),
      tier_(deps.tier),
      replica_(deps.replica),
      rebuild_driver_(deps.rebuild_driver),
      rebuild_pre_step_(deps.rebuild_pre_step),
      autonomy_factory_(std::move(deps.autonomy_factory)),
      durable_message_receipts_(deps.durable_message_receipts),
      receipt_bootstrap_(deps.receipt_bootstrap),
      receipt_retryable_drop_(deps.receipt_retryable_drop),
      receipt_timing_(deps.durable_message_receipts && deps.receipt_timing) {
    // 三种形态都按预算回收空闲 runtime。共享/回执形态的读面由 API 侧的
    // on_session_evicted 同步释放，并在下一次激活时由 publish_receipt_bootstrap
    // 重新绑定（读面不持有被回收的运行态）。
    max_resident_ = deps.max_resident_sessions;
    on_session_evicted_ = std::move(deps.on_session_evicted);
    {
        writer_credit_waiter_ = std::make_shared<const exec::WriterCreditWaiter>(
            exec::WriterCreditWaiter{deps.writer_credit_owner,
                [executor = io_.get_executor(), owner = this, life = std::weak_ptr{callback_life_}]
                (const std::size_t lane) {
                    // Writer thread: never dereference owner. The enclosing pool keeps io alive
                    // through writer shutdown; only handlers on the owner loop inspect shard state.
                    if (life.expired()) return;
                    boost::asio::post(executor, [owner, life, lane] {
                        if (!life.expired()) owner->run_writer_credit(lane);
                    });
                }});
    }
}

Shard::~Shard() {
    // Stop the pool before destruction; invalidate any callbacks still queued in the io_context.
    callback_life_.reset();
}

void Shard::bind_receipt_dispatch(SessionRuntime::Deps& deps, const uint64_t key) {
    deps.receipt_timing = receipt_timing_;
    deps.on_receipt_ready = [this, key] { on_receipt_batch_confirmed(key); };
    deps.writer_credit_waiter = writer_credit_waiter_;
    // Both receipt modes use the same physical lane and owner continuation.
    const auto lane = deps.writer != nullptr ? deps.writer->lane_of(deps.store.write_target()) : 0;
    deps.on_writer_parked = [this, lane, key](const bool parked) {
        set_writer_parked(lane, key, parked);
    };
}

Result<std::shared_ptr<logdb::StreamLog>> Shard::open_store(const domain::SessionId id) {
    const events::StreamRef stream{events::StreamKind::Session, id.bytes()};
    if (shared_session_journal_) return shared_session_journal_->bind(stream);
    if (group_session_journal_) return group_session_journal_->bind(stream);
    auto store = logdb::SegmentStore::open(store_root_ / id.str(), stream, 0);
    if (!store) return unexpected(store.error());
    return std::shared_ptr<logdb::StreamLog>(std::make_shared<logdb::SegmentStore>(std::move(*store)));
}

Result<SessionRuntime*> Shard::open_session(const domain::SessionId id, const uint64_t now_ms) {
    if (sessions_.contains(SessionRuntime::key(id))) {
        return unexpected(err("session:exists", "already on this shard"));
    }
    auto store = open_store(id);
    if (!store) return unexpected(store.error());
    const auto& log = **store;
    if (log.head_seq() != 0 || log.committed_seq() || log.durable_seq()) {
        return recover_session_impl(id, now_ms, /*offline_bootstrap=*/true, std::move(*store));
    }
    return create_session_impl(id, now_ms, std::move(*store));
}

Result<SessionRuntime*> Shard::create_session(const domain::SessionId id, const uint64_t now_ms) {
    if (journal_backed()) {
        return unexpected(err("session:journal-offline-only", "journal creation requires offline Host bootstrap"));
    }
    return create_session_impl(id, now_ms);
}

Result<SessionRuntime*> Shard::create_session_impl(const domain::SessionId id, const uint64_t now_ms,
                                                     std::shared_ptr<logdb::StreamLog> owned) {
    const uint64_t k = SessionRuntime::key(id);
    if (sessions_.contains(k)) return unexpected(err("session:exists", "already on this shard"));
    if (!ensure_resident_slot(/*allow_overcommit=*/false)) {
        return unexpected(err("session:resident-capacity",
                              "resident runtime budget reached; no idle session to reclaim"));
    }
    if (!owned) {
        auto store = open_store(id);
        if (!store) return unexpected(store.error());
        owned = std::move(*store);
    }

    SessionRuntime::Deps d{*registry_, *owned, wheel_, period_ms_, snapshot_root_ / id.str(),
                           identity_src_};
    if (journal_backed()) d.shared_owner_open = &shared_owner_open_;
    d.envelope = envelope_;
    d.memory = memory_;
    d.memory_writer = memory_writer_;
    d.reflection_policy = reflection_policy_;
    d.tool_executor = tool_executor_;
    d.tool_backend = tool_backend_;
    d.quota_consume = quota_consume_;   // C1：准入早退（空 = 旁路）
    d.durable_message_receipts = durable_message_receipts_;
    d.receipt_retryable_drop = receipt_retryable_drop_;
    d.writer = deps_writer_;
    bind_receipt_dispatch(d, k);
    d.post_to_loop = [io = &io_](std::function<void()> fn) {   // 完成回本 loop（05 §3）
        boost::asio::post(*io, std::move(fn));
    };
    if (sink_) {   // 空 sink 不挂钩子：on_commit 在 append 与 clear 之间调用，
                   // 空包装器会抛 bad_function_call → 批滞留 → seq 永久失配
        d.on_commit = [sink = sink_](const std::vector<events::EventEnvelope>& facts) {
            for (const auto& e : facts) sink(e);
        };
    }
    auto rt = SessionRuntime::create(id, d, now_ms);
    if (!rt) return unexpected(rt.error());

    auto up = std::make_unique<SessionRuntime>(std::move(rt.value()));
    SessionRuntime* raw = up.get();
    sessions_.emplace(k, std::move(up));
    resident_count_.fetch_add(1, std::memory_order_relaxed);
    session_ring_.insert(k);
    stores_.emplace(k, owned);
    publish_receipt_bootstrap(id, owned, {});
    resident_.insert(k);   // 驻留读面：此后任意线程可见"在这一片"
    touch_resident(k);
    attach_tier(id, owned);      // 归档登记（空服务 = no-op）
    attach_replica(id, owned);   // 复制登记（空服务 = no-op）
    attach_autonomy_for_session(id);   // 共享模式：激活即装配决策驱动
    OLY_LOG_DEBUG(session, "session create sid={} load={}", id.str(), sessions_.size());
    return raw;
}

Result<SessionRuntime*> Shard::recover_session(const domain::SessionId id, const uint64_t now_ms) {
    return recover_session_impl(id, now_ms, false);
}

Result<SessionRuntime*> Shard::recover_session_impl(const domain::SessionId id, const uint64_t now_ms,
                                                     const bool offline_bootstrap,
                                                     std::shared_ptr<logdb::StreamLog> owned) {
    if (journal_backed() && !offline_bootstrap) {
        return unexpected(err("session:journal-offline-only", "journal recovery requires offline Host bootstrap"));
    }
    if (durable_message_receipts_ && !offline_bootstrap) {
        return unexpected(err("session:receipt-offline-only", "receipt recovery requires offline Host bootstrap"));
    }
    const uint64_t k = SessionRuntime::key(id);
    if (sessions_.contains(k)) return unexpected(err("session:exists", "already on this shard"));
    // 恢复是命令驱动的激活路径：命令已受理，允许有限超额，由后续拍回收到预算内。
    if (!ensure_resident_slot(/*allow_overcommit=*/true)) {
        return unexpected(err("session:resident-capacity",
                              "resident runtime budget reached; activation backpressured"));
    }
    if (!owned) {
        auto store = open_store(id);
        if (!store) return unexpected(store.error());
        owned = std::move(*store);
    }
    if (durable_message_receipts_ && !(journal_backed() &&
                                       shared_owner_open_.load(std::memory_order_acquire))) {
        // Startup recovery re-proves the prefix under exclusive ownership. A live
        // creation recovered here was just committed through the writer lane, whose
        // success already established the same sync evidence.
        if (const auto synced = owned->sync_recovered_prefix(); !synced) {
            return unexpected(synced.error());
        }
    }

    SessionRuntime::Deps d{*registry_, *owned, wheel_, period_ms_, snapshot_root_ / id.str(),
                           identity_src_};
    if (journal_backed()) {
        d.shared_owner_open = &shared_owner_open_;
        d.live_shared_recovery = shared_owner_open_.load(std::memory_order_acquire);
    }
    d.durable_message_receipts = durable_message_receipts_;
    d.receipt_retryable_drop = receipt_retryable_drop_;
    // 与 create_session 同一套装配：恢复会话若漏接 writer/post_to_loop，会退到
    // default_writer_lane（失去本分片的组提交归属）且完成回调不回本 loop——
    // 表现为恢复后的会话写路径与新建会话不一致（P25 预算表之外）。
    d.writer = deps_writer_;
    bind_receipt_dispatch(d, k);
    // 恢复路径必须带上 envelope：恢复后的会话与新建会话使用同一包络钳制
    // （运营下发的包络对"重启后的会话"失效）。与 create_session 对齐。
    d.envelope = envelope_;
    d.memory = memory_;
    d.memory_writer = memory_writer_;
    d.reflection_policy = reflection_policy_;
    d.tool_executor = tool_executor_;
    d.tool_backend = tool_backend_;
    d.quota_consume = quota_consume_;   // C1：与 create_session 对齐（恢复路径不得漏接）
    d.post_to_loop = [io = &io_](std::function<void()> fn) {
        boost::asio::post(*io, std::move(fn));
    };
    if (sink_) {   // 空 sink 不挂钩子：on_commit 在 append 与 clear 之间调用，
                   // 空包装器会抛 bad_function_call → 批滞留 → seq 永久失配
        d.on_commit = [sink = sink_](const std::vector<events::EventEnvelope>& facts) {
            for (const auto& e : facts) sink(e);
        };
    }
    std::vector<MessageReceipt> receipts;
    auto rt = SessionRuntime::recover_impl(id, std::move(d), now_ms,
                                            durable_message_receipts_ ? &receipts : nullptr);
    if (!rt) return unexpected(rt.error());

    auto up = std::make_unique<SessionRuntime>(std::move(rt.value()));
    SessionRuntime* raw = up.get();
    sessions_.emplace(k, std::move(up));
    resident_count_.fetch_add(1, std::memory_order_relaxed);
    session_ring_.insert(k);
    stores_.emplace(k, owned);
    publish_receipt_bootstrap(id, owned, receipts);
    resident_.insert(k);
    touch_resident(k);
    attach_tier(id, owned);      // 恢复同样可归档（重启后从 sink 游标续接）
    attach_replica(id, owned);   // 恢复同样可复制（游标从备份侧派生）
    attach_autonomy_for_session(id);   // 启动发现/在线建流：恢复完成即装配驱动
    OLY_LOG_DEBUG(session, "session recover sid={} load={}", id.str(), sessions_.size());
    return raw;
}

void Shard::publish_receipt_bootstrap(const domain::SessionId id,
                                      std::shared_ptr<logdb::StreamLog> store,
                                      const std::vector<MessageReceipt>& receipts) {
    if (!durable_message_receipts_ || !receipt_bootstrap_) return;
    // Both call sites checked fsync and cursor alignment. No historical event goes to sink_.
    const auto next = store->head_seq();
    receipt_bootstrap_(id, next, receipts, std::move(store));
}

bool Shard::post(const domain::SessionId to, Command cmd, const bool background,
                 AdmissionCallback admitted) {
    // 线程安全受理（有界，满即拒 = 背压 01 §4）；通道签名 void(ec, Delivery)：
    // 消息显式携带 ec 槽位（本版 asio try_send 无计数参数）。
    // 投递与 pump_inbox 的接收互斥：channel 非线程安全（见 inbox_mu_ 注释）。
    const std::lock_guard lk(inbox_mu_);
    if (shared_owner_closed() || stopping_.load(std::memory_order_acquire)) return false;
    // 非驻留会话要靠激活队列承载；队列满时在入口显式拒绝（429），
    // 不让命令进入通道后再被静默丢弃。resident_ 是跨线程 RCU 读面。
    if (!resident_.contains(SessionRuntime::key(to)) &&
        activation_backlog_.load(std::memory_order_relaxed) >= kMaxActivationDeliveries) {
        return false;
    }
    const uint64_t arrived = receipt_timing_ && cmd.action == CmdAction::SendMessage &&
                                     !cmd.receipt_digest.is_nil()
                                 ? exec::writer_steady_us() : 0;
    if (!inbox_.try_send(boost::system::error_code{},
                         Delivery{to, std::move(cmd), background, arrived, std::move(admitted)})) return false;
    // 两种调度模式都立即唤醒 owner：交互延迟不再等一拍。run_ready 有预算，
    // 处理不完会自行续投；拍泵仍是兜底（丢唤醒/完成通知）。
    schedule_ready_locked();
    return true;
}

void Shard::schedule_ready_locked() {
    if (ready_posted_ || stopping_.load(std::memory_order_acquire)) return;
    try {
        boost::asio::post(io_, [this, life = std::weak_ptr{callback_life_}] {
            if (!life.expired()) run_ready();
        });
        ready_posted_ = true;
    } catch (...) {
        // The inbox already owns the delivery. Leave the bit clear and let the beat retry it.
        OLY_LOG_ERROR(session, "receipt_ready post_failed");
    }
}

void Shard::note_ready(const uint64_t key) {
    auto [it, inserted] = ready_keys_.insert(key);
    if (!inserted) return;
    try {
        ready_sessions_.push_back(key);
    } catch (...) {
        ready_keys_.erase(it);
        throw;
    }
}

void Shard::on_receipt_batch_confirmed(const uint64_t key) {
    if (shared_owner_closed() || stopping_.load(std::memory_order_acquire)) return;
    try {
        note_ready(key);
        const std::lock_guard lk(inbox_mu_);
        schedule_ready_locked();
    } catch (...) {
        // The batch is already confirmed. Leave further work to the beat rather than
        // letting a continuation failure escape the completion handler and stop the loop.
        OLY_LOG_ERROR(session, "receipt_ready continuation_failed sid_key={}", key);
    }
}

void Shard::run_ready() {
    if (shared_owner_closed() || stopping_.load(std::memory_order_acquire)) return;
    try {
        pump_inbox(kReadyInboxBudget);
        // Consume only this turn's work. Any continuation goes to the tail and yields to io_.
        drain_ready_sessions(kReadySessionBudget);
    } catch (...) {
        OLY_LOG_ERROR(session, "receipt_ready owner_fault");
    }

    // A producer either queued before this final check or observes the cleared bit itself.
    const std::lock_guard lk(inbox_mu_);
    ready_posted_ = false;
    if (inbox_.ready() || !ready_sessions_.empty() || !pending_activation_.empty()) {
        schedule_ready_locked();
    }
}

void Shard::drain_ready_sessions(const std::size_t budget) {
    auto remaining = std::min(budget, ready_sessions_.size());
    while (remaining-- > 0) {
        const auto key = ready_sessions_.front();
        ready_sessions_.pop_front();
        ready_keys_.erase(key);
        const auto it = sessions_.find(key);
        if (it == sessions_.end() || !it->second->receipt_ready_to_drain()) continue;
        auto& rt = *it->second;
        if (const auto r = rt.drain_async(kDrainBudget); !r) {
            OLY_LOG_ERROR(session, "session drain_fail sid_key={} code={} reg_head={}", key,
                          r.error().code, rt.session().head_seq);
        } else if (rt.receipt_ready_to_drain()) {
            note_ready(key);  // e.g. commands with no facts left more work and no writer callback
        }
    }
}

void Shard::ParkedWriterLane::erase(const uint64_t key) {
    const auto it = keys.find(key);
    if (it == keys.end()) return;
    fifo.erase(it->second);
    keys.erase(it);
}

void Shard::set_writer_parked(const std::size_t lane, const uint64_t key, const bool parked) {
    if (!parked) {
        const auto it = parked_writer_lanes_.find(lane);
        if (it != parked_writer_lanes_.end()) it->second.erase(key);
        return;
    }
    try {
        auto& queue = parked_writer_lanes_[lane];
        auto [it, inserted] = queue.keys.try_emplace(key);
        if (!inserted) return;
        try {
            it->second = queue.fifo.insert(queue.fifo.end(), key);
        } catch (...) {
            queue.keys.erase(it);
            throw;
        }
    } catch (...) {
        // Pending facts still belong to the runtime; the beat can retry submission and parking.
        OLY_LOG_ERROR(session, "writer_credit park_failed lane={} sid_key={}", lane, key);
    }
}

void Shard::run_writer_credit(const std::size_t lane, const bool continuation) {
    if (shared_owner_closed() || stopping_.load(std::memory_order_acquire)) return;
    const auto it = parked_writer_lanes_.find(lane);
    if (it == parked_writer_lanes_.end()) return;
    auto& queue = it->second;
    if (queue.continuation_posted && !continuation) return;
    queue.continuation_posted = false;
    try {
        for (std::size_t budget = kWriterCreditBudget; budget > 0 && !queue.fifo.empty(); --budget) {
            const auto key = queue.fifo.front();
            const auto found = sessions_.find(key);
            if (found == sessions_.end() || !found->second->receipt_writer_backpressured_ ||
                found->second->pending_facts_.empty() || found->second->in_flight_ != nullptr ||
                found->second->receipt_write_error_) {
                queue.erase(key);
                continue;
            }
            auto& rt = *found->second;
            // Retry only the retained facts, not later commands. Capacity is a hint, not a grant.
            if (const auto r = rt.drain_async(0); !r) {
                queue.erase(key);
                OLY_LOG_ERROR(session, "writer_credit drain_failed lane={} sid_key={} code={}",
                              lane, key, r.error().code);
            } else if (rt.receipt_writer_backpressured_) {
                // Still full: try_submit re-registered the waiter. Keep this key at the head.
                return;
            }
            // Acceptance unlinks the key synchronously, whether from this wake or the beat.
        }
        if (!queue.fifo.empty()) {
            boost::asio::post(io_, [this, life = std::weak_ptr{callback_life_}, lane] {
                if (!life.expired()) run_writer_credit(lane, /*continuation=*/true);
            });
            queue.continuation_posted = true;
        }
    } catch (...) {
        OLY_LOG_ERROR(session, "writer_credit owner_fault lane={}", lane);
    }
}

void Shard::on_beat(const uint64_t now_ms) {
    if (shared_owner_closed() || stopping_.load(std::memory_order_acquire)) return;   // 停机收尾中：不再提交新批
    last_beat_ms_ = now_ms;   // D1：新会话时间锚 = 本分片拍域当前时刻（单调）
    const auto t0 = std::chrono::steady_clock::now();

    // Inbox and writer continuations share a bounded owner turn in both modes.
    pump_inbox(kReadyInboxBudget);

    for (const auto due : wheel_.advance(now_ms)) {
        due_seen_.fetch_add(1, std::memory_order_relaxed);
        const auto it = sessions_.find(due);
        if (it == sessions_.end()) continue;
        // E3.2：拍驱动走 async_on_tick（driver 可 co_await 网关；未绑定执行器时
        // async_tick 回退同步 on_tick，语义不变）。co_spawn 在本 loop 上执行，
        // 决策结果入背景道后由下一拍 pending 排空兜底（延迟 ≤ 1 拍）。
        auto* rt = it->second.get();
        // A-EX 项 3（有界并发）：**不需要额外守卫**——不重入已由自续登记位置保证。
        //
        // 审查原判是「每拍到点就 co_spawn，驱动等网关 8s 而周期 100ms → 同一会话
        // 堆叠在飞 tick 协程」。取证推翻了这个判断：`async_on_tick` 的自续登记在
        // **尾部**（全部 co_await 结束后才 `wheel_->insert`），所以在飞期间该 key
        // 根本不在轮式索引里，`advance()` 不会返回它 → 物理上不可能 spawn 第二拍。
        // 实测（tests/golden/test_beat_backpressure.cpp）：慢驱动 300ms + 周期 50ms
        // 下 ticks 恒等于 due（约 11），而非跟墙钟发散的 ~70。
        //
        // 故此处**不加 tick_in_flight 跳拍分支**：那条分支永远走不到（实测停用它
        // 后用例仍全绿），加了就是无覆盖的死代码。真正的风险是「把自续登记提前到
        // spawn 之前」（看似更及时），那会立刻引入堆叠——该不变量已由上述用例钉住
        // （`due == ticks`），任何改动把它破坏都会红。
        boost::asio::co_spawn(io_, tick_session(rt, rt->async_lifetime(), now_ms),
                              boost::asio::detached);
        auto dr = rt->drain_async(64);   // 唤醒即批（E3.1：受理异步，完成回 loop）
        if (!dr) {
            OLY_LOG_ERROR(session, "session drain_fail sid_key={} code={} reg_head={}", due,
                          dr.error().code, rt->session().head_seq);
        }
    }
    // 入站命令不必等轮式拍：先消费 inbox 刚收集的就绪键（两种模式同一路径）。
    // 其余会话只做有界轮转补漏，不再每拍扫描全部驻留会话——固定活跃数时，
    // 拍成本不随休眠会话总数增长（P-D）。
    drain_ready_sessions(kReadySessionBudget);
    constexpr std::size_t kFallbackScanBudget = 256;
    for (std::size_t i = 0; i < kFallbackScanBudget; ++i) {
        auto it = fallback_has_cursor_
                      ? session_ring_.upper_bound(fallback_cursor_key_)
                      : session_ring_.begin();
        if (it == session_ring_.end()) {
            fallback_has_cursor_ = false;
            break;
        }
        const auto key = *it;
        fallback_cursor_key_ = key;
        fallback_has_cursor_ = true;
        const auto found = sessions_.find(key);
        if (found == sessions_.end()) continue;
        auto& rt = *found->second;
        // A dropped completion notification must not strand a confirmed slot, even if
        // the wheel is paused and no new commands are pending.
        const bool completion_ready = rt.in_flight_ != nullptr &&
            rt.in_flight_->done.load(std::memory_order_acquire);
        if (rt.pending() > 0 || !rt.pending_facts_.empty() || completion_ready) {
            (void)rt.drain_async(64);
        }
    }

    // 常驻预算收口：每拍最多回收一批，避免把收口成本堆在单拍。
    // 所有形态共用同一预算；段/共享/分组只在回收时释放的句柄类型不同。
    if (max_resident_ != 0 && sessions_.size() > max_resident_) {
        constexpr std::size_t kEvictionsPerBeat = 8;
        for (std::size_t i = 0; i < kEvictionsPerBeat && sessions_.size() > max_resident_; ++i) {
            if (!evict_one_idle()) {
                OLY_LOG_WARN_RATE(94, 4, session,
                                  "resident budget exceeded resident={} limit={} no_idle=true",
                                  sessions_.size(), max_resident_);
                break;
            }
        }
    }

    const auto ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    beat_ms_.push(ms);
    OLY_LOG_TRACE(session, "session beat ms={:.3f} due={} sessions={}", ms,
                  due_seen_.load(std::memory_order_relaxed), sessions_.size());
    sweep_snapshots(now_ms);
    if (++beats_ % kBeatReportEvery == 0) {   // 周期 p99 汇报（E1.3：有界环数据源）
        OLY_LOG_DEBUG_RATE(41, 1, session,
                           "session beat_p99 ms={:.3f} p50={:.3f} n={} sessions={}",
                           beat_ms_.percentile(0.99), beat_ms_.percentile(0.50),
                           beat_ms_.size(), sessions_.size());
    }
}

// R2 周期快照：每 period 起一轮扫描，逐拍只提交 kSnapshotsPerSweep 份。
// 为什么按拍轮转而不是"所有会话一起拍"：捕获是 O(该会话投影) 的 memcpy，若同一拍
// 对全部会话做，单拍耗时就随会话数线性上升（正是 1k→100k 曲线要平坦的那个量）。
// 轮转把成本摊平：单拍上界 = 预算 × 单个会话投影，与会话总数无关。
void Shard::sweep_snapshots(const uint64_t now_ms) {
    constexpr std::size_t kSnapshotsPerSweep = 1;
    if (snapshot_writer_ == nullptr || snapshot_period_ms_ == 0) return;

    if (!snapshot_round_active_) {
        if (now_ms < next_snapshot_ms_) return;
        snapshot_round_active_ = true;
        snapshot_has_cursor_ = false;
        next_snapshot_ms_ = now_ms + snapshot_period_ms_;
    }

    std::size_t budget = kSnapshotsPerSweep;
    while (budget-- > 0) {
        auto it = snapshot_has_cursor_
                      ? session_ring_.upper_bound(snapshot_cursor_key_)
                      : session_ring_.begin();
        if (it == session_ring_.end()) {
            snapshot_round_active_ = false;
            snapshot_has_cursor_ = false;
            break;
        }
        const auto key = *it;
        const auto found = sessions_.find(key);
        if (found == sessions_.end()) {
            snapshot_cursor_key_ = key;
            snapshot_has_cursor_ = true;
            continue;
        }
        auto* rt = found->second.get();
        if (!rt->has_new_snapshot_anchor()) {
            snapshot_cursor_key_ = key;
            snapshot_has_cursor_ = true;
            continue;
        }
        auto data = rt->capture_snapshot();   // 检查在拷贝前，无等待、无哈希、无 IO
        if (!data) {                          // 本轮跳过，不推进投递水位
            snapshot_cursor_key_ = key;
            snapshot_has_cursor_ = true;
            continue;
        }
        const auto seq = data->seq;
        if (!snapshot_writer_->try_post(rt->snapshot_dir(), std::move(*data))) {
            // 队列满（写者跟不上）：不推进位点，本轮停手，下一轮重试。
            // 快照是加速器 —— 这里绝不等待、绝不回压会话 loop。
            break;
        }
        snapshot_cursor_key_ = key;
        snapshot_has_cursor_ = true;
        rt->note_snapshot_enqueued(seq);
    }
}

SessionRuntime* Shard::session(const domain::SessionId id) noexcept {
    const auto it = sessions_.find(SessionRuntime::key(id));
    return it == sessions_.end() ? nullptr : it->second.get();
}

bool Shard::drop_session(const domain::SessionId id) {
    const uint64_t k = SessionRuntime::key(id);
    // 先注销归档/复制：在途 pass 已持有 store 的 shared_ptr，注销后仍能安全读完
    // 本代段存储（不会悬垂，也不会把"已摘除的会话"继续往外送）。
    const auto key = events::stream_key(events::StreamRef{events::StreamKind::Session, id.bytes()});
    if (tier_ != nullptr) (void)tier_->detach(key);
    if (replica_ != nullptr) (void)replica_->detach(key);
    // 顺序不可交换：runtime 持有 store 指针与完成回调，先析构 runtime 才能安全释放 store。
    const auto rt = sessions_.find(k);
    const bool removed = rt != sessions_.end();
    if (removed) {
        rt->second->set_receipt_writer_backpressured(false);
        sessions_.erase(rt);
        resident_count_.fetch_sub(1, std::memory_order_relaxed);
        session_ring_.erase(k);
    }
    stores_.erase(k);
    if (removed) {
        resident_.erase(k);   // 与 sessions_ 同步摘除驻留标记
        wheel_.remove(k);     // 摘槽：否则回收后的 key 仍会每拍到期并被跳过
        untouch_resident(k);
        // API 侧的 StreamReader/回执索引不是 runtime 的成员；不同步释放就会
        // 把已回收会话的读面句柄留在缓存里。迁移/交接路径由同一钩子按需处理。
        notify_evicted(id);
    }
    return removed;
}

void Shard::notify_evicted(const domain::SessionId id) {
    if (!on_session_evicted_) return;
    on_session_evicted_(std::span<const domain::SessionId>{&id, 1});
}

void Shard::notify_evicted(const std::span<const domain::SessionId> ids) {
    if (on_session_evicted_ && !ids.empty()) on_session_evicted_(ids);
}

void Shard::touch_resident(const uint64_t key) {
    const auto it = residency_pos_.find(key);
    if (it != residency_pos_.end()) {
        residency_lru_.splice(residency_lru_.end(), residency_lru_, it->second);
        return;
    }
    residency_lru_.push_back(key);
    residency_pos_.emplace(key, std::prev(residency_lru_.end()));
}

void Shard::untouch_resident(const uint64_t key) noexcept {
    const auto it = residency_pos_.find(key);
    if (it == residency_pos_.end()) return;
    residency_lru_.erase(it->second);
    residency_pos_.erase(it);
}

bool Shard::evict_one_idle() {
    if (!residency_limited()) return false;
    // 从最久未触及的一端找；候选必须无任何未收口工作。quiesce 之后再判一次：
    // 收口本身可能产生待落盘事实，不能把"刚要写"的 runtime 摘掉。
    for (auto it = residency_lru_.begin(); it != residency_lru_.end();) {
        const auto key = *it;
        const auto found = sessions_.find(key);
        if (found == sessions_.end()) {
            it = residency_lru_.erase(it);
            residency_pos_.erase(key);
            continue;
        }
        auto& rt = *found->second;
        if (!rt.evictable()) {
            ++it;
            continue;
        }
        if (const auto q = rt.quiesce(); !q) {
            // 引导期（共享 owner 尚未开放）quiesce 会拒绝；只要 evictable()
            // 仍成立就没有未收口工作，可以安全摘除。否则保留到下一拍。
            if (!rt.evictable()) {
                OLY_LOG_WARN(session, "resident evict quiesce_failed sid_key={} code={}", key,
                             q.error().code);
                ++it;
                continue;
            }
        }
        if (!rt.evictable()) {
            ++it;
            continue;
        }
        const auto id = rt.id();
        (void)drop_session(id);
        return true;
    }
    return false;
}

bool Shard::ensure_resident_slot(const bool allow_overcommit) {
    if (!residency_limited()) return true;
    constexpr std::size_t kActivationOvercommit = 64;
    while (sessions_.size() >= max_resident_) {
        if (evict_one_idle()) continue;
        return allow_overcommit && sessions_.size() < max_resident_ + kActivationOvercommit;
    }
    return true;
}

void Shard::queue_for_activation(Delivery&& d) {
    const auto key = SessionRuntime::key(d.sid);
    auto it = pending_activation_.find(key);
    if (it == pending_activation_.end()) {
        if (pending_activation_.size() >= kMaxActivationKeys ||
            pending_activation_deliveries_ >= kMaxActivationDeliveries) {
            OLY_LOG_WARN_RATE(92, 4, session,
                              "activation backlog full sid={} dropped", d.sid.str());
            report_admission(d, SessionRuntime::Enqueue::InteractiveFull);
            return;
        }
        it = pending_activation_.try_emplace(key).first;
    } else if (pending_activation_deliveries_ >= kMaxActivationDeliveries) {
        OLY_LOG_WARN_RATE(92, 4, session,
                          "activation backlog full sid={} dropped", d.sid.str());
        report_admission(d, SessionRuntime::Enqueue::InteractiveFull);
        return;
    }
    try {
        it->second.push_back(std::move(d));
        ++pending_activation_deliveries_;
        activation_backlog_.store(pending_activation_deliveries_, std::memory_order_relaxed);
    } catch (...) {
        OLY_LOG_ERROR(session, "activation queue push failed sid_key={}", key);
        report_admission(d, SessionRuntime::Enqueue::Unavailable);
    }
}

void Shard::activate_pending() {
    // 冷会话首次触达是 100k 规模的主要尾延迟来源：每次唤醒恢复一批，
    // 而不是每拍只恢复一个。单批仍有限，避免一次唤醒长时间占住 owner loop。
    constexpr std::size_t kMaxActivationsPerPump = 32;
    for (std::size_t budget = kMaxActivationsPerPump;
         budget > 0 && !pending_activation_.empty(); --budget) {
        auto it = pending_activation_.begin();
        const auto key = it->first;
        auto queued = std::move(it->second);
        pending_activation_.erase(it);
        pending_activation_deliveries_ -= queued.size();
        activation_backlog_.store(pending_activation_deliveries_, std::memory_order_relaxed);
        activation_requested_.erase(key);   // 本次恢复已覆盖读面/写面的激活请求

        auto found = sessions_.find(key);
        if (found == sessions_.end()) {
            const auto sid = queued.front().sid;
            if (registry_->session(sid) == nullptr) {
                OLY_LOG_WARN_RATE(93, 4, session,
                                  "activation unknown session sid={} dropped", sid.str());
                for (auto& delivery : queued) report_admission(delivery, SessionRuntime::Enqueue::Unavailable);
                continue;
            }
            // 段模式按需恢复：快照 + 尾重放。共享/回执形态在 post 入口已拒绝。
            auto opened = open_session(sid, last_beat_ms_);
            if (!opened) {
                OLY_LOG_WARN(session, "activation open failed sid={} err={}", sid.str(),
                             opened.error().message);
                for (auto& delivery : queued) report_admission(delivery, SessionRuntime::Enqueue::Unavailable);
                continue;
            }
            found = sessions_.find(key);
            if (found == sessions_.end()) {
                for (auto& delivery : queued) report_admission(delivery, SessionRuntime::Enqueue::Unavailable);
                continue;
            }
        }
        auto& rt = *found->second;
        touch_resident(key);
        bool ready = false;
        for (auto& d : queued) {
            if (d.arrived_at_us != 0) {
                OLY_LOG_INFO(session, "receipt_inbox wait_us={}",
                             exec::writer_steady_us() - d.arrived_at_us);
            }
            const auto r = d.background ? rt.enqueue_background(std::move(d.cmd))
                                        : rt.enqueue(std::move(d.cmd));
            report_admission(d, r);
            if (r == SessionRuntime::Enqueue::Ok ||
                r == SessionRuntime::Enqueue::Duplicate ||
                r == SessionRuntime::Enqueue::ReceiptConflict) {
                ready = true;
            }
        }
        if (!ready) continue;
        note_ready(key);
    }
}

Result<std::string> Shard::export_handoff_sync(const domain::SessionId id,
                                                const domain::PrincipalId actor) {
    if (journal_backed() || durable_message_receipts_) {
        return unexpected(err("session:receipt-offline-only", "handoff is disabled for journal-backed streams"));
    }
    const uint64_t k = SessionRuntime::key(id);
    auto* rt = session(id);
    if (rt == nullptr) return unexpected(err("session:handoff-missing", "session not resident"));

    // 在途批/待落事实不可跨节点搬：完成回调绑在本 loop，搬过去没人收束。
    if (auto q = rt->quiesce(); !q) return unexpected(q.error());
    // begin_migration 落 out 事实并冻结，返回完整运行态（含驱动对象指针）。
    // target_loop = 0：跨节点没有"目标分片号"语义，审计里只表意"交出到本地以外"。
    auto plan = rt->begin_migration(0, actor);
    if (!plan) return unexpected(plan.error());

    // 事件流副本：从本分片的 store 读全流（含刚落盘的 out 事实）。
    auto it = stores_.find(k);
    if (it == stores_.end()) return unexpected(err("session:handoff-no-store", "store missing"));
    const auto head = it->second->head_seq();
    auto events = it->second->read_range(0, static_cast<std::size_t>(head));
    if (!events) return unexpected(events.error());

    handoff::State h;
    h.plan = std::move(plan.value());
    h.source_digest = h.plan.state_digest;   // 源侧完整指纹（含驱动身份）
    h.drivers = handoff::driver_identities(h.plan.state);
    h.pre_step = static_cast<bool>(h.plan.state.pre_step);
    h.events = std::move(events.value());
    h.epoch = replica_epoch_;

    const auto raw = handoff::encode(h);
    // 摘除源 runtime/store：与 L1 同进程迁移同序（先 runtime 后 store）。
    drop_session(id);
    return handoff::to_text(raw);
}

Result<void> Shard::import_handoff_sync(const domain::SessionId id, const std::string_view text,
                                        const domain::PrincipalId actor) {
    if (journal_backed() || durable_message_receipts_) {
        return unexpected(err("session:receipt-offline-only", "handoff is disabled for journal-backed streams"));
    }
    const uint64_t k = SessionRuntime::key(id);
    if (sessions_.contains(k)) {
        return unexpected(err("session:handoff-exists", "target already holds the session"));
    }
    const auto raw = handoff::from_text(text);
    if (!raw) return unexpected(err("session:handoff-text", "bad handoff payload text"));
    auto h = handoff::decode(*raw);
    if (!h) return unexpected(err("session:handoff-decode", "corrupt or mismatched payload"));
    if (auto epoch = handoff::check_epoch(h->epoch, replica_epoch_); !epoch) {
        return unexpected(epoch.error());
    }
    if (h->events.empty()) return unexpected(err("session:handoff-no-events", "empty event stream"));

    // 重建段存储：逐条走复制写路径（验证 seq 连续 + prev_hash 接链 + hash 一致），
    // 绝不用 append 自行重封链——那会把分叉"自愈"成两份各自合法的不同副本。
    auto store = logdb::SegmentStore::open(
        store_root_ / id.str(), events::StreamRef{events::StreamKind::Session, id.bytes()}, 0);
    if (!store) return unexpected(store.error());
    if (store->head_seq() != 0) {
        return unexpected(err("session:handoff-dirty", "target store not empty"));
    }
    if (auto w = store->append_replicated(h->events, /*fsync_tail=*/true); !w) return w;
    auto owned = std::make_shared<logdb::SegmentStore>(std::move(store.value()));

    // 重建装配物：源侧对象指针不可跨进程传递，按身份表在目标侧重建同构对象。
    // 任一 mounted 驱动无法重建 → 显式失败，绝不静默接受"会话活着但没人说话"。
    for (auto& [pid, drv] : h->plan.state.drivers) {
        drv = rebuild_driver_ != nullptr ? rebuild_driver_(pid) : nullptr;
        if (drv == nullptr) {
            return unexpected(err("session:handoff-driver", "cannot rebuild driver for persona"));
        }
    }
    if (h->pre_step) {
        h->plan.state.pre_step = rebuild_pre_step_ != nullptr ? rebuild_pre_step_() : nullptr;
        if (!h->plan.state.pre_step) {
            return unexpected(err("session:handoff-prestep", "cannot rebuild pre-step hook"));
        }
    }
    // 完整指纹核对：重建后的装配物身份必须与源侧逐字相同（含驱动身份表）。
    if (migration::digest_migratable(h->plan.state) != h->source_digest) {
        return unexpected(err("session:handoff-identity", "rebuilt assembly identity mismatch"));
    }

    // 用重建的 store 装配 runtime（与 recover_session 同一套，避免写路径退化）。
    SessionRuntime::Deps d{*registry_, *owned, wheel_, period_ms_, snapshot_root_ / id.str(),
                           identity_src_};
    d.writer = deps_writer_;
    d.envelope = envelope_;
    d.memory = memory_;
    d.memory_writer = memory_writer_;
    d.reflection_policy = reflection_policy_;
    d.tool_executor = tool_executor_;
    d.tool_backend = tool_backend_;
    d.quota_consume = quota_consume_;
    d.post_to_loop = [io = &io_](std::function<void()> fn) { boost::asio::post(*io, std::move(fn)); };
    if (sink_) {
        d.on_commit = [sink = sink_](const std::vector<events::EventEnvelope>& facts) {
            for (const auto& e : facts) sink(e);
        };
    }
    auto rt = SessionRuntime::recover(id, d, beat_now_ms());
    if (!rt) return unexpected(rt.error());
    auto up = std::make_unique<SessionRuntime>(std::move(rt.value()));
    auto* target = up.get();

    // finish_migration 做 import + 落 in 事实（digest 正是上面核对过的那份）。
    const uint32_t from_loop = 0;   // 跨节点：源节点标识不在本地 loop 域
    if (auto fin = target->finish_migration(std::move(h->plan.state), from_loop, actor); !fin) {
        return fin;
    }
    sessions_.emplace(k, std::move(up));
    resident_count_.fetch_add(1, std::memory_order_relaxed);
    session_ring_.insert(k);
    stores_.emplace(k, owned);
    resident_.insert(k);
    attach_tier(id, owned);
    attach_replica(id, owned);
    return {};
}

void Shard::attach_tier(const domain::SessionId id,
                        const std::shared_ptr<logdb::StreamLog>& store) {
    if (tier_ == nullptr) return;
    tier::EventSource src;
    // 只镜像已收口前缀：committed 在页缓存可见时就推进，归档要的是 durable。
    src.committed_seq = [st = store] { return st->durable_seq(); };
    src.read_range = [st = store](const uint64_t from, const std::size_t limit) {
        return st->read_range(from, limit);
    };
    tier_->attach(
        events::stream_key(events::StreamRef{events::StreamKind::Session, id.bytes()}),
        std::move(src));
}

void Shard::attach_replica(const domain::SessionId id,
                           const std::shared_ptr<logdb::StreamLog>& store) {
    if (replica_ == nullptr) return;
    replica::StreamSource src;
    // 只送已收口前缀（与归档同一条判据）：页缓存里有、盘上没有的记录不得进入副本。
    src.durable_seq = [st = store] { return st->durable_seq(); };
    src.read_range = [st = store](const uint64_t from, const std::size_t limit) {
        return st->read_range(from, limit);
    };
    replica_->attach(
        events::stream_key(events::StreamRef{events::StreamKind::Session, id.bytes()}),
        std::move(src));
}

void Shard::close_shared_owner() {
    const std::lock_guard lk(inbox_mu_);
    shared_owner_open_.store(false, std::memory_order_release);
    stopping_.store(true, std::memory_order_release);
}

bool Shard::freeze_shared_owner() {
    reject_unadmitted();
    parked_writer_lanes_.clear();
    for (auto& [key, rt] : sessions_) rt->freeze_shared_owner();
    return true;
}

bool Shard::settle_shared_slots() {
    bool settled = true;
    for (auto& [key, rt] : sessions_) {
        if (!rt->settle_shared_slot()) {
            OLY_LOG_ERROR(session, "shared journal slot_not_settled sid_key={}", key);
            settled = false;
        }
    }
    return settled;
}

void Shard::quiesce() {
    // Only the Host control thread can authorize a drained journal for direct writes.
    if (journal_backed()) return;
    (void)quiesce_impl();
}

bool Shard::quiesce_impl(const std::function<bool()>& shared_exclusive) {
    if (journal_backed() && (!shared_exclusive || !shared_exclusive())) return false;
    {
        const std::lock_guard lk(inbox_mu_);
        stopping_.store(true, std::memory_order_release);
    }
    reject_unadmitted();
    parked_writer_lanes_.clear();
    for (auto& [key, rt] : sessions_) {
        if (shared_exclusive && !shared_exclusive()) return false;
        if (const auto r = rt->quiesce_impl(static_cast<bool>(shared_exclusive)); !r) {
            OLY_LOG_ERROR(session, "session quiesce_fail sid_key={} code={}", key, r.error().code);
            continue;
        }
        // 停机拍快照：这是唯一"没有流量、可以安心做文件写"的时刻，所以不走 offload
        // （热路径写盘才是要禁的）。失败只告警：快照是恢复加速，缺了退回全量重放，
        // 不能因为拍快照失败而让停机卡住。
        if (shared_exclusive && !shared_exclusive()) return false;
        if (const auto snap = rt->snapshot_now(); !snap) {
            OLY_LOG_WARN(session, "snapshot_at_quiesce_fail sid_key={} code={}", key,
                         snap.error().code);
        }
    }
    return !shared_exclusive || shared_exclusive();
}

void Shard::report_admission(Delivery& d, const SessionRuntime::Enqueue result) {
    using Enqueue = SessionRuntime::Enqueue;
    const bool rejected = result != Enqueue::Ok && result != Enqueue::Duplicate &&
                          result != Enqueue::ReceiptConflict;
    if (rejected) {
        OLY_LOG_WARN_RATE(94, 4, session, "session admission rejected sid={} result={} bg={}",
                          d.sid.str(), static_cast<unsigned>(result), d.background);
        if (durable_message_receipts_ && !d.cmd.receipt_digest.is_nil() && receipt_retryable_drop_) {
            try {
                receipt_retryable_drop_(d.sid, d.cmd.id, d.cmd.actor, d.cmd.receipt_digest);
            } catch (...) {
                OLY_LOG_ERROR(session, "session admission drop_sink_threw sid={}", d.sid.str());
            }
        }
    }
    auto callback = std::move(d.admitted);   // exactly once, even if the observer throws
    if (callback) {
        try {
            callback(result);
        } catch (...) {
            OLY_LOG_ERROR(session, "session admission sink_threw sid={}", d.sid.str());
        }
    }
}

void Shard::reject_unadmitted() {
    // Admission has closed under inbox_mu_; no producer can extend this bounded drain.
    for (;;) {
        Delivery d;
        bool got = false;
        {
            const std::lock_guard lk(inbox_mu_);
            got = inbox_.try_receive([&](boost::system::error_code, Delivery value) {
                d = std::move(value);
            });
        }
        if (!got) break;
        report_admission(d, SessionRuntime::Enqueue::Unavailable);
    }
    auto pending = std::move(pending_activation_);
    pending_activation_.clear();
    pending_activation_deliveries_ = 0;
    activation_backlog_.store(0, std::memory_order_relaxed);
    activation_requested_.clear();
    for (auto& [key, deliveries] : pending) {
        (void)key;
        for (auto& d : deliveries) report_admission(d, SessionRuntime::Enqueue::Unavailable);
    }
}

void Shard::pump_inbox(std::size_t limit) {
    Delivery d;
    while (limit-- > 0) {
        bool got = false;
        {
            const std::lock_guard lk(inbox_mu_);   // 与 post() 的投递互斥
            got = inbox_.try_receive([&](boost::system::error_code, Delivery v) {
                d = std::move(v);
                return true;
            });
        }
        if (!got) break;
        if (d.arrived_at_us != 0) {
            OLY_LOG_INFO(session, "receipt_inbox wait_us={}", exec::writer_steady_us() - d.arrived_at_us);
        }
        const auto key = SessionRuntime::key(d.sid);
        const auto it = sessions_.find(key);
        if (durable_message_receipts_ && !d.cmd.receipt_digest.is_nil()) {
            if (it == sessions_.end() || it->second->id_ != d.sid) {
                // 非驻留但注册表存在：先恢复，读面由 receipt_bootstrap 重绑，
                // 再按序投递。在线建流尚未完成时仍按可重试丢弃处理。
                if (it == sessions_.end() && registry_->session(d.sid) != nullptr &&
                    !pending_creates_.contains(key)) {
                    queue_for_activation(std::move(d));
                    continue;
                }
                report_admission(d, SessionRuntime::Enqueue::Unavailable);
                continue;
            }
            note_ready(key);   // 两种调度模式共用 ready 队列
            const auto result = d.background ? it->second->enqueue_background(std::move(d.cmd))
                                             : it->second->enqueue(std::move(d.cmd));
            report_admission(d, result);
            continue;
        }
        if (it == sessions_.end()) {
            // 注册表仍有该会话 → 按需激活（先恢复，再按序投递）。
            if (registry_->session(d.sid) != nullptr && !pending_creates_.contains(key)) {
                queue_for_activation(std::move(d));
                continue;
            }
            // 分片路由是纯函数 key % N，正常路径下会话必然在本分片。
            // 落到这里 = 路由与会话归属已脱节（错误 / 过期投递 / 未来迁移竞态）。
            // L1 动态迁移暂缓：既然没有协议会"合法地"造成这种状态，就不能
            // 用注释把它粉饰成"等协议处理"——静默丢命令必须变成可见故障。
            OLY_LOG_WARN_RATE(91, 4, session,
                              "session post no local shard sid={} bg={} dropped",
                              d.sid.str(), d.background);
            report_admission(d, SessionRuntime::Enqueue::Unavailable);
            continue;
        }
        touch_resident(key);
        note_ready(key);
        const auto r = d.background ? it->second->enqueue_background(std::move(d.cmd))
                                    : it->second->enqueue(std::move(d.cmd));
        report_admission(d, r);
    }
    // 激活放在本拍收件之后：恢复完成即可按原顺序投递，不额外跨拍。
    activate_pending();
}

// ── Host ─────────────────────────────────────────────────────────────

Result<Host> Host::create(const Deps deps) {
    if (!valid_shared_journal(deps.shared_session_journal, deps.durable_message_receipts,
                              deps.writer, deps.tier, deps.replica)) {
        return unexpected(err("session:journal-profile", "shared journal requires durable receipts, a writer and no legacy attach services"));
    }
    if (!deps.group_session_journals.empty()) {
        if (deps.shared_session_journal || deps.writer == nullptr || deps.durable_message_receipts ||
            deps.tier != nullptr || deps.replica != nullptr ||
            deps.group_session_journals.size() != deps.pool.size()) {
            return unexpected(err("session:journal-profile",
                                  "grouped journals require one writer domain per shard, no durable receipts and no legacy attach services"));
        }
        for (std::size_t i = 0; i < deps.group_session_journals.size(); ++i) {
            const auto& journal = deps.group_session_journals[i];
            if (!journal) {
                return unexpected(err("session:journal-topology",
                                      "grouped journal is null"));
            }
            if (journal->shard_index() != i ||
                journal->journal_count() != deps.group_session_journals.size()) {
                return unexpected(err("session:journal-topology",
                                      "grouped journal index/count does not match the owner pool"));
            }
        }
    }
    if ((deps.shared_session_journal || !deps.group_session_journals.empty()) && deps.pool.started()) {
        return unexpected(err("session:journal-offline-only", "journal assembly requires an unstarted owner pool"));
    }
    Host h;
    h.pool_ = &deps.pool;
    h.period_ms_ = deps.tick_period_ms;
    h.writer_ = deps.writer;
    h.durable_message_receipts_ = deps.durable_message_receipts;
    h.shared_session_journal_ = deps.shared_session_journal;
    h.group_session_journals_ = deps.group_session_journals;
    h.bootstrap_chunk_override_ = deps.bootstrap_chunk_override;
    h.bootstrap_fail_after_chunks_ = deps.bootstrap_fail_after_chunks;
    // 路由表在装配期就存在（哪怕最终一条绑定都没有）：引导期 bind 与取模同值，
    // 迁移后才分叉。shared_ptr 让迁移链可以安全捕获它而不绑 Host 生命周期。
    h.router_ = std::make_shared<exec::SessionRouter>();
    h.migrating_ = std::make_shared<exec::RcuKeySet>();
    for (std::size_t i = 0; i < deps.pool.size(); ++i) {
        auto& shard_io = deps.pool.at(i);
        Shard::Deps d{shard_io, deps.registry, deps.identity, deps.tick_period_ms,
                      deps.store_root, deps.snapshot_root, 4096, deps.sink, deps.writer,
                      deps.envelope, deps.memory, deps.memory_writer, deps.reflection_policy,
                      deps.tool_executor, deps.tool_backend, deps.snapshot_writer,
                      deps.snapshot_period_ms, deps.quota_consume, deps.tier, deps.replica,
                      deps.rebuild_driver, deps.rebuild_pre_step, deps.durable_message_receipts,
                      deps.receipt_bootstrap, deps.receipt_retryable_drop,
                      deps.receipt_ready_dispatch, deps.receipt_timing, i, deps.shared_session_journal,
                      deps.group_session_journals.empty() ? nullptr : deps.group_session_journals[i],
                      deps.autonomy_factory, deps.max_resident_sessions,
                      deps.on_session_evicted, deps.bootstrap_chunk_override,
                      deps.bootstrap_fail_after_chunks, deps.replica_epoch};
        auto sh = Shard::create(std::move(d));
        if (!sh) return unexpected(sh.error());
        h.shards_.push_back(std::move(sh.value()));
    }
    return h;
}

bool Host::shared_bootstrap_allowed() const noexcept {
    return pool_ != nullptr && !pool_->started() && !shared_activation_attempted_ &&
           !quiesced_.load(std::memory_order_acquire);
}

Result<SessionRuntime*> Host::open_session(const domain::SessionId id, const uint64_t now_ms) {
    if (shards_.empty() || !shared_bootstrap_allowed()) {
        return unexpected(err("session:offline-only", "open_session requires an unstarted Host"));
    }
    auto r = shard_for(id).open_session(id, now_ms);
    if (r) note_route(id);
    return r;
}

Result<void> Host::open_sessions_batch(const std::span<const domain::SessionId> ids,
                                       const uint64_t now_ms,
                                       const std::function<void(std::size_t, std::size_t)>& progress) {
    if (!journal_backed()) {
        return unexpected(err("session:journal-required", "batch genesis requires a journal-backed Host"));
    }
    if (!shared_bootstrap_allowed()) {
        return unexpected(err("session:offline-only", "batch genesis requires an unstarted Host"));
    }
    // 单组 8 MiB、单条 genesis ~百字节。块取 32768（约 8 MiB）：100k 只需
    // 数次真实同步；不在批量阶段绑定空流，故不受 empty_cursors 4096 预留限制。
    constexpr std::size_t kChunk = 32768;
    const bool grouped = grouped_journal();
    // Grouped mode writes one group per shard per chunk. Size the chunk so each
    // shard's slice stays near the ~8 MiB group target: a global 32k chunk would
    // force four smaller commits per shard for a 100k field.
    const auto chunk_limit = bootstrap_chunk_override_ != 0
                                 ? bootstrap_chunk_override_
                                 : grouped ? std::min(kChunk * shards_.size(), 4 * kChunk)
                                           : kChunk;
    std::size_t chunks_done = 0;
    for (std::size_t begin = 0; begin < ids.size(); begin += chunk_limit) {
        const auto n = std::min(chunk_limit, ids.size() - begin);
        std::vector<domain::SessionId> chunk;
        chunk.reserve(n);
        if (!grouped) {
            std::vector<events::EventEnvelope> facts;
            facts.reserve(n);   // 先定容：batches 的 span 指向 facts 元素，不能中途重分配
            std::vector<logdb::JournalBatch> batches;
            batches.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                const auto id = ids[begin + i];
                auto& sh = shard_for(id);
                const auto* s = sh.registry_->session(id);
                if (s == nullptr) {
                    return unexpected(err("session:not-found",
                                          "batch genesis requires registry state"));
                }
                if (sh.sessions_.contains(SessionRuntime::key(id))) {
                    return unexpected(err("session:exists",
                                          "batch genesis session is already resident"));
                }
                const auto stream = events::StreamRef{events::StreamKind::Session, id.bytes()};
                // A retry after a partial batch failure must not append a second
                // session.created to an already confirmed shared stream.
                if (shared_session_journal_->contains(stream)) {
                    chunk.push_back(id);
                    continue;
                }
                facts.push_back(SessionRuntime::genesis_envelope(*s, 0, /*seal=*/false));
                batches.push_back(logdb::JournalBatch{std::span{&facts.back(), 1}});
                chunk.push_back(id);
            }
            // 一次提交本块能装进同一组的全部 batch；容量不足时对剩余前缀再提交。
            std::span<logdb::JournalBatch> rest{batches};
            while (!rest.empty()) {
                const auto committed = shared_session_journal_->commit_bootstrap(rest);
                if (!committed) return unexpected(committed.error());
                if (*committed == 0) {
                    return unexpected(err("session:genesis-batch", "journal made no progress"));
                }
                rest = rest.subspan(*committed);
            }
        } else {
            // 每分片独立组帧：先按归属计数/定容，避免 span 指向中途搬移的 vector。
            std::vector<std::size_t> counts(shards_.size(), 0);
            for (std::size_t i = 0; i < n; ++i) {
                const auto id = ids[begin + i];
                auto& sh = shard_for(id);
                if (sh.registry_->session(id) == nullptr) {
                    return unexpected(err("session:not-found",
                                          "batch genesis requires registry state"));
                }
                if (sh.sessions_.contains(SessionRuntime::key(id))) {
                    return unexpected(err("session:exists",
                                          "batch genesis session is already resident"));
                }
                const auto loop = loop_of(id);
                counts[loop && *loop < counts.size() ? *loop : 0]++;
                chunk.push_back(id);
            }
            std::vector<std::vector<events::EventEnvelope>> facts(shards_.size());
            std::vector<std::vector<logdb::JournalBatch>> batches(shards_.size());
            for (std::size_t i = 0; i < shards_.size(); ++i) {
                facts[i].reserve(counts[i]);
                batches[i].reserve(counts[i]);
            }
            for (const auto id : chunk) {
                auto& sh = shard_for(id);
                const auto stream = events::StreamRef{events::StreamKind::Session, id.bytes()};
                // Cross-shard genesis is not atomic. A retry after a partial failure
                // must not append a second session.created to an already confirmed stream.
                if (sh.group_session_journal_->contains(stream)) continue;
                const auto* s = sh.registry_->session(id);
                const auto loop = loop_of(id);
                const auto idx = loop && *loop < facts.size() ? *loop : 0;
                facts[idx].push_back(SessionRuntime::genesis_envelope(*s, 0, /*seal=*/false));
                batches[idx].push_back(logdb::JournalBatch{std::span{&facts[idx].back(), 1}});
            }
            for (std::size_t i = 0; i < shards_.size(); ++i) {
                std::span<logdb::JournalBatch> rest{batches[i]};
                while (!rest.empty()) {
                    const auto committed = shards_[i]->group_session_journal_->commit_bootstrap(rest);
                    if (!committed) return unexpected(committed.error());
                    if (*committed == 0) {
                        return unexpected(err("session:genesis-batch", "journal made no progress"));
                    }
                    rest = rest.subspan(*committed);
                }
            }
        }
        // genesis 已真实同步。只装配到常驻预算，预算外直接标记可激活：
        // 恢复 100k 个 runtime 再回收 99.5k 个是纯浪费，按需激活语义不变。
        // 标记按分片归并，每块每分片只锁一次 API 读面。
        std::vector<std::vector<domain::SessionId>> activatable(shards_.size());
        for (const auto id : chunk) {
            auto& sh = shard_for(id);
            if (sh.residency_limited() && sh.sessions_.size() >= sh.max_resident_) {
                const auto loop = loop_of(id);
                activatable[loop && *loop < activatable.size() ? *loop : 0].push_back(id);
                continue;
            }
            auto opened = sh.open_session(id, now_ms);
            if (!opened) return unexpected(opened.error());
        }
        for (std::size_t i = 0; i < activatable.size(); ++i) {
            if (!activatable[i].empty()) shards_[i]->notify_evicted(activatable[i]);
        }
        if (progress) progress(begin + n, ids.size());
        ++chunks_done;
        if (bootstrap_fail_after_chunks_ != 0 &&
            chunks_done >= bootstrap_fail_after_chunks_) {
            return unexpected(err("session:injected-bootstrap-failure",
                                  "injected failure after a committed chunk"));
        }
    }
    return {};
}

Result<SessionRuntime*> Host::create_session(const domain::SessionId id, const uint64_t now_ms) {
    if (journal_backed() && !shared_bootstrap_allowed()) {
        return unexpected(err("session:journal-offline-only", "journal creation requires offline Host bootstrap"));
    }
    auto r = shard_for(id).create_session_impl(id, now_ms);
    if (r) note_route(id);
    return r;
}

Result<SessionRuntime*> Host::recover_session(const domain::SessionId id, const uint64_t now_ms) {
    if (journal_backed() && !shared_bootstrap_allowed()) {
        return unexpected(err("session:journal-offline-only", "journal recovery requires offline Host bootstrap"));
    }
    if (durable_message_receipts_ && (pool_ == nullptr || pool_->started())) {
        return unexpected(err("session:receipt-offline-only", "receipt recovery requires an unstarted Host"));
    }
    auto r = shard_for(id).recover_session_impl(id, now_ms, true);
    if (r) note_route(id);
    return r;
}

std::optional<std::size_t> Host::loop_of(const domain::SessionId id) const noexcept {
    if (shards_.empty()) return std::nullopt;
    const auto k = SessionRuntime::key(id);
    if (router_ != nullptr) {
        if (const auto bound = router_->loop_of(k); bound.has_value() && *bound < shards_.size()) {
            return bound;
        }
    }
    // 未绑定 = 默认路由（纯函数取模），不是“未知”。路由表只保存迁移偏离项。
    return k % shards_.size();
}

std::size_t Host::route_count() const noexcept {
    return router_ != nullptr ? router_->size() : 0;
}

bool Host::resident(const domain::SessionId id) const noexcept {
    if (shards_.empty()) return false;
    const uint64_t k = SessionRuntime::key(id);
    // 与 shard_for 同一条路由纪律（优先查表、未绑定回落取模），只是 const 化：
    // 读面必须看到与投递**同一个**归属，否则会在迁移后短暂指错分片。
    std::size_t idx = k % shards_.size();
    if (router_ != nullptr) {
        const auto bound = router_->loop_of(k);
        if (bound.has_value() && *bound < shards_.size()) idx = *bound;
    }
    return shards_[idx]->resident(k);
}

std::size_t Host::resident_sessions() const noexcept {
    std::size_t total = 0;
    for (const auto& sh : shards_) total += sh->resident_count();
    return total;
}

std::size_t Host::activation_backlog() const noexcept {
    std::size_t total = 0;
    for (const auto& sh : shards_) total += sh->activation_backlog();
    return total;
}

bool Host::is_migrating(const domain::SessionId id) const noexcept {
    return migrating_ != nullptr && migrating_->contains(SessionRuntime::key(id));
}

bool Host::recover_async(const domain::SessionId id,
                         std::function<void(Result<void>)> done) {
    if (journal_backed() || durable_message_receipts_ || shards_.empty() || done == nullptr) return false;
    Shard& sh = shard_for(id);
    boost::asio::post(sh.io(), [&sh, id, done = std::move(done)]() mutable {
        auto rt = sh.recover_session(id, sh.beat_now_ms());
        done(rt ? Result<void>{} : unexpected(rt.error()));
    });
    return true;
}

bool Host::activate_async(const domain::SessionId id) {
    if (shards_.empty()) return false;
    Shard& sh = shard_for(id);
    auto life = std::weak_ptr{sh.callback_life_};
    boost::asio::post(sh.io(), [&sh, id, life] {
        if (life.expired() || sh.shared_owner_closed() ||
            sh.stopping_.load(std::memory_order_acquire)) return;
        const auto key = SessionRuntime::key(id);
        if (sh.sessions_.contains(key)) return;
        // 在线建流尚未完成：等 finish_shared_create 落地，客户端短重试即可。
        if (sh.pending_creates_.contains(key)) return;
        constexpr std::size_t kMaxActivationRequests = 1024;
        if (sh.activation_requested_.size() >= kMaxActivationRequests) return;
        if (!sh.activation_requested_.insert(key).second) return;
        auto opened = sh.open_session(id, sh.last_beat_ms_);
        sh.activation_requested_.erase(key);
        if (!opened) {
            OLY_LOG_WARN(session, "activation request failed sid={} err={}", id.str(),
                         opened.error().message);
        }
    });
    return true;
}

void Shard::apply_envelope(const config::Envelope& env) {
    if (shared_owner_closed()) return;
    envelope_ = env;   // 先换分片包络：此后创建/恢复的会话直接用新边界
    for (auto& [key, rt] : sessions_) {
        rt->rebind_envelope(env);
    }
}

bool Host::apply_envelope(const config::Envelope env, std::function<void()> done) {
    if (shards_.empty() || done == nullptr ||
        (journal_backed() && (quiesced_.load(std::memory_order_acquire) ||
                              shards_.front()->shared_owner_closed()))) return false;
    // 计数用 shared_ptr：done 可能在本调用返回后才被最后一个分片调用。
    auto pending = std::make_shared<std::atomic<std::size_t>>(shards_.size());
    for (auto& sh : shards_) {
        Shard* p = sh.get();   // 不能捕获循环引用变量：循环结束即悬垂
        boost::asio::post(p->io(), [p, env, pending, done, life = std::weak_ptr{p->callback_life_}] {
            if (life.expired() || p->shared_owner_closed()) return;
            p->apply_envelope(env);
            // acq_rel + 返回值判断：只有"减到 0 的那一个"回调，且其前的所有写入
            // （各分片已完成钳制）对回调方可见。
            if (pending->fetch_sub(1, std::memory_order_acq_rel) == 1) done();
        });
    }
    return true;
}

bool Shard::schedule_create_session(const domain::SessionId id) {
    return schedule_create_session(id, {});
}

bool Shard::schedule_create_session(const domain::SessionId id,
                                    std::function<void(Result<void>)> done) {
    auto life = std::weak_ptr{callback_life_};
    if (journal_backed()) {
        // Journal 建流的完成点在 finish_shared_create；批量建场回调暂不支持。
        if (done || shared_owner_closed()) return false;
        boost::asio::post(io_, [this, life, id, now = last_beat_ms_] {
            if (life.expired() || shared_owner_closed()) return;
            begin_shared_create(id, now);
        });
        return true;
    }
    boost::asio::post(
        io_, [this, life, id, now = last_beat_ms_, done = std::move(done)]() mutable {
            if (life.expired()) {
                if (done) done(unexpected(err("session:stopped", "shard stopped")));
                return;
            }
            if (sessions_.contains(SessionRuntime::key(id))) {   // 幂等
                if (done) done(Result<void>{});
                return;
            }
            const auto r = create_session(id, now);
            if (!r) {
                OLY_LOG_WARN(session, "runtime create on demand failed sid={} err={}",
                             id.str(), r.error().message);
                if (done) done(unexpected(r.error()));
                return;
            }
            if (done) done(Result<void>{});
        });
    return true;
}

bool Host::schedule_create_session(const domain::SessionId id) {
    return schedule_create_session(id, {});
}

bool Host::schedule_create_session(const domain::SessionId id,
                                   std::function<void(Result<void>)> done) {
    if (journal_backed() && (!shared_journal_active_ || quiesced_.load(std::memory_order_acquire))) {
        return false;
    }
    return shard_for(id).schedule_create_session(id, std::move(done));
}

void Shard::begin_shared_create(const domain::SessionId id, const uint64_t now_ms) {
    const auto key = SessionRuntime::key(id);
    if (sessions_.contains(key) || pending_creates_.contains(key)) return;
    const auto* reg = registry_->session(id);
    if (reg == nullptr) {
        OLY_LOG_WARN(session, "shared create missing registry session sid={}", id.str());
        return;
    }
    if (pending_creates_.size() >= kMaxPendingCreates) {
        OLY_LOG_WARN(session, "shared create queue full sid={}", id.str());
        return;
    }
    auto store = open_store(id);
    if (!store) {
        OLY_LOG_WARN(session, "shared create bind failed sid={} err={}", id.str(),
                     store.error().message);
        return;
    }
    const auto& log = **store;
    if (log.head_seq() != 0 || log.committed_seq() || log.durable_seq()) {
        // A previous process committed genesis but did not finish activation.
        if (auto opened = recover_session_impl(id, now_ms, /*offline_bootstrap=*/true,
                                               std::move(*store));
            !opened) {
            OLY_LOG_WARN(session, "shared create recover failed sid={} err={}", id.str(),
                         opened.error().message);
        }
        return;
    }
    auto slot = std::make_shared<exec::BatchSlot>();
    slot->payload = std::make_shared<std::vector<events::EventEnvelope>>();
    slot->payload->push_back(SessionRuntime::genesis_envelope(*reg, 0, /*seal=*/false));
    slot->last_seq = 0;
    auto life = std::weak_ptr{callback_life_};
    std::weak_ptr<exec::BatchSlot> weak = slot;
    slot->notify = [this, life, id, weak] {
        boost::asio::post(io_, [this, life, id, weak] {
            if (life.expired() || shared_owner_closed()) return;
            if (weak.lock()) finish_shared_create(id);
        });
    };
    PendingCreate pending{std::move(*store), std::move(slot), nullptr, now_ms};
    pending_creates_.emplace(key, std::move(pending));
    submit_shared_create(key);
}

void Shard::submit_shared_create(const uint64_t key) {
    auto it = pending_creates_.find(key);
    if (it == pending_creates_.end()) return;
    if (shared_owner_closed()) {
        pending_creates_.erase(it);
        return;
    }
    auto& pending = it->second;
    exec::WriteBatch batch{
        pending.store->write_target(), exec::WriteTier::Durable,
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
                                  .count()),
        pending.slot};
    auto* lane = deps_writer_ != nullptr ? deps_writer_ : &exec::default_writer_lane();
    if (lane->try_submit(std::move(batch))) {
        pending.retry.reset();
        return;
    }
    if (!pending.retry) pending.retry = std::make_unique<boost::asio::steady_timer>(io_);
    pending.retry->expires_after(kCreateRetry);
    auto life = std::weak_ptr{callback_life_};
    pending.retry->async_wait([this, life, key](const boost::system::error_code ec) {
        if (ec || life.expired()) return;
        submit_shared_create(key);
    });
}

void Shard::finish_shared_create(const domain::SessionId id) {
    const auto key = SessionRuntime::key(id);
    auto it = pending_creates_.find(key);
    if (it == pending_creates_.end()) return;
    auto pending = std::move(it->second);
    pending_creates_.erase(it);
    if (!pending.slot->done.load(std::memory_order_acquire) || !pending.slot->ok) {
        OLY_LOG_WARN(session, "shared create commit failed sid={}", id.str());
        return;
    }
    if (shared_owner_closed()) return;   // committed genesis is recovered at next startup
    if (auto opened = recover_session_impl(id, pending.now_ms, /*offline_bootstrap=*/true,
                                           std::move(pending.store));
        !opened) {
        OLY_LOG_WARN(session, "shared create activation failed sid={} err={}", id.str(),
                     opened.error().message);
    }
}

bool Host::post(const domain::SessionId to, Command cmd, const bool background,
                Shard::AdmissionCallback admitted) {
    if (quiesced_.load(std::memory_order_acquire)) return false;
    return shard_for(to).post(to, std::move(cmd), background, std::move(admitted));
}

bool Host::migrate_session(const domain::SessionId id, const std::size_t target_shard,
                           const domain::PrincipalId actor,
                           std::function<void(Result<void>)> done) {
    if (journal_backed() || durable_message_receipts_ || router_ == nullptr || target_shard >= shards_.size()) return false;
    const uint64_t k = SessionRuntime::key(id);
    const std::size_t from = router_->loop_of(k).value_or(k % shards_.size());
    if (from >= shards_.size() || from == target_shard) return false;   // 已在目标 / 不可达

    Shard* src = shards_[from].get();
    Shard* dst = shards_[target_shard].get();
    auto src_life = std::weak_ptr<const bool>{src->callback_life_};
    auto dst_life = std::weak_ptr<const bool>{dst->callback_life_};
    auto router = router_;   // 捕获副本：迁移途中 Host 被销毁也不会留下悬垂引用
    auto migrating = migrating_;   // 同上：窗口标记的生命周期不绑 Host

    // ── 阶段 1（源 loop）：导出 → 落 out 事实 → 冻结 → 摘除 → 改绑 ──
    boost::asio::post(src->io(), [src, dst, src_life, dst_life, router, migrating, id, k,
                                  target_shard, from, actor,
                                  done = std::move(done)]() mutable {
        if (src_life.expired()) {
            done(unexpected(err("session:host-gone", "source shard lifetime ended")));
            return;
        }
        auto* rt = src->session(id);
        if (rt == nullptr) {
            done(unexpected(err("session:migrate-missing", "session not on its shard")));
            return;
        }
        // 先排空本会话：迁移搬不了在途批（完成回调绑在本 loop）与待落盘事实
        // （seq 已分配，搬过去会与 in 事实相撞）。quiesce 等的是 writer 的 done
        // 标志（不是回投），且自己收束完成——不会与本 loop 互等。
        // 不排空的话，运维"恰好赶上一拍"就会失败——那是运维不可控的运气问题。
        if (auto q = rt->quiesce(); !q) {
            done(unexpected(q.error()));
            return;
        }
        auto plan = rt->begin_migration(static_cast<uint32_t>(target_shard), actor);
        if (!plan) {
            // out 事实未落 = 迁移没有起点，会话保持原状（不冻结核），可安全重试
            done(unexpected(plan.error()));
            return;
        }
        // 窗口从"要改绑"这一刻开始：先置标记、再改绑，读面与写路径都不会看到
        // "路由已指目标、却没人说正在搬"的空档。
        auto mark = std::make_shared<MigrationMark>(migrating, k);
        // 先改绑、再摘除：摘除到目标就绪之间 post 会投到目标并因会话缺失失败
        // （调用方据 migrating 标记得到 409 重试）；反过来则会继续投进已冻结
        // 的源，命令凭空消失。
        // 默认路由不写路由表（见 note_route）；首次迁移时 rebind 找不到绑定，
        // 必须补一条“偏离默认”的绑定，否则目标恢复后 loop_of 仍回落到默认分片。
        if (!router->rebind(k, target_shard).has_value()) {
            (void)router->bind(k, target_shard);
        }
        src->drop_session(id);   // 释放 store：目标才能打开同一目录

        auto holder = std::make_shared<MigrationPlan>(std::move(plan.value()));
        // ── 阶段 2（目标 loop）：恢复 → 导入 → 落 in 事实 ──
        boost::asio::post(dst->io(), [dst, dst_life, id, from, actor, holder, mark,
                                      done = std::move(done)]() mutable {
            if (dst_life.expired()) {
                done(unexpected(err("session:host-gone", "target shard lifetime ended")));
                return;
            }
            auto rt2 = dst->recover_session(id, dst->beat_now_ms());
            if (!rt2) {
                // 事件流仍在磁盘：这是"内存丢失、可再恢复"，不是数据丢失。
                // 明确 ERROR——本入口不自动重试（重试策略属运维面：
                // 此刻 mark 随本 lambda 析构，route 读面显示"不驻留且不在搬"，
                // 运维走 POST /v1/sessions/{id}/recover 即可）。
                OLY_LOG_ERROR(session, "session migrate recover_fail sid={} code={} what={}",
                              id.str(), rt2.error().code, rt2.error().message);
                done(unexpected(rt2.error()));
                return;
            }
            auto fin = (*rt2)->finish_migration(std::move(holder->state),
                                                static_cast<uint32_t>(from), actor);
            if (!fin) {
                OLY_LOG_ERROR(session, "session migrate finish_fail sid={} code={} what={}",
                              id.str(), fin.error().code, fin.error().message);
                done(unexpected(fin.error()));
                return;
            }
            done(Result<void>{});
        });
    });
    return true;
}

bool Host::export_handoff(const domain::SessionId id, const domain::PrincipalId actor,
                          std::function<void(Result<std::string>)> done) {
    if (journal_backed() || durable_message_receipts_ || shards_.empty()) return false;
    Shard& src = shard_for(id);
    auto life = std::weak_ptr<const bool>{src.callback_life_};
    boost::asio::post(src.io(), [&src, life, id, actor, done = std::move(done)]() mutable {
        if (life.expired()) {
            done(unexpected(err("session:host-gone", "source shard lifetime ended")));
            return;
        }
        done(src.export_handoff_sync(id, actor));
    });
    return true;
}

bool Host::import_handoff(const domain::SessionId id, std::string text,
                          const domain::PrincipalId actor,
                          std::function<void(Result<void>)> done) {
    if (journal_backed() || durable_message_receipts_ || shards_.empty()) return false;
    Shard& dst = shard_for(id);
    auto life = std::weak_ptr<const bool>{dst.callback_life_};
    boost::asio::post(dst.io(), [&dst, life, id, text = std::move(text), actor,
                                 done = std::move(done)]() mutable {
        if (life.expired()) {
            done(unexpected(err("session:host-gone", "target shard lifetime ended")));
            return;
        }
        done(dst.import_handoff_sync(id, text, actor));
    });
    return true;
}

Result<std::size_t> Host::recover_shared_sessions() {
    if (!journal_backed()) return std::size_t{0};
    if (shared_activation_attempted_ || shared_journal_active_) {
        return unexpected(err("session:journal-state", "shared discovery requires bootstrap"));
    }
    std::size_t recovered = 0;
    // 同一套“补注册表 + 按预算装配”逻辑，存储绑定方式由调用方决定：
    // shared = bind（发现即确认），group = bind_confirmed（不预留空游标）。
    const auto restore = [&](Shard& shard, const events::StreamRef& ref,
                             const auto& bind_stream) -> Result<void> {
        const auto id = domain::SessionId::from_bytes(ref.id);
        if (shard.sessions_.contains(SessionRuntime::key(id))) return {};
        if (shard.registry_->session(id) == nullptr) {
            auto store = bind_stream();
            if (!store) return unexpected(store.error());
            auto genesis = (*store)->read_range(0, 1);
            if (!genesis) return unexpected(genesis.error());
            if (genesis->empty() || genesis->front().seq != 0 ||
                genesis->front().type != "session.created" ||
                genesis->front().kind != events::EventKind::Fact) {
                return unexpected(err("session:corrupt", "shared session stream has no genesis"));
            }
            const auto& event = genesis->front();
            codec::Decoder d(event.payload_bin);
            auto canon = d.text();
            const auto members = d.u32();
            domain::Session sess;
            sess.id = id;
            sess.owner = event.actor;
            sess.canon = std::move(canon);
            for (uint32_t i = 0; i < members && d.ok(); ++i) {
                const auto principal = d.ulid();
                const auto role = d.u8();
                if (!d.ok() || role < 1 || role > 3) break;
                sess.members.push_back({domain::PrincipalId::from_bytes(principal),
                                        static_cast<domain::SessionRole>(role), 0});
            }
            if (!d.ok() || sess.owner.is_nil() || sess.members.size() < 2) {
                return unexpected(err("session:corrupt", "shared session genesis is invalid"));
            }
            if (auto added = shard.registry_->create_session(std::move(sess)); !added) {
                return unexpected(added.error());
            }
        }
        // 发现不是“全部装配”：常驻预算之外的会话只补注册表，保持非驻留，
        // 由读/写按需激活。启动时把它们全部 open 会挤掉预算内的会话，并在
        // 第二轮装配里擦掉“可激活”标记（10k 冷扫 3200 个 503 的根因）。
        if (shard.residency_limited() && shard.sessions_.size() >= shard.max_resident_) {
            shard.notify_evicted(id);
            return {};
        }
        if (auto opened = shard.open_session(id, 0); !opened) {
            return unexpected(opened.error());
        }
        ++recovered;
        return {};
    };
    if (!grouped_journal()) {
        for (const auto& ref : shared_session_journal_->streams()) {
            if (ref.kind != events::StreamKind::Session) continue;
            const auto id = domain::SessionId::from_bytes(ref.id);
            auto& shard = shard_for(id);
            if (auto r = restore(shard, ref, [&] { return shared_session_journal_->bind(ref); }); !r) {
                return unexpected(r.error());
            }
        }
    } else {
        for (std::size_t i = 0; i < shards_.size(); ++i) {
            auto& journal = *shards_[i]->group_session_journal_;
            for (const auto& ref : journal.streams()) {
                if (ref.kind != events::StreamKind::Session) continue;
                const auto id = domain::SessionId::from_bytes(ref.id);
                if (SessionRuntime::key(id) % shards_.size() != i) {
                    return unexpected(err("session:journal-owner-mismatch",
                                          "session stream is stored in the wrong shard journal"));
                }
                if (auto r = restore(*shards_[i], ref, [&] { return journal.bind_confirmed(ref); });
                    !r) {
                    return unexpected(r.error());
                }
            }
        }
    }
    return recovered;
}

Result<void> Host::activate_shared_journal() {
    if (!journal_backed()) return {};
    if (!shared_bootstrap_allowed()) {
        return unexpected(err("session:journal-state", "journal activation is single-use before owner start"));
    }
    shared_activation_attempted_ = true;
    if (shared_session_journal_) {
        const auto activated = writer_->activate_journal(*shared_session_journal_);
        if (!activated) return unexpected(activated.error());
    } else {
        for (const auto& journal : group_session_journals_) {
            const auto activated = writer_->activate_journal(journal->domain());
            if (!activated) return unexpected(activated.error());
        }
    }
    shared_journal_active_ = true;
    for (auto& sh : shards_) sh->shared_owner_open_.store(true, std::memory_order_release);
    return {};
}

void Host::start() {
    if (journal_backed() &&
        (!shared_journal_active_ || quiesced_.load(std::memory_order_acquire))) {
        OLY_LOG_ERROR(session, "journal owner_start_without_activation");
        return;
    }
    pool_->start();
    runtime_started_ = true;
}

void Host::quiesce_shared_journal() {
    for (auto& sh : shards_) sh->close_shared_owner();
    if (!shared_journal_active_) return;   // No live generation, and no offline direct fallback.

    const auto owners_running = [&] {
        return pool_ != nullptr && pool_->started() &&
               std::none_of(shards_.begin(), shards_.end(), [](const auto& sh) {
                   return sh->io().stopped() || sh->io().get_executor().running_in_this_thread();
               });
    };
    const auto owner_barrier = [&](Shard& sh, auto work) {
        if (!owners_running()) return false;
        try {
            return run_shared_owner(sh.io(), [raw = &sh, life = std::weak_ptr{sh.callback_life_}, work]
                                             (const auto& permitted) {
                return !life.expired() && work(*raw, permitted);
            });
        } catch (...) {
            OLY_LOG_ERROR(session, "shared journal owner_barrier_fault");
            return false;
        }
    };

    bool frozen = owners_running();
    for (auto& sh : shards_) {
        if (!frozen) break;
        frozen = owner_barrier(*sh, [](Shard& owner, const auto&) { return owner.freeze_shared_owner(); });
    }
    // Seal every journal even if an owner did not rendezvous: never grant exclusive
    // writes in that case. Group mode has one domain per shard, shared mode one total.
    bool sealed = true;
    if (shared_session_journal_) {
        sealed = shared_session_journal_->seal();
    } else {
        for (const auto& journal : group_session_journals_) {
            const bool step = journal->seal();
            sealed = step && sealed;
        }
    }
    shared_journal_active_ = false;
    writer_->wait_idle();
    if (!frozen || !sealed) {
        OLY_LOG_ERROR(session, "journal freeze_or_seal_failed frozen={} sealed={}", frozen, sealed);
        return;
    }
    for (auto& sh : shards_) {
        if (!owner_barrier(*sh, [](Shard& owner, const auto&) { return owner.settle_shared_slots(); })) {
            OLY_LOG_ERROR(session, "shared journal completion_barrier_failed");
            return;
        }
    }
    bool drained = true;
    if (shared_session_journal_) {
        drained = shared_session_journal_->finish_drain();
    } else {
        for (const auto& journal : group_session_journals_) {
            const bool step = journal->finish_drain();
            drained = step && drained;
        }
    }
    if (!owners_running() || !drained) {
        OLY_LOG_ERROR(session, "shared journal finish_drain_failed");
        return;
    }
    // Exclusive write domain per shard: wait for each shard before dispatching the next.
    for (auto& sh : shards_) {
        if (!owner_barrier(*sh, [](Shard& owner, const auto& permitted) {
                return owner.quiesce_impl(permitted);
            })) {
            OLY_LOG_ERROR(session, "shared journal exclusive_quiesce_failed");
            return;
        }
    }
}

void Host::quiesce() {
    // E3.1 停机序①：先在各 loop 上收尾（在途批等完成 + 滞留事实直写），再停池。
    // 逐分片 post + future 等待：保证 quiesce 与拍泵同线程、无数据竞争。
    // 拍泵已因 stopping_ 停止提交新批，故 quiesce 后 store 不再有新写入。
    if (quiesced_.exchange(true)) return;   // 幂等：stop 可能被重复调用
    if (journal_backed()) {
        quiesce_shared_journal();
        return;
    }
    const bool running = pool_ != nullptr && pool_->started();
    // 池没起过 = 没有 loop 线程：往 io post 任务再等 future 会**永远等不到执行者**
    // （停机期最典型的自我死锁）。此时内联收尾——没有并发，语义等价。
    std::vector<std::future<void>> done;
    done.reserve(shards_.size());
    for (auto& sh : shards_) {
        if (!running) {
            sh->quiesce();
            continue;
        }
        auto p = std::make_shared<std::promise<void>>();
        done.push_back(p->get_future());
        boost::asio::post(sh->io(), [raw = sh.get(), p] {
            raw->quiesce();
            p->set_value();
        });
    }
    for (auto& f : done) {
        // 有限等待：停机路径上的无限等待等于"杀不掉进程"（现场只能强杀，日志全丢）。
        // 超时说明 loop 被卡住（在途批等不到完成 / post 进不去），必须**大声报错**再
        // 继续停机——静默挂起比数据风险更难查。
        if (f.wait_for(std::chrono::seconds(kQuiesceWaitS)) != std::future_status::ready) {
            OLY_LOG_ERROR(session, "session quiesce_timeout shards={} waited_s={}",
                          shards_.size(), kQuiesceWaitS);
        }
    }
}

void Host::stop() noexcept {
    runtime_started_ = false;
    quiesce();           // ① 先收尾（loop 存活：完成回投可达、批可直写）
    pool_->stop();       // ② 停池（分片析构须在其后）
    // ③ 车道排空（默认车道形态也须收口：在途批引用本 Host 的 stores）
    (writer_ != nullptr ? writer_ : &exec::default_writer_lane())->wait_idle();
}

SessionRuntime* Host::session(const domain::SessionId id) noexcept {
    return shard_for(id).session(id);
}

void Shard::attach_autonomy_for_session(const domain::SessionId id) {
    if (!journal_backed() || !autonomy_factory_) return;
    auto* rt = session(id);
    if (rt == nullptr) return;
    const auto* sess = registry_ != nullptr ? registry_->session(id) : nullptr;
    if (sess == nullptr) return;
    for (const auto& member : sess->members) {
        const auto* pr = registry_->principal(member.principal);
        if (pr == nullptr || pr->kind != domain::PrincipalKind::Persona) continue;
        // Idempotent: an activation path must not mount a second driver for the same
        // persona (two drivers would double every decision).
        if (rt->autonomy_driver_of(member.principal) != nullptr) continue;
        auto driver = autonomy_factory_(id, member.principal);
        if (driver == nullptr) continue;
        rt->attach_autonomy(member.principal, std::move(driver));
    }
}

// 自治装配：成员校验在分片侧做（注册表是域态唯一源，投影里的 members 即权限源）。
// 拒绝非成员 = 防止给"不在会话里的人"挂驱动，那会产出一条无权限的发言事实。
bool Shard::attach_autonomy(const domain::SessionId id, const domain::PrincipalId persona,
                            std::unique_ptr<AutonomyDriver> driver) {
    if (shared_session_journal_) return false;
    auto* rt = session(id);
    if (rt == nullptr || driver == nullptr) return false;
    const auto* sess = registry_ != nullptr ? registry_->session(id) : nullptr;
    if (sess == nullptr) return false;
    const bool member = std::any_of(sess->members.begin(), sess->members.end(),
                                    [persona](const domain::Member& m) {
                                        return m.principal == persona;
                                    });
    if (!member) return false;
    rt->attach_autonomy(persona, std::move(driver));
    return true;
}

bool Host::attach_autonomy(const domain::SessionId id, const domain::PrincipalId persona,
                           std::unique_ptr<AutonomyDriver> driver) {
    if (shared_session_journal_) return false;
    return shard_for(id).attach_autonomy(id, persona, std::move(driver));
}

}   // namespace oly::session
