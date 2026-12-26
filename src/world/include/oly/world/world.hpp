// OLY · world —— 世界聚合的纯领域类型：权限位、版本化角色、授权与委托代数。
// 世界控制流与 Cell 流共用 16 字节 ULID；事实/回执/epoch 落盘由适配器负责。
#pragma once

#include "oly/cell/command_identity.hpp"
#include "oly/cell/contract.hpp"
#include "oly/cell/types.hpp"
#include "oly/core/hash.hpp"
#include "oly/core/id.hpp"
#include "oly/core/result.hpp"
#include "oly/core/ulid.hpp"

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace oly::world {

struct TagWorld {};
struct TagGrant {};
using WorldId = UlidId<TagWorld>;
using GrantId = UlidId<TagGrant>;

struct WorldKey {
    cell::TenantId tenant;
    WorldId world;
    friend bool operator==(const WorldKey&, const WorldKey&) = default;
    friend auto operator<=>(const WorldKey&, const WorldKey&) = default;
};

// active <-> frozen；active/frozen -> archived；archived 为终态。
// 同态到同态返回 true（调用方按无操作处理）。
bool legal_world_lifecycle_transition(cell::Lifecycle from, cell::Lifecycle to) noexcept;

// —— 世界权限位（独立于 Cell ACL 位；未定义位与 bit62/63 均拒绝）────────────
using PermissionMask = std::uint64_t;
inline constexpr PermissionMask perm_read_world = 1ull << 0;
inline constexpr PermissionMask perm_manage_members = 1ull << 8;
inline constexpr PermissionMask perm_manage_roles = 1ull << 9;
inline constexpr PermissionMask perm_manage_lifecycle = 1ull << 10;
inline constexpr PermissionMask perm_manage_owners = 1ull << 11;
inline constexpr PermissionMask perm_create_scene = 1ull << 12;
inline constexpr PermissionMask perm_enter_scene = 1ull << 13;
// World-level director control over persistent timeline sessions (pause/resume/step/
// rate/inject/recall). Owners hold it implicitly; it can be delegated through a role.
inline constexpr PermissionMask perm_director = 1ull << 14;
// Scene message governance: hide/restore messages, set retention policy and read
// hidden/expired evidence. Owners hold it implicitly; delegable through a world role.
inline constexpr PermissionMask perm_moderate_scenes = 1ull << 15;
inline constexpr PermissionMask all_world_permissions =
    perm_read_world | perm_manage_members | perm_manage_roles |
    perm_manage_lifecycle | perm_manage_owners | perm_create_scene |
    perm_enter_scene | perm_director | perm_moderate_scenes;
inline constexpr PermissionMask known_world_permissions = all_world_permissions;

// 只判断是否仅含已定义位；零掩码在此视为合法（用于 extra_permissions）。
bool is_known_world_permission_mask(PermissionMask mask) noexcept;
// 角色策略/有效权限集合要求非零且仅含已定义位。
bool valid_world_permission_mask(PermissionMask mask) noexcept;
// effective 是否覆盖 required（required 可以为零，恒为真）。
bool has_world_permission(PermissionMask effective, PermissionMask required) noexcept;

inline constexpr std::size_t max_role_name_length = 64;
inline constexpr std::uint8_t max_world_delegation_depth = 8;
inline constexpr std::size_t max_world_canon_bytes = 4 * 1024 * 1024;
// Bounded keyset page for GET /v1/cell/worlds. List items intentionally omit the
// canon blob and owner list so repeated pages cannot amplify reads; callers fetch the
// full WorldView by id when they need those fields.
inline constexpr std::uint32_t default_world_list_limit = 64;
inline constexpr std::uint32_t max_world_list_limit = 256;
// Bounded keyset pages for world roles (by role name) and grants (by grant id).
inline constexpr std::uint32_t default_world_role_list_limit = 64;
inline constexpr std::uint32_t max_world_role_list_limit = 256;
inline constexpr std::uint32_t default_world_grant_list_limit = 64;
inline constexpr std::uint32_t max_world_grant_list_limit = 256;
inline constexpr std::uint32_t default_world_owner_list_limit = 64;
inline constexpr std::uint32_t max_world_owner_list_limit = 256;

// Grant lifecycle filter for listing: active = not revoked and not expired at the
// database clock, expired = not revoked and expires_at <= now, revoked = revoked
// (regardless of expiry), all = every grant including revoked rows.
enum class GrantState : std::uint8_t { active = 1, expired = 2, revoked = 3, all = 4 };
const char* grant_state_name(GrantState state) noexcept;
std::optional<GrantState> grant_state_from_name(std::string_view name) noexcept;
inline constexpr bool valid_grant_state(GrantState state) noexcept {
    const auto raw = static_cast<std::uint8_t>(state);
    return raw >= static_cast<std::uint8_t>(GrantState::active) &&
           raw <= static_cast<std::uint8_t>(GrantState::all);
}

// 小写 ASCII 字母开头，其余为 [a-z0-9_.-]，长度 1..64；"owner" 保留（owner 隐式全权）。
bool valid_role_name(std::string_view name) noexcept;
// Non-empty literal prefix of a lowercase role name ([a-z][a-z0-9_.-]*, max length);
// does not reject the reserved word "owner" so callers may filter around it.
bool valid_role_name_prefix(std::string_view name) noexcept;

struct RolePolicy {
    std::string name;
    std::uint32_t revision{};
    PermissionMask permissions{};
    std::uint8_t max_delegation_depth{};
    friend bool operator==(const RolePolicy&, const RolePolicy&) = default;
};
// 名称合法、revision > 0、permissions 为非零已知位子集、深度 <= 8（0 表示不可再委托）。
Result<void> validate_role_policy(const RolePolicy& policy);

struct Grant {
    GrantId id;
    PrincipalId principal;
    std::string role_name;
    std::uint32_t role_revision{};
    PermissionMask extra_permissions{};
    std::optional<GrantId> parent_grant_id;
    std::uint8_t delegation_depth{};
    std::uint8_t remaining_delegation{};
    PrincipalId granted_by;
    cell::UnixMillis issued_at;
    std::optional<cell::UnixMillis> expires_at;
    std::optional<cell::UnixMillis> revoked_at;
    friend bool operator==(const Grant&, const Grant&) = default;
};

struct GrantCandidate {
    GrantId id;
    PermissionMask effective_permissions{};
    std::uint8_t delegation_depth{};
    std::uint8_t remaining_delegation{};
    std::optional<cell::UnixMillis> expires_at;
    friend bool operator==(const GrantCandidate&, const GrantCandidate&) = default;
};

struct AuthorizingGrant {
    GrantId id;
    std::uint8_t delegation_depth{};
    std::uint8_t remaining_delegation{};
    std::optional<cell::UnixMillis> expires_at;
    friend bool operator==(const AuthorizingGrant&, const AuthorizingGrant&) = default;
};

// 在 actor 的有效授权中选父授权：剩余委托 > 0、未在 now 过期（expires == now 视为已过期）、
// 覆盖 requested_permissions；优先剩余深度最大，平手取 GrantId 字节序最小。
// 返回 world.no_delegation_authority 表示无可用父授权。
Result<AuthorizingGrant> choose_authorizing_grant(std::span<const GrantCandidate> actor_grants,
                                                  PermissionMask requested_permissions,
                                                  cell::UnixMillis now);

// 有效权限 = 角色策略权限 ∪ 显式额外权限。
PermissionMask combine_grant_permissions(PermissionMask role_permissions,
                                         PermissionMask extra_permissions) noexcept;

struct DelegatedGrantBounds {
    std::uint8_t delegation_depth;
    std::uint8_t remaining_delegation;
    friend bool operator==(const DelegatedGrantBounds&, const DelegatedGrantBounds&) = default;
};

// 子授权边界：depth = parent.depth + 1；remaining = min(role_max_depth, parent.remaining - 1)。
// parent.remaining == 0、子深度超过 max_world_delegation_depth，或 role_max_depth > 8 时失败
// （前两者返回 world.delegation_depth_exhausted，后者 world.invalid_role_delegation_depth）。
// parent.remaining == 1 合法，子授权 remaining == 0（可存在但不可继续委托）。
Result<DelegatedGrantBounds> delegated_grant_bounds(const AuthorizingGrant& parent,
                                                    std::uint8_t role_max_depth);

// 在 delegated_grant_bounds 基础上校验子授权过期时间：父授权带 expires 时子授权必须
// 带 expires 且不得晚于父 expires（错误 world.invalid_grant_expiry）。
Result<void> validate_child_grant_terms(const AuthorizingGrant& parent,
                                        std::optional<cell::UnixMillis> child_expires_at,
                                        std::uint8_t role_max_depth);

// 由完整 CommandKey 确定性派生 GrantId：SHA-256(域标签 ‖ 长度前缀全字段)，取前 16 字节。
// 域分隔 "oly.world.grant-id.v1"；结果 nil 时失败 world.grant_id_nil。
Result<GrantId> grant_id_for(const cell::CommandKey& key);

// 世界控制流与 16 字节 WorldId 共享同一 ULID；tenant 不参与该转换。
cell::StreamId world_stream_id(const WorldId& world) noexcept;
WorldId world_id_from_stream(const cell::StreamId& stream) noexcept;

struct OwnerEntry {
    PrincipalId principal;
    PrincipalId granted_by;
    cell::UnixMillis created_at;
    friend bool operator==(const OwnerEntry&, const OwnerEntry&) = default;
};

struct WorldState {
    WorldKey key;
    std::vector<std::byte> canon;
    std::uint32_t canon_schema{1};
    ContentId canon_digest{};
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
    std::vector<OwnerEntry> owners;
    cell::UnixMillis created_at;
    PrincipalId created_by;
    friend bool operator==(const WorldState&, const WorldState&) = default;
};

struct WorldView {
    WorldState world;
    cell::StreamVersion version;
    PermissionMask reader_permissions{};
    friend bool operator==(const WorldView&, const WorldView&) = default;
};

struct WorldSummary {
    WorldKey key;
    std::uint32_t canon_schema{1};
    ContentId canon_digest{};
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
    cell::UnixMillis created_at{};
    PrincipalId created_by{};
    cell::StreamVersion version;
    PermissionMask reader_permissions{};
    friend bool operator==(const WorldSummary&, const WorldSummary&) = default;
};

struct WorldPage {
    std::vector<WorldSummary> worlds;
    bool truncated{};
    friend bool operator==(const WorldPage&, const WorldPage&) = default;
};

struct RoleView {
    RolePolicy policy;
    cell::UnixMillis created_at;
    PrincipalId created_by;
    friend bool operator==(const RoleView&, const RoleView&) = default;
};

struct GrantView {
    Grant grant;
    PermissionMask role_permissions{};
    PermissionMask effective_permissions{};
    friend bool operator==(const GrantView&, const GrantView&) = default;
};

struct OwnerPage {
    std::vector<OwnerEntry> owners;
    bool truncated{};
    friend bool operator==(const OwnerPage&, const OwnerPage&) = default;
};

struct RolePage {
    std::vector<RoleView> roles;
    bool truncated{};
    friend bool operator==(const RolePage&, const RolePage&) = default;
};

struct GrantPage {
    std::vector<GrantView> grants;
    bool truncated{};
    friend bool operator==(const GrantPage&, const GrantPage&) = default;
};

} // namespace oly::world
