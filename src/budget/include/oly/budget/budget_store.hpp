// OLY · budget: persistence/port contract for tenant budget accounting.
//
// Implementations own the mutable node/period heads, the immutable entry journal,
// role/grant history, resumable reservations and idempotent command receipts. Callers
// supply already-signed command identities and canonical request digests; a storage
// adapter re-checks the digest and never turns an ambiguous COMMIT into a definite
// negative answer.
#pragma once

#include "oly/budget/budget.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace oly::budget {

struct BudgetPeriodOpenResult {
    BudgetPeriodView period;
    BudgetNodeView root;
    bool replayed{};
};

struct BudgetPeriodStateResult {
    BudgetPeriodView period;
    bool replayed{};
};

struct BudgetGrantResult {
    BudgetPeriodView period;
    BudgetNodeView root;
    BudgetEntry entry;
    bool replayed{};
};

// One allocation/reclaim changes both heads: parent.allocated_out and child.limit.
// Each changed head gets its own immutable entry (at most two per command).
struct BudgetAllocationResult {
    BudgetNodeView parent;
    BudgetNodeView child;
    std::vector<BudgetEntry> entries;
    bool replayed{};
};

// Transfer moves unused capacity between two disjoint non-root subtrees of one period.
// Source, target and (when they differ) both parents change heads, each with one entry.
struct BudgetTransferResult {
    BudgetNodeView source;
    BudgetNodeView target;
    std::vector<BudgetEntry> entries;
    bool replayed{};
};

struct BudgetReservationResult {
    BudgetReservation reservation;
    BudgetNodeView node;
    BudgetEntry entry;
    bool replayed{};
};

struct BudgetRoleResult {
    BudgetRoleView role;
    bool replayed{};
};

struct BudgetGrantIssueResult {
    BudgetGrantView grant;
    bool replayed{};
};

struct BudgetGrantRevokeResult {
    BudgetGrantView grant;
    std::uint64_t revoked_descendants{};
    bool replayed{};
};

struct BudgetOwnerResult {
    BudgetOwnerView owner;
    std::uint64_t owners_remaining{};
    bool replayed{};
};

class BudgetStore {
public:
    virtual ~BudgetStore() = default;

    // Period lifecycle and inbound entitlement grants.
    virtual Result<BudgetPeriodOpenResult> open_period(
        const OpenBudgetPeriodRequest& request) = 0;
    virtual Result<BudgetPeriodStateResult> begin_close_period(
        const BeginCloseBudgetPeriodRequest& request) = 0;
    virtual Result<BudgetPeriodStateResult> close_period(
        const CloseBudgetPeriodRequest& request) = 0;
    virtual Result<BudgetGrantResult> grant_budget(const GrantBudgetRequest& request) = 0;
    virtual Result<BudgetGrantResult> downgrade_budget(
        const DowngradeBudgetRequest& request) = 0;

    // Tree allocation and reclaim. Reclaim only moves unused (never consumed/reserved).
    virtual Result<BudgetAllocationResult> allocate(const AllocateBudgetRequest& request) = 0;
    virtual Result<BudgetAllocationResult> reclaim(const ReclaimBudgetRequest& request) = 0;
    // Escrow relocation between disjoint non-root subtrees; never moves consumed/reserved.
    virtual Result<BudgetTransferResult> transfer(const TransferBudgetRequest& request) = 0;

    // In-flight reservations. Reserve is the only hot-path mutation; settle/release
    // finalize exactly once.
    virtual Result<BudgetReservationResult> reserve(const ReserveBudgetRequest& request) = 0;
    virtual Result<BudgetReservationResult> settle(const SettleBudgetRequest& request) = 0;
    virtual Result<BudgetReservationResult> release(const ReleaseBudgetRequest& request) = 0;
    virtual Result<BudgetReservationResult> expire(
        const ExpireBudgetReservationRequest& request) = 0;

    // Resource-level role and grant governance.
    virtual Result<BudgetRoleResult> publish_role(const PublishBudgetRoleRequest& request) = 0;
    virtual Result<BudgetGrantIssueResult> issue_grant(
        const IssueBudgetGrantRequest& request) = 0;
    virtual Result<BudgetGrantRevokeResult> revoke_grant(
        const RevokeBudgetGrantRequest& request) = 0;
    virtual Result<BudgetOwnerResult> add_owner(const AddBudgetOwnerRequest& request) = 0;
    virtual Result<BudgetOwnerResult> remove_owner(const RemoveBudgetOwnerRequest& request) = 0;

    // Bounded read faces. Every read checks the actor's effective permissions inside
    // the same transaction/snapshot that produced the rows.
    virtual Result<BudgetPeriodView> get_period(const GetBudgetPeriodRequest& request) = 0;
    virtual Result<BudgetPeriodPage> list_periods(const ListBudgetPeriodsRequest& request) = 0;
    virtual Result<BudgetNodeView> get_node(const GetBudgetNodeRequest& request) = 0;
    virtual Result<BudgetNodePage> list_nodes(const ListBudgetNodesRequest& request) = 0;
    virtual Result<BudgetEntryPage> list_entries(const ListBudgetEntriesRequest& request) = 0;
    virtual Result<BudgetReservationPage> list_reservations(
        const ListBudgetReservationsRequest& request) = 0;
    virtual Result<BudgetReservationPage> list_due_reservations(
        const ListDueBudgetReservationsRequest& request) = 0;
    virtual Result<BudgetUsageView> usage(const BudgetUsageRequest& request) = 0;
    virtual Result<BudgetPeriodReport> period_report(
        const BudgetPeriodReportRequest& request) = 0;
    virtual Result<BudgetRolePage> list_roles(const ListBudgetRolesRequest& request) = 0;
    virtual Result<BudgetGrantPage> list_grants(const ListBudgetGrantsRequest& request) = 0;
    virtual Result<BudgetOwnerPage> list_owners(const ListBudgetOwnersRequest& request) = 0;
    virtual Result<BudgetEffectivePermissions> effective_permissions(
        const BudgetEffectivePermissionsRequest& request) = 0;
};

} // namespace oly::budget
