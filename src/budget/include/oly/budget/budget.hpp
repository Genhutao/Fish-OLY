// OLY · budget: F4 persistent tenant budget accounting and governance contract.
//
// A budget is a versioned tree of tenant-scoped accounts inside one accounting period
// and one unit of account. Authority is split into immutable entries (append-only
// journal), mutable per-node heads, immutable role policies/grant history and
// idempotent command receipts. All settlement is integer; no floating point value is
// ever an accounting total. Domain helpers here are pure: validation, canonical
// digests, period state transitions, tree/total invariants and deterministic identity
// derivation. Storage adapters own row locks and transaction boundaries.
#pragma once

#include "oly/budget/id.hpp"
#include "oly/cell/command_identity.hpp"
#include "oly/core/result.hpp"
#include "oly/world/world.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace oly::budget {

inline constexpr std::uint32_t budget_ledger_version = 1;
inline constexpr const char* budget_action_open_period = "budget.period.open";
inline constexpr const char* budget_action_begin_close = "budget.period.begin_close";
inline constexpr const char* budget_action_close_period = "budget.period.close";
inline constexpr const char* budget_action_grant = "budget.grant";
inline constexpr const char* budget_action_downgrade = "budget.downgrade";
inline constexpr const char* budget_action_allocate = "budget.allocate";
inline constexpr const char* budget_action_reclaim = "budget.reclaim";
inline constexpr const char* budget_action_transfer = "budget.transfer";
inline constexpr const char* budget_action_reserve = "budget.reserve";
inline constexpr const char* budget_action_settle = "budget.settle";
inline constexpr const char* budget_action_release = "budget.release";
inline constexpr const char* budget_action_expire = "budget.expire";
inline constexpr const char* budget_action_publish_role = "budget.role.publish";
inline constexpr const char* budget_action_issue_grant = "budget.grant.issue";
inline constexpr const char* budget_action_revoke_grant = "budget.grant.revoke";
inline constexpr const char* budget_action_add_owner = "budget.owner.add";
inline constexpr const char* budget_action_remove_owner = "budget.owner.remove";

inline constexpr std::uint32_t max_budget_period_page = 64;
inline constexpr std::uint32_t max_budget_node_page = 256;
inline constexpr std::uint32_t max_budget_entry_page = 256;
inline constexpr std::uint32_t max_budget_reservation_page = 256;
inline constexpr std::uint32_t max_budget_due_reservation_page = 256;
inline constexpr std::uint32_t max_budget_role_page = 128;
inline constexpr std::uint32_t max_budget_grant_page = 256;
inline constexpr std::uint32_t max_budget_owner_page = 256;
inline constexpr std::size_t max_budget_source_ref_bytes = 128;

// ── Vocabulary ───────────────────────────────────────────────────────────────

enum class BudgetNodeKind : std::uint8_t { tenant = 1, world = 2, principal = 3, partition = 4 };
enum class BudgetPeriodState : std::uint8_t { open = 1, closing = 2, closed = 3 };
enum class BudgetCarryoverPolicy : std::uint8_t { none = 1, carry = 2 };
enum class BudgetReservationState : std::uint8_t {
    reserved = 1,
    settled = 2,
    released = 3,
    expired = 4,
};
// manual: expires_at_ms is informational only and is never auto-released.
// lease: the reservation is an explicit TTL lease; once database time reaches
// expires_at_ms a bounded expiry command may release it exactly once.
enum class BudgetExpiryPolicy : std::uint8_t { manual = 1, lease = 2 };

enum class BudgetEntryKind : std::uint8_t {
    grant = 1,
    allocate = 2,
    reclaim = 3,
    reserve = 4,
    release = 5,
    settle = 6,
    carry_out = 7,
    carry_in = 8,
    downgrade = 9,
    forfeit = 10,
    // Escrow relocation between two disjoint subtrees of the same period tree.
    transfer_out = 11,
    transfer_in = 12,
    // Explicit TTL-lease expiry: releases the remaining reserved amount once.
    expire = 13,
};

const char* budget_node_kind_name(BudgetNodeKind kind) noexcept;
std::optional<BudgetNodeKind> budget_node_kind_from_name(std::string_view name) noexcept;
const char* budget_period_state_name(BudgetPeriodState state) noexcept;
std::optional<BudgetPeriodState> budget_period_state_from_name(std::string_view name) noexcept;
const char* budget_carryover_policy_name(BudgetCarryoverPolicy policy) noexcept;
std::optional<BudgetCarryoverPolicy> budget_carryover_policy_from_name(
    std::string_view name) noexcept;
const char* budget_reservation_state_name(BudgetReservationState state) noexcept;
std::optional<BudgetReservationState> budget_reservation_state_from_name(
    std::string_view name) noexcept;
const char* budget_expiry_policy_name(BudgetExpiryPolicy policy) noexcept;
std::optional<BudgetExpiryPolicy> budget_expiry_policy_from_name(
    std::string_view name) noexcept;
const char* budget_entry_kind_name(BudgetEntryKind kind) noexcept;
std::optional<BudgetEntryKind> budget_entry_kind_from_name(std::string_view name) noexcept;

// ── Scope and tree references ────────────────────────────────────────────────

// Tenant-local account address inside one (unit, period). The tenant root is the
// only kind without a reference; every other kind names exactly one resource.
struct BudgetNodeRef {
    BudgetNodeKind kind{BudgetNodeKind::tenant};
    world::WorldId world;
    PrincipalId principal;
    std::int32_t partition_id{0};

    friend bool operator==(const BudgetNodeRef&, const BudgetNodeRef&) = default;
};

Result<void> validate_budget_node_ref(const BudgetNodeRef& ref);

// Parent/child kind matrix: allocation is top-down and leaves consume locally.
inline bool budget_parent_kind_allows(BudgetNodeKind parent, BudgetNodeKind child) noexcept {
    if (parent == BudgetNodeKind::tenant) {
        return child == BudgetNodeKind::world || child == BudgetNodeKind::principal ||
               child == BudgetNodeKind::partition;
    }
    if (parent == BudgetNodeKind::world) {
        return child == BudgetNodeKind::principal || child == BudgetNodeKind::partition;
    }
    return false;
}

// ── Stored rows and views ────────────────────────────────────────────────────

struct BudgetPeriodView {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetPeriodId period_id;
    std::int64_t starts_at_ms{};
    std::int64_t ends_at_ms{};
    BudgetPeriodState state{BudgetPeriodState::open};
    BudgetCarryoverPolicy carryover_policy{BudgetCarryoverPolicy::none};
    std::int64_t carry_in_amount{};
    std::uint64_t revision{};
    std::int64_t created_at_ms{};
    std::optional<std::int64_t> closed_at_ms;

    friend bool operator==(const BudgetPeriodView&, const BudgetPeriodView&) = default;
};

struct BudgetNodeView {
    BudgetNodeId node_id;
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetNodeKind kind{BudgetNodeKind::tenant};
    std::optional<BudgetNodeId> parent_node;
    std::optional<world::WorldId> world;
    std::optional<PrincipalId> principal;
    std::optional<std::int32_t> partition_id;
    std::int64_t limit_amount{};
    std::int64_t allocated_out{};
    std::int64_t consumed{};
    std::int64_t reserved{};
    std::uint64_t revision{};
    std::int64_t created_at_ms{};
    std::int64_t updated_at_ms{};

    friend bool operator==(const BudgetNodeView&, const BudgetNodeView&) = default;
};

// Available amount of one node: limit - allocated_out - consumed - reserved.
std::int64_t budget_node_available(const BudgetNodeView& node) noexcept;

struct BudgetEntry {
    BudgetEntryId entry_id;
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetNodeId node_id;
    BudgetEntryKind kind{BudgetEntryKind::grant};
    std::int64_t amount{};
    std::int64_t limit_delta{};
    std::int64_t allocated_out_delta{};
    std::int64_t consumed_delta{};
    std::int64_t reserved_delta{};
    std::int64_t limit_after{};
    std::int64_t allocated_after{};
    std::int64_t consumed_after{};
    std::int64_t reserved_after{};
    CommandId command;
    cell::RequestDigest digest;
    PrincipalId actor;
    std::int64_t at_ms{};

    friend bool operator==(const BudgetEntry&, const BudgetEntry&) = default;
};

struct BudgetReservation {
    BudgetReservationId reservation_id;
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetNodeId node_id;
    std::int64_t amount{};
    std::optional<std::int64_t> settled_amount;
    BudgetReservationState state{BudgetReservationState::reserved};
    CommandId command;
    cell::RequestDigest digest;
    PrincipalId actor;
    std::int64_t created_at_ms{};
    std::int64_t updated_at_ms{};
    std::optional<std::int64_t> expires_at_ms;
    BudgetExpiryPolicy expiry_policy{BudgetExpiryPolicy::manual};

    friend bool operator==(const BudgetReservation&, const BudgetReservation&) = default;
};

struct BudgetRoleView {
    cell::TenantId tenant;
    std::string role_name;
    std::uint64_t revision{};
    BudgetPermissionMask permissions{};
    std::uint32_t max_delegation_depth{};
    std::int64_t created_at_ms{};

    friend bool operator==(const BudgetRoleView&, const BudgetRoleView&) = default;
};

struct BudgetGrantView {
    BudgetGrantId grant_id;
    cell::TenantId tenant;
    PrincipalId principal;
    std::string role_name;
    std::uint64_t role_revision{};
    BudgetPermissionMask extra_permissions{};
    BudgetPermissionMask effective_permissions{};
    std::optional<BudgetGrantId> parent_grant;
    std::uint32_t depth{};
    std::uint32_t remaining_depth{};
    PrincipalId issuer;
    CommandId command;
    std::int64_t issued_at_ms{};
    std::optional<std::int64_t> expires_at_ms;
    std::optional<std::int64_t> revoked_at_ms;

    friend bool operator==(const BudgetGrantView&, const BudgetGrantView&) = default;
};

struct BudgetOwnerView {
    cell::TenantId tenant;
    PrincipalId principal;
    PrincipalId added_by;
    std::int64_t added_at_ms{};

    friend bool operator==(const BudgetOwnerView&, const BudgetOwnerView&) = default;
};

struct BudgetEntryKindTotal {
    BudgetEntryKind kind{BudgetEntryKind::grant};
    std::uint64_t count{};
    std::int64_t amount{};

    friend bool operator==(const BudgetEntryKindTotal&, const BudgetEntryKindTotal&) = default;
};

// Usage read face. Derived totals come from the immutable entries; `reconciled` is
// true only when every delta sum and the latest snapshot equal the mutable node head.
struct BudgetUsageView {
    BudgetPeriodView period;
    BudgetNodeView node;
    std::vector<BudgetEntryKindTotal> entry_totals;
    std::uint64_t entries_scanned{};
    bool reconciled{};

    friend bool operator==(const BudgetUsageView&, const BudgetUsageView&) = default;
};

struct BudgetEffectivePermissions {
    cell::TenantId tenant;
    PrincipalId principal;
    bool owner{};
    BudgetPermissionMask permissions{};
    std::vector<BudgetGrantView> grants;

    friend bool operator==(const BudgetEffectivePermissions&,
                           const BudgetEffectivePermissions&) = default;
};

// ── Bounded pages ────────────────────────────────────────────────────────────

struct BudgetPeriodPage {
    std::vector<BudgetPeriodView> periods;
    bool truncated{};
};

struct BudgetNodePage {
    std::vector<BudgetNodeView> nodes;
    bool truncated{};
};

struct BudgetEntryPage {
    std::vector<BudgetEntry> entries;
    bool truncated{};
};

struct BudgetRolePage {
    std::vector<BudgetRoleView> roles;
    bool truncated{};
};

struct BudgetGrantPage {
    std::vector<BudgetGrantView> grants;
    bool truncated{};
};

struct BudgetOwnerPage {
    std::vector<BudgetOwnerView> owners;
    bool truncated{};
};

// Bounded reservation audit face. Reservations are listed by reservation_id keyset with
// optional state/node filters so operators can find outstanding or stale in-flight work
// without touching the immutable entry journal.
struct ListBudgetReservationsRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<BudgetReservationState> state;
    std::optional<BudgetNodeId> node;
    std::uint32_t limit{max_budget_reservation_page};
    std::optional<BudgetReservationId> after_reservation;
    PrincipalId actor;
};

struct BudgetReservationPage {
    std::vector<BudgetReservation> reservations;
    bool truncated{};
};

// Bounded due-lease scan ordered by (expires_at_ms, reservation_id) against database
// time. Only reserved lease rows with expires_at_ms <= now are returned.
struct ListDueBudgetReservationsRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint32_t limit{max_budget_due_reservation_page};
    PrincipalId actor;
};

// Period report: one bounded aggregate over every node/entry of one period. Totals are
// the sum of the mutable heads; `entry_totals` aggregates the immutable journal by kind,
// and `reconciled` is true only when the per-kind delta sums reproduce the head totals.
struct BudgetPeriodReport {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetPeriodState state{BudgetPeriodState::open};
    std::uint64_t revision{};
    std::uint64_t node_count{};
    std::int64_t limit_total{};
    std::int64_t allocated_total{};
    std::int64_t consumed_total{};
    std::int64_t reserved_total{};
    std::int64_t available_total{};
    std::vector<BudgetEntryKindTotal> entry_totals;
    std::uint64_t entries_scanned{};
    bool reconciled{};
};

struct BudgetPeriodReportRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    PrincipalId actor;
};

// ── Mutation requests (domain/store layer; identity is already signed) ───────

struct OpenBudgetPeriodRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::int64_t starts_at_ms{};
    std::int64_t ends_at_ms{};
    BudgetCarryoverPolicy carryover_policy{BudgetCarryoverPolicy::none};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct BeginCloseBudgetPeriodRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct CloseBudgetPeriodRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// Root grant is the only inbound entitlement entry point. Subscriptions/entitlements
// are expected to translate into this command; no subscription lifecycle lives here.
struct GrantBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::int64_t amount{};
    std::string source_ref;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// Root downgrade is the explicit entitlement-reduction path. It may only remove root
// limit that is still available (not allocated, consumed or reserved), so an existing
// grant/entitlement reduction can never erase committed or in-flight usage, and it
// never falls back to "no budget = unlimited".
struct DowngradeBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::int64_t amount{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// Allocate from an existing parent to an existing or newly created child address.
// A new child's BudgetNodeId is derived deterministically from the command key.
struct AllocateBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetNodeId parent_node;
    BudgetNodeRef child;
    std::int64_t amount{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// Reclaim only unused child limit (limit - allocated_out - consumed - reserved); a
// reclaim can never move already allocated, consumed or in-flight reserved amounts back
// up the tree.
struct ReclaimBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetNodeId node;
    std::int64_t amount{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// Move still-unused capacity between two non-root nodes of the same period tree whose
// subtrees do not contain each other. The source loses limit, the target gains it, and
// each affected parent's allocated_out moves by the same amount (same-parent transfers
// net to zero on the shared parent). Consumed/reserved amounts are never moved.
struct TransferBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetNodeId source_node;
    BudgetNodeId target_node;
    std::int64_t amount{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct ReserveBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetNodeId node;
    std::int64_t amount{};
    std::optional<std::int64_t> expires_at_ms;
    BudgetExpiryPolicy expiry_policy{BudgetExpiryPolicy::manual};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct SettleBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetReservationId reservation;
    std::int64_t actual_amount{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct ReleaseBudgetRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetReservationId reservation;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// Expire one due TTL lease: only reserved rows created with expiry_policy=lease and
// expires_at_ms <= database time can transition to expired; final rows stay frozen.
struct ExpireBudgetReservationRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetReservationId reservation;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct PublishBudgetRoleRequest {
    cell::TenantId tenant;
    std::string role_name;
    BudgetPermissionMask permissions{};
    std::uint32_t max_delegation_depth{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct IssueBudgetGrantRequest {
    cell::TenantId tenant;
    PrincipalId principal;
    std::string role_name;
    std::uint64_t role_revision{};
    BudgetPermissionMask extra_permissions{};
    std::optional<BudgetGrantId> parent_grant;
    std::optional<std::int64_t> expires_at_ms;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct RevokeBudgetGrantRequest {
    cell::TenantId tenant;
    BudgetGrantId grant;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct AddBudgetOwnerRequest {
    cell::TenantId tenant;
    PrincipalId principal;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct RemoveBudgetOwnerRequest {
    cell::TenantId tenant;
    PrincipalId principal;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

// ── Read requests (actor is the authenticated caller; storage re-checks permission) ─

struct GetBudgetPeriodRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    PrincipalId actor;
};

struct ListBudgetPeriodsRequest {
    cell::TenantId tenant;
    std::optional<std::string> unit;
    std::uint32_t limit{max_budget_period_page};
    std::optional<std::uint64_t> after_period_no;
    PrincipalId actor;
};

struct GetBudgetNodeRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    BudgetNodeId node;
    PrincipalId actor;
};

struct ListBudgetNodesRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<BudgetNodeKind> kind;
    std::optional<BudgetNodeId> parent_node;
    std::uint32_t limit{max_budget_node_page};
    std::optional<BudgetNodeId> after_node;
    PrincipalId actor;
};

struct ListBudgetEntriesRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<BudgetNodeId> node;
    std::uint32_t limit{max_budget_entry_page};
    // Keyset cursor: entries ordered by (at_ms, entry_id); the cursor pair is exclusive.
    std::optional<std::int64_t> after_at_ms;
    std::optional<BudgetEntryId> after_entry;
    PrincipalId actor;
};

struct BudgetUsageRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<BudgetNodeId> node;
    std::optional<BudgetEntryKind> kind;
    PrincipalId actor;
};

struct ListBudgetRolesRequest {
    cell::TenantId tenant;
    std::uint32_t limit{max_budget_role_page};
    std::optional<std::string> after_role_name;
    std::optional<std::uint64_t> after_revision;
    PrincipalId actor;
};

struct ListBudgetGrantsRequest {
    cell::TenantId tenant;
    std::optional<PrincipalId> principal;
    std::uint32_t limit{max_budget_grant_page};
    std::optional<BudgetGrantId> after_grant;
    PrincipalId actor;
};

struct ListBudgetOwnersRequest {
    cell::TenantId tenant;
    std::uint32_t limit{max_budget_owner_page};
    std::optional<PrincipalId> after_principal;
    PrincipalId actor;
};

struct BudgetEffectivePermissionsRequest {
    cell::TenantId tenant;
    PrincipalId principal;
    std::optional<std::int64_t> at_ms;
    PrincipalId actor;
};

// ── Deterministic identities and canonical digests ──────────────────────────

// The tenant budget control stream id is NOT a Cell stream. It only gives the signed
// command key a stable tenant-scoped resource bit; no stream head/facts are written.
cell::StreamId budget_control_stream_id(cell::TenantId tenant);

BudgetPeriodId budget_period_id_for(const cell::CommandKey& key);
BudgetNodeId budget_node_id_for(const cell::CommandKey& key);
BudgetEntryId budget_entry_id_for(const cell::CommandKey& key, std::uint32_t ordinal);
BudgetReservationId budget_reservation_id_for(const cell::CommandKey& key);
BudgetGrantId budget_grant_id_for(const cell::CommandKey& key);

Result<cell::RequestDigest> digest_open_budget_period(const OpenBudgetPeriodRequest& request);
Result<cell::RequestDigest> digest_begin_close_budget_period(
    const BeginCloseBudgetPeriodRequest& request);
Result<cell::RequestDigest> digest_close_budget_period(const CloseBudgetPeriodRequest& request);
Result<cell::RequestDigest> digest_grant_budget(const GrantBudgetRequest& request);
Result<cell::RequestDigest> digest_downgrade_budget(const DowngradeBudgetRequest& request);
Result<cell::RequestDigest> digest_allocate_budget(const AllocateBudgetRequest& request);
Result<cell::RequestDigest> digest_reclaim_budget(const ReclaimBudgetRequest& request);
Result<cell::RequestDigest> digest_transfer_budget(const TransferBudgetRequest& request);
Result<cell::RequestDigest> digest_reserve_budget(const ReserveBudgetRequest& request);
Result<cell::RequestDigest> digest_settle_budget(const SettleBudgetRequest& request);
Result<cell::RequestDigest> digest_release_budget(const ReleaseBudgetRequest& request);
Result<cell::RequestDigest> digest_expire_budget(const ExpireBudgetReservationRequest& request);
Result<cell::RequestDigest> digest_publish_budget_role(const PublishBudgetRoleRequest& request);
Result<cell::RequestDigest> digest_issue_budget_grant(const IssueBudgetGrantRequest& request);
Result<cell::RequestDigest> digest_revoke_budget_grant(const RevokeBudgetGrantRequest& request);
Result<cell::RequestDigest> digest_add_budget_owner(const AddBudgetOwnerRequest& request);
Result<cell::RequestDigest> digest_remove_budget_owner(const RemoveBudgetOwnerRequest& request);

// ── Validation and pure algebra ─────────────────────────────────────────────

Result<void> validate_budget_tenant(cell::TenantId tenant);
Result<void> validate_budget_period_no(std::uint64_t period_no);
Result<void> validate_budget_time_window(std::int64_t starts_at_ms, std::int64_t ends_at_ms);
Result<void> validate_budget_amount(std::int64_t amount);
Result<void> validate_budget_source_ref(std::string_view source_ref);

Result<void> validate_open_budget_period_request(const OpenBudgetPeriodRequest& request);
Result<void> validate_begin_close_budget_period_request(
    const BeginCloseBudgetPeriodRequest& request);
Result<void> validate_close_budget_period_request(const CloseBudgetPeriodRequest& request);
Result<void> validate_grant_budget_request(const GrantBudgetRequest& request);
Result<void> validate_downgrade_budget_request(const DowngradeBudgetRequest& request);
Result<void> validate_allocate_budget_request(const AllocateBudgetRequest& request);
Result<void> validate_reclaim_budget_request(const ReclaimBudgetRequest& request);
Result<void> validate_transfer_budget_request(const TransferBudgetRequest& request);
Result<void> validate_reserve_budget_request(const ReserveBudgetRequest& request);
Result<void> validate_settle_budget_request(const SettleBudgetRequest& request);
Result<void> validate_release_budget_request(const ReleaseBudgetRequest& request);
Result<void> validate_expire_budget_request(const ExpireBudgetReservationRequest& request);
Result<void> validate_publish_budget_role_request(const PublishBudgetRoleRequest& request);
Result<void> validate_issue_budget_grant_request(const IssueBudgetGrantRequest& request);
Result<void> validate_revoke_budget_grant_request(const RevokeBudgetGrantRequest& request);
Result<void> validate_list_budget_entries_request(const ListBudgetEntriesRequest& request);
Result<void> validate_list_budget_nodes_request(const ListBudgetNodesRequest& request);
Result<void> validate_list_budget_periods_request(const ListBudgetPeriodsRequest& request);
Result<void> validate_list_budget_reservations_request(
    const ListBudgetReservationsRequest& request);
Result<void> validate_list_due_budget_reservations_request(
    const ListDueBudgetReservationsRequest& request);
Result<void> validate_list_budget_roles_request(const ListBudgetRolesRequest& request);
Result<void> validate_list_budget_grants_request(const ListBudgetGrantsRequest& request);
Result<void> validate_list_budget_owners_request(const ListBudgetOwnersRequest& request);
Result<void> validate_budget_period_report_request(
    const BudgetPeriodReportRequest& request);

// Every mutation must carry the exact action expected for its command key and a
// non-nil tenant/actor/command; signing authenticity itself is the service's contract.
Result<void> validate_budget_command_identity(const cell::CommandIdentity& identity,
                                              std::string_view expected_action,
                                              cell::TenantId tenant,
                                              PrincipalId expected_actor);

bool budget_period_transition_allowed(BudgetPeriodState from, BudgetPeriodState to) noexcept;

// Integer delta helpers; all totals are int64 and may never overflow.
Result<std::int64_t> budget_checked_add(std::int64_t base, std::int64_t delta);
Result<std::int64_t> budget_checked_sub(std::int64_t base, std::int64_t delta);

// Validates the structural invariant of one node: every total is non-negative and
// allocated_out + consumed + reserved <= limit without overflowing.
Result<void> validate_budget_node_totals(std::int64_t limit_amount,
                                         std::int64_t allocated_out,
                                         std::int64_t consumed,
                                         std::int64_t reserved);

// Number of whole unused units available to reclaim from a child node: its limit minus
// allocated_out, consumed and reserved (i.e. the node's available remainder), so a
// parent allocation can never drop below its children's allocated limits.
Result<std::int64_t> budget_reclaimable(const BudgetNodeView& node);

// Amount that a closing root may carry into the next period. Only the root's own
// unallocated/unused remainder moves; child allocations are period-scoped.
Result<std::int64_t> budget_carryover_amount(const BudgetNodeView& root);

} // namespace oly::budget
