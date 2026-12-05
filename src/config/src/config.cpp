#include "oly/config/config.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/error.hpp"
#include "oly/core/hash.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace oly::config {
namespace {

// 定点 q4（×10000 u32）：浮点进规范字节的确定性通路（同 session_runtime 的决策字段）
uint32_t q4(const float f) noexcept {
    return static_cast<uint32_t>(std::lround(static_cast<double>(f) * 10000.0));
}
float unq4(const uint32_t v) noexcept { return static_cast<float>(v) / 10000.0f; }

constexpr uint8_t kFormat = 1;

}   // namespace

bool Patch::empty() const noexcept {
    return !tau_base.has_value() && !max_decisions.has_value() && !hard_cooldown.has_value() &&
           !sat_gain.has_value() && !recall_topk.has_value() && !weights.has_value() &&
           !budgets.has_value() && !log_level.has_value() && clear_mask == 0;
}

bool touches(const Patch& p, const FieldGroup g) noexcept {
    switch (g) {
        case FieldGroup::Persona:
            // 人格类（08 §2·人格档）：外向度（τ 偏置）、话唠度（冷却）、主动性/好奇
            // （权重组）、记忆权重（召回上限）——塑造而非运行
            return p.tau_base.has_value() || p.hard_cooldown.has_value() ||
                   p.weights.has_value() || p.recall_topk.has_value() ||
                   p.max_decisions.has_value();
        case FieldGroup::Ops:
            // 操作类：回复形态/预算微调（提示板槽位再分配限内滑动）+ 进程观测热调
            return p.budgets.has_value() || p.sat_gain.has_value() || p.log_level.has_value() ||
                   p.clear_mask != 0;
    }
    return false;
}

Verdict authorize_persona(const Patch& p, const PrincipalId who, const PrincipalId creator,
                          const bool tune_self_granted) {
    if (p.empty()) return Verdict{false, "config:empty-patch"};
    // 人格类仅创建者——角色自调性格视为越权（denial 可见；演化走 card.propose，03 §5）
    if (touches(p, FieldGroup::Persona) && !(who == creator)) {
        return Verdict{false, "config:persona-fields-creator-only"};
    }
    // 操作类：创建者天然可调；角色本人需 config.tune_self 授权边
    if (touches(p, FieldGroup::Ops) && !(who == creator) && !tune_self_granted) {
        return Verdict{false, "config:ops-fields-tune-self-required"};
    }
    return Verdict{true, {}};
}

Values apply(const Values& base, const Patch& p) {
    Values v = base;
    if (p.tau_base.has_value()) v.tau_base = *p.tau_base;
    if (p.max_decisions.has_value()) v.max_decisions = *p.max_decisions;
    if (p.hard_cooldown.has_value()) v.hard_cooldown = *p.hard_cooldown;
    if (p.sat_gain.has_value()) v.sat_gain = *p.sat_gain;
    if (p.recall_topk.has_value()) v.recall_topk = *p.recall_topk;
    if (p.weights.has_value()) v.weights = *p.weights;
    if (p.budgets.has_value()) v.budgets = *p.budgets;
    if (p.log_level.has_value()) v.log_level = *p.log_level;
    // P03 "None 清除"：置位字段回退 platform 默认（显式撤销下层覆盖，后于覆盖执行）
    const Values def{};
    if (p.clear_mask & kFieldTauBase) v.tau_base = def.tau_base;
    if (p.clear_mask & kFieldMaxDecisions) v.max_decisions = def.max_decisions;
    if (p.clear_mask & kFieldHardCooldown) v.hard_cooldown = def.hard_cooldown;
    if (p.clear_mask & kFieldSatGain) v.sat_gain = def.sat_gain;
    if (p.clear_mask & kFieldRecallTopk) v.recall_topk = def.recall_topk;
    if (p.clear_mask & kFieldWeights) v.weights = def.weights;
    if (p.clear_mask & kFieldBudgets) v.budgets = def.budgets;
    if (p.clear_mask & kFieldLogLevel) v.log_level = def.log_level;
    return v;
}

Values clamp(const Values v, const Envelope& env) {
    Values out = v;
    out.tau_base = std::clamp(out.tau_base, env.tau_floor, std::numeric_limits<float>::max());
    out.max_decisions = std::clamp(out.max_decisions, 1u, env.k_max);
    out.hard_cooldown = std::clamp(out.hard_cooldown, 0u, env.cooldown_max);
    out.sat_gain = std::clamp(out.sat_gain, 0.0f, env.sat_gain_max);
    out.recall_topk = std::clamp(out.recall_topk, std::size_t{1}, env.recall_max);
    out.log_level = std::min<uint8_t>(out.log_level, 5);   // trace..critical 界内（0=静默全关）
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        float& b = out.budgets[i];
        b = std::clamp(b, 0.0f, env.budget_slot_max);
    }
    // 地板锁死（平台承诺，任何配置层不可越——06 §3.0 / 08 §2）
    out.budgets[kIdentity] = std::max(out.budgets[kIdentity], env.budget_floor_identity);
    out.budgets[kOutput] = std::max(out.budgets[kOutput], env.budget_floor_output);
    // 预算和 > 1 → 按"可让出余量"比例压缩：地板是**下限**（高于地板的槽才让出）。
    // 原实现"整体除以 sum 再抬地板"可能缩完仍 > 1（两槽都被抬到地板时必然如此），
    // 使 "Σbudgets ≤ 1" 这条不变量被包络本身破坏。
    // 精确解一步到位：need = 超出量，excess = Σ(b_i - floor_i)。need ≥ excess →
    // 全部压到地板（校验保证 Σfloor ≤ 1）；否则各槽按自身余量占比让出。
    // 迭代只为兜住浮点残差，最多两轮收敛。
    for (std::size_t guard = 0; guard < 2; ++guard) {
        float sum = 0.0f;
        for (const auto b : out.budgets) sum += b;
        if (sum <= 1.0f) break;
        float excess = 0.0f;
        for (std::size_t i = 0; i < kSlotCount; ++i) {
            const float floor_i = i == kIdentity   ? env.budget_floor_identity
                                  : i == kOutput   ? env.budget_floor_output
                                                   : 0.0f;
            excess += std::max(0.0f, out.budgets[i] - floor_i);
        }
        if (excess <= 0.0f) break;   // 已全在地板（包络自身越界，校验应已拦住）
        const float need = sum - 1.0f;
        for (std::size_t i = 0; i < kSlotCount; ++i) {
            const float floor_i = i == kIdentity   ? env.budget_floor_identity
                                  : i == kOutput   ? env.budget_floor_output
                                                   : 0.0f;
            const float room = std::max(0.0f, out.budgets[i] - floor_i);
            if (room <= 0.0f) continue;
            out.budgets[i] -= need >= excess ? room : room / excess * need;
        }
    }
    return out;
}

Effective merge(const std::span<const Layer> bottom_up, const Envelope& env) {
    Values v{};   // platform 基线
    bool locked = false;
    for (const auto& layer : bottom_up) {
        if (locked) break;   // canon_lock：下层覆盖整体失效（08 §3 世界锁定类）
        if (layer.patch.has_value()) v = apply(v, *layer.patch);
        locked = layer.canon_lock;
    }
    Effective out;
    out.values = clamp(v, env);
    out.content_id = ContentId::from_bytes(sha256(encode_values(out.values)).bytes);
    return out;
}

std::vector<std::byte> encode_values(const Values& v) {
    codec::Encoder enc;
    enc.u8(kFormat);
    enc.u32(q4(v.tau_base));
    enc.u32(v.max_decisions);
    enc.u32(v.hard_cooldown);
    enc.u32(q4(v.sat_gain));
    enc.u32(static_cast<uint32_t>(v.recall_topk));
    enc.u8(v.log_level);
    enc.u32(q4(v.weights.mention));
    enc.u32(q4(v.weights.topic));
    enc.u32(q4(v.weights.relation));
    enc.u32(q4(v.weights.reciprocity));
    enc.u32(q4(v.weights.novelty));
    enc.u32(q4(v.weights.urgency));
    enc.u32(q4(v.weights.base_cost));
    enc.u32(q4(v.weights.streak_k));
    for (const auto b : v.budgets) enc.u32(q4(b));
    return std::move(enc).take();
}

std::vector<std::byte> encode_patch(const Patch& p) {
    codec::Encoder enc;
    enc.u8(kFormat);
    uint16_t mask = 0;
    if (p.tau_base.has_value()) mask |= 1u << 0;
    if (p.max_decisions.has_value()) mask |= 1u << 1;
    if (p.hard_cooldown.has_value()) mask |= 1u << 2;
    if (p.sat_gain.has_value()) mask |= 1u << 3;
    if (p.recall_topk.has_value()) mask |= 1u << 4;
    if (p.weights.has_value()) mask |= 1u << 5;
    if (p.budgets.has_value()) mask |= 1u << 6;
    if (p.log_level.has_value()) mask |= kFieldLogLevel;
    enc.u16(mask);
    enc.u16(p.clear_mask);
    if (p.tau_base.has_value()) enc.u32(q4(*p.tau_base));
    if (p.max_decisions.has_value()) enc.u32(*p.max_decisions);
    if (p.hard_cooldown.has_value()) enc.u32(*p.hard_cooldown);
    if (p.sat_gain.has_value()) enc.u32(q4(*p.sat_gain));
    if (p.recall_topk.has_value()) enc.u32(static_cast<uint32_t>(*p.recall_topk));
    if (p.weights.has_value()) {
        enc.u32(q4(p.weights->mention));
        enc.u32(q4(p.weights->topic));
        enc.u32(q4(p.weights->relation));
        enc.u32(q4(p.weights->reciprocity));
        enc.u32(q4(p.weights->novelty));
        enc.u32(q4(p.weights->urgency));
        enc.u32(q4(p.weights->base_cost));
        enc.u32(q4(p.weights->streak_k));
    }
    if (p.budgets.has_value()) {
        for (const auto b : *p.budgets) enc.u32(q4(b));
    }
    if (p.log_level.has_value()) enc.u8(*p.log_level);
    return std::move(enc).take();
}

Patch decode_patch(const std::span<const std::byte> bytes) {
    Patch p;
    codec::Decoder d(bytes);
    if (d.u8() != kFormat) return Patch{};
    const auto mask = d.u16();
    p.clear_mask = d.u16();   // v2 起（P03）；v1 事件缺尾 → 0（兼容窗）
    if (mask & (1u << 0)) p.tau_base = unq4(d.u32());
    if (mask & (1u << 1)) p.max_decisions = d.u32();
    if (mask & (1u << 2)) p.hard_cooldown = d.u32();
    if (mask & (1u << 3)) p.sat_gain = unq4(d.u32());
    if (mask & (1u << 4)) p.recall_topk = d.u32();
    if (mask & (1u << 5)) {
        Weights w;
        w.mention = unq4(d.u32());
        w.topic = unq4(d.u32());
        w.relation = unq4(d.u32());
        w.reciprocity = unq4(d.u32());
        w.novelty = unq4(d.u32());
        w.urgency = unq4(d.u32());
        w.base_cost = unq4(d.u32());
        w.streak_k = unq4(d.u32());
        p.weights = w;
    }
    if (mask & (1u << 6)) {
        std::array<float, kSlotCount> b{};
        for (auto& x : b) x = unq4(d.u32());
        p.budgets = b;
    }
    if (mask & (1u << 7)) p.log_level = d.u8();
    return d.ok() ? p : Patch{};
}

DumpView dump(const Envelope& env, const Values& baseline) {
    DumpView out;
    out.content_id = ContentId::from_bytes(sha256(encode_values(baseline)).bytes);
    std::string t = envelope_text(env);
    t += "# baseline values\n";
    t += "tau_base=" + std::to_string(baseline.tau_base) + "\n";
    t += "max_decisions=" + std::to_string(baseline.max_decisions) + "\n";
    t += "hard_cooldown=" + std::to_string(baseline.hard_cooldown) + "\n";
    t += "sat_gain=" + std::to_string(baseline.sat_gain) + "\n";
    t += "recall_topk=" + std::to_string(baseline.recall_topk) + "\n";
    t += "log_level=" + std::to_string(baseline.log_level) + "\n";
    t += "weights={";
    t += std::to_string(baseline.weights.mention);
    for (const auto w : {baseline.weights.topic, baseline.weights.relation,
                         baseline.weights.reciprocity, baseline.weights.novelty,
                         baseline.weights.urgency, baseline.weights.base_cost,
                         baseline.weights.streak_k}) {
        t += "," + std::to_string(w);
    }
    t += "}\n";
    t += "budgets={";
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        t += (i > 0 ? "," : "") + std::to_string(baseline.budgets[i]);
    }
    t += "}\n";
    t += "content_id=" + out.content_id.str() + "\n";
    out.text = std::move(t);
    return out;
}

Effective platform_defaults() {
    return finalize(Values{});
}

Effective finalize(Values v, const Envelope& env) {
    Effective out;
    out.values = clamp(v, env);
    out.content_id = ContentId::from_bytes(sha256(encode_values(out.values)).bytes);
    return out;
}

std::string envelope_text(const Envelope& env) {
    std::string t;
    t += "# platform envelope\n";
    t += "tau_floor=" + std::to_string(env.tau_floor) + "\n";
    t += "k_max=" + std::to_string(env.k_max) + "\n";
    t += "cooldown_max=" + std::to_string(env.cooldown_max) + "\n";
    t += "sat_gain_max=" + std::to_string(env.sat_gain_max) + "\n";
    t += "recall_max=" + std::to_string(env.recall_max) + "\n";
    t += "budget_floor_identity=" + std::to_string(env.budget_floor_identity) + "\n";
    t += "budget_floor_output=" + std::to_string(env.budget_floor_output) + "\n";
    t += "budget_slot_max=" + std::to_string(env.budget_slot_max) + "\n";
    return t;
}

Result<void> validate_envelope(const Envelope& env) {    if (!(env.tau_floor > 0.0f && env.tau_floor <= 1.0f)) {
        return unexpected(err("config:bad-envelope", "tau_floor must be in (0,1]"));
    }
    if (env.k_max < 1) {
        return unexpected(err("config:bad-envelope", "k_max must be >= 1"));
    }
    if (env.recall_max < 1) {
        return unexpected(err("config:bad-envelope", "recall_max must be >= 1"));
    }
    if (!(env.budget_slot_max > 0.0f && env.budget_slot_max <= 1.0f)) {
        return unexpected(err("config:bad-envelope", "budget_slot_max must be in (0,1]"));
    }
    if (env.budget_floor_identity < 0.0f || env.budget_floor_output < 0.0f ||
        env.budget_floor_identity > env.budget_slot_max ||
        env.budget_floor_output > env.budget_slot_max) {
        return unexpected(err("config:bad-envelope", "budget floor out of [0,slot_max]"));
    }
    if (env.budget_floor_identity + env.budget_floor_output > 1.0f) {
        return unexpected(err("config:bad-envelope", "budget floors sum > 1"));
    }
    if (!(env.sat_gain_max >= 0.0f)) {
        return unexpected(err("config:bad-envelope", "sat_gain_max must be >= 0"));
    }
    return {};
}

bool RuntimePatch::empty() const noexcept {
    return !deadline_ms.has_value() && !max_tokens.has_value() &&
           !tool_cache_capacity.has_value() && !tool_cache_ttl_ms.has_value();
}

Result<Runtime> apply_runtime(const Runtime& base, const RuntimePatch& patch) {
    Runtime out = base;
    if (patch.deadline_ms.has_value()) {
        if (*patch.deadline_ms == 0 || *patch.deadline_ms > 600'000) {
            return unexpected(err("config:bad-runtime", "deadline_ms must be in (0,600000]"));
        }
        out.deadline_ms = *patch.deadline_ms;
    }
    if (patch.max_tokens.has_value()) {
        if (*patch.max_tokens == 0 || *patch.max_tokens > 8192) {
            return unexpected(err("config:bad-runtime", "max_tokens must be in (0,8192]"));
        }
        out.max_tokens = *patch.max_tokens;
    }
    if (patch.tool_cache_capacity.has_value()) {
        if (*patch.tool_cache_capacity > 1'000'000) {
            return unexpected(err("config:bad-runtime", "tool_cache_capacity too large"));
        }
        out.tool_cache_capacity = *patch.tool_cache_capacity;
    }
    if (patch.tool_cache_ttl_ms.has_value()) {
        if (*patch.tool_cache_ttl_ms == 0 || *patch.tool_cache_ttl_ms > 86'400'000) {
            return unexpected(err("config:bad-runtime", "tool_cache_ttl_ms out of range"));
        }
        out.tool_cache_ttl_ms = *patch.tool_cache_ttl_ms;
    }
    return out;
}

}   // namespace oly::config
