// OLY · world —— 世界聚合的持久化端口与命令/读面契约。
// 实现必须把世界控制流、规范化投影、ACL 镜像与回执放在同一事务中，且复用
// Cell 的完整身份、请求摘要、ACTIVE(epoch) 与幂等重放语义。未实现或缺少
// schema 0017 时必须 fail closed，不建立第二套内存权威。
#pragma once

#include "oly/cell/contract.hpp"
#include "oly/cell/store.hpp"
#include "oly/world/codec.hpp"
#include "oly/world/world.hpp"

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

using WorldMutation = std::variant<PublishRoleMutation, IssueGrantMutation, RevokeGrantMutation,
                                   AddOwnerMutation, RemoveOwnerMutation, SetLifecycleMutation>;

inline PermissionMask required_world_permission(const WorldMutation& mutation) noexcept {
    return std::visit(
        [](const auto& value) noexcept -> PermissionMask {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, PublishRoleMutation>) return perm_manage_roles;
            else if constexpr (std::is_same_v<T, IssueGrantMutation>) return perm_manage_members;
            else if constexpr (std::is_same_v<T, RevokeGrantMutation>) return perm_manage_members;
            else if constexpr (std::is_same_v<T, AddOwnerMutation>) return perm_manage_owners;
            else if constexpr (std::is_same_v<T, RemoveOwnerMutation>) return perm_manage_owners;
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
    virtual Result<std::vector<RoleView>> list_world_roles(const WorldKey& key,
                                                            PrincipalId reader) = 0;
    virtual Result<std::vector<GrantView>> list_world_grants(const WorldKey& key,
                                                             PrincipalId reader) = 0;
};

} // namespace oly::world
