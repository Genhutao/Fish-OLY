// OLY · cell_svc: persistent subscription/entitlement service contract (F4+).
//
// Subscription mutations are server-signed Cell command attempts over a deterministic
// per-tenant entitlement control resource; the durable entitlement port owns subscription
// lifecycle, translation ordering and idempotent receipts. Authorization reuses the
// tenant budget governance through the public BudgetStore read face (budget permission
// checks): read requires budget read, mutations and translation apply require budget
// manage_periods. Translation reconciliation signs a deterministic budget command per
// translation and calls the budget store's root grant/downgrade; the budget store
// re-checks the stored actor's permission inside its own transaction. The HTTP edge
// injects the authenticated actor.
#pragma once

#include "oly/budget/budget.hpp"
#include "oly/cell/store.hpp"
#include "oly/entitlement/entitlement_store.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace oly::cell_svc {

using EntitlementSubscriptionOutcome = std::variant<entitlement::EntitlementSubscriptionResult,
                                                    cell::NotCommitted, cell::UnknownCommit>;

// ── Commands ────────────────────────────────────────────────────────────────

struct SubscribeEntitlementCommand {
    cell::TenantId tenant;
    std::string unit;
    PrincipalId subscriber;
    std::string plan_id;
    std::int64_t grant_amount{};
    std::uint64_t period_no{};
    PrincipalId actor;
    CommandId command;
};

struct UpgradeEntitlementCommand {
    cell::TenantId tenant;
    entitlement::EntitlementSubscriptionId subscription;
    std::string plan_id;
    std::int64_t new_grant_amount{};
    PrincipalId actor;
    CommandId command;
};

struct DowngradeEntitlementCommand {
    cell::TenantId tenant;
    entitlement::EntitlementSubscriptionId subscription;
    std::string plan_id;
    std::int64_t new_grant_amount{};
    PrincipalId actor;
    CommandId command;
};

struct CancelEntitlementCommand {
    cell::TenantId tenant;
    entitlement::EntitlementSubscriptionId subscription;
    PrincipalId actor;
    CommandId command;
};

// Not a CommandKey command: applying translations is an idempotent reconciliation batch
// whose durable identity is each translation's deterministic budget command.
struct ApplyEntitlementTranslationsCommand {
    cell::TenantId tenant;
    std::uint32_t limit{entitlement::default_entitlement_translation_batch};
    bool retry_blocked{};
    PrincipalId actor;
};

// ── Read faces ──────────────────────────────────────────────────────────────

struct EntitlementSubscriptionQuery {
    cell::TenantId tenant;
    entitlement::EntitlementSubscriptionId subscription;
    PrincipalId reader;
};

struct EntitlementListSubscriptionsQuery {
    cell::TenantId tenant;
    std::optional<std::string> unit;
    std::uint32_t limit{entitlement::default_entitlement_subscription_page};
    std::optional<entitlement::EntitlementSubscriptionId> after_subscription;
    PrincipalId reader;
};

struct EntitlementSubscriptionTranslationsQuery {
    cell::TenantId tenant;
    entitlement::EntitlementSubscriptionId subscription;
    std::uint32_t limit{entitlement::default_entitlement_translation_page};
    std::optional<std::uint64_t> after_revision;
    PrincipalId reader;
};

struct EntitlementListTranslationsQuery {
    cell::TenantId tenant;
    std::optional<entitlement::EntitlementTranslationStatus> status;
    std::uint32_t limit{entitlement::default_entitlement_translation_page};
    std::optional<entitlement::EntitlementTranslationId> after_translation;
    PrincipalId reader;
};

// ── Apply result ────────────────────────────────────────────────────────────

struct EntitlementApplyItem {
    entitlement::EntitlementTranslationId translation;
    entitlement::EntitlementSubscriptionId subscription;
    std::uint64_t revision{};
    entitlement::EntitlementTranslationAction action{
        entitlement::EntitlementTranslationAction::grant};
    std::int64_t amount{};
    std::string unit;
    std::uint64_t period_no{};
    entitlement::EntitlementTranslationStatus status{
        entitlement::EntitlementTranslationStatus::pending};
    std::optional<budget::BudgetEntryId> budget_entry;
    std::string error_code;
    bool budget_replayed{};
    bool unknown{};
};

struct EntitlementApplyResult {
    std::vector<EntitlementApplyItem> items;
    std::size_t applied{};
    std::size_t blocked{};
    std::size_t unknown{};
    bool truncated{};
};

// Deterministic per-tenant entitlement control resource (not a Cell stream).
cell::StreamId entitlement_control_resource(cell::TenantId tenant);

} // namespace oly::cell_svc
