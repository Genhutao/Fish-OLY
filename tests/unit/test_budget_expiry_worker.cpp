// Real PostgreSQL tests for the F4+ budget lease expiry convergence worker: option
// validation, signed expiry through CellService, bounded due scan and background thread.
#include "support/world_pg_fixture.hpp"

#include <oly/app/budget_expiry_worker.hpp>
#include <oly/budget_pg/postgres_budget_store.hpp>
#include <oly/cell_svc/cell_service.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <variant>

using namespace oly;
using namespace oly::test;
namespace bp = oly::budget_pg;
namespace budget = oly::budget;

namespace {

constexpr const char* kUnit = "credit";

struct WorkerFixture {
    explicit WorkerFixture(cell_pg::Fixture& fixture) : pg(fixture) {
        bp::PostgresBudgetStoreOptions store_options;
        store_options.connection_string = pg.dsn;
        store_options.pool_size = 4;
        auto opened_store = bp::PostgresBudgetStore::open(std::move(store_options));
        REQUIRE(opened_store.has_value());
        store = std::shared_ptr<bp::PostgresBudgetStore>{std::move(*opened_store)};

        cell_svc::CellServiceOptions options;
        options.store.connection_string = pg.dsn;
        options.store.connect_timeout_seconds = 10;
        options.store.statement_timeout_ms = 30000;
        options.store.lock_timeout_ms = 5000;
        options.store.verify_schema = true;
        options.signing_key.generation = cell::Generation{1};
        options.signing_key.secret.fill(std::byte{0x63});
        options.signing_key.issue_from = cell::UnixMillis{pg.now - 86400000};
        options.signing_key.issue_until = cell::UnixMillis{pg.now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        options.budget_store = store;
        auto opened = cell_svc::CellService::open(std::move(options));
        REQUIRE(opened.has_value());
        service = std::shared_ptr<cell_svc::CellService>{std::move(*opened)};
        tenant = pg.next_id<cell::TenantId>();
        owner = pg.next_id<PrincipalId>();
    }

    cell_pg::Fixture& pg;
    std::shared_ptr<bp::PostgresBudgetStore> store;
    std::shared_ptr<cell_svc::CellService> service;
    cell::TenantId tenant;
    PrincipalId owner;
    budget::BudgetNodeId root_node;
};

budget::BudgetPeriodOpenResult require_open(const cell_svc::BudgetPeriodOpenOutcome& outcome) {
    if (auto* opened = std::get_if<budget::BudgetPeriodOpenResult>(&outcome)) return *opened;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        FAIL("open budget period rejected: " << rejected->reason.code << " / "
                                             << rejected->reason.message);
    }
    FAIL("open budget period commit unknown");
}

void require_grant(const cell_svc::BudgetGrantOutcome& outcome) {
    if (std::holds_alternative<budget::BudgetGrantResult>(outcome)) return;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        FAIL("grant budget rejected: " << rejected->reason.code << " / "
                                       << rejected->reason.message);
    }
    FAIL("grant budget commit unknown");
}

budget::BudgetReservationResult require_reservation(
    const cell_svc::BudgetReservationOutcome& outcome, std::string_view label) {
    if (auto* result = std::get_if<budget::BudgetReservationResult>(&outcome)) return *result;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        FAIL(std::string{label} + " rejected: " + rejected->reason.code + " / " +
             rejected->reason.message);
    }
    FAIL(std::string{label} + " commit unknown");
}

budget::BudgetReservationPage require_page(
    const Result<budget::BudgetReservationPage>& page) {
    if (!page) INFO(page.error().code);
    REQUIRE(page.has_value());
    return *page;
}

std::uint32_t count_reserved(WorkerFixture& fixture) {
    cell_svc::ListBudgetReservationsQuery query;
    query.tenant = fixture.tenant;
    query.unit = kUnit;
    query.period_no = 1;
    query.state = budget::BudgetReservationState::reserved;
    query.limit = 64;
    query.reader = fixture.owner;
    return static_cast<std::uint32_t>(require_page(fixture.service->list_budget_reservations(
                                                      query)).reservations.size());
}

std::uint32_t count_expired(WorkerFixture& fixture) {
    cell_svc::ListBudgetReservationsQuery query;
    query.tenant = fixture.tenant;
    query.unit = kUnit;
    query.period_no = 1;
    query.state = budget::BudgetReservationState::expired;
    query.limit = 64;
    query.reader = fixture.owner;
    return static_cast<std::uint32_t>(require_page(fixture.service->list_budget_reservations(
                                                      query)).reservations.size());
}

budget::BudgetReservation reserve_lease(WorkerFixture& fixture, std::int64_t amount,
                                        std::optional<std::int64_t> expires_at_ms,
                                        budget::BudgetExpiryPolicy policy) {
    cell_svc::ReserveBudgetRequest request;
    request.tenant = fixture.tenant;
    request.unit = kUnit;
    request.period_no = 1;
    request.node = fixture.root_node;
    request.amount = amount;
    request.expires_at_ms = expires_at_ms;
    request.expiry_policy = policy;
    request.actor = fixture.owner;
    request.command = fixture.pg.next_id<CommandId>();
    return require_reservation(fixture.service->reserve_budget(request), "reserve lease")
        .reservation;
}

} // namespace

TEST_CASE("F4+ budget expiry worker validates bounded options", "[budget]") {
    app::BudgetExpiryWorkerOptions options;
    options.tenant = cell::TenantId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    options.unit = kUnit;
    options.actor = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAW").value();
    CHECK(app::validate_budget_expiry_worker_options(options).has_value());

    auto bad = options;
    bad.tenant = cell::TenantId{};
    CHECK_FALSE(app::validate_budget_expiry_worker_options(bad).has_value());
    bad = options;
    bad.unit = "Bad";
    CHECK_FALSE(app::validate_budget_expiry_worker_options(bad).has_value());
    bad = options;
    bad.actor = PrincipalId{};
    CHECK_FALSE(app::validate_budget_expiry_worker_options(bad).has_value());
    bad = options;
    bad.batch_limit = 0;
    CHECK_FALSE(app::validate_budget_expiry_worker_options(bad).has_value());
    bad = options;
    bad.batch_limit = budget::max_budget_due_reservation_page + 1;
    CHECK_FALSE(app::validate_budget_expiry_worker_options(bad).has_value());
    bad = options;
    bad.interval = std::chrono::milliseconds{0};
    CHECK_FALSE(app::validate_budget_expiry_worker_options(bad).has_value());

    app::BudgetExpiryWorker unconfigured{nullptr, options};
    auto started = unconfigured.start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().code == "budget.worker_unavailable");
    CHECK_FALSE(unconfigured.running());
}

TEST_CASE("F4+ budget expiry worker diagnoses degraded sweeps and classifies alerts",
          "[budget][expiry_worker]") {
    app::BudgetExpiryTickResult nominal;
    nominal.scanned = 2;
    nominal.expired = 1;
    CHECK(app::budget_expiry_alert_code(nominal) == nullptr);

    auto failed = nominal;
    failed.failed = 1;
    CHECK(std::string_view{app::budget_expiry_alert_code(failed)} ==
          "budget.expiry_item_failed");
    auto unknown = nominal;
    unknown.unknown = 2;
    CHECK(std::string_view{app::budget_expiry_alert_code(unknown)} ==
          "budget.expiry_unknown");
    auto scan_failed = failed;
    scan_failed.scan_failed = true;
    CHECK(std::string_view{app::budget_expiry_alert_code(scan_failed)} ==
          "budget.expiry_scan_failed");

    app::BudgetExpiryWorkerOptions options;
    options.tenant = cell::TenantId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    options.unit = kUnit;
    options.actor = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAW").value();
    app::BudgetExpiryWorker unconfigured{nullptr, options};
    CHECK(unconfigured.diagnostics().ticks == 0);
    CHECK_FALSE(unconfigured.diagnostics().degraded());

    const auto first = unconfigured.run_once();
    CHECK(first.scan_failed);
    const auto diagnostics = unconfigured.diagnostics();
    CHECK(diagnostics.ticks == 1);
    CHECK(diagnostics.scan_failures == 1);
    CHECK(diagnostics.degraded());
    CHECK(diagnostics.last.scan_failed);
    CHECK(unconfigured.run_once().scan_failed);
    CHECK(unconfigured.diagnostics().ticks == 2);
    CHECK(unconfigured.diagnostics().scan_failures == 2);

    // Optional tick observer receives the wall duration and can never break the sweep.
    std::size_t observed = 0;
    std::chrono::microseconds observed_duration{-1};
    auto observed_options = options;
    observed_options.on_tick = [&](std::chrono::microseconds elapsed) {
        ++observed;
        observed_duration = elapsed;
    };
    app::BudgetExpiryWorker observed_worker{nullptr, std::move(observed_options)};
    CHECK(observed_worker.run_once().scan_failed);
    CHECK(observed == 1);
    CHECK(observed_duration.count() >= 0);
    CHECK(observed_worker.diagnostics().ticks == 1);

    std::size_t throwing_calls = 0;
    auto throwing_options = options;
    throwing_options.on_tick = [&](std::chrono::microseconds) {
        ++throwing_calls;
        throw std::runtime_error("observer failed");
    };
    app::BudgetExpiryWorker throwing_worker{nullptr, std::move(throwing_options)};
    CHECK(throwing_worker.run_once().scan_failed);
    CHECK(throwing_calls == 1);
    CHECK(throwing_worker.diagnostics().ticks == 1);
}

TEST_CASE("F4+ budget expiry worker sweeps due leases and stops cleanly",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture_ptr = cell_pg::Fixture::open();
    REQUIRE(fixture_ptr != nullptr);
    WorkerFixture fixture{*fixture_ptr};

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
    grant.amount = 500;
    grant.source_ref = "worker-test";
    grant.actor = fixture.owner;
    grant.command = fixture.pg.next_id<CommandId>();
    require_grant(fixture.service->grant_budget(grant));

    // One manual row and one early lease must stay reserved; only the due lease expires.
    const auto manual = reserve_lease(fixture, 100, fixture.pg.now + 60000,
                                      budget::BudgetExpiryPolicy::manual);
    const auto early = reserve_lease(fixture, 50, fixture.pg.now + 60000,
                                     budget::BudgetExpiryPolicy::lease);
    const auto due = reserve_lease(fixture, 150, world_pg::wall_now(fixture.pg.conn) + 500,
                                   budget::BudgetExpiryPolicy::lease);
    std::this_thread::sleep_for(std::chrono::milliseconds(650));

    app::BudgetExpiryWorkerOptions options;
    options.tenant = fixture.tenant;
    options.unit = kUnit;
    options.actor = fixture.owner;
    options.batch_limit = 8;
    options.interval = std::chrono::milliseconds{20};
    app::BudgetExpiryWorker worker{fixture.service, options};
    CHECK(worker.diagnostics().ticks == 0);

    const auto tick = worker.run_once();
    CHECK_FALSE(tick.scan_failed);
    CHECK(tick.scanned == 1);
    CHECK(tick.expired == 1);
    CHECK(tick.replayed == 0);
    CHECK(tick.skipped == 0);
    CHECK(tick.unknown == 0);
    CHECK(tick.failed == 0);
    const auto after_tick = worker.diagnostics();
    CHECK(after_tick.ticks == 1);
    CHECK(after_tick.scanned == 1);
    CHECK(after_tick.expired == 1);
    CHECK_FALSE(after_tick.degraded());
    CHECK(count_expired(fixture) == 1);
    CHECK(count_reserved(fixture) == 2);

    cell_svc::GetBudgetNodeQuery node_query;
    node_query.tenant = fixture.tenant;
    node_query.unit = kUnit;
    node_query.period_no = 1;
    node_query.node = fixture.root_node;
    node_query.reader = fixture.owner;
    auto node = fixture.service->get_budget_node(node_query);
    REQUIRE(node.has_value());
    CHECK(node->reserved == 150);
    CHECK(budget::budget_node_available(*node) == 350);

    cell_svc::ListBudgetReservationsQuery expired_query;
    expired_query.tenant = fixture.tenant;
    expired_query.unit = kUnit;
    expired_query.period_no = 1;
    expired_query.state = budget::BudgetReservationState::expired;
    expired_query.limit = 8;
    expired_query.reader = fixture.owner;
    const auto expired = require_page(fixture.service->list_budget_reservations(expired_query));
    REQUIRE(expired.reservations.size() == 1);
    CHECK(expired.reservations.front().reservation_id == due.reservation_id);
    CHECK(expired.reservations.front().expiry_policy == budget::BudgetExpiryPolicy::lease);

    cell_svc::ListDueBudgetReservationsQuery due_query;
    due_query.tenant = fixture.tenant;
    due_query.unit = kUnit;
    due_query.limit = 8;
    due_query.reader = fixture.owner;
    const auto due_list =
        require_page(fixture.service->list_due_budget_reservations(due_query));
    CHECK(due_list.reservations.empty());
    CHECK_FALSE(due_list.truncated);

    // A second sweep has nothing left to do.
    const auto idle = worker.run_once();
    CHECK(idle.scanned == 0);
    CHECK(idle.expired == 0);
    CHECK(worker.diagnostics().ticks == 2);
    CHECK(worker.diagnostics().expired == 1);

    // Background thread: start once, wait for the next due lease, then stop cleanly.
    const auto later = reserve_lease(fixture, 25, world_pg::wall_now(fixture.pg.conn) + 500,
                                     budget::BudgetExpiryPolicy::lease);
    REQUIRE(worker.start().has_value());
    CHECK(worker.running());
    auto second_start = worker.start();
    REQUIRE_FALSE(second_start.has_value());
    CHECK(second_start.error().code == "budget.worker_started");
    bool swept = false;
    for (int attempt = 0; attempt < 100 && !swept; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        swept = count_expired(fixture) >= 2;
    }
    worker.stop();
    CHECK_FALSE(worker.running());
    CHECK(swept);
    CHECK(count_reserved(fixture) == 2);
    (void)later;
    (void)early;
}
