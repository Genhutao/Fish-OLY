// OLY · session —— 角色驱动态（P2 派生量）。
//
// 为什么单独成文件：它同时被快照协议（物化）与驱动接口（导出/回灌）引用，
// 而两者都不该为了一个 4 字段 POD 互相拉入对方的依赖（快照不该拉 gateway/asio，
// 驱动不该拉快照格式）。
//
// 语义：这些数**只承载数值，不承载原因**。它们是跨重启唯一无法从事实流重算的量
// ——每拍 +0.05、发言 -0.2 这类累加，事实流里没有"每拍"这一维（纯静默拍不落事实，
// 非 Social 拍不推进），所以只能随快照物化（docs/04-engineering.md）。
#pragma once

#include <cstdint>

namespace oly::session {

struct ScoringState {
    float energy = 1.0f;        // 精力（成本项；同时进提示板 state 槽，影响模型输入）
    float streak = 0.0f;        // 连续发言（成本斜率）
    std::uint32_t cooldown = 0; // 硬冷却（拍）
    float activity_ema = 0.0f;  // 活跃度 EMA（τ 校准）

    friend bool operator==(const ScoringState&, const ScoringState&) = default;
};

}   // namespace oly::session
