// OLY · world —— 世界聚合的持久化端口与命令/读面契约。
// 实现必须把世界控制流、规范化投影、ACL 镜像与回执放在同一事务中，且复用
// Cell 的完整身份、请求摘要、ACTIVE(epoch) 与幂等重放语义。未实现或缺少
// schema 0017 时必须 fail closed，不建立第二套内存权威。
#pragma once

#include "oly/cell/contract.hpp"
#include "oly/cell/store.hpp"
#include "oly/scene/id.hpp"
#include "oly/world/codec.hpp"
#include "oly/world/world.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

namespace oly::world {

struct WorldCreateRequest {
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
    WorldKey key;
    PrincipalId creator; // Must equal identity.key.principal.
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::vector<std::byte> canon;
    std::uint32_t canon_schema{1};
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
    oly::EventId fact_event;
    cell::UnixMillis retain_until;
    std::vector<std::byte> canonical_input;
};

struct WorldCreated {
    WorldKey key;
    cell::StreamVersion version;
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
};
using WorldCreateOutcome = std::variant<WorldCreated, cell::NotCommitted, cell::UnknownCommit>;

// Store assigns the next immutable revision; policy.revision must be zero on input.
// Result reports the assigned revision in WorldCommandEffect::role_revision.
struct PublishRoleMutation {
    RolePolicy policy;
};

// role_revision == 0 resolves to the current (highest) revision at commit time.
// The store chooses the parent grant/depth deterministically for non-owner actors.
struct IssueGrantMutation {
    GrantId grant_id;
    PrincipalId principal;
    std::string role_name;
    std::uint32_t role_revision{};
    PermissionMask extra_permissions{};
    std::optional<cell::UnixMillis> expires_at;
};

// Revokes the grant and recursively revokes every active descendant grant in the
// same transaction. Result reports how many non-root grants were cascaded.
struct RevokeGrantMutation {
    GrantId grant_id;
};

struct AddOwnerMutation {
    PrincipalId principal;
};

struct RemoveOwnerMutation {
    PrincipalId principal;
};

struct SetLifecycleMutation {
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
};

// Scene control-plane mutations ride the world control stream and commit in the
// same transaction as scene rows and world facts. All five require
// perm_create_scene (owner implicit, or a role/grant carrying that bit).
// CreateSceneMutation: title must satisfy valid_scene_title and capacity must
// satisfy valid_scene_capacity; the store assigns revision 1.
// UpdateSceneMutation: expected_revision guards optimistic concurrency; title
// and capacity are validated identically and revision increases by one.
struct CreateSceneMutation {
    scene::SceneId scene;
    std::string title;
    std::uint32_t capacity{};
};

struct UpdateSceneMutation {
    scene::SceneId scene;
    std::string title;
    std::uint32_t capacity{};
    std::uint64_t expected_revision{};
};

struct SetSceneLifecycleMutation {
    scene::SceneId scene;
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
};

struct IssueSceneVisitorMutation {
    scene::SceneVisitorGrantId grant;
    scene::SceneId scene;
    PrincipalId principal;
    oly::scene::ScenePermissionMask permissions{};
    std::optional<cell::UnixMillis> expires_at;
};

struct RevokeSceneVisitorMutation {
    scene::SceneVisitorGrantId grant;
    scene::SceneId scene;
};

using WorldMutation = std::variant<PublishRoleMutation, IssueGrantMutation, RevokeGrantMutation,
                                   AddOwnerMutation, RemoveOwnerMutation, SetLifecycleMutation,
                                   CreateSceneMutation, UpdateSceneMutation,
                                   SetSceneLifecycleMutation, IssueSceneVisitorMutation,
                                   RevokeSceneVisitorMutation>;

inline PermissionMask required_world_permission(const WorldMutation& mutation) noexcept {
    return std::visit(
        [](const auto& value) noexcept -> PermissionMask {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, PublishRoleMutation>) return perm_manage_roles;
            else if constexpr (std::is_same_v<T, IssueGrantMutation>) return perm_manage_members;
            else if constexpr (std::is_same_v<T, RevokeGrantMutation>) return perm_manage_members;
            else if constexpr (std::is_same_v<T, AddOwnerMutation>) return perm_manage_owners;
            else if constexpr (std::is_same_v<T, RemoveOwnerMutation>) return perm_manage_owners;
            else if constexpr (std::is_same_v<T, SetLifecycleMutation>) return perm_manage_lifecycle;
            else if constexpr (std::is_same_v<T, CreateSceneMutation>) return perm_create_scene;
            else if constexpr (std::is_same_v<T, UpdateSceneMutation>) return perm_create_scene;
            else if constexpr (std::is_same_v<T, SetSceneLifecycleMutation>) return perm_create_scene;
            else if constexpr (std::is_same_v<T, IssueSceneVisitorMutation>) return perm_create_scene;
            else if constexpr (std::is_same_v<T, RevokeSceneVisitorMutation>) return perm_create_scene;
            else return perm_manage_lifecycle;
        },
        mutation);
}

struct WorldCommitRequest {
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
    cell::CommitGuard guard; // expected stream version + partition/epoch; permission is re-derived.
    cell::UnixMillis retain_until;
    oly::EventId fact_event;
    WorldMutation mutation;
};

struct WorldCommandConfirmed {
    cell::StreamVersion version;
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
    WorldCommandEffect effect;
};
using WorldCommandOutcome =
    std::variant<WorldCommandConfirmed, cell::NotCommitted, cell::UnknownCommit>;

struct WorldListRequest {
    cell::TenantId tenant;
    PrincipalId reader;
    std::uint32_t limit{default_world_list_limit};
    std::optional<WorldId> after_world;
    // Optional exact-match filters applied before keyset pagination.
    std::optional<cell::Lifecycle> lifecycle;
    std::optional<PrincipalId> created_by;
};

struct RoleListRequest {
    WorldKey key;
    PrincipalId reader;
    std::uint32_t limit{default_world_role_list_limit};
    std::optional<std::string> after_role;
    std::optional<std::string> name_prefix;
};

struct OwnerListRequest {
    WorldKey key;
    PrincipalId reader;
    std::uint32_t limit{default_world_owner_list_limit};
    std::optional<PrincipalId> after_principal;
};

struct GrantListRequest {
    WorldKey key;
    PrincipalId reader;
    std::uint32_t limit{default_world_grant_list_limit};
    std::optional<GrantId> after_grant;
    // Filters are applied before the grant_id keyset walk and row limit.
    GrantState state{GrantState::all};
    std::optional<PrincipalId> principal;
    std::optional<std::string> role_name;
};

// Blocking port: invoke from the bounded Cell IO domain, never on a reactor loop.
class WorldStore {
public:
    virtual ~WorldStore() = default;

    // Atomic world genesis: stream head + world.created fact + world row + creator
    // owner + ACL mirror + terminal receipt/inbox in one transaction.
    virtual WorldCreateOutcome world_create(const WorldCreateRequest& request) = 0;

    // Atomic world mutation under partition ACTIVE(epoch) + stream version + world
    // row lock. Checks world_owners/grants (owner implicit all permissions), replays
    // terminal receipts without repeating mutation, writes fact/head/table changes/
    // ACL mirror/receipt/inbox, and preserves UnknownCommit on lost COMMIT reply.
    virtual WorldCommandOutcome world_commit(const WorldCommitRequest& request) = 0;

    // Read surfaces require current world read permission (owner implicit). Reads
    // use a consistent snapshot and never write or activate an actor.
    virtual Result<WorldView> read_world(const WorldKey& key, PrincipalId reader) = 0;
    // Permission-filtered keyset list: only worlds where reader currently has
    // perm_read_world are returned (unreadable worlds are omitted, never errored).
    virtual Result<WorldPage> list_worlds(const WorldListRequest& request) = 0;
    // Role pages expose each role's latest revision in role-name order; grant pages
    // include revoked rows when state=all and never mask expired effective permissions.
    virtual Result<RolePage> list_world_roles(const RoleListRequest& request) = 0;
    virtual Result<GrantPage> list_world_grants(const GrantListRequest& request) = 0;
    // Owner pages walk world_owners by principal_id ascending without embedding canon.
    virtual Result<OwnerPage> list_world_owners(const OwnerListRequest& request) = 0;
};

} // namespace oly::world
