// OLY · entitlement: persistence/port contract for the subscription intent ledger.
//
// Implementations own mutable subscription heads, status-bearing translations and
// idempotent command receipts. Callers supply signed command identities and canonical
// digests; the store re-checks the digest, serializes same-subscription mutations and
// never turns an ambiguous COMMIT into a definite negative answer. The store never
// mutates budget rows: applying translations is a separate reconciler step.
#pragma once

#include "oly/entitlement/entitlement.hpp"

namespace oly::entitlement {

class EntitlementStore {
public:
    virtual ~EntitlementStore() = default;

    // Subscription lifecycle commands (CommandKey + digest + idempotent receipts).
    virtual Result<EntitlementSubscriptionResult> subscribe(
        const SubscribeEntitlementRequest& request) = 0;
    virtual Result<EntitlementSubscriptionResult> upgrade(
        const UpgradeEntitlementRequest& request) = 0;
    virtual Result<EntitlementSubscriptionResult> downgrade(
        const DowngradeEntitlementRequest& request) = 0;
    virtual Result<EntitlementSubscriptionResult> cancel(
        const CancelEntitlementRequest& request) = 0;

    // Bounded read faces ordered by identity bytes / revision.
    virtual Result<EntitlementSubscription> get_subscription(
        const GetEntitlementSubscriptionRequest& request) = 0;
    virtual Result<EntitlementSubscriptionPage> list_subscriptions(
        const ListEntitlementSubscriptionsRequest& request) = 0;
    virtual Result<EntitlementTranslationPage> list_subscription_translations(
        const ListEntitlementSubscriptionTranslationsRequest& request) = 0;
    virtual Result<EntitlementTranslationPage> list_translations(
        const ListEntitlementTranslationsRequest& request) = 0;

    // Role projection ledger: one grant_role/revoke_role row per activating/cancelling
    // commercial revision of a role-bound subscription.
    virtual Result<EntitlementRoleTranslationPage> list_subscription_role_translations(
        const ListEntitlementSubscriptionRoleTranslationsRequest& request) = 0;
    virtual Result<EntitlementRoleTranslationPage> list_role_translations(
        const ListEntitlementRoleTranslationsRequest& request) = 0;

    // Translation reconciliation: prepare selects/resets the earliest non-applied
    // translation per subscription; complete records applied evidence or a definite
    // blocked error code. Both are idempotent and safe under concurrent callers.
    virtual Result<EntitlementTranslationBatch> prepare_translations(
        const PrepareEntitlementTranslationsRequest& request) = 0;
    virtual Result<EntitlementTranslationCompletion> complete_translation(
        const CompleteEntitlementTranslationRequest& request) = 0;

    // Role projection reconciliation: same prepare/complete contract over the role
    // ledger, plus world grant issue/revoke orchestration in the service layer.
    virtual Result<EntitlementRoleTranslationBatch> prepare_role_translations(
        const PrepareEntitlementRoleTranslationsRequest& request) = 0;
    virtual Result<EntitlementRoleTranslationCompletion> complete_role_translation(
        const CompleteEntitlementRoleTranslationRequest& request) = 0;
};

} // namespace oly::entitlement
