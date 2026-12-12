// OLY · session —— 会话运行时（02 §4 运行时部分 + 04 §5 准入协议 + 05 §3/§5/§6 落盘与恢复）。
// 绑定一个 loop 独占（I3）；持有：
//   两车道输入队列（01 §3）· 轮式调度登记（tick=背景事件）· 幂等集（04 §5）
//   领域注册表引用 · 段存储引用（事件日志）· 感知缓冲（最近窗口，驱动输入）
// 流程：enqueue（REST/WS/自治）→ drain（loop 上）→ 准入（幂等→权限）→ 应用 → 事实事件
//       → 批量 append（先持久后可见；一批 = 一拍的全部事实，组提交雏形）。
// seq 0 = session.created（04 §3 流开篇），由 create() 写入；
// recover() 走启动重放（快照 + 补缺口，05 §6），不重写 created。
#pragma once

#include "oly/config/config.hpp"
#include "oly/domain/domain.hpp"
#include "oly/exec/lane_queue.hpp"
#include "oly/exec/tick_wheel.hpp"
#include "oly/exec/writer_lane.hpp"
#include "oly/events/envelope.hpp"
#include "oly/logdb/stream_log.hpp"
#include "oly/memory/memory.hpp"
#include "oly/memory/memory_writer.hpp"
#include "oly/session/autonomy.hpp"
#include "oly/session/replay.hpp"
#include "oly/session/snapshot.hpp"
#include "oly/session/memory_reflection.hpp"
#include "oly/tool/tool_executor.hpp"
#include "oly/session/canon.hpp"
#include "oly/session/clock.hpp"
#include "oly/session/tier.hpp"

#include <boost/asio/awaitable.hpp>

#include <atomic>

#include <array>
#include <cstdint>
#include <deque>

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_set>
#include <vector>

namespace oly::session {

enum class CmdAction : uint8_t {
    SendMessage = 1,
    Tick = 2,
    AdvanceRead = 3,
    ConfigSet = 4,
    DirectorPause = 5,     // mode: autonomy | full（text 字段携带 "autonomy"/"full"）
    DirectorResume = 6,    // 槽位回填，不补拍（11 §2）
    DirectorStep = 7,      // 手动投 n 拍（read_seq 携带 n；paused 下可用）
    DirectorInject = 8,    // narration/ambient 注入（text 携带文本；正常感知-估分，11 §3）
    DirectorRollback = 9,  // 投影层时间线重置（read_seq 携带 target_seq；11 §4）
    RecallMessage = 10,    // message.recall 标记式撤回（read_seq 携带撤回 seq，04 §2）
    CompactBoard = 11,     // 压缩投影 [from_seq, read_seq]（P05；摘要替换原文，日志留存）
    ClockSet = 12,         // 变速（P32：read_seq = 千分比，text = session/world/principal_attributed）
    ClockFastForward = 13, // 快进（P32：read_seq = 虚拟拍增量，text = 原因；不触发模型）
    PresenceSet = 14,      // 在场模式（P31：text = social/solo/dormant，director_kind = reason）
    CanonSwitch = 15,      // Canon 版本指针切换（P26：text = 新 canon 内容，director_kind = reason）
    ToolInvoke = 16,       // 工具调用（P15/P17：text = 工具名，director_kind = args JSON；NextStep）
    ReviewMemory = 17,     // 长期记忆人工审阅（02 §5.4 覆盖层；text = 修订文本）
};

// ── P13 收件目的（inbox 边界）────────────────────────────────────────────
// 消息不是"进队列就跑"：它必须说明自己属于哪个生命周期层。三种目的对应
// 三个消费点，边界之外的消息**不改变** turn 计数——这是 pause 期间消息堆积
// 而"不自动开新 turn"的结构性依据（不是靠 if 判暂停，而是靠消费者只在
// turn 打开时取 next_turn 队列）。
enum class InboxTarget : std::uint8_t {
    NextTurn = 0,    // 默认：下一个 turn 打开时消费（用户发言 / 成员消息）
    NextStep = 1,    // 当前 turn 的下一个 step 消费（工具结果、导演旁白）
    ContextOnly = 2, // 只进装配上下文，永不单独开 turn（director.inject 的叙事）
};

struct Command {
    CommandId id;
    domain::PrincipalId actor;
    domain::PrincipalId on_behalf_of;      // 链根用户（角色行动时）
    CmdAction action = CmdAction::SendMessage;
    uint64_t tick = 0;                     // Tick 命令携带拍号
    std::string text;                      // SendMessage payload
    uint64_t read_seq = 0;                 // AdvanceRead：推进读游标目标（10 §4.3）
    uint64_t from_seq = 0;                 // CompactBoard：压缩窗左端（含；右端 = read_seq）
    std::vector<std::byte> config_patch;   // ConfigSet：配置补丁规范编码（08 §1）
    // 导演/撤回面（11）：mode 复用 text；n/seq/target 复用 read_seq；注入文本复用 text
    std::string director_kind;             // DirectorInject：narration | ambient（scene_event M2）
    // 记忆审阅载荷（ReviewMemory）：目标 = 候选内容指纹（ContentId），Merge 的对端同理。
    // 不用 text/read_seq 复用的理由：这里有 32 字节定宽 id + 枚举 + 浮点，
    // 挤进文本字段会让"事实载荷"变成隐式编码，重放端无法自证。
    struct MemoryReview {
        ContentId target{};                // 目标候选（= fingerprint(entry) 全 32 字节）
        MemoryId merge_with{};             // Merge 对端（条目 id：指纹前 16 字节，与 Recalled.id 同源）
        memory::ReviewOp op = memory::ReviewOp::Accept;
        double importance = 0.0;           // PinImportance 的钉定值
    };
    MemoryReview memory_review;
    InboxTarget inbox_target = InboxTarget::NextTurn;   // P13：收件目的（不改变投影，只改消费点）
    ContentId receipt_digest{};   // Nil denotes a legacy command.
};

// 感知窗口上限（投影尾段引用；E2.1 单源后无独立感知驻留）
constexpr std::size_t kPerceiveWindow = 64;
// 幂等窗口容量（B11 无界治理）：恰一次判定窗口有界；窗口外重投递视同新命令。
// 重放/恢复侧 command_ids 全量重建不受此界影响（事件侧来源独立）。
constexpr std::size_t kSeenCap = 8192;

// ── 记忆抽取游标（P2/M2，随会话走）──────────────────────────────────────
// 搬到命名空间级（原为 SessionRuntime 私有嵌套）：它是**可交接状态**的一部分，
// 迁移口径必须能在类型层面被看见，而不是靠 friend 或逐字段手抄。
// pending 非空 = 上拍写者队列满、批保留待重试（游标不前进 → 窗口不丢）。
struct ReflectionCursor {
    domain::PrincipalId persona{};
    std::size_t full = 0;             // 已产出的完整窗口数
    std::size_t last_tail_count_ = 0; // 上次折叠时的残窗消息数
    std::size_t fact_count_ = 0;      // 已抽取关系事实的消息数（增量游标）
    MemoryId tail{};                  // 残窗失效链尾
    std::vector<memory::LongTermEntry> pending;
};

// ── P13 turn / step 生命周期 ────────────────────────────────────────────
// turn = 一次"该说话了"的开场（多角色各走自己的 step）；step = 一次装配+网关+工具批。
// 二者是**状态**（可被 pre_step 拒绝而不消耗编号），事件轨迹（step.start/end）是
// 可选观测面——见 Deps::step_trace 的取舍说明。
struct StepView {
    uint64_t turn = 0;                  // turn 序号（1 起）
    uint32_t step = 0;                  // turn 内 step 序号（0 起；被拒绝的 step 不占号）
    domain::PrincipalId persona{};      // 本 step 的行动者
    uint64_t virtual_tick = 0;          // P32：虚拟拍号（噪声种子/审计用）
    bool paused = false;                // 手动 step 或导演暂停下的显式推进
};

// pre_step waterfall（P13）：可拒绝本次 step。拒绝 = 该 step 不执行、不消耗编号、
// 记一条 step.end{rejected}；下一次尝试仍是同一个 step 号（"拒绝不是执行"）。
struct PreStepVerdict {
    bool proceed = true;
    std::string reason;   // 拒绝原因（进 step.end，可审计；不编造执行结果）
};

using PreStepHook = std::function<PreStepVerdict(const StepView&)>;
// 收件计数（P13 读面）：三个消费点各自的待处理量。
// context_only 只有计数没有队列——它永不"被消费"，只是持续可见（inject 的叙事）。
struct InboxCounts {
    uint64_t next_turn = 0;
    uint64_t next_step = 0;
    uint64_t context_only = 0;
};

// 自治驱动句柄表：角色 → 驱动（每拍依次询问）
using AutonomyTable = std::vector<std::pair<domain::PrincipalId, std::unique_ptr<AutonomyDriver>>>;

// ── L1 迁移：可交接状态的显式边界（docs/03 §4 前提；05 §6）──────────────
//
// 只装「事件流与快照都不含」的纯内存态。凡能从快照 + 重放复原的
// （messages / presence / scoring / canon / config / paused / frozen /
// recalled / superseded_from / drift / dormant / ticks / durable_head）
// 一律**不进**本结构——否则迁移就成了第二真相源：两边不一致时无从裁决，
// 而"迁移后行为与迁移前不同"恰恰是最难排查的一类问题。
//
// committed_seq 也刻意不装：它只是 store 的镜像，导入时从 store 重读即可；
// 装进来就等于接受"镜像可能与权威值不同步"这个不存在的自由度。
struct MigratableState {
    // 幂等集：已落盘部分能由 command_ids 重放复原，但**入队即登记**
    // （SessionRuntime::enqueue）的未落盘 id 只存在内存里。整体搬运并保
    // 登记序——FIFO 淘汰（kSeenCap）决定了"哪些 id 还在窗口内"，顺序即语义。
    std::vector<CommandId> seen;                  // 按登记序（最旧在前）
    // 待处理命令：分道保序（交互满 = 拒收、背景满 = 丢新件，语义相反不可混并）。
    std::vector<Command> queued_interactive;
    std::vector<Command> queued_background;
    // 已构造、未落盘的事实（写者队列满时保留的批）。丢了就是事实缺失。
    std::vector<events::EventEnvelope> pending_facts;
    // 记忆抽取游标与未投递的批（丢 pending = 摘要丢失；丢游标 = 重算或漏算）。
    std::vector<ReflectionCursor> reflection;
    // 写者队列满时被拒的记忆审阅（事实已落，效果待重试）：人工劳动不可丢。
    std::vector<std::pair<ContentId, memory::Review>> pending_reviews;
    // 回滚静默重试（B8：在途清零前不读链）。
    std::optional<Command> retry_cmd;
    // P13 生命周期位置：inbox 是"待消费消息 seq"，不是投影（重放不含它）。
    std::deque<uint64_t> turn_inbox;
    std::deque<uint64_t> step_inbox;
    uint64_t context_only = 0;
    uint64_t turn = 0;
    uint32_t step = 0;
    bool manual_step = false;
    // 虚拟时钟：整体值拷贝（含千分比余数 acc_）。用 restore() 会丢 acc_，
    // 变速累计的时间轴在迁移后会与源侧漂移。
    VirtualClock clock;
    // 时间点：now_ms 是最近一拍位点；last_activity/activity_pending 是 P31
    // dormant 判据与"本批有用户活动"标记——都不在事件流里。
    uint64_t now_ms = 0;
    uint64_t last_activity_ms = 0;
    bool activity_pending = false;
    // 感知分界：seq ≤ perceived_seq 视为已消费。丢了会把旧消息当新到再喂一遍。
    uint64_t perceived_seq = 0;
    // ── 装配期挂载物 ────────────────────────────────────────────────
    // 驱动是**策略对象**（不绑会话 loop：async_tick 由会话 loop co_await，驱动
    // 自己在网关执行器上跑），但它是"这会话该由谁主动开口"的唯一来源。
    // 不搬的后果不是崩溃，而是目标侧会话**活着但没人说话**——事件流完好、
    // 队列也搬了，唯独没有任何角色会主动发言，且日志里看不出异常。
    // 同理 pre_step hook（准入前置逻辑，搬丢了等于换了套准入规则）。
    AutonomyTable drivers;
    PreStepHook pre_step;
};




// ── L1 迁移窗口的交接单（05 §6 / 03 §4）────────────────────────────────
// export 的产物 + 内容指纹。两侧用同一个 state_digest 核对"搬的是同一份状态"——
// 迁移失败最常见的形态不是崩，而是**悄悄搬错/搬漏**：事件流照样能重放，
// 只有队列里的命令丢了。指纹让这种失败变成可断言的事实，而不是事后排查。
struct MigrationPlan {
    MigratableState state;
    uint64_t cutoff_seq = 0;   // 源交出时的最后已提交 seq（out/in 事实的共同锚）
    ContentId state_digest;    // MigratableState 关键字段指纹（migration::digest_migratable）
};




// 身份只读快照源（F3 修复，docs/04-engineering.md）：会话侧持「源」而非「一次性副本」——
// 每次准入按需读最新版本，identity 分片运行期 publish 对既有会话立即可见。
// 返回空指针 = 快照未就绪（退回注册表直查）。实现方须线程安全（atomic shared_ptr 读）。
using IdentitySource = std::function<std::shared_ptr<const domain::IdentitySnapshot>()>;

class SessionRuntime {
public:
    struct Deps {
        domain::DomainRegistry& registry;
        logdb::StreamLog& store;           // 本会话专属逻辑流；由装配方持有
        exec::TickWheel& wheel;            // 所属 loop 的中央轮式调度器
        uint64_t tick_period_ms = 1000;    // 拍周期（配置面 08，M0 常量起步）
        std::filesystem::path snapshot_dir;   // 快照目录；空 = 快照禁用（05 §5）
        // 身份域只读快照源（01 §1 I3 例外）：非空 → 权限检查按需读最新快照（无锁）；
        // 空 → 退回注册表直查（单 loop 单写者场景）。
        // F3：此处持「源」不持副本——运行期身份变更对既有会话可见。
        IdentitySource identity;
        // E3.1 writer 车道（空 = 默认车道）+ 完成派发通道（空 = 阻塞形态：
        // 完成在 drain 调用方线程内收束——测试直连；loop 托管形态由 Shard 注入
        // post_to_loop，完成回调回 loop 才 on_commit）
        exec::WriterSink* writer = nullptr;
        std::function<void(std::function<void()>)> post_to_loop;
        // 提交外送钩子（10 §5 WS 出站）：一批事实 append 成功后回调（loop 线程）。
        // 实现方须自行跨线程转发（有界队列），回调内不做阻塞 IO。
        std::function<void(const std::vector<events::EventEnvelope>&)> on_commit;
        // shadow 保留窗（锚 = durable 前沿）。
        // 窗口外的 shadow 观测面在读取时剪除（explain 标 shadow_pruned，不编造）。
        uint64_t shadow_span = 4096;
        // P13：step.start/step.end 观测面（shadow 事实）开关。
        // **默认关**是有意取舍：这两个事件一旦默认落盘，每条既有黄金流的 seq 布局
        // 都会平移，锚哈希与逐字节断言全部要重新基线化——那是削弱 Gate A，不是增强
        // 可观测性。需要"逐 step 追因"的取证/调试场景把它打开即可（step 状态机本身
        // 恒在，与开关无关：turn/step 计数、pre_step 拒绝、inbox 边界都照常工作）。
        bool step_trace = false;
        // P22：当前生效制品集哈希（空 = 未接制品库）。decision.recorded 尾部记录它，
        // 使"这条决策用的是哪套代码"可审计、可定位到具体历史集合。
        std::function<ContentId()> artifact_set_hash;

        // P28：会话级配额租约源（准入 QuotaLease 阶段）。空 = 旁路（既有黄金流
        // 不变）。语义 = 准入时按 UTF-8 字节成本 consume（单写者纪律下无在途
        // 超卖，无需 reserve/commit 两段）；树侧 quota:exhausted → 本阶段 denial。
        // actor 由装配方映射到树节点（root/子节点由部署拓扑决定）。
        std::function<Result<void>(domain::PrincipalId actor, std::uint64_t cost)> quota_consume;
        // canon 在线切换产品开关（默认关闭）。
        // 关闭态 switch 命令直接 denial（cmd.denied / canon:switch-disabled），
        // 事件流零影响；开启后 canon.switched 事实走会话流，重放自动复原。
        bool canon_switch_enabled = false;
        // 平台包络（08 §2）：配置钳制与越界裁决的承诺边界。缺省 = 进程内常量；
        // 生产装配点注入运营下发值。**同一会话的预检与 finalize 必须用同一份**
        // （否则预检放行、finalize 静默钳制，越界既不被拒也不被记录）。
        // 置于末尾：保持既有位置聚合初始化不变。
        config::Envelope envelope{};
        // 长期记忆册（跨会话共享，装配方持有；空 = 记忆面关闭——测试/直连形态）。
        // 记忆是事实流的**确定性派生**，不单独持久化：角色挂驱动时按历史折叠入册。
        memory::Store* memory = nullptr;
        // M2 运行期增量反思：submit+publish 走专用单写者（空 = 装配期同步入册，
        // 测试/直连形态不变）；窗口切分参数与重建路径共用同一份策略。
        memory::MemoryWriter* memory_writer = nullptr;
        ReflectionPolicy reflection_policy{};
        // P15/P17 执行器（空 = 只落 invoked 事实、不执行——旧形态）。
        // 非空时 ToolInvoke 过沙箱强制点执行，结果连发 tool.result 事实。
        // 结果投递复用上方 post_to_loop（保持单写者域：事实只在 loop 上 emit）。
        tool::ToolExecutor* tool_executor = nullptr;
        std::shared_ptr<sandbox::Backend> tool_backend;   // 空 = 执行一律 fail-closed
        bool durable_message_receipts = false;
        std::function<void(domain::SessionId,CommandId,domain::PrincipalId,ContentId)> receipt_retryable_drop;
        // Owner continuation for both receipt modes: committed batch or completed async turn.
        std::function<void()> on_receipt_ready;
        bool receipt_timing = false;
        std::shared_ptr<const exec::WriterCreditWaiter> writer_credit_waiter{};
        std::function<void(bool parked)> on_writer_parked;  // synchronous, on the owner loop
        // Shared journal owner admission is published by the Shard, not by a runtime.
        const std::atomic<bool>* shared_owner_open = nullptr;
        // Online shared creation already committed genesis through the writer lane.
        // Recovery is then read-only; it may run while the journal owner is live.
        bool live_shared_recovery = false;
    };

    // 创建：写 session.created（seq 0）并在轮式调度器登记首拍
    static Result<SessionRuntime> create(domain::SessionId id, Deps deps, uint64_t now_ms);
    // Genesis envelope used by offline create and by live writer-lane creation.
    // seal=false 供 journal 批量/车道路径使用：commit_ready 会按流的正确 prev
    // 重新封印，提前封印只会多做一次 canonical 编码 + 哈希链。
    static events::EventEnvelope genesis_envelope(const domain::Session& session, uint64_t tick,
                                                  bool seal = true);

    // 启动恢复（05 §6）：最近快照 → 载入投影 → 补重放；无快照 → 全量 fold。
    // 会话的 canon/成员属身份域，由调用方先行装配；本函数灌事实侧
    // （投影/头游标/拍计数/幂等集/感知缓冲），不重写 created。
    static Result<SessionRuntime> recover(domain::SessionId id, Deps deps, uint64_t now_ms);

    SessionRuntime(SessionRuntime&&) noexcept = default;
    SessionRuntime& operator=(SessionRuntime&&) = delete;

    // 交互入口：交互道（满 → 调用方限流 429；幂等重复 → Duplicate 丢弃，04 §5；
    // 迁移冻结 → Migrated 拒绝——语义区别于 Duplicate，调用方应转投新落点而非重试同一实例）
    enum class Enqueue : uint8_t {
        Ok, Duplicate, InteractiveFull, Migrated, ReceiptConflict, ReceiptCapacity,
        WriterFailed, ReceiptInvalid, BackgroundDropped, Unavailable
    };
    Enqueue enqueue(Command cmd);

    // 背景/自治入口：满即丢（降级），幂等同样生效
    Enqueue enqueue_background(Command cmd);

    // 单会话一拍（宿主已从轮式摘槽，01 §2）：驱动询问 → 命令入背景道 → 自续登记。
    // 返回本拍产生的命令数
    std::size_t on_tick(uint64_t now_ms);

    // E3.2：异步拍——driver->async_tick 走网关协程（会话 loop 只 co_await）。
    // 返回本拍产生的命令数；与 on_tick 共用 outcome 应用/自续拍语义。
    boost::asio::awaitable<std::size_t> async_on_tick(uint64_t now_ms);

    // 调度推进（自管模式，loop 线程调用）：wheel 到期 → 本会话拍。
    // 分片托管模式走 on_tick（轮式由分片统一摘槽，避免二次消费）。
    std::size_t advance_clock(uint64_t now_ms);

    // 挂接自治驱动（角色必须在会话中）
    void attach_autonomy(domain::PrincipalId persona, std::unique_ptr<AutonomyDriver> driver);
    // P13：pre_step waterfall（可拒绝本次 step）。空 = 全部放行。
    void set_pre_step(PreStepHook hook) { pre_step_ = std::move(hook); }

    // P13 生命周期读面：turn = 已打开的 turn 数；step = 当前 turn 内已执行到第几步。
    uint64_t turns() const noexcept { return turn_; }
    // P26 观测面：canon 指针（switch 历史 / effective_at）
    const canon::Pointer& canon_pointer() const noexcept { return canon_ptr_; }
    uint32_t current_step() const noexcept { return step_; }
    InboxCounts inbox() const noexcept {
        return InboxCounts{turn_inbox_.size(), step_inbox_.size(), context_only_};
    }

    // P32 时钟读面（用户视图层的服务端形态）
    const VirtualClock& clock() const noexcept { return clock_; }

    // P31 在场模式 / 个人时间线读面
    domain::PresenceMode presence_of(domain::PrincipalId persona) const noexcept;
    // 个人时间线（独处推进的派生态；无漂移记录 → nullopt，不编造"生活"）
    std::optional<domain::PersonaTimeline> persona_timeline(domain::PrincipalId persona) const;

    // 处理一批：准入（幂等→权限）→ 应用 → 事实事件经 writer 车道落盘。
    // 返回本批受理的事实数（= 提交数；denial 亦为事实可审计）。
    // E3.1 语义面（docs/04-engineering.md 验收 ①–⑤）：阻塞形态（completion_io 空）完成回调
    // 在本调用内收束（drain 返回即已提交，黄金断言点等价）；异步形态（loop 托管）
    // drain 返回 = 已受理，on_commit 在完成回调回 loop 后触发——"drain ≠ 已提交"。
    Result<uint64_t> drain(std::size_t max_items);

    // 异步形态（Shard::on_beat 用）：受理 + 提交，不等待完成
    Result<uint64_t> drain_async(std::size_t max_items);

    // ── L1 迁移：可交接状态的搬运（03 §4 前提 / 05 §6）────────────────
    // 导出（不破坏源）：只读快照当前纯内存态。
    // 前置 = **无在途批**。在途批的完成回调绑定在源 loop 上：跨 loop 搬运既可能
    // 重复落盘（目标侧把同批再写一遍），又可能丢回调（源侧已摘槽、没人收束）。
    // "零重复"由这里拒绝来保证，而不是靠调用方记得先等——拒绝是一条可重试的
    // error，不是静默降级。
    Result<MigratableState> export_migratable() const;

    // 导入到**刚恢复**的目标实例：先全量校验、后一次性提交（与配置补丁同一纪律：
    // 中途失败不得留下"半搬"的会话）。committed 镜像从 store 重读，不搬。
    // 前置 = 目标没有未落盘态（两车道空、pending_facts / reflection.pending /
    // pending_reviews 空、无在途、无 retry）——合并进非空目标会让顺序与幂等
    // 都无法自证，这是"零重复"的另一半。
    Result<void> import_migratable(MigratableState state);

    // ── L1 迁移窗口（05 §6 / 03 §4）：源交出 → 目标接管 ─────────────────
    // 源侧：导出状态 + 落 `session.migrate.out` 事实 + **冻结**。冻结之后再受理
    // 任何命令就是双写（源与目标同时写同一条流），故 enqueue 返回 Migrated、
    // drain/on_tick 不再执行。前置同 export（无在途、无待落盘事实）。
    // 返回交接单：目标侧用 state_digest 核对"搬的是同一份状态"。
    Result<MigrationPlan> begin_migration(std::uint32_t target_loop,
                                         domain::PrincipalId actor);

    // 目标侧（刚 recover 的实例）：import 状态 + 落 `session.migrate.in` 事实。
    // 顺序是**先 import（含全量校验）、后落事实**：import 不过则事件不落，不谎报
    // 迁移成功；落事实失败则返回 error 并已在日志标 ERROR——迁移窗口不可半开，
    // 调用方应停机而不是重试（重试会被"目标非干净"拒绝）。
    Result<void> finish_migration(MigratableState state, std::uint32_t from_loop,
                                  domain::PrincipalId actor);

    // 迁移窗口读面：true = 本实例已交出状态，只应被回收，不再驱动。
    bool migrating() const noexcept { return migrated_; }

    // 仅由本 loop 取用；队列里的回调不能延长运行时的生命。
    std::weak_ptr<const bool> async_lifetime() {
        if (async_life_ == nullptr) async_life_ = std::make_shared<const bool>(true);
        return async_life_;
    }

    // 完成回调（writer 车道 → 本 loop）：committed 镜像推进 + on_commit 外送
    void complete_batch(std::shared_ptr<exec::BatchSlot> slot);

    // 停机收尾（pool.stop 之前、本 loop 线程）：等待在途批完成、把滞留事实同步落盘。
    // 保证"已 emit 的事实 = 已持久的事实"——否则投影领先 store（黄金回放断链）。
    Result<void> quiesce();

    // 运行期包络下发（本 loop 线程）：换包络并按新边界重算生效配置。
    //
    // 为什么必须重算而不是"对后续生效"：包络是**钳制边界**（tau_floor / k_max /
    // 召回上限 / 预算地板）。只对新会话生效等于把同一个世界劈成两套边界——老会话
    // 继续用已被撤销的承诺，而读面显示"已下发"，这是最坏的一种静默失效。
    // 因此这里对既有 session_values_ 重新 clamp + finalize（内容寻址 id 随之变化，
    // decision.recorded 的归因立刻反映新边界）。
    void rebind_envelope(config::Envelope env);

private:
    friend class Shard;
    static Result<SessionRuntime> recover_impl(domain::SessionId id, Deps deps, uint64_t now_ms,
                                               std::vector<MessageReceipt>* bootstrap_receipts);
    Enqueue enqueue_impl(Command cmd, exec::LaneQueue<Command>::Lane lane);
    void release_confirmed_denials(const std::vector<events::EventEnvelope>& facts);
    bool confirms_durability(uint64_t seq) const noexcept;
    Result<uint64_t> drain_impl(std::size_t max_items, bool block);
    void run_ready_completions();
    bool shared_owner_closed() const noexcept {
        return shared_owner_open_ != nullptr && !shared_owner_open_->load(std::memory_order_acquire);
    }
    void freeze_shared_owner() noexcept;
    bool settle_shared_slot();
    Result<void> quiesce_impl(bool shared_exclusive);
    bool receipt_ready_to_drain() const noexcept;
    void set_receipt_writer_backpressured(bool backpressured);
    // 迁移窗口：把待落盘事实**立即同步**落盘（不经 writer 车道——车道是拍内高频
    // 路径，运维事实没有排队理由；调用点均已确认无在途批，单写者不被打破）。
    Result<void> commit_pending_now();
    // 只挂驱动 + 回灌驱动态，不触发记忆重建。attach_autonomy = mount + 重建；
    // 迁移导入走 mount——历史记忆已由源侧折好（册跨会话共享），重建只会白跑一遍。
    void mount_driver(domain::PrincipalId persona, std::unique_ptr<AutonomyDriver> driver);

public:

    // 本 loop 或独占的离线调用。两条路径共用同一检查，消息投影须对齐 fsync 锚点；
    // ticks / scoring 只保证取自完整拍之间的同一时点，不证明全部自治状态已持久。
    Result<ContentId> snapshot_now() const;
    Result<SnapshotData> capture_snapshot() const;   // 检查后再拷贝，无哈希、IO 或等待

    // 周期投递去重水位；入队成功不等于快照已写盘。
    bool has_new_snapshot_anchor() const noexcept { return committed_seq_ > snapshot_enqueued_seq_; }
    // 写入失败后检查点保持污染，必须离线恢复；仅供诊断/测试观察。
    bool checkpoint_tainted() const noexcept { return checkpoint_tainted_; }
    void note_snapshot_enqueued(const uint64_t seq) noexcept { snapshot_enqueued_seq_ = seq; }
    const std::filesystem::path& snapshot_dir() const noexcept { return snap_dir_; }

    // ── P23 完整层：shadow 保留窗（explain / 审计读面）─────────────────
    // 窗口 = [durable 前沿 − span, ∞)；窗口内的 shadow 观测面正常返回，
    // 窗口外的视为已剪除：不返回、不猜测，仅置 shadow_pruned 并给出计数
    // （"窗口外不编造"：宁可承认那段观测面已不可考，也不臆造 trace）。
    struct ShadowRead {
        std::vector<events::EventEnvelope> events;   // 窗口内可读事实（时间正序）
        bool shadow_pruned = false;                  // 本段是否发生剪除（explain 标记）
        std::size_t pruned_shadow = 0;               // 被剪除的 shadow 条数（审计计数）
        uint64_t prune_before = 0;                   // 剪除位界（< 此值即已出窗）
    };
    // 读 [from_seq, …) 至多 limit 条。须在 loop 线程或停机后调用（与 store 读同一纪律）。
    ShadowRead read_window(uint64_t from_seq, std::size_t limit) const;

    uint64_t durable_head() const noexcept { return durable_head_; }   // durable 前沿
    ShadowWindow shadow_window() const noexcept { return ShadowWindow{shadow_span_}; }
    // P05：压缩锁是否被持有（>0 = 上次压缩未收尾；正常路径恒 0——压缩是同步事务）
    uint64_t compact_open() const noexcept { return compact_open_; }

    // E3.1 时序后移（docs/04-engineering.md 验收 ②）：完成镜像游标（完成回调推进），非 store 读
    uint64_t committed_seq() const noexcept { return committed_seq_; }
    std::size_t pending() const noexcept { return queue_.interactive_size() + queue_.background_size(); }
    // 可回收判定（owner loop）：没有任何未收口工作。只判状态，不做 IO；
    // 回收方随后仍须 quiesce 并复查——这里放行不代表可以跳过收口。
    bool evictable() const noexcept {
        return !migrated_ && !frozen_ && !receipt_writer_backpressured_ &&
               !receipt_write_error_.has_value() && pending() == 0 && in_flight_ == nullptr &&
               pending_facts_.empty() && active_turns_ == 0 && !retry_cmd_.has_value();
    }
    // Owner-thread state with a relaxed published mirror: observers may poll progress
    // without racing the loop. After quiesce both values are equal.
    uint64_t ticks() const noexcept { return published_ticks_.load(); }
    uint64_t dropped_background() const noexcept { return queue_.dropped_background(); }
    const domain::Session& session() const noexcept { return *registry_->session(id_); }
    const domain::SessionId& id() const noexcept { return id_; }

    // 生效配置（08 §1）：platform 基线 × 会话层补丁；config.set 热生效（下一拍可见）
    const config::Effective& effective() const noexcept { return effective_; }

    // 导演状态（11）：paused = 轮式摘除（角色不自主，交互准入不变）；full = 只读冻结
    bool paused() const noexcept { return paused_; }
    bool frozen() const noexcept { return frozen_; }
    // 撤回标记集（04 §2：标记式，不删除；API 层过滤展示）
    const std::unordered_set<uint64_t>& recalled_seqs() const noexcept { return recalled_; }
    // 回滚水位（11 §4）：superseded_from = target+1；0 = 从未回滚
    uint64_t superseded_from() const noexcept { return superseded_from_; }
    // 自治驱动句柄（11 §5 explain 组装用；返回nullptr = 未挂驱动）
    const AutonomyDriver* autonomy_driver_of(domain::PrincipalId persona) const noexcept;

    // 会话键（轮式调度器/路由表使用；ULID 前 8 字节）
    static uint64_t key(domain::SessionId id) noexcept;

private:
    SessionRuntime() = default;
    Result<uint64_t> admit_and_apply(const Command& cmd, exec::LaneQueue<Command>::Lane lane);
    // 准入管线：权限判定与应用分别是独立阶段。
    // check_permission：三源合一裁决（拒绝 → reason）；apply_command：唯一产生事实的路径。
    Result<void> check_permission(const Command& cmd, std::string& reason) const;
    Result<uint64_t> apply_command(const Command& cmd);
    // outcome 应用（发言→背景命令 / 沉默事件 / decision.recorded）——同步异步共享
    void apply_outcome(domain::PrincipalId persona, const TickOutcome& oc,
                       const Command& tick_cmd);
    void emit_fact(events::EventKind kind, const Command& cmd, std::string type,
                   std::vector<std::byte> payload);
    void remember(const CommandId id);   // 幂等登记（B11：容量窗 FIFO 淘汰）
    // P13：turn 开场（消费 next_turn 收件、推进虚拟时钟、清 step 计数）。
    // manual = 导演 step 显式推进（paused 下唯一合法开场路径）。
    void open_turn(uint64_t now_ms, bool manual);
    // P13：单步前置（pre_step 裁决 + 步号分配 + step.start）。false = 被拒（已记 end）。
    bool begin_step(domain::PrincipalId persona, const Command& tick_cmd,
                    const StepView& base);
    void end_step(domain::PrincipalId persona, const Command& tick_cmd, const StepView& view,
                  const TickOutcome& oc);
    void emit_step(const char* type, const Command& cmd, const StepView& view, std::string status,
                   std::string reason);
    // P31：在场模式迁移（写 presence.mode_changed{reason}，供 explain 展开"为何切回"）。
    // 状态本身进 Session::presence（快照态），事件只记录**迁移**，不是事件溯源。
    void set_presence(domain::PrincipalId persona, domain::PresenceMode mode, const char* reason,
                      const Command& cmd);
    // P31：独处漂移（种子化、不调模型）。active=false（dormant）= 连漂移也停。
    void advance_timeline(domain::PrincipalId persona, bool active);
    // P31：>24h 无人值守 → world.dormant_entered（每会话一次，直到有人回来）。
    void check_dormant(uint64_t now_ms, const Command& cmd);
    // P31：被 @ / 被点名 → 切回 social（reason=mention）。
    void wake_on_mention(const Command& cmd, const std::string& text);
    // P05：按日志重建投影（与 recover 同一份 fold 代码）。只在回滚跨过压缩时用——
    // 就地裁剪无法把被凝练的原文"还给"视图，重放才能（effective_view 一致性）。
    void flush_pending_reviews();

    Result<void> reproject_from_log();
    void reproject_if_settled();
    // M2：每拍 O(1) 检查是否跨过新的完整窗口；是则只折增量窗口并投写者。
    // 写者队列满时保留批、下拍重试（非阻塞，不推进游标）。
    void maybe_reflect();

    domain::SessionId id_;
    domain::DomainRegistry* registry_ = nullptr;
    logdb::StreamLog* store_ = nullptr;
    exec::TickWheel* wheel_ = nullptr;
    uint64_t tick_period_ms_ = 1000;
    // 可移动的原子发布面：SessionRuntime 的默认移动构造仍可用（std::atomic 本身
    // 不可移动），而观察者可在 owner 线程运行期间无竞态地轮询进度。
    struct PublishedTicks {
        PublishedTicks() = default;
        PublishedTicks(const PublishedTicks&) = delete;
        PublishedTicks& operator=(const PublishedTicks&) = delete;
        PublishedTicks(PublishedTicks&& other) noexcept
            : value(other.value.load(std::memory_order_relaxed)) {}
        PublishedTicks& operator=(PublishedTicks&& other) noexcept {
            value.store(other.value.load(std::memory_order_relaxed), std::memory_order_relaxed);
            return *this;
        }
        void store(uint64_t v) noexcept { value.store(v, std::memory_order_relaxed); }
        uint64_t load() const noexcept { return value.load(std::memory_order_relaxed); }
        std::atomic<uint64_t> value{0};
    };

    uint64_t ticks_ = 0;   // owner-thread only
    PublishedTicks published_ticks_;
    exec::LaneQueue<Command> queue_{256, 1024};
    AutonomyTable drivers_;
    // P2：快照里的驱动态（完整 PrincipalId），恢复期装载、attach_autonomy 时回灌。
    std::vector<std::pair<domain::PrincipalId, ScoringState>> restored_scoring_;
    memory::Store* memory_ = nullptr;   // 长期记忆册（空 = 记忆面关闭）
    memory::MemoryWriter* memory_writer_ = nullptr;   // 空 = 同步装配形态
    ReflectionPolicy reflection_policy_{};
    tool::ToolExecutor* tool_executor_ = nullptr;     // 空 = 只落 invoked 事实
    std::shared_ptr<sandbox::Backend> tool_backend_;  // 执行策略后端（空 = fail-closed）
    uint64_t now_ms_ = 0;                             // 最近一拍位点（强制点 now_ms）
    // 每个挂载 persona 一条游标。pending 非空 = 上拍写者队列满、批保留待重试
    // （游标不前进 → 窗口不丢；满只是一个拍级延迟，不是数据丢失）。
    // 记忆抽取游标（ReflectionCursor 已提升到命名空间级：迁移口径的类型基础）
    std::vector<ReflectionCursor> reflection_;
    // 写者队列满时被拒的记忆审阅（事实已落，效果留待下拍重试）——不丢人工劳动，
    // 也不为一次审阅阻塞会话 loop。正常路径恒空。
    std::vector<std::pair<ContentId, memory::Review>> pending_reviews_;
    std::unordered_set<CommandId> seen_;   // 幂等集（04 §5；容量 kSeenCap）
    std::deque<CommandId> seen_order_;     // 登记序（FIFO 淘汰）
    // Seq 0 denotes a queued claim with no outcome fact yet. Durable claims are never evicted.
    std::unordered_map<CommandId, MessageReceipt> receipt_claims_;
    bool durable_message_receipts_ = false;
    std::function<void(domain::SessionId,CommandId,domain::PrincipalId,ContentId)> receipt_retryable_drop_;
    std::function<void()> on_receipt_ready_;
    bool receipt_timing_ = false;
    std::optional<Error> receipt_write_error_;   // Writes stay disabled until offline recovery.
    bool receipt_writer_backpressured_ = false;  // Resubmit the same facts before applying more commands.
    std::shared_ptr<const exec::WriterCreditWaiter> writer_credit_waiter_;
    std::function<void(bool)> on_writer_parked_;
    std::vector<events::EventEnvelope> pending_facts_;
    const std::atomic<bool>* shared_owner_open_ = nullptr;   // owned by the shard (outlives runtime)
    bool shared_frozen_ = false;   // owner-only acknowledgement of the shutdown barrier
    std::shared_ptr<exec::BatchSlot> in_flight_;   // E3.1 单在途批（完成前不受理新批）
    uint64_t committed_seq_ = 0;                   // committed 镜像（完成回调推进；时序后移语义）
    exec::WriterSink* writer_ = nullptr;           // writer 车道（空 = 默认车道）
    std::function<void(std::function<void()>)> post_to_loop_;   // 完成派发（空 = 阻塞形态）
    std::optional<Command> retry_cmd_;             // rollback 静默重试（B8：在途清零前不读链）
    uint64_t perceived_seq_ = 0;                // 上一拍感知游标（新到消息的分界）
    std::filesystem::path snap_dir_;
    uint64_t snapshot_enqueued_seq_ = 0;   // 周期投递水位，不是落盘水位
    bool checkpoint_tainted_ = false;     // 恢复前不清除；投影可能含未落盘修改
    std::size_t active_turns_ = 0;         // 由本 loop 维护，覆盖异步拍挂起期间
    IdentitySource identity_src_;   // 身份快照源（F3：准入时按需读取，非一次性副本）
    std::function<void(const std::vector<events::EventEnvelope>&)> on_commit_;
    std::function<ContentId()> artifact_hash_src_;   // P22：制品集哈希源（空 = 未接）
    std::function<Result<void>(domain::PrincipalId, std::uint64_t)> quota_consume_;
                                                             // P28：准入配额租约源（空 = 旁路）
    // P26：canon 指针（初始 = created 时的会话 canon；switch 历史随事实流复原）
    canon::Pointer canon_ptr_{std::string{}};
    bool canon_switch_enabled_ = false;   // 产品开关（Deps::canon_switch_enabled）
    config::Values session_values_{};    // 会话层解析值（config.set 依序应用；重放还原）
    config::Effective effective_{};      // 生效配置（含包络钳制 + 内容寻址 id）
    config::Envelope envelope_{};        // 平台包络（装配注入；预检与 finalize 共用）
    uint8_t applied_log_level_ = 255;    // P03：已套用的进程日志级别（255 = 未套用）
    bool paused_ = false;                // 导演暂停（autonomy；full 见 frozen_）
    bool frozen_ = false;                // 只读冻结（pause full）
    std::unordered_set<uint64_t> recalled_;   // message.recalled 标记集
    uint64_t superseded_from_ = 0;            // 回滚水位（11 §4）
    uint64_t shadow_span_ = 4096;             // P23 完整层：shadow 保留窗跨度
    uint64_t durable_head_ = 0;               // P23：durable 前沿（保留窗锚点）
    uint64_t compact_open_ = 0;               // P05：压缩锁（start 的 seq；0 = 未压缩）
    bool has_compaction_ = false;             // P05：本会话是否发生过压缩（回滚重建判据）
    bool reproject_pending_ = false;          // P05：回滚跨过压缩 → 落盘后按日志重建投影
    // ── P13 生命周期 / P32 时钟 ──────────────────────────────────────
    uint64_t turn_ = 0;                       // 已打开的 turn 数
    uint32_t step_ = 0;                       // 当前 turn 内已执行的 step 数（被拒不占号）
    PreStepHook pre_step_;                    // 空 = 全部放行
    std::deque<uint64_t> turn_inbox_;         // 待 next_turn 消费的消息 seq
    std::deque<uint64_t> step_inbox_;         // 待 next_step 消费的消息 seq
    uint64_t context_only_ = 0;               // 只进上下文的消息计数（永不消费）
    bool step_trace_ = false;                 // step.start/end 观测面开关（Deps::step_trace）
    VirtualClock clock_;                      // 虚拟时钟（物理拍不动，拍内走多远可调）
    uint64_t last_activity_ms_ = 0;           // 最近一次"有人在动"的墙钟（P31 dormant 判据）
    bool activity_pending_ = false;           // 本批出现过用户活动（下个 turn 落 last_activity）
    bool manual_step_ = false;                // 当前 turn 由 DirectorStep 显式打开
    // L1 迁移窗口：状态已交出，本实例不再受理命令、不再驱动（只待回收）。
    bool migrated_ = false;
    // ── P31 独处 / 休眠 ─────────────────────────────────────────────
    std::unordered_map<domain::PrincipalId, domain::PersonaTimeline> drift_;   // 完整身份键，派生态可重放
    bool dormant_ = false;                    // 已进入休眠（漂移停止；有人回来即退出）
    bool dormant_announced_ = false;          // world.dormant_entered 只写一次
    std::shared_ptr<const bool> async_life_;   // 延迟分配；摘除运行时即撤销未执行的回调
};

}   // namespace oly::session
