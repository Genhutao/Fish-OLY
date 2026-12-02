// OLY · tool —— 工具执行面（P15/P17 执行器换型点；docs/16 §7 ToolHost 生产 attach）。
//
// 为什么是"纯函数 + 注册表"：工具闸已把可入队调用收窄成可判定集合，执行器只负责
// 把 (name, args_json) 变成确定性结果文本。IO 型工具（HTTP/文件）不该在会话 loop
// 里跑，实现方应把往返做成异步（走 gateway/专用 IO 线程），本接口只约定输入输出的
// 纯值语义——compute 池可以安全 offload，同输入同输出可重放。
//
// fail-closed 纪律：未注册工具 / 沙箱拒绝 → 显式 error，绝不执行也不伪造结果。
#pragma once

#include "oly/sandbox/sandbox.hpp"
#include "oly/tool/tool_gate.hpp"

#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace oly::tool {

struct ExecOutcome {
    bool ok = false;
    std::string text;      // 成功结果（回填 tool.result 事件）
    std::string code;      // 失败码（sandbox:unavailable / tool:unknown / tool:bad-args …）
};

// 执行函数：确定性、无 IO 阻塞（IO 由实现方异步化后再喂结果）。
using ExecFn = std::function<ExecOutcome(const ToolCall&, const sandbox::Policy&)>;

class ToolRegistry {
public:
    // 同 (name,version) 覆盖声明。返回 false = 名字/版本非法。
    bool add(ToolDecl decl, ExecFn fn);

    // 查找（精确 name + version）。空 = 未注册。
    const ExecFn* find(const ToolDecl& decl) const noexcept;
    const std::unordered_map<std::string, ExecFn>& functions() const noexcept { return fns_; }

private:
    std::unordered_map<std::string, ExecFn> fns_;   // key = name + "@" + version
    static std::string key_of(const ToolDecl& d);
};

// 强制点：在 registry 执行前逐调用过 sandbox::Gate。
// backend 空 / 不可用 → SANDBOX_UNAVAILABLE fail-closed（绝不裸跑）。
class ToolExecutor {
public:
    ToolExecutor(ToolRegistry& registry, sandbox::Gate& gate);

    // 纯函数：只读 registry/gate 与入参；可在计算线程执行。
    // session_id = 会话流标识（策略三级来源的键）；now_ms = 强制点位点。
    ExecOutcome run(const ToolCall& call, std::string_view session_id, uint64_t now_ms,
                    const std::shared_ptr<sandbox::Backend>& backend) const;

private:
    ToolRegistry& registry_;
    sandbox::Gate& gate_;
};

}   // namespace oly::tool
