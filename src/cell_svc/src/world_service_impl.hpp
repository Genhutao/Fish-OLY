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
Result<std::vector<world::RoleView>> read_world_roles(cell::PostgresCellStore& store,
                                                      const WorldReadRequest& request);
Result<std::vector<world::GrantView>> read_world_grants(cell::PostgresCellStore& store,
                                                        const WorldReadRequest& request);

} // namespace oly::cell_svc::detail
