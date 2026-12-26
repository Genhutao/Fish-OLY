// Real PostgreSQL tests for the F4 tenant budget adapter: period lifecycle, explicit
// integer tree, one-shot reservations, role/grant governance and bounded read faces.
// OLY_PG_DSN is an explicit opt-in to a dedicated test database; without it every case
// SKIPs. Shared tables are never cleared: each case allocates a fresh random tenant and
// principal set, so the retained database rows of earlier runs never collide.
#include "support/world_pg_fixture.hpp"

#include <oly/budget/budget.hpp>
#include <oly/budget/budget_store.hpp>
#include <oly/budget_pg/postgres_budget_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <barrier>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::budget;
using namespace oly::test;
namespace cell = oly::cell;
namespace w = oly::world;
namespace bg = oly::budget_pg;

namespace {

constexpr const char* kUnit = "credit";
constexpr std::int64_t kPeriodMs = 86400000;

// One signed command identity per mutation: the domain key binds the tenant-scoped budget
// control stream, the actor principal and the exact action; the command nonce is fresh.
struct BudgetHarness {
    explicit BudgetHarness(cell_pg::Fixture& fixture)
        : pg(fixture), now(world_pg::wall_now(fixture.conn)), store(open_store(fixture.dsn)) {
        signing.generation = cell::Generation{1};
        signing.secret.fill(std::byte{0x5a});
        signing.issue_from = cell::UnixMillis{now - 86400000};
        signing.issue_until = cell::UnixMillis{now + 86400000};
        signing.max_window_ms = 172800000;
    }

    template <typename Id>
    Id new_id() {
        return pg.next_id<Id>();
    }

    cell::CommandIdentity identity(cell::TenantId tenant, PrincipalId actor,
                                   std::string_view action) {
        cell::CommandKey key;
        key.resource = cell::StreamKey{tenant, budget_control_stream_id(tenant)};
        key.principal = actor;
        key.action = std::string{action};
        key.command = new_id<CommandId>();
        auto issued = cell::issue_identity(key, cell::UnixMillis{now - 4000},
                                          cell::UnixMillis{now + 60000}, signing);
        REQUIRE(issued);
        return *issued;
    }

    static std::shared_ptr<bg::PostgresBudgetStore> open_store(const std::string& dsn,
                                                               int pool_size = 2) {
        bg::PostgresBudgetStoreOptions options;
        options.connection_string = dsn;
        options.connect_timeout_seconds = 10;
        options.statement_timeout_ms = 30000;
        options.lock_timeout_ms = 5000;
        options.client_query_timeout_ms = 30000;
        options.pool_size = pool_size;
        options.pool_acquire_timeout_ms = 5000;
        auto opened = bg::PostgresBudgetStore::open(std::move(options));
        REQUIRE(opened);
        return std::shared_ptr<bg::PostgresBudgetStore>(std::move(*opened));
    }

    OpenBudgetPeriodRequest open_request(cell::TenantId tenant, PrincipalId actor,
                                         std::uint64_t period_no,
                                         BudgetCarryoverPolicy policy =
                                             BudgetCarryoverPolicy::none) {
        OpenBudgetPeriodRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.starts_at_ms = static_cast<std::int64_t>(period_no - 1) * kPeriodMs;
        request.ends_at_ms = static_cast<std::int64_t>(period_no) * kPeriodMs;
        request.carryover_policy = policy;
        request.identity = identity(tenant, actor, budget_action_open_period);
        request.digest = digest_open_budget_period(request).value();
        return request;
    }

    BeginCloseBudgetPeriodRequest begin_close_request(cell::TenantId tenant, PrincipalId actor,
                                                      std::uint64_t period_no) {
        BeginCloseBudgetPeriodRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.identity = identity(tenant, actor, budget_action_begin_close);
        request.digest = digest_begin_close_budget_period(request).value();
        return request;
    }

    CloseBudgetPeriodRequest close_request(cell::TenantId tenant, PrincipalId actor,
                                           std::uint64_t period_no) {
        CloseBudgetPeriodRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.identity = identity(tenant, actor, budget_action_close_period);
        request.digest = digest_close_budget_period(request).value();
        return request;
    }

    GrantBudgetRequest grant_request(cell::TenantId tenant, PrincipalId actor,
                                     std::uint64_t period_no, std::int64_t amount,
                                     std::string source_ref = "entitlement") {
        GrantBudgetRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.amount = amount;
        request.source_ref = std::move(source_ref);
        request.identity = identity(tenant, actor, budget_action_grant);
        request.digest = digest_grant_budget(request).value();
        return request;
    }

    DowngradeBudgetRequest downgrade_request(cell::TenantId tenant, PrincipalId actor,
                                             std::uint64_t period_no, std::int64_t amount) {
        DowngradeBudgetRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.amount = amount;
        request.identity = identity(tenant, actor, budget_action_downgrade);
        request.digest = digest_downgrade_budget(request).value();
        return request;
    }

    AllocateBudgetRequest allocate_request(cell::TenantId tenant, PrincipalId actor,
                                           std::uint64_t period_no, BudgetNodeId parent,
                                           BudgetNodeRef child, std::int64_t amount) {
        AllocateBudgetRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.parent_node = parent;
        request.child = child;
        request.amount = amount;
        request.identity = identity(tenant, actor, budget_action_allocate);
        request.digest = digest_allocate_budget(request).value();
        return request;
    }

    ReclaimBudgetRequest reclaim_request(cell::TenantId tenant, PrincipalId actor,
                                         std::uint64_t period_no, BudgetNodeId node,
                                         std::int64_t amount) {
        ReclaimBudgetRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.node = node;
        request.amount = amount;
        request.identity = identity(tenant, actor, budget_action_reclaim);
        request.digest = digest_reclaim_budget(request).value();
        return request;
    }

    TransferBudgetRequest transfer_request(cell::TenantId tenant, PrincipalId actor,
                                           std::uint64_t period_no, BudgetNodeId source,
                                           BudgetNodeId target, std::int64_t amount) {
        TransferBudgetRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.source_node = source;
        request.target_node = target;
        request.amount = amount;
        request.identity = identity(tenant, actor, budget_action_transfer);
        request.digest = digest_transfer_budget(request).value();
        return request;
    }

    ListBudgetReservationsRequest list_reservations_request(cell::TenantId tenant,
                                                            PrincipalId actor,
                                                            std::uint64_t period_no) {
        ListBudgetReservationsRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.actor = actor;
        return request;
    }

    BudgetPeriodReportRequest period_report_request(cell::TenantId tenant, PrincipalId actor,
                                                    std::uint64_t period_no) {
        BudgetPeriodReportRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.actor = actor;
        return request;
    }

    ReserveBudgetRequest reserve_request(cell::TenantId tenant, PrincipalId actor,
                                         std::uint64_t period_no, BudgetNodeId node,
                                         std::int64_t amount,
                                         std::optional<std::int64_t> expires_at_ms =
                                             std::nullopt,
                                         BudgetExpiryPolicy expiry_policy =
                                             BudgetExpiryPolicy::manual) {
        ReserveBudgetRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.node = node;
        request.amount = amount;
        request.expires_at_ms = expires_at_ms;
        request.expiry_policy = expiry_policy;
        request.identity = identity(tenant, actor, budget_action_reserve);
        request.digest = digest_reserve_budget(request).value();
        return request;
    }

    SettleBudgetRequest settle_request(cell::TenantId tenant, PrincipalId actor,
                                       std::uint64_t period_no,
                                       BudgetReservationId reservation,
                                       std::int64_t actual_amount) {
        SettleBudgetRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.reservation = reservation;
        request.actual_amount = actual_amount;
        request.identity = identity(tenant, actor, budget_action_settle);
        request.digest = digest_settle_budget(request).value();
        return request;
    }

    ReleaseBudgetRequest release_request(cell::TenantId tenant, PrincipalId actor,
                                         std::uint64_t period_no,
                                         BudgetReservationId reservation) {
        ReleaseBudgetRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.reservation = reservation;
        request.identity = identity(tenant, actor, budget_action_release);
        request.digest = digest_release_budget(request).value();
        return request;
    }

    ExpireBudgetReservationRequest expire_request(cell::TenantId tenant, PrincipalId actor,
                                                 std::uint64_t period_no,
                                                 BudgetReservationId reservation) {
        ExpireBudgetReservationRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.reservation = reservation;
        request.identity = identity(tenant, actor, budget_action_expire);
        request.digest = digest_expire_budget(request).value();
        return request;
    }

    ListDueBudgetReservationsRequest due_request(cell::TenantId tenant, PrincipalId actor,
                                                 std::uint32_t limit = 16) {
        ListDueBudgetReservationsRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.limit = limit;
        request.actor = actor;
        return request;
    }

    PublishBudgetRoleRequest publish_role_request(cell::TenantId tenant, PrincipalId actor,
                                                  std::string role_name,
                                                  BudgetPermissionMask permissions,
                                                  std::uint32_t max_depth = 3) {
        PublishBudgetRoleRequest request;
        request.tenant = tenant;
        request.role_name = std::move(role_name);
        request.permissions = permissions;
        request.max_delegation_depth = max_depth;
        request.identity = identity(tenant, actor, budget_action_publish_role);
        request.digest = digest_publish_budget_role(request).value();
        return request;
    }

    IssueBudgetGrantRequest issue_grant_request(
        cell::TenantId tenant, PrincipalId actor, PrincipalId principal,
        std::string role_name, std::uint64_t role_revision,
        BudgetPermissionMask extra_permissions = 0,
        std::optional<BudgetGrantId> parent_grant = std::nullopt,
        std::optional<std::int64_t> expires_at_ms = std::nullopt) {
        IssueBudgetGrantRequest request;
        request.tenant = tenant;
        request.principal = principal;
        request.role_name = std::move(role_name);
        request.role_revision = role_revision;
        request.extra_permissions = extra_permissions;
        request.parent_grant = parent_grant;
        request.expires_at_ms = expires_at_ms;
        request.identity = identity(tenant, actor, budget_action_issue_grant);
        request.digest = digest_issue_budget_grant(request).value();
        return request;
    }

    RevokeBudgetGrantRequest revoke_grant_request(cell::TenantId tenant, PrincipalId actor,
                                                  BudgetGrantId grant) {
        RevokeBudgetGrantRequest request;
        request.tenant = tenant;
        request.grant = grant;
        request.identity = identity(tenant, actor, budget_action_revoke_grant);
        request.digest = digest_revoke_budget_grant(request).value();
        return request;
    }

    AddBudgetOwnerRequest add_owner_request(cell::TenantId tenant, PrincipalId actor,
                                            PrincipalId principal) {
        AddBudgetOwnerRequest request;
        request.tenant = tenant;
        request.principal = principal;
        request.identity = identity(tenant, actor, budget_action_add_owner);
        request.digest = digest_add_budget_owner(request).value();
        return request;
    }

    RemoveBudgetOwnerRequest remove_owner_request(cell::TenantId tenant, PrincipalId actor,
                                                  PrincipalId principal) {
        RemoveBudgetOwnerRequest request;
        request.tenant = tenant;
        request.principal = principal;
        request.identity = identity(tenant, actor, budget_action_remove_owner);
        request.digest = digest_remove_budget_owner(request).value();
        return request;
    }

    BudgetUsageRequest usage_request(cell::TenantId tenant, PrincipalId actor,
                                     std::uint64_t period_no,
                                     std::optional<BudgetNodeId> node = std::nullopt) {
        BudgetUsageRequest request;
        request.tenant = tenant;
        request.unit = kUnit;
        request.period_no = period_no;
        request.node = node;
        request.actor = actor;
        return request;
    }

    cell_pg::Fixture& pg;
    std::int64_t now;
    cell::IdentitySigningKey signing;
    std::shared_ptr<bg::PostgresBudgetStore> store;
};

// ── Assertion helpers (never hide a failure: the label always carries the error) ──

template <typename T>
T require_ok(const Result<T>& result, std::string_view label) {
    const std::string detail =
        result ? std::string{"ok"} : result.error().code + " / " + result.error().message;
    INFO(std::string{label} + ": " + detail);
    REQUIRE(result);
    return *result;
}

template <typename T>
Error require_error(const Result<T>& result, std::string_view expected_code,
                    std::string_view label) {
    INFO(std::string{label} + ": expected " + std::string{expected_code});
    REQUIRE_FALSE(result);
    const Error error = result.error();
    INFO(std::string{label} + ": got " + error.code + " / " + error.message);
    CHECK(error.code == std::string{expected_code});
    return error;
}

// For corner cases where the frozen domain contract names no exact code: any stable
// budget.* refusal is accepted, but a silent success never is.
template <typename T>
void require_budget_error(const Result<T>& result, std::string_view label) {
    const std::string detail =
        result ? std::string{"unexpected success"}
              : result.error().code + " / " + result.error().message;
    INFO(std::string{label} + ": " + detail);
    REQUIRE_FALSE(result);
    CHECK(result.error().code.rfind("budget.", 0) == 0);
}

struct Ledger {
    cell::TenantId tenant;
    PrincipalId owner;
    BudgetPeriodOpenResult opened;
};

Ledger open_ledger(BudgetHarness& harness, std::uint64_t period_no = 1,
                   BudgetCarryoverPolicy policy = BudgetCarryoverPolicy::none) {
    Ledger ledger;
    ledger.tenant = harness.new_id<cell::TenantId>();
    ledger.owner = harness.new_id<PrincipalId>();
    ledger.opened = require_ok(
        harness.store->open_period(
            harness.open_request(ledger.tenant, ledger.owner, period_no, policy)),
        "open period");
    return ledger;
}

BudgetGrantResult fund(BudgetHarness& harness, const Ledger& ledger, std::int64_t amount) {
    return require_ok(
        harness.store->grant_budget(harness.grant_request(
            ledger.tenant, ledger.owner, ledger.opened.period.period_no, amount)),
        "grant budget");
}

BudgetNodeRef world_ref(BudgetHarness& harness) {
    BudgetNodeRef ref;
    ref.kind = BudgetNodeKind::world;
    ref.world = harness.new_id<w::WorldId>();
    return ref;
}

BudgetNodeRef principal_ref(BudgetHarness& harness) {
    BudgetNodeRef ref;
    ref.kind = BudgetNodeKind::principal;
    ref.principal = harness.new_id<PrincipalId>();
    return ref;
}

BudgetNodeRef partition_ref(std::int32_t partition) {
    BudgetNodeRef ref;
    ref.kind = BudgetNodeKind::partition;
    ref.partition_id = partition;
    return ref;
}

const BudgetEntry* find_entry(const std::vector<BudgetEntry>& entries, BudgetNodeId node) {
    for (const auto& entry : entries) {
        if (entry.node_id == node) return &entry;
    }
    return nullptr;
}

const BudgetEntry* find_entry_kind(const std::vector<BudgetEntry>& entries,
                                   BudgetEntryKind kind,
                                   std::optional<BudgetNodeId> node = std::nullopt) {
    for (const auto& entry : entries) {
        if (entry.kind != kind) continue;
        if (node && entry.node_id != *node) continue;
        return &entry;
    }
    return nullptr;
}

const BudgetEntryKindTotal* find_total(const BudgetUsageView& usage, BudgetEntryKind kind) {
    for (const auto& total : usage.entry_totals) {
        if (total.kind == kind) return &total;
    }
    return nullptr;
}

std::uint64_t count_entries(PGconn* conn, cell::TenantId tenant, std::uint64_t period_no) {
    world_pg::Args args;
    args.id(tenant);
    args.add(kUnit);
    args.integer(static_cast<std::int64_t>(period_no));
    return static_cast<std::uint64_t>(world_pg::count_rows(conn,
        "SELECT count(*) FROM oly_cell.budget_entries WHERE tenant_id = $1 "
        "AND unit = $2 AND period_no = $3",
        args));
}

} // namespace

TEST_CASE("F4 budget PostgreSQL gates schema 0020, opens a period once and replays receipts",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    // Migration 20 is the schema gate; a database without it must never be used.
    CHECK(world_pg::count_rows(fixture->conn,
        "SELECT count(*) FROM oly_cell.schema_migrations WHERE version = 20 "
        "AND candidate = '0020_budget'") == 1);
    CHECK(world_pg::count_rows(fixture->conn,
        "SELECT count(*) FROM oly_cell.schema_migrations WHERE version = 22 "
        "AND candidate = '0022_budget_transfer'") == 1);
    CHECK(world_pg::count_rows(fixture->conn,
        "SELECT count(*) FROM oly_cell.schema_migrations WHERE version = 30 "
        "AND candidate = '0030_budget_reservation_expiry'") == 1);
    CHECK(world_pg::count_rows(fixture->conn,
        "SELECT count(*) FROM pg_indexes WHERE schemaname = 'oly_cell' "
        "AND indexname = 'budget_reservations_audit'") == 1);
    CHECK(world_pg::count_rows(fixture->conn,
        "SELECT count(*) FROM pg_indexes WHERE schemaname = 'oly_cell' "
        "AND indexname = 'budget_reservations_lease_due'") == 1);
    CHECK(world_pg::count_rows(fixture->conn,
        "SELECT count(*) FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = 'oly_cell' AND c.relname IN ('budget_periods','budget_nodes',"
        "'budget_entries','budget_reservations','budget_commands','budget_owners',"
        "'budget_roles','budget_role_grants')") == 8);

    // Option validation happens before any connection is opened.
    {
        bg::PostgresBudgetStoreOptions options;
        options.connection_string = fixture->dsn;
        options.pool_size = 0;
        auto opened = bg::PostgresBudgetStore::open(std::move(options));
        REQUIRE_FALSE(opened);
        CHECK(opened.error().code == "budget.invalid_options");
    }
    {
        bg::PostgresBudgetStoreOptions options;
        options.connection_string = fixture->dsn;
        options.pool_size = 17;
        auto opened = bg::PostgresBudgetStore::open(std::move(options));
        REQUIRE_FALSE(opened);
        CHECK(opened.error().code == "budget.invalid_options");
    }
    {
        bg::PostgresBudgetStoreOptions options;
        options.connection_string = fixture->dsn;
        options.client_query_timeout_ms = 0;
        auto opened = bg::PostgresBudgetStore::open(std::move(options));
        REQUIRE_FALSE(opened);
        CHECK(opened.error().code == "budget.invalid_options");
    }
    {
        bg::PostgresBudgetStoreOptions options;
        options.connection_string.clear();
        auto opened = bg::PostgresBudgetStore::open(std::move(options));
        REQUIRE_FALSE(opened);
        CHECK(opened.error().code == "budget.invalid_options");
    }
    {
        bg::PostgresBudgetStoreOptions options;
        options.connection_string = "postgresql://postgres@127.0.0.1:1/oly_continuous_test";
        options.connect_timeout_seconds = 1;
        options.pool_size = 1;
        auto opened = bg::PostgresBudgetStore::open(std::move(options));
        REQUIRE_FALSE(opened);
        CHECK(opened.error().code == "budget.unavailable");
    }

    const auto tenant = harness.new_id<cell::TenantId>();
    const auto owner = harness.new_id<PrincipalId>();
    auto open_request = harness.open_request(tenant, owner, 1);
    auto opened = require_ok(harness.store->open_period(open_request), "open period");
    CHECK_FALSE(opened.replayed);
    CHECK(opened.period.tenant == tenant);
    CHECK(opened.period.unit == std::string{kUnit});
    CHECK(opened.period.period_no == 1);
    CHECK(opened.period.state == BudgetPeriodState::open);
    CHECK(opened.period.carryover_policy == BudgetCarryoverPolicy::none);
    CHECK(opened.period.carry_in_amount == 0);
    CHECK(opened.period.revision == 1);
    CHECK_FALSE(opened.period.closed_at_ms.has_value());
    CHECK(opened.period.period_id == budget_period_id_for(open_request.identity.key));
    CHECK(opened.period.starts_at_ms == 0);
    CHECK(opened.period.ends_at_ms == kPeriodMs);
    CHECK(opened.root.node_id == budget_node_id_for(open_request.identity.key));
    CHECK(opened.root.tenant == tenant);
    CHECK(opened.root.period_no == 1);
    CHECK(opened.root.kind == BudgetNodeKind::tenant);
    CHECK_FALSE(opened.root.parent_node.has_value());
    CHECK(opened.root.limit_amount == 0);
    CHECK(opened.root.allocated_out == 0);
    CHECK(opened.root.consumed == 0);
    CHECK(opened.root.reserved == 0);
    CHECK(opened.root.revision == 1);
    CHECK(budget_node_available(opened.root) == 0);

    // Same command id + same digest replays the original result.
    auto replayed = require_ok(harness.store->open_period(open_request), "open replay");
    CHECK(replayed.replayed);
    CHECK(replayed.period.period_id == opened.period.period_id);
    CHECK(replayed.root.node_id == opened.root.node_id);
    CHECK(replayed.period.revision == 1);

    // Same address from a different command is an explicit duplicate, never a silent
    // second ledger.
    require_error(harness.store->open_period(harness.open_request(tenant, owner, 1)),
                  "budget.period_exists", "duplicate period");

    // The first caller of a tenant becomes its owner; owners implicitly hold everything.
    GetBudgetPeriodRequest get_period;
    get_period.tenant = tenant;
    get_period.unit = kUnit;
    get_period.period_no = 1;
    get_period.actor = owner;
    auto period = require_ok(harness.store->get_period(get_period), "get period");
    CHECK(period.state == BudgetPeriodState::open);
    CHECK(period.period_id == opened.period.period_id);

    BudgetEffectivePermissionsRequest effective;
    effective.tenant = tenant;
    effective.principal = owner;
    effective.actor = owner;
    auto owner_permissions =
        require_ok(harness.store->effective_permissions(effective), "owner permissions");
    CHECK(owner_permissions.owner);
    CHECK((owner_permissions.permissions & budget_all_permissions) == budget_all_permissions);
    CHECK(owner_permissions.grants.empty());

    // An authenticated principal with no grant is denied on every read/write face.
    const auto outsider = harness.new_id<PrincipalId>();
    get_period.actor = outsider;
    require_error(harness.store->get_period(get_period), "budget.permission_denied",
                  "outsider get period");
    ListBudgetPeriodsRequest list_periods;
    list_periods.tenant = tenant;
    list_periods.actor = outsider;
    require_error(harness.store->list_periods(list_periods), "budget.permission_denied",
                  "outsider list periods");
    auto outsider_open = harness.open_request(tenant, outsider, 2);
    require_error(harness.store->open_period(outsider_open), "budget.permission_denied",
                  "outsider opens a period");

    // Reading your own effective permissions never needs read_budget.
    effective.principal = outsider;
    effective.actor = outsider;
    auto outsider_permissions =
        require_ok(harness.store->effective_permissions(effective), "own permissions");
    CHECK_FALSE(outsider_permissions.owner);
    CHECK(outsider_permissions.permissions == 0);
    CHECK(outsider_permissions.grants.empty());
    // Reading someone else's needs read_budget.
    effective.principal = owner;
    effective.actor = outsider;
    require_error(harness.store->effective_permissions(effective), "budget.permission_denied",
                  "outsider reads owner permissions");

    ListBudgetOwnersRequest list_owners;
    list_owners.tenant = tenant;
    list_owners.actor = owner;
    auto owners = require_ok(harness.store->list_owners(list_owners), "list owners");
    REQUIRE(owners.owners.size() == 1);
    CHECK(owners.owners.front().principal == owner);
    CHECK_FALSE(owners.truncated);

    // The owner may open the next explicit period.
    auto second_period = require_ok(
        harness.store->open_period(harness.open_request(tenant, owner, 2)), "open period 2");
    CHECK(second_period.period.period_no == 2);
    CHECK(second_period.period.state == BudgetPeriodState::open);
    list_periods.actor = owner;
    auto periods = require_ok(harness.store->list_periods(list_periods), "list periods");
    CHECK(periods.periods.size() == 2);
    CHECK_FALSE(periods.truncated);
}

TEST_CASE("F4 budget PostgreSQL grants and splits one integer tree without overspending",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;

    auto grant_request = harness.grant_request(ledger.tenant, ledger.owner, 1, 1000);
    auto granted = require_ok(harness.store->grant_budget(grant_request), "grant 1000");
    CHECK_FALSE(granted.replayed);
    CHECK(granted.root.node_id == root_id);
    CHECK(granted.root.limit_amount == 1000);
    CHECK(granted.root.allocated_out == 0);
    CHECK(granted.root.consumed == 0);
    CHECK(granted.root.reserved == 0);
    CHECK(granted.root.revision == 2);
    CHECK(budget_node_available(granted.root) == 1000);
    CHECK(granted.entry.kind == BudgetEntryKind::grant);
    CHECK(granted.entry.node_id == root_id);
    CHECK(granted.entry.amount == 1000);
    CHECK(granted.entry.limit_delta == 1000);
    CHECK(granted.entry.allocated_out_delta == 0);
    CHECK(granted.entry.consumed_delta == 0);
    CHECK(granted.entry.reserved_delta == 0);
    CHECK(granted.entry.limit_after == 1000);
    CHECK(granted.entry.command == grant_request.identity.key.command);
    CHECK(granted.entry.digest == grant_request.digest);
    CHECK(granted.entry.actor == ledger.owner);

    // The period itself is untouched by a root grant (only the node head moves).
    GetBudgetPeriodRequest get_period;
    get_period.tenant = ledger.tenant;
    get_period.unit = kUnit;
    get_period.period_no = 1;
    get_period.actor = ledger.owner;
    CHECK(require_ok(harness.store->get_period(get_period), "period after grant").revision == 1);

    const auto world = world_ref(harness);
    auto allocate_request = harness.allocate_request(ledger.tenant, ledger.owner, 1, root_id,
                                                     world, 400);
    auto allocated = require_ok(harness.store->allocate(allocate_request), "allocate world");
    CHECK_FALSE(allocated.replayed);
    CHECK(allocated.parent.node_id == root_id);
    CHECK(allocated.parent.limit_amount == 1000);
    CHECK(allocated.parent.allocated_out == 400);
    CHECK(allocated.parent.consumed == 0);
    CHECK(allocated.parent.reserved == 0);
    CHECK(budget_node_available(allocated.parent) == 600);
    CHECK(allocated.child.kind == BudgetNodeKind::world);
    CHECK(allocated.child.parent_node == std::optional<BudgetNodeId>{root_id});
    CHECK(allocated.child.world == std::optional<w::WorldId>{world.world});
    CHECK(allocated.child.limit_amount == 400);
    CHECK(allocated.child.allocated_out == 0);
    CHECK(allocated.child.revision == 1);
    CHECK(budget_node_available(allocated.child) == 400);
    REQUIRE(allocated.entries.size() == 2);
    const auto* parent_entry = find_entry(allocated.entries, root_id);
    const auto* child_entry = find_entry(allocated.entries, allocated.child.node_id);
    REQUIRE(parent_entry != nullptr);
    REQUIRE(child_entry != nullptr);
    CHECK(parent_entry->kind == BudgetEntryKind::allocate);
    CHECK(parent_entry->amount == 400);
    CHECK(parent_entry->allocated_out_delta == 400);
    CHECK(parent_entry->limit_delta == 0);
    CHECK(parent_entry->allocated_after == 400);
    CHECK(child_entry->kind == BudgetEntryKind::allocate);
    CHECK(child_entry->amount == 400);
    CHECK(child_entry->limit_delta == 400);
    CHECK(child_entry->allocated_out_delta == 0);
    CHECK(child_entry->limit_after == 400);

    // Re-allocating the same address reuses its node id and only adds limit.
    auto top_up_request = harness.allocate_request(ledger.tenant, ledger.owner, 1, root_id,
                                                   world, 200);
    auto topped_up = require_ok(harness.store->allocate(top_up_request), "allocate world again");
    CHECK(topped_up.child.node_id == allocated.child.node_id);
    CHECK(topped_up.child.limit_amount == 600);
    CHECK(topped_up.child.revision == 2);
    CHECK(topped_up.parent.allocated_out == 600);
    CHECK(budget_node_available(topped_up.parent) == 400);

    // A leaf under the root keeps the tree two levels deep.
    const auto principal = principal_ref(harness);
    auto leaf = require_ok(
        harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                         root_id, principal, 100)),
        "allocate principal");
    CHECK(leaf.child.kind == BudgetNodeKind::principal);
    CHECK(leaf.child.principal == std::optional<PrincipalId>{principal.principal});
    CHECK(leaf.child.limit_amount == 100);
    CHECK(leaf.parent.allocated_out == 700);
    CHECK(budget_node_available(leaf.parent) == 300);

    // Replaying the exact grant/allocate commands never applies the amount twice.
    auto replay_grant = require_ok(harness.store->grant_budget(grant_request), "grant replay");
    CHECK(replay_grant.replayed);
    // Replay never repeats the effect. Budget heads are monotonic, so the replay
    // reports the current authoritative head (revision advanced by later commands);
    // the original immutable entry proves which effect the command actually applied.
    CHECK(replay_grant.root.limit_amount == 1000);
    CHECK(replay_grant.root.revision >= 2);
    CHECK(replay_grant.entry.kind == BudgetEntryKind::grant);
    CHECK(replay_grant.entry.limit_delta == 1000);
    auto replay_allocate = require_ok(harness.store->allocate(allocate_request),
                                      "allocate replay");
    CHECK(replay_allocate.replayed);
    CHECK(replay_allocate.child.node_id == allocated.child.node_id);
    CHECK(replay_allocate.child.limit_amount == 600);
    CHECK(replay_allocate.parent.allocated_out == 700);

    // Nothing may be allocated beyond the parent's still-available limit.
    require_error(harness.store->allocate(harness.allocate_request(
                      ledger.tenant, ledger.owner, 1, root_id, world, 400)),
                  "budget.insufficient_available", "allocate beyond available");
    GetBudgetNodeRequest get_node;
    get_node.tenant = ledger.tenant;
    get_node.unit = kUnit;
    get_node.period_no = 1;
    get_node.node = allocated.child.node_id;
    get_node.actor = ledger.owner;
    auto world_node = require_ok(harness.store->get_node(get_node), "get world node");
    CHECK(world_node.limit_amount == 600);
    CHECK(world_node.allocated_out == 0);
    CHECK(budget_node_available(world_node) == 600);

    ListBudgetNodesRequest list_nodes;
    list_nodes.tenant = ledger.tenant;
    list_nodes.unit = kUnit;
    list_nodes.period_no = 1;
    list_nodes.limit = 16;
    list_nodes.actor = ledger.owner;
    auto nodes = require_ok(harness.store->list_nodes(list_nodes), "list nodes");
    CHECK(nodes.nodes.size() == 3);
    CHECK_FALSE(nodes.truncated);
    list_nodes.kind = BudgetNodeKind::world;
    auto world_nodes = require_ok(harness.store->list_nodes(list_nodes), "list world nodes");
    REQUIRE(world_nodes.nodes.size() == 1);
    CHECK(world_nodes.nodes.front().node_id == allocated.child.node_id);

    ListBudgetEntriesRequest list_entries;
    list_entries.tenant = ledger.tenant;
    list_entries.unit = kUnit;
    list_entries.period_no = 1;
    list_entries.node = root_id;
    list_entries.limit = 32;
    list_entries.actor = ledger.owner;
    auto root_entries = require_ok(harness.store->list_entries(list_entries), "root entries");
    CHECK(root_entries.entries.size() == 4);
    CHECK_FALSE(root_entries.truncated);
    CHECK(root_entries.entries.back().at_ms >= root_entries.entries.front().at_ms);

    auto usage = require_ok(harness.store->usage(harness.usage_request(
                                ledger.tenant, ledger.owner, 1, std::nullopt)),
                            "root usage");
    CHECK(usage.reconciled);
    CHECK(usage.period.period_id == ledger.opened.period.period_id);
    CHECK(usage.node.node_id == root_id);
    CHECK(usage.node.limit_amount == 1000);
    CHECK(usage.node.allocated_out == 700);
    CHECK(usage.entries_scanned == 4);
    const auto* allocate_total = find_total(usage, BudgetEntryKind::allocate);
    REQUIRE(allocate_total != nullptr);
    CHECK(allocate_total->count == 3);
    CHECK(allocate_total->amount == 700);
}

TEST_CASE("F4 budget PostgreSQL reclaims only unused child limit",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;
    fund(harness, ledger, 1000);
    auto world = world_ref(harness);
    auto allocated = require_ok(harness.store->allocate(harness.allocate_request(
                                    ledger.tenant, ledger.owner, 1, root_id, world, 500)),
                                "allocate 500");
    const BudgetNodeId world_id = allocated.child.node_id;

    // Consume 20 of the child: reclaimable is limit - consumed - reserved = 480.
    auto reserved = require_ok(harness.store->reserve(harness.reserve_request(
                                   ledger.tenant, ledger.owner, 1, world_id, 120)),
                               "reserve 120");
    require_ok(harness.store->settle(harness.settle_request(
                   ledger.tenant, ledger.owner, 1, reserved.reservation.reservation_id, 20)),
               "settle 20");
    GetBudgetNodeRequest get_node;
    get_node.tenant = ledger.tenant;
    get_node.unit = kUnit;
    get_node.period_no = 1;
    get_node.node = world_id;
    get_node.actor = ledger.owner;
    auto consumed_child = require_ok(harness.store->get_node(get_node), "child after settle");
    CHECK(consumed_child.limit_amount == 500);
    CHECK(consumed_child.consumed == 20);
    CHECK(consumed_child.reserved == 0);
    CHECK(require_ok(harness.store->usage(harness.usage_request(
                         ledger.tenant, ledger.owner, 1, world_id)), "child usage").reconciled);

    require_error(harness.store->reclaim(harness.reclaim_request(
                      ledger.tenant, ledger.owner, 1, world_id, 481)),
                  "budget.insufficient_available", "reclaim beyond reclaimable");
    auto reclaimed = require_ok(harness.store->reclaim(harness.reclaim_request(
                                    ledger.tenant, ledger.owner, 1, world_id, 480)),
                                "reclaim 480");
    CHECK_FALSE(reclaimed.replayed);
    CHECK(reclaimed.child.node_id == world_id);
    CHECK(reclaimed.child.limit_amount == 20);
    CHECK(reclaimed.child.consumed == 20);
    CHECK(reclaimed.parent.node_id == root_id);
    CHECK(reclaimed.parent.allocated_out == 20);
    CHECK(reclaimed.parent.limit_amount == 1000);
    CHECK(budget_node_available(reclaimed.child) == 0);
    REQUIRE(reclaimed.entries.size() == 2);
    const auto* child_entry = find_entry(reclaimed.entries, world_id);
    const auto* parent_entry = find_entry(reclaimed.entries, root_id);
    REQUIRE(child_entry != nullptr);
    REQUIRE(parent_entry != nullptr);
    CHECK(child_entry->kind == BudgetEntryKind::reclaim);
    CHECK(child_entry->limit_delta == -480);
    CHECK(child_entry->amount == 480);
    CHECK(child_entry->limit_after == 20);
    CHECK(parent_entry->kind == BudgetEntryKind::reclaim);
    CHECK(parent_entry->allocated_out_delta == -480);
    CHECK(parent_entry->allocated_after == 20);

    // The root itself cannot be reclaimed.
    require_error(harness.store->reclaim(harness.reclaim_request(
                      ledger.tenant, ledger.owner, 1, root_id, 10)),
                  "budget.invalid_reclaim", "reclaim root");
    // Zero/negative reclaim amounts are rejected by the frozen domain validation.
    require_error(harness.store->reclaim(harness.reclaim_request(
                      ledger.tenant, ledger.owner, 1, world_id, 0)),
                  "budget.invalid_amount", "reclaim zero");

    // An in-flight reservation never becomes reclaimable.
    auto second = principal_ref(harness);
    auto second_allocated = require_ok(
        harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                         root_id, second, 300)),
        "allocate second leaf");
    const BudgetNodeId second_id = second_allocated.child.node_id;
    require_ok(harness.store->reserve(harness.reserve_request(ledger.tenant, ledger.owner, 1,
                                                              second_id, 100)),
               "reserve on second leaf");
    require_error(harness.store->reclaim(harness.reclaim_request(
                      ledger.tenant, ledger.owner, 1, second_id, 201)),
                  "budget.insufficient_available", "reclaim reserved part");
    auto second_reclaim = require_ok(harness.store->reclaim(harness.reclaim_request(
                                         ledger.tenant, ledger.owner, 1, second_id, 200)),
                                     "reclaim unused second leaf");
    CHECK(second_reclaim.child.limit_amount == 100);
    CHECK(second_reclaim.child.reserved == 100);
    CHECK(second_reclaim.child.consumed == 0);
    CHECK(budget_node_available(second_reclaim.child) == 0);
    CHECK(second_reclaim.parent.allocated_out == 120);

    // Conservation: parent.allocated_out == sum of child limits (20 + 100).
    auto root_view = require_ok(harness.store->get_node(
        GetBudgetNodeRequest{ledger.tenant, kUnit, 1, root_id, ledger.owner}), "root view");
    CHECK(root_view.allocated_out == 120);
    CHECK(root_view.limit_amount == 1000);
    CHECK(root_view.consumed == 0);
    CHECK(budget_node_available(root_view) == 880);
    auto root_usage = require_ok(harness.store->usage(harness.usage_request(
                                     ledger.tenant, ledger.owner, 1, std::nullopt)),
                                 "root usage after reclaim");
    CHECK(root_usage.reconciled);
    const auto* reclaim_total = find_total(root_usage, BudgetEntryKind::reclaim);
    REQUIRE(reclaim_total != nullptr);
    CHECK(reclaim_total->count == 2);
    CHECK(reclaim_total->amount == 680);
}

TEST_CASE("F4 budget PostgreSQL downgrades only available root limit",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;
    fund(harness, ledger, 1000);

    // A committed reservation partitions the root: limit - allocated - consumed - reserved.
    auto reserved = require_ok(harness.store->reserve(harness.reserve_request(
                                   ledger.tenant, ledger.owner, 1, root_id, 100)),
                               "reserve 100 on root");
    CHECK(reserved.node.limit_amount == 1000);
    CHECK(reserved.node.reserved == 100);
    CHECK(budget_node_available(reserved.node) == 900);

    require_error(harness.store->downgrade_budget(harness.downgrade_request(
                      ledger.tenant, ledger.owner, 1, 901)),
                  "budget.insufficient_available", "downgrade beyond available");

    auto downgrade_request = harness.downgrade_request(ledger.tenant, ledger.owner, 1, 900);
    auto downgraded = require_ok(harness.store->downgrade_budget(downgrade_request), "downgrade 900");
    CHECK_FALSE(downgraded.replayed);
    CHECK(downgraded.root.node_id == root_id);
    CHECK(downgraded.root.limit_amount == 100);
    CHECK(downgraded.root.allocated_out == 0);
    CHECK(downgraded.root.consumed == 0);
    CHECK(downgraded.root.reserved == 100);
    CHECK(budget_node_available(downgraded.root) == 0);
    CHECK(downgraded.entry.kind == BudgetEntryKind::downgrade);
    CHECK(downgraded.entry.amount == 900);
    CHECK(downgraded.entry.limit_delta == -900);
    CHECK(downgraded.entry.limit_after == 100);
    CHECK(downgraded.entry.reserved_after == 100);

    // Downgrading the root never resets consumed/reserved accounting.
    auto settled = require_ok(harness.store->settle(harness.settle_request(
                                  ledger.tenant, ledger.owner, 1,
                                  reserved.reservation.reservation_id, 60)),
                              "settle 60");
    CHECK(settled.node.limit_amount == 100);
    CHECK(settled.node.consumed == 60);
    CHECK(settled.node.reserved == 0);
    CHECK(budget_node_available(settled.node) == 40);

    auto second_downgrade_request =
        harness.downgrade_request(ledger.tenant, ledger.owner, 1, 40);
    auto second = require_ok(harness.store->downgrade_budget(second_downgrade_request),
                             "downgrade 40 remaining");
    CHECK(second.root.limit_amount == 60);
    CHECK(second.root.consumed == 60);
    CHECK(second.root.reserved == 0);
    CHECK(budget_node_available(second.root) == 0);
    require_error(harness.store->downgrade_budget(harness.downgrade_request(
                      ledger.tenant, ledger.owner, 1, 1)),
                  "budget.insufficient_available", "downgrade consumed limit");

    // Same command + same digest replays; the limit is not reduced twice.
    auto replayed = require_ok(harness.store->downgrade_budget(second_downgrade_request),
                               "downgrade replay");
    CHECK(replayed.replayed);
    CHECK(replayed.root.limit_amount == 60);
    CHECK(replayed.root.consumed == 60);

    require_error(harness.store->downgrade_budget(harness.downgrade_request(
                      ledger.tenant, ledger.owner, 1, 0)),
                  "budget.invalid_amount", "zero downgrade");

    GetBudgetPeriodRequest get_period;
    get_period.tenant = ledger.tenant;
    get_period.unit = kUnit;
    get_period.period_no = 1;
    get_period.actor = ledger.owner;
    auto period = require_ok(harness.store->get_period(get_period), "period after downgrades");
    CHECK(period.revision == 1);
    CHECK(period.state == BudgetPeriodState::open);

    auto usage = require_ok(harness.store->usage(harness.usage_request(
                                ledger.tenant, ledger.owner, 1, std::nullopt)),
                            "usage after downgrade");
    CHECK(usage.reconciled);
    CHECK(usage.node.limit_amount == 60);
    CHECK(usage.node.consumed == 60);
    const auto* downgrade_total = find_total(usage, BudgetEntryKind::downgrade);
    REQUIRE(downgrade_total != nullptr);
    CHECK(downgrade_total->count == 2);
    CHECK(downgrade_total->amount == 940);
    const auto* settle_total = find_total(usage, BudgetEntryKind::settle);
    REQUIRE(settle_total != nullptr);
    CHECK(settle_total->count == 1);
    CHECK(settle_total->amount == 60);
}

TEST_CASE("F4 budget PostgreSQL settles and releases each reservation exactly once",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;
    fund(harness, ledger, 500);

    auto reserve_request = harness.reserve_request(ledger.tenant, ledger.owner, 1, root_id,
                                                   200, harness.now + 3600000);
    auto reserved = require_ok(harness.store->reserve(reserve_request), "reserve 200");
    CHECK_FALSE(reserved.replayed);
    CHECK(reserved.reservation.reservation_id ==
          budget_reservation_id_for(reserve_request.identity.key));
    CHECK(reserved.reservation.state == BudgetReservationState::reserved);
    CHECK(reserved.reservation.amount == 200);
    CHECK_FALSE(reserved.reservation.settled_amount.has_value());
    CHECK(reserved.reservation.expires_at_ms == std::optional<std::int64_t>{harness.now + 3600000});
    CHECK(reserved.reservation.command == reserve_request.identity.key.command);
    CHECK(reserved.node.reserved == 200);
    CHECK(budget_node_available(reserved.node) == 300);
    CHECK(reserved.entry.kind == BudgetEntryKind::reserve);
    CHECK(reserved.entry.amount == 200);
    CHECK(reserved.entry.reserved_delta == 200);
    CHECK(reserved.entry.reserved_after == 200);

    auto replay_reserve = require_ok(harness.store->reserve(reserve_request), "reserve replay");
    CHECK(replay_reserve.replayed);
    CHECK(replay_reserve.reservation.reservation_id ==
          reserved.reservation.reservation_id);
    CHECK(replay_reserve.node.reserved == 200);

    // A different digest under the same command id is an identity conflict.
    auto conflicting = reserve_request;
    conflicting.amount = 201;
    conflicting.digest = digest_reserve_budget(conflicting).value();
    require_error(harness.store->reserve(conflicting), "budget.identity_conflict",
                  "reserve identity conflict");

    // Settle less than reserved: the unused difference returns to available.
    auto settle_request = harness.settle_request(ledger.tenant, ledger.owner, 1,
                                                 reserved.reservation.reservation_id, 150);
    auto settled = require_ok(harness.store->settle(settle_request), "settle 150/200");
    CHECK_FALSE(settled.replayed);
    CHECK(settled.reservation.state == BudgetReservationState::settled);
    CHECK(settled.reservation.settled_amount == std::optional<std::int64_t>{150});
    CHECK(settled.node.reserved == 0);
    CHECK(settled.node.consumed == 150);
    CHECK(settled.node.limit_amount == 500);
    CHECK(budget_node_available(settled.node) == 350);
    CHECK(settled.entry.kind == BudgetEntryKind::settle);
    CHECK(settled.entry.amount == 150);
    CHECK(settled.entry.reserved_delta == -200);
    CHECK(settled.entry.consumed_delta == 150);
    CHECK(settled.entry.consumed_after == 150);
    CHECK(settled.entry.reserved_after == 0);
    auto replay_settle = require_ok(harness.store->settle(settle_request), "settle replay");
    CHECK(replay_settle.replayed);
    CHECK(replay_settle.reservation.settled_amount == std::optional<std::int64_t>{150});
    CHECK(replay_settle.node.consumed == 150);
    require_error(harness.store->settle(harness.settle_request(
                      ledger.tenant, ledger.owner, 1,
                      reserved.reservation.reservation_id, 10)),
                  "budget.reservation_conflict", "settle finalized reservation");

    // Release returns the whole reservation and keeps consumption untouched.
    auto release_reserve = harness.reserve_request(ledger.tenant, ledger.owner, 1, root_id,
                                                    100);
    auto second = require_ok(harness.store->reserve(release_reserve), "reserve 100");
    auto release_request = harness.release_request(ledger.tenant, ledger.owner, 1,
                                                    second.reservation.reservation_id);
    auto released = require_ok(harness.store->release(release_request), "release 100");
    CHECK_FALSE(released.replayed);
    CHECK(released.reservation.state == BudgetReservationState::released);
    CHECK_FALSE(released.reservation.settled_amount.has_value());
    CHECK(released.node.reserved == 0);
    CHECK(released.node.consumed == 150);
    CHECK(budget_node_available(released.node) == 350);
    CHECK(released.entry.kind == BudgetEntryKind::release);
    CHECK(released.entry.amount == 100);
    CHECK(released.entry.reserved_delta == -100);
    auto replay_release = require_ok(harness.store->release(release_request), "release replay");
    CHECK(replay_release.replayed);
    CHECK(replay_release.reservation.state == BudgetReservationState::released);
    require_error(harness.store->release(harness.release_request(
                      ledger.tenant, ledger.owner, 1,
                      second.reservation.reservation_id)),
                  "budget.reservation_conflict", "release finalized reservation");

    // Settlement may never exceed the reserved amount.
    auto third = require_ok(harness.store->reserve(harness.reserve_request(
                                ledger.tenant, ledger.owner, 1, root_id, 50)),
                            "reserve 50");
    require_budget_error(harness.store->settle(harness.settle_request(
                             ledger.tenant, ledger.owner, 1,
                             third.reservation.reservation_id, 51)),
                         "settle above reserved");
    require_error(harness.store->settle(harness.settle_request(
                      ledger.tenant, ledger.owner, 1,
                      third.reservation.reservation_id, -1)),
                  "budget.invalid_amount", "negative settlement");
    require_ok(harness.store->release(harness.release_request(
                   ledger.tenant, ledger.owner, 1, third.reservation.reservation_id)),
               "release rest of reservation");

    require_error(harness.store->reserve(harness.reserve_request(
                      ledger.tenant, ledger.owner, 1, root_id, 0)),
                  "budget.invalid_amount", "zero reserve");
    require_budget_error(harness.store->reserve(harness.reserve_request(
                             ledger.tenant, ledger.owner, 1, harness.new_id<BudgetNodeId>(), 10)),
                         "reserve unknown node");
    require_budget_error(harness.store->reserve(harness.reserve_request(
                             ledger.tenant, ledger.owner, 1, root_id, 10, harness.now - 1)),
                         "reserve expired expiry");

    auto usage = require_ok(harness.store->usage(harness.usage_request(
                                ledger.tenant, ledger.owner, 1, std::nullopt)),
                            "usage after reservations");
    CHECK(usage.reconciled);
    CHECK(usage.node.reserved == 0);
    CHECK(usage.node.consumed == 150);
    CHECK(usage.node.limit_amount == 500);
    CHECK(budget_node_available(usage.node) == 350);
    // grant + 3 reserves + settle + 2 releases = 7 journal rows.
    CHECK(usage.entries_scanned == 7);
    const auto* reserve_total = find_total(usage, BudgetEntryKind::reserve);
    REQUIRE(reserve_total != nullptr);
    CHECK(reserve_total->count == 3);
    CHECK(reserve_total->amount == 350);
    const auto* release_total = find_total(usage, BudgetEntryKind::release);
    REQUIRE(release_total != nullptr);
    CHECK(release_total->count == 2);
    CHECK(release_total->amount == 150);
}

TEST_CASE("F4 budget PostgreSQL expires due lease reservations once and audits due scan",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;
    fund(harness, ledger, 500);
    const auto stranger = harness.new_id<PrincipalId>();

    // Manual reservations keep informational expiry and can never be expired.
    auto manual = require_ok(harness.store->reserve(harness.reserve_request(
                                 ledger.tenant, ledger.owner, 1, root_id, 100,
                                 harness.now + 3600000)),
                             "reserve manual");
    CHECK(manual.reservation.expiry_policy == BudgetExpiryPolicy::manual);
    require_error(harness.store->expire(harness.expire_request(
                      ledger.tenant, ledger.owner, 1,
                      manual.reservation.reservation_id)),
                  "budget.reservation_not_expirable", "manual reservation is not expirable");

    // A lease before its deadline is not due, and unauthorized actors cannot expire it.
    auto early_lease_req = harness.reserve_request(
        ledger.tenant, ledger.owner, 1, root_id, 50, harness.now + 60000,
        BudgetExpiryPolicy::lease);
    auto early = require_ok(harness.store->reserve(early_lease_req), "reserve early lease");
    CHECK(early.reservation.expiry_policy == BudgetExpiryPolicy::lease);
    require_error(harness.store->expire(harness.expire_request(
                      ledger.tenant, ledger.owner, 1, early.reservation.reservation_id)),
                  "budget.reservation_not_due", "future lease is not due");
    require_error(harness.store->expire(harness.expire_request(
                      ledger.tenant, stranger, 1, early.reservation.reservation_id)),
                  "budget.permission_denied", "stranger cannot expire leases");
    require_error(harness.store->list_due_reservations(
                      harness.due_request(ledger.tenant, stranger)),
                  "budget.permission_denied", "stranger cannot scan due leases");

    // A lease reaching its deadline expires exactly once and releases reserved quota.
    auto due_req = harness.reserve_request(
        ledger.tenant, ledger.owner, 1, root_id, 150, harness.now + 500,
        BudgetExpiryPolicy::lease);
    auto due = require_ok(harness.store->reserve(due_req), "reserve due lease");
    std::this_thread::sleep_for(std::chrono::milliseconds(650));
    auto due_page = require_ok(
        harness.store->list_due_reservations(harness.due_request(ledger.tenant, ledger.owner)),
        "list due leases");
    REQUIRE(due_page.reservations.size() >= 1);
    CHECK(due_page.reservations.front().reservation_id == due.reservation.reservation_id);
    CHECK(due_page.reservations.front().expires_at_ms.has_value());

    auto expire_request = harness.expire_request(ledger.tenant, ledger.owner, 1,
                                                 due.reservation.reservation_id);
    auto expired = require_ok(harness.store->expire(expire_request), "expire due lease");
    CHECK_FALSE(expired.replayed);
    CHECK(expired.reservation.state == BudgetReservationState::expired);
    CHECK_FALSE(expired.reservation.settled_amount.has_value());
    CHECK(expired.reservation.reservation_id == due.reservation.reservation_id);
    CHECK(expired.node.reserved == 150);
    CHECK(expired.node.consumed == 0);
    CHECK(budget_node_available(expired.node) == 350);
    CHECK(expired.entry.kind == BudgetEntryKind::expire);
    CHECK(expired.entry.amount == 150);
    CHECK(expired.entry.reserved_delta == -150);
    CHECK(expired.entry.reserved_after == 150);

    auto replayed = require_ok(harness.store->expire(expire_request), "expire replay");
    CHECK(replayed.replayed);
    CHECK(replayed.reservation.state == BudgetReservationState::expired);
    CHECK(replayed.entry.entry_id == expired.entry.entry_id);
    require_error(harness.store->expire(harness.expire_request(
                      ledger.tenant, ledger.owner, 1, due.reservation.reservation_id)),
                  "budget.reservation_conflict", "second expiry conflicts");
    require_error(harness.store->release(harness.release_request(
                      ledger.tenant, ledger.owner, 1, due.reservation.reservation_id)),
                  "budget.reservation_conflict", "expired reservation cannot be released");
    require_error(harness.store->settle(harness.settle_request(
                      ledger.tenant, ledger.owner, 1, due.reservation.reservation_id, 10)),
                  "budget.reservation_conflict", "expired reservation cannot be settled");

    // Usage/journal reconcile after the immutable expire entry.
    auto usage = require_ok(harness.store->usage(harness.usage_request(
                                ledger.tenant, ledger.owner, 1, std::nullopt)),
                            "usage after expiry");
    CHECK(usage.reconciled);
    CHECK(usage.node.reserved == 150);
    const auto* expire_total = find_total(usage, BudgetEntryKind::expire);
    REQUIRE(expire_total != nullptr);
    CHECK(expire_total->count == 1);
    CHECK(expire_total->amount == 150);

    // Closing still allows expiry of due leases, and expired rows stay frozen.
    auto closing_req = harness.reserve_request(
        ledger.tenant, ledger.owner, 1, root_id, 25,
        world_pg::wall_now(fixture->conn) + 500,
        BudgetExpiryPolicy::lease);
    auto closing_lease = require_ok(harness.store->reserve(closing_req), "reserve closing lease");
    require_ok(harness.store->begin_close_period(
                   harness.begin_close_request(ledger.tenant, ledger.owner, 1)),
               "begin close");
    std::this_thread::sleep_for(std::chrono::milliseconds(650));
    require_ok(harness.store->expire(harness.expire_request(
                   ledger.tenant, ledger.owner, 1,
                   closing_lease.reservation.reservation_id)),
               "expire while closing");

    // Direct SQL cannot rewrite lease policy or delete/finalize already-final rows.
    world_pg::Args reservation_args;
    reservation_args.id(closing_lease.reservation.reservation_id);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.budget_reservations SET expiry_policy = 'manual' "
        "WHERE reservation_id = $1",
        reservation_args, "budget.reservation_immutable");
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.budget_reservations SET state = 'released' "
        "WHERE reservation_id = $1",
        reservation_args, "budget.reservation_final");
    world_pg::expect_sql_error(fixture->conn,
        "DELETE FROM oly_cell.budget_reservations WHERE reservation_id = $1",
        reservation_args, "budget.reservation_immutable");
}

TEST_CASE("F4 budget PostgreSQL serializes concurrent reservations below the limit",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;
    fund(harness, ledger, 100);

    auto store_a = BudgetHarness::open_store(fixture->dsn, 1);
    auto store_b = BudgetHarness::open_store(fixture->dsn, 1);
    auto request_a = harness.reserve_request(ledger.tenant, ledger.owner, 1, root_id, 60);
    auto request_b = harness.reserve_request(ledger.tenant, ledger.owner, 1, root_id, 60);

    // Wave 1: two real connections race for 100 units; exactly one 60-unit reservation wins.
    std::optional<Result<BudgetReservationResult>> outcome_a;
    std::optional<Result<BudgetReservationResult>> outcome_b;
    {
        std::barrier gate{2};
        std::thread first([&]() {
            gate.arrive_and_wait();
            outcome_a.emplace(store_a->reserve(request_a));
        });
        std::thread second([&]() {
            gate.arrive_and_wait();
            outcome_b.emplace(store_b->reserve(request_b));
        });
        first.join();
        second.join();
    }
    REQUIRE(outcome_a.has_value());
    REQUIRE(outcome_b.has_value());
    const bool first_ok = static_cast<bool>(*outcome_a);
    const bool second_ok = static_cast<bool>(*outcome_b);
    CHECK_FALSE((first_ok && second_ok));
    CHECK(first_ok != second_ok);
    const auto& failure = first_ok ? *outcome_b : *outcome_a;
    REQUIRE_FALSE(failure);
    CHECK(failure.error().code == "budget.insufficient_available");
    const auto& winner = first_ok ? **outcome_a : **outcome_b;
    CHECK(winner.node.reserved == 60);
    CHECK(winner.node.consumed == 0);
    CHECK(winner.reservation.amount == 60);

    GetBudgetNodeRequest get_node;
    get_node.tenant = ledger.tenant;
    get_node.unit = kUnit;
    get_node.period_no = 1;
    get_node.node = root_id;
    get_node.actor = ledger.owner;
    auto node = require_ok(harness.store->get_node(get_node), "node after race");
    CHECK(node.reserved == 60);
    CHECK(budget_node_available(node) == 40);
    ListBudgetEntriesRequest list_entries;
    list_entries.tenant = ledger.tenant;
    list_entries.unit = kUnit;
    list_entries.period_no = 1;
    list_entries.limit = 32;
    list_entries.actor = ledger.owner;
    auto entries = require_ok(harness.store->list_entries(list_entries), "entries after race");
    CHECK(entries.entries.size() == 2);

    // Settlement turns exactly the actual amount into consumed; the rest is available again.
    auto settled = require_ok(harness.store->settle(harness.settle_request(
                                  ledger.tenant, ledger.owner, 1,
                                  winner.reservation.reservation_id, 40)),
                              "settle race winner");
    CHECK(settled.node.reserved == 0);
    CHECK(settled.node.consumed == 40);
    CHECK(budget_node_available(settled.node) == 60);

    // Wave 2: two 60-unit claims against exactly 60 available: still one winner.
    auto request_c = harness.reserve_request(ledger.tenant, ledger.owner, 1, root_id, 60);
    auto request_d = harness.reserve_request(ledger.tenant, ledger.owner, 1, root_id, 60);
    std::optional<Result<BudgetReservationResult>> outcome_c;
    std::optional<Result<BudgetReservationResult>> outcome_d;
    {
        std::barrier gate{2};
        std::thread third([&]() {
            gate.arrive_and_wait();
            outcome_c.emplace(store_a->reserve(request_c));
        });
        std::thread fourth([&]() {
            gate.arrive_and_wait();
            outcome_d.emplace(store_b->reserve(request_d));
        });
        third.join();
        fourth.join();
    }
    REQUIRE(outcome_c.has_value());
    REQUIRE(outcome_d.has_value());
    const bool third_ok = static_cast<bool>(*outcome_c);
    const bool fourth_ok = static_cast<bool>(*outcome_d);
    CHECK(third_ok != fourth_ok);
    CHECK((third_ok || fourth_ok));
    const auto& wave_two_node = require_ok(harness.store->get_node(get_node), "node after wave 2");
    CHECK(wave_two_node.reserved == 60);
    CHECK(wave_two_node.consumed == 40);
    CHECK(budget_node_available(wave_two_node) == 0);
    const auto& wave_two_winner = third_ok ? **outcome_c : **outcome_d;
    auto released = require_ok(harness.store->release(harness.release_request(
                                   ledger.tenant, ledger.owner, 1,
                                   wave_two_winner.reservation.reservation_id)),
                               "release wave 2 winner");
    CHECK(released.node.reserved == 0);
    CHECK(budget_node_available(released.node) == 60);

    auto usage = require_ok(harness.store->usage(harness.usage_request(
                                ledger.tenant, ledger.owner, 1, std::nullopt)),
                            "usage after concurrency");
    CHECK(usage.reconciled);
    CHECK(usage.node.limit_amount == 100);
    CHECK(usage.node.consumed == 40);
    CHECK(usage.node.reserved == 0);
}

TEST_CASE("F4 budget PostgreSQL closes a period, refuses in-flight reservations and carries "
          "the root remainder",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    // A close without begin_close is not a legal state transition.
    {
        const auto standalone = open_ledger(harness);
        fund(harness, standalone, 100);
        require_error(harness.store->close_period(harness.close_request(
                          standalone.tenant, standalone.owner, 1)),
                      "budget.period_state_conflict", "close from open");
    }

    // Period 1 carries its unallocated/unused root remainder into period 2.
    const auto ledger = open_ledger(harness, 1, BudgetCarryoverPolicy::carry);
    const auto next_opened = require_ok(
        harness.store->open_period(harness.open_request(ledger.tenant, ledger.owner, 2)),
        "open next period");
    const BudgetNodeId root_one = ledger.opened.root.node_id;
    const BudgetNodeId root_two = next_opened.root.node_id;
    fund(harness, ledger, 1000);
    auto world = world_ref(harness);
    auto allocated = require_ok(harness.store->allocate(harness.allocate_request(
                                    ledger.tenant, ledger.owner, 1, root_one, world, 300)),
                                "allocate period 1");
    const BudgetNodeId world_id = allocated.child.node_id;
    auto reserved = require_ok(harness.store->reserve(harness.reserve_request(
                                   ledger.tenant, ledger.owner, 1, world_id, 100)),
                               "reserve before close");

    auto begin_close_request =
        harness.begin_close_request(ledger.tenant, ledger.owner, 1);
    auto closing = require_ok(harness.store->begin_close_period(begin_close_request),
                              "begin close");
    CHECK_FALSE(closing.replayed);
    CHECK(closing.period.state == BudgetPeriodState::closing);
    CHECK(closing.period.revision == 2);
    auto replay_closing = require_ok(harness.store->begin_close_period(begin_close_request),
                                     "begin close replay");
    CHECK(replay_closing.replayed);
    CHECK(replay_closing.period.state == BudgetPeriodState::closing);

    // closing stops new reservations but still allows settle/release.
    require_error(harness.store->reserve(harness.reserve_request(
                      ledger.tenant, ledger.owner, 1, world_id, 10)),
                  "budget.period_state_conflict", "reserve on closing period");
    auto close_request = harness.close_request(ledger.tenant, ledger.owner, 1);
    require_error(harness.store->close_period(close_request),
                  "budget.reservations_outstanding", "close with in-flight reservation");
    auto settled = require_ok(harness.store->settle(harness.settle_request(
                                  ledger.tenant, ledger.owner, 1,
                                  reserved.reservation.reservation_id, 30)),
                              "settle before close");
    CHECK(settled.node.consumed == 30);
    CHECK(settled.node.reserved == 0);

    auto closed = require_ok(harness.store->close_period(close_request), "close period 1");
    CHECK_FALSE(closed.replayed);
    CHECK(closed.period.state == BudgetPeriodState::closed);
    CHECK(closed.period.closed_at_ms.has_value());
    CHECK(closed.period.revision == 3);
    CHECK(closed.period.carry_in_amount == 0);

    // The root keeps only the already-allocated 300; the 700 remainder moved to period 2.
    GetBudgetNodeRequest get_node;
    get_node.tenant = ledger.tenant;
    get_node.unit = kUnit;
    get_node.period_no = 1;
    get_node.node = root_one;
    get_node.actor = ledger.owner;
    auto root_one_view = require_ok(harness.store->get_node(get_node), "root one after close");
    CHECK(root_one_view.limit_amount == 300);
    CHECK(root_one_view.allocated_out == 300);
    CHECK(root_one_view.consumed == 0);
    CHECK(root_one_view.reserved == 0);
    CHECK(budget_node_available(root_one_view) == 0);
    CHECK(root_one_view.revision == 4);

    get_node.period_no = 2;
    get_node.node = root_two;
    auto root_two_view = require_ok(harness.store->get_node(get_node), "next root after close");
    CHECK(root_two_view.limit_amount == 700);
    CHECK(root_two_view.allocated_out == 0);
    CHECK(root_two_view.revision == 2);
    CHECK(budget_node_available(root_two_view) == 700);

    GetBudgetPeriodRequest get_period;
    get_period.tenant = ledger.tenant;
    get_period.unit = kUnit;
    get_period.period_no = 1;
    get_period.actor = ledger.owner;
    CHECK(require_ok(harness.store->get_period(get_period), "closed period").state ==
          BudgetPeriodState::closed);
    get_period.period_no = 2;
    auto next_period = require_ok(harness.store->get_period(get_period), "next period");
    CHECK(next_period.state == BudgetPeriodState::open);
    CHECK(next_period.carry_in_amount == 700);
    CHECK(next_period.revision == 2);

    // Immutable carry_out (old root) and carry_in (new root) entries, one each.
    ListBudgetEntriesRequest list_entries;
    list_entries.tenant = ledger.tenant;
    list_entries.unit = kUnit;
    list_entries.period_no = 1;
    list_entries.node = root_one;
    list_entries.limit = 32;
    list_entries.actor = ledger.owner;
    auto period_one_entries =
        require_ok(harness.store->list_entries(list_entries), "period 1 root entries");
    REQUIRE(period_one_entries.entries.size() == 3);
    const auto* carry_out = find_entry_kind(period_one_entries.entries,
                                            BudgetEntryKind::carry_out);
    REQUIRE(carry_out != nullptr);
    CHECK(carry_out->node_id == root_one);
    CHECK(carry_out->amount == 700);
    CHECK(carry_out->limit_delta == -700);
    CHECK(carry_out->limit_after == 300);
    list_entries.period_no = 2;
    list_entries.node = root_two;
    auto period_two_entries =
        require_ok(harness.store->list_entries(list_entries), "period 2 root entries");
    REQUIRE(period_two_entries.entries.size() == 1);
    const auto* carry_in = find_entry_kind(period_two_entries.entries,
                                           BudgetEntryKind::carry_in);
    REQUIRE(carry_in != nullptr);
    CHECK(carry_in->node_id == root_two);
    CHECK(carry_in->amount == 700);
    CHECK(carry_in->limit_delta == 700);
    CHECK(carry_in->limit_after == 700);

    // Replay and post-close refusal are deterministic.
    auto replay_close = require_ok(harness.store->close_period(close_request), "close replay");
    CHECK(replay_close.replayed);
    CHECK(replay_close.period.state == BudgetPeriodState::closed);
    CHECK(replay_close.period.carry_in_amount == 0);
    require_error(harness.store->reserve(harness.reserve_request(
                      ledger.tenant, ledger.owner, 1, world_id, 10)),
                  "budget.period_state_conflict", "reserve on closed period");
    // A finalized reservation is refused either by the closed period state or by the
    // one-shot reservation state; both are stable budget.* codes.
    auto settle_after_close = harness.store->settle(harness.settle_request(
        ledger.tenant, ledger.owner, 1, reserved.reservation.reservation_id, 10));
    REQUIRE_FALSE(settle_after_close);
    CHECK((settle_after_close.error().code == "budget.reservation_conflict" ||
           settle_after_close.error().code == "budget.period_state_conflict"));
    CHECK(require_ok(harness.store->usage(harness.usage_request(
                         ledger.tenant, ledger.owner, 1, root_one)), "usage period 1")
              .reconciled);
    CHECK(require_ok(harness.store->usage(harness.usage_request(
                         ledger.tenant, ledger.owner, 2, root_two)), "usage period 2")
              .reconciled);

    // carryover_policy=none keeps the closed remainder in place and needs no next period.
    {
        const auto none_ledger = open_ledger(harness, 1, BudgetCarryoverPolicy::none);
        fund(harness, none_ledger, 100);
        require_ok(harness.store->begin_close_period(harness.begin_close_request(
                       none_ledger.tenant, none_ledger.owner, 1)),
                   "none begin close");
        auto none_closed = require_ok(harness.store->close_period(harness.close_request(
                                          none_ledger.tenant, none_ledger.owner, 1)),
                                      "none close");
        CHECK(none_closed.period.state == BudgetPeriodState::closed);
        CHECK(none_closed.period.carry_in_amount == 0);
        GetBudgetNodeRequest none_root;
        none_root.tenant = none_ledger.tenant;
        none_root.unit = kUnit;
        none_root.period_no = 1;
        none_root.node = none_ledger.opened.root.node_id;
        none_root.actor = none_ledger.owner;
        auto none_root_view =
            require_ok(harness.store->get_node(none_root), "none root after close");
        CHECK(none_root_view.limit_amount == 100);
        CHECK(none_root_view.revision == 2);
    }

    // carryover_policy=carry requires an existing open successor period.
    {
        const auto missing = open_ledger(harness, 1, BudgetCarryoverPolicy::carry);
        fund(harness, missing, 500);
        require_ok(harness.store->begin_close_period(harness.begin_close_request(
                       missing.tenant, missing.owner, 1)),
                   "missing next begin close");
        require_error(harness.store->close_period(harness.close_request(
                          missing.tenant, missing.owner, 1)),
                      "budget.next_period_missing", "carry without next period");
    }
    {
        const auto not_open = open_ledger(harness, 1, BudgetCarryoverPolicy::carry);
        require_ok(harness.store->open_period(harness.open_request(
                       not_open.tenant, not_open.owner, 2)),
                   "not-open successor");
        fund(harness, not_open, 500);
        require_ok(harness.store->begin_close_period(harness.begin_close_request(
                       not_open.tenant, not_open.owner, 2)),
                   "begin close successor");
        require_ok(harness.store->begin_close_period(harness.begin_close_request(
                       not_open.tenant, not_open.owner, 1)),
                   "begin close predecessor");
        require_error(harness.store->close_period(harness.close_request(
                          not_open.tenant, not_open.owner, 1)),
                      "budget.next_period_missing", "carry into non-open next period");
    }
}

TEST_CASE("F4 budget PostgreSQL governs role revisions, delegation and revocation",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;
    fund(harness, ledger, 1000);
    const auto a2 = harness.new_id<PrincipalId>();
    const auto a3 = harness.new_id<PrincipalId>();
    const auto a4 = harness.new_id<PrincipalId>();
    const auto a5 = harness.new_id<PrincipalId>();

    // Role policy revisions are append-only: 1 then 2 for the same role name.
    auto publish_request = harness.publish_role_request(
        ledger.tenant, ledger.owner, "spender", budget_perm_read | budget_perm_spend, 3);
    auto role_one = require_ok(harness.store->publish_role(publish_request), "publish role 1");
    CHECK_FALSE(role_one.replayed);
    CHECK(role_one.role.role_name == "spender");
    CHECK(role_one.role.revision == 1);
    CHECK(role_one.role.permissions == (budget_perm_read | budget_perm_spend));
    CHECK(role_one.role.max_delegation_depth == 3);
    auto replay_role = require_ok(harness.store->publish_role(publish_request),
                                  "publish role replay");
    CHECK(replay_role.replayed);
    CHECK(replay_role.role.revision == 1);
    auto conflicting_role = publish_request;
    conflicting_role.permissions = budget_all_permissions;
    conflicting_role.digest = digest_publish_budget_role(conflicting_role).value();
    require_error(harness.store->publish_role(conflicting_role),
                  "budget.identity_conflict", "role identity conflict");
    auto role_two = require_ok(
        harness.store->publish_role(harness.publish_role_request(
            ledger.tenant, ledger.owner, "spender", budget_perm_read | budget_perm_spend, 3)),
        "publish role 2");
    CHECK(role_two.role.revision == 2);
    require_ok(harness.store->publish_role(harness.publish_role_request(
                   ledger.tenant, ledger.owner, "delegator",
                   budget_perm_read | budget_perm_manage_grants, 0)),
               "publish delegator");
    require_ok(harness.store->publish_role(harness.publish_role_request(
                   ledger.tenant, ledger.owner, "allocator",
                   budget_perm_read | budget_perm_allocate, 0)),
               "publish allocator");
    require_ok(harness.store->publish_role(harness.publish_role_request(
                   ledger.tenant, ledger.owner, "reader", budget_perm_read, 0)),
               "publish reader");
    require_error(harness.store->publish_role(harness.publish_role_request(
                      ledger.tenant, ledger.owner, "owner", budget_perm_read, 0)),
                  "budget.invalid_role", "reserved owner role");
    require_error(harness.store->publish_role(harness.publish_role_request(
                      ledger.tenant, ledger.owner, "badbits", 1ull << 20, 0)),
                  "budget.invalid_permissions", "unknown permission bit");
    require_error(harness.store->publish_role(harness.publish_role_request(
                      ledger.tenant, ledger.owner, "deep", budget_perm_read, 9)),
                  "budget.invalid_delegation_depth", "delegation depth over bound");

    // Root grants pin role revisions and carry depth/remaining/expiry bounds.
    auto parent_request = harness.issue_grant_request(
        ledger.tenant, ledger.owner, a2, "spender", 2, 0, std::nullopt,
        harness.now + 1000000);
    auto parent = require_ok(harness.store->issue_grant(parent_request), "issue parent grant");
    CHECK_FALSE(parent.replayed);
    CHECK(parent.grant.grant_id == budget_grant_id_for(parent_request.identity.key));
    CHECK(parent.grant.principal == a2);
    CHECK(parent.grant.role_name == "spender");
    CHECK(parent.grant.role_revision == 2);
    CHECK(parent.grant.depth == 0);
    CHECK(parent.grant.remaining_depth == 3);
    CHECK(parent.grant.effective_permissions == (budget_perm_read | budget_perm_spend));
    CHECK_FALSE(parent.grant.parent_grant.has_value());
    CHECK(parent.grant.expires_at_ms.has_value());
    auto replay_parent = require_ok(harness.store->issue_grant(parent_request),
                                    "issue parent replay");
    CHECK(replay_parent.replayed);
    CHECK(replay_parent.grant.grant_id == parent.grant.grant_id);
    auto delegator = require_ok(harness.store->issue_grant(harness.issue_grant_request(
                                    ledger.tenant, ledger.owner, a3, "delegator", 1)),
                                "issue delegator");
    CHECK(delegator.grant.effective_permissions ==
          (budget_perm_read | budget_perm_manage_grants));
    auto reader_grant = require_ok(harness.store->issue_grant(harness.issue_grant_request(
                                       ledger.tenant, ledger.owner, a4, "reader", 1)),
                                   "issue reader");
    CHECK(reader_grant.grant.remaining_depth == 0);

    // Effective permissions: owners hold everything, grantees only their union.
    BudgetEffectivePermissionsRequest effective;
    effective.tenant = ledger.tenant;
    effective.actor = ledger.owner;
    effective.principal = a2;
    auto a2_permissions = require_ok(harness.store->effective_permissions(effective),
                                     "a2 permissions");
    CHECK_FALSE(a2_permissions.owner);
    CHECK(a2_permissions.permissions == (budget_perm_read | budget_perm_spend));
    REQUIRE(a2_permissions.grants.size() == 1);
    CHECK(a2_permissions.grants.front().grant_id == parent.grant.grant_id);

    // A grantee with only spend cannot publish roles or mint grants.
    require_error(harness.store->publish_role(harness.publish_role_request(
                      ledger.tenant, a2, "intruder", budget_perm_read, 0)),
                  "budget.permission_denied", "non-owner publish");
    require_error(harness.store->issue_grant(harness.issue_grant_request(
                      ledger.tenant, a2, a4, "reader", 1)),
                  "budget.permission_denied", "spend-only issue");

    // Delegation requires the requested permissions to be a subset of the delegator's.
    require_error(harness.store->issue_grant(harness.issue_grant_request(
                      ledger.tenant, a3, a4, "allocator", 1)),
                  "budget.delegation_denied", "restricted permission elevation");
    auto delegated_reader = require_ok(
        harness.store->issue_grant(harness.issue_grant_request(
            ledger.tenant, a3, a5, "reader", 1)),
        "delegate readable subset");
    CHECK(delegated_reader.grant.principal == a5);
    CHECK(delegated_reader.grant.issuer == a3);

    // Bounded chain: P(depth0,remaining3) -> C(depth1,remaining2) -> D(depth2,remaining1)
    // -> E(depth3,remaining0); a further child must be rejected.
    auto child_request = harness.issue_grant_request(
        ledger.tenant, ledger.owner, a4, "spender", 2, 0, parent.grant.grant_id,
        harness.now + 900000);
    auto child = require_ok(harness.store->issue_grant(child_request), "issue child grant");
    CHECK(child.grant.parent_grant == std::optional<BudgetGrantId>{parent.grant.grant_id});
    CHECK(child.grant.depth == 1);
    CHECK(child.grant.remaining_depth == 2);
    require_error(harness.store->issue_grant(harness.issue_grant_request(
                      ledger.tenant, ledger.owner, a4, "spender", 2, 0,
                      parent.grant.grant_id, harness.now + 2000000)),
                  "budget.grant_parent_invalid", "child expiry beyond parent");
    auto depth_two = require_ok(harness.store->issue_grant(harness.issue_grant_request(
                                    ledger.tenant, ledger.owner, a5, "spender", 2, 0,
                                    child.grant.grant_id, harness.now + 800000)),
                                "issue depth two");
    CHECK(depth_two.grant.depth == 2);
    CHECK(depth_two.grant.remaining_depth == 1);
    auto depth_three = require_ok(harness.store->issue_grant(harness.issue_grant_request(
                                      ledger.tenant, ledger.owner, a2, "spender", 2, 0,
                                      depth_two.grant.grant_id, harness.now + 700000)),
                                  "issue depth three");
    CHECK(depth_three.grant.depth == 3);
    CHECK(depth_three.grant.remaining_depth == 0);
    require_budget_error(harness.store->issue_grant(harness.issue_grant_request(
                             ledger.tenant, ledger.owner, a5, "spender", 2, 0,
                             depth_three.grant.grant_id, harness.now + 600000)),
                         "delegate beyond remaining depth");
    require_budget_error(harness.store->issue_grant(harness.issue_grant_request(
                             ledger.tenant, ledger.owner, a4, "spender", 9)),
                         "issue unknown role revision");

    // The delegated holder can spend inside the open period, then loses it on revocation.
    auto a4_reserved = require_ok(harness.store->reserve(harness.reserve_request(
                                      ledger.tenant, a4, 1, root_id, 10)),
                                  "delegated reserve");
    CHECK(a4_reserved.node.reserved == 10);
    require_ok(harness.store->release(harness.release_request(
                   ledger.tenant, a4, 1, a4_reserved.reservation.reservation_id)),
               "delegated release");
    BudgetEffectivePermissionsRequest self;
    self.tenant = ledger.tenant;
    self.principal = a4;
    self.actor = a4;
    auto a4_permissions = require_ok(harness.store->effective_permissions(self),
                                     "a4 self permissions");
    CHECK_FALSE(a4_permissions.owner);
    CHECK((a4_permissions.permissions & budget_perm_spend) == budget_perm_spend);
    CHECK((a4_permissions.permissions & budget_perm_read) == budget_perm_read);

    // Expiry is evaluated at the requested time: after the child expiry only reader stays.
    BudgetEffectivePermissionsRequest future;
    future.tenant = ledger.tenant;
    future.principal = a4;
    future.actor = a4;
    future.at_ms = harness.now + 2000000;
    auto future_permissions = require_ok(harness.store->effective_permissions(future),
                                         "a4 future permissions");
    CHECK_FALSE(future_permissions.owner);
    CHECK((future_permissions.permissions & budget_perm_spend) == 0);
    CHECK(future_permissions.permissions == budget_perm_read);
    CHECK(future_permissions.grants.size() == 1);

    // Revoking the parent grant revokes the whole delegation subtree in one commit.
    auto revoke_request =
        harness.revoke_grant_request(ledger.tenant, ledger.owner, parent.grant.grant_id);
    auto revoked = require_ok(harness.store->revoke_grant(revoke_request), "revoke parent");
    CHECK_FALSE(revoked.replayed);
    CHECK(revoked.grant.grant_id == parent.grant.grant_id);
    CHECK(revoked.grant.revoked_at_ms.has_value());
    CHECK(revoked.revoked_descendants == 3);
    auto replay_revoke = require_ok(harness.store->revoke_grant(revoke_request),
                                    "revoke replay");
    CHECK(replay_revoke.replayed);
    CHECK(replay_revoke.grant.revoked_at_ms.has_value());
    auto revoke_again = harness.revoke_grant_request(ledger.tenant, ledger.owner,
                                                     parent.grant.grant_id);
    auto revoke_again_result = harness.store->revoke_grant(revoke_again);
    if (!revoke_again_result) {
        CHECK(revoke_again_result.error().code == "budget.grant_conflict");
    } else {
        CHECK(revoke_again_result->replayed);
    }
    require_error(harness.store->revoke_grant(harness.revoke_grant_request(
                      ledger.tenant, ledger.owner, harness.new_id<BudgetGrantId>())),
                  "budget.grant_not_found", "revoke unknown grant");
    require_error(harness.store->reserve(harness.reserve_request(
                      ledger.tenant, a4, 1, root_id, 10)),
                  "budget.permission_denied", "revoked holder cannot reserve");

    ListBudgetGrantsRequest list_grants;
    list_grants.tenant = ledger.tenant;
    list_grants.actor = ledger.owner;
    list_grants.principal = a4;
    list_grants.limit = 32;
    auto a4_grants = require_ok(harness.store->list_grants(list_grants), "a4 grants");
    CHECK(a4_grants.grants.size() == 2);
    bool revoked_child_seen = false;
    bool active_reader_seen = false;
    for (const auto& grant : a4_grants.grants) {
        if (grant.grant_id == child.grant.grant_id) {
            revoked_child_seen = grant.revoked_at_ms.has_value();
        }
        if (grant.grant_id == reader_grant.grant.grant_id) {
            active_reader_seen = !grant.revoked_at_ms.has_value();
        }
    }
    CHECK(revoked_child_seen);
    CHECK(active_reader_seen);

    ListBudgetRolesRequest list_roles;
    list_roles.tenant = ledger.tenant;
    list_roles.actor = ledger.owner;
    list_roles.limit = 32;
    auto roles = require_ok(harness.store->list_roles(list_roles), "list roles");
    CHECK(roles.roles.size() == 5);
    CHECK_FALSE(roles.truncated);
    bool spender_revision_two = false;
    for (const auto& role : roles.roles) {
        if (role.role_name == "spender" && role.revision == 2) spender_revision_two = true;
    }
    CHECK(spender_revision_two);

    // Last-owner protection: removing the only owner is rejected by the schema guard.
    ListBudgetOwnersRequest list_owners;
    list_owners.tenant = ledger.tenant;
    list_owners.actor = ledger.owner;
    auto owners = require_ok(harness.store->list_owners(list_owners), "owners before add");
    REQUIRE(owners.owners.size() == 1);
    CHECK(owners.owners.front().principal == ledger.owner);
    require_error(harness.store->remove_owner(harness.remove_owner_request(
                      ledger.tenant, ledger.owner, ledger.owner)),
                  "budget.last_owner", "remove last owner");
    auto added = require_ok(harness.store->add_owner(harness.add_owner_request(
                                ledger.tenant, ledger.owner, a2)),
                            "add second owner");
    CHECK(added.owner.principal == a2);
    CHECK(added.owners_remaining == 2);
    require_budget_error(harness.store->add_owner(harness.add_owner_request(
                             ledger.tenant, ledger.owner, a2)),
                         "duplicate owner add");
    auto removed = require_ok(harness.store->remove_owner(harness.remove_owner_request(
                                  ledger.tenant, ledger.owner, a2)),
                              "remove second owner");
    CHECK(removed.owner.principal == a2);
    CHECK(removed.owners_remaining == 1);
    require_budget_error(harness.store->remove_owner(harness.remove_owner_request(
                             ledger.tenant, ledger.owner, harness.new_id<PrincipalId>())),
                         "remove unknown owner");
}

TEST_CASE("F4 budget PostgreSQL reads back period, nodes, grants and reservations after "
          "reopening the store",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;
    auto grant_request = harness.grant_request(ledger.tenant, ledger.owner, 1, 500);
    require_ok(harness.store->grant_budget(grant_request), "grant before restart");
    auto world = world_ref(harness);
    auto allocate_request = harness.allocate_request(ledger.tenant, ledger.owner, 1, root_id,
                                                     world, 100);
    auto allocated = require_ok(harness.store->allocate(allocate_request),
                                "allocate before restart");
    const BudgetNodeId world_id = allocated.child.node_id;
    auto reserve_request =
        harness.reserve_request(ledger.tenant, ledger.owner, 1, world_id, 80);
    auto reserved = require_ok(harness.store->reserve(reserve_request), "reserve before restart");
    const BudgetReservationId reservation_id = reserved.reservation.reservation_id;
    const auto a2 = harness.new_id<PrincipalId>();
    require_ok(harness.store->publish_role(harness.publish_role_request(
                   ledger.tenant, ledger.owner, "reader", budget_perm_read, 0)),
               "publish role before restart");
    auto issue_request = harness.issue_grant_request(
        ledger.tenant, ledger.owner, a2, "reader", 1, 0, std::nullopt,
        harness.now + 500000);
    auto issued = require_ok(harness.store->issue_grant(issue_request),
                             "issue grant before restart");
    const BudgetGrantId grant_id = issued.grant.grant_id;

    GetBudgetNodeRequest get_node;
    get_node.tenant = ledger.tenant;
    get_node.unit = kUnit;
    get_node.period_no = 1;
    get_node.node = world_id;
    get_node.actor = ledger.owner;
    auto before = require_ok(harness.store->get_node(get_node), "world node before restart");
    CHECK(before.limit_amount == 100);
    CHECK(before.reserved == 80);
    CHECK(budget_node_available(before) == 20);
    CHECK(count_entries(fixture->conn, ledger.tenant, 1) == 4);

    // Reopen a brand-new store/pool over the same database: authority is durable.
    harness.store = BudgetHarness::open_store(fixture->dsn);
    GetBudgetPeriodRequest get_period;
    get_period.tenant = ledger.tenant;
    get_period.unit = kUnit;
    get_period.period_no = 1;
    get_period.actor = ledger.owner;
    auto period = require_ok(harness.store->get_period(get_period), "period after restart");
    CHECK(period.state == BudgetPeriodState::open);
    CHECK(period.period_id == ledger.opened.period.period_id);
    auto after = require_ok(harness.store->get_node(get_node), "world node after restart");
    CHECK(after == before);
    get_node.node = root_id;
    auto root = require_ok(harness.store->get_node(get_node), "root after restart");
    CHECK(root.limit_amount == 500);
    CHECK(root.allocated_out == 100);
    CHECK(root.reserved == 0);
    CHECK(budget_node_available(root) == 400);

    ListBudgetGrantsRequest list_grants;
    list_grants.tenant = ledger.tenant;
    list_grants.actor = ledger.owner;
    list_grants.principal = a2;
    list_grants.limit = 16;
    auto grants = require_ok(harness.store->list_grants(list_grants), "grants after restart");
    REQUIRE(grants.grants.size() == 1);
    CHECK(grants.grants.front().grant_id == grant_id);
    CHECK_FALSE(grants.grants.front().revoked_at_ms.has_value());
    CHECK(grants.grants.front().effective_permissions == budget_perm_read);

    BudgetEffectivePermissionsRequest effective;
    effective.tenant = ledger.tenant;
    effective.principal = a2;
    effective.actor = a2;
    auto permissions = require_ok(harness.store->effective_permissions(effective),
                                  "permissions after restart");
    CHECK_FALSE(permissions.owner);
    CHECK(permissions.permissions == budget_perm_read);

    // Receipts survive restart, so an old command never re-applies its effect.
    auto replay_grant = require_ok(harness.store->grant_budget(grant_request),
                                   "grant replay after restart");
    CHECK(replay_grant.replayed);
    CHECK(replay_grant.root.limit_amount == 500);
    auto replay_allocate = require_ok(harness.store->allocate(allocate_request),
                                      "allocate replay after restart");
    CHECK(replay_allocate.replayed);
    CHECK(replay_allocate.child.limit_amount == 100);
    auto replay_reserve = require_ok(harness.store->reserve(reserve_request),
                                     "reserve replay after restart");
    CHECK(replay_reserve.replayed);
    CHECK(replay_reserve.reservation.reservation_id == reservation_id);
    CHECK(replay_reserve.node.reserved == 80);

    // A reservation accepted before the restart is still finalizable exactly once.
    auto settled = require_ok(harness.store->settle(harness.settle_request(
                                  ledger.tenant, ledger.owner, 1, reservation_id, 50)),
                              "settle after restart");
    CHECK(settled.reservation.state == BudgetReservationState::settled);
    CHECK(settled.reservation.settled_amount == std::optional<std::int64_t>{50});
    CHECK(settled.node.reserved == 0);
    CHECK(settled.node.consumed == 50);
    CHECK(budget_node_available(settled.node) == 50);
    auto usage = require_ok(harness.store->usage(harness.usage_request(
                                ledger.tenant, ledger.owner, 1, world_id)),
                            "usage after restart");
    CHECK(usage.reconciled);
    CHECK(usage.node.consumed == 50);
}

TEST_CASE("F4 budget PostgreSQL reconciles usage against the immutable journal",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;
    fund(harness, ledger, 1000);
    auto world = world_ref(harness);
    auto allocated = require_ok(harness.store->allocate(harness.allocate_request(
                                    ledger.tenant, ledger.owner, 1, root_id, world, 400)),
                                "allocate");
    const BudgetNodeId world_id = allocated.child.node_id;
    auto reserved = require_ok(harness.store->reserve(harness.reserve_request(
                                   ledger.tenant, ledger.owner, 1, world_id, 100)),
                               "reserve");
    auto settled = require_ok(harness.store->settle(harness.settle_request(
                                  ledger.tenant, ledger.owner, 1,
                                  reserved.reservation.reservation_id, 40)),
                              "settle");
    CHECK(settled.node.consumed == 40);
    require_ok(harness.store->reclaim(harness.reclaim_request(
                   ledger.tenant, ledger.owner, 1, world_id, 50)),
               "reclaim");
    auto downgraded = require_ok(harness.store->downgrade_budget(harness.downgrade_request(
                                     ledger.tenant, ledger.owner, 1, 100)),
                                 "downgrade");
    CHECK(downgraded.root.limit_amount == 900);
    CHECK(downgraded.root.allocated_out == 350);
    require_ok(harness.store->publish_role(harness.publish_role_request(
                   ledger.tenant, ledger.owner, "reader", budget_perm_read, 2)),
               "publish cascade role");

    GetBudgetNodeRequest get_node;
    get_node.tenant = ledger.tenant;
    get_node.unit = kUnit;
    get_node.period_no = 1;
    get_node.node = root_id;
    get_node.actor = ledger.owner;
    auto root = require_ok(harness.store->get_node(get_node), "root head");
    CHECK(root.limit_amount == 900);
    CHECK(root.allocated_out == 350);
    CHECK(root.consumed == 0);
    CHECK(root.reserved == 0);
    get_node.node = world_id;
    auto world_node = require_ok(harness.store->get_node(get_node), "world head");
    CHECK(world_node.limit_amount == 350);
    CHECK(world_node.consumed == 40);
    CHECK(world_node.reserved == 0);

    // Every node reconciles: sum(deltas) and the latest snapshot equal the mutable head.
    auto root_usage = require_ok(harness.store->usage(harness.usage_request(
                                     ledger.tenant, ledger.owner, 1, root_id)),
                                 "root usage");
    CHECK(root_usage.reconciled);
    CHECK(root_usage.node == root);
    CHECK(root_usage.entries_scanned == 4);
    const auto* grant_total = find_total(root_usage, BudgetEntryKind::grant);
    REQUIRE(grant_total != nullptr);
    CHECK(grant_total->count == 1);
    CHECK(grant_total->amount == 1000);
    const auto* downgrade_total = find_total(root_usage, BudgetEntryKind::downgrade);
    REQUIRE(downgrade_total != nullptr);
    CHECK(downgrade_total->count == 1);
    CHECK(downgrade_total->amount == 100);
    const auto* reclaim_total = find_total(root_usage, BudgetEntryKind::reclaim);
    REQUIRE(reclaim_total != nullptr);
    CHECK(reclaim_total->count == 1);
    CHECK(reclaim_total->amount == 50);
    const auto* allocate_total = find_total(root_usage, BudgetEntryKind::allocate);
    REQUIRE(allocate_total != nullptr);
    CHECK(allocate_total->count == 1);
    CHECK(allocate_total->amount == 400);
    auto world_usage = require_ok(harness.store->usage(harness.usage_request(
                                      ledger.tenant, ledger.owner, 1, world_id)),
                                  "world usage");
    CHECK(world_usage.reconciled);
    CHECK(world_usage.entries_scanned == 4);
    CHECK(count_entries(fixture->conn, ledger.tenant, 1) == 8);

    // Direct SQL proof that the journal sums really equal each head.
    world_pg::Args root_args;
    root_args.id(ledger.tenant);
    root_args.add(kUnit);
    root_args.integer(1);
    root_args.id(root_id);
    auto root_sums = cell_pg::sql(fixture->conn,
        "SELECT COALESCE(sum(limit_delta),0)::bigint, "
        "COALESCE(sum(allocated_out_delta),0)::bigint, "
        "COALESCE(sum(consumed_delta),0)::bigint, "
        "COALESCE(sum(reserved_delta),0)::bigint "
        "FROM oly_cell.budget_entries WHERE tenant_id = $1 AND unit = $2 "
        "AND period_no = $3 AND node_id = $4",
        root_args);
    CHECK(cell_pg::integer(root_sums, 0, 0) == root.limit_amount);
    CHECK(cell_pg::integer(root_sums, 0, 1) == root.allocated_out);
    CHECK(cell_pg::integer(root_sums, 0, 2) == root.consumed);
    CHECK(cell_pg::integer(root_sums, 0, 3) == root.reserved);

    // ── Schema backstops: direct SQL cannot rewrite authority or fabricate journal rows ─
    ListBudgetEntriesRequest list_entries;
    list_entries.tenant = ledger.tenant;
    list_entries.unit = kUnit;
    list_entries.period_no = 1;
    list_entries.node = root_id;
    list_entries.limit = 32;
    list_entries.actor = ledger.owner;
    auto root_entries = require_ok(harness.store->list_entries(list_entries),
                                   "root entries for tamper");
    REQUIRE_FALSE(root_entries.entries.empty());
    const auto sample_entry = root_entries.entries.front().entry_id;
    world_pg::Args entry_args;
    entry_args.id(sample_entry);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.budget_entries SET amount = amount + 1 WHERE entry_id = $1",
        entry_args, "budget.entry_immutable");
    world_pg::expect_sql_error(fixture->conn,
        "DELETE FROM oly_cell.budget_entries WHERE entry_id = $1", entry_args,
        "budget.entry_immutable");

    // A fabricated journal row whose snapshot disagrees with the node head is rejected.
    world_pg::Args insert_entry;
    insert_entry.id(harness.new_id<BudgetEntryId>());
    insert_entry.id(ledger.tenant);
    insert_entry.add(kUnit);
    insert_entry.integer(1);
    insert_entry.id(root_id);
    insert_entry.add("grant");
    insert_entry.integer(1);
    insert_entry.integer(0);
    insert_entry.integer(0);
    insert_entry.integer(0);
    insert_entry.integer(0);
    insert_entry.integer(0);
    insert_entry.integer(0);
    insert_entry.integer(0);
    insert_entry.integer(0);
    insert_entry.id(harness.new_id<CommandId>());
    insert_entry.add("\\x" + std::string(64, '0'));
    insert_entry.id(ledger.owner);
    insert_entry.integer(harness.now);
    world_pg::expect_sql_error(fixture->conn,
        "INSERT INTO oly_cell.budget_entries (entry_id, tenant_id, unit, period_no, "
        "node_id, kind, amount, limit_delta, allocated_out_delta, consumed_delta, "
        "reserved_delta, limit_after, allocated_after, consumed_after, reserved_after, "
        "command_id, request_digest, actor_id, at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19)",
        insert_entry, "budget.entry_snapshot_mismatch");

    // Period and node revisions are monotonic and identity columns are frozen.
    world_pg::Args period_args;
    period_args.id(ledger.tenant);
    period_args.add(kUnit);
    period_args.integer(1);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.budget_periods SET starts_at_ms = starts_at_ms + 1, "
        "revision = revision + 1 WHERE tenant_id = $1 AND unit = $2 AND period_no = $3",
        period_args, "budget.period_immutable");
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.budget_periods SET revision = revision + 2 "
        "WHERE tenant_id = $1 AND unit = $2 AND period_no = $3",
        period_args, "budget.period_revision_invalid");
    world_pg::Args node_args;
    node_args.id(ledger.tenant);
    node_args.add(kUnit);
    node_args.integer(1);
    node_args.id(root_id);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.budget_nodes SET limit_amount = limit_amount "
        "WHERE tenant_id = $1 AND unit = $2 AND period_no = $3 AND node_id = $4",
        node_args, "budget.node_revision_invalid");

    // Finalized reservations, receipts, owners and roles are immutable.
    world_pg::Args reservation_args;
    reservation_args.id(reserved.reservation.reservation_id);
    reservation_args.id(ledger.tenant);
    reservation_args.add(kUnit);
    reservation_args.integer(1);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.budget_reservations SET state = 'released', settled_amount = NULL "
        "WHERE reservation_id = $1 AND tenant_id = $2 AND unit = $3 AND period_no = $4",
        reservation_args, "budget.reservation_final");
    world_pg::Args command_args;
    command_args.id(ledger.tenant);
    command_args.id(reserved.reservation.command);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.budget_commands SET action = action "
        "WHERE tenant_id = $1 AND command_id = $2",
        command_args, "budget.command_immutable");
    world_pg::Args owner_args;
    owner_args.id(ledger.tenant);
    owner_args.id(ledger.owner);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.budget_owners SET added_at_ms = added_at_ms "
        "WHERE tenant_id = $1 AND principal_id = $2",
        owner_args, "budget.owner_immutable");
    world_pg::Args role_args;
    role_args.id(ledger.tenant);
    role_args.add("reader");
    role_args.integer(1);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.budget_roles SET permissions = permissions "
        "WHERE tenant_id = $1 AND role_name = $2 AND revision = $3",
        role_args, "budget.role_immutable");
    world_pg::expect_sql_error(fixture->conn, "TRUNCATE oly_cell.budget_entries",
                               "budget.truncate_denied");

    // Revoking only a parent grant by direct SQL leaves live descendants: the deferred
    // cascade backstop rejects the commit instead of silently orphaning them.
    const auto cascade_holder = harness.new_id<PrincipalId>();
    const auto cascade_child = harness.new_id<PrincipalId>();
    auto cascade_parent_request =
        harness.issue_grant_request(ledger.tenant, ledger.owner, cascade_holder, "reader", 1);
    auto cascade_parent = require_ok(harness.store->issue_grant(cascade_parent_request),
                                     "cascade parent");
    require_ok(harness.store->issue_grant(harness.issue_grant_request(
                   ledger.tenant, ledger.owner, cascade_child, "reader", 1, 0,
                   cascade_parent.grant.grant_id)),
               "cascade child");
    world_pg::Args revoke_args;
    revoke_args.id(ledger.tenant);
    revoke_args.id(cascade_parent.grant.grant_id);
    // Grants are stamped with the DB clock; the one-way revoke check requires a
    // timestamp at or after issuance.
    revoke_args.integer(world_pg::wall_now(fixture->conn));
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.budget_role_grants SET revoked_at_ms = $3 "
        "WHERE tenant_id = $1 AND grant_id = $2",
        revoke_args, "budget.grant_cascade_required");

    // A head bumped by direct SQL no longer reconciles against the journal.
    world_pg::Args bump_args;
    bump_args.id(ledger.tenant);
    bump_args.add(kUnit);
    bump_args.integer(1);
    bump_args.id(root_id);
    cell_pg::sql(fixture->conn,
        "UPDATE oly_cell.budget_nodes SET limit_amount = limit_amount + 1, "
        "revision = revision + 1, updated_at_ms = updated_at_ms "
        "WHERE tenant_id = $1 AND unit = $2 AND period_no = $3 AND node_id = $4",
        bump_args);
    auto tampered = require_ok(harness.store->usage(harness.usage_request(
                                   ledger.tenant, ledger.owner, 1, root_id)),
                               "usage after head tamper");
    CHECK_FALSE(tampered.reconciled);
    CHECK(tampered.node.limit_amount == root.limit_amount + 1);
    CHECK(tampered.node.allocated_out == root.allocated_out);
}

TEST_CASE("F4 budget PostgreSQL bounds every page and keyset cursor",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;
    fund(harness, ledger, 100);
    require_ok(harness.store->open_period(harness.open_request(ledger.tenant, ledger.owner, 2)),
               "period 2");
    require_ok(harness.store->open_period(harness.open_request(ledger.tenant, ledger.owner, 3)),
               "period 3");
    auto world = world_ref(harness);
    auto principal = principal_ref(harness);
    auto partition = partition_ref(7);
    require_ok(harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                                root_id, world, 10)),
               "allocate world");
    require_ok(harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                                root_id, principal, 10)),
               "allocate principal");
    require_ok(harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                                root_id, partition, 10)),
               "allocate partition");

    // Periods: keyset on period_no, bounded by max_budget_period_page (64).
    ListBudgetPeriodsRequest periods_request;
    periods_request.tenant = ledger.tenant;
    periods_request.unit = kUnit;
    periods_request.limit = 2;
    periods_request.actor = ledger.owner;
    auto period_page = require_ok(harness.store->list_periods(periods_request), "period page 1");
    REQUIRE(period_page.periods.size() == 2);
    CHECK(period_page.truncated);
    CHECK(period_page.periods.front().period_no == 1);
    CHECK(period_page.periods.back().period_no == 2);
    periods_request.after_period_no = period_page.periods.back().period_no;
    auto period_tail = require_ok(harness.store->list_periods(periods_request),
                                  "period page 2");
    REQUIRE(period_tail.periods.size() == 1);
    CHECK(period_tail.periods.front().period_no == 3);
    CHECK_FALSE(period_tail.truncated);
    periods_request.limit = 0;
    require_error(harness.store->list_periods(periods_request), "budget.invalid_page",
                  "period page zero");
    periods_request.limit = 65;
    require_error(harness.store->list_periods(periods_request), "budget.invalid_page",
                  "period page over max");
    periods_request.limit = 8;
    periods_request.unit = "CREDIT";
    require_error(harness.store->list_periods(periods_request), "budget.invalid_unit",
                  "period unit case");

    // Nodes: keyset on node_id, bounded by max_budget_node_page (256).
    ListBudgetNodesRequest nodes_request;
    nodes_request.tenant = ledger.tenant;
    nodes_request.unit = kUnit;
    nodes_request.period_no = 1;
    nodes_request.limit = 2;
    nodes_request.actor = ledger.owner;
    auto node_page = require_ok(harness.store->list_nodes(nodes_request), "node page 1");
    REQUIRE(node_page.nodes.size() == 2);
    CHECK(node_page.truncated);
    nodes_request.after_node = node_page.nodes.back().node_id;
    auto node_tail = require_ok(harness.store->list_nodes(nodes_request), "node page 2");
    REQUIRE(node_tail.nodes.size() == 2);
    CHECK_FALSE(node_tail.truncated);
    nodes_request.limit = 8;
    nodes_request.after_node.reset();
    nodes_request.kind = BudgetNodeKind::principal;
    auto principal_nodes = require_ok(harness.store->list_nodes(nodes_request),
                                      "principal nodes");
    REQUIRE(principal_nodes.nodes.size() == 1);
    CHECK(principal_nodes.nodes.front().kind == BudgetNodeKind::principal);
    nodes_request.limit = 0;
    require_error(harness.store->list_nodes(nodes_request), "budget.invalid_page",
                  "node page zero");
    nodes_request.limit = 257;
    require_error(harness.store->list_nodes(nodes_request), "budget.invalid_page",
                  "node page over max");
    nodes_request.limit = 8;
    nodes_request.after_node = BudgetNodeId{};
    require_error(harness.store->list_nodes(nodes_request), "budget.invalid_cursor",
                  "node nil cursor");

    // Entries: keyset on (at_ms, entry_id), bounded by max_budget_entry_page (256).
    ListBudgetEntriesRequest entries_request;
    entries_request.tenant = ledger.tenant;
    entries_request.unit = kUnit;
    entries_request.period_no = 1;
    entries_request.limit = 3;
    entries_request.actor = ledger.owner;
    auto entry_page = require_ok(harness.store->list_entries(entries_request), "entry page 1");
    REQUIRE(entry_page.entries.size() == 3);
    CHECK(entry_page.truncated);
    entries_request.after_at_ms = entry_page.entries.back().at_ms;
    entries_request.after_entry = entry_page.entries.back().entry_id;
    auto entry_page_two = require_ok(harness.store->list_entries(entries_request),
                                     "entry page 2");
    REQUIRE(entry_page_two.entries.size() == 3);
    CHECK(entry_page_two.truncated);
    CHECK(entry_page_two.entries.front().at_ms >= entry_page.entries.back().at_ms);
    entries_request.after_at_ms = entry_page_two.entries.back().at_ms;
    entries_request.after_entry = entry_page_two.entries.back().entry_id;
    auto entry_tail = require_ok(harness.store->list_entries(entries_request),
                                 "entry page 3");
    REQUIRE(entry_tail.entries.size() == 1);
    CHECK_FALSE(entry_tail.truncated);
    entries_request.after_entry.reset();
    require_error(harness.store->list_entries(entries_request), "budget.invalid_cursor",
                  "entry cursor without entry");
    entries_request.after_at_ms.reset();
    entries_request.after_entry = entry_page.entries.front().entry_id;
    require_error(harness.store->list_entries(entries_request), "budget.invalid_cursor",
                  "entry cursor without timestamp");
    entries_request.after_entry.reset();
    entries_request.limit = 0;
    require_error(harness.store->list_entries(entries_request), "budget.invalid_page",
                  "entry page zero");
    entries_request.limit = 257;
    require_error(harness.store->list_entries(entries_request), "budget.invalid_page",
                  "entry page over max");

    // Roles: keyset on (role_name, revision), bounded by max_budget_role_page (128).
    for (const char* name : {"alpha", "beta", "gamma"}) {
        require_ok(harness.store->publish_role(harness.publish_role_request(
                       ledger.tenant, ledger.owner, name, budget_perm_read, 0)),
                   "publish page role");
    }
    ListBudgetRolesRequest roles_request;
    roles_request.tenant = ledger.tenant;
    roles_request.actor = ledger.owner;
    roles_request.limit = 2;
    auto role_page = require_ok(harness.store->list_roles(roles_request), "role page 1");
    REQUIRE(role_page.roles.size() == 2);
    CHECK(role_page.truncated);
    CHECK(role_page.roles.front().role_name == "alpha");
    roles_request.after_role_name = role_page.roles.back().role_name;
    roles_request.after_revision = role_page.roles.back().revision;
    auto role_tail = require_ok(harness.store->list_roles(roles_request), "role page 2");
    REQUIRE(role_tail.roles.size() == 1);
    CHECK(role_tail.roles.front().role_name == "gamma");
    CHECK_FALSE(role_tail.truncated);
    roles_request.limit = 129;
    require_error(harness.store->list_roles(roles_request), "budget.invalid_page",
                  "role page over max");

    // Grants: keyset on grant_id, bounded by max_budget_grant_page (256).
    const auto g1 = harness.new_id<PrincipalId>();
    const auto g2 = harness.new_id<PrincipalId>();
    const auto g3 = harness.new_id<PrincipalId>();
    for (const auto granted_principal : {g1, g2, g3}) {
        require_ok(harness.store->issue_grant(harness.issue_grant_request(
                       ledger.tenant, ledger.owner, granted_principal, "alpha", 1)),
                   "issue page grant");
    }
    ListBudgetGrantsRequest grants_request;
    grants_request.tenant = ledger.tenant;
    grants_request.actor = ledger.owner;
    grants_request.limit = 2;
    auto grant_page = require_ok(harness.store->list_grants(grants_request), "grant page 1");
    REQUIRE(grant_page.grants.size() == 2);
    CHECK(grant_page.truncated);
    grants_request.after_grant = grant_page.grants.back().grant_id;
    auto grant_tail = require_ok(harness.store->list_grants(grants_request), "grant page 2");
    REQUIRE(grant_tail.grants.size() == 1);
    CHECK_FALSE(grant_tail.truncated);
    grants_request.limit = 8;
    grants_request.after_grant.reset();
    grants_request.principal = g2;
    auto principal_grants = require_ok(harness.store->list_grants(grants_request),
                                       "principal grants");
    REQUIRE(principal_grants.grants.size() == 1);
    CHECK(principal_grants.grants.front().principal == g2);
    grants_request.limit = 257;
    require_error(harness.store->list_grants(grants_request), "budget.invalid_page",
                  "grant page over max");

    // Owners: keyset on principal_id, bounded by max_budget_owner_page (256).
    const auto o2 = harness.new_id<PrincipalId>();
    const auto o3 = harness.new_id<PrincipalId>();
    require_ok(harness.store->add_owner(harness.add_owner_request(ledger.tenant, ledger.owner,
                                                                  o2)),
               "add owner 2");
    require_ok(harness.store->add_owner(harness.add_owner_request(ledger.tenant, ledger.owner,
                                                                  o3)),
               "add owner 3");
    ListBudgetOwnersRequest owners_request;
    owners_request.tenant = ledger.tenant;
    owners_request.actor = ledger.owner;
    owners_request.limit = 2;
    auto owner_page = require_ok(harness.store->list_owners(owners_request), "owner page 1");
    REQUIRE(owner_page.owners.size() == 2);
    CHECK(owner_page.truncated);
    owners_request.after_principal = owner_page.owners.back().principal;
    auto owner_tail = require_ok(harness.store->list_owners(owners_request), "owner page 2");
    REQUIRE(owner_tail.owners.size() == 1);
    CHECK_FALSE(owner_tail.truncated);
    owners_request.limit = 257;
    require_error(harness.store->list_owners(owners_request), "budget.invalid_page",
                  "owner page over max");

    // Governance list validators also reject partial cursors, nil filters and zero limits.
    ListBudgetRolesRequest invalid_roles;
    invalid_roles.tenant = ledger.tenant;
    invalid_roles.actor = ledger.owner;
    invalid_roles.limit = 0;
    require_error(harness.store->list_roles(invalid_roles), "budget.invalid_page",
                  "role page zero");
    invalid_roles.limit = 2;
    invalid_roles.after_role_name = "alpha";
    require_error(harness.store->list_roles(invalid_roles), "budget.invalid_cursor",
                  "role cursor missing revision");
    invalid_roles.after_role_name.reset();
    invalid_roles.after_revision = 1;
    require_error(harness.store->list_roles(invalid_roles), "budget.invalid_cursor",
                  "revision cursor missing role");
    invalid_roles.after_role_name = "alpha";
    invalid_roles.after_revision = 0;
    require_error(harness.store->list_roles(invalid_roles), "budget.invalid_cursor",
                  "zero role revision cursor");
    invalid_roles.after_revision = 1;
    invalid_roles.after_role_name = "BadName";
    require_error(harness.store->list_roles(invalid_roles), "budget.invalid_role",
                  "invalid role cursor name");

    ListBudgetGrantsRequest invalid_grants;
    invalid_grants.tenant = ledger.tenant;
    invalid_grants.actor = ledger.owner;
    invalid_grants.limit = 0;
    require_error(harness.store->list_grants(invalid_grants), "budget.invalid_page",
                  "grant page zero");
    invalid_grants.limit = 2;
    invalid_grants.principal = PrincipalId{};
    require_error(harness.store->list_grants(invalid_grants), "budget.invalid_principal",
                  "nil principal filter");
    invalid_grants.principal.reset();
    invalid_grants.after_grant = BudgetGrantId{};
    require_error(harness.store->list_grants(invalid_grants), "budget.invalid_cursor",
                  "nil grant cursor");

    owners_request.limit = 2;
    owners_request.after_principal = PrincipalId{};
    require_error(harness.store->list_owners(owners_request), "budget.invalid_cursor",
                  "nil owner cursor");

    // Read faces reject non-nil-required identities before touching rows.
    GetBudgetNodeRequest get_node;
    get_node.tenant = ledger.tenant;
    get_node.unit = kUnit;
    get_node.period_no = 1;
    get_node.actor = ledger.owner;
    require_budget_error(harness.store->get_node(get_node), "get nil node");
    GetBudgetPeriodRequest get_period;
    get_period.tenant = ledger.tenant;
    get_period.unit = "not a unit";
    get_period.period_no = 1;
    get_period.actor = ledger.owner;
    require_error(harness.store->get_period(get_period), "budget.invalid_unit",
                  "get period bad unit");
    BudgetUsageRequest usage_request = harness.usage_request(ledger.tenant, ledger.owner, 1);
    usage_request.actor = harness.new_id<PrincipalId>();
    require_error(harness.store->usage(usage_request), "budget.permission_denied",
                  "usage without read");
}

TEST_CASE("F4 budget PostgreSQL transfers unused capacity between disjoint subtrees",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;
    fund(harness, ledger, 1000);

    // Tree: root(1000) -> world(400) -> {p11(150), p12(100)}; root -> p22(200).
    auto world_ref_value = world_ref(harness);
    auto allocated_world = require_ok(
        harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                         root_id, world_ref_value, 400)),
        "allocate world");
    const BudgetNodeId world_id = allocated_world.child.node_id;
    auto allocated_p11 = require_ok(
        harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                         world_id, partition_ref(11), 150)),
        "allocate p11");
    const BudgetNodeId p11_id = allocated_p11.child.node_id;
    auto allocated_p12 = require_ok(
        harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                         world_id, partition_ref(12), 100)),
        "allocate p12");
    const BudgetNodeId p12_id = allocated_p12.child.node_id;
    auto allocated_p22 = require_ok(
        harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                         root_id, partition_ref(22), 200)),
        "allocate p22");
    const BudgetNodeId p22_id = allocated_p22.child.node_id;

    // p12 consumes 10 and keeps 25 in flight: neither may ever be moved by a transfer.
    auto r1 = require_ok(harness.store->reserve(harness.reserve_request(
                             ledger.tenant, ledger.owner, 1, p12_id, 20)),
                         "reserve 20 on p12");
    require_ok(harness.store->settle(harness.settle_request(
                   ledger.tenant, ledger.owner, 1, r1.reservation.reservation_id, 10)),
               "settle 10 on p12");
    require_ok(harness.store->reserve(harness.reserve_request(
                   ledger.tenant, ledger.owner, 1, p12_id, 25)),
               "reserve 25 on p12");
    // p12 available = 100 - 10 consumed - 25 reserved = 65.

    // ── Same-parent transfer: siblings under world net to zero on their parent ──
    require_error(harness.store->transfer(harness.transfer_request(
                      ledger.tenant, ledger.owner, 1, p12_id, p11_id, 66)),
                  "budget.insufficient_available", "transfer beyond p12 available");
    auto same_request = harness.transfer_request(ledger.tenant, ledger.owner, 1, p12_id,
                                                 p11_id, 65);
    auto same = require_ok(harness.store->transfer(same_request), "same-parent transfer");
    CHECK_FALSE(same.replayed);
    CHECK(same.source.node_id == p12_id);
    CHECK(same.source.limit_amount == 35);
    CHECK(same.source.allocated_out == 0);
    CHECK(same.source.consumed == 10);
    CHECK(same.source.reserved == 25);
    CHECK(budget_node_available(same.source) == 0);
    CHECK(same.target.node_id == p11_id);
    CHECK(same.target.limit_amount == 215);
    CHECK(same.target.allocated_out == 0);
    CHECK(same.target.consumed == 0);
    CHECK(same.target.reserved == 0);
    require_ok(harness.store->get_node(GetBudgetNodeRequest{ledger.tenant, kUnit, 1,
                                                            world_id, ledger.owner}),
               "world after same-parent transfer");
    REQUIRE(same.entries.size() == 2);
    CHECK(same.entries[0].node_id == p12_id);
    CHECK(same.entries[0].kind == BudgetEntryKind::transfer_out);
    CHECK(same.entries[0].amount == 65);
    CHECK(same.entries[0].limit_delta == -65);
    CHECK(same.entries[0].allocated_out_delta == 0);
    CHECK(same.entries[0].limit_after == 35);
    CHECK(same.entries[0].reserved_after == 25);
    CHECK(same.entries[1].node_id == p11_id);
    CHECK(same.entries[1].kind == BudgetEntryKind::transfer_in);
    CHECK(same.entries[1].amount == 65);
    CHECK(same.entries[1].limit_delta == 65);
    CHECK(same.entries[1].limit_after == 215);

    // Replay re-reads the same heads and journal rows; same key with a different
    // semantic payload is an identity conflict.
    auto same_replay = require_ok(harness.store->transfer(same_request), "replay transfer");
    CHECK(same_replay.replayed);
    CHECK(same_replay.source == same.source);
    CHECK(same_replay.target == same.target);
    REQUIRE(same_replay.entries.size() == same.entries.size());
    for (std::size_t i = 0; i < same.entries.size(); ++i) {
        CHECK(same_replay.entries[i] == same.entries[i]);
    }
    auto same_conflict = same_request;
    same_conflict.amount = 10;
    same_conflict.digest = digest_transfer_budget(same_conflict).value();
    require_error(harness.store->transfer(same_conflict), "budget.identity_conflict",
                  "transfer command digest conflict");
    require_error(harness.store->transfer(harness.transfer_request(
                      ledger.tenant, ledger.owner, 1, p12_id, p11_id, 0)),
                  "budget.invalid_amount", "zero transfer");

    // ── Different-parent transfer: both parents move allocated_out ──────────────
    auto cross_request = harness.transfer_request(ledger.tenant, ledger.owner, 1, p22_id,
                                                  p11_id, 60);
    auto cross = require_ok(harness.store->transfer(cross_request), "cross-parent transfer");
    CHECK_FALSE(cross.replayed);
    CHECK(cross.source.node_id == p22_id);
    CHECK(cross.source.limit_amount == 140);
    CHECK(cross.source.allocated_out == 0);
    CHECK(cross.target.node_id == p11_id);
    CHECK(cross.target.limit_amount == 275);
    REQUIRE(cross.entries.size() == 4);
    CHECK(cross.entries[0].node_id == p22_id);
    CHECK(cross.entries[0].kind == BudgetEntryKind::transfer_out);
    CHECK(cross.entries[0].limit_delta == -60);
    CHECK(cross.entries[0].allocated_out_delta == 0);
    CHECK(cross.entries[0].limit_after == 140);
    CHECK(cross.entries[1].node_id == p11_id);
    CHECK(cross.entries[1].kind == BudgetEntryKind::transfer_in);
    CHECK(cross.entries[1].limit_delta == 60);
    CHECK(cross.entries[1].limit_after == 275);
    CHECK(cross.entries[2].node_id == root_id);
    CHECK(cross.entries[2].kind == BudgetEntryKind::transfer_out);
    CHECK(cross.entries[2].limit_delta == 0);
    CHECK(cross.entries[2].allocated_out_delta == -60);
    CHECK(cross.entries[2].allocated_after == 540);
    CHECK(cross.entries[3].node_id == world_id);
    CHECK(cross.entries[3].kind == BudgetEntryKind::transfer_in);
    CHECK(cross.entries[3].limit_delta == 0);
    CHECK(cross.entries[3].allocated_out_delta == 60);
    CHECK(cross.entries[3].allocated_after == 310);

    auto cross_replay = require_ok(harness.store->transfer(cross_request),
                                   "replay cross-parent transfer");
    CHECK(cross_replay.replayed);
    CHECK(cross_replay.source == cross.source);
    CHECK(cross_replay.target == cross.target);
    REQUIRE(cross_replay.entries.size() == 4);
    for (std::size_t i = 0; i < cross.entries.size(); ++i) {
        CHECK(cross_replay.entries[i] == cross.entries[i]);
    }

    // ── Structural refusals ─────────────────────────────────────────────────────
    require_error(harness.store->transfer(harness.transfer_request(
                      ledger.tenant, ledger.owner, 1, root_id, p11_id, 10)),
                  "budget.invalid_transfer", "root as source");
    require_error(harness.store->transfer(harness.transfer_request(
                      ledger.tenant, ledger.owner, 1, p11_id, root_id, 10)),
                  "budget.invalid_transfer", "root as target");
    require_error(harness.store->transfer(harness.transfer_request(
                      ledger.tenant, ledger.owner, 1, world_id, p11_id, 10)),
                  "budget.invalid_transfer", "target inside source subtree");
    require_error(harness.store->transfer(harness.transfer_request(
                      ledger.tenant, ledger.owner, 1, p11_id, world_id, 10)),
                  "budget.invalid_transfer", "source inside target subtree");
    require_error(harness.store->transfer(harness.transfer_request(
                      ledger.tenant, ledger.owner, 1, p11_id, p11_id, 10)),
                  "budget.invalid_transfer", "same endpoint");
    // p12 has nothing available (consumed + reserved are locked in place).
    require_error(harness.store->transfer(harness.transfer_request(
                      ledger.tenant, ledger.owner, 1, p12_id, p11_id, 1)),
                  "budget.insufficient_available", "consumed/reserved never move");
    // Target parent (world) has available = 400 - 310 = 90; a 91 transfer would
    // over-allocate its parent even though the source leaf still has 140 available.
    require_error(harness.store->transfer(harness.transfer_request(
                      ledger.tenant, ledger.owner, 1, p22_id, p11_id, 91)),
                  "budget.insufficient_available", "target parent funded check");
    // A reader cannot move capacity.
    const auto outsider = harness.new_id<PrincipalId>();
    require_ok(harness.store->publish_role(harness.publish_role_request(
                   ledger.tenant, ledger.owner, "auditor",
                   budget_perm_read | budget_perm_spend, 2)),
               "publish auditor role");
    require_ok(harness.store->issue_grant(harness.issue_grant_request(
                   ledger.tenant, ledger.owner, outsider, "auditor", 1)),
               "issue auditor grant");
    require_error(harness.store->transfer(harness.transfer_request(
                      ledger.tenant, outsider, 1, p22_id, p11_id, 1)),
                  "budget.permission_denied", "transfer requires allocate permission");

    // ── Usage and period report reconcile every touched head ────────────────────
    for (const auto node_id : {root_id, world_id, p11_id, p12_id, p22_id}) {
        auto usage = require_ok(harness.store->usage(harness.usage_request(
                                    ledger.tenant, ledger.owner, 1, node_id)),
                                "usage after transfer");
        CHECK(usage.reconciled);
    }
    auto report = require_ok(
        harness.store->period_report(harness.period_report_request(
            ledger.tenant, ledger.owner, 1)),
        "period report after transfer");
    CHECK(report.state == BudgetPeriodState::open);
    CHECK(report.revision == 1);
    CHECK(report.node_count == 5);
    CHECK(report.limit_total == 1850);
    CHECK(report.allocated_total == 850);
    CHECK(report.consumed_total == 10);
    CHECK(report.reserved_total == 25);
    CHECK(report.available_total == 965);
    CHECK(report.entries_scanned == 18);
    CHECK(report.reconciled);
    const auto report_total = [&](BudgetEntryKind kind) -> const BudgetEntryKindTotal* {
        for (const auto& total : report.entry_totals) {
            if (total.kind == kind) return &total;
        }
        return nullptr;
    };
    const auto* transfer_out_total = report_total(BudgetEntryKind::transfer_out);
    REQUIRE(transfer_out_total != nullptr);
    CHECK(transfer_out_total->count == 3);
    CHECK(transfer_out_total->amount == 185);
    const auto* transfer_in_total = report_total(BudgetEntryKind::transfer_in);
    REQUIRE(transfer_in_total != nullptr);
    CHECK(transfer_in_total->count == 3);
    CHECK(transfer_in_total->amount == 185);
    const auto* allocate_total = report_total(BudgetEntryKind::allocate);
    REQUIRE(allocate_total != nullptr);
    CHECK(allocate_total->count == 8);
    CHECK(allocate_total->amount == 1700);

    // ── Reclaim of a parent node is bounded by its own available remainder ──────
    // world: limit 400, allocated_out 310 -> only 90 may move back to root. Under the
    // old limit - consumed - reserved rule this would have over-claimed 400.
    require_error(harness.store->reclaim(harness.reclaim_request(
                      ledger.tenant, ledger.owner, 1, world_id, 91)),
                  "budget.insufficient_available", "reclaim parent beyond available");
    auto reclaimed_world = require_ok(harness.store->reclaim(harness.reclaim_request(
                                          ledger.tenant, ledger.owner, 1, world_id, 90)),
                                      "reclaim parent available remainder");
    CHECK(reclaimed_world.child.node_id == world_id);
    CHECK(reclaimed_world.child.limit_amount == 310);
    CHECK(reclaimed_world.child.allocated_out == 310);
    CHECK(budget_node_available(reclaimed_world.child) == 0);
    CHECK(reclaimed_world.parent.node_id == root_id);
    CHECK(reclaimed_world.parent.allocated_out == 450);
    CHECK(reclaimed_world.parent.limit_amount == 1000);
    REQUIRE(reclaimed_world.entries.size() == 2);
    CHECK(reclaimed_world.entries[0].kind == BudgetEntryKind::reclaim);
    CHECK(reclaimed_world.entries[0].limit_delta == -90);
    CHECK(reclaimed_world.entries[1].kind == BudgetEntryKind::reclaim);
    CHECK(reclaimed_world.entries[1].allocated_out_delta == -90);
    for (const auto node_id : {root_id, world_id}) {
        auto usage = require_ok(harness.store->usage(harness.usage_request(
                                    ledger.tenant, ledger.owner, 1, node_id)),
                                "usage after parent reclaim");
        CHECK(usage.reconciled);
    }
    auto report_after_reclaim = require_ok(
        harness.store->period_report(harness.period_report_request(
            ledger.tenant, ledger.owner, 1)),
        "report after parent reclaim");
    CHECK(report_after_reclaim.reconciled);
    CHECK(report_after_reclaim.limit_total == 1760);
    CHECK(report_after_reclaim.allocated_total == 760);
    CHECK(report_after_reclaim.entries_scanned == 20);
}

TEST_CASE("F4 budget PostgreSQL audits reservations and reports period reconciliation",
          "[integration][cell_pg][budget]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    BudgetHarness harness{*fixture};

    const auto ledger = open_ledger(harness);
    const BudgetNodeId root_id = ledger.opened.root.node_id;
    fund(harness, ledger, 600);
    auto allocated_world = require_ok(
        harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                         root_id, world_ref(harness), 400)),
        "allocate world");
    const BudgetNodeId world_id = allocated_world.child.node_id;
    auto allocated_leaf = require_ok(
        harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                         world_id, principal_ref(harness), 120)),
        "allocate leaf");
    const BudgetNodeId leaf_id = allocated_leaf.child.node_id;
    auto allocated_part = require_ok(
        harness.store->allocate(harness.allocate_request(ledger.tenant, ledger.owner, 1,
                                                         root_id, partition_ref(33), 150)),
        "allocate partition");
    const BudgetNodeId part_id = allocated_part.child.node_id;

    auto r1 = require_ok(harness.store->reserve(harness.reserve_request(
                             ledger.tenant, ledger.owner, 1, leaf_id, 50)),
                         "reserve r1");
    auto r2 = require_ok(harness.store->reserve(harness.reserve_request(
                             ledger.tenant, ledger.owner, 1, leaf_id, 30)),
                         "reserve r2");
    require_ok(harness.store->settle(harness.settle_request(
                   ledger.tenant, ledger.owner, 1, r2.reservation.reservation_id, 20)),
               "settle r2");
    auto r3 = require_ok(harness.store->reserve(harness.reserve_request(
                             ledger.tenant, ledger.owner, 1, part_id, 40)),
                         "reserve r3");
    require_ok(harness.store->release(harness.release_request(
                   ledger.tenant, ledger.owner, 1, r3.reservation.reservation_id)),
               "release r3");
    auto r4 = require_ok(harness.store->reserve(harness.reserve_request(
                             ledger.tenant, ledger.owner, 1, leaf_id, 10)),
                         "reserve r4");

    std::vector<BudgetReservationId> expected_ids{
        r1.reservation.reservation_id, r2.reservation.reservation_id,
        r3.reservation.reservation_id, r4.reservation.reservation_id};
    std::sort(expected_ids.begin(), expected_ids.end());

    // ── Reservation audit: ordered keyset, filters and truncation ───────────────
    auto first = require_ok(
        harness.store->list_reservations(harness.list_reservations_request(
            ledger.tenant, ledger.owner, 1)),
        "list all reservations");
    CHECK_FALSE(first.truncated);
    REQUIRE(first.reservations.size() == 4);
    for (std::size_t i = 0; i < expected_ids.size(); ++i) {
        CHECK(first.reservations[i].reservation_id == expected_ids[i]);
    }
    auto page_request = harness.list_reservations_request(ledger.tenant, ledger.owner, 1);
    page_request.limit = 2;
    auto page_one = require_ok(harness.store->list_reservations(page_request),
                               "reservations page one");
    CHECK(page_one.truncated);
    REQUIRE(page_one.reservations.size() == 2);
    CHECK(page_one.reservations[0].reservation_id == expected_ids[0]);
    CHECK(page_one.reservations[1].reservation_id == expected_ids[1]);
    page_request.after_reservation = page_one.reservations.back().reservation_id;
    auto page_two = require_ok(harness.store->list_reservations(page_request),
                               "reservations page two");
    CHECK_FALSE(page_two.truncated);
    REQUIRE(page_two.reservations.size() == 2);
    CHECK(page_two.reservations[0].reservation_id == expected_ids[2]);
    CHECK(page_two.reservations[1].reservation_id == expected_ids[3]);
    page_request.after_reservation = page_two.reservations.back().reservation_id;
    auto page_three = require_ok(harness.store->list_reservations(page_request),
                                 "reservations page three");
    CHECK_FALSE(page_three.truncated);
    CHECK(page_three.reservations.empty());

    auto reserved_request = harness.list_reservations_request(ledger.tenant, ledger.owner, 1);
    reserved_request.state = BudgetReservationState::reserved;
    auto reserved_page = require_ok(harness.store->list_reservations(reserved_request),
                                    "reserved reservations");
    REQUIRE(reserved_page.reservations.size() == 2);
    std::vector<BudgetReservationId> expected_reserved{
        r1.reservation.reservation_id, r4.reservation.reservation_id};
    std::sort(expected_reserved.begin(), expected_reserved.end());
    CHECK(reserved_page.reservations[0].reservation_id == expected_reserved[0]);
    CHECK(reserved_page.reservations[1].reservation_id == expected_reserved[1]);
    auto settled_request = harness.list_reservations_request(ledger.tenant, ledger.owner, 1);
    settled_request.state = BudgetReservationState::settled;
    auto settled_page = require_ok(harness.store->list_reservations(settled_request),
                                   "settled reservations");
    REQUIRE(settled_page.reservations.size() == 1);
    CHECK(settled_page.reservations[0].reservation_id == r2.reservation.reservation_id);
    CHECK(settled_page.reservations[0].settled_amount == std::optional<std::int64_t>{20});
    auto released_request = harness.list_reservations_request(ledger.tenant, ledger.owner, 1);
    released_request.state = BudgetReservationState::released;
    auto released_page = require_ok(harness.store->list_reservations(released_request),
                                    "released reservations");
    REQUIRE(released_page.reservations.size() == 1);
    CHECK(released_page.reservations[0].reservation_id == r3.reservation.reservation_id);
    auto leaf_request = harness.list_reservations_request(ledger.tenant, ledger.owner, 1);
    leaf_request.node = leaf_id;
    auto leaf_page = require_ok(harness.store->list_reservations(leaf_request),
                                "leaf reservations");
    REQUIRE(leaf_page.reservations.size() == 3);
    auto empty_request = harness.list_reservations_request(ledger.tenant, ledger.owner, 1);
    empty_request.node = part_id;
    empty_request.state = BudgetReservationState::reserved;
    auto empty_page = require_ok(harness.store->list_reservations(empty_request),
                                 "combined filter");
    CHECK(empty_page.reservations.empty());
    CHECK_FALSE(empty_page.truncated);

    auto bound_request = harness.list_reservations_request(ledger.tenant, ledger.owner, 1);
    bound_request.limit = 0;
    require_error(harness.store->list_reservations(bound_request), "budget.invalid_page",
                  "reservation page zero");
    bound_request = harness.list_reservations_request(ledger.tenant, ledger.owner, 1);
    bound_request.limit = max_budget_reservation_page + 1;
    require_error(harness.store->list_reservations(bound_request), "budget.invalid_page",
                  "reservation page above bound");
    bound_request = harness.list_reservations_request(ledger.tenant, ledger.owner, 1);
    bound_request.after_reservation = BudgetReservationId{};
    require_error(harness.store->list_reservations(bound_request), "budget.invalid_cursor",
                  "reservation nil cursor");
    auto denied_request = harness.list_reservations_request(
        ledger.tenant, harness.new_id<PrincipalId>(), 1);
    require_error(harness.store->list_reservations(denied_request),
                  "budget.permission_denied", "reservation audit needs read");

    // ── Period report: bounded totals across every head and journal entry ───────
    auto report = require_ok(
        harness.store->period_report(harness.period_report_request(
            ledger.tenant, ledger.owner, 1)),
        "period report");
    CHECK(report.tenant == ledger.tenant);
    CHECK(report.unit == std::string{kUnit});
    CHECK(report.period_no == 1);
    CHECK(report.state == BudgetPeriodState::open);
    CHECK(report.revision == 1);
    CHECK(report.node_count == 4);
    CHECK(report.limit_total == 1270);
    CHECK(report.allocated_total == 670);
    CHECK(report.consumed_total == 20);
    CHECK(report.reserved_total == 60);
    CHECK(report.available_total == 520);
    CHECK(report.entries_scanned == 13);
    CHECK(report.reconciled);
    const auto report_total = [&](BudgetEntryKind kind) -> const BudgetEntryKindTotal* {
        for (const auto& total : report.entry_totals) {
            if (total.kind == kind) return &total;
        }
        return nullptr;
    };
    const auto* reserve_total = report_total(BudgetEntryKind::reserve);
    REQUIRE(reserve_total != nullptr);
    CHECK(reserve_total->count == 4);
    CHECK(reserve_total->amount == 130);
    const auto* settle_total = report_total(BudgetEntryKind::settle);
    REQUIRE(settle_total != nullptr);
    CHECK(settle_total->count == 1);
    CHECK(settle_total->amount == 20);
    const auto* release_total = report_total(BudgetEntryKind::release);
    REQUIRE(release_total != nullptr);
    CHECK(release_total->count == 1);
    CHECK(release_total->amount == 40);
    const auto* allocate_total = report_total(BudgetEntryKind::allocate);
    REQUIRE(allocate_total != nullptr);
    CHECK(allocate_total->count == 6);
    CHECK(allocate_total->amount == 1340);

    require_error(harness.store->period_report(harness.period_report_request(
                      ledger.tenant, ledger.owner, 2)),
                  "budget.period_not_found", "report missing period");
    auto report_denied = harness.period_report_request(
        ledger.tenant, harness.new_id<PrincipalId>(), 1);
    require_error(harness.store->period_report(report_denied), "budget.permission_denied",
                  "report needs read");

    // Offset two heads by +1 / -1: aggregate totals stay equal to the journal, but
    // per-node agreement breaks, so the report must still refuse to reconcile.
    world_pg::Args bump_world;
    bump_world.id(ledger.tenant);
    bump_world.add(kUnit);
    bump_world.integer(1);
    bump_world.id(world_id);
    world_pg::Args bump_leaf;
    bump_leaf.id(ledger.tenant);
    bump_leaf.add(kUnit);
    bump_leaf.integer(1);
    bump_leaf.id(leaf_id);
    cell_pg::sql(fixture->conn,
        "UPDATE oly_cell.budget_nodes SET limit_amount = limit_amount + 1, "
        "revision = revision + 1 WHERE tenant_id = $1 AND unit = $2 AND period_no = $3 "
        "AND node_id = $4", bump_world);
    cell_pg::sql(fixture->conn,
        "UPDATE oly_cell.budget_nodes SET limit_amount = limit_amount - 1, "
        "revision = revision + 1 WHERE tenant_id = $1 AND unit = $2 AND period_no = $3 "
        "AND node_id = $4", bump_leaf);
    auto tampered = require_ok(
        harness.store->period_report(harness.period_report_request(
            ledger.tenant, ledger.owner, 1)),
        "report after offsetting tamper");
    CHECK(tampered.limit_total == report.limit_total);
    CHECK(tampered.available_total == report.available_total);
    CHECK_FALSE(tampered.reconciled);
    auto world_usage = require_ok(harness.store->usage(harness.usage_request(
                                      ledger.tenant, ledger.owner, 1, world_id)),
                                  "world usage after tamper");
    CHECK_FALSE(world_usage.reconciled);
    auto leaf_usage = require_ok(harness.store->usage(harness.usage_request(
                                     ledger.tenant, ledger.owner, 1, leaf_id)),
                                 "leaf usage after tamper");
    CHECK_FALSE(leaf_usage.reconciled);
    auto root_usage = require_ok(harness.store->usage(harness.usage_request(
                                     ledger.tenant, ledger.owner, 1, root_id)),
                                 "root usage unaffected by leaf tamper");
    CHECK(root_usage.reconciled);
}
