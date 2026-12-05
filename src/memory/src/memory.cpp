#include "oly/memory/memory.hpp"

#include "oly/codec/codec.hpp"
#include "oly/core/error.hpp"
#include "oly/core/hash.hpp"
#include "oly/log/log.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <unordered_set>

namespace oly::memory {
namespace {

// 词汇粗筛（06 §2.2 同型的码点级二元组；字节对方案会把多字节字的续字节
// 折叠出跨字伪命中——私(E7 A7 81) 与 见(E8 A7 81) 共享尾对 (A7,81)——
// 打分可容噪，召回闸不可。向量召回 = usearch 接入后的换型点。）
using Cgrams = std::unordered_set<uint32_t>;

Cgrams cgrams_of(const std::string_view s) {
    Cgrams out;
    char32_t prev = 0;
    bool has_prev = false;
    for (std::size_t i = 0; i < s.size();) {
        const auto lead = static_cast<uint8_t>(s[i]);
        std::size_t len = 1;
        char32_t cp = lead;
        if ((lead & 0xE0) == 0xC0 && i + 1 < s.size()) {
            len = 2;
            cp = (static_cast<char32_t>(lead & 0x1F) << 6) |
                 (static_cast<char32_t>(static_cast<uint8_t>(s[i + 1])) & 0x3F);
        } else if ((lead & 0xF0) == 0xE0 && i + 2 < s.size()) {
            len = 3;
            cp = (static_cast<char32_t>(lead & 0x0F) << 12) |
                 (static_cast<char32_t>(static_cast<uint8_t>(s[i + 1])) & 0x3F) << 6 |
                 (static_cast<char32_t>(static_cast<uint8_t>(s[i + 2])) & 0x3F);
        } else if ((lead & 0xF8) == 0xF0 && i + 3 < s.size()) {
            len = 4;
            cp = (static_cast<char32_t>(lead & 0x07) << 18) |
                 (static_cast<char32_t>(static_cast<uint8_t>(s[i + 1])) & 0x3F) << 12 |
                 (static_cast<char32_t>(static_cast<uint8_t>(s[i + 2])) & 0x3F) << 6 |
                 (static_cast<char32_t>(static_cast<uint8_t>(s[i + 3])) & 0x3F);
        }
        if (has_prev) {
            out.insert((static_cast<uint32_t>(prev & 0xFFFF) << 16) |
                       static_cast<uint32_t>(cp & 0xFFFF));
        }
        prev = cp;
        has_prev = true;
        i += len;
    }
    return out;
}

double overlap_ratio(const Cgrams& a, const Cgrams& b) {
    if (a.empty() || b.empty()) return 0.0;
    std::size_t inter = 0;
    for (const auto g : a) {
        if (b.contains(g)) ++inter;
    }
    return static_cast<double>(inter) / static_cast<double>(b.size());
}

// 指纹全序（ContentId 自带 <=>）：候选册与覆盖册均按指纹升序维护——
// 遍历确定 = 召回确定（重建协议的确定性前提）。
auto entry_before_fp() {
    return [](const LongTermEntry& e, const ContentId& k) { return fingerprint(e) < k; };
}
auto overlay_before_fp() {
    return [](const std::pair<ContentId, Overlay>& o, const ContentId& k) { return o.first < k; };
}

// R21：把一条审阅事实折叠进覆盖态——**只写自己的位**，不清别的位。
// 这是"改文本 / 钉重要度 / 删除"三种正交劳动能叠加的唯一实现形态，
// 也是 Edit→Delete→Restore 不丢修订的前提（整条替换会把 content 覆盖掉）。
// 同一事实序列无论到达顺序/分批，折叠结果逐位相同（可重放）。
void fold_review(Overlay& ov, const Review& r) {
    switch (r.op) {
        case ReviewOp::Accept:
        case ReviewOp::Restore:
            ov.deleted = false;   // 显式确认 / 撤销删除：只清生命周期位
            break;
        case ReviewOp::Edit:
            ov.content = r.content;
            ov.deleted = false;
            break;
        case ReviewOp::Merge:
            ov.content = r.content;
            ov.merge_with = r.merge_with;
            ov.deleted = false;
            break;
        case ReviewOp::Delete:
            ov.deleted = true;    // 不动 content / importance：删了还能原样救回
            break;
        case ReviewOp::PinImportance:
            ov.importance = r.importance;
            break;
    }
    ov.last_op = r.op;
}

// ── 定点化融合（Q16.16）─────────────────────────────────────────────────────────
// 五信号权重 0.3 / 0.4 / 0.1 / 0.1 / 0.1（关键词 / 重要度 / 近因 / 置信 / 溯源密度）。
// 定点整数累加：与浮点累加顺序、编译器 FMA 收缩、平台 rounding 无关——同一输入
// 得到逐位相同的名次，这是"回放逐字节一致"的数值基础（浮点只出现在"信号 → Q16"
// 的一次量化里，输入相同时量化结果确定）。
// 权重和为 1.0：19661+26214+6554+6553+6554 = 65536（0.1 的两项差 1 ulp，收尾对齐）。
constexpr uint32_t kQ16One = 1u << 16;
constexpr uint32_t kWKeyword = 19661;      // 0.3 关键词重叠
constexpr uint32_t kWImportance = 26214;   // 0.4 重要度（含 pin 钉定值）
constexpr uint32_t kWRecency = 6554;       // 0.1 近因
constexpr uint32_t kWConfidence = 6553;    // 0.1 置信度
constexpr uint32_t kWDensity = 6554;       // 0.1 溯源密度

// [0,1] 的实数 → Q16.16（四舍五入）。越界钳制：信号必须归一化后才可融合。
uint32_t q16(const double x) noexcept {
    const double c = x < 0.0 ? 0.0 : (x > 1.0 ? 1.0 : x);
    return static_cast<uint32_t>(c * static_cast<double>(kQ16One) + 0.5);
}

// 近因：观测位点距今超过 kRecencyWindow 即归零；纯整数运算（不引入浮点）。
constexpr uint64_t kRecencyWindow = 512;
uint32_t recency_q16(const uint64_t at_seq, const uint64_t observed_seq) noexcept {
    if (at_seq <= observed_seq) return kQ16One;   // 当前或未来观测 = 最新
    const uint64_t delta = at_seq - observed_seq;
    if (delta >= kRecencyWindow) return 0;
    return static_cast<uint32_t>((kRecencyWindow - delta) * kQ16One / kRecencyWindow);
}

// 溯源密度：折叠窗口内消息数越多 → 该册越"有据"（4 条及以上即满）。
constexpr std::size_t kDensityFull = 4;
uint32_t density_q16(const std::size_t source_count) noexcept {
    const std::size_t n = source_count > kDensityFull ? kDensityFull : source_count;
    return static_cast<uint32_t>(n * kQ16One / kDensityFull);
}

// 失效链最长追踪深度（环防御：人为构造 A←B←A 时到深度即止，按"未抑制"保守处理，
// 宁可召回旧条也不静默丢事实）。
constexpr int kSupersedeDepth = 8;

// 失效链派生：id → 下标；被取代条 → 取代它的条；最大观测位点。
// publish（建 View）与 collect（容量治理）共用同一套判据——两处各写一份必然漂移，
// 而"哪条算失效"一旦在两处不一致，GC 就会丢掉活跃条或留下会复活的旧条。
void build_supersede_index(const std::vector<LongTermEntry>& entries,
                           std::map<MemoryId, std::size_t>& id_index,
                           std::map<MemoryId, MemoryId>& succ, uint64_t& max_observed) {
    id_index.clear();
    succ.clear();
    max_observed = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        id_index.emplace(entries[i].id, i);
        max_observed = std::max(max_observed, entries[i].observed_seq);
    }
    for (const auto& e : entries) {
        if (e.supersedes.is_nil()) continue;
        auto it = succ.find(e.supersedes);
        if (it == succ.end()) {
            succ.emplace(e.supersedes, e.id);
            continue;
        }
        // 同一旧条被多条声明取代：取观测位点更大者；同位点取 uid 更大者（确定性裁决，
        // 与投递顺序无关——先到先得会引入投递序依赖）。
        const auto prev = id_index.find(it->second);
        if (prev == id_index.end()) {
            it->second = e.id;
            continue;
        }
        const auto& cur = entries[prev->second];
        if (e.observed_seq > cur.observed_seq ||
            (e.observed_seq == cur.observed_seq && cur.id < e.id)) {
            it->second = e.id;
        }
    }
}

// 从给定观测点判失效：沿后继链，后继已观测且此刻有效 → 旧条失效。
// alive[i] == false 表示条目 i 在当前观测点被有效后继取代（时间旅行时仍权威）。
std::vector<bool> mark_dormant(const std::vector<LongTermEntry>& entries,
                               const std::map<MemoryId, std::size_t>& id_index,
                               const std::map<MemoryId, MemoryId>& succ,
                               const uint64_t max_observed) {
    std::vector<bool> alive(entries.size(), true);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        MemoryId cur = entries[i].id;
        bool dead = false;
        for (int depth = 0; depth < kSupersedeDepth; ++depth) {
            const auto edge = succ.find(cur);
            if (edge == succ.end()) break;
            const auto slot = id_index.find(edge->second);
            if (slot == id_index.end()) break;
            const auto& next = entries[slot->second];
            if (next.observed_seq > max_observed) break;
            if (next.valid.covers(max_observed)) {
                dead = true;
                break;
            }
            cur = next.id;
        }
        if (dead) alive[i] = false;
    }
    return alive;
}

// ── P34 ① 衰减（Q16.16 整数，确定性）────────────────────────────────
// 分段线性半衰：每 kDecayHalfLife 个 seq 减半，段内线性插值（无台阶跳变），
// 到 kDecayFloor 为止（旧事变弱但永不归零——完全遗忘是删除的职责，不是衰减的）。
// 纯整数：同 at_seq/last_seq 逐位同值，与浮点舍入/编译器收缩无关。
constexpr uint64_t kDecayHalfLife = 2048;
constexpr uint32_t kDecayFloor = kQ16One / 4;   // 0.25 地板

uint32_t decay_q16(const uint64_t at_seq, const uint64_t last_seq) noexcept {
    if (at_seq <= last_seq) return kQ16One;   // 当前或未来提及 = 新鲜
    uint64_t seg = (at_seq - last_seq) / kDecayHalfLife;
    uint64_t rest = (at_seq - last_seq) % kDecayHalfLife;
    uint32_t cur = kQ16One;
    for (uint64_t i = 0; i < seg && cur > kDecayFloor; ++i) {
        cur /= 2;
        if (cur < kDecayFloor) cur = kDecayFloor;
    }
    if (rest == 0 || cur <= kDecayFloor) return cur;
    uint32_t next = cur / 2;
    if (next < kDecayFloor) next = kDecayFloor;
    // cur → next 的段内线性插值（整数运算，向下取整）
    return cur - static_cast<uint32_t>(static_cast<uint64_t>(cur - next) * rest / kDecayHalfLife);
}

// 条目的"最后提及时点"：重提过则取 last_seq，否则取观测位点（默认路径零变化）。
uint64_t last_touch_seq(const LongTermEntry& e) noexcept {
    return e.last_seq != 0 ? e.last_seq : e.observed_seq;
}

// 标签二元组合并（多标签拼接后取二元组：标签是短词，"甲"+"乙" 跨标签二元组
// 不会被查询命中，噪声可忽略且便宜）
Cgrams tag_grams_of(const std::vector<std::string>& tags) {
    if (tags.empty()) return {};
    std::string joined;
    for (const auto& t : tags) {
        if (!joined.empty()) joined += ' ';
        joined += t;
    }
    return cgrams_of(joined);
}

}   // namespace

// 派生缓存键哈希：只用于进程内 unordered_map 分桶，不持久化、不参与任何
// 指纹/名次裁决（View 的排序仍走 ContentId 全序），故不影响重放确定性。
std::size_t Store::DerivedKeyHash::operator()(const Store::DerivedKey& k) const noexcept {
    std::size_t h = std::hash<ContentId>{}(k.candidate_fp);
    const auto mix = [&h](const std::size_t x) noexcept {
        h ^= x + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    };
    mix(std::hash<std::string>{}(k.effective_content));
    mix(std::hash<double>{}(k.effective_importance));
    mix(std::hash<uint8_t>{}(static_cast<uint8_t>(k.kind)));
    mix(k.tags.size());
    for (const auto& t : k.tags) mix(std::hash<std::string>{}(t));
    mix(std::hash<bool>{}(k.deleted));
    mix(k.merge_with.has_value() ? std::hash<MemoryId>{}(*k.merge_with) : 0u);
    return h;
}

ContentId fingerprint(const LongTermEntry& e) {
    // 规范字节（03 §6：sources + content）＝ 会话 ULID ‖ 溯源数 u32 ‖ 各溯源 seq u64 ‖ 内容
    codec::Encoder enc;
    enc.ulid(e.session.bytes());
    enc.u32(static_cast<uint32_t>(e.source_seqs.size()));
    for (const auto seq : e.source_seqs) enc.u64(seq);
    enc.text(e.content);
    return ContentId::from_bytes(sha256(enc.span()).bytes);
}

std::size_t Store::submit_candidates(const std::span<const LongTermEntry> batch) {
    // 派生缓存索引失配（只可能是实现缺陷/损坏）→ 重算兜底，绝不带着错位键运行。
    if (candidate_fps_.size() != entries_.size()) {
        candidate_fps_.clear();
        candidate_fps_.reserve(entries_.size());
        for (const auto& e : entries_) candidate_fps_.push_back(fingerprint(e));
    }
    std::size_t added = 0;
    submitted_ += batch.size();
    for (const auto& e : batch) {
        const auto fp = fingerprint(e);
        // 幂等：同指纹候选只记一次（归纳重跑 / 批重投递不产生重复册目）
        const auto it = std::lower_bound(entries_.begin(), entries_.end(), fp, entry_before_fp());
        const auto pos = static_cast<std::size_t>(it - entries_.begin());
        if (it != entries_.end() && candidate_fps_[pos] == fp) continue;
        LongTermEntry copy = e;
        // 内容寻址 id = 指纹前 16 字节（02 §1 二元结构：实体 id 即内容寻址）
        Ulid::Bytes idb{};
        std::copy_n(fp.bytes.begin(), 16, idb.begin());
        copy.id = MemoryId::from_bytes(idb);
        entries_.insert(it, std::move(copy));
        candidate_fps_.insert(candidate_fps_.begin() + static_cast<std::ptrdiff_t>(pos), fp);
        ++added;
    }
    OLY_LOG_DEBUG(memory, "mem submit n={} added={} total={}", batch.size(), added,
                  entries_.size());
    return added;
}

Result<void> Store::review(const ContentId& target, const Review& r) {
    // 归属校验（A5）：目标在册时 by 必须 = 归属主体。待挂覆盖（目标尚未归纳出）
    // 无法即时校验——挂接生效走召回路径，册目存在后以 owner 过滤兜底（重建协议注）。
    const auto it = std::lower_bound(entries_.begin(), entries_.end(), target, entry_before_fp());
    if (it != entries_.end() && fingerprint(*it) == target) {
        if (!(r.by == it->owner)) {
            return unexpected(err("memory:forbidden", "review by non-owner"));
        }
    }
    if (r.op == ReviewOp::Edit && r.content.empty()) {
        return unexpected(err("memory:validation", "edit content required"));
    }
    if (r.op == ReviewOp::Merge && r.merge_with.is_nil()) {
        return unexpected(err("memory:validation", "merge target required"));
    }
    if (r.op == ReviewOp::PinImportance && (r.importance < 0.0 || r.importance > 1.0)) {
        return unexpected(err("memory:validation", "importance out of range"));
    }
    // 同目标叠加覆盖 = 折叠（键 = 指纹，每 op 只写自己的位——不是整条替换）
    const auto ov = std::lower_bound(overlays_.begin(), overlays_.end(), target, overlay_before_fp());
    if (ov != overlays_.end() && ov->first == target) {
        fold_review(ov->second, r);
    } else {
        Overlay folded;
        fold_review(folded, r);
        overlays_.insert(ov, {target, std::move(folded)});
    }
    OLY_LOG_DEBUG(memory, "mem review op={} entries={} overlays={}", static_cast<int>(r.op),
                  entries_.size(), overlays_.size());
    return {};
}

bool Store::touch(const MemoryId& id, const uint64_t at_seq) {
    // 册按指纹序（召回遍历确定性），没有 id 索引：重提是低频写（每轮最多几条），
    // 线性扫比在写端维护第二套索引更不容易与重建协议分叉。
    for (auto& e : entries_) {
        if (!(e.id == id)) continue;
        if (at_seq > e.last_seq) e.last_seq = at_seq;   // 只前进不后退
        return true;
    }
    return false;
}

std::size_t Store::rewind(const uint64_t at_seq) {
    std::size_t n = 0;
    for (auto& e : entries_) {
        if (e.last_seq == 0 || e.last_seq <= at_seq) continue;
        // 回退到时间线重置点；早于观测位点的提及本就不该存在，归零（回落 observed_seq）
        e.last_seq = at_seq > e.observed_seq ? at_seq : 0;
        ++n;
    }
    if (n != 0) {
        OLY_LOG_DEBUG(memory, "mem rewind to={} touched={}", at_seq, n);
    }
    return n;
}

std::size_t Store::collect(const std::size_t max_entries) {
    if (max_entries == 0 || entries_.size() <= max_entries) return 0;
    if (candidate_fps_.size() != entries_.size()) {
        candidate_fps_.clear();
        candidate_fps_.reserve(entries_.size());
        for (const auto& e : entries_) candidate_fps_.push_back(fingerprint(e));
    }

    std::map<MemoryId, std::size_t> id_index;
    std::map<MemoryId, MemoryId> succ;
    uint64_t max_obs = 0;
    build_supersede_index(entries_, id_index, succ, max_obs);
    const auto alive = mark_dormant(entries_, id_index, succ, max_obs);

    // 候选 = 失效条，按 (observed_seq, id) 升序：旧的最先丢，位点相同按 id 定序
    // （确定性）。活跃条绝不进候选——那是当前记忆，丢了就是失忆。
    std::vector<std::size_t> victims;
    victims.reserve(entries_.size());
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (!alive[i]) victims.push_back(i);
    }
    std::sort(victims.begin(), victims.end(), [&](const std::size_t a, const std::size_t b) {
        const auto& ea = entries_[a];
        const auto& eb = entries_[b];
        if (ea.observed_seq != eb.observed_seq) return ea.observed_seq < eb.observed_seq;
        return ea.id < eb.id;
    });

    std::size_t need = entries_.size() - max_entries;
    std::unordered_set<MemoryId> dropped;
    dropped.reserve(need);
    std::vector<char> drop(entries_.size(), 0);
    std::size_t removed = 0;
    for (const auto v : victims) {
        if (need == 0) break;
        const auto& e = entries_[v];
        // 正确性陷阱：丢掉"取代者"而留下被取代的旧条 → 旧条失去取代者，下次发布
        // 就会以"无后继"身份**复活**进召回（旧事重新变成当前事实）。故只允许沿
        // 失效链**从最旧端成段丢弃**：候选自身取代的目标必须已被丢弃。
        if (!e.supersedes.is_nil() && !dropped.contains(e.supersedes)) continue;
        drop[v] = 1;
        dropped.insert(e.id);
        --need;
        ++removed;
    }
    if (removed == 0) return 0;   // 无可安全丢弃（链头即活跃条）：宁可超容量也不复活旧条

    std::vector<LongTermEntry> kept;
    kept.reserve(entries_.size() - removed);
    std::vector<ContentId> kept_fps;
    kept_fps.reserve(entries_.size() - removed);
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (drop[i] == 0) {
            kept.push_back(std::move(entries_[i]));
            kept_fps.push_back(candidate_fps_[i]);
        }
    }
    entries_ = std::move(kept);
    candidate_fps_ = std::move(kept_fps);
    return removed;
}

void Store::publish() {
    derived_recomputations_ = 0;   // 统计"本次 publish"，不是累计值

    // 容量治理：超上界先丢最旧的**失效**条（活跃条不动），丢到 3/4 容量留滞回，
    // 避免每追加一条就整册重排一次。
    if (capacity_ != 0 && entries_.size() > capacity_) {
        const auto cut = collect(capacity_ * 3 / 4);
        if (cut != 0) {
            OLY_LOG_DEBUG(memory, "mem collect dropped={} total={} cap={}", cut,
                          entries_.size(), capacity_);
        }
    }
    // 派生索引与册失配（实现缺陷/损坏）→ 全量重算兜底，不带错位键运行。
    if (candidate_fps_.size() != entries_.size()) {
        candidate_fps_.clear();
        candidate_fps_.reserve(entries_.size());
        for (const auto& e : entries_) candidate_fps_.push_back(fingerprint(e));
    }

    // 整册重制 → 原子换手：写端低频（归纳批 / 人工审阅），读端无锁（召回每拍每角色）
    auto v = std::make_shared<View>();
    v->entries_ = entries_;
    v->overlays_ = overlays_;

    // ── R1 有效视图：先在"当前观测点"标出已被有效后继取代的条目 ──────────
    // 顺序要求：id_index_/succ_ 必须先建好（下面判断 dead 要用）。
    // 判据与 recall 的 superseded_at 同构：沿后继链，后继已观测且此刻有效 → 旧条失效。
    // 失效条不进索引（publish 成本 O(有效数)）；时间旅行查询（at_seq 早于最大观测点）
    // 再按 dormant_ 补扫（rare，见 recall）。
    v->id_index_.clear();
    v->succ_.clear();
    v->max_observed_seq_ = 0;
    build_supersede_index(v->entries_, v->id_index_, v->succ_, v->max_observed_seq_);

    // 从当前观测点判失效（与 recall 的 superseded_at 同逻辑，at_seq = 最大观测点）。
    v->dormant_.clear();
    const auto alive =
        mark_dormant(v->entries_, v->id_index_, v->succ_, v->max_observed_seq_);
    for (std::size_t i = 0; i < alive.size(); ++i) {
        if (!alive[i]) v->dormant_.push_back(static_cast<uint32_t>(i));
    }

    // E2.6：码点二元组 / 标签二元组 / 指纹 / 结构形状只在**缓存未命中**时重算。
    // 键 = 候选内容指纹 + 生效文本/重要度/标签/覆盖位；命中即复用，代价只剩
    // 把派生集合拷进本 View（索引容器仍按指纹序逐条装配 → N2 逐位一致）。
    // 失效条目留空：publish 不为它们付派生成本，recall 时间旅行时现算。
    v->grams_.resize(entries_.size());
    v->tag_grams_.resize(entries_.size());
    v->fps_.resize(entries_.size());
    v->shapes_.assign(entries_.size(), FactShape{});

    // 形状只缓存"相对生效文本的偏移"：string_view 必须指向 View 自己的存储，
    // 绝不能把上一册的 entries_/overlays_ 指针带进新快照（悬垂）。
    auto shape_offsets = [](const std::string_view text) {
        DerivedShape s{};
        const FactShape sh = parse_fact_shape(text);
        if (!sh.parsed) return s;
        s.subject_off = static_cast<std::size_t>(sh.subject.data() - text.data());
        s.subject_len = sh.subject.size();
        s.predicate_off = static_cast<std::size_t>(sh.predicate.data() - text.data());
        s.predicate_len = sh.predicate.size();
        s.object_off = static_cast<std::size_t>(sh.object.data() - text.data());
        s.object_len = sh.object.size();
        s.otype = sh.otype;
        s.parsed = true;
        return s;
    };
    auto materialize_shape = [](const DerivedShape& s, const std::string_view text) {
        FactShape out;
        if (!s.parsed) return out;
        out.subject = text.substr(s.subject_off, s.subject_len);
        out.predicate = text.substr(s.predicate_off, s.predicate_len);
        out.object = text.substr(s.object_off, s.object_len);
        out.otype = s.otype;
        out.parsed = true;
        return out;
    };
    auto offsets_valid = [](const DerivedShape& s, const std::string_view text) {
        if (!s.parsed) return true;
        const auto n = text.size();
        const auto fits = [n](const std::size_t off, const std::size_t len) {
            return off <= n && len <= n - off;
        };
        return fits(s.subject_off, s.subject_len) &&
               fits(s.predicate_off, s.predicate_len) &&
               fits(s.object_off, s.object_len);
    };

    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (!alive[i]) continue;
        const auto& cand_fp = candidate_fps_[i];
        // 生效文本从 View 自己的副本取：缓存命中时形状偏移可直接落到这份存储上。
        std::string_view text = v->entries_[i].content;
        double eff_importance = v->entries_[i].importance;
        bool deleted = false;
        std::optional<MemoryId> merge;
        const auto ovit = std::lower_bound(v->overlays_.begin(), v->overlays_.end(),
                                           cand_fp, overlay_before_fp());
        if (ovit != v->overlays_.end() && ovit->first == cand_fp) {
            const auto& ov = ovit->second;
            deleted = ov.deleted;
            merge = ov.merge_with;
            if (ov.content.has_value()) text = *ov.content;
            if (ov.importance.has_value()) eff_importance = *ov.importance;
        }

        DerivedKey key{cand_fp, std::string(text), eff_importance, v->entries_[i].kind,
                       v->entries_[i].tags, deleted, merge};
        const auto found = derived_cache_.find(key);
        const DerivedValue* derived = nullptr;
        if (found != derived_cache_.end() && found->second.fp == cand_fp &&
            offsets_valid(found->second.shape, text)) {
            derived = &found->second;
        } else {
            // 缺失 / 指纹不符 / 偏移越界 = 缓存损坏 → 重算并覆盖（唯一恢复路径）。
            DerivedValue fresh;
            fresh.fp = cand_fp;                  // 不再对条目重跑 SHA-256
            fresh.grams = cgrams_of(text);
            fresh.tag_grams = tag_grams_of(v->entries_[i].tags);
            fresh.shape = shape_offsets(text);
            auto& slot = derived_cache_[key];    // key 已构造；operator[] 复制一份
            slot = std::move(fresh);
            derived = &slot;
            ++derived_recomputations_;
        }
        v->grams_[i] = derived->grams;
        v->tag_grams_[i] = derived->tag_grams;
        v->fps_[i] = derived->fp;
        v->shapes_[i] = materialize_shape(derived->shape, text);
    }

    // ── 发布期倒排（读侧热点根因）────────────────────────────────────
    // 把"每候选一次 bigram 集合比对"翻转为"按查询 bigram 取候选"。
    // 内容与标签共用一张表：相关性闸只看重合有无，打分仍分别读 grams_/tag_grams_，
    // 因此同一候选仍按同一分数排序——索引只改变枚举方式，不改变判定。
    v->postings_.clear();
    for (std::size_t i = 0; i < v->entries_.size(); ++i) {
        if (!alive[i]) continue;   // 失效条不进倒排（时间旅行走 dormant_ 补扫）
        const auto idx = static_cast<uint32_t>(i);
        for (const auto g : v->grams_[i]) v->postings_[g].push_back(idx);
        for (const auto g : v->tag_grams_[i]) v->postings_[g].push_back(idx);
    }
    for (auto& [g, idxs] : v->postings_) {
        std::sort(idxs.begin(), idxs.end());
        idxs.erase(std::unique(idxs.begin(), idxs.end()), idxs.end());
    }
    // 零重合保底通道：改写过正文的候选发布期 grams_ 已失效，必须兜底纳入现算；
    // pin 的候选无条件放行。两者都从覆盖册按指纹索引，待挂覆盖（目标未生成）跳过。
    v->rewritten_.clear();
    v->pinned_.clear();
    for (const auto& [fp, ov] : v->overlays_) {
        // 位域判断：改写与钉定可叠加（一条候选可同时占两条通道）。
        if (!ov.content.has_value() && !ov.importance.has_value()) continue;
        // 指纹只在 alive 条目上有效（dead 留 nil）→ 线性查 alive 匹配。
        // 覆盖册通常为空（无人审阅），这条路径在常态零开销。
        std::size_t hit = v->entries_.size();
        for (std::size_t i = 0; i < v->entries_.size(); ++i) {
            if (alive[i] && v->fps_[i] == fp) { hit = i; break; }
        }
        if (hit == v->entries_.size()) continue;   // 待挂覆盖 / 目标已失效
        const auto idx = static_cast<uint32_t>(hit);
        if (ov.content.has_value()) v->rewritten_.push_back(idx);
        if (ov.importance.has_value()) v->pinned_.push_back(idx);
    }

    // ── B1 结构层：结构 = 语法，只从**生效文本**派生 ────────────────────
    // 公理 A1/A2：不写回条目、不进指纹、不新增事件；索引纯派生，删库重建逐位一致。
    // 只收 alive 条（与 grams_ 同纪律）。形状已在上方按缓存键装配好（同一份派生），
    // 这里只按指纹序建 by_sp_/by_entity_ —— 不重解析、不另算一份。
    v->by_sp_.clear();
    v->by_entity_.clear();
    v->structured_ = 0;
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (!alive[i]) continue;
        const auto sh = v->shapes_[i];
        if (!sh.parsed) continue;
        ++v->structured_;
        const auto idx = static_cast<uint32_t>(i);
        v->by_sp_[{std::string(sh.subject), std::string(sh.predicate)}].push_back(idx);
        v->by_entity_[std::string(sh.subject)].push_back(idx);
        if (sh.object != sh.subject) {   // 自指事实只记一次实体
            v->by_entity_[std::string(sh.object)].push_back(idx);
        }
    }

    const auto edges = v->succ_.size();
    view_.store(std::move(v), std::memory_order_release);
    OLY_LOG_DEBUG(memory, "mem publish entries={} overlays={} supersede_edges={} recomputed={}",
                  entries_.size(), overlays_.size(), edges, derived_recomputations_);
}

std::vector<std::pair<ContentId, LongTermEntry>> Store::export_entries() const {
    std::vector<std::pair<ContentId, LongTermEntry>> out;
    out.reserve(entries_.size());
    for (const auto& e : entries_) out.emplace_back(fingerprint(e), e);
    return out;
}

void Store::adopt(std::vector<std::pair<ContentId, LongTermEntry>> items) {
    // 按指纹升序插入 + 同指纹去重：与 submit_candidates 的不变量逐条一致
    // （entries_ 恒按指纹升序 → 遍历顺序确定 → 召回名次与重建路径一致）。
    // 不重算指纹：落盘时写的就是 fingerprint()，文件本身带 body 哈希保完整性。
    if (candidate_fps_.size() != entries_.size()) {
        candidate_fps_.clear();
        candidate_fps_.reserve(entries_.size());
        for (const auto& e : entries_) candidate_fps_.push_back(fingerprint(e));
    }
    for (auto& [fp, e] : items) {
        const auto it = std::lower_bound(entries_.begin(), entries_.end(), fp, entry_before_fp());
        const auto pos = static_cast<std::size_t>(it - entries_.begin());
        if (it != entries_.end() && candidate_fps_[pos] == fp) continue;
        entries_.insert(it, std::move(e));
        candidate_fps_.insert(candidate_fps_.begin() + static_cast<std::ptrdiff_t>(pos), fp);
    }
    publish();
    OLY_LOG_DEBUG(memory, "mem adopt entries={} overlays={}", entries_.size(), overlays_.size());
}

uint64_t Store::covered_seq(const SessionId session, const PrincipalId persona) const {
    // 册里该 (会话, persona) 的最大观测位点 = 已折到的历史位置。
    // 失效条也算（它们同样"折过"）；不看覆盖层——覆盖层不改观测位点。
    uint64_t hi = 0;
    for (const auto& e : entries_) {
        if (e.session.bytes() != session.bytes() || !(e.persona == persona)) continue;
        hi = std::max(hi, e.observed_seq);
        if (e.last_seq > hi) hi = e.last_seq;
    }
    return hi;
}

std::unique_ptr<Store> Store::rebuild(
    const std::span<const LongTermEntry> candidates,
    const std::span<const std::pair<ContentId, Review>> overlays) {
    auto s = std::make_unique<Store>();
    (void)s->submit_candidates(candidates);
    // 覆盖按**事实顺序**逐条折叠（同指纹可能多条：Edit→Delete→Restore，不能整条替换）。
    // 匹配不上的保留待挂——候选恢复后自动复效（02 §5.4 人工劳动永不丢失）。
    s->overlays_.clear();
    for (const auto& [fp, r] : overlays) {
        const auto it = std::lower_bound(s->overlays_.begin(), s->overlays_.end(), fp,
                                         overlay_before_fp());
        if (it != s->overlays_.end() && it->first == fp) {
            fold_review(it->second, r);
        } else {
            Overlay folded;
            fold_review(folded, r);
            s->overlays_.insert(it, {fp, std::move(folded)});
        }
    }
    s->publish();
    return s;
}

void View::recall(const PrincipalId persona, const std::span<const PrincipalId> members,
                  const std::string_view query, const uint64_t at_seq, const std::size_t limit,
                  std::vector<Recalled>& out, const CandidateProposer* relation) const {
    out.clear();
    const auto qcg = cgrams_of(query);

    // 关系路命中集（可选；默认 nullptr 零开销），按下标（entries_ 指纹序）。
    std::unordered_set<std::size_t> proposed;
    if (relation != nullptr) {
        for (const auto idx : (*relation)(query)) proposed.insert(idx);
    }

    // 合并对端册：overlay(A)={Merge, merge_with=B} → B 隐藏、A 出合并文本（02 §5.4 merge）
    std::vector<MemoryId> absorbed;
    for (const auto& [fp, ov] : overlays_) {
        if (ov.merge_with.has_value()) absorbed.push_back(*ov.merge_with);
    }

    // P35 失效链裁决见 View::superseded_at（与结构读面共用一份实现）。

    struct Ranked {
        Recalled r;
        uint32_t score = 0;   // Q16.16 定点分（整型比较 → 逐位可比）
        ContentId fp{};
    };
    std::vector<Ranked> ranked;
    std::size_t miss_validity = 0, miss_scope = 0, miss_gate = 0, miss_superseded = 0;

    // ── 候选枚举（倒排）──────────────────────────────────────────────
    // 全量扫描的条件是"重合>0 或 pin 或关系路命中"，因此等价的候选集就是：
    //   查询二元组postings ∪ 改写条目 ∪ pin 条目 ∪ 关系路命中。
    // 枚举后逐个走**完全相同的**硬过滤与五信号融合（下方循环未改），
    // 故输出逐位不变；只是不再为"零重合且未钉定"的条目付扫描成本。
    std::vector<uint32_t> cand;
    for (const auto g : qcg) {
        const auto it = postings_.find(g);
        if (it != postings_.end()) {
            cand.insert(cand.end(), it->second.begin(), it->second.end());
        }
    }
    cand.insert(cand.end(), rewritten_.begin(), rewritten_.end());
    cand.insert(cand.end(), pinned_.begin(), pinned_.end());
    for (const auto idx : proposed) cand.push_back(static_cast<uint32_t>(idx));
    // 时间旅行慢路径：查询位点早于当前最大观测点 → 失效条（dormant_）当时
    // 可能仍权威，必须补扫。常态召回 at_seq = 最新位点，此分支零成本。
    if (at_seq < max_observed_seq_) {
        cand.insert(cand.end(), dormant_.begin(), dormant_.end());
    }
    std::sort(cand.begin(), cand.end());
    cand.erase(std::unique(cand.begin(), cand.end()), cand.end());

    for (const auto i32 : cand) {
        const std::size_t i = i32;
        const auto& e = entries_[i];
        // ── ① N4 硬过滤：作用域（先于一切融合，不参与加权）─────────────
        // 时效（02 §5.2 valid）：不覆盖查询位点的候选不召回（冲突保留、以区间裁决）
        if (!e.valid.covers(at_seq)) {
            ++miss_validity;
            continue;
        }
        // scope 过滤（02 §5.3）：归属主体必须在座 + 本 persona 分册——
        // 不在座主体的私密记忆不可被引用（隐私 + 相关性）
        if (!(e.persona == persona)) {
            ++miss_scope;
            continue;
        }
        const bool present = std::any_of(members.begin(), members.end(),
                                         [&](const PrincipalId m) { return m == e.owner; });
        if (!present) {
            ++miss_scope;
            continue;
        }

        // 读发布期预计算指纹（消除每候选一次 SHA-256，规模实测 2.5×）。
        // R1：失效条（dormant_）发布期留空 → 时间旅行补扫时现算。
        const bool precomputed = i < fps_.size() && !fps_[i].is_nil();
        const auto fp = precomputed ? fps_[i] : fingerprint(e);
        const auto ov = std::lower_bound(overlays_.begin(), overlays_.end(), fp, overlay_before_fp());
        const bool has = ov != overlays_.end() && ov->first == fp;
        if (has && ov->second.deleted) continue;   // 删除不召回
        if (std::any_of(absorbed.begin(), absorbed.end(),
                        [&](const MemoryId m) { return m == e.id; })) {
            continue;   // 已并入他条
        }
        // ── ② P35 失效链：不参与融合，硬裁决（被有效后继取代即不召回）──
        if (superseded_at(e, at_seq)) {
            ++miss_superseded;
            continue;
        }

        Recalled r;
        r.id = e.id;
        r.owner = e.owner;
        r.persona = e.persona;
        r.session = e.session;
        r.source_seqs = e.source_seqs;
        r.card_version = e.card_version;
        r.kind = e.kind;
        r.content = e.content;
        r.importance = e.importance;
        r.generation = e.generation;
        r.confidence = e.confidence;
        r.observed_seq = e.observed_seq;
        if (has) {
            const auto& o = ov->second;
            r.reviewed = true;
            if (o.content.has_value()) r.content = *o.content;
            if (o.importance.has_value()) r.importance = *o.importance;
        }
        // 未被抑制但已有后继（后继尚未观测 / 此刻无效）→ 带上改写者指针：
        // 召回结果仍是旧条，explain 可展示"将于更晚位点被改写"。
        if (const auto edge = succ_.find(e.id); edge != succ_.end()) {
            r.superseded_by = edge->second;
        }

        // 内容二元组取发布期预计算值；仅当 Edit/Merge 改写内容时现算
        // （覆盖极少；下标越界时也回落到现算，保证与 entries_ 不对齐也不出错）
        Cgrams encoded{};
        const Cgrams* grams = precomputed ? &grams_[i] : nullptr;
        if (grams == nullptr ||
            (has && ov->second.content.has_value())) {
            encoded = cgrams_of(r.content);
            grams = &encoded;
        }
        const double kw = overlap_ratio(*grams, qcg);
        // P34 ③：标签重合（发布期预计算；空集短路 = 老条目零成本）
        double tag_kw = 0.0;
        if (i < tag_grams_.size() && !tag_grams_[i].empty()) {
            tag_kw = overlap_ratio(tag_grams_[i], qcg);
        }
        // 相关性闸：零关键词命中且零标签命中且未钉定且关系路未命中 → 不入册
        // （importance 只加权序，不豁免相关性；pin 是唯一强制浮现通道——人工钉定
        // 即立场；关系路命中与标签同构，是第二保底通道）。
        // P34 ③：标签只做**零重合保底**——凭标签可以入册，但不能压过正文命中。
        const bool pinned = has && ov->second.importance.has_value();
        const bool relation_hit = proposed.contains(i);
        if (kw <= 0.0 && tag_kw <= 0.0 && !pinned && !relation_hit) {
            ++miss_gate;
            continue;
        }

        // ── ③ P06 定点融合（Q16.16 五信号）────────────────────────
        // P34 ①：有 imp0 时重要度信号取"imp0 × 衰减(at−last)"且不写回条目；
        //        无 imp0（未启用衰减的条目）沿用常量 importance —— 历史行为逐位不变。
        // P34 ②：近因取 max(observed_seq, last_seq)：旧事被重提即重新变新。
        const uint64_t touch_seq = last_touch_seq(e);
        uint32_t imp_q16 = q16(r.importance);
        if (!pinned && e.initial_importance > 0.0) {
            imp_q16 = static_cast<uint32_t>(static_cast<uint64_t>(q16(e.initial_importance)) *
                                            decay_q16(at_seq, touch_seq) >>
                                            16);
            r.effective_importance = static_cast<double>(imp_q16) / 65536.0;
        } else {
            r.effective_importance = r.importance;
        }
        r.last_seq = touch_seq;

        const uint64_t acc =
            static_cast<uint64_t>(kWKeyword) * q16(kw) +
            static_cast<uint64_t>(kWImportance) * imp_q16 +
            static_cast<uint64_t>(kWRecency) * recency_q16(at_seq, touch_seq) +
            static_cast<uint64_t>(kWConfidence) * q16(r.confidence) +
            static_cast<uint64_t>(kWDensity) * density_q16(r.source_seqs.size());
        uint32_t score = static_cast<uint32_t>(acc >> 16);
        if (tag_kw > 0.0) {
            // score = max(base, tag_score) + 1e-3·base
            //   tag_score = 关键词权重的等价项（标签命中最多相当于一次正文命中）
            //   微调项只做同分内的标签偏好，不改变量级
            const uint32_t tag_score = static_cast<uint32_t>(
                static_cast<uint64_t>(kWKeyword) * q16(tag_kw) >> 16);
            score = std::max(score, tag_score) + score / 1000;
        }
        if (relation_hit) {
            // 关系路保底：正文/标签零重合的事实凭实体命中入册；微调只做同量级
            // 内偏好（与标签 +1e-3 同构），不注入第 6 信号——五信号名次保持逐位稳定。
            score += score / 1000;
        }

        Ranked rk;
        rk.fp = fp;
        rk.r = std::move(r);
        rk.score = score;
        ranked.push_back(std::move(rk));
    }

    std::sort(ranked.begin(), ranked.end(), [](const Ranked& a, const Ranked& b) {
        if (a.score != b.score) return a.score > b.score;   // 定点降序（与浮点误差无关）
        return a.fp < b.fp;                                 // 平分按指纹序（确定性）
    });
    if (ranked.size() > limit) ranked.resize(limit);
    out.reserve(ranked.size());
    for (auto& rk : ranked) out.push_back(std::move(rk.r));
    // 零命中归因（E1.3 黑盒）：四段漏斗计数（TRACE；读侧热路径，仅全空时一行）
    if (out.empty() && !entries_.empty()) {
        OLY_LOG_TRACE(memory, "mem recall miss entries={} validity={} scope={} gate={} superseded={}",
                      entries_.size(), miss_validity, miss_scope, miss_gate, miss_superseded);
    }
}

// ── 结构层（B1）────────────────────────────────────────────────────────
// 所有结构读面都复用 recall 的硬过滤与失效链判据：结构是召回语义的投影，
// 不是第二套真相源。任何"另写一份"都会在下一次语义修正时分叉。

bool View::superseded_at(const LongTermEntry& e, const uint64_t at_seq) const noexcept {
    MemoryId cur = e.id;
    for (int depth = 0; depth < kSupersedeDepth; ++depth) {
        const auto edge = succ_.find(cur);
        if (edge == succ_.end()) return false;
        const auto slot = id_index_.find(edge->second);
        if (slot == id_index_.end()) return false;
        const auto& next = entries_[slot->second];
        if (next.observed_seq > at_seq) return false;   // 未来事实不污染过去
        if (next.valid.covers(at_seq)) return true;     // 此刻已被有效后继取代
        cur = next.id;                                  // 后继此刻无效 → 继续上溯
    }
    return false;
}

bool View::structural_visible(const std::size_t i, const PrincipalId persona,
                              const std::span<const PrincipalId> members, const uint64_t at_seq,
                              const std::vector<MemoryId>& absorbed) const {
    const auto& e = entries_[i];
    if (!e.valid.covers(at_seq)) return false;
    if (!(e.persona == persona)) return false;
    const bool present = std::any_of(members.begin(), members.end(),
                                     [&](const PrincipalId m) { return m == e.owner; });
    if (!present) return false;
    // 覆盖：删除 / 并入都不算权威取值（与 recall ① 同源）
    const bool precomputed = i < fps_.size() && !fps_[i].is_nil();
    const auto fp = precomputed ? fps_[i] : fingerprint(e);
    const auto ov = std::lower_bound(overlays_.begin(), overlays_.end(), fp, overlay_before_fp());
    if (ov != overlays_.end() && ov->first == fp && ov->second.deleted) return false;
    if (std::any_of(absorbed.begin(), absorbed.end(),
                    [&](const MemoryId m) { return m == e.id; })) {
        return false;
    }
    return !superseded_at(e, at_seq);
}

FactShape View::shape_for(const std::size_t i) const {
    if (i < shapes_.size() && shapes_[i].parsed) return shapes_[i];
    const auto& e = entries_[i];
    if (i < fps_.size() && !fps_[i].is_nil()) {
        if (const auto* ov = overlay_for(i); ov != nullptr && ov->content.has_value()) {
            return parse_fact_shape(*ov->content);
        }
        return parse_fact_shape(e.content);
    }
    // 失效条：发布期没算指纹/形状 → 现场算（时间旅行慢路径，覆盖极少）
    const auto fp = fingerprint(e);
    const auto it = std::lower_bound(overlays_.begin(), overlays_.end(), fp, overlay_before_fp());
    if (it != overlays_.end() && it->first == fp && it->second.content.has_value()) {
        return parse_fact_shape(*it->second.content);
    }
    return parse_fact_shape(e.content);
}

std::vector<std::size_t> View::as_of(const std::string_view subject,
                                     const std::string_view predicate, const PrincipalId persona,
                                     const std::span<const PrincipalId> members,
                                     const uint64_t at_seq) const {
    std::vector<MemoryId> absorbed;
    for (const auto& [fp, ov] : overlays_) {
        (void)fp;
        if (ov.merge_with.has_value()) absorbed.push_back(*ov.merge_with);
    }

    std::vector<std::size_t> out;
    const std::pair<std::string, std::string> key{std::string(subject), std::string(predicate)};
    if (const auto it = by_sp_.find(key); it != by_sp_.end()) {
        for (const auto idx : it->second) {
            if (structural_visible(idx, persona, members, at_seq, absorbed)) {
                out.push_back(idx);
            }
        }
    }
    // 时间旅行慢路径：失效条不进索引，但 at_seq 当时可能仍权威（与 recall 同构）
    if (at_seq < max_observed_seq_) {
        for (const auto idx32 : dormant_) {
            const auto idx = static_cast<std::size_t>(idx32);
            const auto sh = shape_for(idx);
            if (!sh.parsed || sh.subject != subject || sh.predicate != predicate) continue;
            if (structural_visible(idx, persona, members, at_seq, absorbed)) out.push_back(idx);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::size_t> View::entries_with_entity(const std::string_view entity,
                                                   const PrincipalId persona,
                                                   const std::span<const PrincipalId> members,
                                                   const uint64_t at_seq) const {
    std::vector<MemoryId> absorbed;
    for (const auto& [fp, ov] : overlays_) {
        (void)fp;
        if (ov.merge_with.has_value()) absorbed.push_back(*ov.merge_with);
    }

    std::vector<std::size_t> out;
    if (const auto it = by_entity_.find(std::string(entity)); it != by_entity_.end()) {
        for (const auto idx : it->second) {
            if (structural_visible(idx, persona, members, at_seq, absorbed)) out.push_back(idx);
        }
    }
    if (at_seq < max_observed_seq_) {
        for (const auto idx32 : dormant_) {
            const auto idx = static_cast<std::size_t>(idx32);
            const auto sh = shape_for(idx);
            if (!sh.parsed || (sh.subject != entity && sh.object != entity)) continue;
            if (structural_visible(idx, persona, members, at_seq, absorbed)) out.push_back(idx);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

MemoryId View::latest_by_sp(const PrincipalId owner, const PrincipalId persona,
                            const std::string_view subject,
                            const std::string_view predicate) const {
    const std::pair<std::string, std::string> key{std::string(subject), std::string(predicate)};
    const auto it = by_sp_.find(key);
    if (it == by_sp_.end()) return {};
    // 下标列表 = entries_ 指纹序的升序子序列 → 倒序首个匹配即"指纹序最后一条"，
    // 与旧的全册扫描等价（旧实现见 reflection.cpp 历史版本），成本 O(hits)。
    for (auto r = it->second.rbegin(); r != it->second.rend(); ++r) {
        const auto& e = entries_[*r];
        if (!(e.owner == owner) || !(e.persona == persona)) continue;
        if (e.kind != EntryKind::Fact) continue;
        if (e.valid.to_seq != ~0ull) continue;   // 封闭区间 = 已过时，不取代
        return e.id;
    }
    return {};
}

}   // namespace oly::memory
