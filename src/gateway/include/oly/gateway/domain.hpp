// OLY · gateway —— 网关独立分片域（07 §1）：全部模型流量唯一入口的托管壳。
// M0 = 域拆分就位：独立 loop 池 + Gateway 实例生命周期；调用通路仍是同步
// submit/pump（决策驱动 M0 形态）。M1 泵协程化：co_await submit/reply、
// 流式聚合、预留-结算、饱和度广播。
#pragma once

#include "oly/exec/loop_pool.hpp"
#include "oly/gateway/gateway.hpp"

#include <boost/asio/post.hpp>

#include <memory>
#include <string>
#include <vector>
#include <stddef.h>
#include <utility>

namespace oly::gateway {

class Domain {
public:
    Domain(Domain&&) noexcept = default;
    ~Domain() { stop(); }  // Quiesce the owner before destroying gateways/cancelling provider slots.

    struct Deps {
        std::size_t loop_count = 1;   // 07 §8：分片数按目标世界数线性扩展
        // C1 配额册（外部持有）：网关是配额册的**唯一写侧**（预留-结算-释放）。
        // nullptr = 旁路（既有行为不变）。所有分片共用同一册——配额是全局资源。
        quota::Ledger* ledger = nullptr;
        // M3 商业：订阅授予计量口（外部持有；空 = 旁路）。多分片共用同一口，
        // 由 billing 服务自己的原子槽串行，网关不额外建锁/线程。
        quota::GrantMeter* grant_meter = nullptr;
    };

    static Result<Domain> create(LLMProvider& provider, const Gateway::Caps caps,
                                 const Deps deps = {}) {
        if (deps.loop_count == 0) return unexpected(err("gateway:config", "loop_count must be >= 1"));
        auto pool = exec::LoopPool::create(deps.loop_count);
        if (!pool) return unexpected(pool.error());
        // 每 loop 一个 Gateway 实例（07 §1：领域状态绑分片，单写者域）。
        // 必须按 loop 数建实例并各自发布快照，否则多 loop 只是假的水平扩展。
        std::vector<std::unique_ptr<Gateway>> gws;
        gws.reserve(deps.loop_count);
        for (std::size_t i = 0; i < deps.loop_count; ++i) {
            gws.push_back(std::make_unique<Gateway>(provider, caps, deps.ledger, nullptr,
                                                    deps.grant_meter));
        }
        return Domain(std::move(pool.value()), std::move(gws));
    }

    // 单实例访问（loop_count == 1 的兼容面；多实例请用 gateway_at/key 路由）
    Gateway& gateway() noexcept { return *gateways_.front(); }
    exec::LoopPool& pool() noexcept { return pool_; }
    std::size_t shards() const noexcept { return gateways_.size(); }

    // 按分片键取 Gateway（会话/角色 key 决定归属 loop，与 Shard 同一取模纪律）
    Gateway& gateway_at(const std::size_t index) noexcept {
        return *gateways_[index % gateways_.size()];
    }
    Gateway& gateway_for(const uint64_t key) noexcept {
        return gateway_at(static_cast<std::size_t>(key));
    }

    // 编译快照按每个网关 loop 发布（单写者域纪律）——
    // 调用方线程只投递，不触碰网关状态机；快照不可变，读侧任意时刻一致。
    // 多实例时必须广播到全部 loop，否则非 0 号分片继续用旧配置。
    void publish_compiled(std::shared_ptr<const CompiledConfig> cfg) {
        for (std::size_t i = 0; i < gateways_.size(); ++i) {
            auto* gw = gateways_[i].get();
            boost::asio::post(pool_.at(i), [gw, cfg]() { gw->apply_compiled(cfg); });
        }
    }

    void start() { pool_.start(); }
    void stop() noexcept { pool_.stop(); }

private:
    Domain(exec::LoopPool&& pool, std::vector<std::unique_ptr<Gateway>> gateways)
        : pool_(std::move(pool)), gateways_(std::move(gateways)) {}

    exec::LoopPool pool_;
    std::vector<std::unique_ptr<Gateway>> gateways_;
};

}   // namespace oly::gateway
