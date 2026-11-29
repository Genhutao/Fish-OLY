// OLY · exec —— 会话路由表（01 §1/§9）：session → loop 分片映射。
// E3.4 RCU 家族（docs/14 §2，B9）：M2-3 前为 shared_mutex 保护；现改为
//   · 写侧：COW——持写锁复制新表、改绑后原子发布（仅世界创建/迁移时触碰）
//   · 读侧：原子快照无锁查找（loop_of/size 均为读热路径）
// 迁移协议本体（快照+重放）在会话运行时（05 §6）；此处只维护映射的原子切换。
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stddef.h>
#include <unordered_map>

namespace oly::exec {

class SessionRouter {
public:
    // 绑定（会话创建时）；重复绑定返回 false
    bool bind(uint64_t session_key, std::size_t loop_index);

    // 查询（会话 loop 之外的路由场景；热路径走各 loop 本地缓存，此处为强读）
    std::optional<std::size_t> loop_of(uint64_t session_key) const;

    // 迁移：原子改绑，返回旧 loop（无绑定 → nullopt）
    std::optional<std::size_t> rebind(uint64_t session_key, std::size_t new_loop);

    // 解绑（会话归档/墓碑）；返回原 loop（无绑定 → nullopt）
    std::optional<std::size_t> unbind(uint64_t session_key);

    std::size_t size() const;

private:
    using Table = std::unordered_map<uint64_t, std::size_t>;

    // 取写侧副本（调用方须持 write_mu_）
    std::shared_ptr<Table> mutable_copy() const;

    mutable std::mutex write_mu_;                              // 仅 bind/rebind/unbind
    std::atomic<std::shared_ptr<const Table>> view_{};          // 读侧原子快照
};

}   // namespace oly::exec
