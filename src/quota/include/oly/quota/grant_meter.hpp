// OLY · quota —— 授予额计量口（M3 商业 / 订阅档位 ↔ quota.granted）。
//
// Ledger 是全局两层桶；GrantMeter 是**按主体授予**的第二道账：
// 订阅树给每个席位一份 quota.granted，网关在 Ledger 预留成功之后再向它预留，
// 任一处耗尽即拒；结算/释放两处同进同退，否则在途预留会永久悬挂。
//
// 契约刻意只收 64 位键（domain::ulid_key 的派生值），不引入 domain 依赖——
// quota 是下层模块，网关只认键；"键对应的席位"由实现方（billing）自己的
// 映射表负责，且必须在授予时检测 64 位键碰撞，绝不静默把两个主体并成一个。
#pragma once

#include <cstdint>

namespace oly::quota {

struct GrantVerdict {
    enum class Code : uint8_t { Bypass, Ok, Exhausted };
    Code code = Code::Bypass;   // Bypass = 该主体没有订阅授予（不额外设闸）
    uint64_t granted = 0;       // 实际预留量；仅 Ok 时 > 0
};

class GrantMeter {
public:
    virtual ~GrantMeter() = default;
    virtual GrantVerdict reserve(uint64_t principal_key, uint64_t want) = 0;
    virtual void settle(uint64_t principal_key, uint64_t reserved, uint64_t actual) = 0;
    virtual void release(uint64_t principal_key, uint64_t want) = 0;
};

}   // namespace oly::quota
