// OLY · session —— 跨节点会话交接的规范载荷（M2 跨节点迁移）。
// 与 L1 同进程迁移的区别：进程间不能传递策略对象指针（AutonomyDriver / PreStepHook）。
// 因此交接单只搬**可规范化序列化**的运行态，并携带"装配物身份表"；目标侧必须
// 在自身装配出同构驱动后，用同一份身份表核对——指纹不符即拒绝，绝不静默接受
// "会话活着但没人说话"（域里最常见的迁移假成功）。
//
// 编码与 digest_migratable 同一字段序（幂等集 / 两队列 / 游标 / 时钟 / 时间点 /
// 感知分界 / 驱动身份），末尾附 state_digest 供端到端核对。
#pragma once

#include "oly/core/id.hpp"
#include "oly/session/session_runtime.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace oly::session::handoff {

// 装配物身份表（目标侧重建后按身份核对）：{persona_ulid, mounted}
struct DriverIdentity {
    domain::PrincipalId persona{};
    bool mounted = false;
};

// 可序列化的运行态快照（不含策略对象本身）。
struct State {
    MigrationPlan plan;              // state + cutoff_seq + state_digest
    std::vector<DriverIdentity> drivers;
    bool pre_step = false;
};

std::vector<std::byte> encode(const State& s);
std::optional<State> decode(std::span<const std::byte> raw);

// 取驱动身份表（源侧导出）。
std::vector<DriverIdentity> driver_identities(const MigratableState& s);

}   // namespace oly::session::handoff
