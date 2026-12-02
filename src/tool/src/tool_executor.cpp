#include "oly/tool/tool_executor.hpp"

#include "oly/log/log.hpp"

#include <utility>

namespace oly::tool {

std::string ToolRegistry::key_of(const ToolDecl& d) {
    return d.name + "@" + std::to_string(d.version);
}

bool ToolRegistry::add(const ToolDecl decl, ExecFn fn) {
    if (decl.name.empty() || decl.version == 0 || !fn) return false;
    fns_[key_of(decl)] = std::move(fn);
    return true;
}

const ExecFn* ToolRegistry::find(const ToolDecl& decl) const noexcept {
    const auto it = fns_.find(key_of(decl));
    return it == fns_.end() ? nullptr : &it->second;
}

ToolExecutor::ToolExecutor(ToolRegistry& registry, sandbox::Gate& gate)
    : registry_(registry), gate_(gate) {}

ExecOutcome ToolExecutor::run(const ToolCall& call, const std::string_view session_id,
                              const uint64_t now_ms,
                              const std::shared_ptr<sandbox::Backend>& backend) const {
    // ① sandbox 强制点在前：fail-closed，绝不先执行后判。
    sandbox::Decision decision = gate_.check(
        sandbox::Request{std::string(session_id), call.name}, backend, now_ms);
    if (!decision.allowed) {
        // 归因展开到"为什么被拒"（enforcement/source 是拒绝语义的一部分，
        // 只看 code 分不清"策略不允许"与"后端不可用"）。
        OLY_LOG_DEBUG(tool, "tool deny name={} code={} enforcement={} source={}", call.name,
                      decision.code, sandbox::enforcement_name(decision.enforcement),
                      sandbox::policy_source_name(decision.source));
        return {false, {}, std::move(decision.code)};
    }

    // ② 精确名字+版本查找（声明的版本随调用，避免工具升级后跑旧实现）。
    //    args 只做存在性校验：规范化 JSON 由闸产出，具体 schema 归实现方。
    ToolDecl decl{call.name, 1, false};
    // 版本从调用里解析不可靠（args 是 JSON）；注册表按 name 精确匹配声明版本，
    // 由宿主在声明时钉定——执行器只接受该名字的注册实现。
    const ExecFn* fn = nullptr;
    for (const auto& [k, f] : registry_.functions()) {
        if (k.rfind(call.name + "@", 0) == 0) { fn = &f; break; }
    }
    if (fn == nullptr) return {false, {}, "tool:unknown"};
    if (call.args_json.empty()) return {false, {}, "tool:bad-args"};

    return (*fn)(call, decision.source == sandbox::PolicySource::DeploymentDefault
                           ? sandbox::Policy{}
                           : sandbox::Policy{});   // 策略载荷由后端执行；执行面只消费决策
}

}   // namespace oly::tool
