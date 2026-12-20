// OLY · cell_svc internal entitlement operation helpers.
#pragma once

#include "oly/cell_svc/cell_service.hpp"
#include "oly/cell_svc/entitlement_service.hpp"

#include <mutex>

namespace oly::cell_svc::detail {

EntitlementSubscriptionOutcome execute_subscribe_entitlement(
    const CellServiceOptions& options, const SubscribeEntitlementCommand& command);
EntitlementSubscriptionOutcome execute_upgrade_entitlement(
    const CellServiceOptions& options, const UpgradeEntitlementCommand& command);
EntitlementSubscriptionOutcome execute_downgrade_entitlement(
    const CellServiceOptions& options, const DowngradeEntitlementCommand& command);
EntitlementSubscriptionOutcome execute_cancel_entitlement(
    const CellServiceOptions& options, const CancelEntitlementCommand& command);

Result<EntitlementApplyResult> apply_entitlement_translations(
    const CellServiceOptions& options, cell::PostgresCellStore& store, UlidFactory& ids,
    std::mutex& id_mutex, const ApplyEntitlementTranslationsCommand& command);

Result<entitlement::EntitlementSubscription> read_entitlement_subscription(
    const CellServiceOptions& options, const EntitlementSubscriptionQuery& query);
Result<entitlement::EntitlementSubscriptionPage> list_entitlement_subscriptions(
    const CellServiceOptions& options, const EntitlementListSubscriptionsQuery& query);
Result<entitlement::EntitlementTranslationPage> list_entitlement_subscription_translations(
    const CellServiceOptions& options, const EntitlementSubscriptionTranslationsQuery& query);
Result<entitlement::EntitlementTranslationPage> list_entitlement_translations(
    const CellServiceOptions& options, const EntitlementListTranslationsQuery& query);
Result<entitlement::EntitlementRoleTranslationPage>
list_entitlement_subscription_role_translations(
    const CellServiceOptions& options,
    const EntitlementSubscriptionRoleTranslationsQuery& query);
Result<entitlement::EntitlementRoleTranslationPage> list_entitlement_role_translations(
    const CellServiceOptions& options, const EntitlementListRoleTranslationsQuery& query);

} // namespace oly::cell_svc::detail
