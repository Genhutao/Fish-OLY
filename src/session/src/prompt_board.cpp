#include "oly/session/prompt_board.hpp"

#include <algorithm>
#include <type_traits>

namespace oly::session {
namespace {

// 槽位预算钳制（08 §2：包络是承诺——限内滑动，Identity/Output 地板锁死）
SlotBudgets clamp_budgets(SlotBudgets b) {
    for (auto& x : b.share) x = std::clamp(x, 0.0f, kSlotMax);
    b.share[static_cast<std::size_t>(Slot::Identity)] =
        std::max(b.share[static_cast<std::size_t>(Slot::Identity)], kFloorIdentity);
    b.share[static_cast<std::size_t>(Slot::Output)] =
        std::max(b.share[static_cast<std::size_t>(Slot::Output)], kFloorOutput);
    return b;
}

}   // namespace

std::size_t estimate_tokens_heuristic(const std::string_view s) noexcept {
    std::size_t ascii = 0, wide = 0, other = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b = static_cast<unsigned char>(s[i]);
        if (b < 0x80) {
            ++ascii;
            i += 1;
        } else if ((b & 0xE0) == 0xC0) {
            ++other;   // 2 字节：拉丁扩展等
            i += 2;
        } else if ((b & 0xF0) == 0xE0) {
            ++wide;   // 3 字节：CJK
            i += 3;
        } else {
            other += 2;   // 4 字节：emoji 等
            i += 4;
        }
    }
    return (ascii + 3) / 4 + (wide * 3 + 1) / 2 + other;
}

namespace {

template <typename T>
const std::string& item_text(const T& item) {
    if constexpr (std::is_same_v<T, std::string>) {
        return item;
    } else {
        return item.second;
    }
}

// 槽内贪心装配：保留装得下的前缀（输入已按取舍优先级排序），返回保留条数
template <typename Vec>
std::size_t fit_prefix(Vec& items, const std::size_t cap, const TokenEstimator& count) {
    std::size_t used = 0, keep = 0;
    while (keep < items.size()) {
        const auto t = count(item_text(items[keep]));
        if (used + t > cap) break;
        used += t;
        ++keep;
    }
    return keep;
}

std::string join(const auto& items) {
    std::string acc;
    for (const auto& item : items) {
        acc += item_text(item);
        acc += '\n';
    }
    return acc;
}

// ── 轮级装配 ──────────────────────────────────────────────────────────────────────
// 把"轮"展开成条目序列后从最新往回装（超预算丢最旧），并强制三条不变量：
//   ① 地板槽不在本函数管辖（装配端整块放入，used 恒等输入全量）；
//   ② 工具成对：tool_call 与其后最近的 tool_result 互指，同进同出——劈开的一对
//      没有语义（模型看到"调用无结果"会重试，看到"结果无调用"会困惑）；
//   ③ 当前轮保留：index 最大的一轮无条件整轮保留（不吃预算上限），
//      超支由 manifest.truncated 如实标记，而不是悄悄丢掉用户刚说的话。
constexpr std::size_t kNoPair = static_cast<std::size_t>(-1);

struct RecentFit {
    std::vector<std::string> items;   // 时间正序
    std::vector<bool> protect;        // true = 当前轮（降级循环不得丢）
    std::vector<bool> user;           // true = 用户发言（P34 pre_turn 锚点）
};

RecentFit fit_rounds(const std::vector<RecentRound>& rounds, const std::size_t cap,
                     const TokenEstimator& count) {
    struct Flat {
        std::string text;
        bool current = false;
        bool user = false;
    };
    std::vector<Flat> flat;
    std::vector<std::size_t> pair_of;   // 与 flat 对齐：配对端下标（kNoPair = 无配对）

    uint32_t cur = 0;
    for (const auto& r : rounds) cur = std::max(cur, r.index);   // 当前轮 = index 最大者
    for (const auto& r : rounds) {
        const bool current = r.index == cur;
        const std::size_t base = flat.size();
        for (const auto& it : r.items) {
            flat.push_back({it.text, current, it.user_turn});
            pair_of.push_back(kNoPair);
        }
        // 轮内配对：tool_call 与其后最近的 tool_result 互指（跨轮不配对）
        std::size_t pending = kNoPair;
        for (std::size_t j = base; j < flat.size(); ++j) {
            const auto& it = r.items[j - base];
            if (it.tool_call) {
                pending = j;
            } else if (it.tool_result && pending != kNoPair) {
                pair_of[j] = pending;
                pair_of[pending] = j;
                pending = kNoPair;
            }
        }
    }

    std::vector<bool> keep(flat.size(), false);
    std::size_t used = 0;
    for (std::size_t j = flat.size(); j-- > 0;) {
        if (keep[j]) continue;   // 已由配对闭包带入
        const auto t = count(flat[j].text);
        // ③ 当前轮保留：不吃预算上限（invariant 优先于软预算）
        if (!flat[j].current && used + t > cap) continue;
        keep[j] = true;
        used += t;
        // ② 工具成对：对端一起进；整对略超预算也保留（劈开即语义损坏）
        if (pair_of[j] != kNoPair && !keep[pair_of[j]]) {
            keep[pair_of[j]] = true;
            used += count(flat[pair_of[j]].text);
        }
    }

    RecentFit out;
    out.items.reserve(flat.size());
    out.protect.reserve(flat.size());
    out.user.reserve(flat.size());
    for (std::size_t j = 0; j < flat.size(); ++j) {
        if (!keep[j]) continue;
        out.items.push_back(flat[j].text);
        out.protect.push_back(flat[j].current);
        out.user.push_back(flat[j].user);
    }
    return out;
}

}   // namespace

Assembled assemble_board(const std::size_t context_tokens, const SlotInput& in,
                         const TokenEstimator& est, const SlotBudgets& budgets_in) {
    TokenEstimator count = est;
    if (!count) count = [](const std::string_view s) { return estimate_tokens_heuristic(s); };

    Assembled b;
    BoardManifest& m = b.manifest;
    m.budget = static_cast<std::size_t>(static_cast<float>(context_tokens) * 0.8f);
    const auto budgets = clamp_budgets(budgets_in);
    const auto budget_of = [&](const Slot s) noexcept {
        return std::max<std::size_t>(
            1, static_cast<std::size_t>(static_cast<float>(m.budget) *
                                        budgets.share[static_cast<std::size_t>(s)]));
    };

    // ── 地板/高优槽：整块放入，永不截断（06 §3.0）──────────────────
    b.slots[static_cast<std::size_t>(Slot::Identity)] = in.identity;
    b.slots[static_cast<std::size_t>(Slot::Canon)] = in.canon;
    b.slots[static_cast<std::size_t>(Slot::State)] = in.state;
    b.slots[static_cast<std::size_t>(Slot::Output)] = in.output;

    // ── 可降级槽：按取舍优先级排序后预算内贪心 ─────────────────────
    auto memory = in.memory;
    std::stable_sort(memory.begin(), memory.end(),
                     [](const auto& a, const auto& b2) { return a.first > b2.first; });   // 分数降序
    memory.resize(fit_prefix(memory, budget_of(Slot::Memory), count));

    // P04：Recent 槽（轮级装配优先；平铺输入走兼容路径，同样"丢最旧、留最新"）
    auto recent = in.recent;   // 时间正序（最旧在前）
    std::vector<bool> protect;   // 当前轮条目：降级循环不得丢（平铺路径全 false）
    std::vector<bool> recent_user;   // P34：用户发言标记（平铺路径无从得知 → 全 false）
    if (!in.rounds.empty()) {
        auto fitted = fit_rounds(in.rounds, budget_of(Slot::Recent), count);
        recent = std::move(fitted.items);
        protect = std::move(fitted.protect);
        recent_user = std::move(fitted.user);
    } else {
        // 兼容路径：从最新往回装到槽位预算（旧实现留最旧前缀 = 会先丢最新几条，
        // 与"超预算从最旧截"的契约相反；此处修正为保留最新后缀）。
        if (!recent.empty()) {
            std::size_t used = 0, first = recent.size();
            for (std::size_t j = recent.size(); j-- > 0;) {
                const auto t = count(recent[j]);
                if (used + t > budget_of(Slot::Recent)) break;
                used += t;
                first = j;
            }
            recent.erase(recent.begin(), recent.begin() + static_cast<std::ptrdiff_t>(first));
        }
        protect.assign(recent.size(), false);
        recent_user.assign(recent.size(), false);
    }

    auto skills = in.skills;
    std::stable_sort(skills.begin(), skills.end(),
                     [](const auto& a, const auto& b2) { return a.first < b2.first; });   // 优先级 1 最高在前
    skills.resize(fit_prefix(skills, budget_of(Slot::Skills), count));

    // ── 全局降级循环（06 §3.0 顺序）：Memory（丢分数最低）→ Recent（丢最旧）→ Skills（丢最低优先级）
    // P04：Recent 侧只丢"非当前轮"的条目——当前轮保留是硬不变量，不吃降级顺序。
    const auto total_of = [&] {
        std::size_t t = 0;
        for (const auto& s : b.slots) t += count(s);
        t += count(join(memory)) + count(join(recent)) + count(join(skills));
        return t;
    };
    std::size_t mem_dropped = 0, rec_dropped = 0, skl_dropped = 0;
    while (total_of() > m.budget) {
        if (!memory.empty()) {
            memory.pop_back();
            ++mem_dropped;
            continue;
        }
        std::size_t victim = recent.size();   // 最旧的"可丢"条目（跳过受保护的当前轮）
        for (std::size_t j = 0; j < protect.size(); ++j) {
            if (!protect[j]) {
                victim = j;
                break;
            }
        }
        if (victim < recent.size()) {
            recent.erase(recent.begin() + static_cast<std::ptrdiff_t>(victim));
            protect.erase(protect.begin() + static_cast<std::ptrdiff_t>(victim));
            recent_user.erase(recent_user.begin() + static_cast<std::ptrdiff_t>(victim));
            ++rec_dropped;
            continue;
        }
        if (!skills.empty()) {
            skills.pop_back();
            ++skl_dropped;
            continue;
        }
        break;   // 只剩地板/高优槽 + 当前轮：比例表下不出现；Canon/State 超支仅标记不截
    }

    b.slots[static_cast<std::size_t>(Slot::Memory)] = join(memory);
    b.slots[static_cast<std::size_t>(Slot::Recent)] = join(recent);
    b.slots[static_cast<std::size_t>(Slot::Skills)] = join(skills);

    // ── P34 pre_turn：Memory 移出 system 段，改挂消息流 ─────────────
    // 预算记账不变（仍占 Memory 槽），只是落位变了；无用户消息可挂时退化到
    // Recent 之后并如实标记（宁可退化为"在消息之后"，也不静默回到 system 段）。
    if (in.memory_pre_turn && !memory.empty()) {
        b.memory_block = join(memory);
        b.slots[static_cast<std::size_t>(Slot::Memory)].clear();
        b.recent_text = std::move(recent);
        b.recent_user = std::move(recent_user);
        m.memory_pre_turn = true;
        const bool has_user =
            std::any_of(b.recent_user.begin(), b.recent_user.end(), [](const bool u) { return u; });
        m.pre_turn_degraded = !has_user;
    }

    // ── manifest（board_manifest，可解释性）───────────────────────
    const auto floor_slot = [&](const Slot s) noexcept {
        return s == Slot::Identity || s == Slot::Output;
    };
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        const auto slot = static_cast<Slot>(i);
        // P34：pre_turn 时 Memory 槽文本已移出 system 段，但预算仍记在 Memory 槽上
        m.used[i] = (slot == Slot::Memory && m.memory_pre_turn) ? count(b.memory_block)
                                                               : count(b.slots[i]);
        m.truncated[i] = !floor_slot(slot) &&
                         (m.used[i] > budget_of(slot) ||
                          (slot == Slot::Memory && mem_dropped > 0) ||
                          (slot == Slot::Recent && rec_dropped > 0) ||
                          (slot == Slot::Skills && skl_dropped > 0));
        m.total += m.used[i];
    }
    return b;
}

std::string render_prompt(const Assembled& b) {
    static constexpr const char* kHeader[kSlotCount] = {
        "[Identity]", "[Canon]", "[State]", "[Memory]", "[Recent]", "[Skills]", "[Output]",
    };
    const auto emit = [&b](std::string& out, const std::size_t i) {
        const auto& s = b.slots[i];
        if (s.empty()) return;
        out += kHeader[i];
        out += '\n';
        out += s;
        out += '\n';
    };

    std::string out;
    if (!b.manifest.memory_pre_turn) {
        for (std::size_t i = 0; i < kSlotCount; ++i) emit(out, i);
        return out;
    }

    // ── P34：pre_turn 布局 ────────────────────────────────────────
    // 次序不变，只把 Memory 块从 system 段摘出来插进 Recent 消息流：
    //   有用户发言 → 紧贴**最后一条**用户发言之前（模型读到时它就是"刚才对我说的话"）；
    //   无用户发言（纯自治推进）→ 退化为 Recent 之后，并在 manifest 标记 degraded。
    std::size_t last_user = b.recent_user.size();
    for (std::size_t j = b.recent_user.size(); j-- > 0;) {
        if (b.recent_user[j]) {
            last_user = j;
            break;
        }
    }
    for (std::size_t i = 0; i < kSlotCount; ++i) {
        if (i == static_cast<std::size_t>(Slot::Recent)) {
            // Recent 槽逐条渲染（不是整块），以便在指定位置插入 Memory；
            // 行序与 join() 等价（每条后跟 '\n'），保证非 pre_turn 时逐字节同构
            if (!b.recent_text.empty()) out += "[Recent]\n";
            for (std::size_t j = 0; j < b.recent_text.size(); ++j) {
                if (j == last_user && !b.memory_block.empty()) {
                    out += "[Memory]\n";
                    out += b.memory_block;
                }
                out += b.recent_text[j];
                out += '\n';
            }
            if (last_user >= b.recent_text.size() && !b.memory_block.empty()) {
                out += "[Memory]\n";   // 退化路径：无用户发言 → Memory 落在 Recent 之后
                out += b.memory_block;
            }
            continue;
        }
        emit(out, i);
    }
    return out;
}

}   // namespace oly::session
