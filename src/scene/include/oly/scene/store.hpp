// OLY · scene 持久化端口：控制面走 world::WorldStore 世界命令；这里定义数据面
// （进入/离开/心跳/消息）与场景读面。所有写操作必须验证所属世界分区 ACTIVE(epoch)
// 并复用命令身份/请求摘要；心跳只更新租约行，不写事实流或世界流头。
#pragma once

#include "oly/scene/scene.hpp"

#include "oly/cell/store.hpp"

#include <cstdint>
#include <optional>
#include <variant>
#include <vector>

namespace oly::scene {

struct SceneWriteGuard {
    cell::PartitionId partition;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
};

struct SceneEnterRequest {
    SceneKey key;
    PrincipalId principal;
    cell::CommandKey command; // resource stream is the world control stream
    cell::RequestDigest digest;
    SceneWriteGuard guard;
    std::int64_t ttl_ms{};
};

struct SceneLeaveRequest {
    SceneKey key;
    PrincipalId principal;
    cell::CommandKey command;
    cell::RequestDigest digest;
    SceneWriteGuard guard;
};

struct SceneHeartbeatRequest {
    SceneKey key;
    PrincipalId principal;
    cell::CommandKey command;
    cell::RequestDigest digest;
    SceneWriteGuard guard;
    std::uint64_t expected_generation{};
    std::int64_t ttl_ms{};
};

struct SceneMessageSendRequest {
    SceneKey key;
    PrincipalId sender;
    cell::CommandKey command;
    cell::RequestDigest digest;
    SceneWriteGuard guard;
    std::vector<std::byte> body;
};

struct SceneMessageModerationRequest {
    SceneKey key;
    PrincipalId actor;
    cell::CommandKey command;
    cell::RequestDigest digest;
    SceneWriteGuard guard;
    std::uint64_t seq{};
    SceneModerationAction action{SceneModerationAction::hide};
    std::string reason;
};

struct SceneRetentionPolicyRequest {
    SceneKey key;
    PrincipalId actor;
    cell::CommandKey command;
    cell::RequestDigest digest;
    SceneWriteGuard guard;
    std::int64_t retention_ms{};
};

struct SceneListRequest {
    world::WorldKey world;
    PrincipalId reader;
    std::uint32_t limit{default_scene_list_limit};
    std::optional<SceneId> after_scene;
    std::optional<cell::Lifecycle> lifecycle;
    std::optional<std::string> title_prefix;
};

struct SceneParticipantListRequest {
    SceneKey key;
    PrincipalId reader;
    std::uint32_t limit{default_scene_member_list_limit};
    std::optional<PrincipalId> after_principal;
};

struct ScenePresenceListRequest {
    SceneKey key;
    PrincipalId reader;
    std::uint32_t limit{default_scene_member_list_limit};
    std::optional<PrincipalId> after_principal;
};

struct SceneVisitorListRequest {
    SceneKey key;
    PrincipalId reader;
    std::uint32_t limit{default_scene_member_list_limit};
    std::optional<SceneVisitorGrantId> after_grant;
    SceneVisitorState state{SceneVisitorState::all};
    std::optional<PrincipalId> principal;
};

struct SceneModerationReadRequest {
    SceneKey key;
    PrincipalId reader;
    std::uint64_t seq{};
    std::uint64_t after_revision{};
    std::uint32_t limit{default_scene_moderation_page_rows};
};

struct SceneRetentionReadRequest {
    SceneKey key;
    PrincipalId reader;
};

using ScenePresenceOutcome =
    std::variant<ScenePresenceResult, cell::NotCommitted, cell::UnknownCommit>;
using SceneLeaveOutcome =
    std::variant<SceneLeaveResult, cell::NotCommitted, cell::UnknownCommit>;
using SceneMessageOutcome =
    std::variant<SceneMessageResult, cell::NotCommitted, cell::UnknownCommit>;
using SceneModerationOutcome =
    std::variant<SceneMessageModerationResult, cell::NotCommitted, cell::UnknownCommit>;
using SceneRetentionOutcome =
    std::variant<SceneRetentionResult, cell::NotCommitted, cell::UnknownCommit>;

// Blocking port: invoke only from the bounded Cell IO domain.
class SceneStore {
public:
    virtual ~SceneStore() = default;

    virtual ScenePresenceOutcome enter_scene(const SceneEnterRequest& request) = 0;
    virtual ScenePresenceOutcome heartbeat_scene(const SceneHeartbeatRequest& request) = 0;
    virtual SceneLeaveOutcome leave_scene(const SceneLeaveRequest& request) = 0;
    virtual SceneMessageOutcome send_scene_message(const SceneMessageSendRequest& request) = 0;
    virtual SceneModerationOutcome moderate_scene_message(
        const SceneMessageModerationRequest& request) = 0;
    virtual SceneRetentionOutcome set_scene_message_retention(
        const SceneRetentionPolicyRequest& request) = 0;

    virtual Result<SceneView> get_scene(const SceneKey& key, PrincipalId reader) = 0;
    virtual Result<ScenePage> list_scenes(const SceneListRequest& request) = 0;
    virtual Result<SceneParticipantPage> list_scene_participants(
        const SceneParticipantListRequest& request) = 0;
    virtual Result<ScenePresencePage> list_scene_presence(
        const ScenePresenceListRequest& request) = 0;
    virtual Result<SceneVisitorPage> list_scene_visitors(
        const SceneVisitorListRequest& request) = 0;
    virtual Result<SceneMessagePage> list_scene_messages(const SceneKey& key, PrincipalId reader,
                                                         std::uint64_t after_seq,
                                                         std::uint32_t limit,
                                                         std::uint32_t max_bytes,
                                                         bool include_hidden) = 0;
    virtual Result<SceneRetentionPolicyView> get_scene_message_retention(
        const SceneKey& key, PrincipalId reader) = 0;
    virtual Result<SceneModerationPage> list_scene_message_moderation(
        const SceneModerationReadRequest& request) = 0;
};

} // namespace oly::scene
