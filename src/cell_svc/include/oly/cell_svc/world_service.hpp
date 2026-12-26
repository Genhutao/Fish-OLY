// OLY · cell_svc —— 世界/角色/权限功能切片的服务层请求与结果契约。
// 服务负责签发命令身份、构造规范摘要、执行 Cell 提交流程并映射存储结果；
// API 层只做 JSON 解析、scope 检查与确定性状态码映射。
#pragma once

#include "oly/cell/contract.hpp"
#include "oly/cell/types.hpp"
#include "oly/core/id.hpp"
#include "oly/world/codec.hpp"
#include "oly/world/world.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace oly::cell_svc {

struct CreateWorldRequest {
    world::WorldKey key;
    oly::PrincipalId creator;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::vector<std::byte> canon;
    std::uint32_t canon_schema{1};
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
    oly::CommandId command; // Required non-nil caller retry key.
};

struct WorldCreateResult {
    world::WorldKey key;
    cell::StreamVersion version;
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
};
using WorldCreateOutcome =
    std::variant<WorldCreateResult, cell::NotCommitted, cell::UnknownCommit>;

struct PublishWorldRoleRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    std::string role_name;
    world::PermissionMask permissions{};
    std::uint8_t max_delegation_depth{};
};

struct IssueWorldGrantRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    oly::PrincipalId principal;
    std::string role_name;
    std::uint32_t role_revision{}; // 0 = current revision at commit time.
    world::PermissionMask extra_permissions{};
    std::optional<cell::UnixMillis> expires_at;
    // Optional caller-chosen grant id used by durable translators that need a
    // deterministic grant identity across independent retry command keys. Nil derives
    // the grant id from the complete command key (the default HTTP/command path).
    world::GrantId grant_id{};
};

struct RevokeWorldGrantRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    world::GrantId grant;
};

struct AddWorldOwnerRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    oly::PrincipalId principal;
};

struct RemoveWorldOwnerRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    oly::PrincipalId principal;
};

struct SetWorldLifecycleRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
};

struct WorldCommandResult {
    cell::StreamVersion version;
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
    world::WorldCommandEffect effect;
};
using WorldCommandOutcome =
    std::variant<WorldCommandResult, cell::NotCommitted, cell::UnknownCommit>;

struct WorldReadRequest {
    world::WorldKey world;
    oly::PrincipalId reader;
};

struct ListWorldsRequest {
    cell::TenantId tenant;
    oly::PrincipalId reader;
    std::uint32_t limit{world::default_world_list_limit};
    std::optional<world::WorldId> after_world;
    std::optional<cell::Lifecycle> lifecycle;
    std::optional<oly::PrincipalId> created_by;
};

struct ListWorldOwnersRequest {
    world::WorldKey world;
    oly::PrincipalId reader;
    std::uint32_t limit{world::default_world_owner_list_limit};
    std::optional<oly::PrincipalId> after_principal;
};

struct ListWorldRolesRequest {
    world::WorldKey world;
    oly::PrincipalId reader;
    std::uint32_t limit{world::default_world_role_list_limit};
    std::optional<std::string> after_role;
    std::optional<std::string> name_prefix;
};

struct ListWorldGrantsRequest {
    world::WorldKey world;
    oly::PrincipalId reader;
    std::uint32_t limit{world::default_world_grant_list_limit};
    std::optional<world::GrantId> after_grant;
    world::GrantState state{world::GrantState::all};
    std::optional<oly::PrincipalId> principal;
    std::optional<std::string> role_name;
};

} // namespace oly::cell_svc
