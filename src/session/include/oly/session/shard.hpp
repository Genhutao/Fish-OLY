// OLY · session —— 会话分片与宿主（01 §1 / 13 §4 步骤 3）：多 loop 同进程托管。
//   Shard  = 一组会话流 + 一个绑定 loop（单写者域）：轮式调度、两车道队列、
//            感知缓冲、段存储全部归属本 loop；跨 loop 只经有界通道（受理）
//            与只读身份快照（权限）。
//   Host   = 分片表 + 每分片拍泵协程（exec::beat_loop）+ 会话→分片路由。
// 默认路由 = 会话键 % 分片数（确定性零锁，路由表只存迁移偏离项）；同进程跨分片
// 迁移与 handoff 切片已接入，跨节点写权栅栏/可中断切换仍未完成。
#pragma once

#include "oly/domain/domain.hpp"
#include "oly/exec/loop_pool.hpp"
#include "oly/exec/rcu_key_set.hpp"
#include "oly/exec/session_router.hpp"
#include "oly/exec/tick_wheel.hpp"
#include "oly/logdb/store.hpp"
#include "oly/session/replay.hpp"
#include "oly/session/session_runtime.hpp"
#include "oly/session/snapshot_writer.hpp"

#include <boost/asio/experimental/channel.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/system/system_error.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace oly::tier {
class TierService;
}   // namespace oly::tier

namespace oly::replica {
class ReplicaService;
}   // namespace oly::replica

namespace oly::logdb {
class GroupSegmentLog;   // P0-4: per-shard grouped journal (thin SharedJournal facade)
}   // namespace oly::logdb

namespace oly::session {

// Confirmed startup state only: the exclusive next sequence and its reader travel together.
using ReceiptBootstrapHook = std::function<void(domain::SessionId, uint64_t,
                                                const std::vector<MessageReceipt>&,
                                                std::shared_ptr<const logdb::StreamReader>)>;

// 有界拍延迟环形（B11/E1.3）：容量固定，满则滚动覆盖——拍耗时观测数据源。
// percentile 取样排容量副本（≤1024 元素，低频调用）；观测面另有 DEBUG 周期汇报。
class BeatRing {
public:
    void push(const double ms) noexcept {
        buf_[head_] = ms;
        head_ = (head_ + 1) % buf_.size();
        if (n_ < buf_.size()) ++n_;
    }
    std::size_t size() const noexcept { return n_; }
    std::vector<double> snapshot() const {
        std::vector<double> out;
        out.reserve(n_);
        for (std::size_t i = 0; i < n_; ++i) {
            const std::size_t idx = (head_ + buf_.size() - n_ + i) % buf_.size();
            out.push_back(buf_[idx]);
        }
        return out;
    }
    double percentile(double p) const {
        if (n_ == 0) return 0.0;
        auto v = snapshot();
        std::sort(v.begin(), v.end());
        const auto idx = static_cast<std::size_t>(
            p * static_cast<double>(v.size() - 1) + 0.5);
        return v[idx < v.size() ? idx : v.size() - 1];
    }

private:
    static constexpr std::size_t kCap = 1024;
    std::array<double, kCap> buf_{};
    std::size_t head_ = 0;
    std::size_t n_ = 0;
};

class Shard {
public:
    struct Deps {
        boost::asio::io_context& io;
        domain::DomainRegistry& registry;                            // 引导装配 + 会话投影宿主
        IdentitySource identity;                                     // 身份快照源（F3：按需读取）
        uint64_t tick_period_ms = 1000;
        std::filesystem::path store_root;                            // 段目录 = root/<sid>
        std::filesystem::path snapshot_root;                         // 快照目录 = root/<sid>
        std::size_t inbox_capacity = 4096;                           // 跨 loop 通道界（01 §4）
        // 提交外送（10 §5）：每分片一份，透传至会话运行时 on_commit
        std::function<void(const events::EventEnvelope&)> sink;
        // E3.1 writer 车道（Host/Server 持有；空 = 默认车道）
        exec::WriterSink* writer = nullptr;
        // 平台包络（08 §2）：追加在末尾以保持既有位置初始化不变
        config::Envelope envelope{};
        // 长期记忆册（跨会话共享，Server 持有；空 = 记忆面关闭）
        memory::Store* memory = nullptr;
        // M2 运行期反思写者（空 = 同步装配形态）与窗口策略（两路径共用）
        memory::MemoryWriter* memory_writer = nullptr;
        ReflectionPolicy reflection_policy{};
        tool::ToolExecutor* tool_executor = nullptr;
        std::shared_ptr<sandbox::Backend> tool_backend;
        // R2 周期快照：写盘走 Host/Server 持有的专用单写者（空 = 周期快照关闭，
        // 仅保留停机快照）。period = 0 同样关闭——测试与直连形态保持旧行为。
        SnapshotWriter* snapshot_writer = nullptr;
        uint32_t snapshot_period_ms = 0;
        // C1 准入配额早退（空 = 旁路，既有黄金流不变）。只读水位判定，
        // 不写配额册——写侧唯一属网关（预留-结算）。
        std::function<Result<void>(domain::PrincipalId, std::uint64_t)> quota_consume;
        // 归档服务（空 = 关闭）：会话流在创建/恢复时登记、摘除时注销。
        // 只登记读面（durable 游标 + read_range），不参与写路径。
        tier::TierService* tier = nullptr;
        // 主备复制（空 = 不复制）：会话流在创建/恢复时登记、摘除时注销。
        // 与归档同一条读面纪律（只读 durable 游标 + read_range），不参与写路径。
        replica::ReplicaService* replica = nullptr;
        // 跨节点交接：目标侧按身份表重建策略对象（见 Host::Deps 同名注释）。
        std::function<std::unique_ptr<AutonomyDriver>(domain::PrincipalId)> rebuild_driver;
        std::function<PreStepHook()> rebuild_pre_step;
        bool durable_message_receipts = false;
        ReceiptBootstrapHook receipt_bootstrap;
        std::function<void(domain::SessionId, CommandId, domain::PrincipalId, ContentId)> receipt_retryable_drop;
        bool receipt_ready_dispatch = false;
        bool receipt_timing = false;
        std::size_t writer_credit_owner = 0;   // Host assigns each shard a distinct slot.
        std::shared_ptr<logdb::JournalDomain> shared_session_journal{};
        // P0-4 group mode: this shard's own journal (one writer domain per shard).
        // Mutually exclusive with shared_session_journal.
        std::shared_ptr<logdb::GroupSegmentLog> group_session_journal{};
        // 共享模式：会话激活后按 Persona 成员装配决策驱动。返回 nullptr = 该成员
        // 不装配。段模式仍走 Host::attach_autonomy 的显式引导入口。
        std::function<std::unique_ptr<AutonomyDriver>(domain::SessionId, domain::PrincipalId)>
            autonomy_factory;
        // 每分片常驻 runtime 上限（0 = 不限）。只约束运行态，不约束注册表/日志；
        // 超限时回收空闲 runtime，下一次命令按需恢复。
        // 追加在末尾：保持既有聚合初始化的位置不变。
        std::size_t max_resident_sessions = 0;
        // 回收通知：共享/回执形态的读面（StreamReader/回执索引）挂在 API 侧，
        // 必须在 runtime 摘除时同步释放，否则句柄会留在缓存里。
        std::function<void(std::span<const domain::SessionId>)> on_session_evicted;
        // Test seams for batch-genesis failure/idempotency coverage (Host owns the
        // loop; Shard only receives them for aggregate compatibility).
        std::size_t bootstrap_chunk_override = 0;
        std::size_t bootstrap_fail_after_chunks = 0;
        // P1-6: local write-generation carried by handoff payloads. 0 = unfenced.
        std::uint64_t replica_epoch = 0;
    };

    // 堆式构造（拍泵协程捕获 this）；泵协程在此入队，随池 start 生效。
    static Result<std::unique_ptr<Shard>> create(Deps deps);
    ~Shard();
    Shard(const Shard&) = delete;
    Shard& operator=(const Shard&) = delete;

    // 引导期（loop 未运行时）装配：段存储 + 运行时（created 事实）+ 轮式登记
    Result<SessionRuntime*> create_session(domain::SessionId id, uint64_t now_ms);

    // 引导期恢复（05 §6）：快照 + 补重放；会话 canon/成员须已在注册表
    Result<SessionRuntime*> recover_session(domain::SessionId id, uint64_t now_ms);

    // 跨 loop inbox 受理；admitted 在 owner loop 反馈最终 runtime 入队结果，非提交回执。
    // 返回 false 表示 inbox 拒绝，admitted 不会调用。
    using AdmissionCallback = std::function<void(SessionRuntime::Enqueue)>;
    bool post(domain::SessionId to, Command cmd, bool background = false,
              AdmissionCallback admitted = {});

    // D1：运行期建会话 —— 把装配投递到本分片 loop 执行（调用方线程安全，
    // 不等待完成）。返回 true = 已投递；重复 id 在 loop 内幂等跳过。
    bool schedule_create_session(domain::SessionId id);
    // 带完成回调的变体（批量建场用）：done 在 owner loop 线程执行。
    // 共享日志形态的完成点在 finish_shared_create，暂不支持回调。
    bool schedule_create_session(domain::SessionId id,
                                 std::function<void(Result<void>)> done);

    // 拍（beat_loop 驱动，loop 线程）：入站转投 → 轮式到期 advance+drain → 滞留排空
    void on_beat(uint64_t now_ms);

    // 运行期包络下发（loop 线程）：换本分片包络 + 本分片全部会话按新边界重钳制。
    // 分片包络也要换，否则此后创建/恢复的会话仍用旧承诺——新老会话两套边界。
    void apply_envelope(const config::Envelope& env);

    // 观测：session() 仅限 loop 内或池停止后使用（跨线程读其状态 = data race）
    SessionRuntime* session(domain::SessionId id) noexcept;

    // 驻留判定：任意线程安全（RCU 快照）。迁移窗口内目标分片尚未 recover 时为 false。
    bool resident(uint64_t key) const noexcept { return resident_.contains(key); }
    // 观测计数：任意线程安全（原子）。resident_count 只统计 sessions_ 中已装配的
    // runtime，不含注册表/日志；activation_backlog 是等待恢复投递的命令数。
    std::size_t resident_count() const noexcept {
        return resident_count_.load(std::memory_order_relaxed);
    }
    std::size_t activation_backlog() const noexcept {
        return activation_backlog_.load(std::memory_order_relaxed);
    }

    // 自治装配（06 §1 生产入口）：把决策驱动挂到本分片内会话的角色上。
    // 引导期调用（池未启动）。返回 false = 会话不在本分片 / 运行时未创建 /
    // 该 principal 不是会话成员（非成员挂驱动会产生无权限发言，宁可拒）。
    bool attach_autonomy(domain::SessionId id, domain::PrincipalId persona,
                         std::unique_ptr<AutonomyDriver> driver);

    // 停机收尾（本 loop 线程）：逐会话等待在途批、直写滞留事实（pool.stop 之前）
    void quiesce();
    boost::asio::io_context& io() noexcept { return io_; }   // Host::quiesce 投递收尾任务

    // 迁移窗口专用（loop 线程调用）：摘除会话与其段存储。
    // 顺序必须是**先 runtime 后 store**——runtime 持有 store 指针，反序即悬垂引用。
    // 返回 false = 本分片没有该会话（幂等，不视为错误）。
    bool drop_session(domain::SessionId id);
    // 回收通知：单个/批量。批量让 API 读面一次加锁处理整块，避免 100k 引导
    // 期间逐会话抢同一把 API 互斥。
    void notify_evicted(domain::SessionId id);
    void notify_evicted(std::span<const domain::SessionId> ids);

    // 拍域当前时刻（loop 线程读；迁移在目标 loop 上给新实例定时间锚）。
    // 注意与 beat_ms()（拍耗时环形）区分。
    uint64_t beat_now_ms() const noexcept { return last_beat_ms_; }

    // 跨节点交接（仅 loop 线程调用）：
    //   export_handoff_sync：quiesce → out 事实 → 封载荷（含事件流副本）→ 摘除源 runtime；
    //   import_handoff_sync：重建段存储 → recover → 按身份表重建驱动 → in 事实。
    Result<std::string> export_handoff_sync(domain::SessionId id, domain::PrincipalId actor);
    Result<void> import_handoff_sync(domain::SessionId id, std::string_view text,
                                     domain::PrincipalId actor);

    std::size_t load() const noexcept { return sessions_.size(); }
    const BeatRing& beat_ms() const noexcept { return beat_ms_; }   // 每拍耗时(ms)，有界环形
    std::size_t wheel_size() const noexcept { return wheel_.size(); }
    uint64_t due_seen() const noexcept { return due_seen_.load(std::memory_order_relaxed); }

private:
    friend class Host;
    struct Delivery {
        domain::SessionId sid;
        Command cmd;
        bool background = false;
        uint64_t arrived_at_us = 0;
        AdmissionCallback admitted;
    };
    using Channel = boost::asio::experimental::channel<void(boost::system::error_code, Delivery)>;

    Result<std::shared_ptr<logdb::StreamLog>> open_store(domain::SessionId id);
    Result<SessionRuntime*> create_session_impl(domain::SessionId id, uint64_t now_ms,
                                                std::shared_ptr<logdb::StreamLog> store = {});
    Result<SessionRuntime*> recover_session_impl(domain::SessionId id, uint64_t now_ms,
                                                 bool offline_bootstrap,
                                                 std::shared_ptr<logdb::StreamLog> store = {});
    Result<SessionRuntime*> open_session(domain::SessionId id, uint64_t now_ms);
    bool journal_backed() const noexcept {
        return shared_session_journal_ != nullptr || group_session_journal_ != nullptr;
    }
    bool shared_owner_closed() const noexcept {
        return journal_backed() && !shared_owner_open_.load(std::memory_order_acquire);
    }
    // Live shared creation: commit genesis through the writer lane, then recover the
    // confirmed stream into a resident runtime. Owner loop only.
    void begin_shared_create(domain::SessionId id, uint64_t now_ms);
    void submit_shared_create(uint64_t key);
    void finish_shared_create(domain::SessionId id);
    void close_shared_owner();
    bool freeze_shared_owner();
    bool settle_shared_slots();
    bool quiesce_impl(const std::function<bool()>& shared_exclusive = {});
    void publish_receipt_bootstrap(domain::SessionId id, std::shared_ptr<logdb::StreamLog> store,
                                   const std::vector<MessageReceipt>& receipts);
    // Shared mode only: mount the configured driver for every Persona member.
    // Runs on the owner loop after a runtime becomes resident; idempotent.
    void attach_autonomy_for_session(domain::SessionId id);

    Shard(Deps deps, Channel&& ch);

    void pump_inbox(std::size_t limit);
    void report_admission(Delivery& delivery, SessionRuntime::Enqueue result);
    void reject_unadmitted();   // owner-only shutdown of bounded inbox/activation work
    void schedule_ready_locked();   // inbox_mu_ held, callable by producers or owner
    void run_ready();
    void drain_ready_sessions(std::size_t budget);
    void note_ready(uint64_t key);  // owner only; enqueue a sid at most once
    // ── 常驻预算与按需激活（P-C/P-D）────────────────────────────────
    // LRU 只记录驻留键（loop 独占）；touch 在创建/恢复/受理时推进。
    void touch_resident(uint64_t key);
    void untouch_resident(uint64_t key) noexcept;
    // 回收一个空闲 runtime：先 quiesce（滞留事实落盘、等在途批），再摘除。
    // false = 没有可回收候选（全部有在途/待落盘工作或形态禁止回收）。
    bool evict_one_idle();
    // 进入新建/恢复前的预算检查。allow_overcommit 只给按需激活用：命令已受理，
    // 允许有限超额并在后续拍回收；新建路径严格拒绝（显式背压，不赌 OOM）。
    bool ensure_resident_slot(bool allow_overcommit);
    // 非驻留但注册表存在的会话：命令先入有界激活队列，pump 末尾恢复后按序投递。
    void queue_for_activation(Delivery&& d);
    void activate_pending();
    bool residency_limited() const noexcept { return max_resident_ != 0; }
    void on_receipt_batch_confirmed(uint64_t key);
    void bind_receipt_dispatch(SessionRuntime::Deps& deps, uint64_t key);
    void set_writer_parked(std::size_t lane, uint64_t key, bool parked);
    void run_writer_credit(std::size_t lane, bool continuation = false);

    // Owner only. Erase by key when the beat wins the retry, without leaving FIFO tombstones.
    struct ParkedWriterLane {
        std::list<uint64_t> fifo;
        std::unordered_map<uint64_t, std::list<uint64_t>::iterator> keys;
        bool continuation_posted = false;

        void erase(uint64_t key);
    };

    // R2 周期快照扫描：每 period 起一轮，逐拍按预算轮转（单拍成本与会话数无关）。
    // 只在 loop 线程调用（读投影 + 读 committed 位点）。
    void sweep_snapshots(uint64_t now_ms);

    // 归档登记（创建/恢复时）：把该会话的只读读面交给归档服务。
    // 只在 loop 线程调用；tier_ == nullptr 时是 no-op（归档未装配）。
    void attach_tier(domain::SessionId id, const std::shared_ptr<logdb::StreamLog>& store);

    // 复制登记：把该会话的持久读面交给复制服务（空服务 = no-op）。
    void attach_replica(domain::SessionId id, const std::shared_ptr<logdb::StreamLog>& store);

    boost::asio::io_context& io_;
    exec::TickWheel wheel_;
    domain::DomainRegistry* registry_;
    IdentitySource identity_src_;   // 身份快照源（F3：透传至会话运行时，按需读取）
    uint64_t period_ms_ = 1000;
    std::filesystem::path store_root_, snapshot_root_;
    std::atomic<bool> shared_owner_open_{false};
    std::shared_ptr<logdb::JournalDomain> shared_session_journal_;
    std::shared_ptr<logdb::GroupSegmentLog> group_session_journal_;
    std::uint64_t replica_epoch_ = 0;   // P1-6 handoff payload generation
    // 读面可跨线程持有流；摘除/析构后在途读取仍能安全读完同一代。
    std::unordered_map<uint64_t, std::shared_ptr<logdb::StreamLog>> stores_;
    std::unordered_map<uint64_t, std::unique_ptr<SessionRuntime>> sessions_;
    struct PendingCreate {
        std::shared_ptr<logdb::StreamLog> store;
        std::shared_ptr<exec::BatchSlot> slot;
        std::unique_ptr<boost::asio::steady_timer> retry;
        uint64_t now_ms = 0;
    };
    std::unordered_map<uint64_t, PendingCreate> pending_creates_;
    // 驻留读面（任意线程可查）：sessions_ 是 loop 独占容器，跨线程直接查就是
    // data race。COW 集合在创建/恢复/摘除时更新（写者恒为本 loop，单写者），
    // 读侧无锁。它是**投影**——真相仍是 sessions_，集合只服务"在不在这一片"。
    exec::RcuKeySet resident_;
    // 常驻预算（loop 独占）：front = 最久未触及。容量上限只约束 sessions_，
    // 不约束注册表/磁盘；回收后会话仍可按需恢复。
    std::size_t max_resident_ = 0;
    std::list<uint64_t> residency_lru_;
    std::unordered_map<uint64_t, std::list<uint64_t>::iterator> residency_pos_;
    // 非驻留会话的命令缓冲：按 key 合并、全局有界。生产者只读原子计数做准入，
    // 真正的恢复与投递在 owner loop 上完成（见 activate_pending）。
    std::unordered_map<uint64_t, std::deque<Delivery>> pending_activation_;
    std::size_t pending_activation_deliveries_ = 0;
    std::atomic<std::size_t> activation_backlog_{0};
    std::atomic<std::size_t> resident_count_{0};
    // 运维面/读面请求的激活（无命令）去重：同一 key 在恢复完成前只投递一次。
    std::unordered_set<uint64_t> activation_requested_;
    std::function<void(std::span<const domain::SessionId>)> on_session_evicted_;
    Channel inbox_;
    // 通道操作序列化：asio `experimental::channel` 非线程安全，而 inbox_ 天生跨线程
    // （生产者 = REST/其他 loop 线程的 try_send，消费者 = 本 loop 的 pump_inbox）。
    // 并发改同一份内部队列 = UB（可能丢消息/损坏链表）。只锁"状态转移"，不跨 await。
    mutable std::mutex inbox_mu_;
    // The producer and owner share the wake bit under inbox_mu_. Only the owner touches the sid queue.
    bool ready_posted_ = false;
    std::deque<uint64_t> ready_sessions_;
    std::unordered_set<uint64_t> ready_keys_;
    std::shared_ptr<const bool> callback_life_ = std::make_shared<const bool>(true);
    std::shared_ptr<const exec::WriterCreditWaiter> writer_credit_waiter_;
    std::unordered_map<std::size_t, ParkedWriterLane> parked_writer_lanes_;
    exec::WriterSink* deps_writer_ = nullptr;   // E3.1：透传至运行时（空 = 默认车道）
    config::Envelope envelope_{};               // 平台包络（08 §2）：透传至每个会话运行时
    memory::Store* memory_ = nullptr;           // 长期记忆册（透传至会话运行时）
    memory::MemoryWriter* memory_writer_ = nullptr;   // M2 反思单写者
    ReflectionPolicy reflection_policy_{};
    tool::ToolExecutor* tool_executor_ = nullptr;
    std::shared_ptr<sandbox::Backend> tool_backend_;
    SnapshotWriter* snapshot_writer_ = nullptr;   // R2：周期快照写盘（空 = 关闭）
    uint32_t snapshot_period_ms_ = 0;             // 0 = 关闭周期快照
    uint64_t next_snapshot_ms_ = 0;               // 下一轮扫描起点（拍域）
    // Resident keys, sorted, maintained on create/recover/drop. Snapshot and the
    // ready-dispatch fallback both walk this ring with a key cursor: no per-round
    // rebuild/sort and no O(total sessions) scan on the beat.
    std::set<uint64_t> session_ring_;
    uint64_t snapshot_cursor_key_ = 0;
    bool snapshot_has_cursor_ = false;
    bool snapshot_round_active_ = false;
    uint64_t fallback_cursor_key_ = 0;
    bool fallback_has_cursor_ = false;
    // C1 准入配额早退（空 = 旁路）
    std::function<Result<void>(domain::PrincipalId, std::uint64_t)> quota_consume_;
    BeatRing beat_ms_;
    std::atomic<uint64_t> due_seen_{0};   // 诊断：累计摘到的到期键数
    std::atomic<bool> stopping_{false};   // quiesce 后停止拍驱动（不再提交新批）
    uint64_t beats_ = 0;                  // 拍计数（DEBUG 周期汇报节拍）
    uint64_t last_beat_ms_ = 0;           // D1：本分片拍域当前时刻（新会话时间锚）
    std::function<void(const events::EventEnvelope&)> sink_;
    tier::TierService* tier_ = nullptr;   // 归档服务（空 = 关闭）
    replica::ReplicaService* replica_ = nullptr;   // 复制服务（空 = 不复制）
    std::function<std::unique_ptr<AutonomyDriver>(domain::PrincipalId)> rebuild_driver_;
    std::function<PreStepHook()> rebuild_pre_step_;
    std::function<std::unique_ptr<AutonomyDriver>(domain::SessionId, domain::PrincipalId)>
        autonomy_factory_;
    bool durable_message_receipts_ = false;
    ReceiptBootstrapHook receipt_bootstrap_;
    std::function<void(domain::SessionId,CommandId,domain::PrincipalId,ContentId)> receipt_retryable_drop_;
    const bool receipt_timing_;
};

// ── 宿主：N loop × N 分片 ─────────────────────────────────────────────
class Host {
public:
    Host() noexcept = default;   // create() 内先默认构造再填充
    // atomic 成员使默认移动失效；显式声明（quiesced_ 不参与移动语义）
    Host(Host&& other) noexcept
        : pool_(other.pool_), period_ms_(other.period_ms_),
          shards_(std::move(other.shards_)), writer_(other.writer_),
          router_(std::move(other.router_)),
          migrating_(std::move(other.migrating_)),
          durable_message_receipts_(other.durable_message_receipts_),
          shared_session_journal_(std::move(other.shared_session_journal_)),
          group_session_journals_(std::move(other.group_session_journals_)),
          bootstrap_chunk_override_(other.bootstrap_chunk_override_),
          bootstrap_fail_after_chunks_(other.bootstrap_fail_after_chunks_),
          shared_activation_attempted_(other.shared_activation_attempted_),
          shared_journal_active_(other.shared_journal_active_),
          quiesced_(other.quiesced_.load(std::memory_order_relaxed)),
          owns_runtime_(other.owns_runtime_), runtime_started_(other.runtime_started_) {
        other.owns_runtime_ = false;
        other.runtime_started_ = false;
    }
    ~Host() {
        // Safety net: a started Host must quiesce/join before its shards and stores die.
        // Only the owning instance stops the borrowed loop pool (move ctor clears the source).
        if (owns_runtime_ && runtime_started_) stop();
    }
    Host& operator=(Host&&) = delete;
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    struct Deps {
        exec::LoopPool& pool;
        domain::DomainRegistry& registry;
        IdentitySource identity;                                     // 身份快照源（F3：按需读取）
        uint64_t tick_period_ms = 1000;
        std::filesystem::path store_root;
        std::filesystem::path snapshot_root;
        std::function<void(const events::EventEnvelope&)> sink;   // 提交外送（10 §5）
        exec::WriterSink* writer = nullptr;                        // E3.1 writer 车道
        config::Envelope envelope{};                               // 平台包络（08 §2）
        memory::Store* memory = nullptr;                           // 长期记忆册（跨会话共享）
        memory::MemoryWriter* memory_writer = nullptr;             // M2 反思单写者
        ReflectionPolicy reflection_policy{};                      // 窗口策略
        tool::ToolExecutor* tool_executor = nullptr;               // P15/P17 执行器
        std::shared_ptr<sandbox::Backend> tool_backend;            // 沙箱后端
        SnapshotWriter* snapshot_writer = nullptr;                 // R2 周期快照单写者
        uint32_t snapshot_period_ms = 0;                           // 0 = 关闭周期快照
        // C1 准入配额早退（空 = 旁路）
        std::function<Result<void>(domain::PrincipalId, std::uint64_t)> quota_consume;
        tier::TierService* tier = nullptr;   // 归档服务（空 = 关闭）
        replica::ReplicaService* replica = nullptr;   // 复制服务（空 = 不复制）
        // 跨节点交接：目标侧按身份表重建策略对象（源侧对象指针不可跨进程传递）。
        // 返回 nullptr = 该 persona 无法重建 → 交接显式失败，绝不静默接受"活着但没人说话"。
        std::function<std::unique_ptr<AutonomyDriver>(domain::PrincipalId)> rebuild_driver;
        std::function<PreStepHook()> rebuild_pre_step;
        bool durable_message_receipts = false;
        ReceiptBootstrapHook receipt_bootstrap;
        std::function<void(domain::SessionId, CommandId, domain::PrincipalId, ContentId)> receipt_retryable_drop;
        bool receipt_ready_dispatch = false;
        bool receipt_timing = false;
        std::shared_ptr<logdb::JournalDomain> shared_session_journal{};
        // P0-4 group mode: one journal per shard, same order as the owner pool.
        // Mutually exclusive with shared_session_journal.
        std::vector<std::shared_ptr<logdb::GroupSegmentLog>> group_session_journals{};
        // 共享模式：启动发现/在线建流激活后在归属 loop 上装配驱动。工厂由装配方
        // 注入（生产 = 网关/记忆/工具宿主），空 = 不装配。
        std::function<std::unique_ptr<AutonomyDriver>(domain::SessionId, domain::PrincipalId)>
            autonomy_factory;
        // 每分片常驻上限（0 = 不限）；透传至 Shard。追加在末尾以保持位置初始化。
        std::size_t max_resident_sessions = 0;
        std::function<void(std::span<const domain::SessionId>)> on_session_evicted;
        // Test seams for batch-genesis failure/idempotency coverage. 0 = production
        // behavior: 32k-ish chunks and no injected failure.
        std::size_t bootstrap_chunk_override = 0;
        std::size_t bootstrap_fail_after_chunks = 0;
        // P1-6: forwarded to each Shard for handoff export/import epoch checks.
        std::uint64_t replica_epoch = 0;
    };

    static Result<Host> create(Deps deps);   // 分片数 = 池 loop 数

    // 引导期（start 前）：注册表须已含会话领域态
    Result<SessionRuntime*> create_session(domain::SessionId id, uint64_t now_ms);
    Result<SessionRuntime*> recover_session(domain::SessionId id, uint64_t now_ms);
    // Inspect the bound storage, then create only an actually empty stream.
    Result<SessionRuntime*> open_session(domain::SessionId id, uint64_t now_ms);
    // 共享引导期批量建流：多个新会话的 genesis 按块组帧、一次真实同步；
    // 只在常驻预算内恢复装配，预算外直接标记可激活（读/写首触时再恢复）。
    // ids 必须都是注册表已有且流为空的会话；仅未启动的共享 Host。
    Result<void> open_sessions_batch(std::span<const domain::SessionId> ids, uint64_t now_ms,
                                     const std::function<void(std::size_t, std::size_t)>& progress = {});
    // Control thread, before activation: discover confirmed session streams, rebuild
    // missing registry entries from session.created and recover each runtime.
    Result<std::size_t> recover_shared_sessions();
    // Control thread, after bootstrap and before starting the owner pool. Null is a no-op.
    Result<void> activate_shared_journal();
    // D1：按会话 key 路由，把装配投递到归属 loop（异步、幂等）。
    bool schedule_create_session(domain::SessionId id);
    // 批量建场：完成回调在归属 loop 线程执行；用于把 100k 装配分摊到多 loop。
    bool schedule_create_session(domain::SessionId id,
                                 std::function<void(Result<void>)> done);

    // Same two-stage admission contract as Shard::post.
    bool post(domain::SessionId to, Command cmd, bool background = false,
              Shard::AdmissionCallback admitted = {});

    void start();          // 每分片挂拍泵协程 → pool.start()
    void quiesce();        // 停机收尾：各 loop 同步等待在途批 + 直写滞留事实
    void stop() noexcept;  // quiesce → pool.stop()（分片析构须在其后）

    std::size_t shard_count() const noexcept { return shards_.size(); }

    // 会话运行时指针：**仅限本分片 loop 线程**（或 pool 已停之后）。跨线程读它
    // 的状态（哪怕是 != nullptr）都是 data race——判断"在不在这一片"用 resident()。
    SessionRuntime* session(domain::SessionId id) noexcept;

    // ── L1 路由读面（01 §9）──────────────────────────────────────────
    // 会话归属分片：已迁移的会话查路由表，其余按纯函数 key % N 回落。
    // 路由表只保存迁移偏离项（默认绑定不写表，避免批量建场 O(N²)）。
    // 读侧走路由表的原子快照，任意线程可调（运维/审计读面用）。
    std::optional<std::size_t> loop_of(domain::SessionId id) const noexcept;
    std::size_t route_count() const noexcept;   // 仅非默认绑定数

    // 会话是否真在某分片上跑着。任意线程可调（驻留集合是 RCU 快照）。
    // 与 loop_of 的区别：loop_of 说"路由指向哪"，resident 说"那儿真有运行时"。
    // 两者在迁移窗口内会短暂分叉（bound 已改指目标、目标尚未 recover）。
    bool resident(domain::SessionId id) const noexcept;

    // 观测（任意线程）：各分片原子计数之和。resident_sessions 只含已装配 runtime，
    // 不含注册表/日志；activation_backlog 是等待恢复投递的命令数。
    std::size_t resident_sessions() const noexcept;
    std::size_t activation_backlog() const noexcept;

    // 是否正处于迁移窗口（源已交出、目标尚未接管）。任意线程可调。
    // 用它而不是 resident/loop_of 推导：搬迁失败后窗口已关，会话"不驻留但不在搬"，
    // 该状态应引导运维去 recover，而不是让客户端无限重试。
    bool is_migrating(domain::SessionId id) const noexcept;

    // 运维恢复：把只在磁盘上的会话拉回运行态（按路由落到归属分片）。
    // 与 recover_session 的区别：后者要求调用方在**该分片的 loop 线程**上；本方法
    // 自己投递，供运维面/懒加载使用。done 在分片 loop 线程执行。
    // 返回 false = 未投递（分片不可达）。
    bool recover_async(domain::SessionId id, std::function<void(Result<void>)> done);

    // 读面/写面按需激活（段与共享形态都可用）：投递到归属 loop，恢复成功后
    // 共享/回执读面由 publish_receipt_bootstrap 重新绑定。true = 已投递或已驻留。
    bool activate_async(domain::SessionId id);

    // 运行期包络下发（任意线程可调）：逐分片投递，**全部分片**应用完后回调 done。
    // 完成判据由此派生（applied_shards == shard_count）——下发是异步的，调用方
    // 不应假定"202 就是全量生效"。
    // 返回 false = 无分片（未装配）。
    bool apply_envelope(config::Envelope env, std::function<void()> done);

    // ── L1 迁移入口（运行期，跨 loop 异步）──────────────────────────
    // 源 loop：begin_migration（落 out 事实 + 冻结）→ 摘除 runtime/store → 改绑；
    // 目标 loop：recover（同目录新 store 实例）→ finish_migration（import + 落 in 事实）。
    //
    // 窗口内该会话不可受理新命令（源已冻结、目标尚未 recover）——这是迁移的
    // 固有语义，不是缺陷：调用方看到 post 失败应重试到目标就绪，而不是回到源。
    // done 在**目标 loop 线程**执行，调用方自行转投。
    // 返回 false = 未受理（目标即当前归属 / 会话不存在 / 分片号越界）。
    bool migrate_session(domain::SessionId id, std::size_t target_shard,
                         domain::PrincipalId actor, std::function<void(Result<void>)> done);

    // ── M2 跨节点交接（异步，跨 loop）─────────────────────────────────
    // 源 loop：封 self-contained 交接单（含事件流副本）→ 摘除；done 在源 loop 线程执行。
    // 调用方把 text 经 RPC 送目标后调 import_handoff。
    bool export_handoff(domain::SessionId id, domain::PrincipalId actor,
                        std::function<void(Result<std::string>)> done);
    // 目标 loop：重建 store + 运行态 + 装配物 → 落 in 事实。done 在目标 loop 线程执行。
    bool import_handoff(domain::SessionId id, std::string text, domain::PrincipalId actor,
                        std::function<void(Result<void>)> done);

    // 自治装配的生产入口：按会话路由（与 post/session 同一条路由：优先查表、
    // 未绑定回落取模）投到归属分片，调用方无需知道分片拓扑。引导期调用。
    bool attach_autonomy(domain::SessionId id, domain::PrincipalId persona,
                         std::unique_ptr<AutonomyDriver> driver);
    const Shard& shard(std::size_t i) const noexcept { return *shards_[i]; }
    Shard& shard_mut(std::size_t i) noexcept { return *shards_[i]; }   // 测试手动拍驱动

private:
    // 路由：优先查路由表（迁移会改它），未绑定回落 M0 取模（确定性零锁）。
    // 两者在"未迁移"时结果完全一致——bind 用的就是同一个取模值。
    Shard& shard_for(domain::SessionId id) noexcept {
        const uint64_t k = SessionRuntime::key(id);
        std::size_t idx = k % shards_.size();
        if (router_ != nullptr) {
            const auto bound = router_->loop_of(k);
            if (bound.has_value() && *bound < shards_.size()) idx = *bound;
        }
        return *shards_[idx];
    }
    // 引导期路由登记：默认路由是纯函数 key % N，不需要写进路由表。
    // 路由表只为迁移保存“偏离默认”的绑定；否则每次创建都复制整张表，
    // 10 万建场会退化成 O(N²)。已绑定（迁移过）的会话保持原样。
    void note_route(domain::SessionId id) noexcept {
        (void)id;
    }

    bool shared_bootstrap_allowed() const noexcept;
    bool grouped_journal() const noexcept { return !group_session_journals_.empty(); }
    bool journal_backed() const noexcept {
        return shared_session_journal_ != nullptr || grouped_journal();
    }
    void quiesce_shared_journal();

    exec::LoopPool* pool_ = nullptr;
    uint64_t period_ms_ = 1000;
    std::vector<std::unique_ptr<Shard>> shards_;
    exec::WriterSink* writer_ = nullptr;   // E3.1：stop 序 wait_idle 用
    // 会话 → 分片映射表（01 §9）。shared_ptr：迁移链跨 loop 捕获，生命周期须
    // 独立于 Host（Host 在迁移途中被销毁也不会留下悬垂引用）。
    std::shared_ptr<exec::SessionRouter> router_;
    // 迁移窗口集合（多写者：源 loop 置位、目标 loop 清除）。同样 shared_ptr——
    // 迁移链要在 Host 已销毁的情况下仍能正确清除自己置的位。
    std::shared_ptr<exec::RcuKeySet> migrating_;
    bool durable_message_receipts_ = false;
    std::shared_ptr<logdb::JournalDomain> shared_session_journal_;
    std::vector<std::shared_ptr<logdb::GroupSegmentLog>> group_session_journals_;
    std::size_t bootstrap_chunk_override_ = 0;
    std::size_t bootstrap_fail_after_chunks_ = 0;
    bool shared_activation_attempted_ = false;  // control thread; never retry this generation
    bool shared_journal_active_ = false;        // control thread; owns the live-to-sealed transition
    std::atomic<bool> quiesced_{false};    // 幂等：重复 stop 不再向已停 loop 投递
    bool owns_runtime_ = true;             // moved-from Host must not stop the borrowed pool
    bool runtime_started_ = false;         // destructor only drains a Host that actually started
};

}   // namespace oly::session
