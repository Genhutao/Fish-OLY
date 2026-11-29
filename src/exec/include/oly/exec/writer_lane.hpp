// OLY · exec —— writer 车道（E3.1 组提交 + fsync 摊销，docs/14 §2；P25 预算表项
// store_writer=1）。会话 loop 只把批 move 进有界队列：满即拒（提交方保留批、
// 拍间重试 = 协作背压，不阻塞 loop、不无界占内存）；writer 线成组 append，
// 每 store 恰一次 sync 收口（fsync 摊销）；完成后置 slot 并派发 notify
// （完成回调回提交方 executor 才 on_commit——先持久后可见，05 §3）。
// P23 核心：批携带 tier；Shadow = 落页缓存不收口（尾部窗口语义，读端容忍断尾）。
#pragma once

#include <oly/events/envelope.hpp>
#include <oly/logdb/store.hpp>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace oly::exec {

// P23 持久性层级（核心层；判定表 = session 侧 tier_of 批分类）
enum class WriteTier : uint8_t { Durable, Shadow };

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
    // 提交方载荷（facts 随批走 writer 线，完成回调读回——单份驻留）
    std::shared_ptr<std::vector<events::EventEnvelope>> payload;
    // 完成派发（writer 线调用；executor 形态在此 post 回提交方 loop）
    std::function<void()> notify;
};

struct WriteBatch {
    logdb::SegmentStore* store = nullptr;
    WriteTier tier = WriteTier::Durable;
    uint64_t submitted_ms = 0;
    std::shared_ptr<BatchSlot> slot;
};

class WriterLane {
public:
    struct Options {
        std::size_t capacity = 128;   // 在途批上界（背压面）
        uint32_t coalesce_ms = 2;     // 组提交聚合窗（挂起时长上界构成项）
    };

    explicit WriterLane(Options opt = {}) : opt_(opt) {
        worker_ = std::thread([this] { run(); });
    }
    ~WriterLane() { shutdown(); }
    WriterLane(const WriterLane&) = delete;
    WriterLane& operator=(const WriterLane&) = delete;

    // 满即拒：false = 在途上界已满（提交方保留批、拍间重试）；true = 已受理
    bool try_submit(WriteBatch b) {
        {
            std::lock_guard lk(mu_);
            if (stopping_ || q_.size() >= opt_.capacity) {
                overflows_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            q_.push_back(std::move(b));
        }
        cv_pop_.notify_one();
        return true;
    }

    // 排空：既有批全部收口（stores 须存活至此返回）。停机序：先停提交方 loop，
    // 再 wait_idle（无新批进入），随后方可析构 store 属主。
    void wait_idle() {
        std::unique_lock lk(mu_);
        cv_idle_.wait(lk, [&] { return (stopping_ || q_.empty()) && !busy_; });
    }

    void shutdown() noexcept {
        {
            std::lock_guard lk(mu_);
            if (stopping_) return;
            stopping_ = true;
        }
        cv_pop_.notify_all();
        cv_idle_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    std::size_t queued() const noexcept {
        std::lock_guard lk(mu_);
        return q_.size();
    }
    uint64_t overflows() const noexcept { return overflows_.load(std::memory_order_relaxed); }

    // 组提交观测（E3.1 摊销率的生产读数）：groups = 收口的组数，batches = 组内批总数，
    // syncs = 实际 fsync 次数。摊销率 = batches / syncs，运维据此判断聚合窗是否偏小
    // （≈1 说明每批各自 fsync，聚合窗没起作用）或容量是否该调。
    struct Stats {
        uint64_t groups = 0;
        uint64_t batches = 0;
        uint64_t syncs = 0;
    };
    Stats stats() const noexcept {
        std::lock_guard lk(stats_mu_);
        return stats_;
    }

private:
    void run() {
        std::vector<WriteBatch> group;
        std::vector<logdb::SegmentStore*> touched;
        for (;;) {
            {
                std::unique_lock lk(mu_);
                cv_pop_.wait(lk, [&] { return stopping_ || !q_.empty(); });
                if (stopping_ && q_.empty()) return;
                busy_ = true;
                group.clear();
                group.push_back(std::move(q_.front()));
                q_.pop_front();
            }
            // 组提交聚合窗（有界 = 挂起时长上界构成项）：聚拢更多就绪批
            if (opt_.coalesce_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(opt_.coalesce_ms));
            }
            {
                std::lock_guard lk(mu_);
                while (!q_.empty() && group.size() < kGroupMax) {
                    group.push_back(std::move(q_.front()));
                    q_.pop_front();
                }
            }

            // 1) 成组落盘（不收口；Shadow 批 page_flush 进页缓存）
            touched.clear();
            for (auto& b : group) {
                if (b.store == nullptr || b.slot == nullptr) continue;
                auto r =
                    b.store->write_batch(*b.slot->payload, b.tier == WriteTier::Shadow);
                if (r.has_value() && std::find(touched.begin(), touched.end(), b.store) ==
                                         touched.end()) {
                    touched.push_back(b.store);
                }
                b.slot->last_seq =
                    b.slot->payload->empty() ? 0 : b.slot->payload->back().seq;
                b.slot->ok = r.has_value();
                b.slot->error = r.has_value() ? std::string{} : r.error().message;
            }
            // 2) 组提交收口：每 store 恰一次 fsync（Durable 语义；Shadow 随后继收口）
            // P6：fsync 失败（磁盘满/IO 错误）必须让该 store 上的批判为失败——
            // 否则上层以为已持久。此前 (void) 丢弃返回值，崩溃即丢已应答事件。
            for (auto* s : touched) {
                const auto r = s->sync();
                if (r) continue;
                for (auto& b : group) {
                    if (b.slot != nullptr && b.store == s) {
                        b.slot->ok = false;
                        b.slot->error = r.error().message;
                    }
                }
            }
            {
                std::lock_guard lk(stats_mu_);
                ++stats_.groups;
                stats_.batches += group.size();
                stats_.syncs += touched.size();
            }
            // 3) 先持久后可见：收口后才派发完成（notify → 提交方 loop 才 on_commit）
            for (auto& b : group) {
                if (b.slot == nullptr) continue;
                {
                    std::lock_guard lk(b.slot->mu);
                    b.slot->done.store(true, std::memory_order_release);
                }
                b.slot->cv.notify_all();
                if (b.slot->notify) b.slot->notify();
            }
            {
                std::lock_guard lk(mu_);
                busy_ = !q_.empty();   // 队列仍有存货 → 立即再取（wait 不空等）
                if (!busy_) cv_idle_.notify_all();
            }
        }
    }

    static constexpr std::size_t kGroupMax = 64;
    Options opt_;
    mutable std::mutex mu_;
    std::condition_variable cv_pop_;
    std::condition_variable cv_idle_;
    std::deque<WriteBatch> q_;
    std::thread worker_;
    bool stopping_ = false;
    bool busy_ = false;
    std::atomic<uint64_t> overflows_{0};
    mutable std::mutex stats_mu_;
    Stats stats_;
};

// 进程级默认车道（E3.1 单一写线；测试/直连 SessionRuntime 共用；故意常驻不析构
// ——退出期不再派发，BatchSlot 等待方以阻塞形态在 drain 内收束，无悬挂）。
WriterLane& default_writer_lane();

}   // namespace oly::exec
