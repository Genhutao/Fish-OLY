// Real PostgreSQL tests for the F4++ subscription/entitlement reconciliation worker:
// option validation, bounded apply of budget and world-role translations, blocked-row
// retry opt-in, cancellation revoke translation, and the background thread lifecycle.
//
// OLY_PG_DSN is an explicit opt-in to a dedicated test database; without it every case
// SKIPs. Shared tables are never cleared: each case allocates fresh tenant/world/principal
// identities.
#include "support/world_pg_fixture.hpp"

#include <oly/app/entitlement_reconcile_worker.hpp>
#include <oly/budget_pg/postgres_budget_store.hpp>
#include <oly/cell_svc/cell_service.hpp>
#include <oly/entitlement_pg/postgres_entitlement_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::test;
namespace cell = oly::cell;
namespace en = oly::entitlement;
namespace bg = oly::budget;
namespace bpg = oly::budget_pg;
namespace ep = oly::entitlement_pg;

namespace {

constexpr const char* kUnit = "credit";

struct ReconcileFixture {
    explicit ReconcileFixture(cell_pg::Fixture& fixture) : pg(fixture) {
        bpg::PostgresBudgetStoreOptions budget_options;
        budget_options.connection_string = pg.dsn;
        budget_options.pool_size = 4;
        auto opened_budget = bpg::PostgresBudgetStore::open(std::move(budget_options));
        REQUIRE(opened_budget.has_value());
        budget_store =
            std::shared_ptr<bpg::PostgresBudgetStore>{std::move(*opened_budget)};

        ep::PostgresEntitlementStoreOptions entitlement_options;
        entitlement_options.connection_string = pg.dsn;
        entitlement_options.pool_size = 4;
        auto opened_entitlement =
            ep::PostgresEntitlementStore::open(std::move(entitlement_options));
        REQUIRE(opened_entitlement.has_value());
        entitlement_store = std::shared_ptr<ep::PostgresEntitlementStore>{
            std::move(*opened_entitlement)};

        cell_svc::CellServiceOptions options;
        options.store.connection_string = pg.dsn;
        options.store.connect_timeout_seconds = 10;
        options.store.statement_timeout_ms = 30000;
        options.store.lock_timeout_ms = 5000;
        options.store.verify_schema = true;
        options.signing_key.generation = cell::Generation{1};
        options.signing_key.secret.fill(std::byte{0x6d});
        options.signing_key.issue_from = cell::UnixMillis{pg.now - 86400000};
        options.signing_key.issue_until = cell::UnixMillis{pg.now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        options.budget_store = budget_store;
        options.entitlement_store = entitlement_store;
        auto opened_service = cell_svc::CellService::open(std::move(options));
        REQUIRE(opened_service.has_value());
        service = std::shared_ptr<cell_svc::CellService>{std::move(*opened_service)};

        world = world_pg::next_unassigned_world_with_tenant(pg, tenant);
        owner = pg.next_id<PrincipalId>();
        world_pg::seed_world_owner(pg, world::WorldKey{tenant, world}, owner);
    }

    cell_pg::Fixture& pg;
    std::shared_ptr<bpg::PostgresBudgetStore> budget_store;
    std::shared_ptr<ep::PostgresEntitlementStore> entitlement_store;
    std::shared_ptr<cell_svc::CellService> service;
    cell::TenantId tenant;
    world::WorldId world;
    PrincipalId owner;
    bg::BudgetNodeId root_node;
};

bg::BudgetPeriodOpenResult require_open(const cell_svc::BudgetPeriodOpenOutcome& outcome) {
    if (auto* opened = std::get_if<bg::BudgetPeriodOpenResult>(&outcome)) return *opened;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        FAIL("open budget period rejected: " << rejected->reason.code << " / "
                                             << rejected->reason.message);
    }
    FAIL("open budget period commit unknown");
}

void require_grant(const cell_svc::BudgetGrantOutcome& outcome) {
    if (std::holds_alternative<bg::BudgetGrantResult>(outcome)) return;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        FAIL("grant budget rejected: " << rejected->reason.code << " / "
                                       << rejected->reason.message);
    }
    FAIL("grant budget commit unknown");
}

en::EntitlementSubscriptionResult require_subscription(
    const cell_svc::EntitlementSubscriptionOutcome& outcome, std::string_view label) {
    if (auto* result = std::get_if<en::EntitlementSubscriptionResult>(&outcome)) {
        return *result;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        FAIL(std::string{label} + " rejected: " + rejected->reason.code + " / " +
             rejected->reason.message);
    }
    FAIL(std::string{label} + " commit unknown");
}

en::EntitlementSubscriptionResult subscribe(
    ReconcileFixture& fixture, PrincipalId subscriber, std::string plan,
    std::int64_t amount, std::optional<en::EntitlementRoleBinding> binding) {
    cell_svc::SubscribeEntitlementCommand command;
    command.tenant = fixture.tenant;
    command.unit = kUnit;
    command.subscriber = subscriber;
    command.plan_id = std::move(plan);
    command.grant_amount = amount;
    command.period_no = 1;
    command.role_binding = std::move(binding);
    command.actor = fixture.owner;
    command.command = fixture.pg.next_id<CommandId>();
    return require_subscription(fixture.service->subscribe_entitlement(command),
                                "subscribe");
}

void publish_role(ReconcileFixture& fixture, const std::string& role_name,
                  std::uint64_t permissions) {
    world_pg::Args role;
    role.id(fixture.tenant);
    role.id(fixture.world);
    role.add(role_name);
    role.integer(static_cast<std::int64_t>(permissions));
    role.id(fixture.owner);
    cell_pg::sql(fixture.pg.conn,
                 "INSERT INTO oly_cell.world_roles (tenant_id, world_id, role_name, "
                 "revision, permissions, max_delegation_depth, created_at_ms, created_by) "
                 "VALUES ($1, $2, $3, 1, $4, 0, oly_cell.wall_ms(), $5)",
                 role);
}

std::int64_t count_world_grants(ReconcileFixture& fixture, PrincipalId principal,
                                bool revoked) {
    world_pg::Args args;
    args.id(fixture.tenant);
    args.id(fixture.world);
    args.id(principal);
    return world_pg::count_rows(
        fixture.pg.conn,
        revoked ? "SELECT count(*) FROM oly_cell.world_grants WHERE tenant_id = $1 "
                  "AND world_id = $2 AND principal_id = $3 AND revoked_at_ms IS NOT NULL"
                : "SELECT count(*) FROM oly_cell.world_grants WHERE tenant_id = $1 "
                  "AND world_id = $2 AND principal_id = $3 AND revoked_at_ms IS NULL",
        args);
}

std::int64_t budget_limit(ReconcileFixture& fixture) {
    cell_svc::GetBudgetNodeQuery query;
    query.tenant = fixture.tenant;
    query.unit = kUnit;
    query.period_no = 1;
    query.node = fixture.root_node;
    query.reader = fixture.owner;
    auto node = fixture.service->get_budget_node(query);
    if (!node) FAIL("get budget node: " << node.error().code);
    return node->limit_amount;
}

std::size_t count_translations(
    ReconcileFixture& fixture,
    std::optional<en::EntitlementTranslationStatus> status = std::nullopt) {
    cell_svc::EntitlementListTranslationsQuery query;
    query.tenant = fixture.tenant;
    query.status = status;
    query.limit = en::max_entitlement_translation_page;
    query.reader = fixture.owner;
    auto page = fixture.service->list_entitlement_translations(query);
    if (!page) FAIL("list translations: " << page.error().code);
    return page->translations.size();
}

std::size_t count_role_translations(
    ReconcileFixture& fixture,
    std::optional<en::EntitlementTranslationStatus> status = std::nullopt) {
    cell_svc::EntitlementListRoleTranslationsQuery query;
    query.tenant = fixture.tenant;
    query.status = status;
    query.limit = en::max_entitlement_translation_page;
    query.reader = fixture.owner;
    auto page = fixture.service->list_entitlement_role_translations(query);
    if (!page) FAIL("list role translations: " << page.error().code);
    return page->translations.size();
}

void open_period(ReconcileFixture& fixture) {
    cell_svc::OpenBudgetPeriodRequest open;
    open.tenant = fixture.tenant;
    open.unit = kUnit;
    open.period_no = 1;
    open.starts_at_ms = fixture.pg.now - 3600000;
    open.ends_at_ms = fixture.pg.now + 3600000;
    open.actor = fixture.owner;
    open.command = fixture.pg.next_id<CommandId>();
    const auto opened = require_open(fixture.service->open_budget_period(open));
    fixture.root_node = opened.root.node_id;

    cell_svc::GrantBudgetRequest grant;
    grant.tenant = fixture.tenant;
    grant.unit = kUnit;
    grant.period_no = 1;
    grant.amount = 5000;
    grant.source_ref = "reconcile-worker-test";
    grant.actor = fixture.owner;
    grant.command = fixture.pg.next_id<CommandId>();
    require_grant(fixture.service->grant_budget(grant));
}

} // namespace

TEST_CASE("F4++ entitlement reconcile worker validates bounded options", "[entitlement]") {
    app::EntitlementReconcileWorkerOptions options;
    options.tenant =
        cell::TenantId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    options.actor =
        PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAW").value();
    options.batch_limit = en::default_entitlement_translation_batch;
    options.interval = std::chrono::milliseconds{1000};
    CHECK(app::validate_entitlement_reconcile_worker_options(options).has_value());

    auto bad = options;
    bad.tenant = cell::TenantId{};
    CHECK_FALSE(app::validate_entitlement_reconcile_worker_options(bad).has_value());
    bad = options;
    bad.actor = PrincipalId{};
    CHECK_FALSE(app::validate_entitlement_reconcile_worker_options(bad).has_value());
    bad = options;
    bad.batch_limit = 0;
    CHECK_FALSE(app::validate_entitlement_reconcile_worker_options(bad).has_value());
    bad = options;
    bad.batch_limit = en::max_entitlement_translation_batch + 1;
    CHECK_FALSE(app::validate_entitlement_reconcile_worker_options(bad).has_value());
    bad = options;
    bad.interval = std::chrono::milliseconds{0};
    CHECK_FALSE(app::validate_entitlement_reconcile_worker_options(bad).has_value());
    bad = options;
    bad.interval = std::chrono::milliseconds{3600001};
    CHECK_FALSE(app::validate_entitlement_reconcile_worker_options(bad).has_value());

    app::EntitlementReconcileWorker unconfigured{nullptr, options};
    auto started = unconfigured.start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().code == "entitlement.worker_unavailable");
    CHECK_FALSE(unconfigured.running());
    const auto tick = unconfigured.run_once();
    CHECK(tick.failed);
    CHECK(tick.error_code == "entitlement.unavailable");
}

TEST_CASE("F4++ entitlement reconcile worker diagnoses degraded ticks and classifies alerts",
          "[entitlement][reconcile_worker]") {
    app::EntitlementReconcileTickResult nominal;
    nominal.budget_items = 2;
    nominal.applied = 1;
    CHECK(app::entitlement_reconcile_alert_code(nominal) == nullptr);

    auto blocked = nominal;
    blocked.blocked = 1;
    CHECK(std::string_view{app::entitlement_reconcile_alert_code(blocked)} ==
          "entitlement.reconcile_blocked");
    auto unknown = nominal;
    unknown.unknown = 1;
    CHECK(std::string_view{app::entitlement_reconcile_alert_code(unknown)} ==
          "entitlement.reconcile_unknown");
    auto failed = nominal;
    failed.failed = true;
    CHECK(std::string_view{app::entitlement_reconcile_alert_code(failed)} ==
          "entitlement.reconcile_failed");

    app::EntitlementReconcileWorkerOptions options;
    options.tenant =
        cell::TenantId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    options.actor =
        PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAW").value();
    app::EntitlementReconcileWorker unconfigured{nullptr, options};
    CHECK(unconfigured.diagnostics().ticks == 0);
    CHECK_FALSE(unconfigured.diagnostics().degraded());

    const auto tick = unconfigured.run_once();
    CHECK(tick.failed);
    const auto diagnostics = unconfigured.diagnostics();
    CHECK(diagnostics.ticks == 1);
    CHECK(diagnostics.failed == 1);
    CHECK(diagnostics.degraded());
    CHECK(diagnostics.last.error_code == "entitlement.unavailable");

    // Optional tick observer receives the wall duration and can never break the tick.
    std::size_t observed = 0;
    std::chrono::microseconds observed_duration{-1};
    auto observed_options = options;
    observed_options.on_tick = [&](std::chrono::microseconds elapsed) {
        ++observed;
        observed_duration = elapsed;
    };
    app::EntitlementReconcileWorker observed_worker{nullptr, std::move(observed_options)};
    CHECK(observed_worker.run_once().failed);
    CHECK(observed == 1);
    CHECK(observed_duration.count() >= 0);
    CHECK(observed_worker.diagnostics().ticks == 1);

    std::size_t throwing_calls = 0;
    auto throwing_options = options;
    throwing_options.on_tick = [&](std::chrono::microseconds) {
        ++throwing_calls;
        throw std::runtime_error("observer failed");
    };
    app::EntitlementReconcileWorker throwing_worker{nullptr, std::move(throwing_options)};
    CHECK(throwing_worker.run_once().failed);
    CHECK(throwing_calls == 1);
    CHECK(throwing_worker.diagnostics().ticks == 1);
}

TEST_CASE("F4++ entitlement reconcile worker applies budget and role translations",
          "[integration][cell_pg][entitlement]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture_ptr = cell_pg::Fixture::open();
    REQUIRE(fixture_ptr != nullptr);
    ReconcileFixture fixture{*fixture_ptr};
    open_period(fixture);

    const auto subscriber_a = fixture.pg.next_id<PrincipalId>();
    const auto subscriber_b = fixture.pg.next_id<PrincipalId>();
    const auto subscriber_c = fixture.pg.next_id<PrincipalId>();
    publish_role(fixture, "pro_member", 1);

    app::EntitlementReconcileWorkerOptions options;
    options.tenant = fixture.tenant;
    options.actor = fixture.owner;
    options.batch_limit = 8;
    options.interval = std::chrono::milliseconds{20};
    options.retry_blocked = false;
    app::EntitlementReconcileWorker worker{fixture.service, options};

    // Subscription A binds an existing role that can be granted immediately.
    const auto sub_a = subscribe(
        fixture, subscriber_a, "pro", 1000,
        en::EntitlementRoleBinding{fixture.world, "pro_member"});
    // Subscription B binds a role that does not exist yet: budget grant succeeds while
    // the role translation becomes blocked with a machine error code.
    const auto sub_b = subscribe(
        fixture, subscriber_b, "starter", 300,
        en::EntitlementRoleBinding{fixture.world, "late_role"});
    CHECK(budget_limit(fixture) == 5000);
    CHECK(count_world_grants(fixture, subscriber_a, false) == 0);
    CHECK(count_world_grants(fixture, subscriber_b, false) == 0);

    const auto first = worker.run_once();
    CHECK_FALSE(first.failed);
    CHECK(first.error_code.empty());
    CHECK(first.budget_items == 2);
    CHECK(first.role_items == 2);
    CHECK(first.applied == 3);
    CHECK(first.blocked == 1);
    CHECK(first.unknown == 0);
    CHECK_FALSE(first.truncated);
    CHECK(budget_limit(fixture) == 6300);
    CHECK(count_translations(fixture, en::EntitlementTranslationStatus::pending) == 0);
    CHECK(count_translations(fixture, en::EntitlementTranslationStatus::applied) == 2);
    CHECK(count_role_translations(fixture, en::EntitlementTranslationStatus::applied) == 1);
    CHECK(count_role_translations(fixture, en::EntitlementTranslationStatus::blocked) == 1);
    CHECK(count_world_grants(fixture, subscriber_a, false) == 1);
    CHECK(count_world_grants(fixture, subscriber_b, false) == 0);

    // Without retry_blocked, a blocked row is left untouched even once the role exists.
    publish_role(fixture, "late_role", 1);
    const auto skipped = worker.run_once();
    CHECK_FALSE(skipped.failed);
    CHECK(skipped.budget_items == 0);
    CHECK(skipped.role_items == 0);
    CHECK(skipped.applied == 0);
    CHECK(skipped.blocked == 0);
    CHECK(count_role_translations(fixture, en::EntitlementTranslationStatus::blocked) == 1);

    // With retry_blocked=true the blocked role translation is reset and applied.
    app::EntitlementReconcileWorkerOptions retry_options = options;
    retry_options.retry_blocked = true;
    app::EntitlementReconcileWorker retry_worker{fixture.service, retry_options};
    const auto retried = retry_worker.run_once();
    CHECK_FALSE(retried.failed);
    CHECK(retried.budget_items == 0);
    CHECK(retried.role_items == 1);
    CHECK(retried.applied == 1);
    CHECK(retried.blocked == 0);
    CHECK(count_role_translations(fixture, en::EntitlementTranslationStatus::blocked) == 0);
    CHECK(count_role_translations(fixture, en::EntitlementTranslationStatus::applied) == 2);
    CHECK(count_world_grants(fixture, subscriber_b, false) == 1);
    CHECK(count_world_grants(fixture, subscriber_b, true) == 0);
    const auto expected_role_tr = en::entitlement_role_translation_id_for(
        sub_b.subscription.subscription_id, 1, en::EntitlementRoleTranslationAction::grant_role);
    const auto expected_grant = en::entitlement_role_grant_id_for(expected_role_tr);
    {
        world_pg::Args args;
        args.id(fixture.tenant);
        args.id(fixture.world);
        args.id(subscriber_b);
        args.id(expected_grant);
        CHECK(world_pg::count_rows(
                  fixture.pg.conn,
                  "SELECT count(*) FROM oly_cell.world_grants WHERE tenant_id = $1 "
                  "AND world_id = $2 AND principal_id = $3 AND grant_id = $4 "
                  "AND revoked_at_ms IS NULL",
                  args) == 1);
    }

    // Cancellation appends a budget downgrade and a role revoke; one tick reconciles both.
    {
        cell_svc::CancelEntitlementCommand cancel;
        cancel.tenant = fixture.tenant;
        cancel.subscription = sub_b.subscription.subscription_id;
        cancel.actor = fixture.owner;
        cancel.command = fixture.pg.next_id<CommandId>();
        const auto cancelled =
            require_subscription(fixture.service->cancel_entitlement(cancel), "cancel");
        CHECK(cancelled.subscription.state == en::EntitlementState::cancelled);
        REQUIRE(cancelled.role_translation.has_value());
        CHECK(cancelled.role_translation->action ==
              en::EntitlementRoleTranslationAction::revoke_role);
    }
    const auto cancelled_tick = worker.run_once();
    CHECK_FALSE(cancelled_tick.failed);
    CHECK(cancelled_tick.budget_items == 1);
    CHECK(cancelled_tick.role_items == 1);
    CHECK(cancelled_tick.applied == 2);
    CHECK(budget_limit(fixture) == 6000);
    CHECK(count_world_grants(fixture, subscriber_b, false) == 0);
    CHECK(count_world_grants(fixture, subscriber_b, true) == 1);
    CHECK(count_translations(fixture, en::EntitlementTranslationStatus::applied) == 3);
    CHECK(count_role_translations(fixture, en::EntitlementTranslationStatus::applied) == 3);

    // Upgrade append a pending delta grant; the next tick reconciles only the budget row.
    {
        cell_svc::UpgradeEntitlementCommand upgrade;
        upgrade.tenant = fixture.tenant;
        upgrade.subscription = sub_a.subscription.subscription_id;
        upgrade.plan_id = "scale";
        upgrade.new_grant_amount = 1500;
        upgrade.actor = fixture.owner;
        upgrade.command = fixture.pg.next_id<CommandId>();
        const auto upgraded =
            require_subscription(fixture.service->upgrade_entitlement(upgrade), "upgrade");
        CHECK(upgraded.subscription.revision == 2);
    }
    const auto upgraded_tick = worker.run_once();
    CHECK_FALSE(upgraded_tick.failed);
    CHECK(upgraded_tick.budget_items == 1);
    CHECK(upgraded_tick.role_items == 0);
    CHECK(upgraded_tick.applied == 1);
    CHECK(budget_limit(fixture) == 6500);

    // Background thread: reconciles a new budget-only subscription, then stops cleanly.
    (void)subscribe(fixture, subscriber_c, "team", 200, std::nullopt);
    REQUIRE(worker.start().has_value());
    CHECK(worker.running());
    auto second_start = worker.start();
    REQUIRE_FALSE(second_start.has_value());
    CHECK(second_start.error().code == "entitlement.worker_started");
    bool converged = false;
    for (int attempt = 0; attempt < 100 && !converged; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        converged = budget_limit(fixture) == 6700 &&
                    count_translations(fixture,
                                       en::EntitlementTranslationStatus::pending) == 0;
    }
    worker.stop();
    CHECK_FALSE(worker.running());
    CHECK(converged);
    CHECK(count_translations(fixture, en::EntitlementTranslationStatus::applied) == 5);
    CHECK(count_world_grants(fixture, subscriber_a, false) == 1);
    CHECK(count_world_grants(fixture, subscriber_a, true) == 0);
}
