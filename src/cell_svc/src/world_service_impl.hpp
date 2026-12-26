// OLY · cell_svc internal world operation helpers.
// These helpers are implementation details of CellService: they issue server-signed world
// command identities, build canonical request digests, drive admit -> world_commit with
// bounded version retries, and map storage outcomes back to the public service contract.
#pragma once

#include "oly/cell_svc/cell_service.hpp"

#include <mutex>

namespace oly::cell_svc::detail {

inline constexpr const char* world_create_action = "world.create";
inline constexpr const char* world_role_publish_action = "world.role.publish";
inline constexpr const char* world_grant_issue_action = "world.grant.issue";
inline constexpr const char* world_grant_revoke_action = "world.grant.revoke";
inline constexpr const char* world_owner_add_action = "world.owner.add";
inline constexpr const char* world_owner_remove_action = "world.owner.remove";
inline constexpr const char* world_lifecycle_action = "world.lifecycle.set";
inline constexpr const char* world_scene_create_action = "world.scene.create";
inline constexpr const char* world_scene_update_action = "world.scene.update";
inline constexpr const char* world_scene_lifecycle_action = "world.scene.lifecycle";
inline constexpr const char* world_scene_visitor_grant_action = "world.scene.visitor.grant";
inline constexpr const char* world_scene_visitor_revoke_action = "world.scene.visitor.revoke";

// Shared world-command driver (fixed identity/digest/EventId across version retries).
WorldCommandOutcome execute_world_command(const CellServiceOptions& options,
                                          cell::PostgresCellStore& store,
                                          UlidFactory& ids,
                                          std::mutex& id_mutex,
                                          const cell::CommandKey& key,
                                          cell::CanonicalRequest canonical,
                                          world::WorldMutation mutation);

// Allocates one fresh command ULID under the service id mutex. Used by durable
// translators that must mint a fresh, in-window command key per reconciliation attempt.
CommandId next_command_id(UlidFactory& ids, std::mutex& id_mutex);

WorldCreateOutcome execute_create_world(const CellServiceOptions& options,
                                        cell::PostgresCellStore& store,
                                        UlidFactory& ids,
                                        std::mutex& id_mutex,
                                        const CreateWorldRequest& request);

WorldCommandOutcome execute_publish_world_role(const CellServiceOptions& options,
                                               cell::PostgresCellStore& store,
                                               UlidFactory& ids,
                                               std::mutex& id_mutex,
                                               const PublishWorldRoleRequest& request);

WorldCommandOutcome execute_issue_world_grant(const CellServiceOptions& options,
                                              cell::PostgresCellStore& store,
                                              UlidFactory& ids,
                                              std::mutex& id_mutex,
                                              const IssueWorldGrantRequest& request);

WorldCommandOutcome execute_revoke_world_grant(const CellServiceOptions& options,
                                               cell::PostgresCellStore& store,
                                               UlidFactory& ids,
                                               std::mutex& id_mutex,
                                               const RevokeWorldGrantRequest& request);

WorldCommandOutcome execute_add_world_owner(const CellServiceOptions& options,
                                            cell::PostgresCellStore& store,
                                            UlidFactory& ids,
                                            std::mutex& id_mutex,
                                            const AddWorldOwnerRequest& request);

WorldCommandOutcome execute_remove_world_owner(const CellServiceOptions& options,
                                               cell::PostgresCellStore& store,
                                               UlidFactory& ids,
                                               std::mutex& id_mutex,
                                               const RemoveWorldOwnerRequest& request);

WorldCommandOutcome execute_set_world_lifecycle(const CellServiceOptions& options,
                                                cell::PostgresCellStore& store,
                                                UlidFactory& ids,
                                                std::mutex& id_mutex,
                                                const SetWorldLifecycleRequest& request);

Result<world::WorldView> read_world(cell::PostgresCellStore& store,
                                    const WorldReadRequest& request);
Result<world::WorldPage> list_worlds(cell::PostgresCellStore& store,
                                     const ListWorldsRequest& request);
Result<world::RolePage> read_world_roles(cell::PostgresCellStore& store,
                                         const ListWorldRolesRequest& request);
Result<world::GrantPage> read_world_grants(cell::PostgresCellStore& store,
                                           const ListWorldGrantsRequest& request);
Result<world::OwnerPage> read_world_owners(cell::PostgresCellStore& store,
                                           const ListWorldOwnersRequest& request);

// F2 scene control-plane commands ride the world control stream and reuse the
// shared driver above.
WorldCommandOutcome execute_create_scene(const CellServiceOptions& options,
                                         cell::PostgresCellStore& store,
                                         UlidFactory& ids,
                                         std::mutex& id_mutex,
                                         const CreateSceneRequest& request);
WorldCommandOutcome execute_update_scene(const CellServiceOptions& options,
                                         cell::PostgresCellStore& store,
                                         UlidFactory& ids,
                                         std::mutex& id_mutex,
                                         const UpdateSceneRequest& request);
WorldCommandOutcome execute_set_scene_lifecycle(const CellServiceOptions& options,
                                                cell::PostgresCellStore& store,
                                                UlidFactory& ids,
                                                std::mutex& id_mutex,
                                                const SetSceneLifecycleRequest& request);
WorldCommandOutcome execute_grant_scene_visitor(const CellServiceOptions& options,
                                                cell::PostgresCellStore& store,
                                                UlidFactory& ids,
                                                std::mutex& id_mutex,
                                                const GrantSceneVisitorRequest& request);
WorldCommandOutcome execute_revoke_scene_visitor(const CellServiceOptions& options,
                                                 cell::PostgresCellStore& store,
                                                 UlidFactory& ids,
                                                 std::mutex& id_mutex,
                                                 const RevokeSceneVisitorRequest& request);

// F2 scene data-plane operations and bounded read surfaces.
scene::ScenePresenceOutcome execute_enter_scene(cell::PostgresCellStore& store,
                                                const EnterSceneRequest& request);
scene::SceneLeaveOutcome execute_leave_scene(cell::PostgresCellStore& store,
                                             const LeaveSceneRequest& request);
scene::ScenePresenceOutcome execute_heartbeat_scene(cell::PostgresCellStore& store,
                                                    const HeartbeatSceneRequest& request);
scene::SceneMessageOutcome execute_send_scene_message(cell::PostgresCellStore& store,
                                                      const SendSceneMessageRequest& request);
scene::SceneModerationOutcome execute_moderate_scene_message(
    cell::PostgresCellStore& store, const ModerateSceneMessageRequest& request);
scene::SceneRetentionOutcome execute_set_scene_retention(
    cell::PostgresCellStore& store, const SetSceneRetentionRequest& request);

Result<scene::SceneView> read_scene(cell::PostgresCellStore& store,
                                    const SceneReadRequest& request);
Result<scene::ScenePage> read_scenes(cell::PostgresCellStore& store,
                                     const SceneListRequest& request);
Result<scene::SceneParticipantPage> read_scene_participants(
    cell::PostgresCellStore& store, const SceneParticipantListRequest& request);
Result<scene::ScenePresencePage> read_scene_presence(
    cell::PostgresCellStore& store, const ScenePresenceListRequest& request);
Result<scene::SceneVisitorPage> read_scene_visitors(
    cell::PostgresCellStore& store, const SceneVisitorListRequest& request);
Result<scene::SceneMessagePage> read_scene_messages(cell::PostgresCellStore& store,
                                                    const SceneMessageReadRequest& request);
Result<scene::SceneRetentionPolicyView> read_scene_retention(
    cell::PostgresCellStore& store, const SceneRetentionQuery& request);
Result<scene::SceneModerationPage> read_scene_message_moderation(
    cell::PostgresCellStore& store, const SceneModerationQuery& request);

} // namespace oly::cell_svc::detail
