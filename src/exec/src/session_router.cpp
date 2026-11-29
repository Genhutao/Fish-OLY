#include "oly/exec/session_router.hpp"

#include <mutex>
#include <utility>

namespace oly::exec {

std::shared_ptr<SessionRouter::Table> SessionRouter::mutable_copy() const {
    // 前置：调用方持 write_mu_
    const auto cur = view_.load(std::memory_order_acquire);
    return cur != nullptr ? std::make_shared<Table>(*cur) : std::make_shared<Table>();
}

bool SessionRouter::bind(const uint64_t session_key, const std::size_t loop_index) {
    const std::scoped_lock lock(write_mu_);
    auto next = mutable_copy();
    if (!next->emplace(session_key, loop_index).second) return false;
    view_.store(std::move(next), std::memory_order_release);
    return true;
}

std::optional<std::size_t> SessionRouter::loop_of(const uint64_t session_key) const {
    const auto cur = view_.load(std::memory_order_acquire);
    if (cur == nullptr) return std::nullopt;
    if (const auto it = cur->find(session_key); it != cur->end()) return it->second;
    return std::nullopt;
}

std::optional<std::size_t> SessionRouter::rebind(const uint64_t session_key,
                                                 const std::size_t new_loop) {
    const std::scoped_lock lock(write_mu_);
    auto next = mutable_copy();
    const auto it = next->find(session_key);
    if (it == next->end()) return std::nullopt;
    const auto old = it->second;
    it->second = new_loop;
    view_.store(std::move(next), std::memory_order_release);
    return old;
}

std::optional<std::size_t> SessionRouter::unbind(const uint64_t session_key) {
    const std::scoped_lock lock(write_mu_);
    auto next = mutable_copy();
    const auto it = next->find(session_key);
    if (it == next->end()) return std::nullopt;
    const auto old = it->second;
    next->erase(it);
    view_.store(std::move(next), std::memory_order_release);
    return old;
}

std::size_t SessionRouter::size() const {
    const auto cur = view_.load(std::memory_order_acquire);
    return cur == nullptr ? 0 : cur->size();
}

}   // namespace oly::exec
