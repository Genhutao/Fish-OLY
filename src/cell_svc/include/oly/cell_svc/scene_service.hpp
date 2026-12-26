// OLY · cell_svc: 场景/共处/在场服务请求与结果契约。
// 控制面（创建/更新/生命周期/访客能力）经世界命令路径；数据面（进入/离开/
// 心跳/消息）经 SceneStore 直接维护所属世界分区内的场景行；心跳不写事实流。
#pragma once

#include "oly/scene/store.hpp"
#include "oly/world/world.hpp"
#include "oly/cell/types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace oly::cell_svc {

struct CreateSceneRequest {
    world::WorldKey world;
    PrincipalId actor;
    CommandId command;
    scene::SceneId scene;
    std::string title;
    std::uint32_t capacity{};
};

struct UpdateSceneRequest {
    world::WorldKey world;
    PrincipalId actor;
    CommandId command;
    scene::SceneId scene;
    std::string title;
    std::uint32_t capacity{};
    std::uint64_t expected_revision{};
};

struct SetSceneLifecycleRequest {
    world::WorldKey world;
    PrincipalId actor;
    CommandId command;
    scene::SceneId scene;
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
};

struct GrantSceneVisitorRequest {
    world::WorldKey world;
    PrincipalId actor;
    CommandId command;
    scene::SceneId scene;
    PrincipalId principal;
    ::oly::scene::ScenePermissionMask permissions{};
    std::optional<cell::UnixMillis> expires_at;
};

struct RevokeSceneVisitorRequest {
    world::WorldKey world;
    PrincipalId actor;
    CommandId command;
    scene::SceneId scene;
    ::oly::scene::SceneVisitorGrantId grant;
};

struct EnterSceneRequest {
    scene::SceneKey key;
    PrincipalId actor;
    CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::int64_t ttl_ms{};
};

struct LeaveSceneRequest {
    scene::SceneKey key;
    PrincipalId actor;
    CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
};

struct HeartbeatSceneRequest {
    scene::SceneKey key;
    PrincipalId actor;
    CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::uint64_t expected_generation{};
    std::int64_t ttl_ms{};
};

struct SendSceneMessageRequest {
    scene::SceneKey key;
    PrincipalId sender;
    CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::vector<std::byte> body;
};

struct SceneReadRequest {
    scene::SceneKey key;
    PrincipalId reader;
};

struct SceneListRequest {
    world::WorldKey world;
    PrincipalId reader;
    std::uint32_t limit{scene::default_scene_list_limit};
    std::optional<scene::SceneId> after_scene;
    std::optional<cell::Lifecycle> lifecycle;
    std::optional<std::string> title_prefix;
};

struct SceneParticipantListRequest {
    scene::SceneKey key;
    PrincipalId reader;
    std::uint32_t limit{scene::default_scene_member_list_limit};
    std::optional<PrincipalId> after_principal;
};

struct ScenePresenceListRequest {
    scene::SceneKey key;
    PrincipalId reader;
    std::uint32_t limit{scene::default_scene_member_list_limit};
    std::optional<PrincipalId> after_principal;
};

struct SceneVisitorListRequest {
    scene::SceneKey key;
    PrincipalId reader;
    std::uint32_t limit{scene::default_scene_member_list_limit};
    std::optional<scene::SceneVisitorGrantId> after_grant;
    scene::SceneVisitorState state{scene::SceneVisitorState::all};
    std::optional<PrincipalId> principal;
};

struct SceneMessageReadRequest {
    scene::SceneKey key;
    PrincipalId reader;
    std::uint64_t after_seq{};
    std::uint32_t limit{64};
    std::uint32_t max_bytes{64 * 1024};
    // Governance read opt-in: include hidden/expired messages with effective state.
    // Requires world perm_moderate_scenes in addition to scene read access.
    bool include_hidden{false};
};

// F2++ scene message governance. Writes are data-plane operations under the world
// partition guard; both require world perm_moderate_scenes and an active scene.
struct ModerateSceneMessageRequest {
    scene::SceneKey key;
    PrincipalId actor;
    CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::uint64_t seq{};
    scene::SceneModerationAction action{scene::SceneModerationAction::hide};
    std::string reason;
};

struct SetSceneRetentionRequest {
    scene::SceneKey key;
    PrincipalId actor;
    CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::int64_t retention_ms{};
};

struct SceneRetentionQuery {
    scene::SceneKey key;
    PrincipalId reader;
};

struct SceneModerationQuery {
    scene::SceneKey key;
    PrincipalId reader;
    std::uint64_t seq{};
    std::uint64_t after_revision{};
    std::uint32_t limit{scene::default_scene_moderation_page_rows};
};

} // namespace oly::cell_svc
