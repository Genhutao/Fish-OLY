#include "oly/domain/permissions.hpp"

#include <utility>

namespace oly::domain {
namespace {

// 角色等级：数值小者权限高（Owner=1 < Admin=2 < Member=3）
int rank(SessionRole r) noexcept { return static_cast<int>(r); }

// 会话角色下限（Session / SessionAccess 同形：均暴露 member()）
template <typename Sess>
Decision require_member(const Sess& s, PrincipalId actor, SessionRole min_role) {
    const Member* m = s.member(actor);
    if (m == nullptr) return Decision::deny("not a member");
    if (rank(m->role) > rank(min_role)) return Decision::deny("insufficient session role");
    return Decision::ok();
}

// 三源合一（02 §6）对"注册表 / 身份快照"共用：① 所有权链超集（I4）
// ② 会话角色层级 ③ 显式授权边（M1 接入 grants）
// Sess 鸭子类型：Session（注册表直查）与 SessionAccess（快照内授权视图）同形——
// 均暴露 owner 与 member(PrincipalId)。
template <typename Src, typename Sess>
Decision check_impl(const Src& src, const Sess& s, const Action action, const PrincipalId actor,
                    const PrincipalId target, const SessionRole new_role) {
    // 所有权链超集（I4）：链上主体绕过会话层级检查（仍是对象的最终控制人）
    const bool chain = in_ownership_chain(src, actor, s.owner);

    switch (action) {
        case Action::SendMessage:
        case Action::ToolInvoke:   // P15/P17：声明闸与工具宿主在会话层收窄实际可调用集
        case Action::ReadSession:
            if (chain) return Decision::ok();
            if (s.member(actor) == nullptr) return Decision::deny("not a member");
            return Decision::ok();

        case Action::AddMember: {
            if (!chain) {
                if (const auto d = require_member(s, actor, SessionRole::Admin); !d.allow) return d;
            }
            if (!can_interact(src, actor, target)) return Decision::deny("target not visible to inviter");
            return Decision::ok();
        }

        case Action::RemoveMember: {
            if (!chain) {
                if (const auto d = require_member(s, actor, SessionRole::Admin); !d.allow) return d;
            }
            const Member* m = s.member(target);
            if (m == nullptr) return Decision::deny("target not a member");
            if (m->role == SessionRole::Owner) return Decision::deny("cannot remove owner (transfer first)");
            return Decision::ok();
        }

        case Action::SetRole: {
            if (!chain) {
                if (const auto d = require_member(s, actor, SessionRole::Owner); !d.allow) return d;
            }
            const Member* m = s.member(target);
            if (m == nullptr) return Decision::deny("target not a member");
            if (m->role == SessionRole::Owner && new_role != SessionRole::Owner) {
                return Decision::deny("cannot demote owner (transfer first)");
            }
            return Decision::ok();
        }

        case Action::TransferSession: {
            if (!chain && s.member(actor) != nullptr &&
                s.member(actor)->role != SessionRole::Owner) {
                return Decision::deny("only owner can transfer");
            }
            if (src.principal(target) == nullptr) return Decision::deny("target principal not found");
            return Decision::ok();
        }

        case Action::DirectorControl:
            if (!chain) {
                if (const auto d = require_member(s, actor, SessionRole::Admin); !d.allow) return d;
            }
            return Decision::ok();

        case Action::ClockControl:
            // P32 ②：变速作用域可能是 world / principal_attributed（会牵动同 Canon 的
            // 他人会话与归属主体）→ 一律 Admin+ 审批；纯 session 作用域由调用方
            // 先按 DirectorControl 放行（Owner/Admin 均可），不重复收窄。
            if (!chain) {
                if (const auto d = require_member(s, actor, SessionRole::Admin); !d.allow) return d;
            }
            return Decision::ok();

        case Action::ConfigSet:
        case Action::RecallMessage:
            if (!chain) {
                if (const auto d = require_member(s, actor, SessionRole::Admin); !d.allow) return d;
            }
            return Decision::ok();

        case Action::Rollback:
            if (!chain && s.owner != actor) return Decision::deny("rollback is owner-only");
            return Decision::ok();

        case Action::CompactBoard:
            // 压缩替换模型可见历史（原文仍在日志里可审计），与回滚同权：Owner。
            if (!chain && s.owner != actor) return Decision::deny("compact is owner-only");
            return Decision::ok();

        case Action::ReviewMemory:
            // 记忆审阅改的是"角色记得什么"（覆盖层 = 人工劳动，重建后仍复效）。
            // 与压缩/回滚同权：Owner。记忆是长期事实的派生，误改影响跨会话，
            // 不能下放给 Admin（Admin 管当下会话，不管角色的长期记忆）。
            if (!chain && s.owner != actor) return Decision::deny("memory review is owner-only");
            return Decision::ok();

        case Action::EditCard: {
            // 卡片所有权链从**属主**起算（target 是卡片实体，不是权限来源）；
            // 角色自改的显式授权边随 M1 grants 接入（02 §6 ③）
            const Principal* card = src.principal(target);
            if (card == nullptr) return Decision::deny("card owner not found");
            if (in_ownership_chain(src, actor, card->owner)) return Decision::ok();
            return Decision::deny("outside card ownership chain");
        }
    }
    return Decision::deny("unknown action");
}

}   // namespace

Decision check(const DomainRegistry& reg, const Action action, const SessionId session,
               const PrincipalId actor, const PrincipalId target, const SessionRole new_role) {
    const Session* s = reg.session(session);
    if (s == nullptr) return Decision::deny("session not found");
    return check_impl(reg, *s, action, actor, target, new_role);
}

Decision check(const IdentitySnapshot& identity, const Session& session, const Action action,
               const PrincipalId actor, const PrincipalId target, const SessionRole new_role) {
    return check_impl(identity, session, action, actor, target, new_role);
}

Decision check(const IdentitySnapshot& identity, const SessionAccess& session, const Action action,
               const PrincipalId actor, const PrincipalId target, const SessionRole new_role) {
    return check_impl(identity, session, action, actor, target, new_role);
}

}   // namespace oly::domain
