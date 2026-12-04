// OLY · reflection —— 反思管线框架（06 §4 背景车道，滞后容忍）+ LLM 批化抽取。
// 提案映射（docs/14 §3 M2-7 / 提案 §6 M2 行）：
//   ① Reflection 层：反思任务的统一调度框架——任务分类、批化合并、确定性规则
//     任务与 LLM 任务分道，宿主不自转线程（调用方在 background 车道闲时驱动，
//     同 ScheduleHost 的 caller-driven 形态）。
//   ② LLM 批化抽取进 P3：事实抽取每 10 轮异步、一次调用合并 K 个会话分段——
//     FactExtractor 接口的实现方（网关 LLM）只见批，不见单轮。P3 车道纪律 =
//     绝不反压交互道：任务队列满则丢新件并计数（派生层，滞后无害可追平）。
//   ③ 产出落 P35 失效链：抽取事实 → LongTermEntry{kind=Fact, canonical SPO}
//     → memory::Store::submit_candidates；同 (owner,persona,S,P) 的既有有效
//     事实 → 新条 supersedes 旧条 id（确定性取代规则，ADD-only，不改历史）。
// 【接线状态】本模块生产**零消费者**（2026-12-05 核实：`grep oly/reflection` 只命中自身）。
//   "抽取 → submit_candidates"在本模块内部确实已实现，但生产路径上走的是
//   `session::extract_relation_facts`（确定性命名提及，不调 LLM）。两者不是同一件事：
//   本模块承接的是 **LLM 批化抽取**，需真实供应商接入 —— 那一步还没发生。
// 确定性纪律：抽取结果是"已记录的外部输入"（06 §5）——同一批分段喂同一
//   extractor 得同一事实集；宿主的取代裁决只依赖候选册的确定序（指纹序），
//   与投递顺序无关。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/memory/memory.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace oly::reflection {

// 抽取事实（extractor 的输出；confidence 随行——低置信进 candidate 态，
// 由 P35 双时态字段表达，不在本层二次裁决）。
struct SpoFact {
    std::string subject;
    std::string predicate;
    std::string object;
    double confidence = 0.0;
};

// 批化抽取的分段（一个会话的一个折叠窗）。
struct Segment {
    SessionId session;
    PrincipalId owner;     // 归属主体（A5：事实记"关于谁"）
    PrincipalId persona;   // 分册角色
    uint64_t to_seq = 0;   // 窗口末端位点（observed_seq 域）
    std::vector<uint64_t> source_seqs;   // 溯源（02 §5.2）
    std::string text;      // 分段文本（LLM 输入）
};

// LLM 批化抽取接口（P3 车道）。实现方 = 网关 LLM（换型点）；
// **一次 extract 调用 = 一次模型调用**（批化纪律由宿主保证，实现方只管批）。
// 失败 → 显式 error：整批分段保留待重试，绝不以半截结果入册。
class FactExtractor {
public:
    virtual ~FactExtractor() = default;
    virtual Result<std::vector<SpoFact>> extract(std::span<const Segment> batch) = 0;
};

struct Counters {
    uint64_t pushed = 0;         // 累计入队任务数
    uint64_t dropped = 0;        // 背景道满丢弃数（01 §3 优雅降级第一级）
    uint64_t llm_calls = 0;      // 批化后的模型调用数（抽取 + 批化摘要）
    uint64_t facts = 0;          // 成文入册事实数
    uint64_t superseded = 0;     // 触发的取代边数
    uint64_t summaries = 0;      // 场景摘要入册数
    uint64_t rule_tasks = 0;     // 规则任务分派数
};

class ReflectionHost {
public:
    // 反思任务分类（06 §4 表）。
    enum class Kind : uint8_t {
        AgendaRewrite,       // 日程重写（规则：廉价档；handler 承担）
        SceneSummary,        // 场景摘要（批化：每 30 轮，一次调用合并 K 段）
        FactExtraction,      // 事实抽取（批化：每 10 轮，SPO + 置信度 + 溯源）
        RelationUpdate,      // 关系更新（规则为主：sentiment 变化；handler 承担）
        ImportanceFeedback,  // 重要度反馈（规则：被引用 → store.touch）
    };

    struct Task {
        Kind kind{};
        SessionId session;
        PrincipalId owner, persona;
        uint64_t from_seq = 0, to_seq = 0;
        std::string text;                  // 抽取/摘要输入文本（规则任务可空）
        std::vector<uint64_t> source_seqs; // 溯源（批化后并集入册）
        std::vector<MemoryId> touched;   // ImportanceFeedback：本轮被引用的记忆
    };

    // 规则任务 handler（AgendaRewrite / RelationUpdate 走这里——规则为主、
    // 廉价档，无需 LLM）。kind + 原任务原样交付。
    using RuleHandler = std::function<void(const Task&)>;

    // 场景摘要折叠器（确定性：同输入 → 同摘要文本；M1-1 归纳器形态）。
    // 输入 = 批化合并后的 K 段文本；输出 = 摘要正文。
    using Summarizer = std::function<std::string(std::span<const std::string> texts)>;

    // 背景道容量（01 §3：满则丢新件计数；派生层滞后容忍，绝不反压交互道）。
    static constexpr std::size_t kQueueCap = 1024;

    bool push(Task&& t);
    bool push(const Task& t) { return push(Task(t)); }

    void set_rule_handler(Kind kind, RuleHandler h);
    void set_summarizer(Summarizer s) { summarizer_ = std::move(s); }

    // 闲时执行：caller 在 background 车道驱动。
    //   规则任务（Agenda/Relation）逐条分派 handler；
    //   ImportanceFeedback 逐条 store.touch（确定性回写）；
    //   批化任务（FactExtraction / SceneSummary）按 (session,owner,persona) 聚簇，
    //     每 ≤k_batch 段合并为**一次** extractor/summarizer 调用（06 §4 批化纪律）。
    //   抽取失败：整簇分段保留队列头部待重试（不丢、不半截入册）——返回 false。
    //   at_seq = 当前执行位点（observed_seq 域，取代裁决与重放一致）。
    // 返回本轮处理的任务数（含批内合并的成员任务）。
    std::size_t run_pending(memory::Store& store, FactExtractor& extractor,
                            std::size_t k_batch, uint64_t at_seq);

    std::size_t pending() const noexcept { return queue_.size(); }
    const Counters& counters() const noexcept { return counters_; }

private:
    // 取代裁决（确定性）：扫候选册找同 (owner,persona,S,P)、此刻有效、
    // 未被取代的既有事实 → 新条 supersedes 它。多条命中取指纹序最后一条
    // （= 候选册内最新；指纹序遍历与投递顺序无关）。
    MemoryId find_supersede_target(const memory::View& view,
                                           const PrincipalId owner,
                                           const PrincipalId persona,
                                           std::string_view subject,
                                           std::string_view predicate) const;

    std::deque<Task> queue_;
    RuleHandler agenda_, relation_;
    Summarizer summarizer_;
    Counters counters_;
};

}   // namespace oly::reflection
