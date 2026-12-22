// OLY · cell_svc: F4 tenant budget service contract. Mutations are server-signed Cell
// command attempts over the deterministic tenant budget control resource; the durable
// port owns receipts, row locks and the period/node state machine. This layer only
// validates structure, issues the identity, computes the canonical digest and maps a
// lost COMMIT to cell::UnknownCommit. Every mutation names the authenticated actor
// explicitly; the HTTP edge injects it and never reads it from a client body/query.
#pragma once

#include "oly/budget/budget.hpp"
#include "oly/budget/budget_store.hpp"
#include "oly/cell/store.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace oly::cell_svc {

// Every mutation observes the same durable outcome algebra as worlds/scenes/memories:
// the store's own result, a definite non-commit, or an unknown COMMIT that must be
// reconciled under the original command key.
using BudgetPeriodOpenOutcome =
    std::variant<budget::BudgetPeriodOpenResult, cell::NotCommitted, cell::UnknownCommit>;
using BudgetPeriodStateOutcome =
    std::variant<budget::BudgetPeriodStateResult, cell::NotCommitted, cell::UnknownCommit>;
using BudgetGrantOutcome =
    std::variant<budget::BudgetGrantResult, cell::NotCommitted, cell::UnknownCommit>;
using BudgetAllocationOutcome =
    std::variant<budget::BudgetAllocationResult, cell::NotCommitted, cell::UnknownCommit>;
using BudgetTransferOutcome =
    std::variant<budget::BudgetTransferResult, cell::NotCommitted, cell::UnknownCommit>;
using BudgetReservationOutcome =
    std::variant<budget::BudgetReservationResult, cell::NotCommitted, cell::UnknownCommit>;
using BudgetRoleOutcome =
    std::variant<budget::BudgetRoleResult, cell::NotCommitted, cell::UnknownCommit>;
using BudgetGrantIssueOutcome =
    std::variant<budget::BudgetGrantIssueResult, cell::NotCommitted, cell::UnknownCommit>;
using BudgetGrantRevokeOutcome =
    std::variant<budget::BudgetGrantRevokeResult, cell::NotCommitted, cell::UnknownCommit>;
using BudgetOwnerOutcome =
    std::variant<budget::BudgetOwnerResult, cell::NotCommitted, cell::UnknownCommit>;

// ── Period lifecycle / inbound entitlement ──────────────────────────────────

struct OpenBudgetPeriodRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::int64_t starts_at_ms{};
    std::int64_t ends_at_ms{};
    budget::BudgetCarryoverPolicy carryover_policy{budget::BudgetCarryoverPolicy::none};
    // Authenticated caller injected by the trusted HTTP edge.
    PrincipalId actor;
    // Required stable retry key; the command ULID timestamp is the signed issue time.
    CommandId command;
};

struct BeginCloseBudgetPeriodRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    PrincipalId actor;
    CommandId command;
};

struct CloseBudgetPeriodRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    PrincipalId actor;
    CommandId command;
};

// Root grant: the only inbound entitlement entry point.
struct GrantBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::int64_t amount{};
    std::string source_ref;
    PrincipalId actor;
    CommandId command;
};

// Root downgrade: removes only still-available root limit; never erases committed or
// in-flight usage and never becomes an implicit "unlimited".
struct DowngradeBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::int64_t amount{};
    PrincipalId actor;
    CommandId command;
};

// ── Tree allocation / reclaim ───────────────────────────────────────────────

struct AllocateBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetNodeId parent_node;
    budget::BudgetNodeRef child;
    std::int64_t amount{};
    PrincipalId actor;
    CommandId command;
};

struct ReclaimBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetNodeId node;
    std::int64_t amount{};
    PrincipalId actor;
    CommandId command;
};

// Escrow relocation between two disjoint non-root subtrees of one open period: moves
// only still-unused capacity; consumed/reserved amounts never move.
struct TransferBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetNodeId source_node;
    budget::BudgetNodeId target_node;
    std::int64_t amount{};
    PrincipalId actor;
    CommandId command;
};

// ── Hot-path reservations ───────────────────────────────────────────────────

struct ReserveBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetNodeId node;
    std::int64_t amount{};
    std::optional<std::int64_t> expires_at_ms;
    budget::BudgetExpiryPolicy expiry_policy{budget::BudgetExpiryPolicy::manual};
    PrincipalId actor;
    CommandId command;
};

struct SettleBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetReservationId reservation;
    std::int64_t actual_amount{};
    PrincipalId actor;
    CommandId command;
};

struct ReleaseBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetReservationId reservation;
    PrincipalId actor;
    CommandId command;
};

// Finalize one due lease reservation as expired (releases reserved amount once).
struct ExpireBudgetReservationRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetReservationId reservation;
    PrincipalId actor;
    CommandId command;
};

// ── Resource-level role / grant / owner governance ──────────────────────────

struct PublishBudgetRoleRequest {
    cell::TenantId tenant;
    std::string role_name;
    budget::BudgetPermissionMask permissions{};
    std::uint32_t max_delegation_depth{};
    PrincipalId actor;
    CommandId command;
};

struct IssueBudgetGrantRequest {
    cell::TenantId tenant;
    PrincipalId principal; // Target principal, not the authenticated actor.
    std::string role_name;
    std::uint64_t role_revision{};
    budget::BudgetPermissionMask extra_permissions{};
    std::optional<budget::BudgetGrantId> parent_grant;
    std::optional<std::int64_t> expires_at_ms;
    PrincipalId actor;
    CommandId command;
};

struct RevokeBudgetGrantRequest {
    cell::TenantId tenant;
    budget::BudgetGrantId grant;
    PrincipalId actor;
    CommandId command;
};

struct AddBudgetOwnerRequest {
    cell::TenantId tenant;
    PrincipalId principal;
    PrincipalId actor;
    CommandId command;
};

struct RemoveBudgetOwnerRequest {
    cell::TenantId tenant;
    PrincipalId principal;
    PrincipalId actor;
    CommandId command;
};

// ── Read faces (reader is the authenticated caller; store re-checks permission) ─

struct GetBudgetPeriodQuery {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    PrincipalId reader;
};

struct ListBudgetPeriodsQuery {
    cell::TenantId tenant;
    std::optional<std::string> unit;
    std::uint32_t limit{budget::max_budget_period_page};
    std::optional<std::uint64_t> after_period_no;
    PrincipalId reader;
};

struct GetBudgetNodeQuery {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetNodeId node;
    PrincipalId reader;
};

struct ListBudgetNodesQuery {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<budget::BudgetNodeKind> kind;
    std::optional<budget::BudgetNodeId> parent_node;
    std::uint32_t limit{budget::max_budget_node_page};
    std::optional<budget::BudgetNodeId> after_node;
    PrincipalId reader;
};

struct ListBudgetEntriesQuery {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<budget::BudgetNodeId> node;
    std::uint32_t limit{budget::max_budget_entry_page};
    std::optional<std::int64_t> after_at_ms;
    std::optional<budget::BudgetEntryId> after_entry;
    PrincipalId reader;
};

struct ListBudgetReservationsQuery {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<budget::BudgetReservationState> state;
    std::optional<budget::BudgetNodeId> node;
    std::uint32_t limit{budget::max_budget_reservation_page};
    std::optional<budget::BudgetReservationId> after_reservation;
    PrincipalId reader;
};

struct ListDueBudgetReservationsQuery {
    cell::TenantId tenant;
    std::string unit;
    std::uint32_t limit{budget::max_budget_due_reservation_page};
    PrincipalId reader;
};

struct BudgetPeriodReportQuery {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    PrincipalId reader;
};

struct BudgetUsageQuery {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<budget::BudgetNodeId> node;
    std::optional<budget::BudgetEntryKind> kind;
    PrincipalId reader;
};

struct ListBudgetRolesQuery {
    cell::TenantId tenant;
    std::uint32_t limit{budget::max_budget_role_page};
    std::optional<std::string> after_role_name;
    std::optional<std::uint64_t> after_revision;
    PrincipalId reader;
};

struct ListBudgetGrantsQuery {
    cell::TenantId tenant;
    std::optional<PrincipalId> principal;
    std::uint32_t limit{budget::max_budget_grant_page};
    std::optional<budget::BudgetGrantId> after_grant;
    PrincipalId reader;
};

struct ListBudgetOwnersQuery {
    cell::TenantId tenant;
    std::uint32_t limit{budget::max_budget_owner_page};
    std::optional<PrincipalId> after_principal;
    PrincipalId reader;
};

struct BudgetEffectivePermissionsQuery {
    cell::TenantId tenant;
    PrincipalId principal;
    std::optional<std::int64_t> at_ms;
    PrincipalId reader;
};

} // namespace oly::cell_svc
