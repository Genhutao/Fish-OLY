// OLY · budget_pg: PostgreSQL authority adapter for the F4 tenant budget ledger.
//
// The adapter owns the mutable period/node heads, the immutable entry journal, resumable
// reservations, idempotent command receipts and tenant-level role/grant governance. All
// statements run in short transactions over a fixed-size libpq connection pool; row locks
// follow one documented order, every query carries an absolute client deadline, and a
// COMMIT whose reply is not observed is never reported as a definite failure. No libpq
// type (PGconn/PGresult) is exposed through this public header.
#pragma once

#include "oly/budget/budget_store.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace oly::budget_pg {

struct PostgresBudgetStoreOptions {
    // libpq conninfo or URI. Never logged or echoed.
    std::string connection_string;
    int connect_timeout_seconds{10};
    int statement_timeout_ms{30000};
    int lock_timeout_ms{5000};
    // Positive per-query budget (absolute, from the start of the operation). COMMIT sent
    // but unreplied remains unknown.
    int client_query_timeout_ms{30000};
    // Fixed slot bound (1..16). Each operation exclusively leases one connection.
    int pool_size{4};
    int pool_acquire_timeout_ms{5000};
};

class PostgresBudgetStore final : public oly::budget::BudgetStore {
public:
    static Result<std::unique_ptr<PostgresBudgetStore>> open(PostgresBudgetStoreOptions options);

    ~PostgresBudgetStore() override;
    PostgresBudgetStore(const PostgresBudgetStore&) = delete;
    PostgresBudgetStore& operator=(const PostgresBudgetStore&) = delete;

    // Period lifecycle and inbound entitlement grants.
    Result<budget::BudgetPeriodOpenResult> open_period(
        const budget::OpenBudgetPeriodRequest& request) override;
    Result<budget::BudgetPeriodStateResult> begin_close_period(
        const budget::BeginCloseBudgetPeriodRequest& request) override;
    Result<budget::BudgetPeriodStateResult> close_period(
        const budget::CloseBudgetPeriodRequest& request) override;
    Result<budget::BudgetGrantResult> grant_budget(
        const budget::GrantBudgetRequest& request) override;
    Result<budget::BudgetGrantResult> downgrade_budget(
        const budget::DowngradeBudgetRequest& request) override;

    // Tree allocation and reclaim. Reclaim only moves unused (never consumed/reserved).
    Result<budget::BudgetAllocationResult> allocate(
        const budget::AllocateBudgetRequest& request) override;
    Result<budget::BudgetAllocationResult> reclaim(
        const budget::ReclaimBudgetRequest& request) override;
    // Escrow relocation between disjoint non-root subtrees of one open period.
    Result<budget::BudgetTransferResult> transfer(
        const budget::TransferBudgetRequest& request) override;

    // In-flight reservations. Reserve is the only hot-path mutation; settle/release
    // finalize exactly once.
    Result<budget::BudgetReservationResult> reserve(
        const budget::ReserveBudgetRequest& request) override;
    Result<budget::BudgetReservationResult> settle(
        const budget::SettleBudgetRequest& request) override;
    Result<budget::BudgetReservationResult> release(
        const budget::ReleaseBudgetRequest& request) override;
    Result<budget::BudgetReservationResult> expire(
        const budget::ExpireBudgetReservationRequest& request) override;

    // Resource-level role and grant governance.
    Result<budget::BudgetRoleResult> publish_role(
        const budget::PublishBudgetRoleRequest& request) override;
    Result<budget::BudgetGrantIssueResult> issue_grant(
        const budget::IssueBudgetGrantRequest& request) override;
    Result<budget::BudgetGrantRevokeResult> revoke_grant(
        const budget::RevokeBudgetGrantRequest& request) override;
    Result<budget::BudgetOwnerResult> add_owner(
        const budget::AddBudgetOwnerRequest& request) override;
    Result<budget::BudgetOwnerResult> remove_owner(
        const budget::RemoveBudgetOwnerRequest& request) override;

    // Bounded read faces. Every read checks the actor's effective permissions inside the
    // same transaction/snapshot that produced the rows.
    Result<budget::BudgetPeriodView> get_period(
        const budget::GetBudgetPeriodRequest& request) override;
    Result<budget::BudgetPeriodPage> list_periods(
        const budget::ListBudgetPeriodsRequest& request) override;
    Result<budget::BudgetNodeView> get_node(
        const budget::GetBudgetNodeRequest& request) override;
    Result<budget::BudgetNodePage> list_nodes(
        const budget::ListBudgetNodesRequest& request) override;
    Result<budget::BudgetEntryPage> list_entries(
        const budget::ListBudgetEntriesRequest& request) override;
    Result<budget::BudgetReservationPage> list_reservations(
        const budget::ListBudgetReservationsRequest& request) override;
    Result<budget::BudgetReservationPage> list_due_reservations(
        const budget::ListDueBudgetReservationsRequest& request) override;
    Result<budget::BudgetUsageView> usage(const budget::BudgetUsageRequest& request) override;
    Result<budget::BudgetPeriodReport> period_report(
        const budget::BudgetPeriodReportRequest& request) override;
    Result<budget::BudgetRolePage> list_roles(
        const budget::ListBudgetRolesRequest& request) override;
    Result<budget::BudgetGrantPage> list_grants(
        const budget::ListBudgetGrantsRequest& request) override;
    Result<budget::BudgetOwnerPage> list_owners(
        const budget::ListBudgetOwnersRequest& request) override;
    Result<budget::BudgetEffectivePermissions> effective_permissions(
        const budget::BudgetEffectivePermissionsRequest& request) override;

private:
    struct Impl;
    explicit PostgresBudgetStore(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::budget_pg
