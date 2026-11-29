#include "oly/sandbox/sandbox.hpp"

#include <algorithm>

namespace oly::sandbox {

const char* enforcement_name(const Enforcement e) {
    switch (e) {
        case Enforcement::Full: return "full";
        case Enforcement::Partial: return "partial";
    }
    return "unknown";
}

const char* partial_action_name(const PartialAction a) {
    switch (a) {
        case PartialAction::Reject: return "reject";
        case PartialAction::Warn: return "warn";
    }
    return "unknown";
}

const char* policy_source_name(const PolicySource s) {
    switch (s) {
        case PolicySource::ExplicitApproval: return "explicit";
        case PolicySource::SessionRecent: return "session-recent";
        case PolicySource::DeploymentDefault: return "deployment-default";
    }
    return "unknown";
}

Gate::Gate(Policy deployment_default, const PartialAction partial_action)
    : default_(std::move(deployment_default)), partial_action_(partial_action) {}

Result<void> Gate::approve_explicit(const Policy& p) {
    if (p.session_id.empty())
        return unexpected(err("sandbox:bad-policy", "显式批准缺 session_id"));
    if (p.workspace_root.empty())
        return unexpected(err("sandbox:bad-policy", "显式批准缺 workspace_root"));
    explicit_[p.session_id] = p;
    return {};
}

Result<void> Gate::remember_session(const Policy& p) {
    if (p.session_id.empty())
        return unexpected(err("sandbox:bad-policy", "会话策略缺 session_id"));
    if (p.workspace_root.empty())
        return unexpected(err("sandbox:bad-policy", "会话策略缺 workspace_root"));
    recent_[p.session_id] = p;
    return {};
}

Result<Gate::Resolved> Gate::resolve(const Request& req) const {
    // 显式批准 > 会话最近 > 部署默认
    if (const auto it = explicit_.find(req.session_id); it != explicit_.end())
        return Resolved{it->second, PolicySource::ExplicitApproval};
    if (const auto it = recent_.find(req.session_id); it != recent_.end())
        return Resolved{it->second, PolicySource::SessionRecent};
    return Resolved{default_, PolicySource::DeploymentDefault};
}

Decision Gate::check(const Request& req, const std::shared_ptr<Backend>& backend,
                     const uint64_t now_ms) {
    // ① 熔断：连续失败达到阈值后，冷却窗内直接拒绝（指数退避）
    if (breaker_open(now_ms))
        return Decision{false, Enforcement::Full, PolicySource::DeploymentDefault,
                        "sandbox:breaker-open"};

    // ② 后端 fail-closed：无后端 / 后端不可用 → 拒绝，绝不裸跑
    if (backend == nullptr || !backend->available())
        return Decision{false, Enforcement::Full, PolicySource::DeploymentDefault,
                        "sandbox:unavailable"};

    // ③ 策略解析（三级来源）
    auto r = resolve(req);
    if (!r)
        return Decision{false, Enforcement::Full, PolicySource::DeploymentDefault,
                        "sandbox:bad-policy"};

    // ④ 部分强制处置：Reject 拒绝；Warn 显式携带 Partial（不得静默放行）
    if (backend->enforcement() == Enforcement::Partial) {
        if (partial_action_ == PartialAction::Reject)
            return Decision{false, Enforcement::Partial, r->source, "sandbox:partial-rejected"};
        return Decision{true, Enforcement::Partial, r->source, "sandbox:partial-warned"};
    }

    // ⑤ Full：允许（策略来源随 Decision 归因）
    consecutive_crashes_ = 0;       // 半开成功即闭合
    next_attempt_ms_ = 0;
    return Decision{true, Enforcement::Full, r->source, {}};
}

void Gate::on_backend_crash(const uint64_t now_ms) {
    ++consecutive_crashes_;
    // 第 n 次连续崩溃 → 退避 100·2^(n-1)，上界 30s
    const std::uint32_t n = std::min<std::uint32_t>(consecutive_crashes_, 11);
    const std::uint64_t backoff = std::min<std::uint64_t>(
        kBackoffBaseMs << (n - 1), kBackoffCapMs);
    next_attempt_ms_ = now_ms + backoff;
}

bool Gate::breaker_open(const uint64_t now_ms) const {
    return next_attempt_ms_ != 0 && now_ms < next_attempt_ms_;
}

void Gate::reset_breaker() noexcept {
    consecutive_crashes_ = 0;
    next_attempt_ms_ = 0;
}

}   // namespace oly::sandbox
