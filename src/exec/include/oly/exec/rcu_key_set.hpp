// OLY · exec —— RCU 关键集合（membership 读面）。
//
// 用途：回答"某个 key 在不在这一片"这类**读多写少**的问题。典型场景是会话驻留
// 判定（每次投递/读面查询都要问，而写只发生在创建/摘除/迁移）。
//
// 为什么不是 unordered_set + 读写锁：
//   · 读侧是热路径，锁会把并发变成排队；unordered_set 的拷贝成本也高。
//   · COW + 原子快照让读侧零锁零竞争，写侧的整表拷贝由低频写入吸收。
//
// 分桶：常驻上限从数百提到数万时，整表 COW 的写入放大是 O(N)（批量插入是
// O(N²)：100k 常驻时一次插入复制 ~800KB，累计约 40GB）。这里固定 128 桶，
// 每次写只复制一个桶（100k/128 ≈ 780 项 ≈ 6KB），读侧仍是单桶无锁二分。
//
// 写侧**允许多线程**：迁移窗口里源 loop 置位、目标 loop 清除。每桶 CAS 重试
// 保证不丢更新；不同桶的写互不阻塞。单写者场景（如单个 Shard 的驻留集合）
// 同样正确，只是少一次比较。
//
// 纪律：读侧返回的是**快照的判定**，不是"调用后依然成立"的保证——写侧随时可能
// 发布新快照。调用方需要稳定判定时应把判定结果用于单次决策，而不是缓存指针。
// size() 是各桶快照之和，并发写期间允许是混合视图；串行写后为精确值。
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <stddef.h>
#include <vector>

namespace oly::exec {

class RcuKeySet {
public:
    RcuKeySet() = default;
    RcuKeySet(const RcuKeySet&) = delete;
    RcuKeySet& operator=(const RcuKeySet&) = delete;

    bool contains(uint64_t key) const noexcept {
        const auto& bucket = buckets_[bucket_of(key)];
        const auto snap = bucket.view.load(std::memory_order_acquire);
        return std::binary_search(snap->begin(), snap->end(), key);
    }

    std::size_t size() const noexcept {
        std::size_t total = 0;
        for (const auto& bucket : buckets_) {
            total += bucket.view.load(std::memory_order_acquire)->size();
        }
        return total;
    }

    // 返回是否真的改变了集合（重复插入 / 删除不存在 → false，不发布新快照）
    bool insert(uint64_t key);
    bool erase(uint64_t key);

private:
    using Keys = std::vector<uint64_t>;   // 每桶恒有序，二分查找

    static constexpr std::size_t kBucketBits = 7;
    static constexpr std::size_t kBucketCount = std::size_t{1} << kBucketBits;
    static_assert(kBucketCount > 1);

    struct Bucket {
        std::atomic<std::shared_ptr<const Keys>> view{std::make_shared<const Keys>()};
    };

    // 乘法散列取高位：对顺序 key 与已散列的 id_key 都能均匀落桶。
    static std::size_t bucket_of(const uint64_t key) noexcept {
        constexpr uint64_t kGolden = 0x9E3779B97F4A7C15ull;
        return static_cast<std::size_t>((key * kGolden) >> (64 - kBucketBits));
    }

    std::array<Bucket, kBucketCount> buckets_{};
};

}   // namespace oly::exec
