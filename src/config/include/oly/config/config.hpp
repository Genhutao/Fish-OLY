// OLY · config —— 配置面（08）M1-3 确定性内核形态：
//   配置即内容：Values 规范编码 → ContentId（行为归因粒度：同 id 同行为）；
//   分层合并：platform → world → session → persona，下层覆盖上层；
//   包络：平台上下限是承诺不是默认值——写入时拒绝（denial），合并后防御性钳制
//   （历史 blob / 导入 blob 可能越界）；
//   三级自调（08 §3）：人格类仅创建者、操作类创建者或被授予 tune_self 的角色本人、
//   世界锁定（canon_lock=true → 下层 session/persona 覆盖整体失效）；
//   变更即命令事件：patch 落所属流（会话层 → 会话流，runtime 折叠重放还原）——
//   本模块只管值语义与合并，流事件由调用方（session runtime）落地。
// 换型点（注释即契约）：world/platform 层进程流下发、per-principal 灰度、
//   persona 层身份流事件化（随身份流落库批）、调性格演化走 card.propose（03 §5）。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace oly::config {

// 提示板槽位序（06 §3.0 表序；与 session/prompt_board 的 Slot 枚举一一对应）
constexpr std::size_t kSlotCount = 7;
enum SlotIndex : std::size_t { kIdentity = 0, kCanon, kState, kMemory, kRecent, kSkills, kOutput };

// 特征权重（session::AttentionWeights 的配置面镜像——依赖方向 session → config）
struct Weights {
    float mention = 1.6f;
    float topic = 0.8f;
    float relation = 0.6f;
    float reciprocity = 0.5f;
    float novelty = 0.4f;
    float urgency = 1.2f;
    float base_cost = 0.5f;
    float streak_k = 0.35f;
    friend bool operator==(const Weights&, const Weights&) = default;
};

// 生效值集（M1-3 子集：自治 + 提示板预算 + 记忆召回；08 §2 总账逐域扩展）
struct Values {
    float tau_base = 1.0f;
    uint32_t max_decisions = 2;
    uint32_t hard_cooldown = 2;
    float sat_gain = 0.5f;                 // 饱和度→τ 增益（07 §4）
    std::size_t recall_topk = 4;           // Memory 槽召回上限
    uint8_t log_level = 2;                 // 进程日志级别（P03 热调通道；平台全局，末写者胜）
    Weights weights{};
    std::array<float, kSlotCount> budgets{0.12f, 0.13f, 0.08f, 0.25f, 0.22f, 0.08f, 0.12f};

    friend bool operator==(const Values&, const Values&) = default;
};

// patch 字段位（P03 白名单的枚举形态：白名单 = 本枚举全集 × 层级裁决表）
enum PatchField : uint16_t {
    kFieldTauBase = 1u << 0,
    kFieldMaxDecisions = 1u << 1,
    kFieldHardCooldown = 1u << 2,
    kFieldSatGain = 1u << 3,
    kFieldRecallTopk = 1u << 4,
    kFieldWeights = 1u << 5,
    kFieldBudgets = 1u << 6,
    kFieldLogLevel = 1u << 7,
};

// 增量补丁（变更即命令事件的载荷形态；每项独立可选）。
// clear_mask（P03 "None 清除"）：置位字段回退 platform 默认值——显式撤销下层覆盖。
struct Patch {
    std::optional<float> tau_base;
    std::optional<uint32_t> max_decisions;
    std::optional<uint32_t> hard_cooldown;
    std::optional<float> sat_gain;
    std::optional<std::size_t> recall_topk;
    std::optional<Weights> weights;
    std::optional<std::array<float, kSlotCount>> budgets;
    std::optional<uint8_t> log_level;
    uint16_t clear_mask = 0;               // PatchField 位集（None 清除）

    [[nodiscard]] bool empty() const noexcept;
    friend bool operator==(const Patch&, const Patch&) = default;
};

// 平台包络（08 §2：承诺而非默认值；M1-3 进程内常量，运营经进程流下发属后续批）
struct Envelope {
    float tau_floor = 0.05f;        // τ_base 下限（防刷屏——τ 过低世界变话痨）
    uint32_t k_max = 8;             // 每拍决策数上限
    uint32_t cooldown_max = 20;     // 硬冷却上限（拍）
    float sat_gain_max = 2.0f;
    std::size_t recall_max = 16;
    float budget_floor_identity = 0.12f;   // Identity/Output 地板锁死（平台承诺）
    float budget_floor_output = 0.12f;
    float budget_slot_max = 0.60f;         // 单槽上限（防挤压全部）
};

// 字段组（08 §3 三级自调的裁决单位）
enum class FieldGroup : uint8_t { Persona, Ops };   // 人格类 / 操作类

// patch 所触字段组集合（ personalities vs 运行方式）
[[nodiscard]] bool touches(const Patch& p, FieldGroup g) noexcept;

// 三级自调裁决（08 §3，persona 层）：人格类仅创建者；操作类创建者或
// 被授予 tune_self 的角色本人。返回 denial 原因（审计原料）。
struct Verdict {
    bool allow = false;
    std::string reason;
};
[[nodiscard]] Verdict authorize_persona(const Patch& p, PrincipalId who, PrincipalId creator,
                                        bool tune_self_granted);

// 应用补丁（persona/session 层通用；调用方先过包络/授权裁决）
[[nodiscard]] Values apply(const Values& base, const Patch& p);

// 防御性包络钳制（合并后强制；地板 = 平台承诺）
[[nodiscard]] Values clamp(const Values v, const Envelope& env);

// 合并后的生效配置：values（已钳制）+ 内容寻址 id（行为归因：decision.recorded 附着）
struct Effective {
    Values values{};
    ContentId content_id{};   // = sha256(规范字节(values))；同 id 同行为
};

struct Layer {
    std::optional<Patch> patch;
    bool canon_lock = false;   // 世界锁定类（08 §3）：下层 session/persona 覆盖整体失效
};

// 分层合并（08 §1）：自底向上 platform → world → session → persona；
// world 层 canon_lock=true 时跳过 session/persona 层（多人世界行为一致性）。
[[nodiscard]] Effective merge(std::span<const Layer> bottom_up,
                              const Envelope& env = Envelope{});

// 规范编码（同输入逐字节同输出）：values → ContentId（行为归因）；patch → 事件载荷
[[nodiscard]] std::vector<std::byte> encode_values(const Values& v);
[[nodiscard]] std::vector<std::byte> encode_patch(const Patch& p);
[[nodiscard]] Patch decode_patch(std::span<const std::byte> bytes);   // 失败 → 空 patch

// 默认层（platform 基线 = Values 默认值；不产 patch）
[[nodiscard]] Effective platform_defaults();

// 由已解析值构造生效配置（钳制 + 内容寻址）——runtime 会话层生效配置的构造通路。
// env 缺省 = 进程内常量包络；生产装配点可注入运营下发的包络（08 §2）。
// **同一调用链上的 merge/finalize/clamp 必须用同一份 env**，否则预检与钳制会分歧。
[[nodiscard]] Effective finalize(Values v, const Envelope& env = Envelope{});

// R4 运营下发面：包络合法性校验（唯一入口）。坏包络必须**启动失败**，不得
// 静默钳制——钳制只该用于"历史 blob 越界兜底"，不能用来掩盖运营配置写错。
// 判据只收"自相矛盾"：
//   · tau_floor ∈ (0,1]：0 = 取消防刷屏承诺；>1 = τ_base 恒被抬到不可能命中；
//   · k_max ≥ 1：每拍零决策 = 会话永不发声；
//   · recall_max ≥ 1：召回上限 0 与"Memory 槽存在"矛盾；
//   · budget_slot_max ∈ (0,1]；两块地板 ∈ [0,slot_max] 且**地板之和 ≤ 1**
//     （地板锁死后若仍超过 1，clamp 无论怎么缩都无解）。
[[nodiscard]] Result<void> validate_envelope(const Envelope& env);

// 包络的规范文本编码（字段名升序、定点格式）。用途有三：dump 读面、下发事实
// 的内容指纹（audit 里比对"两次 revision 的承诺是否相同"）、测试断言的可读 diff。
// 单独抽出来的理由：三处必须用**同一份**编码，否则指纹比的是两段不同格式的文本。
[[nodiscard]] std::string envelope_text(const Envelope& env);

// ── 运行期旋钮（R19 热重载面）────────────────────────────────────────
// 与 Values 分开的理由：Values 是**行为语义**的一部分，进 ContentId 归因；
// Runtime 是**执行资源/超时**的运营参数，变化不应改写 decision.recorded 的行为锚。
// 两者都走"不可变快照 + 原子换手"，但只有 Runtime 允许进程内热调。
struct Runtime {
    uint64_t deadline_ms = 8000;            // 单次模型请求的总预算
    uint32_t max_tokens = 128;              // 单次回复上限
    std::size_t tool_cache_capacity = 64;   // P27 只读结果缓存条目数
    uint64_t tool_cache_ttl_ms = 60'000;    // P27 缓存有效期
    friend bool operator==(const Runtime&, const Runtime&) = default;
};

struct RuntimePatch {
    std::optional<uint64_t> deadline_ms;
    std::optional<uint32_t> max_tokens;
    std::optional<std::size_t> tool_cache_capacity;
    std::optional<uint64_t> tool_cache_ttl_ms;
    [[nodiscard]] bool empty() const noexcept;
};

// 应用补丁：只接受**自洽**的旋钮（0 上限/负预算没有合理语义）。坏补丁整体拒绝，
// 不做"部分生效"——半份配置比没有配置危险。
[[nodiscard]] Result<Runtime> apply_runtime(const Runtime& base, const RuntimePatch& patch);

// dump 视图（P03）：平台包络 + 基线值 + ContentId 的键值文本（oly dump-config 输出；
// content_id 与 decision.recorded 归因同源——同 id 同行为的一致性锚）。
struct DumpView {
    std::string text;
    ContentId content_id;
};
[[nodiscard]] DumpView dump(const Envelope& env, const Values& baseline);

}   // namespace oly::config
