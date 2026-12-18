// OLY · world —— 世界事实与命令结果的版本化确定性二进制编码。
#pragma once

#include "oly/world/world.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace oly::world {

inline constexpr std::uint32_t world_event_codec_version = 1;
inline constexpr std::uint32_t world_effect_codec_version = 1;
inline constexpr std::size_t max_world_event_payload_bytes = 16 * 1024;
inline constexpr std::size_t max_world_effect_payload_bytes = 4 * 1024;

// Wire v1（整数均大端）：
//   magic "OLYW" | u32 codec version | u8 record tag（1=event，2=effect）| body
// WorldEvent body = u8 kind + 该 kind 专属字段；事件不编码 WorldKey（控制流身份
// 即 (tenant, world) 作用域）；未使用字段不落盘，解码归零为默认值。world_created
// 编码 canon_schema、canon_digest、创建者 actor 与创建时间 at，与其它事件保持相同的
// 审计归因；role/grant 内名称用 u16 长度前缀（上限 max_role_name_length），ID 16 字节，
// 摘要 32 字节，权限掩码 u64，可选时间戳为 u8 存在标志 + u64。
// 非法 tag/kind、非法转换、越界值、截断、尾随字节或超出帧上限均返回 world.codec_invalid。
enum class WorldEventKind : std::uint8_t {
    world_created = 1,
    lifecycle_changed = 2,
    role_published = 3,
    grant_issued = 4,
    grant_revoked = 5,
    owner_added = 6,
    owner_removed = 7,
};

struct WorldEvent {
    WorldEventKind kind{WorldEventKind::world_created};
    cell::Lifecycle from_lifecycle{cell::Lifecycle::active};
    cell::Lifecycle to_lifecycle{cell::Lifecycle::active};
    std::uint32_t canon_schema{};
    ContentId canon_digest{};
    RolePolicy role;
    PrincipalId actor;
    cell::UnixMillis at;
    Grant grant;
    GrantId grant_id;
    std::uint32_t cascaded_revocations{};
    PrincipalId principal;
    friend bool operator==(const WorldEvent&, const WorldEvent&) = default;
};

Result<std::vector<std::byte>> encode_world_event(const WorldEvent& event);
Result<WorldEvent> decode_world_event(std::span<const std::byte> payload);

// WorldCommandEffect body 为固定布局：kind、role_revision、role_name、grant_id、
// 可选 parent_grant_id（u8 标志 + 16 字节）、delegation_depth、remaining_delegation、
// cascaded_revocations、lifecycle。
enum class WorldEffectKind : std::uint8_t {
    none = 0,
    role_published = 1,
    grant_issued = 2,
    grant_revoked = 3,
    owner_added = 4,
    owner_removed = 5,
    lifecycle_changed = 6,
};

struct WorldCommandEffect {
    WorldEffectKind kind{WorldEffectKind::none};
    std::uint32_t role_revision{};
    std::string role_name;
    GrantId grant_id{};
    std::optional<GrantId> parent_grant_id;
    std::uint8_t delegation_depth{};
    std::uint8_t remaining_delegation{};
    std::uint32_t cascaded_revocations{};
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
    friend bool operator==(const WorldCommandEffect&, const WorldCommandEffect&) = default;
};

Result<std::vector<std::byte>> encode_world_command_effect(const WorldCommandEffect& effect);
Result<WorldCommandEffect> decode_world_command_effect(std::span<const std::byte> payload);

} // namespace oly::world
