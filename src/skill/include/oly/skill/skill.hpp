// OLY · skill —— 技能目录分层与调用策略（P17，docs/14 §3 M2-7；
// 提案 12 §5 / dsh skills Provider 注册表）。
//
// 问题：技能来源（内置 / 世界包 / 角色包 / 会话临时 / MCP）没有统一目录模型：
// 发现失败怎么办、部分结果能不能信、同名技能听谁的、模型能看到什么。
//
// 设计落点：
//   · SkillProvider{list,get} 按层挂载；**遮蔽序 = 越贴近会话越近**：
//     SessionTemp > RolePack > WorldPack > Mcp > Builtin（MCP 作为外部扩展
//     覆盖内置、让位于工程内容包）。同名技能按层胜出；同层多 provider
//     按 rank 决胜（rank 大者胜，0 为默认）。
//   · 每技能带 model_invocable / user_invocable 双开关。
//   · **目录快照带 complete 标记**：refresh() 遇 provider 失败（超时/错误）
//     返回"可用候选但 complete=false"，**不缓存**——不完整目录绝不冒充
//     完整目录（半份答案比没有答案危险）。缓存只在全 provider 成功时更新。
//   · **面向模型只暴露 name+description+when_to_use**：model_view 过滤
//     model_invocable=false、ToolRestriction 名单（P02 联动），并剥掉一切
//     来源路径/层名（无路径泄露——模型不需要知道技能从哪来）。
//   · 用户面 user_view 保留 source_layer（审计与 UI 展示需要）。
//   · get(name) 按遮蔽序逐层找，发现失败（目录不完整）显式报错不猜。
//
// 线程契约：目录属一个 loop（同 OlyContext 约定），串行访问零锁。
#pragma once

#include "oly/core/result.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace oly::skill {

// 层遮蔽序：数值大 = 越近会话 = 遮蔽优先级高
enum class Layer : uint8_t {
    Builtin = 1,      // 引擎内置
    Mcp = 2,          // MCP 外部扩展（覆盖内置、让位于工程包）
    WorldPack = 3,    // 世界包
    RolePack = 4,     // 角色包
    SessionTemp = 5,  // 会话临时
};
const char* layer_name(Layer l);

struct Skill {
    std::string name;
    std::string description;
    std::string when_to_use;
    bool model_invocable = true;
    bool user_invocable = true;
    Layer layer = Layer::Builtin;    // 决胜后保留来源层（用户面/审计；模型面剥除）
    std::string provider_id;         // 来源 provider 标识（同上，模型面剥除）
    int rank = 0;                    // 同层内决胜键（大者胜）
};

// 抽象 provider：宿主实现（内置表 / 包目录 / MCP 客户端）。list 返回该层
// 当前可用技能全集；失败（超时/错误）返回错误——目录层负责"可用候选但不缓存"。
class SkillProvider {
public:
    virtual ~SkillProvider() = default;
    virtual Result<std::vector<Skill>> list() = 0;
    virtual Result<Skill> get(std::string_view name) = 0;
};

// 目录快照：complete=false 时 visible 只是"可用候选"，不是完整目录。
struct Snapshot {
    bool complete = false;
    std::vector<Skill> visible;      // 按层决胜后的可见集（name 升序稳定）
};

// 静态表 provider：部署清单（OLY_SKILLS_FILE）/ 内置表这类"已知全集"的来源。
// 与包目录/MCP 的区别是**没有发现动作**：list 恒成功且恒定，因此目录快照必然
// complete——不会因为一次网络抖动让整个工具面退避。
// 空表也是合法输入（部署未配置技能 ≠ 目录不完整）。
class StaticProvider final : public SkillProvider {
public:
    explicit StaticProvider(std::vector<Skill> skills) : skills_(std::move(skills)) {}

    Result<std::vector<Skill>> list() override;
    Result<Skill> get(std::string_view name) override;

private:
    std::vector<Skill> skills_;
};

class Catalog {
public:
    // 挂 provider：同层可多个（rank 决胜）；layer/rank 决定遮蔽关系。
    void attach(Layer layer, int rank, std::string provider_id,
                std::shared_ptr<SkillProvider> provider);

    // 发现：全部 provider 成功 → 生成完整快照并更新缓存，complete=true；
    // 任一失败 → 返回健康 provider 的候选合并视图，complete=false，缓存不动。
    Snapshot refresh();

    // 上次完整快照（从未完整过 → complete=false，visible 空）
    const Snapshot& cached() const noexcept { return cached_; }

    // 取技能：以缓存为准（模型调用路径不打 provider）；缓存不完整时显式失败
    Result<Skill> get(std::string_view name) const;

    // 面向模型视图：只留 name+description+when_to_use；过滤 model_invocable=false
    // 与 restricted_tools（P02 ToolRestriction 名单）。
    static std::vector<Skill> model_view(const Snapshot& snap,
                                         const std::set<std::string>& restricted_tools = {});

    // 用户面视图：user_invocable=false 剔除，保留 layer（审计/UI 需要）
    static std::vector<Skill> user_view(const Snapshot& snap);

    std::size_t provider_count() const noexcept { return providers_.size(); }

private:
    struct Slot {
        Layer layer = Layer::Builtin;
        int rank = 0;
        std::string provider_id;
        std::shared_ptr<SkillProvider> provider;
    };
    // 遮蔽序：layer 降序（近层优先），同层 rank 降序，稳定序保持 provider_id
    static bool slot_precedes(const Slot& a, const Slot& b);

    std::vector<Slot> providers_;    // attach 顺序追加；refresh 前排序使用
    Snapshot cached_;
};

}   // namespace oly::skill
