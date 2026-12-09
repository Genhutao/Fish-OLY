#include "oly/exec/rcu_key_set.hpp"

namespace oly::exec {

bool RcuKeySet::insert(const uint64_t key) {
    auto& bucket = buckets_[bucket_of(key)];
    auto cur = bucket.view.load(std::memory_order_acquire);
    for (;;) {
        const auto pos = std::lower_bound(cur->begin(), cur->end(), key);
        if (pos != cur->end() && *pos == key) return false;   // 已存在：不发布新快照
        auto next = std::make_shared<Keys>(*cur);
        next->insert(next->begin() + (pos - cur->begin()), key);
        std::shared_ptr<const Keys> desired = std::move(next);
        if (bucket.view.compare_exchange_weak(cur, std::move(desired), std::memory_order_release,
                                              std::memory_order_acquire)) {
            return true;
        }
        // 失败：cur 已被刷新为该桶的最新快照，重试
    }
}

bool RcuKeySet::erase(const uint64_t key) {
    auto& bucket = buckets_[bucket_of(key)];
    auto cur = bucket.view.load(std::memory_order_acquire);
    for (;;) {
        const auto pos = std::lower_bound(cur->begin(), cur->end(), key);
        if (pos == cur->end() || *pos != key) return false;
        auto next = std::make_shared<Keys>(*cur);
        next->erase(next->begin() + (pos - cur->begin()));
        std::shared_ptr<const Keys> desired = std::move(next);
        if (bucket.view.compare_exchange_weak(cur, std::move(desired), std::memory_order_release,
                                              std::memory_order_acquire)) {
            return true;
        }
    }
}

}   // namespace oly::exec
