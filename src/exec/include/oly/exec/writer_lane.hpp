// OLY · exec —— writer 车道（组提交 + fsync 摊销，docs/04-engineering.md；预算表项
// store_writer=1）。会话 loop 把批提交到有界车道：满则拒绝，提交方保留批，
// 并可按 owner 订阅本车道的额度归还提示（不预留额度）；writer
// 按 FIFO 机会合批，每个有成功写入的 SegmentStore 每组 sync 一次；共享域
// 限定唯一 writer 车道，按后端上界逐段提交同域前缀。收口后置 slot 并派发完成（提交方 executor 上才
// on_commit——先持久后可见，05 §3）。Shadow 只适用于 SegmentStore。
#pragma once

#include <oly/events/envelope.hpp>
#include <oly/logdb/journal_domain.hpp>
#include <oly/logdb/store.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace oly::exec {

// P23 持久性层级（核心层；判定表 = session 侧 tier_of 批分类）
enum class WriteTier : uint8_t { Durable, Shadow };

using WriteTarget = logdb::WriteTarget;

class WriterLane;
class WriterPool;

inline uint64_t writer_steady_us() noexcept {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct BatchSlot {
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<bool> done{false};   // writer 写 / loop 读（含无锁轮询），须原子
    // 完成收束幂等：完成回投（loop post）与停机 quiesce（同 loop 同步）竞逐时，
    // 只有一个路径执行 on_commit 外送——否则 WS 重复事件（E3.1）。
    std::atomic<bool> claimed{false};
    bool ok = false;
    std::string error;
    uint64_t last_seq = 0;
    // 诊断；提交方设起点，writer 写完其余时间后才 release done。
    uint64_t submitted_at_us = 0;
    uint64_t started_at_us = 0;
    uint64_t finished_at_us = 0;
    // 提交方载荷（facts 随批走 writer 线，完成回调读回——单份驻留）
    std::shared_ptr<std::vector<events::EventEnvelope>> payload;
    // 完成派发（writer 线调用；executor 形态在此 post 回提交方 loop）
    std::function<void()> notify;
};

struct WriterCreditWaiter {
    std::size_t owner;
    std::function<void(std::size_t lane)> notify;
};

struct WriteBatch {
    WriteTarget target{};
    WriteTier tier = WriteTier::Durable;
    uint64_t submitted_ms = 0;
    std::shared_ptr<BatchSlot> slot;
    std::shared_ptr<const WriterCreditWaiter> credit_waiter{};
};

// 提交面接口：单车道（WriterLane）与多车道（WriterPool）同形，
// 会话运行时只依赖这一面——换实现不改上层。
class WriterSink {
public:
    virtual ~WriterSink() = default;
    // 满即拒：false = 在途上界已满或已关闭（提交方保留批）。
    virtual bool try_submit(WriteBatch b) = 0;
    // 额度通知与实际提交共用物理目标的稳定路由。
    virtual std::size_t lane_of(const WriteTarget&) const noexcept { return 0; }
    virtual Result<void> activate_journal(logdb::JournalDomain&) {
        return unexpected(err("exec:writer-unsupported", "writer has no shared journal lane"));
    }
    // 排空：既有批全部收口（写入目标须存活至此返回）。
    virtual void wait_idle() = 0;
};

class WriterLane final : public WriterSink {
public:
    struct Options {
        std::size_t capacity = 128;   // 在途批（排队 + 正在收口）上界
        uint32_t coalesce_ms = 2;     // 队首最多可等多久；有后续工作或停机即收口
        // 单组批数上界（可配）。它同时是"持锁搬队列"的时长上界。
        std::size_t group_max = 64;
        std::size_t credit_owners = 0;   // 按 owner 索引，0 表示不登记额度等待
    };

    explicit WriterLane(Options opt = {}, std::size_t lane_index = 0);
    ~WriterLane() override { shutdown(); }
    WriterLane(const WriterLane&) = delete;
    WriterLane& operator=(const WriterLane&) = delete;

    // 满即拒；可同时登记一次性额度通知。已关闭时不再登记。
    bool try_submit(WriteBatch b) override;
    std::size_t lane_of(const WriteTarget&) const noexcept override { return lane_index_; }
    Result<void> activate_journal(logdb::JournalDomain& domain) override;

    // 排空包括回调；先停提交方 loop，再排空，随后方可析构 store 属主。
    void wait_idle() override;
    void shutdown() noexcept;

    std::size_t queued() const noexcept;
    uint64_t overflows() const noexcept { return overflows_.load(std::memory_order_relaxed); }

    // groups/batches 统计车道组；syncs 仅计 SegmentStore::sync 调用，
    // journal_syncs 仅计 writer 触发的实际 journal 同步尝试（含失败，不计 open）。
    struct Stats {
        uint64_t groups = 0;
        uint64_t batches = 0;
        uint64_t syncs = 0;
        uint64_t journal_syncs = 0;
    };
    Stats stats() const noexcept;

private:
    using Clock = std::chrono::steady_clock;
    using CreditWaiter = std::shared_ptr<const WriterCreditWaiter>;
    struct QueuedBatch {
        WriteBatch batch;
        Clock::time_point enqueued_at;
        logdb::JournalWritePin journal_pin;
    };

    void run();

    const Options opt_;
    const std::size_t lane_index_;
    // 活域强持有令牌；析构并重建 lane 也不能重用旧写权。
    const std::shared_ptr<const void> journal_owner_ = std::make_shared<const unsigned char>(0);
    mutable std::mutex mu_;
    std::condition_variable cv_pop_;
    std::condition_variable cv_idle_;
    std::vector<QueuedBatch> q_;   // capacity 大小的 FIFO 环
    std::size_t head_ = 0;
    std::size_t queued_ = 0;
    std::size_t outstanding_ = 0;
    std::vector<CreditWaiter> waiters_;
    bool has_waiters_ = false;
    bool stopping_ = false;
    bool notifying_ = false;
    std::atomic<uint64_t> overflows_{0};
    mutable std::mutex stats_mu_;
    Stats stats_;
    std::thread worker_;
};

// ── 多车道写池（docs/04-engineering.md）────────────────────────────────────────
// 全局单写线的问题：所有存储域的 fsync 串在同一线程，会话一多就排队。
// 按物理对象指针恒定路由：同一 SegmentStore 或 SharedJournal 恒落同一 lane，
// 同域保持 FIFO，跨域可并行。每 lane 独立有界队列与背压；线程在装配期定容。
class WriterPool final : public WriterSink {
public:
    struct Options {
        std::size_t lanes = 0;         // 0 = 4（Release 实测 1.65×；磁盘弱的环境可调小）
        WriterLane::Options lane{};    // 单 lane 容量/聚合窗
    };
    struct Stats {
        uint64_t groups = 0;
        uint64_t batches = 0;
        uint64_t syncs = 0;
        uint64_t overflows = 0;
        uint64_t journal_syncs = 0;
    };

    explicit WriterPool(Options opt = {});
    ~WriterPool() override;
    WriterPool(const WriterPool&) = delete;
    WriterPool& operator=(const WriterPool&) = delete;

    bool try_submit(WriteBatch b) override;
    std::size_t lane_of(const WriteTarget& target) const noexcept override;
    Result<void> activate_journal(logdb::JournalDomain& domain) override;
    void wait_idle() override;
    void shutdown() noexcept;   // 幂等；wait_idle 后调用

    std::size_t lanes() const noexcept { return lanes_.size(); }
    Stats stats() const noexcept;

private:
    std::vector<std::unique_ptr<WriterLane>> lanes_;
};

// 进程级默认车道（E3.1 单一写线；测试/直连 SessionRuntime 共用；故意常驻不析构
// ——退出期不再派发，BatchSlot 等待方以阻塞形态在 drain 内收束，无悬挂）。
WriterLane& default_writer_lane();

}   // namespace oly::exec
