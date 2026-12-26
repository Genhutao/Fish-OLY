// OLY · cell_svc: F4 tenant budget command issuance and read surface.
//
// The service owns only what the port cannot: the signed command identity over the
// tenant budget control resource, the canonical request digest and the mapping from the
// store's ambiguous-COMMIT code to cell::UnknownCommit. Permission and state decisions
// stay inside the store transaction.
#include "budget_service_impl.hpp"

#include "oly/core/ulid.hpp"

#include <cstdint>
#include <limits>
#include <string>
#include <utility>

namespace oly::cell_svc::detail {
namespace {

constexpr const char* budget_commit_unknown_code = "budget.commit_unknown";

std::int64_t command_issued_at(const CommandId& command) {
    return static_cast<std::int64_t>(Ulid::from_bytes(command.bytes()).timestamp_ms());
}

Error budget_unavailable_error() {
    return err("budget.unavailable", "budget service is not configured");
}

Error budget_invalid_tenant_error() {
    return err("budget.invalid_tenant", "tenant is required");
}

Error budget_invalid_actor_error() {
    return err("budget.invalid_actor", "authenticated actor is required");
}

Error budget_invalid_command_error() {
    return err("budget.invalid_command",
               "command must be an explicit non-nil ULID; reuse the same request on retry");
}

// The budget control resource is not a Cell stream: it only gives the signed key a stable
// tenant-scoped resource bit. Issued time is the command ULID timestamp, never wall time.
Result<cell::CommandIdentity> issue_budget_identity(const CellServiceOptions& options,
                                                    cell::TenantId tenant, PrincipalId actor,
                                                    const char* action,
                                                    const CommandId& command) {
    const cell::StreamKey stream{tenant, budget::budget_control_stream_id(tenant)};
    const cell::CommandKey key{stream, actor, action, command};
    const auto issued_at = command_issued_at(command);
    if (issued_at < 0 ||
        issued_at > std::numeric_limits<std::int64_t>::max() - options.identity_window_ms) {
        return unexpected(err("budget.invalid_command", "command timestamp out of range"));
    }
    const cell::UnixMillis admission_until{issued_at + options.identity_window_ms};
    return cell::issue_identity(key, cell::UnixMillis{issued_at}, admission_until,
                                options.signing_key);
}

bool common_mutation_rejected(const std::shared_ptr<budget::BudgetStore>& store,
                              cell::TenantId tenant, PrincipalId actor, const CommandId& command,
                              Error& rejected) {
    if (!store) {
        rejected = budget_unavailable_error();
        return true;
    }
    if (tenant.is_nil()) {
        rejected = budget_invalid_tenant_error();
        return true;
    }
    if (actor.is_nil()) {
        rejected = budget_invalid_actor_error();
        return true;
    }
    if (command.is_nil()) {
        rejected = budget_invalid_command_error();
        return true;
    }
    return false;
}

Error store_error_for(const cell::CommandIdentity& identity, const Error& error,
                      std::optional<cell::UnknownCommit>& unknown) {
    if (error.code == budget_commit_unknown_code) {
        unknown = cell::UnknownCommit{identity.key, error};
    }
    return error;
}

bool read_rejected(const std::shared_ptr<budget::BudgetStore>& store, cell::TenantId tenant,
                   PrincipalId reader, Error& rejected) {
    if (!store) {
        rejected = budget_unavailable_error();
        return true;
    }
    if (tenant.is_nil()) {
        rejected = budget_invalid_tenant_error();
        return true;
    }
    if (reader.is_nil()) {
        rejected = budget_invalid_actor_error();
        return true;
    }
    return false;
}

} // namespace

// ── Period lifecycle / inbound entitlement ──────────────────────────────────

BudgetPeriodOpenOutcome execute_open_budget_period(const CellServiceOptions& options,
                                                   const OpenBudgetPeriodRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_open_period, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::OpenBudgetPeriodRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.starts_at_ms = request.starts_at_ms;
    store_request.ends_at_ms = request.ends_at_ms;
    store_request.carryover_policy = request.carryover_policy;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_open_budget_period(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_open_budget_period_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->open_period(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error =
        store_error_for(store_request.identity, result.error(),
                                                        unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetPeriodStateOutcome execute_begin_close_budget_period(
    const CellServiceOptions& options, const BeginCloseBudgetPeriodRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_begin_close, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::BeginCloseBudgetPeriodRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_begin_close_budget_period(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_begin_close_budget_period_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->begin_close_period(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(
        store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetPeriodStateOutcome execute_close_budget_period(const CellServiceOptions& options,
                                                     const CloseBudgetPeriodRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_close_period, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::CloseBudgetPeriodRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_close_budget_period(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_close_budget_period_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->close_period(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(
        store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetGrantOutcome execute_grant_budget(const CellServiceOptions& options,
                                        const GrantBudgetRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_grant, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::GrantBudgetRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.amount = request.amount;
    store_request.source_ref = request.source_ref;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_grant_budget(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_grant_budget_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->grant_budget(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error =
        store_error_for(store_request.identity, result.error(),
                                                   unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetGrantOutcome execute_downgrade_budget(const CellServiceOptions& options,
                                            const DowngradeBudgetRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_downgrade, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::DowngradeBudgetRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.amount = request.amount;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_downgrade_budget(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_downgrade_budget_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->downgrade_budget(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error =
        store_error_for(store_request.identity, result.error(),
                                                   unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

// ── Tree allocation / reclaim ───────────────────────────────────────────────

BudgetAllocationOutcome execute_allocate_budget(const CellServiceOptions& options,
                                                const AllocateBudgetRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_allocate, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::AllocateBudgetRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.parent_node = request.parent_node;
    store_request.child = request.child;
    store_request.amount = request.amount;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_allocate_budget(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_allocate_budget_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->allocate(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(
        store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetAllocationOutcome execute_reclaim_budget(const CellServiceOptions& options,
                                               const ReclaimBudgetRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_reclaim, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::ReclaimBudgetRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.node = request.node;
    store_request.amount = request.amount;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_reclaim_budget(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_reclaim_budget_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->reclaim(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(
        store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetTransferOutcome execute_transfer_budget(const CellServiceOptions& options,
                                              const TransferBudgetRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_transfer, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::TransferBudgetRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.source_node = request.source_node;
    store_request.target_node = request.target_node;
    store_request.amount = request.amount;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_transfer_budget(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_transfer_budget_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->transfer(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(
        store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

// ── Hot-path reservations ───────────────────────────────────────────────────

BudgetReservationOutcome execute_reserve_budget(const CellServiceOptions& options,
                                                const ReserveBudgetRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_reserve, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::ReserveBudgetRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.node = request.node;
    store_request.amount = request.amount;
    store_request.expires_at_ms = request.expires_at_ms;
    store_request.expiry_policy = request.expiry_policy;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_reserve_budget(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_reserve_budget_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->reserve(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(
        store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetReservationOutcome execute_settle_budget(const CellServiceOptions& options,
                                               const SettleBudgetRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_settle, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::SettleBudgetRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.reservation = request.reservation;
    store_request.actual_amount = request.actual_amount;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_settle_budget(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_settle_budget_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->settle(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(
        store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetReservationOutcome execute_release_budget(const CellServiceOptions& options,
                                                const ReleaseBudgetRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_release, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::ReleaseBudgetRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.reservation = request.reservation;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_release_budget(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_release_budget_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->release(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(
        store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetReservationOutcome execute_expire_budget(const CellServiceOptions& options,
                                               const ExpireBudgetReservationRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_expire, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::ExpireBudgetReservationRequest store_request;
    store_request.tenant = request.tenant;
    store_request.unit = request.unit;
    store_request.period_no = request.period_no;
    store_request.reservation = request.reservation;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_expire_budget(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_expire_budget_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->expire(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

// ── Resource-level role / grant / owner governance ──────────────────────────

BudgetRoleOutcome execute_publish_budget_role(const CellServiceOptions& options,
                                              const PublishBudgetRoleRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_publish_role, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::PublishBudgetRoleRequest store_request;
    store_request.tenant = request.tenant;
    store_request.role_name = request.role_name;
    store_request.permissions = request.permissions;
    store_request.max_delegation_depth = request.max_delegation_depth;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_publish_budget_role(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_publish_budget_role_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->publish_role(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error =
        store_error_for(store_request.identity, result.error(),
                                                  unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetGrantIssueOutcome execute_issue_budget_grant(const CellServiceOptions& options,
                                                   const IssueBudgetGrantRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_issue_grant, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::IssueBudgetGrantRequest store_request;
    store_request.tenant = request.tenant;
    store_request.principal = request.principal;
    store_request.role_name = request.role_name;
    store_request.role_revision = request.role_revision;
    store_request.extra_permissions = request.extra_permissions;
    store_request.parent_grant = request.parent_grant;
    store_request.expires_at_ms = request.expires_at_ms;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_issue_budget_grant(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_issue_budget_grant_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->issue_grant(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(
        store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetGrantRevokeOutcome execute_revoke_budget_grant(const CellServiceOptions& options,
                                                     const RevokeBudgetGrantRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_revoke_grant, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::RevokeBudgetGrantRequest store_request;
    store_request.tenant = request.tenant;
    store_request.grant = request.grant;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_revoke_budget_grant(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = budget::validate_revoke_budget_grant_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.budget_store->revoke_grant(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(
        store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetOwnerOutcome execute_add_budget_owner(const CellServiceOptions& options,
                                            const AddBudgetOwnerRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_add_owner, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::AddBudgetOwnerRequest store_request;
    store_request.tenant = request.tenant;
    store_request.principal = request.principal;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_add_budget_owner(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    auto result = options.budget_store->add_owner(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error =
        store_error_for(store_request.identity, result.error(),
                                                   unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

BudgetOwnerOutcome execute_remove_budget_owner(const CellServiceOptions& options,
                                               const RemoveBudgetOwnerRequest& request) {
    Error rejected{};
    if (common_mutation_rejected(options.budget_store, request.tenant, request.actor,
                                 request.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_budget_identity(options, request.tenant, request.actor,
                                          budget::budget_action_remove_owner, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    budget::RemoveBudgetOwnerRequest store_request;
    store_request.tenant = request.tenant;
    store_request.principal = request.principal;
    store_request.identity = std::move(*identity);
    auto digest = budget::digest_remove_budget_owner(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    auto result = options.budget_store->remove_owner(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error =
        store_error_for(store_request.identity, result.error(),
                                                   unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

// ── Read faces ──────────────────────────────────────────────────────────────

Result<budget::BudgetPeriodView> read_budget_period(const CellServiceOptions& options,
                                                    const GetBudgetPeriodQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    budget::GetBudgetPeriodRequest request;
    request.tenant = query.tenant;
    request.unit = query.unit;
    request.period_no = query.period_no;
    request.actor = query.reader;
    return options.budget_store->get_period(request);
}

Result<budget::BudgetPeriodPage> list_budget_periods(const CellServiceOptions& options,
                                                     const ListBudgetPeriodsQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    budget::ListBudgetPeriodsRequest request;
    request.tenant = query.tenant;
    request.unit = query.unit;
    request.limit = query.limit;
    request.after_period_no = query.after_period_no;
    request.actor = query.reader;
    if (auto valid = budget::validate_list_budget_periods_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.budget_store->list_periods(request);
}

Result<budget::BudgetNodeView> read_budget_node(const CellServiceOptions& options,
                                                const GetBudgetNodeQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (query.node.is_nil()) {
        return unexpected(err("budget.invalid_node_ref", "node must be a non-nil ULID"));
    }
    budget::GetBudgetNodeRequest request;
    request.tenant = query.tenant;
    request.unit = query.unit;
    request.period_no = query.period_no;
    request.node = query.node;
    request.actor = query.reader;
    return options.budget_store->get_node(request);
}

Result<budget::BudgetNodePage> list_budget_nodes(const CellServiceOptions& options,
                                                 const ListBudgetNodesQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    budget::ListBudgetNodesRequest request;
    request.tenant = query.tenant;
    request.unit = query.unit;
    request.period_no = query.period_no;
    request.kind = query.kind;
    request.parent_node = query.parent_node;
    request.limit = query.limit;
    request.after_node = query.after_node;
    request.actor = query.reader;
    if (auto valid = budget::validate_list_budget_nodes_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.budget_store->list_nodes(request);
}

Result<budget::BudgetEntryPage> list_budget_entries(const CellServiceOptions& options,
                                                    const ListBudgetEntriesQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    budget::ListBudgetEntriesRequest request;
    request.tenant = query.tenant;
    request.unit = query.unit;
    request.period_no = query.period_no;
    request.node = query.node;
    request.limit = query.limit;
    request.after_at_ms = query.after_at_ms;
    request.after_entry = query.after_entry;
    request.actor = query.reader;
    if (auto valid = budget::validate_list_budget_entries_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.budget_store->list_entries(request);
}

Result<budget::BudgetReservationPage> list_budget_reservations(
    const CellServiceOptions& options, const ListBudgetReservationsQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    budget::ListBudgetReservationsRequest request;
    request.tenant = query.tenant;
    request.unit = query.unit;
    request.period_no = query.period_no;
    request.state = query.state;
    request.node = query.node;
    request.limit = query.limit;
    request.after_reservation = query.after_reservation;
    request.actor = query.reader;
    if (auto valid = budget::validate_list_budget_reservations_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.budget_store->list_reservations(request);
}

Result<budget::BudgetReservationPage> list_due_budget_reservations(
    const CellServiceOptions& options, const ListDueBudgetReservationsQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    budget::ListDueBudgetReservationsRequest request;
    request.tenant = query.tenant;
    request.unit = query.unit;
    request.limit = query.limit;
    request.actor = query.reader;
    if (auto valid = budget::validate_list_due_budget_reservations_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.budget_store->list_due_reservations(request);
}

Result<budget::BudgetUsageView> read_budget_usage(const CellServiceOptions& options,
                                                  const BudgetUsageQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    budget::BudgetUsageRequest request;
    request.tenant = query.tenant;
    request.unit = query.unit;
    request.period_no = query.period_no;
    request.node = query.node;
    request.kind = query.kind;
    request.actor = query.reader;
    return options.budget_store->usage(request);
}

Result<budget::BudgetPeriodReport> read_budget_period_report(
    const CellServiceOptions& options, const BudgetPeriodReportQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    budget::BudgetPeriodReportRequest request;
    request.tenant = query.tenant;
    request.unit = query.unit;
    request.period_no = query.period_no;
    request.actor = query.reader;
    if (auto valid = budget::validate_budget_period_report_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.budget_store->period_report(request);
}

Result<budget::BudgetRolePage> list_budget_roles(const CellServiceOptions& options,
                                                 const ListBudgetRolesQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    budget::ListBudgetRolesRequest request;
    request.tenant = query.tenant;
    request.limit = query.limit;
    request.after_role_name = query.after_role_name;
    request.after_revision = query.after_revision;
    request.actor = query.reader;
    if (auto valid = budget::validate_list_budget_roles_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.budget_store->list_roles(request);
}

Result<budget::BudgetGrantPage> list_budget_grants(const CellServiceOptions& options,
                                                   const ListBudgetGrantsQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    budget::ListBudgetGrantsRequest request;
    request.tenant = query.tenant;
    request.principal = query.principal;
    request.limit = query.limit;
    request.after_grant = query.after_grant;
    request.actor = query.reader;
    if (auto valid = budget::validate_list_budget_grants_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.budget_store->list_grants(request);
}

Result<budget::BudgetOwnerPage> list_budget_owners(const CellServiceOptions& options,
                                                   const ListBudgetOwnersQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    budget::ListBudgetOwnersRequest request;
    request.tenant = query.tenant;
    request.limit = query.limit;
    request.after_principal = query.after_principal;
    request.actor = query.reader;
    if (auto valid = budget::validate_list_budget_owners_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.budget_store->list_owners(request);
}

Result<budget::BudgetEffectivePermissions> read_budget_effective_permissions(
    const CellServiceOptions& options, const BudgetEffectivePermissionsQuery& query) {
    Error rejected{};
    if (read_rejected(options.budget_store, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (query.principal.is_nil()) {
        return unexpected(err("budget.invalid_actor", "principal must be a non-nil ULID"));
    }
    budget::BudgetEffectivePermissionsRequest request;
    request.tenant = query.tenant;
    request.principal = query.principal;
    request.at_ms = query.at_ms;
    request.actor = query.reader;
    return options.budget_store->effective_permissions(request);
}

} // namespace oly::cell_svc::detail
