#include "oly/tool/tool_executor.hpp"

#include "oly/log/log.hpp"

#include <algorithm>
#include <utility>

namespace oly::tool {

std::string ToolRegistry::key_of(const ToolDecl& d) {
    return d.name + "@" + std::to_string(d.version);
}

bool ToolRegistry::add(ToolDecl decl, ExecFn fn) {
    if (decl.name.empty() || decl.version == 0 || !fn) return false;
    // key 必须先算：`m[key] = Entry{std::move(decl), …}` 里右侧先求值，
    // 等轮到 key_of 时 decl 已被移空（所有工具都落到 "@1" 同一个键上）。
    std::string key = key_of(decl);
    entries_[std::move(key)] = Entry{std::move(decl), std::move(fn)};
    return true;
}

const ToolRegistry::Entry* ToolRegistry::find(const std::string_view name) const noexcept {
    // 同名多版本：取最高版本（确定性——与注册顺序无关）。
    // 不用 "name@" 前缀哈希再遍历：unordered_map 遍历序不稳定，会按插入顺序抖动。
    const Entry* best = nullptr;
    const std::string prefix = std::string(name) + "@";
    for (const auto& [k, e] : entries_) {
        if (k.size() <= prefix.size() || k.compare(0, prefix.size(), prefix) != 0) continue;
        if (best == nullptr || e.decl.version > best->decl.version) best = &e;
    }
    return best;
}

std::vector<ToolDecl> ToolRegistry::decls() const {
    std::vector<ToolDecl> out;
    out.reserve(entries_.size());
    for (const auto& [k, e] : entries_) out.push_back(e.decl);
    std::sort(out.begin(), out.end(), [](const ToolDecl& a, const ToolDecl& b) {
        if (a.name != b.name) return a.name < b.name;
        return a.version < b.version;
    });
    return out;
}

ToolExecutor::ToolExecutor(ToolRegistry& registry, sandbox::Gate& gate)
    : registry_(registry), gate_(gate) {}

ExecOutcome ToolExecutor::run(const ToolCall& call, const std::string_view session_id,
                              const uint64_t now_ms,
                              const std::shared_ptr<sandbox::Backend>& backend) const {
    // ① 先查声明：未注册工具连隔离形态都不知道，任何"先执行后判"都无意义。
    const auto* entry = registry_.find(call.name);
    if (entry == nullptr) return {false, {}, "tool:unknown"};

    // 强制点判定随上下文下传：判定不再是"放行/拒绝"一位，
    // granted + policy 必须在执行面落地（confine_path），否则就是安全剧场。
    sandbox::Decision decision;

    // ② 外部工具：sandbox 强制点在前，fail-closed，绝不先执行后判。
    if (entry->decl.isolation == Isolation::External) {
        decision = gate_.check(
            sandbox::Request{std::string(session_id), call.name, entry->decl.required_caps},
            backend, now_ms);
        if (!decision.allowed) {
            // 归因展开到"为什么被拒"（enforcement/source 是拒绝语义的一部分，
            // 只看 code 分不清"策略不允许"与"后端不可用"）。
            OLY_LOG_DEBUG(tool, "tool deny name={} code={} enforcement={} source={}",
                          call.name, decision.code,
                          sandbox::enforcement_name(decision.enforcement),
                          sandbox::policy_source_name(decision.source));
            return {false, {}, std::move(decision.code)};
        }
    } else {
        // InProcess 纯函数：代码注册点已承诺无系统调用面，跳过门但显式标记
        // "允许 + 零能力"，避免执行面误把它当有文件系统权限的工具。
        decision.allowed = true;
    }

    // ③ 参数面只做存在性校验：规范化 JSON 由闸产出，具体 schema 归实现方。
    if (call.args_json.empty()) return {false, {}, "tool:bad-args"};

    const ExecContext ctx{std::string(session_id), now_ms, std::move(decision)};
    return entry->fn(call, ctx);
}

}   // namespace oly::tool
