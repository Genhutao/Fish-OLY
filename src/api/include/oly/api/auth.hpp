// OLY · api —— 鉴权（10 §1/§4.1）：Bearer token → 用户主体绑定。
// M0 形态 = 静态 token 表（进程内注册；服务端引导期签发）；OAuth/密码外接随 M1。
//
// E3.4 RCU 家族（docs/04-engineering.md，B9）：token 表属基础设施读模型，读侧是每请求热路径。
//   · 写侧：COW——持写锁复制一份新表、插入后原子发布（签发低频，拷贝成本可忽略）
//   · 读侧：原子快照 + 透明比较查找——零锁、零临时字符串分配
#pragma once

#include "oly/core/id.hpp"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace oly::api {

// "Authorization: Bearer <token>" 提取
inline std::optional<std::string_view> bearer_of(std::string_view header) {
    constexpr std::string_view kScheme = "Bearer ";
    if (header.size() <= kScheme.size() || header.starts_with(kScheme) == false) {
        return std::nullopt;
    }
    return header.substr(kScheme.size());
}

class Auth {
public:
    void register_token(std::string token, PrincipalId principal) {
        const std::scoped_lock lk(write_mu_);
        auto cur = view_.load(std::memory_order_acquire);
        auto next = cur != nullptr ? std::make_shared<Table>(*cur) : std::make_shared<Table>();
        next->insert_or_assign(std::move(token), principal);
        view_.store(std::move(next), std::memory_order_release);
    }

    std::optional<PrincipalId> resolve(std::string_view token) const {
        const auto cur = view_.load(std::memory_order_acquire);
        if (cur == nullptr) return std::nullopt;
        const auto it = cur->find(token);   // 透明比较：string_view 直查，无分配
        return it == cur->end() ? std::nullopt : std::optional{it->second};
    }

private:
    // std::map + std::less<>：异构查找（避免每请求构造临时 std::string）
    using Table = std::map<std::string, PrincipalId, std::less<>>;
    std::mutex write_mu_;   // 仅签发路径（COW 串行化）
    std::atomic<std::shared_ptr<const Table>> view_{};
};

}   // namespace oly::api
