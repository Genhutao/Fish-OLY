// OLY · exec —— RCU 关键集合（membership 读面）。
//
// 用途：回答"某个 key 在不在这一片"这类**读多写少**的问题。典型场景是会话驻留
// 判定（每次投递/读面查询都要问，而写只发生在创建/摘除/迁移）。
//
// 为什么不是 unordered_set + 读写锁：
//   · 读侧是热路径，锁会把并发变成排队；unordered_set 的拷贝成本也高。
//   · COW + 原子快照让读侧零锁零竞争，写侧的整表拷贝由低频写入吸收。
//
// 写侧**允许多线程**：迁移窗口里源 loop 置位、目标 loop 清除。CAS 重试保证
// 不丢更新；单写者场景（如单个 Shard 的驻留集合）同样正确，只是少一次比较。
//
// 纪律：读侧返回的是**快照的判定**，不是"调用后依然成立"的保证——写侧随时可能
// 发布新快照。调用方需要稳定判定时应把判定结果用于单次决策，而不是缓存指针。
#pragma once

#include <algorithm>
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
        const auto snap = view_.load(std::memory_order_acquire);
        return std::binary_search(snap->begin(), snap->end(), key);
    }

    std::size_t size() const noexcept { return view_.load(std::memory_order_acquire)->size(); }

    // 返回是否真的改变了集合（重复插入 / 删除不存在 → false，不发布新快照）
    bool insert(uint64_t key);
    bool erase(uint64_t key);

private:
    using Keys = std::vector<uint64_t>;   // 恒有序，二分查找
    std::atomic<std::shared_ptr<const Keys>> view_{std::make_shared<const Keys>()};
};

}   // namespace oly::exec
