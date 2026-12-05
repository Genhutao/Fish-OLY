// OLY · session · 命令解释（explain）——"这条命令/这一拍到底发生了什么"的只读折叠器。
//
// 定位：决策与在场归因的**唯一真相源是事件流**（decision.recorded /
// presence.mode_changed / cmd.denied）。因此解释不是"另存一份调试日志"，而是
// 把同一批事件按 command_id 聚合并解码。这带来两个硬约束：
//   ① 只读：不触碰会话 loop 的状态机（DeliberationDriver 的 last_trace 是**当前拍**
//      的私有态，跨拍/跨重启都不可靠，且跨线程读是竞争）；
//   ② 诚实：载荷字段不全（旧事件缺追加字段）时置 absent/默认，**不编造**。
//
// 时间旅行同理：解释某条历史命令，就用那条命令自己的事件——不用"当前配置"或
// "当前状态"去解释过去（P22 的制品教训：绝不用当前版本解释旧决策）。
#pragma once

#include "oly/core/id.hpp"
#include "oly/events/envelope.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace oly::session {

// 一次决策的归因（decision.recorded 的解码结果）。
// attention/tau 用定点 4 位小数编码（写端 q4 = v×10000），这里还原为浮点。
struct DecisionAttribution {
    std::string model;
    bool speak = false;
    bool fallback = false;
    uint32_t tokens_in = 0;
    uint32_t tokens_out = 0;
    float attention = 0.0f;
    float tau = 0.0f;
    ContentId config_id{};
    // ── 追加字段（P19/P32/P22）：旧事件可能没有，缺则保持默认 ──────────
    bool has_outcome_fields = false;   // 尾部是否成功解出（区分"成功"与"字段缺失"）
    uint8_t error_class = 0;
    std::string error_type;
    uint32_t switch_count = 0;
    uint64_t virtual_tick = 0;
    ContentId artifact_set_hash{};
    // ── BYOM / 网关来源归因（第四批追加字段）：旧事件可能没有，缺则保持默认 ──
    bool has_source_fields = false;    // 是否成功解出来源尾字段（独立于五态标记）
    uint64_t request_ref = 0;          // 网关请求号（BYOM 回包关联键）
    bool remote = false;               // true = 客户端执行（BYOM）
    uint64_t credential_id = 0;        // 实际服务凭据（0 = 未用池 / 未知）
};

// 在场模式迁移（presence.mode_changed）：mode + 人类可读原因 + 绝对虚拟拍号。
struct PresenceAttribution {
    uint8_t mode = 0;
    std::string mode_name;
    std::string reason;
    uint64_t virtual_tick = 0;
};

// 拒绝归因（cmd.denied）：载荷只有 reason（形如 "quota:lease-denied"），
// 阶段名已编码在 reason 前缀里。
struct DenialAttribution {
    std::string reason;
};

struct ExplainTimelineEntry {
    uint64_t seq = 0;
    uint64_t tick = 0;
    std::string type;
};

// 一条命令的完整解释。found=false = 给定窗口内没有该命令的事件
// （调用方须能区分"没扫到"与"扫到了但无归因"）。
struct CommandExplanation {
    CommandId command{};
    bool found = false;
    std::vector<ExplainTimelineEntry> timeline;
    bool has_decision = false;
    DecisionAttribution decision;
    bool has_presence = false;
    PresenceAttribution presence;
    bool has_denial = false;
    DenialAttribution denial;
};

// 从一批事件里聚合某条命令的解释。纯函数：无时钟、无全局状态、可分批复算。
// 事件须按 seq 升序（段存储 read_range 的自然顺序）；乱序时取**最后一条**同类型
// 事件——同一命令多次决策时，最后一次才是有效归因。
CommandExplanation explain_command(std::span<const events::EventEnvelope> events,
                                   const CommandId& command);

}   // namespace oly::session
