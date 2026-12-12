// OLY · gateway —— 模型网关（07）：全部模型流量的唯一入口。
// M1-2 形态 = "网关完整"：优先级车道 P0–P3、submit/pump、配额硬墙
//   （预留-结算-释放，09 §3.2）、熔断器（07 §5 滑窗失败率 → 半开探测恢复）、
//   成本台账计数（07 §7 的 M1-2 计数雏形，cost.recorded 事件属进程流批）、
//   饱和度估计（07 §4 闭环的输入端）。
// 会话侧只做 submit/pump，永不阻塞；饱和度 → τ_speak 的反馈在 session 侧
//   （DeliberationDriver 读 saturation/配额水位）。
#pragma once

#include "oly/core/hash.hpp"
#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/gateway/credential_pool.hpp"
#include "oly/quota/grant_meter.hpp"
#include "oly/quota/quota.hpp"
#include "oly/remote/remote.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/system/error_code.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace oly::gateway {

// 优先级（07 §2）：挤兑自底向上削减，P0 永不丢（满即拒绝 = 背压，不静默丢弃）
enum class Priority : uint8_t { P0_Interactive = 0, P1_Drama, P2_Ambient, P3_Summary };

// 模型调用的执行方（见 CompletionRequest::route）。
// 裁剪：只有两档，不做"按请求混用"之外的第三种（如"先本地后远端升级"）——
// 那会在重试语义上产生无法归因的作者切换。
enum class RouteKind : uint8_t {
    Gateway = 0,   // 服务器内置 provider（网关代执行，密钥在服务器侧）
    Remote = 1,    // 客户端自带模型（服务器只转发请求包、收客户端回包）
};

// ── 能力净化 ───────────────────────────────────────────────────────────────────────
// 能力是三档事实，不是提示词里的祈祷：
//   Unavailable = 绝不送（fail-closed）；Partial = 可送但按降级形态记账
//   （工具/JSON 输出需调用方自行校验）；Full = 原样送。
enum class CapLevel : uint8_t { Unavailable = 0, Partial = 1, Full = 2 };
enum class CapKind : uint8_t { Tools = 0, Json = 1, Vision = 2, Count = 3 };
constexpr std::size_t kCapCount = static_cast<std::size_t>(CapKind::Count);

struct ProviderCaps {
    std::array<CapLevel, kCapCount> level{CapLevel::Unavailable, CapLevel::Unavailable,
                                          CapLevel::Unavailable};
    constexpr CapLevel of(const CapKind k) const noexcept {
        return level[static_cast<std::size_t>(k)];
    }
    constexpr void set(const CapKind k, const CapLevel v) noexcept {
        level[static_cast<std::size_t>(k)] = v;
    }
    friend constexpr bool operator==(const ProviderCaps&, const ProviderCaps&) = default;
};

// 请求侧声明"本次要用到哪些能力"。空 = 无要求（默认，既有调用方行为不变）。
struct CapNeed {
    std::array<bool, kCapCount> want{false, false, false};
    constexpr void need(const CapKind k) noexcept { want[static_cast<std::size_t>(k)] = true; }
    constexpr bool has(const CapKind k) const noexcept {
        return want[static_cast<std::size_t>(k)];
    }
    constexpr bool any() const noexcept { return want[0] || want[1] || want[2]; }
};

struct CompletionRequest {
    Priority priority = Priority::P2_Ambient;
    std::string prompt;
    uint32_t max_tokens = 256;
    uint64_t deadline_ms = 0;   // 网关时钟绝对值；0 = 不限
    uint64_t trace = 0;         // 调用方追踪（tick 等）
    // 记账三面（07 §7 cost.recorded 原料；09 §6 角色消费永远归账到人）：
    PrincipalId actor{};            // 消费主体（角色）
    PrincipalId on_behalf_of{};     // 归账主体（会话归属用户）；0 = 不记账
    ContentId world_ref{};          // 世界内容键（世界预算第二维度，09 §2）；nil = 旁路
    // P07：本次调用所需能力（空 = 无要求）。净化在网关受理口裁决，不靠提示词兜底。
    CapNeed need{};

    // ── BYOM 路径选择（RouteKind::Remote 时才看下面三项）────────────────
    // route = Gateway（默认）= 服务器内置 provider，行为与既有逐位一致。
    // route = Remote        = 交给发起者的客户端执行，服务器只转发/收包。
    // 这条字段是"谁执行模型调用"的唯一开关——它不改变受理/配额/裁剪/记账任何
    // 一步，只改变 pump 里"结果从哪儿来"。
    RouteKind route = RouteKind::Gateway;
    SessionId byom_session{};        // Remote：归属会话（回包校验的一环）
    std::string byom_client_id;      // Remote：发起客户端实例（回包必须同源）
    std::string byom_model_id;       // Remote：客户端侧模型标识（服务器不解其义）
};

struct Completion {
    uint64_t request_ref = 0;
    bool ok = false;
    std::string text;
    std::string error;
    std::string provider;
    uint32_t tokens_in = 0;
    uint32_t tokens_out = 0;
    // True only when the upstream supplied a well-formed usage object. A missing usage
    // must never be indistinguishable from a measured zero token count.
    bool usage_present = false;
    // 五态：错误分桶 + 精确二级类型。
    // 成功也记 field（class=Success, type="ok"），让"五态之和 = 完成数"恒成立。
    ErrorClass error_class = ErrorClass::Success;
    std::string error_type;
    // P09：本条完成经历了几次换号（0 = 一次成功/失败，未换）
    uint32_t switch_count = 0;
    uint64_t credential_id = 0;   // 实际服务的凭据（cost.recorded 归因；0 = 未用池）
    // BYOM：本条结果由客户端执行（route=Remote）。false = 服务器内置 provider。
    // 归因必需——"这条回复是谁的模型产出的"在审计与计费上必须可区分。
    bool remote = false;
};

// 供应商适配器（07 §1）。
// P07：能力由 provider 自述（caps），网关在受理口按三档裁决。
//
// ── 同步 vs 异步（关键）──────────────────────────────────────────────
// complete() 是**同步**接口：调用线程一直阻塞到上游返回。它对 FakeProvider
// （纯函数）成立，对任何真实 HTTP 上游都是灾难——网关 pump 在网关 loop 上
// 调用它，等于把整个分片的会话停在一个 HTTP 往返上。
//
// 因此真实适配器必须实现 begin/take 这对非阻塞接口：
//   begin(req, ref) → true 表示已受理并开始 IO，结果稍后经 take 领取；
//   take(ref)       → 已到货则返回完成件，未到货返回 nullopt（**绝不等待**）。
// 默认 begin 返回 false = 不支持异步，网关回退同步 complete（既有行为不变）。
//
// 纪律（对齐参考网关的 resume 纪律）：begin 只做"登记 + 启动"，绝不在其中
// 等待网络；IO 完成由 IO 线程写入结果槽，take 只做无锁读取。
class LLMProvider {
public:
    virtual ~LLMProvider() = default;
    virtual std::string name() const = 0;
    virtual Completion complete(const CompletionRequest& req) = 0;
    // 能力自述（默认全 Unavailable：不声明 = 不支持，净化方向 fail-closed）
    virtual ProviderCaps caps() const { return ProviderCaps{}; }

    // 异步受理：false = 本适配器不支持异步（网关回退同步 complete）。
    virtual bool begin(const CompletionRequest& /*req*/, uint64_t /*ref*/) { return false; }
    // Optional one-shot native readiness. The result must be visible to take() before ready()
    // is called, and abort() must prevent any future ready() for that attempt before
    // returning. The callback only posts to the gateway owner; never call it on take().
    using Ready = std::function<void()>;
    virtual bool notifies_ready() const noexcept { return false; }
    virtual bool begin_notified(const CompletionRequest& req, uint64_t ref, Ready /*ready*/) {
        return begin(req, ref);
    }
    // 非阻塞领取：nullopt = 尚未完成。仅对 begin 返回 true 的 ref 有意义。
    virtual std::optional<Completion> take(uint64_t /*ref*/) { return std::nullopt; }
    // 放弃一件在途（取消/超时回收）。默认无操作。
    virtual void abort(uint64_t /*ref*/) {}
};

// 确定性假供应商（13 §2 确定性闸门的座驾）：
//   - scripted 表非空：按调用序消耗（黄金场景台词）；
//   - 表耗尽后：prompt 哈希种子从内置句库确定性选句；
//   - fail_from = 第 N 次调用起一律失败（降级阶梯/熔断演练，06 §3.2）。
class FakeProvider final : public LLMProvider {
public:
    explicit FakeProvider(std::vector<std::string> scripted = {}, uint64_t fail_from = ~uint64_t{0});

    std::string name() const override { return "fake"; }
    Completion complete(const CompletionRequest& req) override;
    ProviderCaps caps() const override { return caps_; }

    // P07：测试座显式声明能力档位（默认全 Unavailable = 不支持）
    void set_caps(const ProviderCaps c) noexcept { caps_ = c; }
    // P09/P19：自定义失败文本（重试矩阵与五态分桶的注入点）。空 = 默认 "fake:failed#N"
    void set_error_text(std::string text) { error_text_ = std::move(text); }
    // 前 n 次调用失败、之后成功（同号重试/换号重试的演练形态）
    void set_fail_first(const uint64_t n) noexcept { fail_first_n_ = n; }

    uint64_t calls() const noexcept { return calls_; }

private:
    std::vector<std::string> scripted_;
    uint64_t fail_from_;
    uint64_t calls_ = 0;
    std::size_t next_ = 0;
    ProviderCaps caps_{};
    std::string error_text_;
    uint64_t fail_first_n_ = 0;
};

// 熔断器参数（07 §5）：滑窗失败率超阈 → 熔断；冷却期满 → 半开放一件探测。
struct BreakerConfig {
    std::size_t window = 16;         // 滑窗样本数
    double fail_ratio = 0.5;         // 失败率阈值
    uint64_t cooldown_ms = 30000;    // 熔断冷却（半开前静默）
};

// **编译不可变网关快照**：Caps 的不可变编译产物。
//   · 按网关 loop 原子发布（apply_compiled），读侧单次加载即得整份一致版本——
//     不会出现"车道深度已更新、熔断阈值仍旧值"的混搭；
//   · 派生缓存（N2 可重建）：配置单源仍是 config::Effective（E2.4），
//     本结构只承载编译结果与归因键，**不是第二配置源**；
//   · source = Effective.content_id（08 §1 行为归因到参数值）；nil = 内置默认。
struct CompiledConfig {
    ContentId source{};
    std::array<std::size_t, 4> lane_depth{64, 32, 128, 256};
    BreakerConfig breaker{};
    // 在途上限：无界在途等于把队列搬进内存里（07 §3）。随快照换手可热调。
    std::size_t max_inflight = 256;
    // 重试/换号上限（两条路线共用）：重试与换号都是放大故障的手段，必须封顶。
    uint32_t max_switch = 2;
};

// 网关分片（M1-2 单分片单供应商）：4 优先级车道 + 配额硬墙 + 熔断 + 台账计数。
// 车道语义：P0/P1 满即拒绝（背压可见）；P2/P3 满即丢（计数上浮，07 §2 削减顺序）。
class Gateway {
public:
    struct Caps {
        std::array<std::size_t, 4> lane_depth{64, 32, 128, 256};
        BreakerConfig breaker{};
        std::size_t max_inflight = 256;   // 编译快照可换手（apply_compiled）
        uint32_t max_switch = 2;
    };

    struct Counters {
        uint64_t submitted = 0;
        uint64_t completed = 0;
        uint64_t failed = 0;
        uint64_t expired = 0;        // deadline 到期回收（预留随 deadline 释放，07 §3）
        uint64_t rejected_hi = 0;    // P0/P1 车道满即拒
        uint64_t dropped_p2 = 0;
        uint64_t dropped_p3 = 0;
        // 配额（09 §5 差异化耗尽语义）：
        uint64_t quota_rejected = 0;   // P0/P1 硬失败（结构化配额错误原料）
        uint64_t quota_dropped = 0;    // P2/P3 拒绝 → 会话侧降级阶梯接管
        // 熔断（07 §5）：
        uint64_t breaker_dropped = 0;  // 熔断开期内 P2/P3 直接拒
        uint64_t breaker_openings = 0;
        // 成本台账（07 §7 计数雏形；事件形态属进程流批）
        uint64_t tokens_in_total = 0;
        uint64_t tokens_out_total = 0;
        // P07 能力净化（三档统计，与 provider.caps() 同源）：
        uint64_t capability_full = 0;      // 所声明能力全 Full → 原样送
        uint64_t capability_partial = 0;   // 至少一项 Partial → 降级形态受理
        uint64_t capability_denied = 0;    // 任一所需能力 Unavailable → fail-closed 拒
        // P19 五态（成功 + 四类失败 + 其他；按完成件计，和 = completed + failed）：
        std::array<uint64_t, kErrorClassCount> error_class{};
        // P09 凭据池：
        uint64_t credential_acquired = 0;    // 成功选号次数
        uint64_t credential_exhausted = 0;   // 全池冷却 → 拒（P0/P1）或丢（P2/P3）
        uint64_t retried = 0;                // 进入重试的次数
        uint64_t switched = 0;               // 实际换号次数
        uint64_t cooldown_applied = 0;       // 失败号被打入冷却的次数
        // BYOM（route=Remote）：转发出站 / 回包到货 / 超时回收
        uint64_t remote_submitted = 0;
        uint64_t remote_completed = 0;
        uint64_t remote_timed_out = 0;
        uint64_t remote_rejected = 0;   // 客户端未连/队列满/坏请求（网关受理口即拒）
        // 异步在途（provider begin/take）
        uint64_t async_started = 0;     // begin 成功次数（含重试重投）
        uint64_t async_completed = 0;
        uint64_t async_aborted = 0;     // 在途到期回收
    };

    // pool = 凭据池（空 = 单适配器形态，既有行为逐位不变）。
    // 池存在时：受理会选号（acquire），pump 失败按 P09 矩阵决定换号/冷却/重试。
    explicit Gateway(LLMProvider& provider, Caps caps = {}, quota::Ledger* ledger = nullptr,
                     CredentialPool* pool = nullptr,
                     quota::GrantMeter* grant_meter = nullptr);
    // Stop/join the owner before destruction; the owner context and borrowed
    // provider, ledger, and pool must remain alive through gateway teardown.
    ~Gateway();

    // 受理：返回 request_ref；0 = 未受理（车道满 / 配额耗尽 / 熔断丢弃）。
    // now_ms：配额桶与熔断冷却的时钟（调用方注入，确定性）。
    uint64_t submit(CompletionRequest req, uint64_t now_ms = 0);

    // 驱动一件：队头 deadline 已过 → 到期失败回收（预留释放）；否则交供应商完成
    // 并结算真实用量（多退少补）+ 台账累计。无事可做返回 nullopt。
    std::optional<Completion> pump(uint64_t now_ms);

    // 饱和度 ∈ [0,1]：队列深度水位（07 §4 广播信号的本地估计；熔断开期 = 1）
    // B10：跨线程读走原子快照（会话 loop 读），写侧仍网关域单写者。
    float saturation() const noexcept;

    // 熔断器状态（07 §5：状态事件进进程流属后续批；此处供测试/观测）
    bool breaker_open() const noexcept;

    // 成本/计数快照（返回副本，读侧无锁；避免暴露内部 Counters 裸引用）
    Counters counters() const noexcept;

    // P07：网关受理所用的能力快照（构造时取自 provider.caps()，之后不变）。
    // 三档统计与它同源——"provider 自述 / 网关裁决 / 计数"三者可对账。
    ProviderCaps provider_caps() const noexcept { return provider_caps_; }

    // P11：发布新编译快照（任意线程可调；原子换手）。空指针 = 忽略。
    // 单写者纪律：网关状态机仍只在网关 loop 被驱动，本接口只换"只读编译产物"。
    void apply_compiled(std::shared_ptr<const CompiledConfig> cfg) noexcept;
    std::shared_ptr<const CompiledConfig> compiled() const noexcept {
        return config_.load(std::memory_order_acquire);
    }

    // ── BYOM 接线（remote 模块）────────────────────────────────────────
    // 注入转发中介（空 = BYOM 关闭：route=Remote 的请求在受理口被拒，绝不
    // 悄悄改走服务器模型——那会让用户以为用自己的模型、实际花我们的钱）。
    // 非拥有指针；生命周期由装配方保证覆盖网关存活期。
    void attach_remote(remote::Broker* broker) noexcept { remote_ = broker; }
    remote::Broker* remote_broker() const noexcept { return remote_; }

private:
    friend class GatewayAsync;
    using Clock = std::chrono::steady_clock;
    struct Lifetime { Gateway* owner; };
    using KeyedReply = std::function<void(boost::system::error_code, uint64_t,
                                          std::optional<Completion>)>;
    struct AsyncState;
    static std::size_t keyed_limit(const CompiledConfig& cfg, bool include_remote) noexcept;
    uint64_t submit_keyed(boost::asio::any_io_executor executor, CompletionRequest req,
                          uint64_t now_ms, Clock::time_point submitted_at, KeyedReply reply);
    void abandon_keyed(uint64_t ref);
    bool is_keyed(uint64_t ref) const;
    void deliver_keyed(Completion result);
    void schedule_keyed();
    void progress_keyed();
    void arm_keyed_timer();

    enum class State : uint8_t { Closed, Open, HalfOpen };

    // 读侧快照（B10）：写侧变更后发布不可变观测面；读侧 O(1) 无锁。
    struct ObservabilityView {
        float saturation = 0.0f;
        bool breaker_open = false;
        Counters counters;
    };
    void publish();
    std::shared_ptr<const ObservabilityView> view() const noexcept;
    // 写侧 RAII：任一返回路径（含拒绝/丢弃）都发布观测快照
    struct PublishOnExit {
        Gateway& gw;
        ~PublishOnExit() { gw.publish(); }
    };

    struct Entry {
        uint64_t ref = 0;
        CompletionRequest req;
        double estimate = 0.0;   // 预留量（结算/释放基准）
        bool probe = false;      // 半开探测件
        // P09：本件占用的凭据下标（无池 = nullopt；有池时受理即占 in_flight，
        // 完成/换号/到期都必须 release，否则池被永久占位）
        std::optional<std::size_t> cred;
        uint64_t grant = 0;      // 订阅授予侧实际预留量（0 = Bypass，不结算）
    };

    std::size_t queued() const noexcept;
    void record_outcome(bool ok, uint64_t now_ms);
    bool admit_by_breaker(uint64_t now_ms, bool& probe);
    // P09：选号（无池 = nullopt 且不改语义）；空表/全冷却 → 让调用方按 exhausted 拒
    std::optional<std::size_t> acquire_credential(uint64_t now_ms);
    LLMProvider& provider_of(const std::optional<std::size_t>& cred) noexcept;
    // BYOM：远程件的受理与领取（均只在网关 loop 被调用，单写者无锁）
    uint64_t submit_remote(CompletionRequest& req, std::size_t lane, uint64_t now_ms);
    std::optional<Completion> pump_remote(uint64_t now_ms);
    std::optional<Completion> start_one(uint64_t now_ms, bool keyed, bool& advanced);
    void release(Entry& entry);
    Completion expire(Entry& entry, uint64_t now_ms, std::string provider, bool in_flight);

    // ── 异步在途（provider begin/take 形态）──────────────────────────
    // 这是"网关 loop 永不等网络"的落点：pump 只 begin（不等待）+ poll（领取
    // 已到货）。在途上限与换号上限见 CompiledConfig::max_inflight / max_switch
    // （编译快照，可经 apply_compiled 热调；07 §3）。
    struct InFlight {
        Entry entry;
        LLMProvider* provider = nullptr;
        uint64_t started_ms = 0;
        uint32_t switches = 0;
        uint64_t attempt = 0;  // provider key, distinct from public ref for native adapters
    };
    bool begin_attempt(InFlight& flight, LLMProvider& target);
    std::optional<Completion> poll_inflight(std::map<uint64_t, InFlight>::iterator it,
                                            uint64_t now_ms);
    // 统一结算（两条路线共用：结果怎么来的不改变结果怎么记账）
    Completion settle(Entry& entry, Completion c, uint64_t now_ms, uint64_t call_us);

    // 旁挂记账：broker 只管 routing（谁发的、发到哪），账目原料（归账主体、
    // 世界键、预留量、车道）留在网关侧——两者的生命周期与所有者不同。
    struct RemoteMeta {
        PrincipalId on_behalf_of{};
        ContentId world_ref{};
        double estimate = 0.0;
        std::size_t lane = 0;
        uint64_t grant = 0;
    };

    LLMProvider& provider_;
    quota::Ledger* ledger_;
    quota::GrantMeter* grant_meter_ = nullptr;   // 订阅授予硬闸（空 = 商业面关闭）
    remote::Broker* remote_ = nullptr;   // BYOM 中介（空 = 关闭）
    CredentialPool* pool_ = nullptr;   // P09（空 = 单适配器形态）
    ProviderCaps provider_caps_{};   // P07：构造时取自 provider.caps()（能力是静态事实）
    // P11：车道/熔断参数走不可变编译快照（写侧换手、读侧无锁），不再是裸字段
    std::atomic<std::shared_ptr<const CompiledConfig>> config_;
    std::map<uint64_t, RemoteMeta> remote_meta_;   // 网关 loop 单写者
    std::map<uint64_t, InFlight> in_flight_;        // 异步在途（网关 loop 单写者）
    std::deque<Completion> legacy_remote_ready_;  // bounded together with remote_meta_
    std::shared_ptr<Lifetime> lifetime_ = std::make_shared<Lifetime>(Lifetime{this});
    std::unique_ptr<AsyncState> async_;
    // A separate, shared count lets discarded owner posts return their slot
    // without keeping the gateway lifetime token alive.
    std::shared_ptr<std::atomic_size_t> pending_admissions_ =
        std::make_shared<std::atomic_size_t>(0);
    Counters c_;
    uint64_t next_ref_ = 1;   // 0 保留为"未受理"
    std::array<std::deque<Entry>, 4> lanes_;

    // 熔断器状态机（07 §5：Closed →(失败率超阈) Open →(冷却期满+单件探测) Closed）
    State breaker_ = State::Closed;
    std::deque<bool> outcomes_;
    uint64_t opened_at_ms_ = 0;
    bool probe_in_flight_ = false;

    // 单写者发布、会话 loop 读（B10 原子快照读选型）
    std::atomic<std::shared_ptr<const ObservabilityView>> view_;
};

}   // namespace oly::gateway
