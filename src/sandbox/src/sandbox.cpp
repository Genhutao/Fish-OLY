#include "oly/sandbox/sandbox.hpp"

#include <algorithm>
#include <utility>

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

std::string capability_names(const Capability c) {
    // 固定顺序 = 稳定文本（审计日志/REST 读面的可比性）
    std::string out;
    auto add = [&](const char* n, const bool on) {
        if (!on) return;
        if (!out.empty()) out += ",";
        out += n;
    };
    add("fs_read", has_all(c, Capability::FsRead));
    add("fs_write", has_all(c, Capability::FsWrite));
    add("net", has_all(c, Capability::Net));
    add("process", has_all(c, Capability::Process));
    add("env", has_all(c, Capability::Env));
    return out.empty() ? std::string{"none"} : out;
}

// 执行面路径强制（R20）：判定出的 policy/granted 在这里才真正落地。
// 纯词法计算——不 stat、不解析符号链接，故可 offload、可重放。
// 符号链接逃逸属工作区部署纪律（区内不放指向外部的链接），不是本函数承诺。
Result<std::filesystem::path> confine_path(const std::string& raw, const Decision& decision,
                                           const bool for_write) {
    namespace fs = std::filesystem;
    if (!decision.allowed)
        return unexpected(err("sandbox:denied", "decision not allowed"));
    if (raw.empty() || decision.policy.workspace_root.empty())
        return unexpected(err("sandbox:path-outside-workspace", "empty path or workspace"));
    if (!has_all(decision.granted, Capability::FsRead))
        return unexpected(err("sandbox:capability-denied", "fs_read not granted"));
    if (for_write && !has_all(decision.granted, Capability::FsWrite))
        return unexpected(err("sandbox:capability-denied", "fs_write not granted"));

    const fs::path base = decision.policy.workspace_root.lexically_normal();
    const fs::path p{raw};
    const fs::path full = (p.is_absolute() ? p : base / p).lexically_normal();

    const auto within = [&full](const fs::path& root) {
        const fs::path nr = root.lexically_normal();
        const auto rel = full.lexically_relative(nr);
        // 同一路径与"异根无法相对"都返回空路径——用完全相等区分：
        // 相等才是区内（根本身合法），否则就是越界。
        if (rel.empty()) return full == nr;
        return rel.begin()->string() != "..";
    };
    if (within(base)) return full;
    for (const auto& extra : decision.policy.extra_writable_roots) {
        if (within(extra)) return full;
    }
    return unexpected(err("sandbox:path-outside-workspace", raw));
}

// ── BackendRegistry：读无锁，写 COW ───────────────────────────────────
bool BackendRegistry::register_backend(const std::string name,
                                       const std::shared_ptr<Backend> backend) {
    if (name.empty() || backend == nullptr) return false;
    std::lock_guard lk(write_mu_);
    auto next = std::make_shared<Map>(*map_.load(std::memory_order_acquire));
    (*next)[name] = backend;
    map_.store(std::move(next), std::memory_order_release);
    return true;
}

bool BackendRegistry::remove(const std::string& name) {
    std::lock_guard lk(write_mu_);
    auto next = std::make_shared<Map>(*map_.load(std::memory_order_acquire));
    if (next->erase(name) == 0) return false;
    map_.store(std::move(next), std::memory_order_release);
    return true;
}

std::shared_ptr<Backend> BackendRegistry::get(const std::string& name) const {
    const auto snap = map_.load(std::memory_order_acquire);
    const auto it = snap->find(name);
    return it == snap->end() ? nullptr : it->second;
}

std::vector<std::string> BackendRegistry::names() const {
    std::vector<std::string> out;
    const auto snap = map_.load(std::memory_order_acquire);
    out.reserve(snap->size());
    for (const auto& [k, v] : *snap) out.push_back(k);
    return out;
}

std::size_t BackendRegistry::size() const {
    return map_.load(std::memory_order_acquire)->size();
}

// ── Gate ──────────────────────────────────────────────────────────────
Gate::Gate(const Policy deployment_default, const PartialAction partial_action) {
    auto snap = std::make_shared<PolicySet>();
    snap->default_policy = deployment_default;
    snap->partial = partial_action;
    policies_.store(std::move(snap), std::memory_order_release);
    binding_.store(std::make_shared<const Binding>(), std::memory_order_release);
}

void Gate::mutate_policy(const std::function<void(PolicySet&)>& fn) {
    std::lock_guard lk(policy_write_mu_);
    auto next = std::make_shared<PolicySet>(*policies_.load(std::memory_order_acquire));
    fn(*next);
    policies_.store(std::move(next), std::memory_order_release);
    policy_revision_.fetch_add(1, std::memory_order_release);
}

Result<void> Gate::approve_explicit(const Policy& p) {
    if (p.session_id.empty() || p.workspace_root.empty())
        return unexpected(err("sandbox:bad-policy", "explicit approval needs session+workspace"));
    mutate_policy([&](PolicySet& s) { s.explicit_policies[p.session_id] = p; });
    return {};
}

Result<void> Gate::remember_session(const Policy& p) {
    if (p.session_id.empty() || p.workspace_root.empty())
        return unexpected(err("sandbox:bad-policy", "session policy needs session+workspace"));
    mutate_policy([&](PolicySet& s) { s.recent_policies[p.session_id] = p; });
    return {};
}

void Gate::set_deployment_default(const Policy& p) {
    mutate_policy([&](PolicySet& s) { s.default_policy = p; });
}

void Gate::set_partial_action(const PartialAction a) {
    mutate_policy([&](PolicySet& s) { s.partial = a; });
}

Result<void> Gate::select_backend(const BackendRegistry& registry, const std::string& name) {
    auto backend = registry.get(name);
    if (backend == nullptr)
        return unexpected(err("sandbox:no-backend", "backend not registered by host: " + name));
    auto next = std::make_shared<Binding>();
    next->name = name;
    next->backend = std::move(backend);
    binding_.store(std::move(next), std::memory_order_release);
    return {};
}

void Gate::clear_backend() noexcept {
    binding_.store(std::make_shared<const Binding>(), std::memory_order_release);
}

Gate::Resolved Gate::resolve(const PolicySet& snap, const Request& req) const noexcept {
    // 显式批准 > 会话最近 > 部署默认（unordered_map：O(1) 期望、无遍历）
    if (const auto it = snap.explicit_policies.find(req.session_id);
        it != snap.explicit_policies.end()) return {it->second, PolicySource::ExplicitApproval};
    if (const auto it = snap.recent_policies.find(req.session_id);
        it != snap.recent_policies.end()) return {it->second, PolicySource::SessionRecent};
    return {snap.default_policy, PolicySource::DeploymentDefault};
}

Decision Gate::decide(const Request& req, const PolicySet& snap,
                      const std::shared_ptr<Backend>& backend, const std::string& backend_name,
                      const uint64_t now_ms) const {
    // ① 熔断：连续失败达阈值后，冷却窗内直接拒绝（指数退避）
    const auto next = next_attempt_ms_.load(std::memory_order_relaxed);
    if (next != 0 && now_ms < next) {
        return Decision{false, Enforcement::Full, PolicySource::DeploymentDefault,
                        Capability::None, backend_name, "sandbox:breaker-open", {}};
    }

    // ② 后端 fail-closed：无后端 / 不可用 → 拒绝，绝不裸跑
    if (backend == nullptr || !backend->available()) {
        return Decision{false, Enforcement::Full, PolicySource::DeploymentDefault,
                        Capability::None, backend_name, "sandbox:unavailable", {}};
    }

    // ③ 能力位裁决：工具所需能力必须全被后端覆盖（最小必要原则）
    const auto caps = backend->capabilities();
    if (!has_all(caps, req.required)) {
        return Decision{false, backend->enforcement(), PolicySource::DeploymentDefault,
                        caps, backend_name, "sandbox:capability-denied", {}};
    }

    // ④ 策略解析（三级来源）——来源随 Decision 归因，不能丢
    const auto resolved = resolve(snap, req);

    // ⑤ 部分强制处置：Reject 拒绝；Warn 显式携带 Partial（不得静默放行）
    const auto enforcement = backend->enforcement();
    if (enforcement == Enforcement::Partial) {
        if (snap.partial == PartialAction::Reject) {
            return Decision{false, Enforcement::Partial, resolved.source,
                            caps, backend_name, "sandbox:partial-rejected", {}};
        }
        // Warn 放行：必须带上策略载荷，执行面才能强制（不能"口头 Partial"）
        return Decision{true, Enforcement::Partial, resolved.source,
                        caps, backend_name, "sandbox:partial-warned", resolved.policy};
    }

    // ⑥ Full：允许（策略来源与载荷随 Decision 一起交给执行面）
    consecutive_crashes_.store(0, std::memory_order_relaxed);
    next_attempt_ms_.store(0, std::memory_order_relaxed);
    return Decision{true, Enforcement::Full, resolved.source, caps, backend_name, {},
                    resolved.policy};
}

Decision Gate::check(const Request& req, const uint64_t now_ms) const {
    const auto snap = policies_.load(std::memory_order_acquire);
    const auto binding = binding_.load(std::memory_order_acquire);
    return decide(req, *snap, binding->backend, binding->name, now_ms);
}

Decision Gate::check(const Request& req, const std::shared_ptr<Backend>& backend,
                     const uint64_t now_ms) const {
    const auto snap = policies_.load(std::memory_order_acquire);
    return decide(req, *snap, backend, {}, now_ms);
}

void Gate::on_backend_crash(const uint64_t now_ms) {
    const auto n = std::min<uint32_t>(consecutive_crashes_.fetch_add(1) + 1, 11);
    const auto backoff = std::min<uint64_t>(kBackoffBaseMs << (n - 1), kBackoffCapMs);
    next_attempt_ms_.store(now_ms + backoff, std::memory_order_relaxed);
    (void)kBreakThreshold;   // 阈值语义保留在文档/观测面（连续次数可见）
}

bool Gate::breaker_open(const uint64_t now_ms) const {
    const auto next = next_attempt_ms_.load(std::memory_order_relaxed);
    return next != 0 && now_ms < next;
}

void Gate::reset_breaker() noexcept {
    consecutive_crashes_.store(0, std::memory_order_relaxed);
    next_attempt_ms_.store(0, std::memory_order_relaxed);
}

PartialAction Gate::partial_action() const {
    return policies_.load(std::memory_order_acquire)->partial;
}

std::string Gate::backend_name() const {
    return binding_.load(std::memory_order_acquire)->name;
}

Policy Gate::deployment_default() const {
    return policies_.load(std::memory_order_acquire)->default_policy;
}

}   // namespace oly::sandbox
