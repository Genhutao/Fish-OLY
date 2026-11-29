// OLY · seam —— 可逆注册与能力 seam（P02，docs/14 §3 M2-6；提案 12 §8 +
// dsh Service/Provider/Consumer + effect() 逆 disposer + Scope.dispose）。
//
// 问题：三个扩展点（工具 / 钩子 / LLM 适配）没有注册生命周期——卸载、热更时
// 谁撤销什么、按什么顺序撤销，未定义。本模块给一个统一 seam：
//
//   · OlyContext{tools,hooks,llms}：每 loop / 分片一份，单 loop 串行访问，零锁。
//     跨 loop 唯一合法动作是把撤销任务投递回 owner loop（见下）。
//   · Scope 树（global → parent → self）：注册项带 scope_key，读取按链合并。
//     tools/llms 近层遮蔽同名；钩子不遮蔽——同名钩子沿链全跑
//     （global 的观察者必须能看到子域事件，遮蔽会让顶层可观测性失明）。
//   · restrict 只过滤继承项：scope S 的 restrict 让 T 停止从 S 向下继承；
//     S 自己注册的 T 不受影响（先过滤继承、再叠本层）。scope 不能"卸载
//     自己的东西"、更近层重新注册即可覆盖上层 restrict。
//   · Registration = RAII 撤销令牌：析构按注册逆序撤销；幂等（撤销按条目
//     地址核对，重放撤销/二次析构均无副作用）。
//   · 跨 loop 撤销：非 owner 线程析构时，撤销链打包成 move-only 任务投递回
//     原 loop 执行（绝不跨 loop 摸共享状态）。
//   · install() 事务：插件级批量注册，任一失败整体回滚——失败插件不影响兄弟。
//   · 分发三通道（提案 12 §8）：observe（观察，只通知）/ waterfall（可改写、
//     可短路策略）/ serial（导演停止点，stop 即停链）。
//
// 裁剪（提案原文）：不采纳的是"无版本、无 drain 的任意代码替换"，不是热重载
// 本身。进程内代码更新只允许经 P22 制品热重载发布；本 seam 只管注册表条目
// 的生命周期，不管代码装载。
#pragma once

#include "oly/core/result.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace oly::seam {

// ── 钩子 ────────────────────────────────────────────────────────────────

// 三类分发通道：observe 观察者（结果只记录不阻断）；waterfall 策略链
// （逐钩子改写值，任一钩子可短路）；serial 串行链（导演停止点，stop 停链）。
enum class HookKind : uint8_t { Observe = 1, Waterfall = 2, Serial = 3 };
const char* hook_kind_name(HookKind k);

struct HookOutcome {
    bool modified = false;   // waterfall：改写了 value
    bool stop = false;       // waterfall：短路；serial：停止后续钩子
    std::string value;
};

using HookFn = std::function<HookOutcome(std::string_view)>;

struct HookEntry {
    std::string name;
    HookKind kind = HookKind::Observe;
    HookFn fn;
};

struct ToolEntry {
    std::string name;
    std::string description;
    bool model_invocable = true;   // 模型可调用（P17 目录联动）
    bool user_invocable = true;    // 用户可调用
};

struct LlmEntry {
    std::string name;
    std::string model;
};

// ── Scope 树 ────────────────────────────────────────────────────────────

// 作用域节点：key 只是标识；注册项归 Registration 管，节点归 OlyContext 管。
class Scope {
public:
    // 仅由 OlyContext 在自己的 deque 内构造（allocator 就地构造需要公开入口；
    // 外部拿不到节点，等于事实私有）。
    Scope(std::string key, const Scope* parent, const void* owner);

    const std::string& key() const noexcept { return key_; }
    const Scope* parent() const noexcept { return parent_; }
    // 链：root → self（合并顺序）
    std::vector<const Scope*> chain() const;

private:
    friend class OlyContext;

    std::string key_;
    const Scope* parent_;
    const void* owner_;   // 所属 OlyContext（跨 context 注册拒绝）

    std::map<std::string, ToolEntry> tools_;
    std::map<std::string, LlmEntry> llms_;
    std::map<std::pair<std::string, uint8_t>, HookEntry> hooks_;   // (name, kind)
    std::map<std::string, const ToolEntry*> restricted_;           // restrict 令牌（按条目地址幂等撤销）
};

// ── 撤销任务（move-only）───────────────────────────────────────────────

// 跨 loop 撤销的最小投递单位。宿主（exec 层）把 post 注入 OlyContext；
// 撤销链打包成 unique_ptr 投回原 loop，任务只在那条 loop 上执行。
struct UndoTask {
    virtual ~UndoTask() = default;
    virtual void run() = 0;
};

using PostFn = std::function<void(std::unique_ptr<UndoTask>)>;

// ── Registration：RAII 撤销令牌 ─────────────────────────────────────────

class Registration {
public:
    Registration() = default;
    ~Registration();
    Registration(Registration&& other) noexcept;
    Registration& operator=(Registration&& other) noexcept;
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;

    // 放弃所有权（条目保留，不撤销）。宿主托管会话级生命周期时用。
    void detach() noexcept;

    // 待撤销操作数（观测面：0 = 已撤销/未挂载）
    std::size_t pending_undos() const noexcept;

private:
    friend class OlyContext;
    struct UndoList final : UndoTask {
        std::vector<std::function<void()>> ops;   // 注册顺序；执行取逆序
        void run() override;
    };

    void arm(PostFn post, std::thread::id owner);
    void add_undo(std::function<void()> fn);   // 注册过程中按序累积
    void release();                            // 逆序幂等撤销（内联或投递回 owner loop）

    std::unique_ptr<UndoList> undo_;
    PostFn post_;
    std::thread::id owner_;
    bool armed_ = false;
};

// ── OlyContext ──────────────────────────────────────────────────────────

// 每份 OlyContext 绑定创建它的线程（owner loop）。单 loop 串行访问，零锁。
// 跨 loop 撤销经 post 投回 owner；post 为空时退化为内联执行（单线程宿主/测试）。
class OlyContext {
public:
    explicit OlyContext(PostFn post = nullptr);

    OlyContext(const OlyContext&) = delete;
    OlyContext& operator=(const OlyContext&) = delete;

    Scope& root() noexcept { return scopes_.front(); }   // global

    // 建子作用域（key 在同一父下唯一）。返回指针，失败（key 重复）为 null。
    Result<Scope*> make_scope(const Scope& parent, std::string key);

    // ── 注册（RAII；重复名/空名拒绝）───────────────────────────────────
    Result<Registration> register_tool(Scope& s, ToolEntry entry);
    Result<Registration> register_hook(Scope& s, HookEntry entry);
    Result<Registration> register_llm(Scope& s, LlmEntry entry);
    // restrict：让 tool_name 停止从本 scope 向下继承（见头注释语义）
    Result<Registration> restrict_tool(Scope& s, std::string tool_name);

    // ── 插件安装（事务）：spec 中任一条目注册失败 → 整体回滚 ──────────
    struct PluginSpec {
        std::vector<ToolEntry> tools;
        std::vector<HookEntry> hooks;
        std::vector<LlmEntry> llms;
    };
    Result<Registration> install(Scope& s, PluginSpec spec);

    // ── 解析（global→parent→self 合并）─────────────────────────────────
    std::vector<ToolEntry> resolve_tools(const Scope& s) const;
    std::optional<ToolEntry> find_tool(const Scope& s, std::string_view name) const;
    std::vector<LlmEntry> resolve_llms(const Scope& s) const;

    // ── 分发（三通道；钩子按链 root→leaf 全跑）─────────────────────────
    void dispatch_observe(const Scope& s, std::string_view name, std::string_view event) const;
    // 值沿链改写；stop 短路（短路返回当前值，非错误）
    Result<std::string> dispatch_waterfall(const Scope& s, std::string_view name, std::string value) const;
    // 导演停止点：返回 true = 有钩子要求停止（链被截断）
    bool dispatch_serial(const Scope& s, std::string_view name, std::string_view event) const;

    // ── 观测面 ──────────────────────────────────────────────────────────
    std::size_t live_entries() const;   // 存活注册条目总数（tools+hooks+llms+restrict）

private:
    Result<void> do_register_tool(Scope& s, ToolEntry entry, Registration& reg);
    Result<void> do_register_hook(Scope& s, HookEntry entry, Registration& reg);
    Result<void> do_register_llm(Scope& s, LlmEntry entry, Registration& reg);
    Result<void> do_restrict(Scope& s, std::string tool_name, Registration& reg);
    static Result<void> check_scope(const Scope& s, const void* self);

    PostFn post_;
    std::thread::id owner_;
    std::deque<Scope> scopes_;   // 节点稳定地址（注册回调用裸指针指层内条目）
};

}   // namespace oly::seam
