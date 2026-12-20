// Real PostgreSQL tests for the F4+ subscription/entitlement adapter: schema gate,
// subscription lifecycle with idempotent receipts and identity conflicts, immutable
// translation ordering/status machine, keyset pages, concurrent completion and
// serialized mutations, and direct-SQL tamper rejection.
//
// OLY_PG_DSN is an explicit opt-in to a dedicated test database; without it every case
// SKIPs. Shared tables are never cleared: each case allocates fresh tenant/principal IDs.
#include "support/world_pg_fixture.hpp"

#include <oly/cell/command_identity.hpp>
#include <oly/cell_svc/entitlement_service.hpp>
#include <oly/entitlement/entitlement.hpp>
#include <oly/entitlement_pg/postgres_entitlement_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <barrier>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::entitlement;
using namespace oly::test;
namespace cell = oly::cell;
namespace ep = oly::entitlement_pg;

namespace {

using PgFixture = oly::test::cell_pg::Fixture;
using world_pg::Args;

constexpr const char* kUnit = "credit";

struct EntitlementHarness {
    explicit EntitlementHarness(PgFixture& fixture)
        : pg(fixture), now(world_pg::wall_now(fixture.conn)),
          store(open_store(fixture.dsn)) {
        signing.generation = cell::Generation{1};
        signing.secret.fill(std::byte{0x6c});
        signing.issue_from = cell::UnixMillis{now - 2 * 86400000};
        signing.issue_until = cell::UnixMillis{now + 2 * 86400000};
        signing.max_window_ms = 4 * 86400000;
    }

    template <typename Id>
    Id new_id() {
        return pg.next_id<Id>();
    }

    CommandId new_command() { return new_id<CommandId>(); }

    static std::shared_ptr<ep::PostgresEntitlementStore> open_store(
        const std::string& dsn, int pool_size = 2) {
        ep::PostgresEntitlementStoreOptions options;
        options.connection_string = dsn;
        options.connect_timeout_seconds = 10;
        options.statement_timeout_ms = 30000;
        options.lock_timeout_ms = 5000;
        options.client_query_timeout_ms = 30000;
        options.pool_size = pool_size;
        options.pool_acquire_timeout_ms = 5000;
        auto opened = ep::PostgresEntitlementStore::open(std::move(options));
        REQUIRE(opened);
        return std::shared_ptr<ep::PostgresEntitlementStore>(std::move(*opened));
    }

    cell::CommandIdentity issue_identity(cell::TenantId tenant, PrincipalId actor,
                                         std::string_view action, CommandId command) {
        const cell::StreamKey stream{tenant, cell_svc::entitlement_control_resource(tenant)};
        const cell::CommandKey key{stream, actor, std::string{action}, command};
        auto issued = cell::issue_identity(key, cell::UnixMillis{now - 4000},
                                           cell::UnixMillis{now + 86400000}, signing);
        REQUIRE(issued);
        return *issued;
    }

    SubscribeEntitlementRequest subscribe_request(
        cell::TenantId tenant, PrincipalId subscriber, std::string plan,
        std::int64_t amount, std::uint64_t period, PrincipalId actor,
        std::optional<EntitlementRoleBinding> role_binding = std::nullopt) {
        SubscribeEntitlementRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.subscriber = subscriber;
        request.plan_id = std::move(plan);
        request.grant_amount = amount;
        request.period_no = period;
        request.role_binding = std::move(role_binding);
        request.identity = issue_identity(tenant, actor, entitlement_action_subscribe,
                                          new_command());
        request.digest = digest_subscribe_entitlement(request).value();
        return request;
    }

    UpgradeEntitlementRequest upgrade_request(cell::TenantId tenant,
                                              EntitlementSubscriptionId subscription,
                                              std::string plan, std::int64_t amount,
                                              PrincipalId actor) {
        UpgradeEntitlementRequest request;
        request.tenant = tenant;
        request.subscription = subscription;
        request.plan_id = std::move(plan);
        request.new_grant_amount = amount;
        request.identity = issue_identity(tenant, actor, entitlement_action_upgrade,
                                          new_command());
        request.digest = digest_upgrade_entitlement(request).value();
        return request;
    }

    DowngradeEntitlementRequest downgrade_request(cell::TenantId tenant,
                                                  EntitlementSubscriptionId subscription,
                                                  std::string plan, std::int64_t amount,
                                                  PrincipalId actor) {
        DowngradeEntitlementRequest request;
        request.tenant = tenant;
        request.subscription = subscription;
        request.plan_id = std::move(plan);
        request.new_grant_amount = amount;
        request.identity = issue_identity(tenant, actor, entitlement_action_downgrade,
                                          new_command());
        request.digest = digest_downgrade_entitlement(request).value();
        return request;
    }

    CancelEntitlementRequest cancel_request(cell::TenantId tenant,
                                            EntitlementSubscriptionId subscription,
                                            PrincipalId actor) {
        CancelEntitlementRequest request;
        request.tenant = tenant;
        request.subscription = subscription;
        request.identity = issue_identity(tenant, actor, entitlement_action_cancel,
                                          new_command());
        request.digest = digest_cancel_entitlement(request).value();
        return request;
    }

    GetEntitlementSubscriptionRequest get_request(cell::TenantId tenant,
                                                  EntitlementSubscriptionId subscription,
                                                  PrincipalId actor) const {
        return GetEntitlementSubscriptionRequest{tenant, subscription, actor};
    }

    ListEntitlementSubscriptionsRequest list_subscriptions_request(cell::TenantId tenant,
                                                                  PrincipalId actor,
                                                                  std::uint32_t limit = 10) {
        ListEntitlementSubscriptionsRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.limit = limit;
        request.actor = actor;
        return request;
    }

    ListEntitlementSubscriptionTranslationsRequest list_subscription_translations_request(
        cell::TenantId tenant, EntitlementSubscriptionId subscription, PrincipalId actor,
        std::uint32_t limit = 10) {
        ListEntitlementSubscriptionTranslationsRequest request;
        request.tenant = tenant;
        request.subscription = subscription;
        request.limit = limit;
        request.actor = actor;
        return request;
    }

    ListEntitlementTranslationsRequest list_translations_request(cell::TenantId tenant,
                                                                 PrincipalId actor,
                                                                 std::uint32_t limit = 10) {
        ListEntitlementTranslationsRequest request;
        request.tenant = tenant;
        request.limit = limit;
        request.actor = actor;
        return request;
    }

    PrepareEntitlementTranslationsRequest prepare_request(cell::TenantId tenant,
                                                          PrincipalId actor,
                                                          std::uint32_t limit = 8,
                                                          bool retry_blocked = false) {
        PrepareEntitlementTranslationsRequest request;
        request.tenant = tenant;
        request.limit = limit;
        request.retry_blocked = retry_blocked;
        request.actor = actor;
        return request;
    }

    CompleteEntitlementTranslationRequest apply_request(
        cell::TenantId tenant, EntitlementTranslationId translation,
        budget::BudgetEntryId entry) {
        CompleteEntitlementTranslationRequest request;
        request.tenant = tenant;
        request.translation = translation;
        request.applied = true;
        request.budget_entry = entry;
        return request;
    }

    CompleteEntitlementTranslationRequest block_request(
        cell::TenantId tenant, EntitlementTranslationId translation, std::string code) {
        CompleteEntitlementTranslationRequest request;
        request.tenant = tenant;
        request.translation = translation;
        request.applied = false;
        request.error_code = std::move(code);
        return request;
    }

    PrepareEntitlementRoleTranslationsRequest prepare_role_request(
        cell::TenantId tenant, PrincipalId actor, std::uint32_t limit = 8,
        bool retry_blocked = false) {
        PrepareEntitlementRoleTranslationsRequest request;
        request.tenant = tenant;
        request.limit = limit;
        request.retry_blocked = retry_blocked;
        request.actor = actor;
        return request;
    }

    CompleteEntitlementRoleTranslationRequest apply_role_request(
        cell::TenantId tenant, EntitlementRoleTranslationId translation) {
        CompleteEntitlementRoleTranslationRequest request;
        request.tenant = tenant;
        request.translation = translation;
        request.applied = true;
        return request;
    }

    CompleteEntitlementRoleTranslationRequest block_role_request(
        cell::TenantId tenant, EntitlementRoleTranslationId translation, std::string code) {
        CompleteEntitlementRoleTranslationRequest request;
        request.tenant = tenant;
        request.translation = translation;
        request.applied = false;
        request.error_code = std::move(code);
        return request;
    }

    ListEntitlementSubscriptionRoleTranslationsRequest
    list_subscription_role_translations_request(cell::TenantId tenant,
                                                EntitlementSubscriptionId subscription,
                                                PrincipalId actor,
                                                std::uint32_t limit = 10) {
        ListEntitlementSubscriptionRoleTranslationsRequest request;
        request.tenant = tenant;
        request.subscription = subscription;
        request.limit = limit;
        request.actor = actor;
        return request;
    }

    ListEntitlementRoleTranslationsRequest list_role_translations_request(
        cell::TenantId tenant, PrincipalId actor, std::uint32_t limit = 10) {
        ListEntitlementRoleTranslationsRequest request;
        request.tenant = tenant;
        request.limit = limit;
        request.actor = actor;
        return request;
    }

    cell::RequestDigest digest_of(const SubscribeEntitlementRequest& request) {
        return digest_subscribe_entitlement(request).value();
    }

    PgFixture& pg;
    std::int64_t now;
    std::shared_ptr<ep::PostgresEntitlementStore> store;
    cell::IdentitySigningKey signing;
};

std::int64_t count_entitlement_rows(PgFixture& pg, const EntitlementSubscription& sub,
                                    const char* table) {
    Args args;
    args.id(sub.tenant);
    args.id(sub.subscription_id);
    return world_pg::count_rows(
        pg.conn,
        (std::string{"SELECT count(*) FROM oly_cell."} + table +
         " WHERE tenant_id = $1 AND subscription_id = $2")
            .c_str(),
        args);
}

} // namespace

TEST_CASE("entitlement schema gate and subscription lifecycle", "[integration][cell_pg][entitlement]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL entitlement integration skipped");
    EntitlementHarness h(*pg);

    // Migration 25 gate: migration 24 row intact, role projection table + 4 tables and
    // 8 entitlement triggers present.
    auto migration24 = cell_pg::sql(
        pg->conn, "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 24");
    REQUIRE(PQntuples(migration24) == 1);
    CHECK(cell_pg::text(migration24, 0, 0) == "0024_entitlement");
    auto migration = cell_pg::sql(
        pg->conn, "SELECT candidate FROM oly_cell.schema_migrations WHERE version = 25");
    REQUIRE(PQntuples(migration) == 1);
    CHECK(cell_pg::text(migration, 0, 0) == "0025_entitlement_roles");
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM (VALUES ('oly_cell.entitlement_subscriptions'), "
        "('oly_cell.entitlement_translations'), ('oly_cell.entitlement_commands'), "
        "('oly_cell.entitlement_role_translations')) "
        "AS expected(name) WHERE to_regclass(expected.name) IS NOT NULL") == 4);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM pg_trigger WHERE tgname LIKE 'entitlement_%' "
        "AND NOT tgisinternal") == 8);

    const auto tenant = h.new_id<cell::TenantId>();
    const auto subscriber = h.new_id<PrincipalId>();
    const auto actor = h.new_id<PrincipalId>();

    auto subscribe = h.subscribe_request(tenant, subscriber, "pro", 1000, 7, actor);
    const auto created = h.store->subscribe(subscribe);
    REQUIRE(created.has_value());
    CHECK_FALSE(created->replayed);
    const auto& sub = created->subscription;
    CHECK(sub.state == EntitlementState::active);
    CHECK(sub.revision == 1);
    CHECK(sub.applied_revision == 0);
    CHECK(sub.grant_amount == 1000);
    CHECK(sub.plan_id == "pro");
    CHECK(sub.period_no == 7);
    CHECK(sub.unit == kUnit);
    CHECK(sub.subscriber == subscriber);
    CHECK(sub.created_at_ms > 0);
    CHECK(sub.updated_at_ms >= sub.created_at_ms);
    CHECK(sub.subscription_id == entitlement_subscription_id_for(subscribe.identity.key));
    const auto& tr = created->translation;
    CHECK(tr.translation_id == entitlement_translation_id_for(subscribe.identity.key));
    CHECK(tr.revision == 1);
    CHECK(tr.action == EntitlementTranslationAction::grant);
    CHECK(tr.amount == 1000);
    CHECK(tr.period_no == 7);
    CHECK(tr.actor == actor);
    CHECK(tr.command == subscribe.identity.key.command);
    CHECK(tr.status == EntitlementTranslationStatus::pending);
    CHECK_FALSE(tr.budget_entry.has_value());
    CHECK(tr.error_code.empty());
    CHECK(tr.budget_command == entitlement_budget_command_id_for(
                                   tr.translation_id, EntitlementTranslationAction::grant,
                                   tr.command));
    CHECK(tr.created_at_ms == sub.updated_at_ms);

    // Same command + same digest replays the exact committed result.
    auto replayed = h.store->subscribe(subscribe);
    REQUIRE(replayed.has_value());
    CHECK(replayed->replayed);
    CHECK(replayed->subscription.subscription_id == sub.subscription_id);
    CHECK(replayed->translation.translation_id == tr.translation_id);
    CHECK(replayed->subscription.revision == 1);

    // Same command with different fields/digest conflicts.
    {
        auto changed = subscribe;
        changed.plan_id = "scale";
        changed.digest = h.digest_of(changed);
        auto conflict = h.store->subscribe(changed);
        REQUIRE_FALSE(conflict.has_value());
        CHECK(conflict.error().code == "entitlement.identity_conflict");
    }
    // A different command for an active subscriber is refused.
    {
        auto duplicate = h.subscribe_request(tenant, subscriber, "scale", 2000, 8, actor);
        auto refused = h.store->subscribe(duplicate);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == "entitlement.subscription_exists");
    }

    auto got = h.store->get_subscription(h.get_request(tenant, sub.subscription_id, actor));
    REQUIRE(got.has_value());
    CHECK(got->subscription_id == sub.subscription_id);
    CHECK(got->revision == 1);

    auto missing = h.store->get_subscription(
        h.get_request(tenant, h.new_id<EntitlementSubscriptionId>(), actor));
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().code == "entitlement.subscription_not_found");

    auto page = h.store->list_subscriptions(h.list_subscriptions_request(tenant, actor));
    REQUIRE(page.has_value());
    REQUIRE(page->subscriptions.size() == 1);
    CHECK(page->subscriptions[0].subscription_id == sub.subscription_id);
    CHECK_FALSE(page->truncated);

    auto translations =
        h.store->list_subscription_translations(h.list_subscription_translations_request(
            tenant, sub.subscription_id, actor));
    REQUIRE(translations.has_value());
    REQUIRE(translations->translations.size() == 1);
    CHECK(translations->translations[0].translation_id == tr.translation_id);
    CHECK(count_entitlement_rows(*pg, sub, "entitlement_translations") == 1);
    CHECK(count_entitlement_rows(*pg, sub, "entitlement_commands") == 1);
}

TEST_CASE("entitlement upgrade downgrade cancel and reactivation",
          "[integration][cell_pg][entitlement]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL entitlement integration skipped");
    EntitlementHarness h(*pg);
    const auto tenant = h.new_id<cell::TenantId>();
    const auto subscriber = h.new_id<PrincipalId>();
    const auto actor = h.new_id<PrincipalId>();

    auto subscribe = h.subscribe_request(tenant, subscriber, "pro", 1000, 7, actor);
    auto created = h.store->subscribe(subscribe);
    REQUIRE(created.has_value());
    const auto id = created->subscription.subscription_id;

    auto upgrade = h.upgrade_request(tenant, id, "scale", 1500, actor);
    auto upgraded = h.store->upgrade(upgrade);
    REQUIRE(upgraded.has_value());
    CHECK_FALSE(upgraded->replayed);
    CHECK(upgraded->subscription.state == EntitlementState::active);
    CHECK(upgraded->subscription.plan_id == "scale");
    CHECK(upgraded->subscription.grant_amount == 1500);
    CHECK(upgraded->subscription.revision == 2);
    CHECK(upgraded->subscription.applied_revision == 0);
    CHECK(upgraded->subscription.period_no == 7);
    CHECK(upgraded->translation.action == EntitlementTranslationAction::grant);
    CHECK(upgraded->translation.amount == 500);
    CHECK(upgraded->translation.revision == 2);
    CHECK(upgraded->subscription.updated_at_ms >= created->subscription.updated_at_ms);

    auto upgrade_replay = h.store->upgrade(upgrade);
    REQUIRE(upgrade_replay.has_value());
    CHECK(upgrade_replay->replayed);
    CHECK(upgrade_replay->translation.translation_id == upgraded->translation.translation_id);
    CHECK(upgrade_replay->subscription.revision == 2);

    {
        auto same_or_lower = h.upgrade_request(tenant, id, "scale", 1500, actor);
        auto refused = h.store->upgrade(same_or_lower);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == "entitlement.amount_not_greater");
    }
    auto downgrade = h.downgrade_request(tenant, id, "starter", 900, actor);
    auto downgraded = h.store->downgrade(downgrade);
    REQUIRE(downgraded.has_value());
    CHECK(downgraded->subscription.plan_id == "starter");
    CHECK(downgraded->subscription.grant_amount == 900);
    CHECK(downgraded->subscription.revision == 3);
    CHECK(downgraded->translation.action == EntitlementTranslationAction::downgrade);
    CHECK(downgraded->translation.amount == 600);
    {
        auto same_or_higher = h.downgrade_request(tenant, id, "starter", 900, actor);
        auto refused = h.store->downgrade(same_or_higher);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == "entitlement.amount_not_smaller");
    }

    auto cancel = h.cancel_request(tenant, id, actor);
    auto cancelled = h.store->cancel(cancel);
    REQUIRE(cancelled.has_value());
    CHECK(cancelled->subscription.state == EntitlementState::cancelled);
    CHECK(cancelled->subscription.plan_id == "starter");
    CHECK(cancelled->subscription.grant_amount == 900);
    CHECK(cancelled->subscription.revision == 4);
    CHECK(cancelled->translation.action == EntitlementTranslationAction::downgrade);
    CHECK(cancelled->translation.amount == 900);
    CHECK(cancelled->translation.revision == 4);
    auto cancel_replay = h.store->cancel(cancel);
    REQUIRE(cancel_replay.has_value());
    CHECK(cancel_replay->replayed);
    CHECK(cancel_replay->subscription.state == EntitlementState::cancelled);

    {
        auto second = h.cancel_request(tenant, id, actor);
        auto refused = h.store->cancel(second);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == "entitlement.subscription_state_conflict");
    }
    {
        auto refused = h.store->upgrade(h.upgrade_request(tenant, id, "scale", 2000, actor));
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == "entitlement.subscription_state_conflict");
    }
    {
        auto refused = h.store->downgrade(h.downgrade_request(tenant, id, "tiny", 100, actor));
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == "entitlement.subscription_state_conflict");
    }
    {
        auto missing = h.store->upgrade(h.upgrade_request(
            tenant, h.new_id<EntitlementSubscriptionId>(), "scale", 2000, actor));
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == "entitlement.subscription_not_found");
    }

    // Re-subscribing after cancellation reactivates the same subscription identity.
    auto reactivate = h.subscribe_request(tenant, subscriber, "scale", 2400, 9, actor);
    auto reactivated = h.store->subscribe(reactivate);
    REQUIRE(reactivated.has_value());
    CHECK_FALSE(reactivated->replayed);
    CHECK(reactivated->subscription.subscription_id == id);
    CHECK(reactivated->subscription.state == EntitlementState::active);
    CHECK(reactivated->subscription.plan_id == "scale");
    CHECK(reactivated->subscription.grant_amount == 2400);
    CHECK(reactivated->subscription.period_no == 9);
    CHECK(reactivated->subscription.revision == 5);
    CHECK(reactivated->subscription.applied_revision == 0);
    CHECK(reactivated->subscription.created_at_ms == created->subscription.created_at_ms);
    CHECK(reactivated->translation.action == EntitlementTranslationAction::grant);
    CHECK(reactivated->translation.amount == 2400);
    CHECK(reactivated->translation.period_no == 9);
    CHECK(reactivated->translation.revision == 5);
    auto reactivate_replay = h.store->subscribe(reactivate);
    REQUIRE(reactivate_replay.has_value());
    CHECK(reactivate_replay->replayed);
    CHECK(reactivate_replay->subscription.revision == 5);

    auto translations =
        h.store->list_subscription_translations(h.list_subscription_translations_request(
            tenant, id, actor, 10));
    REQUIRE(translations.has_value());
    REQUIRE(translations->translations.size() == 5);
    for (std::size_t i = 0; i != translations->translations.size(); ++i) {
        CHECK(translations->translations[i].revision == i + 1);
    }
    CHECK(translations->translations[0].amount == 1000);
    CHECK(translations->translations[1].amount == 500);
    CHECK(translations->translations[2].amount == 600);
    CHECK(translations->translations[3].amount == 900);
    CHECK(translations->translations[4].amount == 2400);
    CHECK(count_entitlement_rows(*pg, reactivated->subscription,
                                 "entitlement_translations") == 5);
    CHECK(count_entitlement_rows(*pg, reactivated->subscription, "entitlement_commands") == 5);
}

TEST_CASE("entitlement translation ordering, blocking and pages",
          "[integration][cell_pg][entitlement]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL entitlement integration skipped");
    EntitlementHarness h(*pg);
    const auto tenant = h.new_id<cell::TenantId>();
    const auto actor = h.new_id<PrincipalId>();

    struct Sub {
        PrincipalId subscriber;
        EntitlementSubscriptionId id;
        EntitlementTranslationId rev1;
        EntitlementTranslationId rev2;
        EntitlementTranslationId rev3;
    };
    auto make = [&](std::int64_t amount, bool with_upgrade) {
        Sub out;
        out.subscriber = h.new_id<PrincipalId>();
        auto created = h.store->subscribe(
            h.subscribe_request(tenant, out.subscriber, "pro", amount, 1, actor));
        REQUIRE(created.has_value());
        out.id = created->subscription.subscription_id;
        out.rev1 = created->translation.translation_id;
        if (with_upgrade) {
            auto upgraded = h.store->upgrade(
                h.upgrade_request(tenant, out.id, "scale", amount + 100, actor));
            REQUIRE(upgraded.has_value());
            out.rev2 = upgraded->translation.translation_id;
            auto cancelled = h.store->cancel(h.cancel_request(tenant, out.id, actor));
            REQUIRE(cancelled.has_value());
            out.rev3 = cancelled->translation.translation_id;
        }
        return out;
    };
    const auto a = make(1000, true);
    const auto b = make(500, true);
    const auto c = make(200, false);

    // Prepare selects at most one (the earliest non-applied) translation per subscription.
    auto batch = h.store->prepare_translations(h.prepare_request(tenant, actor, 2, false));
    REQUIRE(batch.has_value());
    CHECK(batch->truncated);
    REQUIRE(batch->translations.size() == 2);
    for (const auto& tr : batch->translations) {
        CHECK(tr.revision == 1);
        CHECK(tr.status == EntitlementTranslationStatus::pending);
    }
    CHECK(batch->translations[0].translation_id < batch->translations[1].translation_id);

    auto full = h.store->prepare_translations(h.prepare_request(tenant, actor, 8, false));
    REQUIRE(full.has_value());
    CHECK_FALSE(full->truncated);
    REQUIRE(full->translations.size() == 3);
    CHECK(full->translations[0].translation_id < full->translations[1].translation_id);
    CHECK(full->translations[1].translation_id < full->translations[2].translation_id);
    bool saw_a1 = false;
    bool saw_b1 = false;
    bool saw_c1 = false;
    for (const auto& tr : full->translations) {
        if (tr.translation_id == a.rev1) saw_a1 = true;
        if (tr.translation_id == b.rev1) saw_b1 = true;
        if (tr.translation_id == c.rev1) saw_c1 = true;
        CHECK(tr.unit == kUnit);
        CHECK(tr.tenant == tenant);
    }
    CHECK(saw_a1);
    CHECK(saw_b1);
    CHECK(saw_c1);

    // Completing rev2 before rev1 is applied is rejected by the ordering guard.
    {
        auto entry = h.new_id<budget::BudgetEntryId>();
        auto too_early = h.store->complete_translation(
            h.apply_request(tenant, a.rev2, entry));
        REQUIRE_FALSE(too_early.has_value());
        CHECK(too_early.error().code == "entitlement.state_conflict");
    }

    auto entry_a1 = h.new_id<budget::BudgetEntryId>();
    auto applied = h.store->complete_translation(h.apply_request(tenant, a.rev1, entry_a1));
    REQUIRE(applied.has_value());
    CHECK_FALSE(applied->replayed);
    CHECK(applied->translation.status == EntitlementTranslationStatus::applied);
    CHECK(applied->translation.budget_entry == entry_a1);
    CHECK(applied->translation.applied_at_ms.has_value());
    CHECK(applied->subscription.applied_revision == 1);
    CHECK(applied->subscription.revision == 3);
    CHECK(applied->subscription.updated_at_ms >= applied->subscription.created_at_ms);

    auto replay = h.store->complete_translation(h.apply_request(tenant, a.rev1, entry_a1));
    REQUIRE(replay.has_value());
    CHECK(replay->replayed);
    CHECK(replay->subscription.applied_revision == 1);
    {
        auto other_entry = h.new_id<budget::BudgetEntryId>();
        auto conflict = h.store->complete_translation(
            h.apply_request(tenant, a.rev1, other_entry));
        REQUIRE_FALSE(conflict.has_value());
        CHECK(conflict.error().code == "entitlement.state_conflict");
    }
    {
        auto terminal = h.store->complete_translation(
            h.block_request(tenant, a.rev1, "budget.period_not_open"));
        REQUIRE_FALSE(terminal.has_value());
        CHECK(terminal.error().code == "entitlement.state_conflict");
    }

    // A definite budget rejection records a blocked code; normal prepare skips it, while
    // retry_blocked resets it to pending for another attempt.
    auto blocked = h.store->complete_translation(
        h.block_request(tenant, b.rev1, "budget.period_state_conflict"));
    REQUIRE(blocked.has_value());
    CHECK(blocked->translation.status == EntitlementTranslationStatus::blocked);
    CHECK(blocked->translation.error_code == "budget.period_state_conflict");
    CHECK_FALSE(blocked->translation.budget_entry.has_value());
    CHECK(blocked->subscription.applied_revision == 0);

    auto normal = h.store->prepare_translations(h.prepare_request(tenant, actor, 8, false));
    REQUIRE(normal.has_value());
    REQUIRE(normal->translations.size() == 2);
    bool saw_normal_a2 = false;
    bool saw_normal_c1 = false;
    for (const auto& tr : normal->translations) {
        if (tr.translation_id == a.rev2) {
            saw_normal_a2 = true;
            CHECK(tr.revision == 2);
        }
        if (tr.translation_id == c.rev1) {
            saw_normal_c1 = true;
            CHECK(tr.revision == 1);
        }
        CHECK(tr.translation_id != b.rev1);
    }
    CHECK(saw_normal_a2);
    CHECK(saw_normal_c1);

    auto retried = h.store->prepare_translations(h.prepare_request(tenant, actor, 8, true));
    REQUIRE(retried.has_value());
    REQUIRE(retried->translations.size() == 3);
    bool saw_reset = false;
    for (const auto& tr : retried->translations) {
        if (tr.translation_id == b.rev1) {
            saw_reset = true;
            CHECK(tr.status == EntitlementTranslationStatus::pending);
            CHECK(tr.error_code.empty());
            CHECK_FALSE(tr.applied_at_ms.has_value());
        }
    }
    CHECK(saw_reset);

    // Status filter page sees no blocked rows after the reset.
    {
        ListEntitlementTranslationsRequest request;
        request.tenant = tenant;
        request.status = EntitlementTranslationStatus::blocked;
        request.actor = actor;
        auto page = h.store->list_translations(request);
        REQUIRE(page.has_value());
        CHECK(page->translations.empty());
    }

    // Blocked -> applied is allowed without resetting first when it IS the next revision.
    auto b2_blocked = h.store->complete_translation(
        h.block_request(tenant, b.rev1, "budget.insufficient_available"));
    REQUIRE(b2_blocked.has_value());
    CHECK(b2_blocked->translation.status == EntitlementTranslationStatus::blocked);
    auto b2_entry = h.new_id<budget::BudgetEntryId>();
    auto b_applied =
        h.store->complete_translation(h.apply_request(tenant, b.rev1, b2_entry));
    REQUIRE(b_applied.has_value());
    CHECK(b_applied->translation.status == EntitlementTranslationStatus::applied);
    CHECK(b_applied->subscription.applied_revision == 1);

    // After rev1 applies, prepare advances to rev2 for that subscription.
    auto next = h.store->prepare_translations(h.prepare_request(tenant, actor, 8, false));
    REQUIRE(next.has_value());
    REQUIRE(next->translations.size() == 3);
    bool saw_a2 = false;
    bool saw_b2 = false;
    for (const auto& tr : next->translations) {
        if (tr.translation_id == a.rev2) saw_a2 = true;
        if (tr.translation_id == b.rev2) saw_b2 = true;
        CHECK(tr.revision == (tr.translation_id == c.rev1 ? 1 : 2));
    }
    CHECK(saw_a2);
    CHECK(saw_b2);
    {
        auto missing = h.store->complete_translation(h.apply_request(
            tenant, h.new_id<EntitlementTranslationId>(), h.new_id<budget::BudgetEntryId>()));
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == "entitlement.translation_not_found");
    }

    // Keyset pages on translations and subscriptions.
    auto first_tr =
        h.store->list_translations(h.list_translations_request(tenant, actor, 2));
    REQUIRE(first_tr.has_value());
    REQUIRE(first_tr->translations.size() == 2);
    CHECK(first_tr->truncated);
    auto after = h.list_translations_request(tenant, actor, 2);
    after.after_translation = first_tr->translations.back().translation_id;
    auto second_tr = h.store->list_translations(after);
    REQUIRE(second_tr.has_value());
    REQUIRE(second_tr->translations.size() == 2);
    CHECK(second_tr->translations[0].translation_id >
          first_tr->translations.back().translation_id);

    auto subs_page = h.store->list_subscriptions(
        h.list_subscriptions_request(tenant, actor, 2));
    REQUIRE(subs_page.has_value());
    REQUIRE(subs_page->subscriptions.size() == 2);
    CHECK(subs_page->truncated);
    auto subs_after = h.list_subscriptions_request(tenant, actor, 2);
    subs_after.after_subscription = subs_page->subscriptions.back().subscription_id;
    auto subs_next = h.store->list_subscriptions(subs_after);
    REQUIRE(subs_next.has_value());
    REQUIRE(subs_next->subscriptions.size() == 1);
    CHECK_FALSE(subs_next->truncated);

    auto sub_trs = h.store->list_subscription_translations(
        h.list_subscription_translations_request(tenant, a.id, actor, 1));
    REQUIRE(sub_trs.has_value());
    REQUIRE(sub_trs->translations.size() == 1);
    CHECK(sub_trs->truncated);
    auto sub_after =
        h.list_subscription_translations_request(tenant, a.id, actor, 1);
    sub_after.after_revision = 1;
    auto sub_next = h.store->list_subscription_translations(sub_after);
    REQUIRE(sub_next.has_value());
    REQUIRE(sub_next->translations.size() == 1);
    CHECK(sub_next->translations[0].revision == 2);
    CHECK(sub_next->truncated);

    auto missing_sub = h.store->list_subscription_translations(
        h.list_subscription_translations_request(
            tenant, h.new_id<EntitlementSubscriptionId>(), actor));
    REQUIRE_FALSE(missing_sub.has_value());
    CHECK(missing_sub.error().code == "entitlement.subscription_not_found");
}

TEST_CASE("entitlement concurrent completions and serialized mutations",
          "[integration][cell_pg][entitlement]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL entitlement integration skipped");
    EntitlementHarness h(*pg);
    const auto tenant = h.new_id<cell::TenantId>();
    const auto actor = h.new_id<PrincipalId>();
    const auto subscriber = h.new_id<PrincipalId>();

    auto subscribe = h.subscribe_request(tenant, subscriber, "pro", 1000, 1, actor);
    auto created = h.store->subscribe(subscribe);
    REQUIRE(created.has_value());
    const auto id = created->subscription.subscription_id;
    const auto tr1 = created->translation.translation_id;
    auto batch = h.store->prepare_translations(h.prepare_request(tenant, actor, 4, false));
    REQUIRE(batch.has_value());
    REQUIRE(batch->translations.size() == 1);

    const auto entry = h.new_id<budget::BudgetEntryId>();
    std::optional<Result<EntitlementTranslationCompletion>> result_a;
    std::optional<Result<EntitlementTranslationCompletion>> result_b;
    {
        std::barrier start{2};
        std::thread a([&] {
            start.arrive_and_wait();
            result_a.emplace(
                h.store->complete_translation(h.apply_request(tenant, tr1, entry)));
        });
        std::thread b([&] {
            start.arrive_and_wait();
            result_b.emplace(
                h.store->complete_translation(h.apply_request(tenant, tr1, entry)));
        });
        a.join();
        b.join();
    }
    REQUIRE(result_a.has_value());
    REQUIRE(result_b.has_value());
    REQUIRE(result_a->has_value());
    REQUIRE(result_b->has_value());
    CHECK(((*result_a)->replayed != (*result_b)->replayed));
    CHECK((*result_a)->subscription.applied_revision == 1);
    CHECK((*result_b)->subscription.applied_revision == 1);

    // Two different mutations on one subscription serialize on the head row; both apply
    // and the signed translation deltas add up to the final grant amount.
    auto up = h.upgrade_request(tenant, id, "scale", 1500, actor);
    auto down = h.downgrade_request(tenant, id, "starter", 800, actor);
    std::optional<Result<EntitlementSubscriptionResult>> up_result;
    std::optional<Result<EntitlementSubscriptionResult>> down_result;
    {
        std::barrier start{2};
        std::thread a([&] {
            start.arrive_and_wait();
            up_result.emplace(h.store->upgrade(up));
        });
        std::thread b([&] {
            start.arrive_and_wait();
            down_result.emplace(h.store->downgrade(down));
        });
        a.join();
        b.join();
    }
    REQUIRE(up_result.has_value());
    REQUIRE(down_result.has_value());
    REQUIRE(up_result->has_value());
    REQUIRE(down_result->has_value());
    CHECK_FALSE((*up_result)->replayed);
    CHECK_FALSE((*down_result)->replayed);
    auto head = h.store->get_subscription(h.get_request(tenant, id, actor));
    REQUIRE(head.has_value());
    CHECK(head->revision == 3);
    CHECK(head->applied_revision == 1);
    auto all = h.store->list_subscription_translations(
        h.list_subscription_translations_request(tenant, id, actor, 10));
    REQUIRE(all.has_value());
    REQUIRE(all->translations.size() == 3);
    std::int64_t signed_sum = 0;
    for (const auto& tr : all->translations) {
        signed_sum += tr.action == EntitlementTranslationAction::grant ? tr.amount : -tr.amount;
    }
    CHECK(signed_sum == head->grant_amount);
    CHECK((head->grant_amount == 800 || head->grant_amount == 1500));
}

TEST_CASE("entitlement direct SQL tamper rejection", "[integration][cell_pg][entitlement]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL entitlement integration skipped");
    EntitlementHarness h(*pg);
    const auto tenant = h.new_id<cell::TenantId>();
    const auto subscriber = h.new_id<PrincipalId>();
    const auto actor = h.new_id<PrincipalId>();

    auto created = h.store->subscribe(
        h.subscribe_request(tenant, subscriber, "pro", 1000, 1, actor));
    REQUIRE(created.has_value());
    const auto sub = created->subscription;
    const auto tr = created->translation;
    const auto upgraded = h.store->upgrade(
        h.upgrade_request(tenant, sub.subscription_id, "scale", 1500, actor));
    REQUIRE(upgraded.has_value());
    const auto tr2 = upgraded->translation;

    // Subscription row tampering.
    {
        Args args;
        args.id(sub.tenant);
        args.id(sub.subscription_id);
        world_pg::expect_sql_error(pg->conn,
            "DELETE FROM oly_cell.entitlement_subscriptions "
            "WHERE tenant_id = $1 AND subscription_id = $2",
            args, "entitlement.subscription_delete_denied");
    }
    {
        Args args;
        args.id(sub.tenant);
        args.id(sub.subscription_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_subscriptions SET applied_revision = 1 "
            "WHERE tenant_id = $1 AND subscription_id = $2",
            args, "entitlement.subscription_progress_invalid");
    }
    {
        Args args;
        args.id(sub.tenant);
        args.id(sub.subscription_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_subscriptions "
            "SET plan_id = 'other', revision = revision + 1 "
            "WHERE tenant_id = $1 AND subscription_id = $2",
            args, "entitlement.subscription_immutable");
    }
    {
        Args args;
        args.id(sub.tenant);
        args.id(sub.subscription_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_subscriptions SET revision = revision + 2 "
            "WHERE tenant_id = $1 AND subscription_id = $2",
            args, "entitlement.subscription_revision_invalid");
    }
    {
        Args args;
        args.id(sub.tenant);
        args.id(sub.subscription_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_subscriptions SET grant_amount = 3000, "
            "state = 'cancelled', revision = revision + 1 "
            "WHERE tenant_id = $1 AND subscription_id = $2",
            args, "entitlement.subscription_immutable");
    }
    {
        Args args;
        args.id(sub.tenant);
        args.id(sub.subscription_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_subscriptions SET created_at_ms = created_at_ms + 1 "
            "WHERE tenant_id = $1 AND subscription_id = $2",
            args, "entitlement.subscription_immutable");
    }

    // Translation row tampering and ordering.
    {
        Args args;
        args.id(tr.tenant);
        args.id(tr.translation_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_translations SET amount = 2000 "
            "WHERE tenant_id = $1 AND translation_id = $2",
            args, "entitlement.translation_immutable");
    }
    {
        Args args;
        args.id(tr.tenant);
        args.id(tr.translation_id);
        world_pg::expect_sql_error(pg->conn,
            "DELETE FROM oly_cell.entitlement_translations "
            "WHERE tenant_id = $1 AND translation_id = $2",
            args, "entitlement.translation_delete_denied");
    }
    {
        Args args;
        args.id(tr2.tenant);
        args.id(tr2.translation_id);
        auto entry = h.new_id<budget::BudgetEntryId>();
        args.id(entry);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_translations SET status = 'applied', "
            "budget_entry_id = $3, applied_at_ms = now_ms, updated_at_ms = now_ms "
            "FROM (SELECT oly_cell.wall_ms() AS now_ms) AS clock "
            "WHERE tenant_id = $1 AND translation_id = $2",
            args, "entitlement.translation_order_invalid");
    }
    {
        auto entry = h.new_id<budget::BudgetEntryId>();
        auto applied =
            h.store->complete_translation(h.apply_request(tenant, tr.translation_id, entry));
        REQUIRE(applied.has_value());
        Args args;
        args.id(tr.tenant);
        args.id(tr.translation_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_translations SET status = 'blocked', "
            "error_code = 'budget.denied', updated_at_ms = updated_at_ms + 1 "
            "WHERE tenant_id = $1 AND translation_id = $2",
            args, "entitlement.translation_immutable");
    }
    {
        Args args;
        args.id(tr.tenant);
        args.id(tr.command);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_commands SET action = 'entitlement.cancel' "
            "WHERE tenant_id = $1 AND command_id = $2",
            args, "entitlement.command_immutable");
    }
    {
        Args args;
        args.id(tr.tenant);
        args.id(tr.command);
        world_pg::expect_sql_error(pg->conn,
            "DELETE FROM oly_cell.entitlement_commands "
            "WHERE tenant_id = $1 AND command_id = $2",
            args, "entitlement.command_immutable");
    }
    world_pg::expect_sql_error(
        pg->conn, "TRUNCATE oly_cell.entitlement_subscriptions CASCADE",
        "entitlement.truncate_denied");
    world_pg::expect_sql_error(
        pg->conn, "TRUNCATE oly_cell.entitlement_translations CASCADE",
        "entitlement.truncate_denied");
    world_pg::expect_sql_error(
        pg->conn, "TRUNCATE oly_cell.entitlement_commands",
        "entitlement.truncate_denied");
}

TEST_CASE("entitlement role binding and translation lifecycle",
          "[integration][cell_pg][entitlement]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL entitlement integration skipped");
    EntitlementHarness h(*pg);
    const auto tenant = h.new_id<cell::TenantId>();
    const auto subscriber = h.new_id<PrincipalId>();
    const auto actor = h.new_id<PrincipalId>();
    const auto world_a = h.new_id<world::WorldId>();
    const auto world_b = h.new_id<world::WorldId>();
    const EntitlementRoleBinding binding_a{world_a, "pro_member"};
    const EntitlementRoleBinding binding_b{world_b, "team_lead"};

    auto subscribe =
        h.subscribe_request(tenant, subscriber, "pro", 1000, 7, actor, binding_a);
    auto created = h.store->subscribe(subscribe);
    REQUIRE(created.has_value());
    CHECK_FALSE(created->replayed);
    const auto sub = created->subscription;
    CHECK(sub.revision == 1);
    REQUIRE(sub.role.has_value());
    CHECK(sub.role->world == world_a);
    CHECK(sub.role->role_name == "pro_member");
    REQUIRE(created->role_translation.has_value());
    const auto grant_tr = *created->role_translation;
    CHECK(grant_tr.role_translation_id ==
          entitlement_role_translation_id_for(sub.subscription_id, 1,
                                              EntitlementRoleTranslationAction::grant_role));
    CHECK(grant_tr.tenant == tenant);
    CHECK(grant_tr.unit == kUnit);
    CHECK(grant_tr.subscription == sub.subscription_id);
    CHECK(grant_tr.revision == 1);
    CHECK(grant_tr.action == EntitlementRoleTranslationAction::grant_role);
    CHECK(grant_tr.world == world_a);
    CHECK(grant_tr.role_name == "pro_member");
    CHECK(grant_tr.principal == subscriber);
    CHECK(grant_tr.grant_id == entitlement_role_grant_id_for(grant_tr.role_translation_id));
    CHECK(grant_tr.actor == actor);
    CHECK(grant_tr.command == subscribe.identity.key.command);
    CHECK(grant_tr.request_digest == subscribe.digest);
    CHECK(grant_tr.status == EntitlementTranslationStatus::pending);
    CHECK(grant_tr.error_code.empty());
    CHECK_FALSE(grant_tr.applied_at_ms.has_value());
    CHECK(grant_tr.created_at_ms == sub.updated_at_ms);
    CHECK(count_entitlement_rows(*pg, sub, "entitlement_role_translations") == 1);
    CHECK(count_entitlement_rows(*pg, sub, "entitlement_translations") == 1);

    // Replay returns the same head and original role translation.
    {
        auto replay = h.store->subscribe(subscribe);
        REQUIRE(replay.has_value());
        CHECK(replay->replayed);
        CHECK(replay->subscription.subscription_id == sub.subscription_id);
        REQUIRE(replay->role_translation.has_value());
        CHECK(*replay->role_translation == grant_tr);
    }
    // Same command with a different role binding conflicts on the request digest.
    {
        auto changed = subscribe;
        changed.role_binding = EntitlementRoleBinding{world_a, "other_role"};
        changed.digest = h.digest_of(changed);
        auto conflict = h.store->subscribe(changed);
        REQUIRE_FALSE(conflict.has_value());
        CHECK(conflict.error().code == "entitlement.identity_conflict");
    }
    auto got = h.store->get_subscription(h.get_request(tenant, sub.subscription_id, actor));
    REQUIRE(got.has_value());
    REQUIRE(got->role.has_value());
    CHECK(got->role->world == world_a);
    CHECK(got->role->role_name == "pro_member");

    // Upgrade and downgrade keep the binding and append no role translation.
    auto upgraded = h.store->upgrade(
        h.upgrade_request(tenant, sub.subscription_id, "scale", 1500, actor));
    REQUIRE(upgraded.has_value());
    CHECK(upgraded->subscription.revision == 2);
    CHECK_FALSE(upgraded->role_translation.has_value());
    CHECK(upgraded->subscription.role == binding_a);
    auto downgraded = h.store->downgrade(
        h.downgrade_request(tenant, sub.subscription_id, "starter", 900, actor));
    REQUIRE(downgraded.has_value());
    CHECK(downgraded->subscription.revision == 3);
    CHECK_FALSE(downgraded->role_translation.has_value());
    CHECK(downgraded->subscription.role == binding_a);

    // Cancellation appends a revoke translation referencing the latest grant's id.
    auto cancel = h.cancel_request(tenant, sub.subscription_id, actor);
    auto cancelled = h.store->cancel(cancel);
    REQUIRE(cancelled.has_value());
    CHECK_FALSE(cancelled->replayed);
    CHECK(cancelled->subscription.state == EntitlementState::cancelled);
    CHECK(cancelled->subscription.revision == 4);
    CHECK(cancelled->subscription.role == binding_a);
    REQUIRE(cancelled->role_translation.has_value());
    const auto revoke_tr = *cancelled->role_translation;
    CHECK(revoke_tr.role_translation_id ==
          entitlement_role_translation_id_for(
              sub.subscription_id, 4, EntitlementRoleTranslationAction::revoke_role));
    CHECK(revoke_tr.action == EntitlementRoleTranslationAction::revoke_role);
    CHECK(revoke_tr.revision == 4);
    CHECK(revoke_tr.world == world_a);
    CHECK(revoke_tr.role_name == "pro_member");
    CHECK(revoke_tr.principal == subscriber);
    CHECK(revoke_tr.grant_id == grant_tr.grant_id);
    CHECK(revoke_tr.status == EntitlementTranslationStatus::pending);
    CHECK(revoke_tr.created_at_ms == cancelled->subscription.updated_at_ms);
    {
        auto replay = h.store->cancel(cancel);
        REQUIRE(replay.has_value());
        CHECK(replay->replayed);
        REQUIRE(replay->role_translation.has_value());
        CHECK(*replay->role_translation == revoke_tr);
    }

    // Per-subscription role translation page is ordered by revision with keyset cursor.
    auto sub_roles = h.store->list_subscription_role_translations(
        h.list_subscription_role_translations_request(tenant, sub.subscription_id, actor, 10));
    REQUIRE(sub_roles.has_value());
    REQUIRE(sub_roles->translations.size() == 2);
    CHECK(sub_roles->translations[0].role_translation_id == grant_tr.role_translation_id);
    CHECK(sub_roles->translations[1].role_translation_id == revoke_tr.role_translation_id);
    CHECK_FALSE(sub_roles->truncated);
    auto first_page = h.store->list_subscription_role_translations(
        h.list_subscription_role_translations_request(tenant, sub.subscription_id, actor, 1));
    REQUIRE(first_page.has_value());
    REQUIRE(first_page->translations.size() == 1);
    CHECK(first_page->translations[0].revision == 1);
    CHECK(first_page->truncated);
    auto page_cursor =
        h.list_subscription_role_translations_request(tenant, sub.subscription_id, actor, 1);
    page_cursor.after_revision = 1;
    auto second_page = h.store->list_subscription_role_translations(page_cursor);
    REQUIRE(second_page.has_value());
    REQUIRE(second_page->translations.size() == 1);
    CHECK(second_page->translations[0].revision == 4);
    CHECK_FALSE(second_page->truncated);

    // Reactivation under a new binding appends a new grant translation with a fresh
    // deterministic grant id; revisions continue monotonically.
    auto resubscribe =
        h.subscribe_request(tenant, subscriber, "pro", 1200, 8, actor, binding_b);
    auto reactivated = h.store->subscribe(resubscribe);
    REQUIRE(reactivated.has_value());
    CHECK_FALSE(reactivated->replayed);
    CHECK(reactivated->subscription.subscription_id == sub.subscription_id);
    CHECK(reactivated->subscription.state == EntitlementState::active);
    CHECK(reactivated->subscription.revision == 5);
    REQUIRE(reactivated->subscription.role.has_value());
    CHECK(*reactivated->subscription.role == binding_b);
    REQUIRE(reactivated->role_translation.has_value());
    const auto grant_tr_b = *reactivated->role_translation;
    CHECK(grant_tr_b.action == EntitlementRoleTranslationAction::grant_role);
    CHECK(grant_tr_b.revision == 5);
    CHECK(grant_tr_b.world == world_b);
    CHECK(grant_tr_b.role_name == "team_lead");
    CHECK(grant_tr_b.grant_id ==
          entitlement_role_grant_id_for(grant_tr_b.role_translation_id));
    CHECK(grant_tr_b.grant_id != grant_tr.grant_id);

    auto cancel_again = h.cancel_request(tenant, sub.subscription_id, actor);
    auto cancelled_again = h.store->cancel(cancel_again);
    REQUIRE(cancelled_again.has_value());
    REQUIRE(cancelled_again->role_translation.has_value());
    CHECK(cancelled_again->role_translation->action ==
          EntitlementRoleTranslationAction::revoke_role);
    CHECK(cancelled_again->role_translation->revision == 6);
    CHECK(cancelled_again->role_translation->grant_id == grant_tr_b.grant_id);
    CHECK(cancelled_again->role_translation->world == world_b);

    // Reactivation without a binding clears the binding and appends no role translation.
    auto plain_resubscribe =
        h.subscribe_request(tenant, subscriber, "pro", 1300, 9, actor);
    auto plain_reactivated = h.store->subscribe(plain_resubscribe);
    REQUIRE(plain_reactivated.has_value());
    CHECK(plain_reactivated->subscription.revision == 7);
    CHECK_FALSE(plain_reactivated->subscription.role.has_value());
    CHECK_FALSE(plain_reactivated->role_translation.has_value());
    auto roles_after = h.store->list_subscription_role_translations(
        h.list_subscription_role_translations_request(tenant, sub.subscription_id, actor, 10));
    REQUIRE(roles_after.has_value());
    REQUIRE(roles_after->translations.size() == 4);
    CHECK(roles_after->translations[0].revision == 1);
    CHECK(roles_after->translations[1].revision == 4);
    CHECK(roles_after->translations[2].revision == 5);
    CHECK(roles_after->translations[3].revision == 6);

    // Global role translation page: tenant-scoped, status filter and identity cursor.
    auto all_roles = h.store->list_role_translations(
        h.list_role_translations_request(tenant, actor, 10));
    REQUIRE(all_roles.has_value());
    REQUIRE(all_roles->translations.size() == 4);
    CHECK_FALSE(all_roles->truncated);
    auto pending_only = h.list_role_translations_request(tenant, actor, 10);
    pending_only.status = EntitlementTranslationStatus::pending;
    auto pending = h.store->list_role_translations(pending_only);
    REQUIRE(pending.has_value());
    CHECK(pending->translations.size() == 4);
    {
        auto applied_only = h.list_role_translations_request(tenant, actor, 10);
        applied_only.status = EntitlementTranslationStatus::applied;
        auto applied = h.store->list_role_translations(applied_only);
        REQUIRE(applied.has_value());
        CHECK(applied->translations.empty());
    }
    auto global_first = h.store->list_role_translations(
        h.list_role_translations_request(tenant, actor, 2));
    REQUIRE(global_first.has_value());
    REQUIRE(global_first->translations.size() == 2);
    CHECK(global_first->truncated);
    auto global_next_cursor = h.list_role_translations_request(tenant, actor, 2);
    global_next_cursor.after_translation =
        global_first->translations.back().role_translation_id;
    auto global_next = h.store->list_role_translations(global_next_cursor);
    REQUIRE(global_next.has_value());
    REQUIRE(global_next->translations.size() == 2);
    CHECK_FALSE(global_next->truncated);
    CHECK(global_next->translations[0].role_translation_id >
          global_first->translations.back().role_translation_id);

    // Unknown subscription listing fails closed; invalid bindings are rejected at request
    // validation before touching storage.
    {
        auto missing = h.store->list_subscription_role_translations(
            h.list_subscription_role_translations_request(
                tenant, h.new_id<EntitlementSubscriptionId>(), actor, 10));
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == "entitlement.subscription_not_found");
    }
    {
        auto bad = h.subscribe_request(tenant, h.new_id<PrincipalId>(), "pro", 100, 1,
                                       actor, EntitlementRoleBinding{world_a, "owner"});
        auto refused = h.store->subscribe(bad);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == "entitlement.invalid_role");
    }
    {
        auto bad = h.subscribe_request(tenant, h.new_id<PrincipalId>(), "pro", 100, 1,
                                       actor,
                                       EntitlementRoleBinding{world::WorldId{}, "pro_member"});
        auto refused = h.store->subscribe(bad);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == "entitlement.invalid_world");
    }
}

TEST_CASE("entitlement role translation ordering, blocking and concurrency",
          "[integration][cell_pg][entitlement]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL entitlement integration skipped");
    EntitlementHarness h(*pg);
    const auto tenant = h.new_id<cell::TenantId>();
    const auto subscriber = h.new_id<PrincipalId>();
    const auto actor = h.new_id<PrincipalId>();
    const auto world_id = h.new_id<world::WorldId>();
    const EntitlementRoleBinding binding{world_id, "pro_member"};

    auto created = h.store->subscribe(
        h.subscribe_request(tenant, subscriber, "pro", 1000, 1, actor, binding));
    REQUIRE(created.has_value());
    const auto id = created->subscription.subscription_id;
    REQUIRE(created->role_translation.has_value());
    const auto grant_tr = *created->role_translation;
    auto cancelled = h.store->cancel(h.cancel_request(tenant, id, actor));
    REQUIRE(cancelled.has_value());
    REQUIRE(cancelled->role_translation.has_value());
    const auto revoke_tr = *cancelled->role_translation;

    // Prepare selects only the earliest non-applied role translation per subscription.
    auto batch = h.store->prepare_role_translations(h.prepare_role_request(tenant, actor));
    REQUIRE(batch.has_value());
    REQUIRE(batch->translations.size() == 1);
    CHECK(batch->translations[0].role_translation_id == grant_tr.role_translation_id);
    CHECK_FALSE(batch->truncated);

    // Applying the revoke before its grant is rejected without touching the row.
    {
        auto early = h.store->complete_role_translation(
            h.apply_role_request(tenant, revoke_tr.role_translation_id));
        REQUIRE_FALSE(early.has_value());
        CHECK(early.error().code == "entitlement.state_conflict");
    }
    {
        auto missing = h.store->complete_role_translation(
            h.apply_role_request(tenant, h.new_id<EntitlementRoleTranslationId>()));
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == "entitlement.role_translation_not_found");
    }

    // Concurrent applied completions serialize on the subscription row: exactly one
    // applies and the other observes a faithful replay of the terminal row.
    std::optional<Result<EntitlementRoleTranslationCompletion>> result_a;
    std::optional<Result<EntitlementRoleTranslationCompletion>> result_b;
    {
        std::barrier start{2};
        std::thread a([&] {
            start.arrive_and_wait();
            result_a.emplace(h.store->complete_role_translation(
                h.apply_role_request(tenant, grant_tr.role_translation_id)));
        });
        std::thread b([&] {
            start.arrive_and_wait();
            result_b.emplace(h.store->complete_role_translation(
                h.apply_role_request(tenant, grant_tr.role_translation_id)));
        });
        a.join();
        b.join();
    }
    REQUIRE(result_a.has_value());
    REQUIRE(result_b.has_value());
    REQUIRE(result_a->has_value());
    REQUIRE(result_b->has_value());
    CHECK(((*result_a)->replayed != (*result_b)->replayed));
    CHECK((*result_a)->translation.status == EntitlementTranslationStatus::applied);
    CHECK((*result_b)->translation.status == EntitlementTranslationStatus::applied);
    CHECK((*result_a)->translation.applied_at_ms.has_value());
    CHECK((*result_b)->translation.applied_at_ms.has_value());
    CHECK((*result_a)->translation.error_code.empty());

    // Applied is terminal and idempotent only for applied completion.
    {
        auto replay = h.store->complete_role_translation(
            h.apply_role_request(tenant, grant_tr.role_translation_id));
        REQUIRE(replay.has_value());
        CHECK(replay->replayed);
        auto terminal = h.store->complete_role_translation(h.block_role_request(
            tenant, grant_tr.role_translation_id, "world.permission_denied"));
        REQUIRE_FALSE(terminal.has_value());
        CHECK(terminal.error().code == "entitlement.state_conflict");
    }

    // After the grant applies, prepare advances to the matching revoke.
    auto next = h.store->prepare_role_translations(h.prepare_role_request(tenant, actor));
    REQUIRE(next.has_value());
    REQUIRE(next->translations.size() == 1);
    CHECK(next->translations[0].role_translation_id == revoke_tr.role_translation_id);
    // A definite world rejection blocks the translation and records its machine code.
    auto blocked = h.store->complete_role_translation(h.block_role_request(
        tenant, revoke_tr.role_translation_id, "world.role_not_found"));
    REQUIRE(blocked.has_value());
    CHECK_FALSE(blocked->replayed);
    CHECK(blocked->translation.status == EntitlementTranslationStatus::blocked);
    CHECK(blocked->translation.error_code == "world.role_not_found");
    CHECK_FALSE(blocked->translation.applied_at_ms.has_value());
    {
        auto skipped = h.store->prepare_role_translations(
            h.prepare_role_request(tenant, actor, 8, false));
        REQUIRE(skipped.has_value());
        CHECK(skipped->translations.empty());
    }
    // retry_blocked resets blocked rows back to pending for another attempt.
    auto retried = h.store->prepare_role_translations(
        h.prepare_role_request(tenant, actor, 8, true));
    REQUIRE(retried.has_value());
    REQUIRE(retried->translations.size() == 1);
    CHECK(retried->translations[0].role_translation_id == revoke_tr.role_translation_id);
    CHECK(retried->translations[0].status == EntitlementTranslationStatus::pending);
    CHECK(retried->translations[0].error_code.empty());
    auto applied = h.store->complete_role_translation(
        h.apply_role_request(tenant, revoke_tr.role_translation_id));
    REQUIRE(applied.has_value());
    CHECK_FALSE(applied->replayed);
    CHECK(applied->translation.status == EntitlementTranslationStatus::applied);
    {
        auto empty = h.store->prepare_role_translations(
            h.prepare_role_request(tenant, actor, 8, true));
        REQUIRE(empty.has_value());
        CHECK(empty->translations.empty());
        CHECK_FALSE(empty->truncated);
    }

    // A blocked row that becomes the next revision may also complete directly.
    const auto subscriber_b = h.new_id<PrincipalId>();
    auto created_b = h.store->subscribe(h.subscribe_request(tenant, subscriber_b, "pro", 500,
                                                            1, actor, binding));
    REQUIRE(created_b.has_value());
    REQUIRE(created_b->role_translation.has_value());
    const auto tr_b = *created_b->role_translation;
    auto blocked_b = h.store->complete_role_translation(
        h.block_role_request(tenant, tr_b.role_translation_id, "world.permission_denied"));
    REQUIRE(blocked_b.has_value());
    CHECK(blocked_b->translation.status == EntitlementTranslationStatus::blocked);
    auto applied_b = h.store->complete_role_translation(
        h.apply_role_request(tenant, tr_b.role_translation_id));
    REQUIRE(applied_b.has_value());
    CHECK(applied_b->translation.status == EntitlementTranslationStatus::applied);
    CHECK(applied_b->translation.error_code.empty());
    CHECK(applied_b->translation.applied_at_ms.has_value());
}

TEST_CASE("entitlement role direct SQL tamper rejection",
          "[integration][cell_pg][entitlement]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL entitlement integration skipped");
    EntitlementHarness h(*pg);
    const auto tenant = h.new_id<cell::TenantId>();
    const auto subscriber = h.new_id<PrincipalId>();
    const auto actor = h.new_id<PrincipalId>();
    const auto world_id = h.new_id<world::WorldId>();
    const EntitlementRoleBinding binding{world_id, "pro_member"};
    auto subscribe = h.subscribe_request(tenant, subscriber, "pro", 1000, 1, actor, binding);
    auto created = h.store->subscribe(subscribe);
    REQUIRE(created.has_value());
    const auto sub = created->subscription;
    REQUIRE(created->role_translation.has_value());
    const auto grant_tr = *created->role_translation;
    auto cancelled = h.store->cancel(h.cancel_request(tenant, sub.subscription_id, actor));
    REQUIRE(cancelled.has_value());
    REQUIRE(cancelled->role_translation.has_value());
    const auto revoke_tr = *cancelled->role_translation;

    // DELETE and TRUNCATE are rejected by the table guards.
    {
        Args args;
        args.id(sub.tenant);
        args.id(grant_tr.role_translation_id);
        world_pg::expect_sql_error(pg->conn,
            "DELETE FROM oly_cell.entitlement_role_translations "
            "WHERE tenant_id = $1 AND role_translation_id = $2",
            args, "entitlement.role_translation_delete_denied");
    }
    world_pg::expect_sql_error(pg->conn,
        "TRUNCATE oly_cell.entitlement_role_translations",
        "entitlement.truncate_denied");

    // Identity columns are immutable.
    {
        Args args;
        args.id(sub.tenant);
        args.id(grant_tr.role_translation_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_role_translations SET role_name = 'other_role' "
            "WHERE tenant_id = $1 AND role_translation_id = $2",
            args, "entitlement.role_translation_immutable");
    }
    {
        Args args;
        args.id(sub.tenant);
        args.id(grant_tr.role_translation_id);
        args.id(h.new_id<world::GrantId>());
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_role_translations SET grant_id = $3 "
            "WHERE tenant_id = $1 AND role_translation_id = $2",
            args, "entitlement.role_translation_immutable");
    }

    // Marking the later revoke applied while the earlier grant is still pending is
    // rejected by the ordering guard; an applied row becomes immutable.
    {
        Args args;
        args.id(sub.tenant);
        args.id(revoke_tr.role_translation_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_role_translations SET status = 'applied', "
            "error_code = NULL, applied_at_ms = created_at_ms, updated_at_ms = created_at_ms "
            "WHERE tenant_id = $1 AND role_translation_id = $2",
            args, "entitlement.role_translation_order_invalid");
    }
    auto applied_grant = h.store->complete_role_translation(
        h.apply_role_request(tenant, grant_tr.role_translation_id));
    REQUIRE(applied_grant.has_value());
    {
        Args args;
        args.id(sub.tenant);
        args.id(grant_tr.role_translation_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_role_translations "
            "SET error_code = 'world.role_not_found' "
            "WHERE tenant_id = $1 AND role_translation_id = $2",
            args, "entitlement.role_translation_immutable");
    }
    // Blocked shape violations are rejected by the table CHECK constraint.
    {
        Args args;
        args.id(sub.tenant);
        args.id(revoke_tr.role_translation_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_role_translations SET status = 'blocked', "
            "error_code = 'Bad Code' "
            "WHERE tenant_id = $1 AND role_translation_id = $2",
            args, "check constraint");
    }

    // Subscription binding columns stay immutable across upgrade/progress updates.
    {
        Args args;
        args.id(sub.tenant);
        args.id(sub.subscription_id);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.entitlement_subscriptions SET role_name = 'other_role' "
            "WHERE tenant_id = $1 AND subscription_id = $2",
            args, "entitlement.subscription_immutable");
    }

    // Inserting a grant_role row whose revision is not the head revision (cancelled head)
    // is rejected by the role trigger.
    {
        Args args;
        args.id(tenant);
        args.id(grant_tr.role_translation_id);
        args.id(h.new_id<EntitlementRoleTranslationId>());
        args.integer(static_cast<std::int64_t>(sub.revision) + 1);
        world_pg::expect_sql_error(pg->conn,
            "INSERT INTO oly_cell.entitlement_role_translations "
            "(tenant_id, role_translation_id, unit, subscription_id, revision, action, "
            "world_id, role_name, principal_id, grant_id, actor_id, command_id, "
            "request_digest, status, error_code, created_at_ms, updated_at_ms, applied_at_ms) "
            "SELECT tenant_id, $3, unit, subscription_id, $4, 'grant_role', world_id, "
            "role_name, principal_id, grant_id, actor_id, command_id, request_digest, "
            "'pending', NULL, created_at_ms, updated_at_ms, NULL "
            "FROM oly_cell.entitlement_role_translations "
            "WHERE tenant_id = $1 AND role_translation_id = $2",
            args, "entitlement.role_translation_state_conflict");
    }
    // A revoke_role row must reference the latest grant of the subscription.
    {
        auto sub2_created = h.store->subscribe(h.subscribe_request(
            tenant, h.new_id<PrincipalId>(), "pro", 600, 1, actor, binding));
        REQUIRE(sub2_created.has_value());
        auto sub2_cancel = h.store->cancel(
            h.cancel_request(tenant, sub2_created->subscription.subscription_id, actor));
        REQUIRE(sub2_cancel.has_value());
        REQUIRE(sub2_cancel->role_translation.has_value());
        Args args;
        args.id(tenant);
        args.id(sub2_cancel->role_translation->role_translation_id);
        args.id(h.new_id<EntitlementRoleTranslationId>());
        args.id(h.new_id<world::GrantId>());
        world_pg::expect_sql_error(pg->conn,
            "INSERT INTO oly_cell.entitlement_role_translations "
            "(tenant_id, role_translation_id, unit, subscription_id, revision, action, "
            "world_id, role_name, principal_id, grant_id, actor_id, command_id, "
            "request_digest, status, error_code, created_at_ms, updated_at_ms, applied_at_ms) "
            "SELECT tenant_id, $3, unit, subscription_id, revision, 'revoke_role', world_id, "
            "role_name, principal_id, $4, actor_id, command_id, request_digest, 'pending', "
            "NULL, created_at_ms, updated_at_ms, NULL "
            "FROM oly_cell.entitlement_role_translations "
            "WHERE tenant_id = $1 AND role_translation_id = $2",
            args, "entitlement.role_translation_state_conflict");
    }
}
