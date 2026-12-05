// OLY · tool/builtin_tools —— 内置工具集（生产默认工具面）。
//
// 为什么需要它：ToolHost / ToolGate / ToolExecutor 都已就位，但**生产进程一个工具都
// 没注册**——模型拿到的声明集为空，工具能力在部署形态下等于不存在（docs/04-engineering.md
// "ToolHost 生产 attach 为 0"）。这里给出一组**确定性纯函数**工具作为默认面：
//
//   · text.echo  —— 回显（最小连通性验证：模型能发起并拿到结果）
//   · world.clock —— 返回当前拍位点（喂"现在"而不读墙钟，重放同一拍得同一值）
//   · tool.list  —— 列出本轮可用工具名（模型自省，避免猜名字）
//
// 三条纪律：
//   ① 全部 `Isolation::InProcess`：只做内存计算，无文件/网络/进程系统调用面。
//      这是**代码注册点**才能做的声明——部署清单永远无法声明 InProcess（见
//      tool_gate.hpp），所以"清单里写错一个字段就关掉沙箱"不可能发生。
//   ② 全部 `pure_readonly`：可进 P27 缓存，且不产生世界状态副作用。
//   ③ 结果文本是纯函数输出：同 (args, ctx) 必得同结果，可重放、可 offload。
#pragma once

#include "oly/tool/tool_executor.hpp"
#include "oly/tool/tool_gate.hpp"

#include <vector>

namespace oly::tool {

// 注册内置工具到 registry（幂等：重复调用覆盖同名同版本实现）。
// 返回实际注册成功的声明列表（供 ToolHost::declare 直接使用）。
std::vector<ToolDecl> register_builtin_tools(ToolRegistry& registry);

}   // namespace oly::tool
