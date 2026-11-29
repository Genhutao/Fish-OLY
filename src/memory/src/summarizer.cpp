#include "oly/memory/summarizer.hpp"

#include <algorithm>
#include <string>

namespace oly::memory {
namespace {

// UTF-8 码点边界截断（不劈多字节字）：截到至多 max_bytes 字节，回退到首字节
// （0b0xxxxxxx / 0b11xxxxxx）为止。确定性：同输入同截点。
std::string truncate_utf8(const std::string_view s, const std::size_t max_bytes) {
    if (s.size() <= max_bytes) return std::string{s};
    std::size_t cut = max_bytes;
    while (cut > 0 && (static_cast<uint8_t>(s[cut]) & 0xC0) == 0x80) --cut;   // 续字节回退
    return std::string{s.substr(0, cut)};
}

// P34：第二人称改写——按"；"分段，仅替换**段首**主人称指称（用户/该用户/玩家…）为"你"。
// 只动段首：句中"用户"可能是被讨论的第三方，全局替换会造出假事实。
// 确定性：同输入同输出；未命中任何词表 = 原样返回（零改动）。
std::string to_second_person(const std::string_view s, const std::vector<std::string>& terms) {
    if (terms.empty()) return std::string{s};
    std::string out;
    out.reserve(s.size());
    std::size_t pos = 0;
    while (pos <= s.size()) {
        // 多字节匹配（不能 find('；')：0xEF 是全角区首字节，会把"（"等误当分隔符）
        const std::size_t sep = s.find("；", pos);
        const std::string_view seg =
            sep == std::string_view::npos ? s.substr(pos) : s.substr(pos, sep - pos);
        bool replaced = false;
        for (const auto& t : terms) {
            if (t.empty() || seg.size() < t.size()) continue;
            if (seg.compare(0, t.size(), t) != 0) continue;
            // 长词优先：命中较长词后不再尝试较短同前缀词（"该用户" 不被 "用户" 截胡）
            bool shadowed = false;
            for (const auto& other : terms) {
                if (other.size() > t.size() && seg.compare(0, other.size(), other) == 0) {
                    shadowed = true;
                    break;
                }
            }
            if (shadowed) continue;
            out += "你";
            out += seg.substr(t.size());
            replaced = true;
            break;
        }
        if (!replaced) out += seg;
        if (sep == std::string_view::npos) break;
        out += "；";
        pos = sep + 3;   // "；" = 3 字节
    }
    return out;
}

}   // namespace

std::vector<LongTermEntry> fold_messages(const SessionId session, const PrincipalId owner,
                                         const PrincipalId persona, const int card_version,
                                         const int generation, const SummarizerConfig& cfg,
                                         const std::span<const FoldedMessage> msgs) {
    std::vector<LongTermEntry> out;
    if (cfg.window == 0) return out;
    if (msgs.size() < cfg.window) return out;   // 尾段不足窗不产册（窗口永不重排）

    const std::size_t windows = msgs.size() / cfg.window;
    out.reserve(windows);
    for (std::size_t w = 0; w < windows; ++w) {
        const auto begin = msgs.begin() + static_cast<std::ptrdiff_t>(w * cfg.window);
        const auto end = begin + static_cast<std::ptrdiff_t>(cfg.window);

        LongTermEntry e;
        e.owner = owner;
        e.persona = persona;
        e.session = session;
        e.card_version = card_version;
        e.generation = generation;
        e.kind = EntryKind::Summary;
        e.importance = cfg.base_importance;
        e.valid = TimeRange{begin->seq, ~0ull};   // 开放右端：候选有效至今（时效冲突裁决随事实抽取批）
        // P35 双时态：观测位点 = 本窗末条 seq（归纳读到这里才成册）；置信度按窗口
        // 完整度给满（fold 只产完整窗，尾段不产册）——两者都参与 P06 定点融合。
        e.observed_seq = (end - 1)->seq;
        e.confidence = 1.0;
        // P34 ①：衰减基准在写入侧定型（读侧只用不算改）；last_seq 起点 = 观测位点，
        // 之后由 Store::touch 按"重提"推进。imp0 ≤ 0 = 不启用衰减。
        if (cfg.initial_importance > 0.0) {
            e.initial_importance = cfg.initial_importance;
            e.last_seq = e.observed_seq;
        }
        // P34 ③：标签随候选落册（不入指纹；重建时同 config 产出同标签 → 逐位一致）
        e.tags = cfg.tags;

        // 溯源 = 窗口内消息 seq（上限截前缀，防超长引用链；指纹随之稳定）
        e.source_seqs.reserve(std::min(cfg.window, cfg.max_sources));
        for (auto it = begin; it != end && e.source_seqs.size() < cfg.max_sources; ++it) {
            e.source_seqs.push_back(it->seq);
        }

        // 内容 = 窗口文本按序折叠（"；"衔接）+ 码点边界截断
        std::string joined;
        for (auto it = begin; it != end; ++it) {
            if (!joined.empty()) joined += "；";
            joined += it->text;
        }
        // P34：第二人称改写先于截断（截断不得把一个词切成半个）
        e.content = truncate_utf8(
            cfg.second_person ? to_second_person(joined, cfg.owner_terms) : joined,
            cfg.max_content);
        out.push_back(std::move(e));
    }
    return out;
}

}   // namespace oly::memory
