// OLY · cell_svc: F4+ subscription/entitlement command issuance, permission checks and
// translation reconciliation.
//
// The service owns what the ports cannot: signed entitlement command identities over the
// deterministic per-tenant entitlement control resource, canonical request digests, the
// budget-governance permission check for entitlement faces, and the translation
// reconciler that issues a deterministic budget command per translation, calls the
// budget root grant/downgrade and records applied/blocked evidence. Budget state, seals,
// receipts and ordering stay inside the respective store transactions.
#include "entitlement_service_impl.hpp"
#include "world_service_impl.hpp"

#include "oly/core/hash.hpp"
#include "oly/core/ulid.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::cell_svc::detail {
namespace {

constexpr const char* entitlement_commit_unknown_code = "entitlement.commit_unknown";
constexpr const char* budget_commit_unknown_code = "budget.commit_unknown";

std::int64_t command_issued_at(const CommandId& command) {
    return static_cast<std::int64_t>(Ulid::from_bytes(command.bytes()).timestamp_ms());
}

Error entitlement_unavailable_error() {
    return err("entitlement.unavailable", "entitlement service is not configured");
}

Error entitlement_invalid_tenant_error() {
    return err("entitlement.invalid_tenant", "tenant is required");
}

Error entitlement_invalid_actor_error() {
    return err("entitlement.invalid_actor", "authenticated actor is required");
}

Error entitlement_invalid_command_error() {
    return err("entitlement.invalid_command",
               "command must be an explicit non-nil ULID; reuse the same request on retry");
}

void append_framed(std::vector<std::byte>& out, std::span<const std::byte> bytes) {
    const auto size = static_cast<std::uint64_t>(bytes.size());
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((size >> shift) & 0xffu));
    }
    out.insert(out.end(), bytes.begin(), bytes.end());
}

void append_framed_text(std::vector<std::byte>& out, std::string_view text) {
    append_framed(out, std::as_bytes(std::span{text.data(), text.size()}));
}

// Deterministic per-tenant entitlement control resource: domain-separated framing keeps
// it distinct from budget/world/timeline/director control resources. Not a Cell stream.
cell::StreamId control_resource(cell::TenantId tenant) {
    std::vector<std::byte> bytes;
    append_framed_text(bytes, "oly.entitlement.control-stream.v1");
    append_framed(bytes, tenant.bytes());
    const auto hash = sha256(bytes);
    std::array<std::byte, 16> identifier{};
    std::copy_n(hash.bytes.begin(), identifier.size(), identifier.begin());
    return cell::StreamId::from_bytes(identifier);
}

Result<cell::CommandIdentity> issue_identity_for(const CellServiceOptions& options,
                                                 cell::TenantId tenant, PrincipalId actor,
                                                 const char* action,
                                                 const CommandId& command) {
    const cell::StreamKey stream{tenant, control_resource(tenant)};
    const cell::CommandKey key{stream, actor, action, command};
    const auto issued_at = command_issued_at(command);
    if (issued_at < 0 ||
        issued_at > std::numeric_limits<std::int64_t>::max() - options.identity_window_ms) {
        return unexpected(err("entitlement.invalid_command", "command timestamp out of range"));
    }
    const cell::UnixMillis admission_until{issued_at + options.identity_window_ms};
    return cell::issue_identity(key, cell::UnixMillis{issued_at}, admission_until,
                                options.signing_key);
}

bool common_mutation_rejected(const CellServiceOptions& options, cell::TenantId tenant,
                              PrincipalId actor, const CommandId& command, Error& rejected) {
    if (!options.entitlement_store || !options.budget_store) {
        rejected = entitlement_unavailable_error();
        return true;
    }
    if (tenant.is_nil()) {
        rejected = entitlement_invalid_tenant_error();
        return true;
    }
    if (actor.is_nil()) {
        rejected = entitlement_invalid_actor_error();
        return true;
    }
    if (command.is_nil()) {
        rejected = entitlement_invalid_command_error();
        return true;
    }
    return false;
}

bool read_rejected(const CellServiceOptions& options, cell::TenantId tenant,
                   PrincipalId reader, Error& rejected) {
    if (!options.entitlement_store || !options.budget_store) {
        rejected = entitlement_unavailable_error();
        return true;
    }
    if (tenant.is_nil()) {
        rejected = entitlement_invalid_tenant_error();
        return true;
    }
    if (reader.is_nil()) {
        rejected = entitlement_invalid_actor_error();
        return true;
    }
    return false;
}

// Entitlement has no permission tables of its own: it reuses tenant budget governance.
// A non-owner's effective budget permissions are loaded through the public budget read
// face; budget grants/downgrades re-check the stored actor inside their own transaction.
bool budget_permission_denied(const CellServiceOptions& options, cell::TenantId tenant,
                              PrincipalId actor, budget::BudgetPermissionMask required,
                              Error& rejected) {
    budget::BudgetEffectivePermissionsRequest request;
    request.tenant = tenant;
    request.principal = actor;
    request.at_ms = std::nullopt;
    request.actor = actor;
    auto permissions = options.budget_store->effective_permissions(request);
    if (!permissions) {
        rejected = permissions.error();
        return true;
    }
    if (!permissions->owner &&
        (permissions->permissions & required) != required) {
        rejected = err("entitlement.permission_denied",
                       "actor lacks the required budget permission for entitlements");
        return true;
    }
    return false;
}

Error store_error_for(const cell::CommandIdentity& identity, const Error& error,
                      std::optional<cell::UnknownCommit>& unknown) {
    if (error.code == entitlement_commit_unknown_code) {
        unknown = cell::UnknownCommit{identity.key, error};
    }
    return error;
}

} // namespace

EntitlementSubscriptionOutcome execute_subscribe_entitlement(
    const CellServiceOptions& options, const SubscribeEntitlementCommand& command) {
    Error rejected{};
    if (common_mutation_rejected(options, command.tenant, command.actor, command.command,
                                 rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_identity_for(options, command.tenant, command.actor,
                                       entitlement::entitlement_action_subscribe,
                                       command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    entitlement::SubscribeEntitlementRequest request;
    request.tenant = command.tenant;
    request.unit = command.unit;
    request.subscriber = command.subscriber;
    request.plan_id = command.plan_id;
    request.grant_amount = command.grant_amount;
    request.period_no = command.period_no;
    request.role_binding = command.role_binding;
    request.identity = std::move(*identity);
    auto digest = entitlement::digest_subscribe_entitlement(request);
    if (!digest) return cell::NotCommitted{digest.error()};
    request.digest = *digest;
    if (auto valid = entitlement::validate_subscribe_entitlement_request(request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    if (budget_permission_denied(options, command.tenant, command.actor,
                                 budget::budget_perm_manage_periods, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto result = options.entitlement_store->subscribe(request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

EntitlementSubscriptionOutcome execute_upgrade_entitlement(
    const CellServiceOptions& options, const UpgradeEntitlementCommand& command) {
    Error rejected{};
    if (common_mutation_rejected(options, command.tenant, command.actor, command.command,
                                 rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_identity_for(options, command.tenant, command.actor,
                                       entitlement::entitlement_action_upgrade,
                                       command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    entitlement::UpgradeEntitlementRequest request;
    request.tenant = command.tenant;
    request.subscription = command.subscription;
    request.plan_id = command.plan_id;
    request.new_grant_amount = command.new_grant_amount;
    request.identity = std::move(*identity);
    auto digest = entitlement::digest_upgrade_entitlement(request);
    if (!digest) return cell::NotCommitted{digest.error()};
    request.digest = *digest;
    if (auto valid = entitlement::validate_upgrade_entitlement_request(request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    if (budget_permission_denied(options, command.tenant, command.actor,
                                 budget::budget_perm_manage_periods, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto result = options.entitlement_store->upgrade(request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

EntitlementSubscriptionOutcome execute_downgrade_entitlement(
    const CellServiceOptions& options, const DowngradeEntitlementCommand& command) {
    Error rejected{};
    if (common_mutation_rejected(options, command.tenant, command.actor, command.command,
                                 rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_identity_for(options, command.tenant, command.actor,
                                       entitlement::entitlement_action_downgrade,
                                       command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    entitlement::DowngradeEntitlementRequest request;
    request.tenant = command.tenant;
    request.subscription = command.subscription;
    request.plan_id = command.plan_id;
    request.new_grant_amount = command.new_grant_amount;
    request.identity = std::move(*identity);
    auto digest = entitlement::digest_downgrade_entitlement(request);
    if (!digest) return cell::NotCommitted{digest.error()};
    request.digest = *digest;
    if (auto valid = entitlement::validate_downgrade_entitlement_request(request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    if (budget_permission_denied(options, command.tenant, command.actor,
                                 budget::budget_perm_manage_periods, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto result = options.entitlement_store->downgrade(request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

EntitlementSubscriptionOutcome execute_cancel_entitlement(
    const CellServiceOptions& options, const CancelEntitlementCommand& command) {
    Error rejected{};
    if (common_mutation_rejected(options, command.tenant, command.actor, command.command,
                                 rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_identity_for(options, command.tenant, command.actor,
                                       entitlement::entitlement_action_cancel,
                                       command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    entitlement::CancelEntitlementRequest request;
    request.tenant = command.tenant;
    request.subscription = command.subscription;
    request.identity = std::move(*identity);
    auto digest = entitlement::digest_cancel_entitlement(request);
    if (!digest) return cell::NotCommitted{digest.error()};
    request.digest = *digest;
    if (auto valid = entitlement::validate_cancel_entitlement_request(request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    if (budget_permission_denied(options, command.tenant, command.actor,
                                 budget::budget_perm_manage_periods, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto result = options.entitlement_store->cancel(request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

// ── Translation reconciliation ──────────────────────────────────────────────

Result<EntitlementApplyResult> apply_entitlement_translations(
    const CellServiceOptions& options, cell::PostgresCellStore& store, UlidFactory& ids,
    std::mutex& id_mutex, const ApplyEntitlementTranslationsCommand& command) {
    if (!options.entitlement_store || !options.budget_store) {
        return unexpected(entitlement_unavailable_error());
    }
    if (command.tenant.is_nil()) return unexpected(entitlement_invalid_tenant_error());
    if (command.actor.is_nil()) return unexpected(entitlement_invalid_actor_error());
    entitlement::PrepareEntitlementTranslationsRequest prepare;
    prepare.tenant = command.tenant;
    prepare.limit = command.limit;
    prepare.retry_blocked = command.retry_blocked;
    prepare.actor = command.actor;
    if (auto valid = entitlement::validate_prepare_entitlement_translations_request(prepare);
        !valid) {
        return unexpected(valid.error());
    }
    Error rejected{};
    if (budget_permission_denied(options, command.tenant, command.actor,
                                 budget::budget_perm_manage_periods, rejected)) {
        return unexpected(std::move(rejected));
    }
    auto batch = options.entitlement_store->prepare_translations(prepare);
    if (!batch) return unexpected(batch.error());

    EntitlementApplyResult out;
    out.truncated = batch->truncated;

    for (const auto& tr : batch->translations) {
        EntitlementApplyItem item;
        item.translation = tr.translation_id;
        item.subscription = tr.subscription;
        item.revision = tr.revision;
        item.action = tr.action;
        item.amount = tr.amount;
        item.unit = tr.unit;
        item.period_no = tr.period_no;
        item.status = tr.status;

        // Deterministic budget command identity for this translation.
        auto apply_budget = [&]() -> Result<budget::BudgetGrantResult> {
            const cell::StreamKey stream{tr.tenant,
                                         budget::budget_control_stream_id(tr.tenant)};
            const char* budget_action = tr.action ==
                                                entitlement::EntitlementTranslationAction::grant
                                            ? budget::budget_action_grant
                                            : budget::budget_action_downgrade;
            const cell::CommandKey key{stream, tr.actor, budget_action, tr.budget_command};
            const auto issued_at = command_issued_at(tr.budget_command);
            if (issued_at < 0 ||
                issued_at >
                    std::numeric_limits<std::int64_t>::max() - options.identity_window_ms) {
                return unexpected(
                    err("entitlement.invalid_command", "budget command timestamp out of range"));
            }
            const cell::UnixMillis admission_until{issued_at + options.identity_window_ms};
            auto identity = cell::issue_identity(key, cell::UnixMillis{issued_at},
                                                 admission_until, options.signing_key);
            if (!identity) return unexpected(identity.error());
            if (tr.action == entitlement::EntitlementTranslationAction::grant) {
                budget::GrantBudgetRequest request;
                request.tenant = tr.tenant;
                request.unit = tr.unit;
                request.period_no = tr.period_no;
                request.amount = tr.amount;
                request.source_ref =
                    entitlement::entitlement_source_ref(tr.subscription, tr.revision);
                request.identity = std::move(*identity);
                auto digest = budget::digest_grant_budget(request);
                if (!digest) return unexpected(digest.error());
                request.digest = *digest;
                if (auto valid = budget::validate_grant_budget_request(request); !valid) {
                    return unexpected(valid.error());
                }
                return options.budget_store->grant_budget(request);
            }
            budget::DowngradeBudgetRequest request;
            request.tenant = tr.tenant;
            request.unit = tr.unit;
            request.period_no = tr.period_no;
            request.amount = tr.amount;
            request.identity = std::move(*identity);
            auto digest = budget::digest_downgrade_budget(request);
            if (!digest) return unexpected(digest.error());
            request.digest = *digest;
            if (auto valid = budget::validate_downgrade_budget_request(request); !valid) {
                return unexpected(valid.error());
            }
            return options.budget_store->downgrade_budget(request);
        };

        auto result = apply_budget();
        if (result) {
            const auto entry = result->entry.entry_id;
            item.budget_entry = entry;
            item.budget_replayed = result->replayed;
            entitlement::CompleteEntitlementTranslationRequest complete;
            complete.tenant = tr.tenant;
            complete.translation = tr.translation_id;
            complete.applied = true;
            complete.budget_entry = entry;
            auto completion = options.entitlement_store->complete_translation(complete);
            if (!completion) {
                // Budget applied but recording the evidence failed or is ambiguous: leave
                // the translation retryable; the same budget command replays next time.
                item.unknown = true;
                item.error_code = completion.error().code;
                ++out.unknown;
                out.items.push_back(std::move(item));
                continue;
            }
            item.status = entitlement::EntitlementTranslationStatus::applied;
            item.error_code.clear();
            ++out.applied;
            out.items.push_back(std::move(item));
            continue;
        }
        const Error error = result.error();
        if (error.code == budget_commit_unknown_code) {
            // Ambiguous budget COMMIT: keep the translation pending and reconcile later
            // with the same deterministic budget command; never treat it as failed.
            item.unknown = true;
            item.error_code = error.code;
            ++out.unknown;
            out.items.push_back(std::move(item));
            continue;
        }
        std::string code = entitlement::valid_entitlement_error_code(error.code)
                               ? error.code
                               : std::string{"entitlement.translation_failed"};
        entitlement::CompleteEntitlementTranslationRequest complete;
        complete.tenant = tr.tenant;
        complete.translation = tr.translation_id;
        complete.applied = false;
        complete.error_code = code;
        auto completion = options.entitlement_store->complete_translation(complete);
        if (!completion) {
            item.unknown = true;
            item.error_code = completion.error().code;
            ++out.unknown;
            out.items.push_back(std::move(item));
            continue;
        }
        item.status = entitlement::EntitlementTranslationStatus::blocked;
        item.error_code = std::move(code);
        ++out.blocked;
        out.items.push_back(std::move(item));
    }

    // ── Role projection reconciliation ──────────────────────────────────────
    entitlement::PrepareEntitlementRoleTranslationsRequest role_prepare;
    role_prepare.tenant = command.tenant;
    role_prepare.limit = command.limit;
    role_prepare.retry_blocked = command.retry_blocked;
    role_prepare.actor = command.actor;
    if (auto valid = entitlement::validate_prepare_entitlement_role_translations_request(
            role_prepare);
        !valid) {
        return unexpected(valid.error());
    }
    auto role_batch = options.entitlement_store->prepare_role_translations(role_prepare);
    if (!role_batch) return unexpected(role_batch.error());
    out.truncated = out.truncated || role_batch->truncated;

    for (const auto& tr : role_batch->translations) {
        EntitlementRoleApplyItem item;
        item.role_translation = tr.role_translation_id;
        item.subscription = tr.subscription;
        item.revision = tr.revision;
        item.action = tr.action;
        item.world = tr.world;
        item.role_name = tr.role_name;
        item.principal = tr.principal;
        item.grant_id = tr.grant_id;
        item.status = tr.status;

        // Each reconciliation attempt mints a fresh in-window world command key; effect
        // idempotency comes from the deterministic grant id, never from a stale key.
        const CommandId world_command = next_command_id(ids, id_mutex);
        const world::WorldKey target_world{tr.tenant, tr.world};
        WorldCommandOutcome outcome = cell::NotCommitted{
            err("entitlement.translation_failed", "unsupported role translation action")};
        if (tr.action == entitlement::EntitlementRoleTranslationAction::grant_role) {
            IssueWorldGrantRequest request;
            request.world = target_world;
            request.actor = tr.actor;
            request.command = world_command;
            request.principal = tr.principal;
            request.role_name = tr.role_name;
            request.role_revision = 0;
            request.extra_permissions = 0;
            request.expires_at = std::nullopt;
            request.grant_id = tr.grant_id;
            outcome = execute_issue_world_grant(options, store, ids, id_mutex, request);
        } else if (tr.action ==
                   entitlement::EntitlementRoleTranslationAction::revoke_role) {
            RevokeWorldGrantRequest request;
            request.world = target_world;
            request.actor = tr.actor;
            request.command = world_command;
            request.grant = tr.grant_id;
            outcome = execute_revoke_world_grant(options, store, ids, id_mutex, request);
        }

        bool applied = false;
        bool ambiguous = false;
        std::string code;
        if (std::holds_alternative<WorldCommandResult>(outcome)) {
            applied = true;
        } else if (const auto* not_committed = std::get_if<cell::NotCommitted>(&outcome)) {
            const std::string& rejected_code = not_committed->reason.code;
            // Idempotent convergence after a previous ambiguous world COMMIT (or an
            // earlier external revoke): the desired world state already holds.
            if ((tr.action == entitlement::EntitlementRoleTranslationAction::grant_role &&
                 rejected_code == "world.grant_exists") ||
                (tr.action == entitlement::EntitlementRoleTranslationAction::revoke_role &&
                 rejected_code == "world.grant_already_revoked")) {
                applied = true;
            } else {
                code = entitlement::valid_entitlement_error_code(rejected_code)
                           ? rejected_code
                           : std::string{"entitlement.translation_failed"};
            }
        } else {
            ambiguous = true;
            code = "world.commit_unknown";
        }

        if (applied) {
            entitlement::CompleteEntitlementRoleTranslationRequest complete;
            complete.tenant = tr.tenant;
            complete.translation = tr.role_translation_id;
            complete.applied = true;
            auto completion =
                options.entitlement_store->complete_role_translation(complete);
            if (!completion) {
                // The world effect holds but recording applied failed or is ambiguous:
                // leave the translation retryable; convergence keeps the effect at-most-once.
                item.unknown = true;
                item.error_code = completion.error().code;
                ++out.unknown;
                out.role_items.push_back(std::move(item));
                continue;
            }
            item.status = entitlement::EntitlementTranslationStatus::applied;
            item.error_code.clear();
            ++out.applied;
            out.role_items.push_back(std::move(item));
            continue;
        }
        if (ambiguous) {
            item.unknown = true;
            item.error_code = std::move(code);
            ++out.unknown;
            out.role_items.push_back(std::move(item));
            continue;
        }
        entitlement::CompleteEntitlementRoleTranslationRequest complete;
        complete.tenant = tr.tenant;
        complete.translation = tr.role_translation_id;
        complete.applied = false;
        complete.error_code = code;
        auto completion = options.entitlement_store->complete_role_translation(complete);
        if (!completion) {
            item.unknown = true;
            item.error_code = completion.error().code;
            ++out.unknown;
            out.role_items.push_back(std::move(item));
            continue;
        }
        item.status = entitlement::EntitlementTranslationStatus::blocked;
        item.error_code = std::move(code);
        ++out.blocked;
        out.role_items.push_back(std::move(item));
    }
    return out;
}

// ── Reads ───────────────────────────────────────────────────────────────────

Result<entitlement::EntitlementSubscription> read_entitlement_subscription(
    const CellServiceOptions& options, const EntitlementSubscriptionQuery& query) {
    Error rejected{};
    if (read_rejected(options, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (budget_permission_denied(options, query.tenant, query.reader,
                                 budget::budget_perm_read, rejected)) {
        return unexpected(std::move(rejected));
    }
    entitlement::GetEntitlementSubscriptionRequest request;
    request.tenant = query.tenant;
    request.subscription = query.subscription;
    request.actor = query.reader;
    return options.entitlement_store->get_subscription(request);
}

Result<entitlement::EntitlementSubscriptionPage> list_entitlement_subscriptions(
    const CellServiceOptions& options, const EntitlementListSubscriptionsQuery& query) {
    Error rejected{};
    if (read_rejected(options, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (budget_permission_denied(options, query.tenant, query.reader,
                                 budget::budget_perm_read, rejected)) {
        return unexpected(std::move(rejected));
    }
    entitlement::ListEntitlementSubscriptionsRequest request;
    request.tenant = query.tenant;
    request.unit = query.unit;
    request.limit = query.limit;
    request.after_subscription = query.after_subscription;
    request.actor = query.reader;
    return options.entitlement_store->list_subscriptions(request);
}

Result<entitlement::EntitlementTranslationPage> list_entitlement_subscription_translations(
    const CellServiceOptions& options, const EntitlementSubscriptionTranslationsQuery& query) {
    Error rejected{};
    if (read_rejected(options, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (budget_permission_denied(options, query.tenant, query.reader,
                                 budget::budget_perm_read, rejected)) {
        return unexpected(std::move(rejected));
    }
    entitlement::ListEntitlementSubscriptionTranslationsRequest request;
    request.tenant = query.tenant;
    request.subscription = query.subscription;
    request.limit = query.limit;
    request.after_revision = query.after_revision;
    request.actor = query.reader;
    return options.entitlement_store->list_subscription_translations(request);
}

Result<entitlement::EntitlementTranslationPage> list_entitlement_translations(
    const CellServiceOptions& options, const EntitlementListTranslationsQuery& query) {
    Error rejected{};
    if (read_rejected(options, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (budget_permission_denied(options, query.tenant, query.reader,
                                 budget::budget_perm_read, rejected)) {
        return unexpected(std::move(rejected));
    }
    entitlement::ListEntitlementTranslationsRequest request;
    request.tenant = query.tenant;
    request.status = query.status;
    request.limit = query.limit;
    request.after_translation = query.after_translation;
    request.actor = query.reader;
    return options.entitlement_store->list_translations(request);
}

Result<entitlement::EntitlementRoleTranslationPage>
list_entitlement_subscription_role_translations(
    const CellServiceOptions& options,
    const EntitlementSubscriptionRoleTranslationsQuery& query) {
    Error rejected{};
    if (read_rejected(options, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (budget_permission_denied(options, query.tenant, query.reader,
                                 budget::budget_perm_read, rejected)) {
        return unexpected(std::move(rejected));
    }
    entitlement::ListEntitlementSubscriptionRoleTranslationsRequest request;
    request.tenant = query.tenant;
    request.subscription = query.subscription;
    request.limit = query.limit;
    request.after_revision = query.after_revision;
    request.actor = query.reader;
    return options.entitlement_store->list_subscription_role_translations(request);
}

Result<entitlement::EntitlementRoleTranslationPage> list_entitlement_role_translations(
    const CellServiceOptions& options, const EntitlementListRoleTranslationsQuery& query) {
    Error rejected{};
    if (read_rejected(options, query.tenant, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (budget_permission_denied(options, query.tenant, query.reader,
                                 budget::budget_perm_read, rejected)) {
        return unexpected(std::move(rejected));
    }
    entitlement::ListEntitlementRoleTranslationsRequest request;
    request.tenant = query.tenant;
    request.status = query.status;
    request.limit = query.limit;
    request.after_translation = query.after_translation;
    request.actor = query.reader;
    return options.entitlement_store->list_role_translations(request);
}

} // namespace oly::cell_svc::detail

namespace oly::cell_svc {

cell::StreamId entitlement_control_resource(cell::TenantId tenant) {
    return detail::control_resource(tenant);
}

} // namespace oly::cell_svc
