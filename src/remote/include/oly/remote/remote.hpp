// OLY · remote —— BYOM（用户自带模型）转发层：模型调用由客户端执行，服务器只做
//   请求包的投递与回包的领取。
//
// 为什么独立成模块而不是塞进 gateway：
//   网关的语义是"把请求交给上游适配器并同步取回结果"（LLMProvider::complete 是
//   同步返回）。BYOM 的语义是"把请求交给一个**可能永远不回复**的外部方，若干秒后
//   才可能有结果"。把后者塞进前者只能靠阻塞等待或伪造完成——两者都错。所以它是
//   一条**并列的路线**（RouteKind::Remote），共享网关的受理/配额/裁剪/记账面，
//   但结果来源不同。
//
// 三条硬纪律（对齐 07 网关与参考网关的线程门禁）：
//   ① 网关 loop 永不在远程请求上等待。pump 只做 poll —— 已到货就取、超时就收，
//      否则返回 nullopt（本拍没有可推进的件）。零 sleep、零 condvar、零临时线程。
//   ② 跨线程只有两个无锁口：回包投递（CAS 信箱槽）与请求包下发（SPSC outbox）。
//      写侧永远是"对端的 loop"，读侧永远是"本端的 loop"，不存在双侧写。
//   ③ 隐私边界：**API key 绝不出现在本模块的任何结构里**。转发包只含
//      model_id/prompt/max_tokens，密钥由客户端在本地注入自己的 HTTP 请求头。
//      服务器看不到、也不需要看到密钥。
//
// 契约版本：kProtocol。客户端与会话两端不匹配 → 显式拒绝（不猜、不降级兼容）。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::remote {

// 转发协议版本。破坏性变更升版本；客户端声明不同版本一律拒绝（宁拒不猜）。
inline constexpr uint32_t kProtocol = 1;

// 信箱槽位数（2 的幂）：ref % N 定位槽。同时在途数 > N 时新请求被拒（背压可见，
// 不是静默丢弃）。1024 对单机 BYOM 客户端规模足够，且每槽仅两个原子字。
inline constexpr std::size_t kMailboxSlots = 1024;

// 每客户端待下发队列容量（2 的幂）。满 = 该客户端拉得比产生的慢 → 计数并拒新请求
// （宁可让这一件超时降级，也不在服务器侧无界堆积）。
inline constexpr std::size_t kOutboxCapacity = 64;

// 远程请求的默认上限：客户端没给 deadline 时也必须有限，否则 pending 表泄漏。
inline constexpr uint64_t kDefaultDeadlineMs = 30000;

// ── 归属 ───────────────────────────────────────────────────────────────
// 回包必须来自**发起请求的同一个客户端实例**（client_id）。同一用户的另一个终端
// 不能代答：那是另一份本地密钥与另一份上下文，代为应答等于伪造作者。
struct Route {
    SessionId session{};
    PrincipalId principal{};   // 发起主体（会话内角色/用户）
    std::string client_id;     // 客户端实例标识（连接期稳定）

    friend bool operator==(const Route&, const Route&) = default;
};

// ── 客户端能力自述（P07 同构）───────────────────────────────────────────
// 不声明 = 不支持。服务器据此做与内置 provider 相同的三档净化：需要的工具/JSON/
// 视觉任一未声明 → 该调用**不发出**（fail-closed），而不是发出去再祈祷。
struct Caps {
    bool tools = false;
    bool json = false;
    bool vision = false;
    uint32_t max_context = 0;   // 客户端侧模型上下文长度（0 = 未声明 → 按最小处理）

    friend bool operator==(const Caps&, const Caps&) = default;
};

// ── 服务器 → 客户端的转发包 ─────────────────────────────────────────────
// 这里**没有**、也永不会有 api_key/base_url 字段：密钥与上游地址是客户端本地状态。
// 服务器只描述"要什么"，不描述"怎么连"。
struct Outbound {
    uint64_t request_ref = 0;       // 回包凭据（客户端原样带回）
    uint32_t protocol = kProtocol;  // 契约版本
    std::string client_id;
    std::string model_id;           // 客户端侧模型标识（由客户端映射到真实上游）
    std::string prompt;
    uint32_t max_tokens = 0;
    uint64_t deadline_ms = 0;       // 服务器时钟；客户端可据此提前放弃
};

// ── 客户端 → 服务器的回包 ───────────────────────────────────────────────
// 回包内容**一律不可信**：文本按不可信输入处理（长度上限、UTF-8 合法性、token 自报
// 仅作统计不作计费依据）。这是与内置 provider 的关键差异——内置适配器的输出至少
// 经过了自己的解析，客户端回包则完全由对方控制。
struct Reply {
    bool ok = false;
    std::string text;
    std::string error;
    uint32_t tokens_in = 0;
    uint32_t tokens_out = 0;

    friend bool operator==(const Reply&, const Reply&) = default;
};

// 回包中不可信文本（text + error 合计）上限（字节）：客户端可以撒谎，
// 服务器不能因此分配无界内存。error 与 text 一样来自对方，必须同口径限额。
inline constexpr std::size_t kMaxReplyBytes = 256 * 1024;

// ── 待下发队列（单生产者 = 网关 loop，单消费者 = 该客户端的连接协程）────────
// 纯原子 SPSC，无锁无 cv。拉取式：客户端主动 GET 待办，服务器不推送通知
// （推送走 WS 瞬时信令，丢了有 deadline 兜底——与 10 §5 "瞬态信令零持久化"一致）。
class Outbox {
public:
    Outbox() = default;
    Outbox(const Outbox&) = delete;
    Outbox& operator=(const Outbox&) = delete;

    // 生产者（网关 loop）。满 → false（调用方记 outbox_dropped 并让该件超时）。
    bool try_push(Outbound&& v) noexcept {
        const std::size_t t = tail_.load(std::memory_order_relaxed);
        const std::size_t h = head_.load(std::memory_order_acquire);
        if (t - h >= kOutboxCapacity) return false;
        slots_[t & (kOutboxCapacity - 1)] = std::move(v);
        tail_.store(t + 1, std::memory_order_release);
        return true;
    }

    // 消费者（该客户端连接线程）。
    std::optional<Outbound> try_pop() noexcept {
        const std::size_t h = head_.load(std::memory_order_relaxed);
        const std::size_t t = tail_.load(std::memory_order_acquire);
        if (h == t) return std::nullopt;
        Outbound v = std::move(slots_[h & (kOutboxCapacity - 1)]);
        head_.store(h + 1, std::memory_order_release);
        return v;
    }

    std::size_t size_approx() const noexcept {
        return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire);
    }

private:
    std::array<Outbound, kOutboxCapacity> slots_{};
    std::atomic<std::size_t> head_{0};   // 消费者写
    std::atomic<std::size_t> tail_{0};   // 生产者写
};

// ── 客户端注册表（RCU 换表）──────────────────────────────────────────────
// 写侧 = api 连接建立/断开（低频），读侧 = 网关 loop 每次受理。读侧单次 load 即得
// 整份一致版本——不会出现"拿到 outbox 但能力是旧声明"的混搭。
class Registry {
public:
    Registry();

    // 注册/更新（同一 client_id 重连：旧 outbox 丢弃，新声明生效）。
    void bind(std::string client_id, std::shared_ptr<Outbox> box, Caps caps);
    void unbind(std::string_view client_id);

    std::shared_ptr<Outbox> find(std::string_view client_id) const;
    std::optional<Caps> caps_of(std::string_view client_id) const;
    std::size_t client_count() const;

private:
    struct Table {
        // map 而非 unordered：能力查询是低频路径，确定性遍历便于测试与审计
        std::map<std::string, std::pair<std::shared_ptr<Outbox>, Caps>, std::less<>> clients;
    };
    // 换表用 CAS 循环（乐观并发）：并发 bind 不会丢更新，读侧始终看到完整旧表或
    // 完整新表。表小（连接数级），复制成本可忽略。
    std::shared_ptr<const Table> snapshot() const {
        return table_.load(std::memory_order_acquire);
    }
    std::atomic<std::shared_ptr<const Table>> table_;
};

// ── 转发中介 ─────────────────────────────────────────────────────────────
// pending 表只在网关 loop 被读写（单写者）；信箱槽是两个 loop 的唯一交汇点。
class Broker {
public:
    enum class Open : uint8_t {
        Ok = 0,
        NoClient,      // 该 client_id 未注册（客户端未连接/已断开）
        MailboxFull,   // 在途数达信箱容量（背压）
        OutboxFull,    // 客户端拉取太慢，待下发队列满
        BadRequest,    // 空 prompt / client_id 缺失 / 未知本机
    };

    // 回包投递结果。WrongClient 与 Stale 是两种不同的"不接受"：
    // 前者是**越权尝试**（另一终端想替这条件答），必须计数并可告警；
    // 后者是本件已结算（超时或已完成），属正常竞态。
    enum class Deliver : uint8_t {
        Accepted = 0,
        WrongClient,
        Stale,
        Duplicate,
        TooLarge,
    };

    struct Settled {
        uint64_t ref = 0;
        Route route;
        bool timed_out = false;
        Reply reply;
        uint64_t waited_ms = 0;
    };

    struct Counters {
        uint64_t opened = 0;
        // 回包投递成功与"交付给网关"是两件事：前者是客户端侧动作，后者是
        // 网关侧领取。分开计数，否则"投了 1 件、取了 1 件"会被读成 2 次投递。
        uint64_t replied = 0;      // 客户端回包被采纳
        uint64_t settled = 0;      // 交付给网关（含超时件）
        uint64_t timed_out = 0;
        uint64_t rejected_no_client = 0;
        uint64_t rejected_full = 0;
        uint64_t rejected_outbox_full = 0;
        uint64_t rejected_bad_request = 0;
        uint64_t wrong_client = 0;   // 越权尝试（安全相关，非普通竞态）
        uint64_t duplicate = 0;
        uint64_t stale = 0;
        uint64_t reply_too_large = 0;
    };

    explicit Broker(Registry& reg, std::size_t slots = kMailboxSlots);

    // 登记一件远程请求（网关 loop）。ref 由调用方（网关）生成并保证唯一。
    Open open(uint64_t ref, Route route, std::string model_id, std::string prompt,
              uint32_t max_tokens, uint64_t deadline_ms, uint64_t now_ms);

    // 回包投递（任意线程，无锁）。client_id 必须与该请求登记时一致。
    Deliver deliver(uint64_t ref, std::string_view client_id, Reply r);

    // 领取一件已结算的（完成或超时）。网关 loop 每拍调用；nullopt = 本拍无可推进。
    std::optional<Settled> poll(uint64_t now_ms);

    // 客户端拉取待下发（该客户端连接线程）。max 限定单次批量。
    std::vector<Outbound> take_outbound(std::string_view client_id, std::size_t max);

    std::size_t pending() const noexcept { return pending_.size(); }
    Counters counters() const noexcept { return c_; }
    const Registry& registry() const noexcept { return reg_; }

private:
    // 信箱槽。三字段分三段写（装 meta → 客户端 CAS 认领 → 存 payload），
    // 每段单独原子；deliver 侧在 CAS 后**复核 meta**，覆盖"槽被回收又装载新件"
    // 的竞态（否则迟到回包会落进另一件请求的槽）。meta 不可变 → 复核是整块比较。
    struct Meta {
        uint64_t ref = 0;
        std::string client_id;
    };
    struct Slot {
        std::atomic<std::shared_ptr<const Meta>> meta;
        std::atomic<std::shared_ptr<const Reply>> reply;
        std::atomic<uint64_t> claimed{0};   // 0 = 未认领；ref = 已被该件回包认领
    };

    struct Pending {
        Route route;
        uint64_t deadline_ms = 0;
        uint64_t opened_ms = 0;
    };

    void clear_slot(uint64_t ref);

    Registry& reg_;
    std::size_t mask_ = kMailboxSlots - 1;   // 构造期定（2 的幂 - 1）
    std::vector<Slot> slots_;                // 定长，ref & mask_ 定位
    // 网关 loop 单写者（下列三结构只在 poll/open 中被改，无锁）
    std::map<uint64_t, Pending> pending_;
    std::deque<uint64_t> fifo_;                               // 到货领取顺序
    std::multimap<uint64_t, uint64_t> deadlines_;             // deadline → ref（有序）
    Counters c_{};
};

}   // namespace oly::remote
