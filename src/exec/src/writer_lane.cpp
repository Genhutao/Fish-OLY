#include "oly/exec/writer_lane.hpp"

#include <cstdint>

namespace oly::exec {
namespace {

// store 指针 → lane：**不用裸指针取模**（对齐使低位恒 0，2 的幂会把所有 store
// 压到同一 lane）。先右移消对齐、再乘黄金比混合，保证散开且对同一指针稳定。
std::size_t mix_ptr(const void* p) noexcept {
    auto v = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(p));
    v >>= 4;
    v ^= v >> 33;
    v *= 0xff51afd7ed558ccdULL;
    v ^= v >> 33;
    return static_cast<std::size_t>(v);
}

}   // namespace

WriterPool::WriterPool(Options opt) {
    const std::size_t n = opt.lanes == 0 ? 4 : opt.lanes;
    lanes_.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        lanes_.push_back(std::make_unique<WriterLane>(opt.lane));
    }
}

WriterPool::~WriterPool() { shutdown(); }

std::size_t WriterPool::lane_of(const logdb::SegmentStore* store) const noexcept {
    return mix_ptr(store) % lanes_.size();
}

bool WriterPool::try_submit(WriteBatch b) {
    const auto* store = b.store;
    return lanes_[lane_of(store)]->try_submit(std::move(b));
}

void WriterPool::wait_idle() {
    for (auto& lane : lanes_) lane->wait_idle();
}

void WriterPool::shutdown() noexcept {
    for (auto& lane : lanes_) lane->shutdown();
}

WriterPool::Stats WriterPool::stats() const noexcept {
    Stats out;
    for (const auto& lane : lanes_) {
        const auto s = lane->stats();
        out.groups += s.groups;
        out.batches += s.batches;
        out.syncs += s.syncs;
        out.overflows += lane->overflows();
    }
    return out;
}

WriterLane& default_writer_lane() {
    // 故意泄漏（log 基建同型）：进程退出期 writer 线不 join，退出路径安全
    static WriterLane* lane = new WriterLane(WriterLane::Options{});
    return *lane;
}

}   // namespace oly::exec
