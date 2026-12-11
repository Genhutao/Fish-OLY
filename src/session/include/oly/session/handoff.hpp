// OLY · session —— 跨节点会话交接的规范载荷（M2 跨节点迁移）。
// 与 L1 同进程迁移的区别：进程间不能传递策略对象指针（AutonomyDriver / PreStepHook），
// 且目标节点没有源的事件流目录。因此交接单是 **self-contained**：
//   - 带完整事件流副本（含源侧 out 事实），目标侧据此重建段存储；
//   - 带可规范化序列化的运行态与"装配物身份表"；目标侧用同一份身份表核对
//     重建的驱动——指纹不符即拒绝，绝不静默接受"会话活着但没人说话"。
//
// 编码与 digest_migratable 同一字段序（幂等集 / 两队列 / 游标 / 时钟 / 时间点 /
// 感知分界），末尾附 state_digest 供端到端核对；事件流副本附在状态之后。
//
// 线格式版本：v1（既有）在事件流之后即结束；v2 再追加 epoch 版本后缀。旧载荷
// 解码得到 epoch = 0（未启用 fencing），新载荷显式携带源节点写权代次。
#pragma once

#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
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

// 线格式版本与 v2 末尾后缀布局：
//   [magic u32][version u8][epoch u64][suffix_digest 32]（共 45 字节）
// suffix_digest = SHA-256(后缀之前的全部字节 ‖ magic ‖ version ‖ epoch)，
// 使 epoch 的损坏/截断与正文损坏同样被拒绝（state_digest 只覆盖状态字段）。
// 无后缀 = v1 旧载荷，epoch 按 0 处理；其余长度/未知版本一律拒绝。
inline constexpr uint8_t kFormatVersion = 2;
inline constexpr std::size_t kFormatSuffixSize = 4 + 1 + 8 + 32;

// 可序列化的运行态快照（不含策略对象本身）+ 事件流副本。
struct State {
    MigrationPlan plan;                       // state + cutoff_seq + state_digest（可传输字段指纹）
    ContentId source_digest;                  // 源侧完整指纹（含驱动身份）——目标重建后必须逐字匹配
    std::vector<DriverIdentity> drivers;
    bool pre_step = false;
    std::vector<events::EventEnvelope> events;   // 完整流副本（含源侧 migrate.out 事实）
    // 源节点写权代次（租约 fencing token）。0 = 旧载荷/未启用 fencing。
    uint64_t epoch = 0;
};

std::vector<std::byte> encode(const State& s);
std::optional<State> decode(std::span<const std::byte> raw);

// 写权代次校验（纯函数）：目标节点的当前代次必须 >= 载荷代次；相等允许
// （同代交接）。payload_epoch == 0 表示旧载荷/未启用 fencing：放行，但不提供
// fencing 证明（无法排除源侧已被更高代次接管）。低于目标代次则返回
// session:handoff-epoch。
Result<void> check_epoch(uint64_t payload_epoch, uint64_t target_epoch);

// 取驱动身份表（源侧导出）。
std::vector<DriverIdentity> driver_identities(const MigratableState& s);

// 载荷 ↔ 文本（RPC payload 是 std::string）。hex，逐字节无损。
std::string to_text(std::span<const std::byte> raw);
std::optional<std::vector<std::byte>> from_text(std::string_view text);

}   // namespace oly::session::handoff
