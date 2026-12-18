// OLY · app: adapts the PostgreSQL CellService to the API's storage-agnostic CellGateway.
// This is the only place that knows both the HTTP contract types and the cell_svc request
// types; the api module never links libpq.
#pragma once

#include "oly/api/cell_gateway.hpp"

#include "oly/cell_svc/cell_service.hpp"

#include <cstdint>
#include <memory>

namespace oly::app {

class CellServiceGateway final : public api::CellGateway {
public:
    explicit CellServiceGateway(std::shared_ptr<cell_svc::CellService> service);

    // Creation requires explicit non-nil stream and command IDs. Clients must retain
    // both before sending and reuse them, together with the request body, on retry.
    api::CellCreateOutcome create_stream(const api::CellCreateRequest& request) override;
    api::CellAppendOutcome append_message(const api::CellAppendRequest& request) override;
    api::CellAppendOutcome change_member(const api::CellChangeMemberRequest& request) override;
    api::CellModelTaskOutcome submit_model_task(const api::CellModelTaskRequest& request) override;
    api::CellModelTaskCancelOutcome cancel_model_task(
        const api::CellModelTaskCancelRequest& request) override;
    api::CellCommandCancelOutcome cancel_command(
        const api::CellCommandCancelRequest& request) override;
    api::CellCreateWorldOutcome create_world(const api::CellCreateWorldRequest& request) override;
    api::CellWorldCommandOutcome publish_world_role(
        const api::CellPublishWorldRoleRequest& request) override;
    api::CellWorldCommandOutcome issue_world_grant(
        const api::CellIssueWorldGrantRequest& request) override;
    api::CellWorldCommandOutcome revoke_world_grant(
        const api::CellRevokeWorldGrantRequest& request) override;
    api::CellWorldCommandOutcome add_world_owner(
        const api::CellAddWorldOwnerRequest& request) override;
    api::CellWorldCommandOutcome remove_world_owner(
        const api::CellRemoveWorldOwnerRequest& request) override;
    api::CellWorldCommandOutcome set_world_lifecycle(
        const api::CellSetWorldLifecycleRequest& request) override;
    Result<world::WorldView> get_world(const api::CellWorldReadRequest& request) override;
    Result<std::vector<world::RoleView>> list_world_roles(
        const api::CellWorldReadRequest& request) override;
    Result<std::vector<world::GrantView>> list_world_grants(
        const api::CellWorldReadRequest& request) override;
    Result<api::CellAuthority> authority(const cell::StreamKey& stream,
                                         oly::PrincipalId reader,
                                         std::uint64_t required_permissions) override;
    Result<cell::HistoryPage> history(const cell::HistoryPageRequest& request) override;
    Result<cell::ReceiptLookup> lookup(const cell::CommandIdentity& identity,
                                       oly::PrincipalId reader) override;

private:
    std::shared_ptr<cell_svc::CellService> service_;
};

} // namespace oly::app
