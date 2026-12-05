// OLY · session —— 自治驱动接口（06）：角色自主行为的会话侧入口。
// 每拍一次 on_tick(TickContext)：感知 → 驱动内部估分/决策 → TickOutcome。
// M0 双实现：ScriptedDriver（确定性脚本，黄金回放种子）/ DeliberationDriver
// （感知 → 数值估分 → 提示板 → 网关 → 降级阶梯，见 deliberation.hpp）。
#pragma once

#include "oly/core/id.hpp"
#include "oly/domain/domain.hpp"
#include "oly/gateway/credential_pool.hpp"   // P19 五态（轻量头：不含 asio/供应商实现）
#include "oly/session/scoring_state.hpp"     // P2：驱动态随快照物化
#include "oly/tool/tool_gate.hpp"            // P15/P17：回文闸结果随 TickOutcome 携带

#include <boost/asio/awaitable.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace oly::session {

// 一拍的感知输入（06 §2：感知 = 事实事件与 tick；瞬态信令不入流、不参与打分）。
// 窗口直接引用领域投影（E2.1 单源：感知缓冲已退化为投影上的索引区间，无拷贝驻留）。
struct TickContext {
    uint64_t tick = 0;
    uint64_t virtual_tick = 0;       // P32：虚拟拍号（∫rate dt）；tick 仍是物理拍号
    uint64_t now_ms = 0;             // 墙钟位（拍泵注入；配额桶/熔断时钟的确定性来源）
    uint64_t stream_key = 0;
    domain::DomainRegistry* registry = nullptr;   // 领域引用（卡片头/属主查询）
    const domain::Session* session = nullptr;
    std::span<const domain::Msg> window;        // 最近窗口（供 Recent/novelty）
    std::span<const domain::Msg> new_messages;  // 上一拍以来的尾部（供 mention/topic/urgency）

    // 模型可见即已记录。
    // 驱动在调用模型之前，把"即将交给模型的提示板"以 shadow 事实落盘——模型调用
    // 失败、崩溃或被取消时，仍能回答"模型当时看到了什么"（审计/复现/回归归因）。
    // 空 = 未接线（测试座/自管形态）：驱动跳过记录，行为不变。
    std::function<void(std::string type, std::vector<std::byte> payload)> record_shadow;
};

struct TickOutcome {
    bool speak = false;
    bool silence_noted = false;   // 沉默事件化（06 §2.4）：autonomy.silent
    bool fallback = false;        // 语气储备兜底（06 §3.2 第一级）
    bool cancelled = false;       // P12：在途决策被取消（断连/pause），不伪造完成
    std::string text;
    float attention = 0.0f;       // decision.recorded 雏形（M1 补全 board_manifest/引用记忆）
    float tau = 0.0f;
    std::string model;            // 非空 → 运行时记 decision.recorded（ScriptedDriver 不记）
    uint32_t tokens_in = 0;
    uint32_t tokens_out = 0;
    ContentId config_id{};        // 生效配置 ContentId（08 §1：行为精确归因到参数值）
    // 五态观测：网关失败分桶 + 精确二级类型 + 换号次数。
    // 成功也记（class=Success, type="ok"）——"五态之和 = 完成数"在 explain 侧可对账。
    gateway::ErrorClass error_class = gateway::ErrorClass::Success;
    std::string error_type;
    uint32_t switch_count = 0;

    // BYOM / 网关来源归因：外部应答的不确定性必须落成事实（docs/03 §2）。
    // 三字段取自 Completion，随 decision.recorded 尾部落盘；重放只读事实，
    // 绝不重新发起模型请求。credential_id=0 表示网关内置路径未用凭据池。
    uint64_t request_ref = 0;    // 网关请求号（BYOM 回包与 submit 的关联键）
    bool remote = false;         // true = 客户端执行（BYOM），false = 服务器内置 provider
    uint64_t credential_id = 0;  // 实际服务的凭据（成本归因）

    // P15/P17：回文闸结果（未接宿主 / 声明空 / 目录未就绪 = 恒空）。
    // accepted = 过三道闸可入命令队列的调用（ToolInvoke 走 NextStep）；
    // dropped  = 坏调用（调用方落 tool_call.dropped shadow 事实，零入队）。
    std::vector<tool::ToolCall> tool_calls;
    std::vector<tool::DroppedCall> tool_dropped;
};

class AutonomyDriver {
public:
    virtual ~AutonomyDriver() = default;
    virtual TickOutcome on_tick(const TickContext& ctx) = 0;

    // E3.2：异步决策接口（网关 co_await 形态）。默认回退到同步 on_tick——
    // ScriptedDriver / 测试座无需 io_context；覆写方（DeliberationDriver）
    // 在独立网关 loop 上执行 provider，会话 loop 只 co_await（B2）。
    virtual boost::asio::awaitable<TickOutcome> async_tick(const TickContext& ctx) {
        co_return on_tick(ctx);
    }

    // P2：驱动态的导出/回灌（随快照物化，见 docs/04-engineering.md）。
    // 默认 false = 本驱动无驱动态（脚本座/测试座）——快照不为它写条目，
    // 恢复时也不会给它编一个"满血"状态。
    virtual bool export_scoring(ScoringState& /*out*/) const { return false; }
    virtual void import_scoring(const ScoringState& /*in*/) {}

    // 回滚后重建——投影按有效时间线回退时，驱动态必须一起回退，
    // 否则"按同一 manifest 重建"不成立：残留的 trace/manifest 会把已撤回的决策
    // 继续当作当前归因供 explain，EMA/精力也会让后续拍与首次经过时不同。
    // 无状态驱动（ScriptedDriver 由 tick 推导）默认无操作。
    virtual void reset_for_rollback() {}

    // P13/P12：导演暂停 → 取消在途决策（不开新 turn 的语义落在会话侧；
    // 已在飞的那一步必须收口，否则 pause 之后照样落一条 decision.recorded）。
    // 默认无操作（同步驱动没有"在途"概念）。
    virtual void cancel_inflight() {}
};

// 确定性脚本驱动：每 every 拍说一句（offset 错峰），说完即沉默。
// start_tick 供重启续演（05 §5：驱动进度由 tick 确定性推导，不进快照）。
class ScriptedDriver final : public AutonomyDriver {
public:
    ScriptedDriver(std::vector<std::string> lines, uint64_t every, uint64_t offset,
                   uint64_t start_tick = 0)
        : lines_(std::move(lines)), every_(every == 0 ? 1 : every), offset_(offset % every_) {
        for (uint64_t t = 1; t <= start_tick && next_ < lines_.size(); ++t) {
            if (t % every_ == offset_) ++next_;
        }
    }

    TickOutcome on_tick(const TickContext& ctx) override {
        TickOutcome oc;
        if (next_ >= lines_.size() || ctx.tick % every_ != offset_) return oc;
        oc.speak = true;
        oc.text = lines_[next_++];
        return oc;
    }

private:
    std::vector<std::string> lines_;
    uint64_t every_;
    uint64_t offset_;
    std::size_t next_ = 0;
};

}   // namespace oly::session
