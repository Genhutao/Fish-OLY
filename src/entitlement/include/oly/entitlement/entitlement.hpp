// OLY · entitlement: persistent subscription/entitlement intent ledger (F4+).
//
// A subscription is a mutable per-(tenant, unit, subscriber) head describing the current
// commercial plan and its granted root-credit amount. Every accepted mutation appends
// exactly one immutable-identity translation record (pending) that later reconciles into
// the tenant budget ledger through the single authoritative root grant/downgrade path.
// Translation application is deliberately decoupled from the subscription transaction:
// the entitlement ledger never touches budget rows itself. The translator issues a
// deterministic budget command identity per translation, so retries after a crash or an
// ambiguous COMMIT replay the same budget command at most once instead of double-crediting.
//
// Authorization reuses the tenant budget governance (owners, versioned roles, grants):
// reads require budget read, subscribe/upgrade/downgrade/cancel and translation apply
// require budget manage_periods. The actual budget grant/downgrade re-checks the stored
// actor's permission inside its own transaction, so a revoked actor yields a blocked
// translation rather than an unauthorized credit.
//
// This module is pure domain: vocabulary, row shape validation, canonical digests,
// deterministic subscription/translation identities and deterministic budget command
// identities. Storage adapters own locks, receipt replay, wall-clock and ordering.
#pragma once

#include "oly/budget/id.hpp"
#include "oly/cell/command_identity.hpp"
#include "oly/core/result.hpp"
#include "oly/entitlement/id.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace oly::entitlement {

inline constexpr const char* entitlement_action_subscribe = "entitlement.subscribe";
inline constexpr const char* entitlement_action_upgrade = "entitlement.upgrade";
inline constexpr const char* entitlement_action_downgrade = "entitlement.downgrade";
inline constexpr const char* entitlement_action_cancel = "entitlement.cancel";

// ── Vocabulary ───────────────────────────────────────────────────────────────

enum class EntitlementState : std::uint8_t { active = 1, cancelled = 2 };
const char* entitlement_state_name(EntitlementState state) noexcept;
std::optional<EntitlementState> entitlement_state_from_name(std::string_view name) noexcept;

enum class EntitlementTranslationAction : std::uint8_t { grant = 1, downgrade = 2 };
const char* entitlement_translation_action_name(EntitlementTranslationAction action) noexcept;
std::optional<EntitlementTranslationAction> entitlement_translation_action_from_name(
    std::string_view name) noexcept;

enum class EntitlementTranslationStatus : std::uint8_t {
    pending = 1,
    applied = 2,
    blocked = 3,
};
const char* entitlement_translation_status_name(EntitlementTranslationStatus status) noexcept;
std::optional<EntitlementTranslationStatus> entitlement_translation_status_from_name(
    std::string_view name) noexcept;

// ── Views and rows ───────────────────────────────────────────────────────────

struct EntitlementSubscription {
    EntitlementSubscriptionId subscription_id;
    cell::TenantId tenant;
    std::string unit;
    PrincipalId subscriber;
    std::string plan_id;
    // Current (or last active, once cancelled) granted amount. Always >= 1; the
    // cancellation translation downgrades exactly this amount.
    std::int64_t grant_amount{};
    std::uint64_t period_no{};
    EntitlementState state{EntitlementState::active};
    // Commercial revision: increments once per accepted mutation (subscribe reactivation,
    // upgrade, downgrade, cancel). Translation application does not change it.
    std::uint64_t revision{};
    // Number of leading revisions whose translation is applied (applied prefix length).
    std::uint64_t applied_revision{};
    std::int64_t created_at_ms{};
    std::int64_t updated_at_ms{};

    friend bool operator==(const EntitlementSubscription&, const EntitlementSubscription&) =
        default;
};

struct EntitlementTranslation {
    EntitlementTranslationId translation_id;
    cell::TenantId tenant;
    std::string unit;
    EntitlementSubscriptionId subscription{};
    // Subscription commercial revision produced by the source command.
    std::uint64_t revision{};
    EntitlementTranslationAction action{EntitlementTranslationAction::grant};
    // Positive delta: grant credits +amount, downgrade removes amount.
    std::int64_t amount{};
    std::uint64_t period_no{};
    // The principal who issued the source entitlement command. The translated budget
    // command runs under this principal so permission is re-checked at apply time.
    PrincipalId actor;
    CommandId command;
    cell::RequestDigest request_digest;
    // Deterministic budget command id derived from the translation identity.
    CommandId budget_command;
    EntitlementTranslationStatus status{EntitlementTranslationStatus::pending};
    std::optional<budget::BudgetEntryId> budget_entry;
    // Empty unless blocked; then a valid machine code such as budget.insufficient_available.
    std::string error_code;
    std::int64_t created_at_ms{};
    std::int64_t updated_at_ms{};
    std::optional<std::int64_t> applied_at_ms;

    friend bool operator==(const EntitlementTranslation&, const EntitlementTranslation&) =
        default;
};

struct EntitlementSubscriptionPage {
    std::vector<EntitlementSubscription> subscriptions;
    bool truncated{};
};

struct EntitlementTranslationPage {
    std::vector<EntitlementTranslation> translations;
    bool truncated{};
};

// ── Mutation requests (identity/digest are filled by the service layer) ──────

// First subscribe creates one active subscription for (tenant, unit, subscriber).
// Re-subscribing after cancellation reactivates the same subscription identity.
struct SubscribeEntitlementRequest {
    cell::TenantId tenant;
    std::string unit;
    PrincipalId subscriber;
    std::string plan_id;
    std::int64_t grant_amount{};
    std::uint64_t period_no{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct UpgradeEntitlementRequest {
    cell::TenantId tenant;
    EntitlementSubscriptionId subscription;
    std::string plan_id;
    // Must be strictly greater than the current active grant_amount.
    std::int64_t new_grant_amount{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct DowngradeEntitlementRequest {
    cell::TenantId tenant;
    EntitlementSubscriptionId subscription;
    std::string plan_id;
    // Must be strictly smaller than the current active grant_amount and >= 1.
    std::int64_t new_grant_amount{};
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct CancelEntitlementRequest {
    cell::TenantId tenant;
    EntitlementSubscriptionId subscription;
    cell::CommandIdentity identity;
    cell::RequestDigest digest;
};

struct EntitlementSubscriptionResult {
    EntitlementSubscription subscription;
    EntitlementTranslation translation;
    bool replayed{};
};

// ── Read requests ────────────────────────────────────────────────────────────

struct GetEntitlementSubscriptionRequest {
    cell::TenantId tenant;
    EntitlementSubscriptionId subscription;
    PrincipalId actor;
};

struct ListEntitlementSubscriptionsRequest {
    cell::TenantId tenant;
    std::optional<std::string> unit;
    std::uint32_t limit{default_entitlement_subscription_page};
    std::optional<EntitlementSubscriptionId> after_subscription;
    PrincipalId actor;
};

struct ListEntitlementSubscriptionTranslationsRequest {
    cell::TenantId tenant;
    EntitlementSubscriptionId subscription;
    std::uint32_t limit{default_entitlement_translation_page};
    std::optional<std::uint64_t> after_revision;
    PrincipalId actor;
};

struct ListEntitlementTranslationsRequest {
    cell::TenantId tenant;
    std::optional<EntitlementTranslationStatus> status;
    std::uint32_t limit{default_entitlement_translation_page};
    std::optional<EntitlementTranslationId> after_translation;
    PrincipalId actor;
};

// ── Translation reconciliation ───────────────────────────────────────────────

// Selects at most `limit` earliest non-applied translations (one per subscription),
// resetting blocked rows back to pending when retry_blocked is set.
struct PrepareEntitlementTranslationsRequest {
    cell::TenantId tenant;
    std::uint32_t limit{default_entitlement_translation_batch};
    bool retry_blocked{};
    PrincipalId actor;
};

struct EntitlementTranslationBatch {
    std::vector<EntitlementTranslation> translations;
    bool truncated{};
};

struct CompleteEntitlementTranslationRequest {
    cell::TenantId tenant;
    EntitlementTranslationId translation;
    // applied=true records the budget entry id and advances subscription.applied_revision;
    // applied=false records a definite rejection code while leaving the row blocked.
    bool applied{};
    std::optional<budget::BudgetEntryId> budget_entry;
    std::string error_code;
};

struct EntitlementTranslationCompletion {
    EntitlementTranslation translation;
    EntitlementSubscription subscription;
    bool replayed{};
};

// ── Deterministic identities and canonical digests ──────────────────────────

// Subscription and translation IDs are derived from the complete CommandKey with
// domain-separated SHA-256 (first 16 bytes), matching the other slices.
EntitlementSubscriptionId entitlement_subscription_id_for(const cell::CommandKey& key);
EntitlementTranslationId entitlement_translation_id_for(const cell::CommandKey& key);

// Deterministic budget CommandId for the translated root grant/downgrade. The timestamp
// half is copied from the originating entitlement command (same admission window) and the
// random half is derived from the translation identity + action + command, so every
// retry of the same translation reissues byte-identical budget identity and digest.
CommandId entitlement_budget_command_id_for(const EntitlementTranslationId& translation,
                                            EntitlementTranslationAction action,
                                            const CommandId& command);

// The source_ref passed to budget.grant: "entitlement:<subscription-ulid>:<revision>".
// Always visible ASCII and <= 58 bytes (budget max is 128).
std::string entitlement_source_ref(const EntitlementSubscriptionId& subscription,
                                   std::uint64_t revision);

Result<cell::RequestDigest> digest_subscribe_entitlement(
    const SubscribeEntitlementRequest& request);
Result<cell::RequestDigest> digest_upgrade_entitlement(const UpgradeEntitlementRequest& request);
Result<cell::RequestDigest> digest_downgrade_entitlement(
    const DowngradeEntitlementRequest& request);
Result<cell::RequestDigest> digest_cancel_entitlement(const CancelEntitlementRequest& request);

// ── Validation ──────────────────────────────────────────────────────────────

Result<void> validate_entitlement_tenant(cell::TenantId tenant);
Result<void> validate_entitlement_plan(std::string_view plan_id);
Result<void> validate_entitlement_command_identity(const cell::CommandIdentity& identity,
                                                   std::string_view expected_action,
                                                   cell::TenantId tenant, PrincipalId actor);

Result<void> validate_subscribe_entitlement_request(const SubscribeEntitlementRequest& request);
Result<void> validate_upgrade_entitlement_request(const UpgradeEntitlementRequest& request);
Result<void> validate_downgrade_entitlement_request(const DowngradeEntitlementRequest& request);
Result<void> validate_cancel_entitlement_request(const CancelEntitlementRequest& request);

Result<void> validate_entitlement_subscription_row(const EntitlementSubscription& subscription);
Result<void> validate_entitlement_translation_row(const EntitlementTranslation& translation);

Result<void> validate_get_entitlement_subscription_request(
    const GetEntitlementSubscriptionRequest& request);
Result<void> validate_list_entitlement_subscriptions_request(
    const ListEntitlementSubscriptionsRequest& request);
Result<void> validate_list_entitlement_subscription_translations_request(
    const ListEntitlementSubscriptionTranslationsRequest& request);
Result<void> validate_list_entitlement_translations_request(
    const ListEntitlementTranslationsRequest& request);
Result<void> validate_prepare_entitlement_translations_request(
    const PrepareEntitlementTranslationsRequest& request);
Result<void> validate_complete_entitlement_translation_request(
    const CompleteEntitlementTranslationRequest& request);

// Commercial lifecycle transitions: active -> active (upgrade/downgrade), active ->
// cancelled (cancel), cancelled -> active (re-subscribe). Cancelled is terminal otherwise.
bool entitlement_subscription_transition_allowed(EntitlementState from,
                                                 EntitlementState to) noexcept;

} // namespace oly::entitlement
