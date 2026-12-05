// OLY · session —— 运行期增量反思（docs/04-engineering.md M2）。
//
// 设计要点（为什么不能"每 N 拍折一次"）：
//   记忆是事实流的**确定性派生**，不单独持久化。若按墙钟/拍数触发折叠，
//   同一段历史因"何时执行"产生不同的册，重启即漂移（N2 删库重建逐位一致被破坏）。
//   切分点必须钉在**消息条数**上：每满 window_msgs 条 = 一个完整窗口（独立场景），
//   尾部不足一窗 = 残窗（当前场景的逐步细化）。残窗用 ADD-only supersedes 指向
//   前一个残窗：新细化取代旧细化，但**完整窗口之间互不取代**（不同时段场景并存）。
//   短历史（不足一窗）也必须产出残窗条目——否则挂驱动即召回为空，是功能回退。
//
// 纯函数纪律：不碰会话状态、不做 IO、不读墙钟——可安全投计算线程。
#pragma once

#include "oly/domain/domain.hpp"
#include "oly/memory/memory.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace oly::session {

struct ReflectionPolicy {
    std::size_t window_msgs = 16;   // 完整窗口的消息条数（0 = 关闭反思）
    std::size_t cap = 512;          // 单条内容字节上限（UTF-8 安全截断）
};

struct ReflectResult {
    std::vector<memory::LongTermEntry> entries;   // 本轮新增条目（完整窗口 + 残窗）
    MemoryId tail_id{};                   // 残窗链尾（nil = 本轮无残窗条目）
};

// 从 skip_windows 开始，把新增的完整窗口 + 当前残窗折成条目。
// last_tail = 上一个残窗条目 id（本轮残窗 supersedes 它；nil = 首条残窗）。
// 运行期每拍只需 O(1) 比较消息数，跨窗才真正折叠。
ReflectResult reflect_memory(const std::vector<domain::Msg>& msgs,
                             const domain::SessionId& session,
                             domain::PrincipalId persona,
                             domain::PrincipalId owner,
                             const ReflectionPolicy& policy,
                             std::size_t skip_windows = 0,
                             MemoryId last_tail = {},
                             std::size_t end = 0);   // 0 = msgs.size()；重建传前缀端点，零拷贝

// 装配期重建：按与运行期相同的确定性触发点重放整段历史，产出完整条目序列。
// 与"运行期逐步增量"逐位同构（含 supersedes 链）。
std::vector<memory::LongTermEntry> rebuild_reflection(const std::vector<domain::Msg>& msgs,
                                                      const domain::SessionId& session,
                                                      domain::PrincipalId persona,
                                                      domain::PrincipalId owner,
                                                      const ReflectionPolicy& policy);

// 已形成的完整窗口数；尾部不足一窗不计（但由残窗条目承载）。
std::size_t full_windows(std::size_t msg_count, const ReflectionPolicy& policy) noexcept;

// ── 确定性 SPO 事实抽取（不调 LLM）────────────────────────────────────
// 关系路（relation::RelationIndex）只吃 EntryKind::Fact 的 canonical "S|P|O"
// 册里必须有 Fact 条目，否则倒排恒空、召回第三路不工作。
// 抽取规则刻意保持确定性、可重放：逐条消息做**成员名最长匹配扫描**（中文无
// 分词依赖），命中即产一条 "A|mentions|B" 事实，溯源钉在该消息 seq。
// 不做情感极性/ affinity 数值——那是模型推断，不可确定性重放（docs/05-memory.md）；
// "谁在什么时候提过谁"本身是可审计的叙事事实，且足以让关系路浮现。
struct RelationName {
    PrincipalId id{};
    std::string name;
};

std::vector<memory::LongTermEntry> extract_relation_facts(
    std::span<const domain::Msg> msgs,
    const domain::SessionId& session,
    PrincipalId owner,
    PrincipalId persona,
    std::span<const RelationName> names);

}   // namespace oly::session
