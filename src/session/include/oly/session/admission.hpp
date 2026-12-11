// OLY · session —— 准入管线对象化（docs/02-runtime.md）
//
// 问题：04 §5 的准入是"顺序检查列表"。M1 之后还要加包络钳制、社交保护限、技能速率、
//   插件权限……继续堆 if 分支会变成不可测的一坨：没人说得清"哪个拒绝先发生"，
//   也没法断言"每个阶段最多拒绝一次"。
//
// 形态：固定阶段 + 每请求配置快照。
//   Idempotency → Permission → QuotaLease → Envelope → Apply
//   · 顺序是**结构性的**（add 必须按 StageId 递增，乱序直接注册失败；
//     run 缺阶段 = 整条管线拒绝，不会"少一道闸"悄悄放行）；
//   · 阶段返回 false = 短路，且只有**第一个**失败阶段能写 denial（下游拒绝
//     不会覆盖上游归因，也不会产生第二条 denial）；
//   · 每请求带一份 config::ContentId 快照（入队时解析一次）——同一条命令的
//     所有阶段看到同一份配置，不会"权限按旧配置、包络按新配置"。
//
// 未实现的闸**不占位**：曾为 SocialGuard（社交保护限）与 SkillGrant（技能速率/授权）
// 各注册一个恒 true 的阶段，好让 complete() 要求装配方逐项决定。代价是 explain 的
// trail 会显示"已检查社交保护限"——而那里没有策略、没有载荷、也不会拒绝任何命令。
// 那就是安全剧场：读面承诺了执行面不存在的东西。现在删除，接入策略时新增阶段并同步
// 文档矩阵；complete() 的 fail-closed 语义不变（缺任一已声明阶段仍整条拒绝）。
#pragma once

#include "oly/core/id.hpp"

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace oly::session {

enum class StageId : uint8_t {
    Idempotency = 0,   // 恰一次（04 §5）：入队已过滤，阶段处只做事实核对
    Permission,        // 三源合一权限（02 §6）
    QuotaLease,        // 会话级配额租约（P28；网关硬墙之外的早退）
    Envelope,          // 包络钳制（08 §2：配置面的越界在此变 denial）
    Apply,             // 应用命令（唯一产生事实的阶段）
    Count,
};
constexpr std::size_t kStageCount = static_cast<std::size_t>(StageId::Count);

std::string_view stage_name(StageId id) noexcept;

struct AdmissionCtx {
    // 每请求配置快照：入队时解析一次，全程只读（同一条命令不见两份配置）
    ContentId config_id{};
    StageId denied_at = StageId::Count;   // 首个拒绝阶段（Count = 未拒绝）
    std::string denial_reason;
    bool denied = false;
    uint64_t applied = 0;                 // Apply 阶段产出（受理的事实数）
    // 应用阶段的内部错误（IO/锚不一致等）：不是 denial，必须上抛给调用方，
    // 不能伪装成"命令被拒绝"——两者对上游的语义完全不同（一个可重试，一个不可）。
    std::string fatal_code;
    std::string fatal_message;
};

using StageFn = std::function<bool(AdmissionCtx&)>;

class AdmissionPipeline {
public:
    // 注册：必须严格按 StageId 递增顺序调用（乱序/重复 → false，不改管线状态）
    bool add(StageId id, StageFn fn);

    // 执行：顺序跑；任一阶段返回 false 或缺失 → 短路并填 denied_at（仅一次）
    bool run(AdmissionCtx& ctx);

    // 本次 run 实际经过的阶段（测试断言"每阶段恰一次"、explain 归因）
    const std::vector<StageId>& trail() const noexcept { return trail_; }

    // 七阶段齐备（装配完成）；缺任一阶段时 run 一律拒绝（fail-closed）
    bool complete() const noexcept { return present_.count() == kStageCount; }

private:
    std::array<StageFn, kStageCount> stages_{};
    std::bitset<kStageCount> present_{};
    StageId next_expected_ = StageId::Idempotency;
    std::vector<StageId> trail_;
};

}   // namespace oly::session
