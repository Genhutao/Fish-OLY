#include "oly/session/admission.hpp"

namespace oly::session {

std::string_view stage_name(const StageId id) noexcept {
    switch (id) {
        case StageId::Idempotency: return "idempotency";
        case StageId::Permission: return "permission";
        case StageId::QuotaLease: return "quota_lease";
        case StageId::Envelope: return "envelope";
        case StageId::SocialGuard: return "social_guard";
        case StageId::SkillGrant: return "skill_grant";
        case StageId::Apply: return "apply";
        case StageId::Count: break;
    }
    return "unknown";
}

bool AdmissionPipeline::add(const StageId id, StageFn fn) {
    const auto idx = static_cast<std::size_t>(id);
    if (idx >= kStageCount) return false;
    // 固定顺序是结构性的：乱序注册让"哪个闸在前"变成装配方的自由，等于没有顺序
    if (id != next_expected_) return false;
    if (present_.test(idx)) return false;   // 重复注册 = 装配错误
    stages_[idx] = std::move(fn);
    present_.set(idx);
    next_expected_ = static_cast<StageId>(idx + 1);
    return true;
}

bool AdmissionPipeline::run(AdmissionCtx& ctx) {
    trail_.clear();
    ctx.denied = false;
    ctx.denied_at = StageId::Count;
    ctx.denial_reason.clear();
    for (std::size_t i = 0; i < kStageCount; ++i) {
        const auto id = static_cast<StageId>(i);
        if (!present_.test(i) || !stages_[i]) {
            // 缺阶段 → 整条拒绝（fail-closed）：宁可拒绝一切，也不"少一道闸"放行
            ctx.denied = true;
            ctx.denied_at = id;
            ctx.denial_reason = "admission:missing_stage";
            return false;
        }
        trail_.push_back(id);
        if (!stages_[i](ctx)) {
            // 只有首个失败阶段写 denial：下游拒绝不得覆盖上游归因
            if (!ctx.denied) {
                ctx.denied = true;
                ctx.denied_at = id;
                ctx.denial_reason = "stage_denied";
            }
            return false;
        }
    }
    return true;
}

}   // namespace oly::session
