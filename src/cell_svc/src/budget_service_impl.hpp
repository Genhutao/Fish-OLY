// OLY · cell_svc internal F4 budget operation helpers.
#pragma once

#include "oly/cell_svc/budget_service.hpp"
#include "oly/cell_svc/cell_service.hpp"

namespace oly::cell_svc::detail {

BudgetPeriodOpenOutcome execute_open_budget_period(const CellServiceOptions& options,
                                                   const OpenBudgetPeriodRequest& request);
BudgetPeriodStateOutcome execute_begin_close_budget_period(
    const CellServiceOptions& options, const BeginCloseBudgetPeriodRequest& request);
BudgetPeriodStateOutcome execute_close_budget_period(const CellServiceOptions& options,
                                                     const CloseBudgetPeriodRequest& request);
BudgetGrantOutcome execute_grant_budget(const CellServiceOptions& options,
                                        const GrantBudgetRequest& request);
BudgetGrantOutcome execute_downgrade_budget(const CellServiceOptions& options,
                                            const DowngradeBudgetRequest& request);
BudgetAllocationOutcome execute_allocate_budget(const CellServiceOptions& options,
                                                const AllocateBudgetRequest& request);
BudgetAllocationOutcome execute_reclaim_budget(const CellServiceOptions& options,
                                               const ReclaimBudgetRequest& request);
BudgetTransferOutcome execute_transfer_budget(const CellServiceOptions& options,
                                              const TransferBudgetRequest& request);
BudgetReservationOutcome execute_reserve_budget(const CellServiceOptions& options,
                                                const ReserveBudgetRequest& request);
BudgetReservationOutcome execute_settle_budget(const CellServiceOptions& options,
                                               const SettleBudgetRequest& request);
BudgetReservationOutcome execute_release_budget(const CellServiceOptions& options,
                                                const ReleaseBudgetRequest& request);
BudgetReservationOutcome execute_expire_budget(const CellServiceOptions& options,
                                               const ExpireBudgetReservationRequest& request);
BudgetRoleOutcome execute_publish_budget_role(const CellServiceOptions& options,
                                              const PublishBudgetRoleRequest& request);
BudgetGrantIssueOutcome execute_issue_budget_grant(const CellServiceOptions& options,
                                                   const IssueBudgetGrantRequest& request);
BudgetGrantRevokeOutcome execute_revoke_budget_grant(const CellServiceOptions& options,
                                                     const RevokeBudgetGrantRequest& request);
BudgetOwnerOutcome execute_add_budget_owner(const CellServiceOptions& options,
                                            const AddBudgetOwnerRequest& request);
BudgetOwnerOutcome execute_remove_budget_owner(const CellServiceOptions& options,
                                               const RemoveBudgetOwnerRequest& request);

Result<budget::BudgetPeriodView> read_budget_period(const CellServiceOptions& options,
                                                    const GetBudgetPeriodQuery& query);
Result<budget::BudgetPeriodPage> list_budget_periods(const CellServiceOptions& options,
                                                     const ListBudgetPeriodsQuery& query);
Result<budget::BudgetNodeView> read_budget_node(const CellServiceOptions& options,
                                                const GetBudgetNodeQuery& query);
Result<budget::BudgetNodePage> list_budget_nodes(const CellServiceOptions& options,
                                                 const ListBudgetNodesQuery& query);
Result<budget::BudgetEntryPage> list_budget_entries(const CellServiceOptions& options,
                                                    const ListBudgetEntriesQuery& query);
Result<budget::BudgetReservationPage> list_budget_reservations(
    const CellServiceOptions& options, const ListBudgetReservationsQuery& query);
Result<budget::BudgetReservationPage> list_due_budget_reservations(
    const CellServiceOptions& options, const ListDueBudgetReservationsQuery& query);
Result<budget::BudgetUsageView> read_budget_usage(const CellServiceOptions& options,
                                                  const BudgetUsageQuery& query);
Result<budget::BudgetPeriodReport> read_budget_period_report(
    const CellServiceOptions& options, const BudgetPeriodReportQuery& query);
Result<budget::BudgetRolePage> list_budget_roles(const CellServiceOptions& options,
                                                 const ListBudgetRolesQuery& query);
Result<budget::BudgetGrantPage> list_budget_grants(const CellServiceOptions& options,
                                                   const ListBudgetGrantsQuery& query);
Result<budget::BudgetOwnerPage> list_budget_owners(const CellServiceOptions& options,
                                                   const ListBudgetOwnersQuery& query);
Result<budget::BudgetEffectivePermissions> read_budget_effective_permissions(
    const CellServiceOptions& options, const BudgetEffectivePermissionsQuery& query);

} // namespace oly::cell_svc::detail
