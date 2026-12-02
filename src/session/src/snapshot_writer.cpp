#include "oly/session/snapshot_writer.hpp"

#include <algorithm>
#include <charconv>
#include <string>
#include <utility>
#include <vector>

namespace oly::session {
namespace {

// "snap-{seq:016}.bin" → seq；不匹配返回 0（与 snapshot.cpp 的命名约定一致）。
uint64_t snap_seq_of(const std::filesystem::path& p) {
    const auto stem = p.stem().string();
    uint64_t v = 0;
    if (stem.size() == 21 && stem.starts_with("snap-")) {
        std::from_chars(stem.data() + 5, stem.data() + 21, v);
    }
    return v;
}

}   // namespace

SnapshotWriter::SnapshotWriter(const Options opt) : opt_(opt) {
    worker_ = std::thread([this] { run(); });
}

SnapshotWriter::~SnapshotWriter() { shutdown(); }

bool SnapshotWriter::try_post(std::filesystem::path dir, SnapshotData data) {
    {
        std::lock_guard lk(mu_);
        if (stopping_) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // 队列满：丢弃**最旧**的一份（seq 更小的那份已被新的取代）。
        // 快照没有审计语义，丢旧不丢新是唯一正确的取舍。
        while (q_.size() >= opt_.capacity) {
            q_.pop_front();
            dropped_.fetch_add(1, std::memory_order_relaxed);
        }
        q_.push_back(Item{std::move(dir), std::move(data)});
    }
    cv_pop_.notify_one();
    return true;
}

void SnapshotWriter::wait_idle() {
    std::unique_lock lk(mu_);
    cv_idle_.wait(lk, [&] { return q_.empty() && !busy_; });
}

void SnapshotWriter::shutdown() noexcept {
    {
        std::lock_guard lk(mu_);
        if (stopping_) return;
        stopping_ = true;
        q_.clear();   // 停机不追写积压：已发布的事实链才是权威，快照可重建
    }
    cv_pop_.notify_all();
    cv_idle_.notify_all();
    if (worker_.joinable()) worker_.join();
}

std::size_t SnapshotWriter::queued() const noexcept {
    std::lock_guard lk(mu_);
    return q_.size();
}

void SnapshotWriter::run() {
    for (;;) {
        Item item;
        {
            std::unique_lock lk(mu_);
            cv_pop_.wait(lk, [&] { return stopping_ || !q_.empty(); });
            if (stopping_) return;
            item = std::move(q_.front());
            q_.pop_front();
            busy_ = true;
        }

        if (const auto r = write_snapshot(item.dir, item.data); !r) {
            failed_.fetch_add(1, std::memory_order_relaxed);
        } else {
            written_.fetch_add(1, std::memory_order_relaxed);
            prune(item.dir);
        }

        {
            std::lock_guard lk(mu_);
            busy_ = false;
        }
        cv_idle_.notify_all();
    }
}

// 保留最近 keep 份：枚举 → 按 seq 降序 → 删尾部。枚举失败静默（清理是尽力项，
// 失败最多多占磁盘，绝不能让写盘路径报错）。
void SnapshotWriter::prune(const std::filesystem::path& dir) {
    if (opt_.keep == 0) return;
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) return;
        if (!entry.is_regular_file()) continue;
        const auto name = entry.path().filename().string();
        if (entry.path().extension() != ".bin") continue;
        if (!name.starts_with("snap-")) continue;
        files.push_back(entry.path());
    }
    if (files.size() <= opt_.keep) return;
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        return snap_seq_of(a) > snap_seq_of(b);
    });
    std::uint64_t removed = 0;
    for (std::size_t i = opt_.keep; i < files.size(); ++i) {
        std::error_code rec;
        if (std::filesystem::remove(files[i], rec)) ++removed;
    }
    if (removed != 0) pruned_.fetch_add(removed, std::memory_order_relaxed);
}

}   // namespace oly::session
