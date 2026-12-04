// OLY · session —— 决策驱动（06 §3）：
//   感知（窗口特征派生）→ 数值估分（scoring 内核）→ 过阈值则装配提示板（06 §3.0，
//   Memory 槽 = 长期册召回，02 §5.3 召回规则；无召回源时槽缺席 = M0 形态）
//   → 网关通路 submit/pump → speak；失败走降级阶梯（06 §3.2）：
//   第一级语气储备（内置预生成台词）→ 第二级沉默事件化。
// M1-1 形态（注释即换型点）：单候选自评、无工具循环（≤3 轮属 M1）、关系/互惠特征
// 取常量（反思管线接管）；状态（精力/连续发言/EMA）不进快照，由拍序与事件流
// 确定性重导出（05 §5）。last_manifest 供测试与可观测（board_manifest，06 §3.0）。
#pragma once

#include "oly/config/config.hpp"
#include "oly/domain/domain.hpp"
#include "oly/exec/compute_pool.hpp"
#include "oly/gateway/gateway.hpp"
#include "oly/memory/memory.hpp"
#include "oly/relation/relation.hpp"
#include "oly/session/autonomy.hpp"
#include "oly/session/prompt_board.hpp"
#include "oly/session/scoring.hpp"
#include "oly/skill/skill.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace oly::session {

class ToolHost;   // P15/P17：工具宿主（toolhost.hpp；此头只持指针不展开）

struct DeliberationConfig {
    // 构造期默认运行面（effective 缺席时的兜底；E2.4 单源：驱动不回写本结构，
    // 每拍在栈上组装 view——effective 指针覆盖同名参数，热生效 = 直读）
    AttentionWeights weights{};
    ScoreConfig score{};
    uint32_t context_tokens = 4096;    // 提示板预算基准（模型上下文 × 预留系数在板内处理）
    // R7：提示板槽位预算（配置面覆盖点）。此前 assemble_board 调用**没传 budgets**，
    // 于是 config::Values::budgets 对行为零影响，而 content_id 仍声称"同 id 同行为"
    // ——这是"配了不生效"的典型：配置面承诺与实际钳制分叉。
    // 地板（Identity/Output）与上限（kSlotMax）由 assemble_board 内的 clamp_budgets
    // 统一裁决，这里只承载值，不重复校验。
    SlotBudgets budgets{};
    std::size_t window_size = 8;       // Recent 槽取最近 N 条
    const memory::Store* memory = nullptr;   // 长期召回源（空 = Memory 槽缺席）
    // 关系路派生索引源（空 = 第三路关闭）。返回不可变快照：索引随 View 换手
    // 在写者线程重建，读侧拿 shared_ptr 跨过整次召回（proposer 捕获 this）。
    std::function<std::shared_ptr<const relation::RelationIndex>()> relation_source;
    std::size_t recall_limit = 4;      // Memory 槽召回上限（06 §3.0 超预算按分截）
    // 技能目录（P17；空 = Skills 槽缺席）。只读**完整快照**：目录不完整时整槽退避
    // ——宁可告诉模型"没有技能"，也不给它一份半截清单去猜名字。
    const skill::Catalog* skill_catalog = nullptr;
    // 运行期旋钮的快照源（R19 热调）；空 = 进程内默认。每次装配取一份值快照，
    // 不在整轮决策中途重读——否则同一拍的 deadline/max_tokens 会前后不一致。
    std::function<config::Runtime()> runtime_source;
    const config::Effective* effective = nullptr;   // 生效配置直读指针（08 §1；注入面）
    // ── 饱和度反馈闭环（07 §4：自治频率是控制变量，不是静态参数）────
    quota::Ledger* quota_ledger = nullptr;   // 配额册（空 = 旁路；硬墙在网关）
    ContentId world_ref{};                   // 世界内容键（世界预算第二维度，09 §2）
    float sat_gain = 0.5f;                   // τ_speak 随饱和度上调增益：预算将尽 → 群体"今日话少"
};

// ── 08 §1：生效配置 → 运行面（**唯一映射点**）────────────────
// 为什么要抽成独立函数而不在 evaluate() 里直接拷：
//   配置面的承诺是"同 id 同行为"——如果某个
//   Values 字段没有在此接线，改它只会改 content_id、行为不变，
//   归因就是假的。集中在这里 + 用例逐字段探针（test_values_mapping），
//   新增字段时至少会在一处可见地面对完整清单。
// log_level 不在此映射：它是进程全局日志级别（末写者胜），不属会话行为面。
void apply_effective_values(const config::Values& v, DeliberationConfig& face);

// 行动解释（11 §5 的内核形态）：一次决策（发言或被记沉默）的全部归因原料。
// API 端点（10 §4.8）后续批经 runtime 组装下发；本形态供测试/审计/可观测。
struct DecisionTrace {
    uint64_t tick = 0;
    float attention = 0.0f, tau = 0.0f;
    float mention = 0.0f, topic = 0.0f, novelty = 0.0f, urgency = 0.0f;   // 特征表（06 §2.2）
    bool speak = false, fallback = false, silence_noted = false;
    std::string model;
    uint32_t tokens_in = 0, tokens_out = 0;
    BoardManifest manifest{};                  // board_manifest（06 §3.0 可解释性）
    std::vector<uint64_t> cited_seqs;          // 引用记忆的溯源 seq（02 §5.3 provenance）
    ContentId config_id{};                     // 生效配置（08 §1）
    // 本次花费归属的世界键（09 §2：世界 = 同 canon 会话族）。
    // 记在 trace 里而不是只喂网关：世界预算是"为什么这么说/为什么安静"的归因原料之一。
    ContentId world_ref{};
    // P19：网关五态 + 精确 err_type + 换号次数（explain 展开到"这次为什么失败/换了几个号"）
    gateway::ErrorClass error_class = gateway::ErrorClass::Success;
    std::string error_type;
    uint32_t switch_count = 0;
};

class DeliberationDriver final : public AutonomyDriver {
public:
    // reserve：语气储备库（06 §3.2：会话空闲拍预生成；M0 由构造方注入固定组）
    DeliberationDriver(domain::PrincipalId persona, gateway::Gateway& gw,
                       std::vector<std::string> reserve, DeliberationConfig cfg = {});

    TickOutcome on_tick(const TickContext& ctx) override;

    // E3.2：绑定网关域执行器后启用异步通路——provider 在网关 loop 执行，
    // 本会话 loop 只 co_await（B2）。未绑定时 async_tick 回退到同步 on_tick。
    void bind_gateway_executor(boost::asio::any_io_executor ex) noexcept {
        gw_exec_ = std::move(ex);
    }
    boost::asio::awaitable<TickOutcome> async_tick(const TickContext& ctx) override;

    // P34：回滚后重建——清掉残留归因（last_trace/last_manifest）并把评分状态
    // （精力/连击/冷却/活跃 EMA/储备游标）退回起点，使后续拍与首次经过时同构。
    void reset_for_rollback() override;

    // P12 取消：pause/断连 → 取消信号打断在途网关等待；返回 decision.attempt{cancelled}
    void cancel_inflight() override;

    // P2：驱动态随快照物化（docs/18 §5.3）。这四个数影响成本项、硬闸、τ 校准，
    // 且 energy 会写进提示板 state 槽——跨重启丢它们等于产出不同的 prompt。
    bool export_scoring(ScoringState& out) const override {
        out = ScoringState{energy_, streak_, cooldown_, activity_ema_};
        return true;
    }
    void import_scoring(const ScoringState& in) override {
        energy_ = in.energy;
        streak_ = in.streak;
        cooldown_ = in.cooldown;
        activity_ema_ = in.activity_ema;
    }

    // P15/P17 工具宿主挂接（非拥有；空 = 不启用闸，回文零裁决——既有黄金流不变）。
    // 就绪性（目录 complete + 声明非空）在每拍裁决时现查——目录刷新发生在拍间。
    void attach_tool_host(ToolHost* host) { tool_host_ = host; }

    // Wave 1：CPU offload 池（非拥有；空 = 召回在会话 loop 内联执行）。
    // 只用于**纯计算**（召回是只读不可变 View + 值语义入参）；装配/状态推进
    // 仍在本 loop——单写者域不被破坏。
    void attach_compute_pool(exec::ComputePool* pool) noexcept { compute_ = pool; }

    // 最近一次装配的提示板清单（06 §3.0 可解释性：槽位 token 实耗；测试/观测用）
    const BoardManifest& last_manifest() const noexcept { return last_manifest_; }
    // 最近一次决策的行动解释（11 §5：发言/沉默均可展开；审计·评测·客服共用）
    const std::optional<DecisionTrace>& last_trace() const noexcept { return last_trace_; }

private:
    // 决策中间特征（prepare 产出 / finish 消费；同步异步共享一份语义）
    struct Features {
        float mention = 0.0f, urgency = 0.1f;
        float topic = 0.0f, novelty = 1.0f;
    };
    TickOutcome degrade(const DeliberationConfig& face);   // 网关失败/拒绝 → 储备 → 沉默

    // 召回入参（值语义 + 不可变快照：可安全跨线程投计算池）。
    // 把"读会话态"与"跑召回"分开：前者在会话 loop，后者可 offload。
    struct RecallInputs {
        std::shared_ptr<const memory::View> view;
        std::shared_ptr<const relation::RelationIndex> relation;   // 空 = 关系路关闭
        domain::PrincipalId persona;
        std::vector<domain::PrincipalId> members;
        std::string query;
        uint64_t at_seq = 0;
        std::size_t limit = 0;
    };
    // 纯函数：只读 view，不碰任何会话状态（计算池的安全前提）。
    static std::vector<memory::Recalled> run_recall(const RecallInputs& in);
    // 本拍是否需要召回 + 入参（不触发召回本身）。
    std::optional<RecallInputs> recall_inputs(const TickContext& ctx,
                                              const DeliberationConfig& face) const;

    // 决策前置（一）：状态推进 + 感知估分 + 闸门。false = 本拍不装配板
    // （oc 已填降级/沉默，finish 仍须调用）。
    bool evaluate(const TickContext& ctx, DeliberationConfig& face, TickOutcome& oc, Features& f);
    // 决策前置（二）：板装配 + req 构造（召回结果由调用方给——同步内联或异步池化）。
    std::optional<gateway::CompletionRequest> assemble(
        const TickContext& ctx, const DeliberationConfig& face,
        std::vector<memory::Recalled>& hits, std::vector<uint64_t>& cited_seqs);
    // 决策后置：网关应答应用 + 状态推进 + trace + EMA（同步异步共享）
    void finish(const TickContext& ctx, const DeliberationConfig& face,
                const std::optional<gateway::Completion>& rep, TickOutcome& oc, const Features& f,
                std::vector<uint64_t> cited_seqs, bool gateway_engaged);

    // P08（M2-4）：模型可见即已记录——把即将提交给网关的提示板以 shadow 事实落盘。
    // 载荷 = tick + 提示板字节摘要 + manifest（used/truncated/total/budget）：
    // 同一 seq 重放必须得到同一摘要（"板字节一致"的可证伪形态）。
    // ctx.record_shadow 为空（测试座/未托管）时静默跳过——行为不变。
    void record_prepared(const TickContext& ctx, const Assembled& board);

    domain::PrincipalId persona_;
    gateway::Gateway& gw_;
    boost::asio::any_io_executor gw_exec_{};   // 未连接 = 同步通路（回退 on_tick）
    std::atomic<bool> cancel_requested_{false};   // P12：在途决策取消（断连/pause）
    DeliberationConfig cfg_;

    // 世界键派生（09 §2）：canon 的 ContentId。canon 不变则复用缓存，
    // 免得每拍对整段 canon 做 SHA-256。归会话 loop 单写者，无竞争。
    ContentId world_ref_of(const TickContext& ctx);
    std::string canon_seen_;
    ContentId world_seen_{};
    std::vector<std::string> reserve_;

    // 每主体评分状态（不进快照；重放重导出）
    float energy_ = 1.0f;
    float streak_ = 0.0f;
    uint32_t cooldown_ = 0;
    float activity_ema_ = 0.0f;
    std::size_t reserve_idx_ = 0;
    BoardManifest last_manifest_{};
    std::optional<DecisionTrace> last_trace_;
    ToolHost* tool_host_ = nullptr;   // P15/P17：工具宿主（空 = 不启用闸）
    exec::ComputePool* compute_ = nullptr;   // Wave 1：CPU offload（空 = 内联召回）
};

}   // namespace oly::session
