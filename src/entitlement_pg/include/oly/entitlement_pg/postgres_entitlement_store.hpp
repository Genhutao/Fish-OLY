// OLY · entitlement_pg: PostgreSQL authority adapter for the persistent subscription /
// entitlement intent ledger (F4+).
//
// The adapter owns mutable subscription heads, status-bearing translations and idempotent
// command receipts. Every operation leases one slot from a fixed-size libpq pool, runs one
// short transaction with an absolute per-query deadline, serializes same-subscription
// mutations on the subscription row and never reports an ambiguous COMMIT as a definite
// failure (surfaced as entitlement.commit_unknown for the service to map). The adapter
// never touches budget rows. No libpq type is exposed through this public header.
#pragma once

#include "oly/entitlement/entitlement_store.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace oly::entitlement_pg {

struct PostgresEntitlementStoreOptions {
    // libpq conninfo or URI. Never logged or echoed.
    std::string connection_string;
    int connect_timeout_seconds{10};
    int statement_timeout_ms{30000};
    int lock_timeout_ms{5000};
    // Positive per-query budget (absolute, from the start of the operation). COMMIT sent
    // but unreplied remains unknown.
    int client_query_timeout_ms{30000};
    // Fixed slot bound (1..16). Each operation exclusively leases one connection.
    int pool_size{4};
    int pool_acquire_timeout_ms{5000};
};

class PostgresEntitlementStore final : public oly::entitlement::EntitlementStore {
public:
    static Result<std::unique_ptr<PostgresEntitlementStore>> open(
        PostgresEntitlementStoreOptions options);

    ~PostgresEntitlementStore() override;
    PostgresEntitlementStore(const PostgresEntitlementStore&) = delete;
    PostgresEntitlementStore& operator=(const PostgresEntitlementStore&) = delete;

    Result<entitlement::EntitlementSubscriptionResult> subscribe(
        const entitlement::SubscribeEntitlementRequest& request) override;
    Result<entitlement::EntitlementSubscriptionResult> upgrade(
        const entitlement::UpgradeEntitlementRequest& request) override;
    Result<entitlement::EntitlementSubscriptionResult> downgrade(
        const entitlement::DowngradeEntitlementRequest& request) override;
    Result<entitlement::EntitlementSubscriptionResult> cancel(
        const entitlement::CancelEntitlementRequest& request) override;

    Result<entitlement::EntitlementSubscription> get_subscription(
        const entitlement::GetEntitlementSubscriptionRequest& request) override;
    Result<entitlement::EntitlementSubscriptionPage> list_subscriptions(
        const entitlement::ListEntitlementSubscriptionsRequest& request) override;
    Result<entitlement::EntitlementTranslationPage> list_subscription_translations(
        const entitlement::ListEntitlementSubscriptionTranslationsRequest& request) override;
    Result<entitlement::EntitlementTranslationPage> list_translations(
        const entitlement::ListEntitlementTranslationsRequest& request) override;

    Result<entitlement::EntitlementRoleTranslationPage> list_subscription_role_translations(
        const entitlement::ListEntitlementSubscriptionRoleTranslationsRequest& request)
        override;
    Result<entitlement::EntitlementRoleTranslationPage> list_role_translations(
        const entitlement::ListEntitlementRoleTranslationsRequest& request) override;

    Result<entitlement::EntitlementTranslationBatch> prepare_translations(
        const entitlement::PrepareEntitlementTranslationsRequest& request) override;
    Result<entitlement::EntitlementTranslationCompletion> complete_translation(
        const entitlement::CompleteEntitlementTranslationRequest& request) override;

    Result<entitlement::EntitlementRoleTranslationBatch> prepare_role_translations(
        const entitlement::PrepareEntitlementRoleTranslationsRequest& request) override;
    Result<entitlement::EntitlementRoleTranslationCompletion> complete_role_translation(
        const entitlement::CompleteEntitlementRoleTranslationRequest& request) override;

private:
    struct Impl;
    explicit PostgresEntitlementStore(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::entitlement_pg
