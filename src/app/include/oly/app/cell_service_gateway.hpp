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
