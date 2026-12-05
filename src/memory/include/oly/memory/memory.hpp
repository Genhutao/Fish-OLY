// OLY · memory —— 长期记忆管线（02 §5、03 §6 的 M1-1 确定性内核形态）。
// 两层模型：短期 WorkingSet 驻会话 loop、不落库（重放可重建，session 模块持有）；
// 本模块只管长期层 = 派生库：归纳候选（可整批重算）× 审阅覆盖（人工劳动永不丢失）。
//   生效视图 = 候选 × 覆盖；重建协议 = 重跑归纳 → 按 内容指纹 重新套用覆盖（02 §5.4）；
//   默认候选即生效（无人值守世界自治可引用），覆盖仅作人工修正面。
// M1-1 进程内单写者形态（同身份分片纪律）：写端（归纳/审阅）单线程，
//   读端经 atomic shared_ptr<const View> 无锁召回；候选派生自确定性归纳器（summarizer.hpp）。
// 换型点（注释即契约）：usearch 向量召回 / PG 归档（05 §8）/
//   归纳 worker 池与身份流 memory.review 事件化（03 §6）。
// （superseded 区间排除 = 失效链，见 LongTermEntry::supersedes）
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/memory/fact_shape.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace oly::memory {

enum class EntryKind : uint8_t {
    Fact = 1,     // SPO + 置信度 + valid 区间（M1-1 预留；归纳器仅产 Summary）
    Summary,      // 场景摘要（批化折叠）
    Episode,      // 情节（M1-2 网关批化归纳接管）
};

// 生效区间（流内 seq 域）：确定性裁决不碰墙钟，时效用 seq 表达；WallTime 仅信息性。
struct TimeRange {
    uint64_t from_seq = 0;
    uint64_t to_seq = ~0ull;   // 开放右端 = 至今有效

    constexpr bool covers(const uint64_t seq) const noexcept {
        return seq >= from_seq && seq <= to_seq;
    }
};

// 候选条目（02 §5.2）：不可变；审阅态不驻条目，驻覆盖层（生效视图 = 候选 × 覆盖）。
struct LongTermEntry {
    MemoryId id;                          // 内容寻址：指纹前 16 字节（02 §1 二元结构）
    PrincipalId owner;                    // 归属与该角色互动的主体（A5 裁决）
    PrincipalId persona;
    SessionId session{};                  // 源会话（M1-1 同流溯源；跨流 EventId 属 M2）
    std::vector<uint64_t> source_seqs;    // 溯源：折叠窗口内消息 seq（重建匹配键的一半）
    int card_version = 0;                 // 产生时的卡片"镜头"
    EntryKind kind = EntryKind::Summary;
    std::string content;
    double importance = 0.0;
    TimeRange valid{};                    // 冲突不覆盖，保留时效
    int generation = 0;                   // 归纳管线代数（重建按代整批重算）

    // ── 双时态（docs/05-memory.md）──────────────────────────────────────────────
    // ADD-only 失效链：既有条目一律不可变，新条目用 supersedes 指向被取代的旧条；
    // 反向 superseded_by 不落条目，由 View 在发布期派生（删库重建逐位一致）。
    // 时间旅行语义：后继"尚未观测"或"在查询位点已失效"时，旧条仍然权威——
    // 回看历史/回滚不被未来事实污染。
    double confidence = 1.0;      // 置信度 [0,1]：候选自身确定性（冲突不覆盖，双条并存）
    uint64_t observed_seq = 0;    // 观测位点（同 seq 域；裁决后继是否已生效）
    MemoryId supersedes{};        // 本条取代的旧条（nil = 不取代）

    // ── 衰减三细节 ──────────────────────────────────────────────────────────────
    // ① 衰减从 imp0 起算且**永不写回**：写回会让每次召回再衰减一次——越常被
    //   召回越快遗忘（自我强化），且把读路径变成写入方，破坏"删库重建逐位一致"。
    //   0 = 未启用衰减：按常量 importance 打分（既有条目语义不变）。
    double initial_importance = 0.0;
    // ② 重提刷新：最后被提及的位点（同 seq 域）。0 = 从未重提（回落 observed_seq）。
    //   旧事被重新提起即重新变"新"——近因取 max(observed_seq, last_seq)。
    uint64_t last_seq = 0;
    // ③ 标签：只做**零重合保底**——正文零关键词重合时凭标签浮到册底（不被相关性闸
    //   丢弃），但不压过任何正文命中；有正文命中时标签只加 base 的千分之一做 tie-break。
    //   标签**不入指纹**（内容寻址只算 sources+content）：标签是元数据，改它不改实体 id。
    std::vector<std::string> tags;
};

// 审阅覆盖操作（02 §5.4 / 03 §6：accept|edit|merge|delete|pin_importance）
enum class ReviewOp : uint8_t { Accept, Edit, Merge, Delete, PinImportance, Restore };

// 一条覆盖记录（03 §6 事件形态 memory.reviewed 的 M1-1 内存驻留；身份流事件化随落库批）
struct Review {
    ReviewOp op{};
    PrincipalId by{};         // 必须 = 目标候选的 owner（A5：归属主体方可审阅）
    std::string content;      // Edit/Merge 的人工修订文本
    MemoryId merge_with{};    // Merge 的对端候选（合并后对端隐藏）
    double importance = 0.0;  // PinImportance 的钉定值
};

// 覆盖册的**折叠态**（R21）：一条候选可叠加多种人工劳动（改文本 / 钉重要度 / 删除）。
// 位域而非互斥 op —— 否则 Edit→Delete→Restore 会因"整条替换"丢掉修订，
// Edit→Pin 会互相清空（两种正交的劳动不能共存）。
// 由 Review 事实按"只写自己的位"折叠（memory.cpp fold_review），可重放：
// 同一事实序列无论分几批到达，折叠结果逐位相同。
struct Overlay {
    bool deleted = false;                 // 生命周期位（Delete 置；Restore/Accept 清）
    std::optional<std::string> content;   // Edit / Merge 改写文本
    std::optional<MemoryId> merge_with;   // Merge 对端
    std::optional<double> importance;     // PinImportance
    ReviewOp last_op{};                   // 归因（读面 / explain）
};

// 覆盖状态（读面三态，映射 REST `state`）：active / deleted / merged。
enum class OverlayState : uint8_t { Active = 0, Deleted = 1, Merged = 2 };

// 重建匹配键（03 §6）：sources + content 的规范哈希——归纳重跑产出逐字节同候选，
// 覆盖即可重新挂接（人工劳动永不丢失）。
ContentId fingerprint(const LongTermEntry& e);

// 生效条目（召回返回）：候选 × 覆盖 折叠后的投影；provenance（溯源 seq + 卡片版本）
// 随条目自带——前端"为什么记得"可展开（02 §5.3）。
struct Recalled {
    MemoryId id;
    PrincipalId owner, persona;
    SessionId session;
    std::vector<uint64_t> source_seqs;
    int card_version = 0;
    EntryKind kind = EntryKind::Summary;
    std::string content;       // 覆盖后生效文本
    double importance = 0.0;   // PinImportance 钉定后生效重要度
    bool reviewed = false;     // 是否存在人工覆盖
    int generation = 0;

    // ── P35 双时态（派生自候选 + 发布期后继索引）──────────────────
    double confidence = 1.0;   // 候选置信度
    uint64_t observed_seq = 0; // 观测位点
    MemoryId superseded_by{};  // 取代本条的后继（nil = 无后继；供 explain "被哪条改写"）

    // ── P34 衰减（explain 可解释性）──────────────────────────────
    double effective_importance = 0.0;   // 衰减后实际参与打分的重要度（不写回条目）
    uint64_t last_seq = 0;               // 最后提及时点（重提刷新；0 = 未重提）
};

// 只读快照：写端 publish 整册重制后原子换手（候选/覆盖均低频，M1-1 规模下最简一致形态）。
class View {
public:
    // 召回（02 §5.3）：scope=(persona, P) 且 P ∈ members 才出册——不在座主体的
    // 私密记忆不可被引用（隐私 + 相关性）；Deleted 不召回；valid 不覆盖 at_seq 不召回；
    // P35 失效链：已被"此刻有效且已观测"的后继取代的条不召回（时间旅行语义）；
    // 打分 = Q16.16 定点五信号融合（P06：关键词 0.3 / 重要度 0.4 / 近因 0.1 /
    // 置信 0.1 / 溯源密度 0.1），整数比较降序取 limit；平分按内容指纹序（确定性）；
    // 零重叠且无标签且未钉定（pin）不入册——importance 只加权，不豁免相关性；
    // pin 是唯一强制浮现通道（向量双召回 → MMR 去重 = usearch 接入后的换型点）
    //
    // P34 三细节在打分内生效（默认关闭，历史条目行为不变，黄金逐字节一致）：
    //   ① initial_importance>0 → 重要度信号取 imp0×衰减(at_seq−last)，**不写回**；
    //   ② last_seq>0 → 近因信号取 max(observed_seq,last_seq)（重提刷新）；
    //   ③ tags 命中 → 零正文重合时保底入册；有正文重合时仅 +base/1000 微调。
    //
    // N4 纪律：作用域（persona + 在座主体）是**硬过滤**，先于融合执行且不参与加权——
    // 任何权重都不得让不在座主体的记忆浮现（零泄露）。顺序在实现里逐段可读。
    //
    // 关系路（可选召回通道）：`relation` 非空时，
    //   闭包按查询返回候选下标集（entries_ 指纹序），与标签
    //   **同构的零重合保底**：凭实体命中可以越过相关性闸入册（正文零重合的事实
    //   仍可被关系路召回），但只加 base/1000 微调做同量级内 tie-break——五信号
    //   融合本身不动（往融合里加第 6 信号会改变全部既有名次，破坏黄金逐字节一致）。
    //   nullptr（默认）= 关闭，既有召回路径逐位不变。
    using CandidateProposer = std::function<std::vector<std::size_t>(std::string_view query)>;
    void recall(const PrincipalId persona, std::span<const PrincipalId> members,
                std::string_view query, uint64_t at_seq, std::size_t limit,
                std::vector<Recalled>& out,
                const CandidateProposer* relation = nullptr) const;

    // 关系路派生索引与外部归档的读面：候选册发布期冻结（指纹序稳定遍历，
    // N2"派生索引删库重建逐位一致"的确定性前提）。只读暴露，不改不可变纪律。
    std::size_t entry_count() const noexcept { return entries_.size(); }
    const LongTermEntry& entry_at(std::size_t i) const noexcept { return entries_[i]; }
    // R1 有效视图观测面：当前观测点下已被有效后继取代的条目数。这些条目不进
    // 召回索引（publish 成本 ∝ 有效数），但仍在 entries_ 供时间旅行。
    std::size_t dormant_count() const noexcept { return dormant_.size(); }

    // ── 候选读面（REST 列表 / 审阅前取 target）─────────────────────────
    // 审阅需要"内容指纹"作为 target，而指纹是发布期算好的内部量——没有读面，
    // 调用方就只能猜。这里只暴露不可变量的只读投影，不改变召回语义。
    const ContentId& fingerprint_at(const std::size_t i) const noexcept { return fps_[i]; }
    // 当前观测点是否仍然权威（被后继取代的条目不进列表：它们属时间旅行考古层）
    bool active_at(const std::size_t i) const noexcept {
        const auto it = std::lower_bound(dormant_.begin(), dormant_.end(),
                                         static_cast<uint32_t>(i));
        return it == dormant_.end() || *it != static_cast<uint32_t>(i);
    }
    // 是否存在人工覆盖（reviewed 标记，与 recall 的 Recalled::reviewed 同源）
    bool reviewed_at(const std::size_t i) const noexcept {
        if (i >= fps_.size()) return false;
        const auto it = std::lower_bound(overlays_.begin(), overlays_.end(), fps_[i],
                                         [](const auto& a, const ContentId& b) {
                                             return a.first < b;
                                         });
        return it != overlays_.end() && it->first == fps_[i];
    }

    // 生效文本 / 重要度（候选 × 覆盖）。读面必须展示审阅结果，否则"改了看不见"——
    // 与 state 三态是同一类缺口（D3 的延伸）。返回视图内存储的引用，生命周期随 View。
    std::string_view effective_content_at(const std::size_t i) const noexcept {
        if (i >= entries_.size()) return {};
        if (const auto* ov = overlay_for(i); ov != nullptr && ov->content.has_value()) {
            return *ov->content;
        }
        return entries_[i].content;
    }
    double effective_importance_at(const std::size_t i) const noexcept {
        if (i >= entries_.size()) return 0.0;
        if (const auto* ov = overlay_for(i); ov != nullptr && ov->importance.has_value()) {
            return *ov->importance;
        }
        return entries_[i].importance;
    }

    // 覆盖状态（R21 读面三态）：active / deleted / merged。
    // 合并对端只能扫覆盖册（absorbed 由 merge_with 派生）；只读面低频调用，
    // 不进召回热路径。越界/无覆盖 = active。
    OverlayState state_at(const std::size_t i) const noexcept {
        if (i >= entries_.size()) return OverlayState::Active;
        if (i < fps_.size() && !fps_[i].is_nil()) {
            const auto it = std::lower_bound(overlays_.begin(), overlays_.end(), fps_[i],
                                             [](const auto& a, const ContentId& b) {
                                                 return a.first < b;
                                             });
            if (it != overlays_.end() && it->first == fps_[i] && it->second.deleted) {
                return OverlayState::Deleted;
            }
        }
        for (const auto& [fp, ov] : overlays_) {
            (void)fp;
            if (ov.merge_with.has_value() && *ov.merge_with == entries_[i].id) {
                return OverlayState::Merged;
            }
        }
        return OverlayState::Active;
    }

    // ── 结构层读面（B1：结构 = 语法，docs/05-memory.md）───────────────────────
    // 形状与 entries_ 下标对齐；非 SPO 文本（Summary）parsed=false。只读投影，
    // 生命周期随 View：视图内的 string_view 指向本 View 的 entries_/overlays_，
    // 两者装配后不再变更（publish 后整册冻结）。
    FactShape shape_at(const std::size_t i) const noexcept {
        return i < shapes_.size() ? shapes_[i] : FactShape{};
    }
    // 当前观测点下进入结构索引的条数（= 可解析的 alive Fact 数，观测用）。
    std::size_t structured_count() const noexcept { return structured_; }
    // 实体字典规模（S 与 O 双侧；观测用）。
    std::size_t entity_key_count() const noexcept { return by_entity_.size(); }
    // 谓词键规模（观测用）。
    std::size_t predicate_key_count() const noexcept { return by_sp_.size(); }

    // 结构查询：at_seq 位点上 (S,P) 的权威取值集（候选下标，升序）。
    // 判据与 recall **同源**（scope + valid + 删除/并入 + 失效链），不另写一套：
    //   任何结构读面都是召回语义的投影，两处各写必然漂移（memory.cpp:113 的教训）。
    // 时间旅行：at_seq 早于当前最大观测点时补扫 dormant_（与 recall 慢路径同构）。
    // 带 persona/members 是硬要求（N4 零泄露）：结构查询不得绕过作用域。
    std::vector<std::size_t> as_of(std::string_view subject, std::string_view predicate,
                                   PrincipalId persona, std::span<const PrincipalId> members,
                                   uint64_t at_seq) const;

    // 实体命中（S 或 O 双侧）的候选下标，作用域/时效/覆盖/失效链过滤同 as_of。
    std::vector<std::size_t> entries_with_entity(std::string_view entity, PrincipalId persona,
                                                 std::span<const PrincipalId> members,
                                                 uint64_t at_seq) const;

    // 同 (owner, persona, S, P) 的**链尾**事实 id（nil = 无目标）。
    // 供 supersede 裁决：取代链成链时新事实应指向链尾，中间节点由 succ_ 派生。
    // 与旧实现（全册 O(N) 扫描取指纹序最后一条）等价——by_sp_ 的下标列表本身
    // 就是 entries_ 指纹序的升序子序列，故"取最后一条"= 倒序首个匹配。
    MemoryId latest_by_sp(PrincipalId owner, PrincipalId persona, std::string_view subject,
                          std::string_view predicate) const;

private:
    friend class Store;
    // 按条目下标取覆盖（无覆盖/失效条/越界 → nullptr）。读面低频，不进召回热路径。
    const Overlay* overlay_for(const std::size_t i) const noexcept {
        if (i >= fps_.size() || fps_[i].is_nil()) return nullptr;
        const auto it = std::lower_bound(overlays_.begin(), overlays_.end(), fps_[i],
                                         [](const auto& a, const ContentId& b) {
                                             return a.first < b;
                                         });
        return (it != overlays_.end() && it->first == fps_[i]) ? &it->second : nullptr;
    }

    // P35 失效链裁决（时间旅行语义）：顺着后继链看"查询位点此刻是否已有有效后继"。
    // 后继必须已观测（observed_seq ≤ at_seq）才可能取代；若该后继在 at_seq 已失效，
    // 继续上溯（更后面的后继若有效，同样意味着旧事实已过时）。链过长/成环 → 保守
    // 判为"未抑制"：宁可召回旧条，也不静默丢事实。
    // 召回与结构读面**共用这一份**（两处各写必然漂移）。
    bool superseded_at(const LongTermEntry& e, uint64_t at_seq) const noexcept;

    // 结构读面的下标是否可见：作用域（persona + 在座 owner）+ valid + 未删除/未并入
    // + 未被有效后继取代。与 recall 的 ①② 硬过滤逐条对应。
    bool structural_visible(std::size_t i, PrincipalId persona,
                            std::span<const PrincipalId> members, uint64_t at_seq,
                            const std::vector<MemoryId>& absorbed) const;

    // 取某下标的结构形状。alive 条走发布期预计算结果；失效条（时间旅行补扫）现算：
    // 指纹留空 → 现场算指纹找覆盖，再解析生效文本（覆盖极少，慢路径可接受）。
    FactShape shape_for(std::size_t i) const;

    std::vector<LongTermEntry> entries_;                          // 候选全册（指纹序稳定）
    std::vector<std::pair<ContentId, Overlay>> overlays_;         // 覆盖册折叠态（含待挂）
    // E2.6 召回预计算（docs/04-engineering.md）：与 entries_ 下标对齐的码点二元组集合。
    // 发布时整册一次算好（写侧低频），召回时不再逐候选重算 bigram（读侧每拍每角色）。
    // 被 Edit/Merge 覆盖改写内容的候选仍按改写后内容现算（覆盖极少，见 recall）。
    std::vector<std::unordered_set<uint32_t>> grams_;
    // P34：标签二元组（与 entries_ 下标对齐；空标签 = 空集 → 零成本短路）
    std::vector<std::unordered_set<uint32_t>> tag_grams_;
    // 指纹预计算（与 entries_ 下标对齐）。fingerprint 只依赖不可变的
    // session+source_seqs+content，但 recall 不能在每次召回时对候选重算 SHA-256。
    // 发布期算一次、召回只读——与 grams_ 完全同构的写侧/读侧分工。
    // 规模实测（1 万条 / 50 轮，Debug）：91.7ms → 34.9ms，2.63×；语义逐位不变。
    std::vector<ContentId> fps_;

    // 发布期倒排表：码点二元组 → 命中该二元的候选下标（升序、无重复）。
    // 内容二元组与标签二元组共用一张表——相关性闸只看"有无重合"，
    // 打分仍分别读 grams_/tag_grams_，因此名次逐位不变。
    // 召回从"遍历全册"变为"只枚举查询二元组命中的候选"：
    //   全量扫描 O(N)；倒排枚举 O(命中数 + 查询二元组数)。
    // 4 线程并发实测：无锁竞争但每线程仍付全册成本 → 根因是扫描本身。
    std::unordered_map<uint32_t, std::vector<uint32_t>> postings_;
    // 零重合保底通道的候选下标（发布期从覆盖册推算，与 entries_ 同序）：
    //   rewritten_：Edit/Merge 改写正文 → grams_ 不再代表实际内容，须兜底纳入现算；
    //   pinned_   ：PinImportance → 无重合也放行。
    //  relation 结果在召回期按 proposer 动态并入，不进快照。
    std::vector<uint32_t> rewritten_;
    std::vector<uint32_t> pinned_;
    // R1 有效视图：在**当前观测点**已被有效后继取代的条目下标（升序）。
    // 这些条目仍留在 entries_（P35 时间旅行：回看早于取代位点时仍权威），但
    // 不进 grams_/fps_/postings_ —— publish 成本与"有效条目数"成正比，而非全册。
    // 残窗每消息入册会让册线性增长；不这样做的话热点是 publish 的整册 SHA-256。
    std::vector<uint32_t> dormant_;
    uint64_t max_observed_seq_ = 0;   // 条目最大 observed_seq（时间旅行慢路径判据）

    // P35 派生索引（发布期一次构建，与候选册同序 → 删库重建逐位一致）：
    //   id_index_：MemoryId → entries_ 下标（走失效链需要按 id 取条目）
    //   succ_    ：被取代条 → 取代它的条（同一旧条被多条声明取代时，取观测位点
    //              更大者，同点取 uid 更大者——确定性裁决，与投递顺序无关）
    std::map<MemoryId, std::size_t> id_index_;
    std::map<MemoryId, MemoryId> succ_;

    // B1 结构层（发布期派生，只读投影——不写回条目、不进指纹、不新增事件）：
    //   shapes_    ：与 entries_ 下标对齐的解析结果（失效条留 parsed=false）
    //   by_sp_     ：(S,P) → 候选下标；map 保证字典序确定遍历（N2 重建一致）
    //   by_entity_ ：实体（S 与 O 双侧）→ 候选下标；O 与 S 相同时只记一次
    // 只收 alive 条目：与 grams_/fps_ 同纪律，publish 成本 ∝ 有效数。
    // string_view 只指向**本 View 自己的** entries_/overlays_（docs/05-memory.md U7 已写死的前提）：
    // View 是不可变快照，装配完成后两个容器都不再改写（新一轮 publish = 另一个 View
    // 实例，不会原地拓展已发布的那份）。想"就地更新册目"的改动会把它们变成悬垂引用。
    std::vector<FactShape> shapes_;
    std::map<std::pair<std::string, std::string>, std::vector<uint32_t>> by_sp_;
    std::map<std::string, std::vector<uint32_t>> by_entity_;
    std::size_t structured_ = 0;
};

// 长期记忆册（单写者）：归纳候选批写入 + 人工覆盖 + 原子快照发布。
class Store {
public:
    Store() = default;

    // 归纳候选批写入（06 §4：批化、滞后无害；幂等 = 同指纹候选去重）。
    // 返回实际新增数。
    std::size_t submit_candidates(std::span<const LongTermEntry> batch);

    // 人工覆盖（02 §5.4）：by 必须 = 目标候选 owner；目标不存在 → 记"待挂"
    // （重建协议：候选恢复后覆盖自动复效——人工劳动永不丢失）。
    Result<void> review(const ContentId& target, const Review& r);

    // P34 ② 重提刷新：条目被再次提及 → 记最后提及时点（只前进不后退）。
    // 只动 last_seq 这一元数据字段，不改内容/指纹/失效链——ADD-only 纪律不受影响。
    // 返回 false = 册内无此 id（静默忽略：重提可能指向已 GC 的旧条）。
    bool touch(const MemoryId& id, uint64_t at_seq);

    // P34 ② 回滚回退：时间线重置到 at_seq 后，所有"未来"的重提都失效——
    // last_seq > at_seq 的条目回落（≤ observed_seq 时归零 = 取 observed_seq）。
    // 不做此步的话，回滚后 explain 会继续显示已撤回的提及，近因分也停在未来。
    // 返回被回退的条目数。
    std::size_t rewind(uint64_t at_seq);

    // 发布只读快照（整册重制 → 原子换手；写端单线程调用）。
    void publish();

    // ── 容量治理（docs/04-engineering.md 边界③）────────────────────────────────
    // 残窗每追加一条消息就入册一条新指纹（旧条靠失效链隐藏），册随消息线性增长。
    // R1 让 publish 不再为失效条付成本，但**内存**仍是 O(消息数)。这里给上界：
    // 条目数超过 capacity 时，从**失效条**里按 observed_seq 由旧到新丢弃（丢到
    // 3/4 容量，避免每追加一条就触发一次）。活跃条目一条不丢——那是当前记忆。
    //
    // 失效条是"时间旅行"的考古层，GC 后只保证**保留窗内**可回看：窗外回看会少召回
    // （绝不错误召回）。丢弃必须沿失效链**从最旧端成段丢弃**：若丢掉新条而留下旧条，
    // 旧条失去取代者就会"复活"进召回——这是 GC 唯一的正确性陷阱，见实现。
    //
    // capacity = 0 关闭（默认：测试/直连形态行为不变）。
    void set_capacity(std::size_t capacity) noexcept { capacity_ = capacity; }
    std::size_t capacity() const noexcept { return capacity_; }
    // 立即治理到 max_entries 以下；返回丢弃条数。publish 会在超容量时自动调用。
    std::size_t collect(std::size_t max_entries);

    std::shared_ptr<const View> view() const noexcept { return view_.load(std::memory_order_acquire); }

    std::size_t candidate_count() const noexcept { return entries_.size(); }
    // 累计提交条数（含被去重的）：观测"本次装配到底折了多少条"的直接读数。
    // R10 加速路径只提交残窗（≤ 1 条），全量重建则是整段历史——两者
    // 最终册内容相同，只能用这个计数器区分"快路径真的生效了"。
    std::size_t submitted() const noexcept { return submitted_; }
    std::size_t overlay_count() const noexcept { return overlays_.size(); }

    // 只读观测：本次 publish 实际重算的**有效条目**数。
    // 计数对象 = 缓存未命中/失效而重新生成 bigram / tag-bigram / 指纹 /
    // 结构形状偏移的条目；复用缓存与倒排等索引容器的确定性重建不计。
    // 每次 publish 开头清零（统计"某次 publish"，不是累计值）；单写者，无锁。
    std::size_t derived_recomputations() const noexcept { return derived_recomputations_; }

    // 重建协议（02 §5.4 / 03 §6）：归纳重跑的新候选 + 既有覆盖 → 新 Store。
    // 覆盖原册全量携带（匹配不上的保留待挂）。纯函数：不触碰 this。
    static std::unique_ptr<Store> rebuild(std::span<const LongTermEntry> candidates,
                                          std::span<const std::pair<ContentId, Review>> overlays);

    // ── R10 册落盘（docs/04-engineering.md：启动加速，不是第二真相源）────────
    // 导出 = **全册**（含失效条：时间旅行回看要它们）+ 逐条指纹。
    // 指纹跟着走是为了加载时不必重算 SHA-256；正确性由"写读同一编解码
    // + 往返用例逐位校验"保证，而不是靠运行时重算兜底。
    // 导出不会做 publish（只读）；落盘时机在停机确定无写入。
    std::vector<std::pair<ContentId, LongTermEntry>> export_entries() const;

    // 装配期采用已落盘册（指纹由调用方给出）：按指纹序插入、同指纹去重，
    // 然后整册 publish 一次。与 submit_candidates 的序不变量一致
    // （entries_ 按指纹升序→重建逐位一致照旧成立）。
    void adopt(std::vector<std::pair<ContentId, LongTermEntry>> items);

    // 覆盖判定（R10）：该会话 × 该 persona 在册里的最大观测位点。
    // 会话末条消息的 seq ≤ 它 ⇒ 整段历史已折过（可跳过重放）。
    // 不另存水位表：多一份水位就多一份可能与册不一致的状态。
    uint64_t covered_seq(SessionId session, PrincipalId persona) const;

private:
    // ── 发布期派生缓存（写端单线程；只驻 Store，不进 View，不改事件协议）──────
    // 键 = 候选内容指纹（提交期算一次）+ 生效内容/重要度/标签/覆盖位。
    // 这些就是发布期派生的全部输入：Edit/Merge 改文 → gram/形状重算；
    // Pin 改重要度 → 键变即重算；标签变 → tag gram 重算；删除/并入 → 键变。
    // last_seq / initial_importance 只影响召回期打分（现场算），不进键——
    // touch() 不该把整条派生打回重算。缓存缺失/不一致一律退化为重算。
    struct DerivedKey {
        ContentId candidate_fp{};
        std::string effective_content;
        double effective_importance = 0.0;
        EntryKind kind = EntryKind::Summary;
        std::vector<std::string> tags;
        bool deleted = false;
        std::optional<MemoryId> merge_with;
        friend bool operator==(const DerivedKey&, const DerivedKey&) = default;
    };
    struct DerivedShape {
        // 形状文本不跨快照持有：只存相对"生效文本"的偏移，发布期在 View 自己的
        // entries_/overlays_ 上重取 string_view（避免旧册被换下后悬垂）。
        std::size_t subject_off = 0, subject_len = 0;
        std::size_t predicate_off = 0, predicate_len = 0;
        std::size_t object_off = 0, object_len = 0;
        ObjType otype = ObjType::Literal;
        bool parsed = false;
    };
    struct DerivedValue {
        std::unordered_set<uint32_t> grams;
        std::unordered_set<uint32_t> tag_grams;
        ContentId fp{};                 // 必须 == DerivedKey::candidate_fp；否则判损坏重算
        DerivedShape shape{};
    };
    struct DerivedKeyHash {
        std::size_t operator()(const DerivedKey& k) const noexcept;
    };

    std::vector<LongTermEntry> entries_;   // 指纹升序（稳定遍历 → 确定性召回）
    std::vector<std::pair<ContentId, Overlay>> overlays_;
    // 与 entries_ 对齐的候选指纹：提交期算出，只为派生缓存键服务；
    // 不是第二真相源——长度失配时 publish 全量重算兜底。
    std::vector<ContentId> candidate_fps_;
    std::unordered_map<DerivedKey, DerivedValue, DerivedKeyHash> derived_cache_;
    std::size_t derived_recomputations_ = 0;   // 本次 publish 实际重算条数
    std::size_t capacity_ = 0;             // 条目数上界（0 = 不限）
    std::size_t submitted_ = 0;            // 累计提交条数（观测面；单写者，无需原子）
    std::atomic<std::shared_ptr<const View>> view_;
};

}   // namespace oly::memory
