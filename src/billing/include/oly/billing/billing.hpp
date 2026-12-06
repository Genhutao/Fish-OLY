// OLY · billing —— 订阅档位 ↔ quota.granted 计费树（M3 生态 / docs/03 §22.2）。
//
// 这是**授予台账**，不是支付系统：
//   · 档位目录（TierCatalog）把商业档位翻译成每席位的 grant；
//   · 计费树把「平台 → 付费方 → 席位」投影成 quota::QuotaTree，父节点限额由
//     子节点授予额求和 + 装配期 headroom 推导，因此 Σ 子 ≤ 父是结构不变量，
//     不是靠事后校验的口头承诺；
//   · 网关预留-结算经 quota::GrantMeter 走同一棵树：没有订阅的主体 Bypass，
//     有订阅的按授予额硬闸，结算/释放两处同进同退。
//
// 状态唯一真相源 = 进程流事实 billing.subscription.changed（append-only）。
// 运行期变更是两段式：持写锁 → 先落事实 → 再换手内存快照；落事实失败则
// 内存不变（绝不出现"重启后消失的订阅"）。启动时按 seq 重放事实，逐条核对
// revision 与整册 digest，任一条不符即 fail-fast，不猜、不静默跳过。
//
// 线程/内存纪律：读侧原子快照无锁；写侧一把 mutex 串行（订阅变更低频、
// 网关多分片计量高频但都在同一把短锁内），不建线程、容量装配期定容。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/domain/domain.hpp"
#include "oly/quota/grant_meter.hpp"
#include "oly/quota/quota_tree.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace oly::billing {

// 商业档位：只描述授予，不描述价格（价格属于外部计费系统，不是引擎状态）。
struct Tier {
    std::string id;
    uint64_t grant = 0;       // 每席位授予额度（确定性整数，不用浮点报价）
    uint64_t period_ms = 0;   // 账期长度（事实/读面锚点；窗口滚动由外部计费驱动）
};

class TierCatalog {
public:
    // 空目录合法 = 商业面关闭（默认旁路）；id 重复 / grant=0 / period=0 整体拒绝。
    static Result<TierCatalog> create(std::vector<Tier> tiers);
    const Tier* find(std::string_view id) const noexcept;
    std::size_t size() const noexcept { return tiers_.size(); }

private:
    explicit TierCatalog(std::vector<Tier> tiers) : tiers_(std::move(tiers)) {}
    std::vector<Tier> tiers_;   // 按 id 排序（快照指纹与查找都确定性）
};

// 一条订阅事实载荷（进程流 billing.subscription.changed）。
// tier_id 为空 = 撤销；digest = 应用后整册规范指纹（0 只用于构造阶段）。
struct SubscriptionFact {
    uint64_t revision = 0;
    uint64_t changed_ms = 0;
    uint64_t digest = 0;
    domain::PrincipalId payer{};
    domain::PrincipalId member{};
    domain::PrincipalId actor{};
    std::string tier_id;
    uint64_t grant = 0;
};

inline constexpr std::string_view kSubscriptionChanged = "billing.subscription.changed";

std::vector<std::byte> encode_subscription(const SubscriptionFact& v);
std::optional<SubscriptionFact> decode_subscription(std::span<const std::byte> payload);

struct Assignment {
    domain::PrincipalId payer{};
    domain::PrincipalId member{};
    std::string tier_id;
    uint64_t grant = 0;
    uint64_t revision = 0;
    uint64_t changed_ms = 0;
};

// 席位只读视图：授予/在途/已消费全部来自同一不可变快照，无撕裂。
struct SeatView {
    domain::PrincipalId payer{};
    domain::PrincipalId member{};
    std::string tier_id;
    quota::QuotaTree::View quota{};
    uint64_t key = 0;
};

struct Status {
    uint64_t revision = 0;
    uint64_t digest = 0;
    std::size_t seats = 0;
    std::size_t payers = 0;
    std::size_t capacity = 0;
    uint64_t granted = 0;
    uint64_t reserved = 0;
    uint64_t consumed = 0;
};

class Service final : public quota::GrantMeter {
public:
    struct Options {
        std::size_t capacity = 4096;    // 席位上限（装配期定容，满即 billing:table-full）
        uint32_t headroom_bps = 1000;   // 父节点可借出的余量比例（0..10000）
    };

    static Result<std::unique_ptr<Service>> create(TierCatalog catalog, Options opts = {});
    ~Service() override = default;
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    // 事实落盘口由装配方注入（进程流 append）。返回失败 → 内存状态不变。
    using FactSink = std::function<Result<void>(const SubscriptionFact&)>;

    // 订阅/撤销：先生成事实 → sink 落盘 → 换手快照，全程持同一把写锁。
    Result<SubscriptionFact> subscribe(domain::PrincipalId payer, domain::PrincipalId member,
                                       std::string_view tier_id, domain::PrincipalId actor,
                                       uint64_t now_ms, const FactSink& sink);
    Result<SubscriptionFact> revoke(domain::PrincipalId member, domain::PrincipalId actor,
                                    uint64_t now_ms, const FactSink& sink);

    // 启动重放：只校验/换手，不落事实；revision 必须逐条 +1，digest 必须逐条相同。
    Result<void> replay_apply(const SubscriptionFact& f);

    std::optional<SeatView> seat(domain::PrincipalId member) const;
    std::optional<SeatView> seat_by_key(uint64_t key) const;
    Status status() const;
    uint64_t digest() const;
    uint64_t revision() const;

    // quota::GrantMeter：按 64 位主体键计量（无订阅 = Bypass）。
    quota::GrantVerdict reserve(uint64_t principal_key, uint64_t want) override;
    void settle(uint64_t principal_key, uint64_t reserved, uint64_t actual) override;
    void release(uint64_t principal_key, uint64_t want) override;

private:
    // 计量槽：每个席位一对定容原子计数。换档时重建槽，旧计数迁到新槽；
    // 运行期计量只动原子，不再复制整棵树（网关高频路径 O(1)）。
    struct SeatSlot {
        uint64_t key = 0;
        uint64_t limit = 0;
        // committed = consumed + 在途预留，单次 CAS 撑起准入硬闸；
        // consumed 只用于读面与换档迁移，不参与准入判定。
        std::unique_ptr<std::atomic<uint64_t>> committed =
            std::make_unique<std::atomic<uint64_t>>(0);
        std::unique_ptr<std::atomic<uint64_t>> consumed =
            std::make_unique<std::atomic<uint64_t>>(0);
    };

    struct Snapshot {
        std::vector<Assignment> assignments;                 // 按 member 排序
        std::map<uint64_t, std::size_t> slot_of_key;         // 碰撞在换手前拒绝
        std::map<domain::PrincipalId, std::size_t> slot_of_member;
        std::vector<SeatSlot> slots;                          // 与 assignments 同序
        quota::QuotaTree tree;                                // 结构/父余量（只读投影）
        uint64_t revision = 0;
        uint64_t digest = 0;
    };

    Service(TierCatalog catalog, Options opts);

    // 在持有 write_mu_ 时调用：把变更后的整册重建为一份新快照（不发布）。
    // f.digest 会被填成规范指纹；发布由调用方在事实落盘成功后完成。
    Result<std::shared_ptr<const Snapshot>> build_snapshot(
        const std::vector<Assignment>& next, SubscriptionFact& f);
    std::shared_ptr<const Snapshot> view() const noexcept {
        return view_.load(std::memory_order_acquire);
    }

    TierCatalog catalog_;
    Options opts_;
    mutable std::mutex write_mu_;   // 仅订阅换档/重放串行；计量走原子槽无锁
    std::atomic<std::shared_ptr<const Snapshot>> view_{};
};

}   // namespace oly::billing
