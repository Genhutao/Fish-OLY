// OLY · session —— 周期快照写者（R2，docs/04-engineering.md）。
//
// 为什么需要它：周期快照的**写盘**是 O(N) 编码 + SHA-256 + 文件 IO。若留在会话
// loop 上，就成了与 M2 的 submit/publish 同类的全链条阻塞点——一个长会话拍快照
// 会推迟同分片所有会话的拍。故把职责切两半：
//   loop 侧：只做值快照（捕获投影副本，O(N) memcpy，无哈希、无 IO）；
//   本模块：专用单写者线程承接编码/哈希/落盘/保留策略。
//
// 有界队列 + 丢弃最旧：快照是**恢复加速器**，不是日志。积压时保留 seq 更大的
// 新快照即可（旧快照本就被更新的取代），绝不阻塞会话 loop，也不需要背压协议。
// 保留策略：每个会话目录只留最近 keep 份——最新一份损坏时仍可回退，同时避免
// 磁盘随拍数单调增长。
#pragma once

#include "oly/session/snapshot.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>

namespace oly::session {

class SnapshotWriter {
public:
    struct Options {
        std::size_t capacity = 4;   // 在队快照上限（每份 = 一个会话的投影副本）
        std::size_t keep = 3;       // 每会话目录保留份数
    };

    explicit SnapshotWriter(Options opt = {});
    ~SnapshotWriter();

    SnapshotWriter(const SnapshotWriter&) = delete;
    SnapshotWriter& operator=(const SnapshotWriter&) = delete;

    // 非阻塞投递：false = 队列满（本份被丢弃）或已停机。调用方据此**不推进**
    // 自己的快照位点，下一轮重试——快照永远只是加速器，丢一份不影响正确性。
    bool try_post(std::filesystem::path dir, SnapshotData data);

    // 等待队列排空（停机/测试用；绝不在 loop 热路径调用）。
    void wait_idle();

    void shutdown() noexcept;

    std::uint64_t written() const noexcept { return written_.load(std::memory_order_relaxed); }
    std::uint64_t failed() const noexcept { return failed_.load(std::memory_order_relaxed); }
    std::uint64_t dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
    std::uint64_t pruned() const noexcept { return pruned_.load(std::memory_order_relaxed); }
    std::size_t queued() const noexcept;

private:
    struct Item {
        std::filesystem::path dir;
        SnapshotData data;
    };

    void run();
    void prune(const std::filesystem::path& dir);

    Options opt_;
    mutable std::mutex mu_;
    std::condition_variable cv_pop_;
    std::condition_variable cv_idle_;
    std::deque<Item> q_;
    bool busy_ = false;
    bool stopping_ = false;
    std::thread worker_;
    std::atomic<std::uint64_t> written_{0};
    std::atomic<std::uint64_t> failed_{0};
    std::atomic<std::uint64_t> dropped_{0};
    std::atomic<std::uint64_t> pruned_{0};
};

}   // namespace oly::session
