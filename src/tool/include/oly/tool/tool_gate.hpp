// OLY · tool —— 工具调用三道闸口（P15）与只读结果缓存（P27）
//   docs/14 §3 M2-5；提案 §4.3 P15 / §4.3 P27。
//
// 为什么要有闸：模型在散文里"演示"调用语法、把同一调用刷三遍、调用一个没声明的工具，
//   都会烧 token 甚至误改世界状态。三道闸把"能进命令队列的调用"收窄成一个可判定的集合：
//     ① 声明闸：只接受本次 ToolStep 声明的工具名；
//     ② 格式闸：只认 ```tool 围栏块内的单个 JSON 对象（正文里的调用样式 = 散文）；
//     ③ 轮末闸：纯文本即合法结束（**没有 done 伪工具**）；连续相同调用升级提示。
//   坏调用一律 drop 并留 reasons（写 shadow 事件由调用方负责），零入队。
//
// 协议（写死在契约里，不靠提示词自觉）：
//   ```tool
//   {"name": "<工具名>", "args": {...}}
//   ```
//   围栏语言标记不是 "tool" 的块（```json / ```cpp …）= 正文，永不裁决（逃生口）。
//
// P27 只读缓存：只有 manifest 声明 pure_readonly 的工具可缓存；写类工具永不缓存。
//   Key 含 canon/card_version/工具版本——任一失效事件（canon.switch、卡片版本、
//   memory.reviewed、rollback、工具主版本升级）后必然不命中（宁可不中，不可脏读）。
//   受控开关：关闭时 get 恒不命中、put 不落（P27 验收"受控开关"）。
#pragma once

#include "oly/core/id.hpp"
#include "oly/sandbox/sandbox.hpp"

#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace oly::tool {

// 执行隔离形态（P16 沙箱强制点的适用面）。**默认 External = 必须过沙箱**：
// 任何从部署清单/技能包/MCP 进来的工具都是外部的，未声明隔离就等于"要求隔离"，
// 后端缺席时 fail-closed。`InProcess` 只能由**代码注册点**声明（内置纯函数工具），
// 清单永远无法声明它——否则清单里写错一个字段就把沙箱承诺关掉了。
enum class Isolation : uint8_t { External = 1, InProcess = 2 };

// ── 声明（ToolStep 的输入）────────────────────────────────────────────
struct ToolDecl {
    std::string name;
    uint32_t version = 1;         // 主版本（升级 → 缓存失效）
    bool pure_readonly = false;   // P27：唯一可缓存的类型
    Isolation isolation = Isolation::External;   // 默认要求沙箱
    // 最小必要能力：外部工具由宿主按实现声明，内置纯工具默认 None。
    sandbox::Capability required_caps = sandbox::Capability::None;
    friend bool operator==(const ToolDecl&, const ToolDecl&) = default;
};

struct ToolCall {
    std::string name;
    std::string args_json;   // 规范化（键序稳定）的 JSON 文本，作缓存键/去重键
    friend bool operator==(const ToolCall&, const ToolCall&) = default;
};

// 丢弃原因（写 tool_call.dropped{reasons} 的原料；shadow 事件形态属调用方）
enum class DropReason : uint8_t {
    None = 0,
    Undeclared,     // 名字不在此次声明里
    BadFormat,      // 不是单个合法 JSON 对象 / 缺 name / 未闭合
    Duplicate,      // 连续相同调用（第 3 次起）
    Incomplete,     // 轮末仍未闭合成块
    CacheBypass,    // 写类工具声明了缓存意图（由缓存侧拒绝，不在闸口）
};

std::string_view drop_reason_name(DropReason r) noexcept;

struct DroppedCall {
    ToolCall call;
    DropReason reason = DropReason::None;
};

struct GateResult {
    std::vector<ToolCall> accepted;    // 可入命令队列的调用（顺序 = 出现顺序）
    std::vector<DroppedCall> dropped;
    bool finished = false;             // 轮末：无待执行调用 → 纯文本合法结束
    bool escalate = false;             // 连续重复 → 调用方注入分级提示（一次内部纠偏）
};

// ── 三道闸（流式增量）──────────────────────────────────────────────────
// feed 可被任意切分调用（chunk 边界不构成语义边界）；finish_turn 幂等。
class ToolGate {
public:
    explicit ToolGate(std::vector<ToolDecl> decls);

    void feed(std::string_view chunk);

    // 轮末裁决：把未闭合的 tool 块判为 Incomplete；汇总 accepted/dropped。
    // 纯函数化的收束（不依赖时钟/随机）——同输入同结果。
    GateResult finish_turn();

    // 诊断：已见到的 tool 块数（含被拒）
    std::size_t seen_blocks() const noexcept { return seen_blocks_; }

private:
    void scan();
    void on_block(std::string_view body);
    const ToolDecl* lookup(std::string_view name) const noexcept;

    std::vector<ToolDecl> decls_;
    std::string buf_;          // 未消费的尾段（含可能被切开的围栏标记）
    std::size_t scan_pos_ = 0;
    std::size_t seen_blocks_ = 0;

    std::vector<ToolCall> accepted_;
    std::vector<DroppedCall> dropped_;
    // 连续相同调用计数（P15：第 3 次起 drop 并升级提示）
    std::string last_key_;
    std::uint32_t repeat_ = 0;
    bool escalate_ = false;
    bool finished_ = false;
};

// ── P27 只读缓存 ───────────────────────────────────────────────────────
struct CacheKey {
    std::string tool_id;
    uint32_t version = 0;
    ContentId args_hash{};
    std::string scope;          // 作用域键（会话/主体，调用方派生）
    ContentId canon{};          // 世界内容键（canon.switch 即失效）
    int card_version = 0;

    friend bool operator<(const CacheKey& a, const CacheKey& b) {
        if (a.tool_id != b.tool_id) return a.tool_id < b.tool_id;
        if (a.version != b.version) return a.version < b.version;
        if (!(a.args_hash == b.args_hash)) return a.args_hash < b.args_hash;
        if (a.scope != b.scope) return a.scope < b.scope;
        if (!(a.canon == b.canon)) return a.canon < b.canon;
        return a.card_version < b.card_version;
    }
    friend bool operator==(const CacheKey&, const CacheKey&) = default;
};

struct CacheEntry {
    std::string result_json;
    uint64_t stored_ms = 0;
    uint64_t source_seq = 0;   // provenance：原始结果来自哪个位点（tool.result{source_ref}）
};

enum class InvalidateReason : uint8_t {
    CanonSwitch,
    CardVersion,
    MemoryReviewed,
    Rollback,
    ToolUpgrade,
    Manual,
    Count,
};
std::string_view invalidate_reason_name(InvalidateReason r) noexcept;

class ToolCache {
public:
    struct Stats {
        uint64_t hits = 0;
        uint64_t misses = 0;
        uint64_t stores = 0;
        uint64_t evictions = 0;   // 容量淘汰
        uint64_t invalidations = 0;
        uint64_t expired = 0;     // TTL 过期（计 miss 之外单独观测）
    };

    explicit ToolCache(std::size_t capacity = 64, uint64_t ttl_ms = 60'000);

    // 受控开关（P27）：关闭时 get 恒 nullopt、put 不落（观测计数仍推进）
    void set_enabled(bool on) noexcept { enabled_ = on; }
    bool enabled() const noexcept { return enabled_; }

    // 可缓存性由声明决定：写类工具永不缓存（put 直接拒绝并计 bypass）
    static bool cacheable(const ToolDecl& d) noexcept { return d.pure_readonly; }

    // 热调（R19）：容量/TTL 从服务器运行时快照改写。ToolHost 跨会话 loop 共享，
    // 写可能来自 API 线程、读写可能来自会话 loop → 所有访问必须走同一把锁。
    void configure(std::size_t capacity, uint64_t ttl_ms);

    std::optional<CacheEntry> get(const CacheKey& key, uint64_t now_ms);
    void put(const CacheKey& key, CacheEntry entry, uint64_t now_ms);

    // 失效事件（任一发生 → 相关条目不可再命中）
    void invalidate(InvalidateReason why, std::string_view tool_id = {});
    void invalidate_tool(std::string_view tool_id);

    Stats stats() const;
    std::size_t size() const;
    void clear();

private:
    void erase_all_for(const std::string& tool_id);

    mutable std::mutex mu_;
    std::size_t capacity_;
    uint64_t ttl_ms_;
    bool enabled_ = true;
    Stats stats_;
    // LRU：list 队首 = 最近使用
    using OrderIt = std::list<CacheKey>::iterator;
    struct Slot {
        CacheEntry entry;
        OrderIt order;
    };
    std::list<CacheKey> order_;
    std::map<CacheKey, Slot> map_;
};

}   // namespace oly::tool
