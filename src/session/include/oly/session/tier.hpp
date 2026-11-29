// OLY · session —— P23 持久性层级（docs/14 §3 M2-2 核心 / M2-4 完整层）。
// 判定表：批 tier = 批内最弱层级。叙事/控制/审计/人工事实 = Durable（收口 fsync）；
// 归因/观测面（decision.prepared / decision.recorded / autonomy.silent）= Shadow
// （落页缓存不收口）——崩溃最多丢尾部观测面，叙事与审计不丢。
//
// 完整层（M2-4）：shadow 保留窗（逻辑 GC）。
//   语义：shadow 事件只在「durable 前沿之后 span 个 seq」内可读；更早的视为已剪除。
//   理由：日志是接链的（prev_hash 链），段内物理删除会断链；物理回收需要"段前缀裁剪
//   / stream base"标记（随压缩面 P05 落地）。在此之前，读端按窗口剪除即可保证
//   explain/审计"窗口外不编造"——不返回、不猜测，只标记 shadow_pruned。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace oly::session {

// 判定表（类型 → 是否观测面）。新增观测面事件类型必须在此登记，
// 否则会被当作 Durable 收口 fsync（语义变强不危险，但丢掉了"可丢失"的承诺）。
//
// P05（M2-4）与提案 P23 表格的一处**有意偏离**：`board.compact.*` 归 Durable 而非 shadow。
// 理由：压缩事件是 surface replace 的唯一凭据——summary 丢了，重放就把原文又"还"
// 回视图，而线上早已按压缩视图产出过消息（回放分叉，P05 的 effective_view 承诺当场失效）。
// 压缩本身是低频运维动作（一次一条），不构成事件预算压力；可丢弃的观测面
// （prepared/attempt/silent）仍按原表。
inline constexpr bool is_shadow_type(const std::string_view type) noexcept {
    return type == "decision.prepared" || type == "decision.recorded" ||
           type == "autonomy.silent";
}

// shadow 保留窗：锚 = durable 前沿（最近一条非 shadow 事实的 seq）。
// 位点 < prune_before 的 shadow 视为已剪除；窗口内照常可读。
struct ShadowWindow {
    uint64_t span = 4096;   // 保留窗跨度（seq；0 = 前沿之前的 shadow 一律剪除）

    constexpr uint64_t prune_before(const uint64_t durable_head) const noexcept {
        return durable_head > span ? durable_head - span : 0;
    }
    constexpr bool pruned(const uint64_t seq, const uint64_t durable_head) const noexcept {
        return seq < prune_before(durable_head);
    }
};

}   // namespace oly::session
