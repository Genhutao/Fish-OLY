#include "oly/session/shard.hpp"

#include "oly/session/handoff.hpp"
#include "oly/session/migration.hpp"

#include "oly/replica/replica.hpp"
#include "oly/tier/service.hpp"
#include "oly/tier/tier.hpp"

#include "oly/exec/beat_pump.hpp"
#include "oly/log/log.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/post.hpp>

#include <algorithm>
#include <future>
#include <utility>

namespace oly::session {
namespace {

// 拍延迟周期汇报节拍（E1.3 DEBUG 汇报）
constexpr uint64_t kBeatReportEvery = 512;

// 停机收尾的单分片等待上界（秒）。正常路径是毫秒级（等一次在途批落盘）；
// 超时只可能意味着 loop 卡住，此时报 ERROR 继续停机——绝不把"杀不掉进程"当默认行为。
constexpr int kQuiesceWaitS = 10;

// 单会话一拍 = 一个协程。**必须是自由函数按值收参，不能写成捕获型协程 lambda**：
// 捕获型 lambda 作为 co_spawn 的实参时是临时对象，表达式结束后即销毁；协程帧
// 保存的是指向它的 `this`——协程恢复时通过悬垂 `this` 读捕获变量，O2 下踩内存
// （Release 独有 SIGSEGV 的根因，详见 docs/04-engineering.md）。按值参数会被拷进协程帧，
// 生命周期与帧一致。门禁令牌见 tests/gate/gate_scan.hpp。
boost::asio::awaitable<void> tick_session(SessionRuntime* rt, const uint64_t now_ms) {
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
    // 堆式构造：拍泵协程捕获 this，地址必须稳定
    std::unique_ptr<Shard> s(
        new Shard(deps, Channel(deps.io.get_executor(), deps.inbox_capacity)));
    boost::asio::co_spawn(deps.io,
                          exec::beat_loop(std::chrono::milliseconds(deps.tick_period_ms),
                                          [raw = s.get()](const uint64_t now) { raw->on_beat(now); }),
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
      inbox_(std::move(ch)),
      sink_(std::move(deps.sink)),
      tier_(deps.tier),
      replica_(deps.replica),
      rebuild_driver_(deps.rebuild_driver),
      rebuild_pre_step_(deps.rebuild_pre_step) {}

Shard::~Shard() {
    // 生命周期契约：pool.stop() 先于分片析构；拍泵协程捕获 this，通道随 io 一并消亡
}

Result<SessionRuntime*> Shard::create_session(const domain::SessionId id, const uint64_t now_ms) {
    const uint64_t k = SessionRuntime::key(id);
    if (sessions_.contains(k)) return unexpected(err("session:exists", "already on this shard"));

    auto store = logdb::SegmentStore::open(
        store_root_ / id.str(), events::StreamRef{events::StreamKind::Session, id.bytes()}, 0);
    if (!store) return unexpected(store.error());
    auto owned = std::make_shared<logdb::SegmentStore>(std::move(store.value()));

    SessionRuntime::Deps d{*registry_, *owned, wheel_, period_ms_, snapshot_root_ / id.str(),
                           identity_src_};
    d.envelope = envelope_;
    d.memory = memory_;
    d.memory_writer = memory_writer_;
    d.reflection_policy = reflection_policy_;
    d.tool_executor = tool_executor_;
    d.tool_backend = tool_backend_;
    d.quota_consume = quota_consume_;   // C1：准入早退（空 = 旁路）
    d.writer = deps_writer_;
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
    stores_.emplace(k, owned);
    resident_.insert(k);   // 驻留读面：此后任意线程可见"在这一片"
    attach_tier(id, owned);      // 归档登记（空服务 = no-op）
    attach_replica(id, owned);   // 复制登记（空服务 = no-op）
    OLY_LOG_DEBUG(session, "session create sid={} load={}", id.str(), sessions_.size());
    return raw;
}

Result<SessionRuntime*> Shard::recover_session(const domain::SessionId id, const uint64_t now_ms) {
    const uint64_t k = SessionRuntime::key(id);
    if (sessions_.contains(k)) return unexpected(err("session:exists", "already on this shard"));

    auto store = logdb::SegmentStore::open(
        store_root_ / id.str(), events::StreamRef{events::StreamKind::Session, id.bytes()}, 0);
    if (!store) return unexpected(store.error());
    auto owned = std::make_shared<logdb::SegmentStore>(std::move(store.value()));

    SessionRuntime::Deps d{*registry_, *owned, wheel_, period_ms_, snapshot_root_ / id.str(),
                           identity_src_};
    // 与 create_session 同一套装配：恢复会话若漏接 writer/post_to_loop，会退到
    // default_writer_lane（失去本分片的组提交归属）且完成回调不回本 loop——
    // 表现为恢复后的会话写路径与新建会话不一致（P25 预算表之外）。
    d.writer = deps_writer_;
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
    auto rt = SessionRuntime::recover(id, d, now_ms);
    if (!rt) return unexpected(rt.error());

    auto up = std::make_unique<SessionRuntime>(std::move(rt.value()));
    SessionRuntime* raw = up.get();
    sessions_.emplace(k, std::move(up));
    stores_.emplace(k, owned);
    resident_.insert(k);
    attach_tier(id, owned);      // 恢复同样可归档（重启后从 sink 游标续接）
    attach_replica(id, owned);   // 恢复同样可复制（游标从备份侧派生）
    OLY_LOG_DEBUG(session, "session recover sid={} load={}", id.str(), sessions_.size());
    return raw;
}

bool Shard::post(const domain::SessionId to, Command cmd, const bool background) {
    // 线程安全受理（有界，满即拒 = 背压 01 §4）；通道签名 void(ec, Delivery)：
    // 消息显式携带 ec 槽位（本版 asio try_send 无计数参数）。
    // 投递与 pump_inbox 的接收互斥：channel 非线程安全（见 inbox_mu_ 注释）。
    const std::lock_guard lk(inbox_mu_);
    return inbox_.try_send(boost::system::error_code{},
                           Delivery{to, std::move(cmd), background});
}

void Shard::on_beat(const uint64_t now_ms) {
    if (stopping_.load(std::memory_order_acquire)) return;   // 停机收尾中：不再提交新批
    last_beat_ms_ = now_ms;   // D1：新会话时间锚 = 本分片拍域当前时刻（单调）
    const auto t0 = std::chrono::steady_clock::now();

    pump_inbox();   // 先收交互输入（绝对优先于拍驱动，01 §3）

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
        boost::asio::co_spawn(io_, tick_session(rt, now_ms), boost::asio::detached);
        auto dr = rt->drain_async(64);   // 唤醒即批（E3.1：受理异步，完成回 loop）
        if (!dr) {
            OLY_LOG_ERROR(session, "session drain_fail sid_key={} code={} reg_head={}", due,
                          dr.error().code, rt->session().head_seq);
        }
    }
    // 入站命令不必等轮式拍：有滞留即排空（交互延迟 ≤ 1 拍的兜底）
    for (auto& [key, rt] : sessions_) {
        if (rt->pending() > 0) (void)rt->drain_async(64);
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

    if (snapshot_cursor_ >= snapshot_ring_.size()) {
        if (now_ms < next_snapshot_ms_) return;
        // 新起一轮：键集排序后轮转（确定性序，重启/任意拍点得到的扫描序一致）
        snapshot_ring_.clear();
        snapshot_ring_.reserve(sessions_.size());
        for (const auto& [k, rt] : sessions_) snapshot_ring_.push_back(k);
        std::sort(snapshot_ring_.begin(), snapshot_ring_.end());
        snapshot_cursor_ = 0;
        next_snapshot_ms_ = now_ms + snapshot_period_ms_;
        if (snapshot_ring_.empty()) return;
    }

    std::size_t budget = kSnapshotsPerSweep;
    while (budget-- > 0 && snapshot_cursor_ < snapshot_ring_.size()) {
        const auto k = snapshot_ring_[snapshot_cursor_++];
        const auto it = sessions_.find(k);
        if (it == sessions_.end()) continue;
        auto* rt = it->second.get();
        if (!rt->snapshot_pending()) continue;   // 无新提交：不写空快照（省盘省 IO）
        auto data = rt->capture_snapshot();       // 值副本，无哈希无 IO
        const auto seq = data.seq;
        if (!snapshot_writer_->try_post(rt->snapshot_dir(), std::move(data))) {
            // 队列满（写者跟不上）：不推进位点，本轮停手，下一轮重试。
            // 快照是加速器 —— 这里绝不等待、绝不回压会话 loop。
            --snapshot_cursor_;
            break;
        }
        rt->mark_snapshot(seq);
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
    const bool removed = sessions_.erase(k) > 0;
    stores_.erase(k);
    if (removed) resident_.erase(k);   // 与 sessions_ 同步摘除驻留标记
    // 轮转扫描序里可能残留本键：sweep 找不到 session 会跳过，下一轮重建即自然剔除。
    return removed;
}

Result<std::string> Shard::export_handoff_sync(const domain::SessionId id,
                                                const domain::PrincipalId actor) {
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

    const auto raw = handoff::encode(h);
    // 摘除源 runtime/store：与 L1 同进程迁移同序（先 runtime 后 store）。
    drop_session(id);
    return handoff::to_text(raw);
}

Result<void> Shard::import_handoff_sync(const domain::SessionId id, const std::string_view text,
                                        const domain::PrincipalId actor) {
    const uint64_t k = SessionRuntime::key(id);
    if (sessions_.contains(k)) {
        return unexpected(err("session:handoff-exists", "target already holds the session"));
    }
    const auto raw = handoff::from_text(text);
    if (!raw) return unexpected(err("session:handoff-text", "bad handoff payload text"));
    auto h = handoff::decode(*raw);
    if (!h) return unexpected(err("session:handoff-decode", "corrupt or mismatched payload"));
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
    stores_.emplace(k, owned);
    resident_.insert(k);
    attach_tier(id, owned);
    attach_replica(id, owned);
    return {};
}

void Shard::attach_tier(const domain::SessionId id,
                        const std::shared_ptr<logdb::SegmentStore>& store) {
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
                           const std::shared_ptr<logdb::SegmentStore>& store) {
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

void Shard::quiesce() {
    stopping_.store(true, std::memory_order_release);   // 先关门：后续拍不再提交新批
    for (auto& [key, rt] : sessions_) {
        if (const auto r = rt->quiesce(); !r) {
            OLY_LOG_ERROR(session, "session quiesce_fail sid_key={} code={}", key, r.error().code);
            continue;
        }
        // 停机拍快照：这是唯一"没有流量、可以安心做文件写"的时刻，所以不走 offload
        // （热路径写盘才是要禁的）。失败只告警：快照是恢复加速，缺了退回全量重放，
        // 不能因为拍快照失败而让停机卡住。
        if (const auto snap = rt->snapshot_now(); !snap) {
            OLY_LOG_WARN(session, "snapshot_at_quiesce_fail sid_key={} code={}", key,
                         snap.error().code);
        }
    }
}

void Shard::pump_inbox() {
    Delivery d;
    for (;;) {
        bool got = false;
        {
            const std::lock_guard lk(inbox_mu_);   // 与 post() 的投递互斥
            got = inbox_.try_receive([&](boost::system::error_code, Delivery v) {
                d = std::move(v);
                return true;
            });
        }
        if (!got) break;
        const auto it = sessions_.find(SessionRuntime::key(d.sid));
        if (it == sessions_.end()) {
            // 分片路由是纯函数 key % N，正常路径下会话必然在本分片。
            // 落到这里 = 路由与会话归属已脱节（错误 / 过期投递 / 未来迁移竞态）。
            // L1 动态迁移暂缓：既然没有协议会"合法地"造成这种状态，就不能
            // 用注释把它粉饰成"等协议处理"——静默丢命令必须变成可见故障。
            OLY_LOG_WARN_RATE(91, 4, session,
                              "session post no local shard sid={} bg={} dropped",
                              d.sid.str(), d.background);
            continue;
        }
        const auto r = d.background ? it->second->enqueue_background(std::move(d.cmd))
                                    : it->second->enqueue(std::move(d.cmd));
        (void)r;
    }
}

// ── Host ─────────────────────────────────────────────────────────────

Result<Host> Host::create(const Deps deps) {
    Host h;
    h.pool_ = &deps.pool;
    h.period_ms_ = deps.tick_period_ms;
    h.writer_ = deps.writer;
    // 路由表在装配期就存在（哪怕最终一条绑定都没有）：引导期 bind 与取模同值，
    // 迁移后才分叉。shared_ptr 让迁移链可以安全捕获它而不绑 Host 生命周期。
    h.router_ = std::make_shared<exec::SessionRouter>();
    h.migrating_ = std::make_shared<exec::RcuKeySet>();
    for (std::size_t i = 0; i < deps.pool.size(); ++i) {
        Shard::Deps d{deps.pool.at(i), deps.registry, deps.identity, deps.tick_period_ms,
                      deps.store_root, deps.snapshot_root, 4096, deps.sink, deps.writer,
                      deps.envelope, deps.memory, deps.memory_writer, deps.reflection_policy,
                      deps.tool_executor, deps.tool_backend, deps.snapshot_writer,
                      deps.snapshot_period_ms, deps.quota_consume, deps.tier, deps.replica,
                      deps.rebuild_driver, deps.rebuild_pre_step};
        auto sh = Shard::create(d);
        if (!sh) return unexpected(sh.error());
        h.shards_.push_back(std::move(sh.value()));
    }
    return h;
}

Result<SessionRuntime*> Host::create_session(const domain::SessionId id, const uint64_t now_ms) {
    auto r = shard_for(id).create_session(id, now_ms);
    if (r) note_route(id);
    return r;
}

Result<SessionRuntime*> Host::recover_session(const domain::SessionId id, const uint64_t now_ms) {
    auto r = shard_for(id).recover_session(id, now_ms);
    if (r) note_route(id);
    return r;
}

std::optional<std::size_t> Host::loop_of(const domain::SessionId id) const noexcept {
    if (router_ == nullptr) return std::nullopt;
    return router_->loop_of(SessionRuntime::key(id));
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

bool Host::is_migrating(const domain::SessionId id) const noexcept {
    return migrating_ != nullptr && migrating_->contains(SessionRuntime::key(id));
}

bool Host::recover_async(const domain::SessionId id,
                         std::function<void(Result<void>)> done) {
    if (shards_.empty() || done == nullptr) return false;
    Shard& sh = shard_for(id);
    boost::asio::post(sh.io(), [&sh, id, done = std::move(done)]() mutable {
        auto rt = sh.recover_session(id, sh.beat_now_ms());
        done(rt ? Result<void>{} : unexpected(rt.error()));
    });
    return true;
}

void Shard::apply_envelope(const config::Envelope& env) {
    envelope_ = env;   // 先换分片包络：此后创建/恢复的会话直接用新边界
    for (auto& [key, rt] : sessions_) {
        rt->rebind_envelope(env);
    }
}

bool Host::apply_envelope(const config::Envelope env, std::function<void()> done) {
    if (shards_.empty() || done == nullptr) return false;
    // 计数用 shared_ptr：done 可能在本调用返回后才被最后一个分片调用。
    auto pending = std::make_shared<std::atomic<std::size_t>>(shards_.size());
    for (auto& sh : shards_) {
        Shard* p = sh.get();   // 不能捕获循环引用变量：循环结束即悬垂
        boost::asio::post(p->io(), [p, env, pending, done] {
            p->apply_envelope(env);
            // acq_rel + 返回值判断：只有"减到 0 的那一个"回调，且其前的所有写入
            // （各分片已完成钳制）对回调方可见。
            if (pending->fetch_sub(1, std::memory_order_acq_rel) == 1) done();
        });
    }
    return true;
}

bool Shard::schedule_create_session(const domain::SessionId id) {
    boost::asio::post(io_, [this, id, now = last_beat_ms_] {
        if (sessions_.contains(SessionRuntime::key(id))) return;   // 幂等
        const auto r = create_session(id, now);
        if (!r) {
            OLY_LOG_WARN(session, "runtime create on demand failed sid={} err={}",
                         id.str(), r.error().message);
        }
    });
    return true;
}

bool Host::schedule_create_session(const domain::SessionId id) {
    return shard_for(id).schedule_create_session(id);
}

bool Host::post(const domain::SessionId to, Command cmd, const bool background) {
    return shard_for(to).post(to, std::move(cmd), background);
}

bool Host::migrate_session(const domain::SessionId id, const std::size_t target_shard,
                           const domain::PrincipalId actor,
                           std::function<void(Result<void>)> done) {
    if (router_ == nullptr || target_shard >= shards_.size()) return false;
    const uint64_t k = SessionRuntime::key(id);
    const std::size_t from = router_->loop_of(k).value_or(k % shards_.size());
    if (from >= shards_.size() || from == target_shard) return false;   // 已在目标 / 不可达

    Shard* src = shards_[from].get();
    Shard* dst = shards_[target_shard].get();
    auto router = router_;   // 捕获副本：迁移途中 Host 被销毁也不会留下悬垂引用
    auto migrating = migrating_;   // 同上：窗口标记的生命周期不绑 Host

    // ── 阶段 1（源 loop）：导出 → 落 out 事实 → 冻结 → 摘除 → 改绑 ──
    boost::asio::post(src->io(), [src, dst, router, migrating, id, k, target_shard, from, actor,
                                  done = std::move(done)]() mutable {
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
        (void)router->rebind(k, target_shard);
        src->drop_session(id);   // 释放 store：目标才能打开同一目录

        auto holder = std::make_shared<MigrationPlan>(std::move(plan.value()));
        // ── 阶段 2（目标 loop）：恢复 → 导入 → 落 in 事实 ──
        boost::asio::post(dst->io(), [dst, id, from, actor, holder, mark,
                                      done = std::move(done)]() mutable {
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
    if (shards_.empty()) return false;
    Shard& src = shard_for(id);
    boost::asio::post(src.io(), [&src, id, actor, done = std::move(done)]() mutable {
        done(src.export_handoff_sync(id, actor));
    });
    return true;
}

bool Host::import_handoff(const domain::SessionId id, std::string text,
                          const domain::PrincipalId actor,
                          std::function<void(Result<void>)> done) {
    if (shards_.empty()) return false;
    Shard& dst = shard_for(id);
    boost::asio::post(dst.io(), [&dst, id, text = std::move(text), actor,
                                 done = std::move(done)]() mutable {
        done(dst.import_handoff_sync(id, text, actor));
    });
    return true;
}

void Host::start() { pool_->start(); }

void Host::quiesce() {
    // E3.1 停机序①：先在各 loop 上收尾（在途批等完成 + 滞留事实直写），再停池。
    // 逐分片 post + future 等待：保证 quiesce 与拍泵同线程、无数据竞争。
    // 拍泵已因 stopping_ 停止提交新批，故 quiesce 后 store 不再有新写入。
    if (quiesced_.exchange(true)) return;   // 幂等：stop 可能被重复调用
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
    quiesce();           // ① 先收尾（loop 存活：完成回投可达、批可直写）
    pool_->stop();       // ② 停池（分片析构须在其后）
    // ③ 车道排空（默认车道形态也须收口：在途批引用本 Host 的 stores）
    (writer_ != nullptr ? writer_ : &exec::default_writer_lane())->wait_idle();
}

SessionRuntime* Host::session(const domain::SessionId id) noexcept {
    return shard_for(id).session(id);
}

// 自治装配：成员校验在分片侧做（注册表是域态唯一源，投影里的 members 即权限源）。
// 拒绝非成员 = 防止给"不在会话里的人"挂驱动，那会产出一条无权限的发言事实。
bool Shard::attach_autonomy(const domain::SessionId id, const domain::PrincipalId persona,
                            std::unique_ptr<AutonomyDriver> driver) {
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
    return shard_for(id).attach_autonomy(id, persona, std::move(driver));
}

}   // namespace oly::session
