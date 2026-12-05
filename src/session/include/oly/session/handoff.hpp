// OLY · session —— 跨节点会话交接的规范载荷（M2 跨节点迁移）。
// 与 L1 同进程迁移的区别：进程间不能传递策略对象指针（AutonomyDriver / PreStepHook），
// 且目标节点没有源的事件流目录。因此交接单是 **self-contained**：
//   - 带完整事件流副本（含源侧 out 事实），目标侧据此重建段存储；
//   - 带可规范化序列化的运行态与"装配物身份表"；目标侧用同一份身份表核对
//     重建的驱动——指纹不符即拒绝，绝不静默接受"会话活着但没人说话"。
//
// 编码与 digest_migratable 同一字段序（幂等集 / 两队列 / 游标 / 时钟 / 时间点 /
// 感知分界），末尾附 state_digest 供端到端核对；事件流副本附在状态之后。
#pragma once

#include "oly/core/id.hpp"
#include "oly/events/envelope.hpp"
#include "oly/session/session_runtime.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace oly::session::handoff {

// 装配物身份表（目标侧重建后按身份核对）：{persona_ulid, mounted}
struct DriverIdentity {
    domain::PrincipalId persona{};
    bool mounted = false;
};

// 可序列化的运行态快照（不含策略对象本身）+ 事件流副本。
struct State {
    MigrationPlan plan;                       // state + cutoff_seq + state_digest（可传输字段指纹）
    ContentId source_digest;                  // 源侧完整指纹（含驱动身份）——目标重建后必须逐字匹配
    std::vector<DriverIdentity> drivers;
    bool pre_step = false;
    std::vector<events::EventEnvelope> events;   // 完整流副本（含源侧 migrate.out 事实）
};

std::vector<std::byte> encode(const State& s);
std::optional<State> decode(std::span<const std::byte> raw);

// 取驱动身份表（源侧导出）。
std::vector<DriverIdentity> driver_identities(const MigratableState& s);

// 载荷 ↔ 文本（RPC payload 是 std::string）。hex，逐字节无损。
std::string to_text(std::span<const std::byte> raw);
std::optional<std::vector<std::byte>> from_text(std::string_view text);

}   // namespace oly::session::handoff
