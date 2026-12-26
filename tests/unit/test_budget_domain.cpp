// OLY · budget: pure domain tests for the F4 accounting slice.
//
// Everything here runs without a database, clock or network: vocabulary mapping,
// tenant-scoped validation, canonical digests, deterministic identities, the period
// state machine and integer tree algebra. Tagged [budget] so the regular CTest shards
// pick it up without OLY_PG_DSN.
#include <oly/budget/budget.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace oly;
using namespace oly::budget;

namespace {

// ── Fixtures ───────────────────────────────────────────────────────────────

template <typename Id>
Id make_id(std::uint32_t n) {
    Ulid::Bytes bytes{};
    for (std::size_t i = 0; i != 4; ++i) {
        bytes[15 - i] = static_cast<std::byte>(n & 0xffu);
        n >>= 8;
    }
    return Id::from_bytes(bytes);
}

ContentId content_fill(unsigned char fill) {
    std::array<std::byte, 32> bytes{};
    bytes.fill(static_cast<std::byte>(fill));
    return ContentId::from_bytes(bytes);
}

cell::TenantId tenant_a() { return make_id<cell::TenantId>(0x101); }
cell::TenantId tenant_b() { return make_id<cell::TenantId>(0x102); }
cell::StreamId control_stream() { return make_id<cell::StreamId>(0x201); }
cell::StreamId other_stream() { return make_id<cell::StreamId>(0x202); }
PrincipalId principal_a() { return make_id<PrincipalId>(0x301); }
PrincipalId principal_b() { return make_id<PrincipalId>(0x302); }
CommandId command_a() { return make_id<CommandId>(0x401); }
CommandId command_b() { return make_id<CommandId>(0x402); }
world::WorldId world_a() { return make_id<world::WorldId>(0x501); }
world::WorldId world_b() { return make_id<world::WorldId>(0x502); }
BudgetPeriodId period_a() { return make_id<BudgetPeriodId>(0x601); }
BudgetPeriodId period_b() { return make_id<BudgetPeriodId>(0x602); }
BudgetNodeId node_a() { return make_id<BudgetNodeId>(0x701); }
BudgetNodeId node_b() { return make_id<BudgetNodeId>(0x702); }
BudgetReservationId reservation_a() { return make_id<BudgetReservationId>(0x801); }
BudgetReservationId reservation_b() { return make_id<BudgetReservationId>(0x802); }
BudgetGrantId grant_a() { return make_id<BudgetGrantId>(0x901); }
BudgetGrantId grant_b() { return make_id<BudgetGrantId>(0x902); }

cell::CommandKey command_key(std::string_view action, cell::TenantId tenant = tenant_a(),
                             PrincipalId principal = principal_a(),
                             CommandId command = command_a(),
                             cell::StreamId stream = control_stream()) {
    return cell::CommandKey{cell::StreamKey{tenant, stream}, principal, std::string(action),
                            command};
}

cell::CommandIdentity identity_for(std::string_view action, cell::TenantId tenant = tenant_a(),
                                   PrincipalId principal = principal_a(),
                                   CommandId command = command_a()) {
    cell::CommandIdentity identity;
    identity.format = cell::command_identity_version;
    identity.key = command_key(action, tenant, principal, command);
    identity.issuer_generation = cell::Generation{3};
    identity.issued_at = cell::UnixMillis{1'000};
    identity.admission_until = cell::UnixMillis{2'000};
    identity.authentication = content_fill(0xa5u);
    return identity;
}

cell::RequestDigest require_digest(Result<cell::RequestDigest> computed) {
    REQUIRE(computed.has_value());
    return *computed;
}

template <typename T>
void check_error(const Result<T>& result, const char* code) {
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == code);
}

std::int64_t checked_add(std::int64_t base, std::int64_t delta) {
    auto result = budget_checked_add(base, delta);
    REQUIRE(result.has_value());
    return *result;
}

std::int64_t checked_sub(std::int64_t base, std::int64_t delta) {
    auto result = budget_checked_sub(base, delta);
    REQUIRE(result.has_value());
    return *result;
}

BudgetNodeView node_view(std::int64_t limit_amount, std::int64_t allocated_out,
                         std::int64_t consumed, std::int64_t reserved,
                         BudgetNodeKind kind = BudgetNodeKind::principal) {
    BudgetNodeView node;
    node.kind = kind;
    node.limit_amount = limit_amount;
    node.allocated_out = allocated_out;
    node.consumed = consumed;
    node.reserved = reserved;
    return node;
}

// ── Request fixtures (each one carries the digest its validator re-checks) ─

OpenBudgetPeriodRequest open_request() {
    OpenBudgetPeriodRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.starts_at_ms = 1'000;
    request.ends_at_ms = 2'000;
    request.carryover_policy = BudgetCarryoverPolicy::carry;
    request.identity = identity_for(budget_action_open_period);
    request.digest = require_digest(digest_open_budget_period(request));
    return request;
}

BeginCloseBudgetPeriodRequest begin_close_request() {
    BeginCloseBudgetPeriodRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.identity = identity_for(budget_action_begin_close);
    request.digest = require_digest(digest_begin_close_budget_period(request));
    return request;
}

CloseBudgetPeriodRequest close_request() {
    CloseBudgetPeriodRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.identity = identity_for(budget_action_close_period);
    request.digest = require_digest(digest_close_budget_period(request));
    return request;
}

GrantBudgetRequest grant_request() {
    GrantBudgetRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.amount = 500;
    request.source_ref = "entitlement-42";
    request.identity = identity_for(budget_action_grant);
    request.digest = require_digest(digest_grant_budget(request));
    return request;
}

DowngradeBudgetRequest downgrade_request() {
    DowngradeBudgetRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.amount = 100;
    request.identity = identity_for(budget_action_downgrade);
    request.digest = require_digest(digest_downgrade_budget(request));
    return request;
}

AllocateBudgetRequest allocate_request() {
    AllocateBudgetRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.parent_node = node_a();
    request.child.kind = BudgetNodeKind::world;
    request.child.world = world_a();
    request.amount = 50;
    request.identity = identity_for(budget_action_allocate);
    request.digest = require_digest(digest_allocate_budget(request));
    return request;
}

ReclaimBudgetRequest reclaim_request() {
    ReclaimBudgetRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.node = node_a();
    request.amount = 25;
    request.identity = identity_for(budget_action_reclaim);
    request.digest = require_digest(digest_reclaim_budget(request));
    return request;
}

TransferBudgetRequest transfer_request() {
    TransferBudgetRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.source_node = node_a();
    request.target_node = node_b();
    request.amount = 25;
    request.identity = identity_for(budget_action_transfer);
    request.digest = require_digest(digest_transfer_budget(request));
    return request;
}

ReserveBudgetRequest reserve_request() {
    ReserveBudgetRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.node = node_a();
    request.amount = 40;
    request.expires_at_ms = 5'000;
    request.identity = identity_for(budget_action_reserve);
    request.digest = require_digest(digest_reserve_budget(request));
    return request;
}

SettleBudgetRequest settle_request() {
    SettleBudgetRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.reservation = reservation_a();
    request.actual_amount = 30;
    request.identity = identity_for(budget_action_settle);
    request.digest = require_digest(digest_settle_budget(request));
    return request;
}

ReleaseBudgetRequest release_request() {
    ReleaseBudgetRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.reservation = reservation_a();
    request.identity = identity_for(budget_action_release);
    request.digest = require_digest(digest_release_budget(request));
    return request;
}

ExpireBudgetReservationRequest expire_request() {
    ExpireBudgetReservationRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.reservation = reservation_b();
    request.identity = identity_for(budget_action_expire);
    request.digest = require_digest(digest_expire_budget(request));
    return request;
}

ListDueBudgetReservationsRequest list_due_request() {
    ListDueBudgetReservationsRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.limit = 8;
    request.actor = principal_a();
    return request;
}

PublishBudgetRoleRequest publish_role_request() {
    PublishBudgetRoleRequest request;
    request.tenant = tenant_a();
    request.role_name = "budget.reader";
    request.permissions = budget_perm_read | budget_perm_allocate;
    request.max_delegation_depth = 2;
    request.identity = identity_for(budget_action_publish_role);
    request.digest = require_digest(digest_publish_budget_role(request));
    return request;
}

IssueBudgetGrantRequest issue_grant_request() {
    IssueBudgetGrantRequest request;
    request.tenant = tenant_a();
    request.principal = principal_b();
    request.role_name = "budget.reader";
    request.role_revision = 1;
    request.extra_permissions = budget_perm_spend;
    request.parent_grant = std::nullopt;
    request.expires_at_ms = std::nullopt;
    request.identity = identity_for(budget_action_issue_grant);
    request.digest = require_digest(digest_issue_budget_grant(request));
    return request;
}

RevokeBudgetGrantRequest revoke_grant_request() {
    RevokeBudgetGrantRequest request;
    request.tenant = tenant_a();
    request.grant = grant_a();
    request.identity = identity_for(budget_action_revoke_grant);
    request.digest = require_digest(digest_revoke_budget_grant(request));
    return request;
}

AddBudgetOwnerRequest add_owner_request() {
    AddBudgetOwnerRequest request;
    request.tenant = tenant_a();
    request.principal = principal_b();
    request.identity = identity_for(budget_action_add_owner);
    request.digest = require_digest(digest_add_budget_owner(request));
    return request;
}

RemoveBudgetOwnerRequest remove_owner_request() {
    RemoveBudgetOwnerRequest request;
    request.tenant = tenant_a();
    request.principal = principal_b();
    request.identity = identity_for(budget_action_remove_owner);
    request.digest = require_digest(digest_remove_budget_owner(request));
    return request;
}

ListBudgetEntriesRequest list_entries_request() {
    ListBudgetEntriesRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.node = std::nullopt;
    request.limit = 16;
    request.after_at_ms = std::nullopt;
    request.after_entry = std::nullopt;
    request.actor = principal_a();
    return request;
}

ListBudgetNodesRequest list_nodes_request() {
    ListBudgetNodesRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.kind = std::nullopt;
    request.parent_node = std::nullopt;
    request.limit = 32;
    request.after_node = std::nullopt;
    request.actor = principal_a();
    return request;
}

ListBudgetPeriodsRequest list_periods_request() {
    ListBudgetPeriodsRequest request;
    request.tenant = tenant_a();
    request.unit = std::nullopt;
    request.limit = 8;
    request.after_period_no = std::nullopt;
    request.actor = principal_a();
    return request;
}

ListBudgetReservationsRequest list_reservations_request() {
    ListBudgetReservationsRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.state = std::nullopt;
    request.node = std::nullopt;
    request.limit = 16;
    request.after_reservation = std::nullopt;
    request.actor = principal_a();
    return request;
}

BudgetPeriodReportRequest period_report_request() {
    BudgetPeriodReportRequest request;
    request.tenant = tenant_a();
    request.unit = "credit";
    request.period_no = 3;
    request.actor = principal_a();
    return request;
}

} // namespace

// ── Vocabulary ─────────────────────────────────────────────────────────────

TEST_CASE("Budget vocabulary names round-trip and reject unknown input", "[budget]") {
    SECTION("node kinds") {
        CHECK(std::string_view(budget_node_kind_name(BudgetNodeKind::tenant)) ==
              budget_node_kind_tenant);
        CHECK(std::string_view(budget_node_kind_name(BudgetNodeKind::world)) ==
              budget_node_kind_world);
        CHECK(std::string_view(budget_node_kind_name(BudgetNodeKind::principal)) ==
              budget_node_kind_principal);
        CHECK(std::string_view(budget_node_kind_name(BudgetNodeKind::partition)) ==
              budget_node_kind_partition);
        for (const auto kind : {BudgetNodeKind::tenant, BudgetNodeKind::world,
                                BudgetNodeKind::principal, BudgetNodeKind::partition}) {
            const auto round = budget_node_kind_from_name(budget_node_kind_name(kind));
            REQUIRE(round.has_value());
            CHECK(*round == kind);
        }
        CHECK_FALSE(budget_node_kind_from_name("").has_value());
        CHECK_FALSE(budget_node_kind_from_name("Tenant").has_value());
        CHECK_FALSE(budget_node_kind_from_name("tenant ").has_value());
        CHECK(std::string_view(budget_node_kind_name(static_cast<BudgetNodeKind>(9))).empty());
    }
    SECTION("period states") {
        CHECK(std::string_view(budget_period_state_name(BudgetPeriodState::open)) == "open");
        CHECK(std::string_view(budget_period_state_name(BudgetPeriodState::closing)) ==
              "closing");
        CHECK(std::string_view(budget_period_state_name(BudgetPeriodState::closed)) == "closed");
        for (const auto state : {BudgetPeriodState::open, BudgetPeriodState::closing,
                                 BudgetPeriodState::closed}) {
            const auto round = budget_period_state_from_name(budget_period_state_name(state));
            REQUIRE(round.has_value());
            CHECK(*round == state);
        }
        CHECK_FALSE(budget_period_state_from_name("Open").has_value());
        CHECK_FALSE(budget_period_state_from_name("archived").has_value());
        CHECK(std::string_view(budget_period_state_name(static_cast<BudgetPeriodState>(4)))
                  .empty());
    }
    SECTION("carryover policies") {
        CHECK(std::string_view(budget_carryover_policy_name(BudgetCarryoverPolicy::none)) ==
              "none");
        CHECK(std::string_view(budget_carryover_policy_name(BudgetCarryoverPolicy::carry)) ==
              "carry");
        CHECK(budget_carryover_policy_from_name("none") == BudgetCarryoverPolicy::none);
        CHECK(budget_carryover_policy_from_name("carry") == BudgetCarryoverPolicy::carry);
        CHECK_FALSE(budget_carryover_policy_from_name("carried").has_value());
        CHECK(std::string_view(
                  budget_carryover_policy_name(static_cast<BudgetCarryoverPolicy>(0)))
                  .empty());
    }
    SECTION("reservation states") {
        CHECK(std::string_view(budget_reservation_state_name(BudgetReservationState::reserved)) ==
              "reserved");
        CHECK(std::string_view(budget_reservation_state_name(BudgetReservationState::settled)) ==
              "settled");
        CHECK(std::string_view(budget_reservation_state_name(BudgetReservationState::released)) ==
              "released");
        CHECK(std::string_view(budget_reservation_state_name(BudgetReservationState::expired)) ==
              "expired");
        for (const auto state : {BudgetReservationState::reserved,
                                 BudgetReservationState::settled,
                                 BudgetReservationState::released,
                                 BudgetReservationState::expired}) {
            const auto round =
                budget_reservation_state_from_name(budget_reservation_state_name(state));
            REQUIRE(round.has_value());
            CHECK(*round == state);
        }
        CHECK_FALSE(budget_reservation_state_from_name("Expired").has_value());
    }
    SECTION("expiry policies") {
        CHECK(std::string_view(budget_expiry_policy_name(BudgetExpiryPolicy::manual)) ==
              "manual");
        CHECK(std::string_view(budget_expiry_policy_name(BudgetExpiryPolicy::lease)) ==
              "lease");
        CHECK(budget_expiry_policy_from_name("manual") == BudgetExpiryPolicy::manual);
        CHECK(budget_expiry_policy_from_name("lease") == BudgetExpiryPolicy::lease);
        CHECK_FALSE(budget_expiry_policy_from_name("expires").has_value());
        CHECK(std::string_view(budget_expiry_policy_name(static_cast<BudgetExpiryPolicy>(0)))
                  .empty());
    }
    SECTION("entry kinds") {
        for (const auto kind :
             {BudgetEntryKind::grant, BudgetEntryKind::allocate, BudgetEntryKind::reclaim,
              BudgetEntryKind::reserve, BudgetEntryKind::release, BudgetEntryKind::settle,
              BudgetEntryKind::carry_out, BudgetEntryKind::carry_in,
              BudgetEntryKind::downgrade, BudgetEntryKind::forfeit,
              BudgetEntryKind::transfer_out, BudgetEntryKind::transfer_in,
              BudgetEntryKind::expire}) {
            const char* name = budget_entry_kind_name(kind);
            REQUIRE(name != nullptr);
            CHECK(!std::string_view(name).empty());
            CHECK(budget_entry_kind_from_name(name) == kind);
        }
        CHECK(std::string_view(budget_entry_kind_name(BudgetEntryKind::carry_out)) ==
              "carry_out");
        CHECK(std::string_view(budget_entry_kind_name(BudgetEntryKind::downgrade)) ==
              "downgrade");
        CHECK(std::string_view(budget_entry_kind_name(BudgetEntryKind::transfer_out)) ==
              "transfer_out");
        CHECK(std::string_view(budget_entry_kind_name(BudgetEntryKind::transfer_in)) ==
              "transfer_in");
        CHECK(std::string_view(budget_entry_kind_name(BudgetEntryKind::expire)) ==
              "expire");
        CHECK_FALSE(budget_entry_kind_from_name("carry").has_value());
        CHECK_FALSE(budget_entry_kind_from_name("transfer").has_value());
        CHECK_FALSE(budget_entry_kind_from_name("Grant").has_value());
    }
}

// ── Bounded vocabulary ────────────────────────────────────────────────────

TEST_CASE("Budget units accept the documented alphabet only", "[budget]") {
    CHECK(valid_budget_unit("credit"));
    CHECK(valid_budget_unit("token"));
    CHECK(valid_budget_unit("a"));
    CHECK(valid_budget_unit("0abc"));
    CHECK(valid_budget_unit("a.b-c_1"));
    CHECK(valid_budget_unit(std::string(max_budget_unit_bytes, 'a')));
    CHECK_FALSE(valid_budget_unit(""));
    CHECK_FALSE(valid_budget_unit(std::string(max_budget_unit_bytes + 1, 'a')));
    CHECK_FALSE(valid_budget_unit("Credit"));
    CHECK_FALSE(valid_budget_unit(" credit"));
    CHECK_FALSE(valid_budget_unit("a b"));
    CHECK_FALSE(valid_budget_unit("_a"));
    CHECK_FALSE(valid_budget_unit(".a"));
    CHECK_FALSE(valid_budget_unit("-a"));
    CHECK_FALSE(valid_budget_unit(std::string_view("a\0b", 3)));
    CHECK_FALSE(valid_budget_unit("credit\n"));
}

TEST_CASE("Budget role names follow the world grammar and reserve owner", "[budget]") {
    CHECK(valid_budget_role_name("admin"));
    CHECK(valid_budget_role_name("budget.reader"));
    CHECK(valid_budget_role_name("a1"));
    CHECK(valid_budget_role_name(std::string(max_budget_role_name_bytes, 'a')));
    CHECK_FALSE(valid_budget_role_name(std::string(max_budget_role_name_bytes + 1, 'a')));
    CHECK_FALSE(valid_budget_role_name(""));
    CHECK_FALSE(valid_budget_role_name("owner"));
    CHECK_FALSE(valid_budget_role_name("Owner"));
    CHECK_FALSE(valid_budget_role_name("1abc"));
    CHECK_FALSE(valid_budget_role_name("_a"));
    CHECK_FALSE(valid_budget_role_name("a b"));
    CHECK_FALSE(valid_budget_role_name(std::string_view("a\0b", 3)));
    CHECK_FALSE(valid_budget_role_name("ADMIN"));
}

TEST_CASE("Budget permission masks admit only defined non-zero bit sets", "[budget]") {
    CHECK(is_known_budget_permission_mask(0));
    CHECK(is_known_budget_permission_mask(budget_all_permissions));
    CHECK(valid_budget_permission_mask(budget_perm_read));
    CHECK(valid_budget_permission_mask(budget_perm_read | budget_perm_allocate));
    CHECK(valid_budget_permission_mask(budget_perm_read | budget_perm_allocate |
                                       budget_perm_spend | budget_perm_manage_periods |
                                       budget_perm_manage_grants | budget_perm_manage_owners));
    CHECK(valid_budget_permission_mask(budget_all_permissions));
    CHECK_FALSE(valid_budget_permission_mask(0));
    CHECK_FALSE(valid_budget_permission_mask(1ull << 1));
    CHECK_FALSE(valid_budget_permission_mask(1ull << 7));
    CHECK_FALSE(valid_budget_permission_mask(1ull << 13));
    CHECK_FALSE(valid_budget_permission_mask(1ull << 62));
    CHECK_FALSE(valid_budget_permission_mask(1ull << 63));
    CHECK_FALSE(valid_budget_permission_mask(budget_perm_read | (1ull << 62)));
    CHECK_FALSE(is_known_budget_permission_mask(1ull << 62));
    CHECK_FALSE(is_known_budget_permission_mask(1ull << 63));
    CHECK(budget_owner_implicit_permissions == budget_all_permissions);
}

// ── Node references and tree shape ────────────────────────────────────────

TEST_CASE("Budget node references name exactly one resource", "[budget]") {
    BudgetNodeRef tenant_node;
    CHECK(validate_budget_node_ref(tenant_node).has_value());

    BudgetNodeRef world_node;
    world_node.kind = BudgetNodeKind::world;
    world_node.world = world_a();
    CHECK(validate_budget_node_ref(world_node).has_value());

    BudgetNodeRef principal_node;
    principal_node.kind = BudgetNodeKind::principal;
    principal_node.principal = principal_a();
    CHECK(validate_budget_node_ref(principal_node).has_value());

    BudgetNodeRef partition_node;
    partition_node.kind = BudgetNodeKind::partition;
    CHECK(validate_budget_node_ref(partition_node).has_value()); // partition 0 is valid
    partition_node.partition_id = static_cast<std::int32_t>(cell::virtual_partition_count) - 1;
    CHECK(validate_budget_node_ref(partition_node).has_value());

    auto extra = tenant_node;
    extra.world = world_a();
    check_error(validate_budget_node_ref(extra), "budget.invalid_node_ref");

    auto missing_world = world_node;
    missing_world.world = world::WorldId{};
    check_error(validate_budget_node_ref(missing_world), "budget.invalid_node_ref");

    auto world_with_principal = world_node;
    world_with_principal.principal = principal_a();
    check_error(validate_budget_node_ref(world_with_principal), "budget.invalid_node_ref");

    auto world_with_partition = world_node;
    world_with_partition.partition_id = 4;
    check_error(validate_budget_node_ref(world_with_partition), "budget.invalid_node_ref");

    auto missing_principal = principal_node;
    missing_principal.principal = PrincipalId{};
    check_error(validate_budget_node_ref(missing_principal), "budget.invalid_node_ref");

    auto principal_with_world = principal_node;
    principal_with_world.world = world_a();
    check_error(validate_budget_node_ref(principal_with_world), "budget.invalid_node_ref");

    auto negative_partition = partition_node;
    negative_partition.partition_id = -1;
    check_error(validate_budget_node_ref(negative_partition), "budget.invalid_node_ref");

    auto oversized_partition = partition_node;
    oversized_partition.partition_id = static_cast<std::int32_t>(cell::virtual_partition_count);
    check_error(validate_budget_node_ref(oversized_partition), "budget.invalid_node_ref");

    auto partition_with_world = partition_node;
    partition_with_world.world = world_a();
    check_error(validate_budget_node_ref(partition_with_world), "budget.invalid_node_ref");

    auto unknown_kind = tenant_node;
    unknown_kind.kind = static_cast<BudgetNodeKind>(77);
    check_error(validate_budget_node_ref(unknown_kind), "budget.invalid_node_ref");
}

TEST_CASE("Budget parent/child kind matrix is top-down only", "[budget]") {
    const std::array<BudgetNodeKind, 4> kinds{BudgetNodeKind::tenant, BudgetNodeKind::world,
                                              BudgetNodeKind::principal,
                                              BudgetNodeKind::partition};
    for (const auto parent : kinds) {
        for (const auto child : kinds) {
            const bool expected =
                (parent == BudgetNodeKind::tenant &&
                 (child == BudgetNodeKind::world || child == BudgetNodeKind::principal ||
                  child == BudgetNodeKind::partition)) ||
                (parent == BudgetNodeKind::world &&
                 (child == BudgetNodeKind::principal || child == BudgetNodeKind::partition));
            CHECK(budget_parent_kind_allows(parent, child) == expected);
        }
    }
    CHECK(budget_parent_kind_allows(BudgetNodeKind::tenant, BudgetNodeKind::world));
    CHECK(budget_parent_kind_allows(BudgetNodeKind::tenant, BudgetNodeKind::principal));
    CHECK(budget_parent_kind_allows(BudgetNodeKind::tenant, BudgetNodeKind::partition));
    CHECK(budget_parent_kind_allows(BudgetNodeKind::world, BudgetNodeKind::principal));
    CHECK(budget_parent_kind_allows(BudgetNodeKind::world, BudgetNodeKind::partition));
    CHECK_FALSE(budget_parent_kind_allows(BudgetNodeKind::principal, BudgetNodeKind::world));
    CHECK_FALSE(budget_parent_kind_allows(BudgetNodeKind::partition, BudgetNodeKind::world));
    CHECK_FALSE(budget_parent_kind_allows(BudgetNodeKind::tenant, BudgetNodeKind::tenant));
    CHECK_FALSE(budget_parent_kind_allows(BudgetNodeKind::world, BudgetNodeKind::world));
}

TEST_CASE("Budget period state machine is one-way open -> closing -> closed", "[budget]") {
    CHECK(budget_period_transition_allowed(BudgetPeriodState::open, BudgetPeriodState::closing));
    CHECK(budget_period_transition_allowed(BudgetPeriodState::closing,
                                           BudgetPeriodState::closed));
    CHECK_FALSE(
        budget_period_transition_allowed(BudgetPeriodState::open, BudgetPeriodState::closed));
    CHECK_FALSE(
        budget_period_transition_allowed(BudgetPeriodState::open, BudgetPeriodState::open));
    CHECK_FALSE(budget_period_transition_allowed(BudgetPeriodState::closing,
                                                 BudgetPeriodState::closing));
    CHECK_FALSE(
        budget_period_transition_allowed(BudgetPeriodState::closed, BudgetPeriodState::closed));
    CHECK_FALSE(budget_period_transition_allowed(BudgetPeriodState::closing,
                                                 BudgetPeriodState::open));
    CHECK_FALSE(budget_period_transition_allowed(BudgetPeriodState::closed,
                                                 BudgetPeriodState::open));
    CHECK_FALSE(budget_period_transition_allowed(BudgetPeriodState::closed,
                                                 BudgetPeriodState::closing));
    CHECK_FALSE(budget_period_transition_allowed(static_cast<BudgetPeriodState>(9),
                                                 BudgetPeriodState::closing));
}

// ── Integer algebra ───────────────────────────────────────────────────────

TEST_CASE("Checked budget arithmetic rejects int64 overflow", "[budget]") {
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min();

    CHECK(checked_add(0, 0) == 0);
    CHECK(checked_add(5, 7) == 12);
    CHECK(checked_add(-5, -7) == -12);
    CHECK(checked_add(maximum, 0) == maximum);
    CHECK(checked_add(maximum, -1) == maximum - 1);
    CHECK(checked_add(minimum, 0) == minimum);
    CHECK(checked_add(minimum + 1, -1) == minimum);
    CHECK(checked_add(minimum, maximum) == -1);
    check_error(budget_checked_add(maximum, 1), "budget.amount_overflow");
    check_error(budget_checked_add(maximum, maximum), "budget.amount_overflow");
    check_error(budget_checked_add(minimum, -1), "budget.amount_overflow");
    check_error(budget_checked_add(minimum, minimum), "budget.amount_overflow");

    CHECK(checked_sub(0, 0) == 0);
    CHECK(checked_sub(7, 5) == 2);
    CHECK(checked_sub(5, 7) == -2);
    CHECK(checked_sub(maximum, 0) == maximum);
    CHECK(checked_sub(maximum, 1) == maximum - 1);
    CHECK(checked_sub(minimum, 0) == minimum);
    CHECK(checked_sub(minimum, -1) == minimum + 1);
    check_error(budget_checked_sub(minimum, 1), "budget.amount_overflow");
    check_error(budget_checked_sub(minimum, maximum), "budget.amount_overflow");
    check_error(budget_checked_sub(maximum, -1), "budget.amount_overflow");
    check_error(budget_checked_sub(maximum, minimum), "budget.amount_overflow");
}

TEST_CASE("Budget node totals keep the non-negative committed invariant", "[budget]") {
    CHECK(validate_budget_node_totals(100, 10, 20, 30).has_value());
    CHECK(validate_budget_node_totals(100, 40, 30, 30).has_value()); // exactly at the limit
    CHECK(validate_budget_node_totals(0, 0, 0, 0).has_value());
    CHECK(validate_budget_node_totals(std::numeric_limits<std::int64_t>::max(),
                                      std::numeric_limits<std::int64_t>::max(), 0, 0)
              .has_value());
    check_error(validate_budget_node_totals(-1, 0, 0, 0), "budget.invalid_node_totals");
    check_error(validate_budget_node_totals(10, -1, 0, 0), "budget.invalid_node_totals");
    check_error(validate_budget_node_totals(10, 0, -1, 0), "budget.invalid_node_totals");
    check_error(validate_budget_node_totals(10, 0, 0, -1), "budget.invalid_node_totals");
    check_error(validate_budget_node_totals(10, 10, 1, 0), "budget.node_overcommitted");
    check_error(validate_budget_node_totals(10, 0, 6, 6), "budget.node_overcommitted");
    check_error(validate_budget_node_totals(std::numeric_limits<std::int64_t>::max(),
                                            std::numeric_limits<std::int64_t>::max(), 1, 0),
                "budget.amount_overflow");
    check_error(validate_budget_node_totals(std::numeric_limits<std::int64_t>::max(),
                                            std::numeric_limits<std::int64_t>::max(),
                                            std::numeric_limits<std::int64_t>::max(), 0),
                "budget.amount_overflow");
}

TEST_CASE("Available, reclaimable and carryover amounts are exact", "[budget]") {
    const auto node = node_view(100, 20, 30, 10);
    CHECK(budget_node_available(node) == 40);
    CHECK(budget_node_available(node_view(10, 0, 0, 0)) == 10);
    CHECK(budget_node_available(node_view(10, 0, 10, 0)) == 0);
    CHECK(budget_node_available(node_view(10, 5, 5, 0)) == 0);
    CHECK(budget_node_available(node_view(0, 0, 0, 0)) == 0);

    // Reclaim only moves the node's available remainder (limit - allocated_out -
    // consumed - reserved): allocations to children must stay covered by the node's
    // limit, and consumed/in-flight amounts never move back up the tree.
    auto reclaimable = budget_reclaimable(node);
    REQUIRE(reclaimable.has_value());
    CHECK(*reclaimable == 40);
    CHECK(*reclaimable == budget_node_available(node));
    auto reclaimable_no_alloc = budget_reclaimable(node_view(100, 0, 30, 10));
    REQUIRE(reclaimable_no_alloc.has_value());
    CHECK(*reclaimable_no_alloc == 60);
    auto reclaimable_none = budget_reclaimable(node_view(100, 0, 70, 30));
    REQUIRE(reclaimable_none.has_value());
    CHECK(*reclaimable_none == 0);
    CHECK(*reclaimable_none == budget_node_available(node_view(100, 0, 70, 30)));
    auto child_full = budget_reclaimable(node_view(100, 100, 0, 0));
    REQUIRE(child_full.has_value());
    CHECK(*child_full == 0);
    auto child_partial = budget_reclaimable(node_view(100, 60, 20, 10));
    REQUIRE(child_partial.has_value());
    CHECK(*child_partial == 10);
    check_error(budget_reclaimable(node_view(100, 0, 70, 31)),
                "budget.node_overcommitted");
    check_error(budget_reclaimable(node_view(100, 0, -1, 0)),
                "budget.invalid_node_totals");

    // Carryover is the tenant root's own unallocated remainder; child allocations are
    // period-scoped and a non-root view contributes zero instead of an error.
    auto root = node_view(100, 20, 30, 10, BudgetNodeKind::tenant);
    auto carry = budget_carryover_amount(root);
    REQUIRE(carry.has_value());
    CHECK(*carry == 40);
    auto empty_carry = budget_carryover_amount(node_view(100, 0, 100, 0, BudgetNodeKind::tenant));
    REQUIRE(empty_carry.has_value());
    CHECK(*empty_carry == 0);
    auto world_carry = budget_carryover_amount(node_view(100, 20, 30, 10, BudgetNodeKind::world));
    REQUIRE(world_carry.has_value());
    CHECK(*world_carry == 0);
    auto principal_carry =
        budget_carryover_amount(node_view(100, 20, 30, 10, BudgetNodeKind::principal));
    REQUIRE(principal_carry.has_value());
    CHECK(*principal_carry == 0);
    auto partition_carry =
        budget_carryover_amount(node_view(-1, -1, -1, -1, BudgetNodeKind::partition));
    REQUIRE(partition_carry.has_value());
    CHECK(*partition_carry == 0);
    check_error(budget_carryover_amount(node_view(10, 10, 5, 0, BudgetNodeKind::tenant)),
                "budget.node_overcommitted");
}

// ── Canonical digests ─────────────────────────────────────────────────────

TEST_CASE("Budget request digests are canonical, nonce-free and field sensitive", "[budget]") {
    SECTION("open period") {
        const auto base = open_request();
        const auto digest = require_digest(digest_open_budget_period(base));
        CHECK(require_digest(digest_open_budget_period(base)) == digest);
        CHECK(digest.version == cell::request_digest_version);
        CHECK_FALSE(digest.hash.is_nil());
        {
            auto other = base;
            other.digest.hash = content_fill(0x11u);
            CHECK(require_digest(digest_open_budget_period(other)) == digest);
        }
        {
            auto other = base;
            other.identity = identity_for(budget_action_open_period, tenant_a(), principal_a(),
                                          command_b());
            CHECK(require_digest(digest_open_budget_period(other)) == digest);
        }
        {
            auto other = base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_open_budget_period(other)) == digest);
        }
        {
            auto other = base;
            other.unit = "token";
            CHECK_FALSE(require_digest(digest_open_budget_period(other)) == digest);
        }
        {
            auto other = base;
            other.period_no = 4;
            CHECK_FALSE(require_digest(digest_open_budget_period(other)) == digest);
        }
        {
            auto other = base;
            other.starts_at_ms = 1'001;
            CHECK_FALSE(require_digest(digest_open_budget_period(other)) == digest);
        }
        {
            auto other = base;
            other.ends_at_ms = 2'001;
            CHECK_FALSE(require_digest(digest_open_budget_period(other)) == digest);
        }
        {
            auto other = base;
            other.carryover_policy = BudgetCarryoverPolicy::none;
            CHECK_FALSE(require_digest(digest_open_budget_period(other)) == digest);
        }
        {
            auto other = base;
            other.identity = identity_for(budget_action_open_period, tenant_a(), principal_b());
            CHECK_FALSE(require_digest(digest_open_budget_period(other)) == digest);
        }
        {
            auto other = base;
            other.identity = identity_for(budget_action_close_period);
            CHECK_FALSE(require_digest(digest_open_budget_period(other)) == digest);
        }
        {
            auto other = base;
            other.identity.key.resource.stream = other_stream();
            CHECK_FALSE(require_digest(digest_open_budget_period(other)) == digest);
        }
    }

    SECTION("period state changes") {
        const auto begin_base = begin_close_request();
        const auto begin_digest = require_digest(digest_begin_close_budget_period(begin_base));
        CHECK(require_digest(digest_begin_close_budget_period(begin_base)) == begin_digest);
        {
            auto other = begin_base;
            other.period_no = 4;
            CHECK_FALSE(require_digest(digest_begin_close_budget_period(other)) == begin_digest);
        }
        {
            auto other = begin_base;
            other.unit = "token";
            CHECK_FALSE(require_digest(digest_begin_close_budget_period(other)) == begin_digest);
        }
        {
            auto other = begin_base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_begin_close_budget_period(other)) == begin_digest);
        }
        const auto close_base = close_request();
        const auto close_digest = require_digest(digest_close_budget_period(close_base));
        CHECK(require_digest(digest_close_budget_period(close_base)) == close_digest);
        CHECK_FALSE(close_digest == begin_digest); // distinct signed actions
        {
            auto other = close_base;
            other.period_no = 5;
            CHECK_FALSE(require_digest(digest_close_budget_period(other)) == close_digest);
        }
    }

    SECTION("grant and downgrade") {
        const auto grant_base = grant_request();
        const auto grant_digest = require_digest(digest_grant_budget(grant_base));
        CHECK(require_digest(digest_grant_budget(grant_base)) == grant_digest);
        {
            auto other = grant_base;
            other.amount = 501;
            CHECK_FALSE(require_digest(digest_grant_budget(other)) == grant_digest);
        }
        {
            auto other = grant_base;
            other.source_ref = "entitlement-43";
            CHECK_FALSE(require_digest(digest_grant_budget(other)) == grant_digest);
        }
        {
            auto other = grant_base;
            other.source_ref.clear();
            CHECK_FALSE(require_digest(digest_grant_budget(other)) == grant_digest);
        }
        {
            auto other = grant_base;
            other.unit = "token";
            CHECK_FALSE(require_digest(digest_grant_budget(other)) == grant_digest);
        }
        {
            auto other = grant_base;
            other.period_no = 4;
            CHECK_FALSE(require_digest(digest_grant_budget(other)) == grant_digest);
        }
        {
            auto other = grant_base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_grant_budget(other)) == grant_digest);
        }

        const auto downgrade_base = downgrade_request();
        const auto downgrade_digest = require_digest(digest_downgrade_budget(downgrade_base));
        CHECK(require_digest(digest_downgrade_budget(downgrade_base)) == downgrade_digest);
        CHECK_FALSE(downgrade_digest == grant_digest); // grant and downgrade never collide
        {
            auto other = downgrade_base;
            other.amount = 101;
            CHECK_FALSE(require_digest(digest_downgrade_budget(other)) == downgrade_digest);
        }
        {
            auto other = downgrade_base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_downgrade_budget(other)) == downgrade_digest);
        }
        {
            auto other = downgrade_base;
            other.unit = "token";
            CHECK_FALSE(require_digest(digest_downgrade_budget(other)) == downgrade_digest);
        }
        {
            auto other = downgrade_base;
            other.period_no = 9;
            CHECK_FALSE(require_digest(digest_downgrade_budget(other)) == downgrade_digest);
        }
    }

    SECTION("allocation") {
        const auto base = allocate_request();
        const auto digest = require_digest(digest_allocate_budget(base));
        CHECK(require_digest(digest_allocate_budget(base)) == digest);
        {
            auto other = base;
            other.amount = 51;
            CHECK_FALSE(require_digest(digest_allocate_budget(other)) == digest);
        }
        {
            auto other = base;
            other.parent_node = node_b();
            CHECK_FALSE(require_digest(digest_allocate_budget(other)) == digest);
        }
        {
            auto other = base;
            other.child.kind = BudgetNodeKind::principal;
            CHECK_FALSE(require_digest(digest_allocate_budget(other)) == digest);
        }
        {
            auto other = base;
            other.child.world = world_b();
            CHECK_FALSE(require_digest(digest_allocate_budget(other)) == digest);
        }
        {
            auto other = base;
            other.child.kind = BudgetNodeKind::principal;
            other.child.world = world::WorldId{};
            other.child.principal = principal_b();
            CHECK_FALSE(require_digest(digest_allocate_budget(other)) == digest);
        }
        {
            auto other = base;
            other.child.kind = BudgetNodeKind::partition;
            other.child.world = world::WorldId{};
            other.child.partition_id = 7;
            CHECK_FALSE(require_digest(digest_allocate_budget(other)) == digest);
        }
        {
            auto other = base;
            other.unit = "token";
            CHECK_FALSE(require_digest(digest_allocate_budget(other)) == digest);
        }
        {
            auto other = base;
            other.period_no = 4;
            CHECK_FALSE(require_digest(digest_allocate_budget(other)) == digest);
        }
        {
            auto other = base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_allocate_budget(other)) == digest);
        }
    }

    SECTION("reclaim") {
        const auto base = reclaim_request();
        const auto digest = require_digest(digest_reclaim_budget(base));
        CHECK(require_digest(digest_reclaim_budget(base)) == digest);
        {
            auto other = base;
            other.amount = 26;
            CHECK_FALSE(require_digest(digest_reclaim_budget(other)) == digest);
        }
        {
            auto other = base;
            other.node = node_b();
            CHECK_FALSE(require_digest(digest_reclaim_budget(other)) == digest);
        }
        {
            auto other = base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_reclaim_budget(other)) == digest);
        }
        {
            auto other = base;
            other.unit = "token";
            CHECK_FALSE(require_digest(digest_reclaim_budget(other)) == digest);
        }
        {
            auto other = base;
            other.period_no = 4;
            CHECK_FALSE(require_digest(digest_reclaim_budget(other)) == digest);
        }
    }

    SECTION("escrow transfer: direction, endpoints and amount are all semantic") {
        const auto base = transfer_request();
        const auto digest = require_digest(digest_transfer_budget(base));
        CHECK(require_digest(digest_transfer_budget(base)) == digest);
        {
            // Swapping the two endpoints is the reverse relocation, not a replay.
            auto other = base;
            other.source_node = node_b();
            other.target_node = node_a();
            CHECK_FALSE(require_digest(digest_transfer_budget(other)) == digest);
        }
        {
            auto other = base;
            other.source_node = node_b();
            CHECK_FALSE(require_digest(digest_transfer_budget(other)) == digest);
        }
        {
            auto other = base;
            other.target_node = node_a();
            CHECK_FALSE(require_digest(digest_transfer_budget(other)) == digest);
        }
        {
            auto other = base;
            other.amount = 26;
            CHECK_FALSE(require_digest(digest_transfer_budget(other)) == digest);
        }
        {
            auto other = base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_transfer_budget(other)) == digest);
        }
        {
            auto other = base;
            other.unit = "token";
            CHECK_FALSE(require_digest(digest_transfer_budget(other)) == digest);
        }
        {
            auto other = base;
            other.period_no = 4;
            CHECK_FALSE(require_digest(digest_transfer_budget(other)) == digest);
        }
    }

    SECTION("reserve: optional expiry distinguishes absent from explicit zero") {
        const auto base = reserve_request();
        const auto digest = require_digest(digest_reserve_budget(base));
        CHECK(require_digest(digest_reserve_budget(base)) == digest);
        {
            auto other = base;
            other.amount = 41;
            CHECK_FALSE(require_digest(digest_reserve_budget(other)) == digest);
        }
        {
            auto other = base;
            other.node = node_b();
            CHECK_FALSE(require_digest(digest_reserve_budget(other)) == digest);
        }
        {
            auto other = base;
            other.expires_at_ms = std::nullopt;
            CHECK_FALSE(require_digest(digest_reserve_budget(other)) == digest);
        }
        {
            auto other = base;
            other.expires_at_ms = 0;
            CHECK_FALSE(require_digest(digest_reserve_budget(other)) == digest);
        }
        {
            auto absent = base;
            absent.expires_at_ms = std::nullopt;
            auto zero = base;
            zero.expires_at_ms = 0;
            CHECK_FALSE(require_digest(digest_reserve_budget(absent)) ==
                        require_digest(digest_reserve_budget(zero)));
        }
        {
            auto other = base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_reserve_budget(other)) == digest);
        }
        {
            auto other = base;
            other.period_no = 4;
            CHECK_FALSE(require_digest(digest_reserve_budget(other)) == digest);
        }
    }

    SECTION("expire: reservation is semantic and independent of release") {
        const auto base = expire_request();
        const auto digest = require_digest(digest_expire_budget(base));
        CHECK(require_digest(digest_expire_budget(base)) == digest);
        {
            auto other = base;
            other.reservation = reservation_a();
            CHECK_FALSE(require_digest(digest_expire_budget(other)) == digest);
        }
        {
            auto other = base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_expire_budget(other)) == digest);
        }
        {
            auto other = base;
            other.unit = "token";
            CHECK_FALSE(require_digest(digest_expire_budget(other)) == digest);
        }
        {
            auto other = base;
            other.period_no = 4;
            CHECK_FALSE(require_digest(digest_expire_budget(other)) == digest);
        }
    }

    SECTION("settle") {
        const auto base = settle_request();
        const auto digest = require_digest(digest_settle_budget(base));
        CHECK(require_digest(digest_settle_budget(base)) == digest);
        {
            auto other = base;
            other.actual_amount = 0;
            CHECK_FALSE(require_digest(digest_settle_budget(other)) == digest);
        }
        {
            auto other = base;
            other.actual_amount = 31;
            CHECK_FALSE(require_digest(digest_settle_budget(other)) == digest);
        }
        {
            auto other = base;
            other.reservation = reservation_b();
            CHECK_FALSE(require_digest(digest_settle_budget(other)) == digest);
        }
        {
            auto other = base;
            other.unit = "token";
            CHECK_FALSE(require_digest(digest_settle_budget(other)) == digest);
        }
        {
            auto other = base;
            other.period_no = 4;
            CHECK_FALSE(require_digest(digest_settle_budget(other)) == digest);
        }
        {
            auto other = base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_settle_budget(other)) == digest);
        }
    }

    SECTION("release") {
        const auto base = release_request();
        const auto digest = require_digest(digest_release_budget(base));
        CHECK(require_digest(digest_release_budget(base)) == digest);
        {
            auto other = base;
            other.reservation = reservation_b();
            CHECK_FALSE(require_digest(digest_release_budget(other)) == digest);
        }
        {
            auto other = base;
            other.unit = "token";
            CHECK_FALSE(require_digest(digest_release_budget(other)) == digest);
        }
        {
            auto other = base;
            other.period_no = 4;
            CHECK_FALSE(require_digest(digest_release_budget(other)) == digest);
        }
        {
            auto other = base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_release_budget(other)) == digest);
        }
    }

    SECTION("role publish") {
        const auto base = publish_role_request();
        const auto digest = require_digest(digest_publish_budget_role(base));
        CHECK(require_digest(digest_publish_budget_role(base)) == digest);
        {
            auto other = base;
            other.role_name = "budget.writer";
            CHECK_FALSE(require_digest(digest_publish_budget_role(other)) == digest);
        }
        {
            auto other = base;
            other.permissions = budget_perm_read;
            CHECK_FALSE(require_digest(digest_publish_budget_role(other)) == digest);
        }
        {
            auto other = base;
            other.max_delegation_depth = 3;
            CHECK_FALSE(require_digest(digest_publish_budget_role(other)) == digest);
        }
        {
            auto other = base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_publish_budget_role(other)) == digest);
        }
    }

    SECTION("role grant issue") {
        const auto base = issue_grant_request();
        const auto digest = require_digest(digest_issue_budget_grant(base));
        CHECK(require_digest(digest_issue_budget_grant(base)) == digest);
        {
            auto other = base;
            other.principal = principal_a();
            CHECK_FALSE(require_digest(digest_issue_budget_grant(other)) == digest);
        }
        {
            auto other = base;
            other.role_name = "budget.writer";
            CHECK_FALSE(require_digest(digest_issue_budget_grant(other)) == digest);
        }
        {
            auto other = base;
            other.role_revision = 2;
            CHECK_FALSE(require_digest(digest_issue_budget_grant(other)) == digest);
        }
        {
            auto other = base;
            other.extra_permissions = budget_perm_read;
            CHECK_FALSE(require_digest(digest_issue_budget_grant(other)) == digest);
        }
        {
            auto other = base;
            other.parent_grant = grant_a();
            CHECK_FALSE(require_digest(digest_issue_budget_grant(other)) == digest);
        }
        {
            auto other = base;
            other.parent_grant = BudgetGrantId{};
            CHECK_FALSE(require_digest(digest_issue_budget_grant(other)) == digest);
        }
        {
            auto other = base;
            other.expires_at_ms = 9'000;
            CHECK_FALSE(require_digest(digest_issue_budget_grant(other)) == digest);
        }
        {
            auto other = base;
            other.expires_at_ms = 0;
            CHECK_FALSE(require_digest(digest_issue_budget_grant(other)) == digest);
        }
        {
            auto other = base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_issue_budget_grant(other)) == digest);
        }
    }

    SECTION("role grant revoke") {
        const auto base = revoke_grant_request();
        const auto digest = require_digest(digest_revoke_budget_grant(base));
        CHECK(require_digest(digest_revoke_budget_grant(base)) == digest);
        {
            auto other = base;
            other.grant = grant_b();
            CHECK_FALSE(require_digest(digest_revoke_budget_grant(other)) == digest);
        }
        {
            auto other = base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_revoke_budget_grant(other)) == digest);
        }
        CHECK_FALSE(require_digest(digest_revoke_budget_grant(base)) ==
                    require_digest(digest_issue_budget_grant(issue_grant_request())));
    }

    SECTION("owner add/remove") {
        const auto add_base = add_owner_request();
        const auto add_digest = require_digest(digest_add_budget_owner(add_base));
        CHECK(require_digest(digest_add_budget_owner(add_base)) == add_digest);
        {
            auto other = add_base;
            other.principal = principal_a();
            CHECK_FALSE(require_digest(digest_add_budget_owner(other)) == add_digest);
        }
        {
            auto other = add_base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_add_budget_owner(other)) == add_digest);
        }
        const auto remove_base = remove_owner_request();
        const auto remove_digest = require_digest(digest_remove_budget_owner(remove_base));
        CHECK(require_digest(digest_remove_budget_owner(remove_base)) == remove_digest);
        // Same tenant/principal but opposite event: the explicit event tag separates them.
        CHECK_FALSE(add_digest == remove_digest);
        {
            auto other = remove_base;
            other.principal = principal_a();
            CHECK_FALSE(require_digest(digest_remove_budget_owner(other)) == remove_digest);
        }
        {
            auto other = remove_base;
            other.tenant = tenant_b();
            CHECK_FALSE(require_digest(digest_remove_budget_owner(other)) == remove_digest);
        }
    }
}

// ── Deterministic identities ──────────────────────────────────────────────

TEST_CASE("Deterministic budget identities are stable and domain separated", "[budget]") {
    const auto key = command_key(budget_action_allocate);

    const auto node = budget_node_id_for(key);
    CHECK_FALSE(node.is_nil());
    CHECK(node == budget_node_id_for(key));
    CHECK_FALSE(node == budget_node_id_for(command_key(budget_action_reclaim)));
    CHECK_FALSE(node ==
                budget_node_id_for(command_key(budget_action_allocate, tenant_a(), principal_b())));
    CHECK_FALSE(node == budget_node_id_for(command_key(budget_action_allocate, tenant_b())));
    CHECK_FALSE(node == budget_node_id_for(command_key(budget_action_allocate, tenant_a(),
                                                      principal_a(), command_b())));
    CHECK_FALSE(node == budget_node_id_for(command_key(budget_action_allocate, tenant_a(),
                                                      principal_a(), command_a(),
                                                      other_stream())));

    const auto period = budget_period_id_for(key);
    CHECK_FALSE(period.is_nil());
    CHECK(period == budget_period_id_for(key));
    CHECK_FALSE(period == budget_period_id_for(command_key(budget_action_open_period)));
    CHECK_FALSE(period.bytes() == node.bytes());

    const auto reservation = budget_reservation_id_for(key);
    CHECK_FALSE(reservation.is_nil());
    CHECK(reservation == budget_reservation_id_for(key));
    CHECK_FALSE(reservation.bytes() == period.bytes());

    const auto grant = budget_grant_id_for(key);
    CHECK_FALSE(grant.is_nil());
    CHECK(grant == budget_grant_id_for(key));
    CHECK_FALSE(grant.bytes() == reservation.bytes());
    CHECK_FALSE(grant.bytes() == node.bytes());

    const auto entry_zero = budget_entry_id_for(key, 0);
    const auto entry_one = budget_entry_id_for(key, 1);
    const auto entry_last =
        budget_entry_id_for(key, std::numeric_limits<std::uint32_t>::max());
    CHECK_FALSE(entry_zero.is_nil());
    CHECK(entry_zero == budget_entry_id_for(key, 0));
    CHECK_FALSE(entry_zero == entry_one);
    CHECK_FALSE(entry_one == entry_last);
    CHECK_FALSE(entry_zero == entry_last);
    CHECK_FALSE(entry_zero.bytes() == node.bytes());
    CHECK_FALSE(entry_one.bytes() == grant.bytes());

    // Nil keys (rejected by validation upstream) must still derive stable, non-nil ids.
    const cell::CommandKey nil_key{};
    const auto nil_node = budget_node_id_for(nil_key);
    CHECK_FALSE(nil_node.is_nil());
    CHECK(nil_node == budget_node_id_for(nil_key));
    CHECK_FALSE(budget_period_id_for(nil_key).is_nil());
    CHECK_FALSE(budget_entry_id_for(nil_key, 0).is_nil());
    CHECK_FALSE(budget_reservation_id_for(nil_key).is_nil());
    CHECK_FALSE(budget_grant_id_for(nil_key).is_nil());
    CHECK_FALSE(budget_period_id_for(nil_key).bytes() == nil_node.bytes());
    CHECK_FALSE(budget_grant_id_for(nil_key).bytes() == nil_node.bytes());
}

TEST_CASE("Budget control stream id depends only on the tenant", "[budget]") {
    const auto control = budget_control_stream_id(tenant_a());
    CHECK_FALSE(control.is_nil());
    CHECK(control == budget_control_stream_id(tenant_a()));
    CHECK_FALSE(control == budget_control_stream_id(tenant_b()));
    CHECK_FALSE(control == other_stream());
    CHECK_FALSE(control.bytes() == budget_period_id_for(command_key(budget_action_open_period)).bytes());
    CHECK_FALSE(control.bytes() == budget_node_id_for(command_key(budget_action_allocate)).bytes());
    CHECK_FALSE(control.bytes() ==
                budget_reservation_id_for(command_key(budget_action_reserve)).bytes());
    CHECK_FALSE(control.bytes() == budget_grant_id_for(command_key(budget_action_grant)).bytes());
    // The tenant is the only input: a key with the same tenant produces the same resource.
    CHECK(control == budget_control_stream_id(command_key(budget_action_grant).resource.tenant));
}

// ── Scalar validators ─────────────────────────────────────────────────────

TEST_CASE("Scalar budget validators produce stable error codes", "[budget]") {
    CHECK(validate_budget_tenant(tenant_a()).has_value());
    check_error(validate_budget_tenant(cell::TenantId{}), "budget.invalid_tenant");

    CHECK(validate_budget_period_no(1).has_value());
    CHECK(validate_budget_period_no(42).has_value());
    CHECK(validate_budget_period_no(
              static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
              .has_value());
    check_error(validate_budget_period_no(0), "budget.invalid_period_no");
    check_error(validate_budget_period_no(
                    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1),
                "budget.invalid_period_no");

    CHECK(validate_budget_time_window(0, 1).has_value());
    CHECK(validate_budget_time_window(1'000, 2'000).has_value());
    check_error(validate_budget_time_window(0, 0), "budget.invalid_window");
    check_error(validate_budget_time_window(5, 5), "budget.invalid_window");
    check_error(validate_budget_time_window(5, 4), "budget.invalid_window");
    check_error(validate_budget_time_window(-1, 5), "budget.invalid_window");

    CHECK(validate_budget_amount(1).has_value());
    CHECK(validate_budget_amount(std::numeric_limits<std::int64_t>::max()).has_value());
    check_error(validate_budget_amount(0), "budget.invalid_amount");
    check_error(validate_budget_amount(-1), "budget.invalid_amount");

    CHECK(validate_budget_source_ref("").has_value());
    CHECK(validate_budget_source_ref("entitlement-42").has_value());
    CHECK(validate_budget_source_ref("a/b:c.d_e-f").has_value());
    CHECK(validate_budget_source_ref(std::string(max_budget_source_ref_bytes, 'a')).has_value());
    check_error(validate_budget_source_ref(std::string(max_budget_source_ref_bytes + 1, 'a')),
                "budget.invalid_source_ref");
    check_error(validate_budget_source_ref("with space"), "budget.invalid_source_ref");
    check_error(validate_budget_source_ref(std::string_view("a\0b", 3)),
                "budget.invalid_source_ref");
    check_error(validate_budget_source_ref("tab\there"), "budget.invalid_source_ref");
    check_error(validate_budget_source_ref("\x7f"), "budget.invalid_source_ref");
    check_error(validate_budget_source_ref("\xc3\xa9"), "budget.invalid_source_ref");
}

// ── Command identity ──────────────────────────────────────────────────────

TEST_CASE("Budget command identity binds tenant, action and actor", "[budget]") {
    CHECK(validate_budget_command_identity(identity_for(budget_action_grant),
                                            budget_action_grant, tenant_a(), principal_a())
              .has_value());

    {
        auto identity = identity_for(budget_action_grant);
        identity.key.action = budget_action_release;
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_a(),
                                                      principal_a()),
                    "budget.invalid_identity");
    }
    {
        auto identity = identity_for(budget_action_grant);
        identity.key.resource.tenant = cell::TenantId{};
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_a(),
                                                      principal_a()),
                    "budget.invalid_identity");
    }
    {
        auto identity = identity_for(budget_action_grant);
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_b(),
                                                      principal_a()),
                    "budget.invalid_identity");
    }
    {
        auto identity = identity_for(budget_action_grant);
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_a(),
                                                      principal_b()),
                    "budget.invalid_identity");
    }
    {
        auto identity = identity_for(budget_action_grant);
        identity.key.principal = PrincipalId{};
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_a(),
                                                      PrincipalId{}),
                    "budget.invalid_identity");
    }
    {
        auto identity = identity_for(budget_action_grant);
        identity.key.command = CommandId{};
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_a(),
                                                      principal_a()),
                    "budget.invalid_identity");
    }
    {
        auto identity = identity_for(budget_action_grant);
        identity.key.resource.stream = cell::StreamId{};
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_a(),
                                                      principal_a()),
                    "budget.invalid_identity");
    }
    {
        auto identity = identity_for(budget_action_grant);
        identity.format = 2;
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_a(),
                                                      principal_a()),
                    "budget.invalid_identity");
    }
    {
        auto identity = identity_for(budget_action_grant);
        identity.issuer_generation = cell::Generation{0};
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_a(),
                                                      principal_a()),
                    "budget.invalid_identity");
    }
    {
        auto identity = identity_for(budget_action_grant);
        identity.issued_at = cell::UnixMillis{-1};
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_a(),
                                                      principal_a()),
                    "budget.invalid_identity");
    }
    {
        auto identity = identity_for(budget_action_grant);
        identity.admission_until = identity.issued_at;
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_a(),
                                                      principal_a()),
                    "budget.invalid_identity");
    }
    {
        auto identity = identity_for(budget_action_grant);
        identity.authentication = ContentId{};
        check_error(validate_budget_command_identity(identity, budget_action_grant, tenant_a(),
                                                      principal_a()),
                    "budget.invalid_identity");
    }
}

// ── Mutation request validators ───────────────────────────────────────────

TEST_CASE("Budget mutation request validators accept canonical requests", "[budget]") {
    CHECK(validate_open_budget_period_request(open_request()).has_value());
    CHECK(validate_begin_close_budget_period_request(begin_close_request()).has_value());
    CHECK(validate_close_budget_period_request(close_request()).has_value());
    CHECK(validate_grant_budget_request(grant_request()).has_value());
    CHECK(validate_downgrade_budget_request(downgrade_request()).has_value());
    CHECK(validate_allocate_budget_request(allocate_request()).has_value());
    CHECK(validate_reclaim_budget_request(reclaim_request()).has_value());
    CHECK(validate_transfer_budget_request(transfer_request()).has_value());
    CHECK(validate_reserve_budget_request(reserve_request()).has_value());
    CHECK(validate_settle_budget_request(settle_request()).has_value());
    CHECK(validate_release_budget_request(release_request()).has_value());
    CHECK(validate_expire_budget_request(expire_request()).has_value());
    CHECK(validate_list_due_budget_reservations_request(list_due_request()).has_value());
    CHECK(validate_publish_budget_role_request(publish_role_request()).has_value());
    CHECK(validate_issue_budget_grant_request(issue_grant_request()).has_value());
    CHECK(validate_revoke_budget_grant_request(revoke_grant_request()).has_value());

    // Settle legitimately allows a zero actual amount (nothing consumed by the effect).
    auto zero_settle = settle_request();
    zero_settle.actual_amount = 0;
    zero_settle.digest = require_digest(digest_settle_budget(zero_settle));
    CHECK(validate_settle_budget_request(zero_settle).has_value());
    // Owner add/remove digests are declared and deterministic.
    CHECK(require_digest(digest_add_budget_owner(add_owner_request())).version ==
          cell::request_digest_version);
    CHECK(require_digest(digest_remove_budget_owner(remove_owner_request())).version ==
          cell::request_digest_version);
}

TEST_CASE("Budget mutation request validators reject invalid fields", "[budget]") {
    SECTION("open period") {
        auto request = open_request();
        request.tenant = cell::TenantId{};
        check_error(validate_open_budget_period_request(request), "budget.invalid_tenant");
        request = open_request();
        request.unit = "Credit";
        check_error(validate_open_budget_period_request(request), "budget.invalid_unit");
        request = open_request();
        request.period_no = 0;
        check_error(validate_open_budget_period_request(request), "budget.invalid_period_no");
        request = open_request();
        request.ends_at_ms = request.starts_at_ms;
        check_error(validate_open_budget_period_request(request), "budget.invalid_window");
        request = open_request();
        request.starts_at_ms = -1;
        check_error(validate_open_budget_period_request(request), "budget.invalid_window");
        request = open_request();
        request.carryover_policy = static_cast<BudgetCarryoverPolicy>(9);
        check_error(validate_open_budget_period_request(request),
                    "budget.invalid_carryover_policy");
        request = open_request();
        request.identity = identity_for(budget_action_close_period);
        check_error(validate_open_budget_period_request(request), "budget.invalid_identity");
        request = open_request();
        request.identity.key.resource.tenant = tenant_b();
        check_error(validate_open_budget_period_request(request), "budget.invalid_identity");
        request = open_request();
        request.digest.hash = content_fill(0x11u);
        check_error(validate_open_budget_period_request(request), "budget.identity_conflict");
    }
    SECTION("period close transitions") {
        auto begin = begin_close_request();
        begin.unit = "";
        check_error(validate_begin_close_budget_period_request(begin), "budget.invalid_unit");
        begin = begin_close_request();
        begin.identity = identity_for(budget_action_open_period);
        check_error(validate_begin_close_budget_period_request(begin), "budget.invalid_identity");
        begin = begin_close_request();
        begin.digest.hash = content_fill(0x12u);
        check_error(validate_begin_close_budget_period_request(begin),
                    "budget.identity_conflict");

        auto close = close_request();
        close.tenant = cell::TenantId{};
        check_error(validate_close_budget_period_request(close), "budget.invalid_tenant");
        close = close_request();
        close.period_no = 0;
        check_error(validate_close_budget_period_request(close), "budget.invalid_period_no");
        close = close_request();
        close.digest.hash = content_fill(0x13u);
        check_error(validate_close_budget_period_request(close), "budget.identity_conflict");
    }
    SECTION("grant") {
        auto request = grant_request();
        request.amount = 0;
        check_error(validate_grant_budget_request(request), "budget.invalid_amount");
        request = grant_request();
        request.amount = -5;
        check_error(validate_grant_budget_request(request), "budget.invalid_amount");
        request = grant_request();
        request.source_ref = std::string(max_budget_source_ref_bytes + 1, 'a');
        check_error(validate_grant_budget_request(request), "budget.invalid_source_ref");
        request = grant_request();
        request.source_ref = "bad ref";
        check_error(validate_grant_budget_request(request), "budget.invalid_source_ref");
        request = grant_request();
        request.unit = "credit!";
        check_error(validate_grant_budget_request(request), "budget.invalid_unit");
        request = grant_request();
        request.digest.hash = content_fill(0x14u);
        check_error(validate_grant_budget_request(request), "budget.identity_conflict");
    }
    SECTION("downgrade") {
        auto request = downgrade_request();
        request.amount = 0;
        check_error(validate_downgrade_budget_request(request), "budget.invalid_amount");
        request = downgrade_request();
        request.amount = -1;
        check_error(validate_downgrade_budget_request(request), "budget.invalid_amount");
        request = downgrade_request();
        request.unit = "Token";
        check_error(validate_downgrade_budget_request(request), "budget.invalid_unit");
        request = downgrade_request();
        request.period_no = 0;
        check_error(validate_downgrade_budget_request(request), "budget.invalid_period_no");
        request = downgrade_request();
        request.identity = identity_for(budget_action_grant);
        check_error(validate_downgrade_budget_request(request), "budget.invalid_identity");
        request = downgrade_request();
        request.digest.hash = content_fill(0x15u);
        check_error(validate_downgrade_budget_request(request), "budget.identity_conflict");
    }
    SECTION("allocation") {
        auto request = allocate_request();
        request.parent_node = BudgetNodeId{};
        check_error(validate_allocate_budget_request(request), "budget.invalid_node_ref");
        request = allocate_request();
        request.child = BudgetNodeRef{};
        request.child.world = world_a();
        check_error(validate_allocate_budget_request(request), "budget.invalid_node_ref");
        request = allocate_request();
        request.child.kind = BudgetNodeKind::world;
        request.child.world = world::WorldId{};
        check_error(validate_allocate_budget_request(request), "budget.invalid_node_ref");
        request = allocate_request();
        request.amount = 0;
        check_error(validate_allocate_budget_request(request), "budget.invalid_amount");
        request = allocate_request();
        request.digest.hash = content_fill(0x16u);
        check_error(validate_allocate_budget_request(request), "budget.identity_conflict");
    }
    SECTION("reclaim, reserve, settle, release") {
        auto reclaim = reclaim_request();
        reclaim.node = BudgetNodeId{};
        check_error(validate_reclaim_budget_request(reclaim), "budget.invalid_node_ref");
        reclaim = reclaim_request();
        reclaim.amount = -1;
        check_error(validate_reclaim_budget_request(reclaim), "budget.invalid_amount");
        reclaim = reclaim_request();
        reclaim.digest.hash = content_fill(0x17u);
        check_error(validate_reclaim_budget_request(reclaim), "budget.identity_conflict");

        auto transfer = transfer_request();
        transfer.source_node = BudgetNodeId{};
        check_error(validate_transfer_budget_request(transfer), "budget.invalid_transfer");
        transfer = transfer_request();
        transfer.target_node = BudgetNodeId{};
        check_error(validate_transfer_budget_request(transfer), "budget.invalid_transfer");
        transfer = transfer_request();
        transfer.target_node = transfer.source_node;
        check_error(validate_transfer_budget_request(transfer), "budget.invalid_transfer");
        transfer = transfer_request();
        transfer.amount = 0;
        check_error(validate_transfer_budget_request(transfer), "budget.invalid_amount");
        transfer = transfer_request();
        transfer.unit = "Credit";
        check_error(validate_transfer_budget_request(transfer), "budget.invalid_unit");
        transfer = transfer_request();
        transfer.period_no = 0;
        check_error(validate_transfer_budget_request(transfer), "budget.invalid_period_no");
        transfer = transfer_request();
        transfer.identity = identity_for(budget_action_reclaim);
        check_error(validate_transfer_budget_request(transfer), "budget.invalid_identity");
        transfer = transfer_request();
        transfer.digest.hash = content_fill(0x71u);
        check_error(validate_transfer_budget_request(transfer), "budget.identity_conflict");

        auto reserve = reserve_request();
        reserve.node = BudgetNodeId{};
        check_error(validate_reserve_budget_request(reserve), "budget.invalid_node_ref");
        reserve = reserve_request();
        reserve.expires_at_ms = -1;
        check_error(validate_reserve_budget_request(reserve), "budget.invalid_expiry");
        reserve = reserve_request();
        reserve.expiry_policy = BudgetExpiryPolicy::lease;
        reserve.expires_at_ms = std::nullopt;
        reserve.digest = require_digest(digest_reserve_budget(reserve));
        check_error(validate_reserve_budget_request(reserve), "budget.invalid_expiry");
        reserve = reserve_request();
        reserve.expiry_policy = static_cast<BudgetExpiryPolicy>(9);
        check_error(validate_reserve_budget_request(reserve), "budget.invalid_expiry_policy");
        reserve = reserve_request();
        reserve.amount = 0;
        check_error(validate_reserve_budget_request(reserve), "budget.invalid_amount");
        reserve = reserve_request();
        reserve.digest.hash = content_fill(0x18u);
        check_error(validate_reserve_budget_request(reserve), "budget.identity_conflict");

        auto settle = settle_request();
        settle.reservation = BudgetReservationId{};
        check_error(validate_settle_budget_request(settle), "budget.invalid_reservation");
        settle = settle_request();
        settle.actual_amount = -1;
        check_error(validate_settle_budget_request(settle), "budget.invalid_amount");
        settle = settle_request();
        settle.digest.hash = content_fill(0x19u);
        check_error(validate_settle_budget_request(settle), "budget.identity_conflict");

        auto release = release_request();
        release.reservation = BudgetReservationId{};
        check_error(validate_release_budget_request(release), "budget.invalid_reservation");
        release = release_request();
        release.digest.hash = content_fill(0x1au);
        check_error(validate_release_budget_request(release), "budget.identity_conflict");

        auto expire = expire_request();
        expire.reservation = BudgetReservationId{};
        check_error(validate_expire_budget_request(expire), "budget.invalid_reservation");
        expire = expire_request();
        expire.identity = identity_for(budget_action_release);
        check_error(validate_expire_budget_request(expire), "budget.invalid_identity");
        expire = expire_request();
        expire.digest.hash = content_fill(0x1bu);
        check_error(validate_expire_budget_request(expire), "budget.identity_conflict");
        expire = expire_request();
        expire.unit = "Credit";
        check_error(validate_expire_budget_request(expire), "budget.invalid_unit");
        expire = expire_request();
        expire.period_no = 0;
        check_error(validate_expire_budget_request(expire), "budget.invalid_period_no");

        auto due = list_due_request();
        due.limit = 0;
        check_error(validate_list_due_budget_reservations_request(due),
                    "budget.invalid_page");
        due = list_due_request();
        due.limit = max_budget_due_reservation_page + 1;
        check_error(validate_list_due_budget_reservations_request(due),
                    "budget.invalid_page");
        due = list_due_request();
        due.actor = PrincipalId{};
        check_error(validate_list_due_budget_reservations_request(due),
                    "budget.invalid_actor");
        due = list_due_request();
        due.unit = "Bad";
        check_error(validate_list_due_budget_reservations_request(due),
                    "budget.invalid_unit");
        due = list_due_request();
        due.tenant = cell::TenantId{};
        check_error(validate_list_due_budget_reservations_request(due),
                    "budget.invalid_tenant");
    }
    SECTION("role and grant governance") {
        auto role = publish_role_request();
        role.role_name = "owner";
        check_error(validate_publish_budget_role_request(role), "budget.invalid_role");
        role = publish_role_request();
        role.role_name = "Owner";
        check_error(validate_publish_budget_role_request(role), "budget.invalid_role");
        role = publish_role_request();
        role.permissions = 0;
        check_error(validate_publish_budget_role_request(role), "budget.invalid_permissions");
        role = publish_role_request();
        role.permissions = 1ull << 1;
        check_error(validate_publish_budget_role_request(role), "budget.invalid_permissions");
        role = publish_role_request();
        role.max_delegation_depth = max_budget_delegation_depth + 1;
        check_error(validate_publish_budget_role_request(role),
                    "budget.invalid_delegation_depth");
        role = publish_role_request();
        role.digest.hash = content_fill(0x1bu);
        check_error(validate_publish_budget_role_request(role), "budget.identity_conflict");

        auto issue = issue_grant_request();
        issue.principal = PrincipalId{};
        check_error(validate_issue_budget_grant_request(issue), "budget.invalid_principal");
        issue = issue_grant_request();
        issue.role_name = "owner";
        check_error(validate_issue_budget_grant_request(issue), "budget.invalid_role");
        issue = issue_grant_request();
        issue.role_revision = 0;
        check_error(validate_issue_budget_grant_request(issue), "budget.invalid_role_revision");
        issue = issue_grant_request();
        issue.extra_permissions = 1ull << 63;
        check_error(validate_issue_budget_grant_request(issue), "budget.invalid_permissions");
        issue = issue_grant_request();
        issue.parent_grant = BudgetGrantId{};
        check_error(validate_issue_budget_grant_request(issue), "budget.invalid_parent_grant");
        issue = issue_grant_request();
        issue.expires_at_ms = -1;
        check_error(validate_issue_budget_grant_request(issue), "budget.invalid_expiry");
        issue = issue_grant_request();
        issue.digest.hash = content_fill(0x1cu);
        check_error(validate_issue_budget_grant_request(issue), "budget.identity_conflict");

        auto revoke = revoke_grant_request();
        revoke.grant = BudgetGrantId{};
        check_error(validate_revoke_budget_grant_request(revoke), "budget.invalid_grant");
        revoke = revoke_grant_request();
        revoke.digest.hash = content_fill(0x1du);
        check_error(validate_revoke_budget_grant_request(revoke), "budget.identity_conflict");
    }
}

// ── Read request validators ───────────────────────────────────────────────

TEST_CASE("Budget read page validators bound limits and keyset cursors", "[budget]") {
    CHECK(validate_list_budget_entries_request(list_entries_request()).has_value());
    CHECK(validate_list_budget_nodes_request(list_nodes_request()).has_value());
    CHECK(validate_list_budget_periods_request(list_periods_request()).has_value());
    CHECK(validate_list_budget_reservations_request(list_reservations_request()).has_value());
    CHECK(validate_budget_period_report_request(period_report_request()).has_value());

    auto entries = list_entries_request();
    entries.limit = 0;
    check_error(validate_list_budget_entries_request(entries), "budget.invalid_page");
    entries = list_entries_request();
    entries.limit = max_budget_entry_page + 1;
    check_error(validate_list_budget_entries_request(entries), "budget.invalid_page");
    entries = list_entries_request();
    entries.limit = max_budget_entry_page;
    CHECK(validate_list_budget_entries_request(entries).has_value());
    entries = list_entries_request();
    entries.after_at_ms = 5;
    check_error(validate_list_budget_entries_request(entries), "budget.invalid_cursor");
    entries = list_entries_request();
    entries.after_entry = make_id<BudgetEntryId>(0x55);
    check_error(validate_list_budget_entries_request(entries), "budget.invalid_cursor");
    entries = list_entries_request();
    entries.after_at_ms = -1;
    entries.after_entry = make_id<BudgetEntryId>(0x55);
    check_error(validate_list_budget_entries_request(entries), "budget.invalid_cursor");
    entries = list_entries_request();
    entries.after_at_ms = 5;
    entries.after_entry = BudgetEntryId{};
    check_error(validate_list_budget_entries_request(entries), "budget.invalid_cursor");
    entries = list_entries_request();
    entries.after_at_ms = 5;
    entries.after_entry = make_id<BudgetEntryId>(0x55);
    CHECK(validate_list_budget_entries_request(entries).has_value());
    entries = list_entries_request();
    entries.node = BudgetNodeId{};
    check_error(validate_list_budget_entries_request(entries), "budget.invalid_node_ref");
    entries = list_entries_request();
    entries.actor = PrincipalId{};
    check_error(validate_list_budget_entries_request(entries), "budget.invalid_actor");
    entries = list_entries_request();
    entries.unit = "Bad";
    check_error(validate_list_budget_entries_request(entries), "budget.invalid_unit");

    auto nodes = list_nodes_request();
    nodes.limit = 0;
    check_error(validate_list_budget_nodes_request(nodes), "budget.invalid_page");
    nodes = list_nodes_request();
    nodes.limit = max_budget_node_page + 1;
    check_error(validate_list_budget_nodes_request(nodes), "budget.invalid_page");
    nodes = list_nodes_request();
    nodes.kind = static_cast<BudgetNodeKind>(9);
    check_error(validate_list_budget_nodes_request(nodes), "budget.invalid_node_ref");
    nodes = list_nodes_request();
    nodes.kind = BudgetNodeKind::world;
    CHECK(validate_list_budget_nodes_request(nodes).has_value());
    nodes = list_nodes_request();
    nodes.parent_node = BudgetNodeId{};
    check_error(validate_list_budget_nodes_request(nodes), "budget.invalid_node_ref");
    nodes = list_nodes_request();
    nodes.after_node = BudgetNodeId{};
    check_error(validate_list_budget_nodes_request(nodes), "budget.invalid_cursor");
    nodes = list_nodes_request();
    nodes.actor = PrincipalId{};
    check_error(validate_list_budget_nodes_request(nodes), "budget.invalid_actor");

    auto periods = list_periods_request();
    periods.limit = 0;
    check_error(validate_list_budget_periods_request(periods), "budget.invalid_page");
    periods = list_periods_request();
    periods.limit = max_budget_period_page + 1;
    check_error(validate_list_budget_periods_request(periods), "budget.invalid_page");
    periods = list_periods_request();
    periods.limit = max_budget_period_page;
    CHECK(validate_list_budget_periods_request(periods).has_value());
    periods = list_periods_request();
    periods.unit = "Credit";
    check_error(validate_list_budget_periods_request(periods), "budget.invalid_unit");
    periods = list_periods_request();
    periods.unit = "credit";
    CHECK(validate_list_budget_periods_request(periods).has_value());
    periods = list_periods_request();
    periods.after_period_no = 0;
    check_error(validate_list_budget_periods_request(periods), "budget.invalid_period_no");
    periods = list_periods_request();
    periods.after_period_no = 3;
    CHECK(validate_list_budget_periods_request(periods).has_value());
    periods = list_periods_request();
    periods.actor = PrincipalId{};
    check_error(validate_list_budget_periods_request(periods), "budget.invalid_actor");
    periods = list_periods_request();
    periods.tenant = cell::TenantId{};
    check_error(validate_list_budget_periods_request(periods), "budget.invalid_tenant");

    auto reservations = list_reservations_request();
    reservations.limit = 0;
    check_error(validate_list_budget_reservations_request(reservations),
                "budget.invalid_page");
    reservations = list_reservations_request();
    reservations.limit = max_budget_reservation_page + 1;
    check_error(validate_list_budget_reservations_request(reservations),
                "budget.invalid_page");
    reservations = list_reservations_request();
    reservations.limit = max_budget_reservation_page;
    CHECK(validate_list_budget_reservations_request(reservations).has_value());
    reservations = list_reservations_request();
    reservations.state = static_cast<BudgetReservationState>(9);
    check_error(validate_list_budget_reservations_request(reservations),
                "budget.invalid_reservation_state");
    reservations = list_reservations_request();
    reservations.state = BudgetReservationState::settled;
    CHECK(validate_list_budget_reservations_request(reservations).has_value());
    reservations = list_reservations_request();
    reservations.node = BudgetNodeId{};
    check_error(validate_list_budget_reservations_request(reservations),
                "budget.invalid_node_ref");
    reservations = list_reservations_request();
    reservations.node = node_a();
    CHECK(validate_list_budget_reservations_request(reservations).has_value());
    reservations = list_reservations_request();
    reservations.after_reservation = BudgetReservationId{};
    check_error(validate_list_budget_reservations_request(reservations),
                "budget.invalid_cursor");
    reservations = list_reservations_request();
    reservations.after_reservation = reservation_a();
    CHECK(validate_list_budget_reservations_request(reservations).has_value());
    reservations = list_reservations_request();
    reservations.actor = PrincipalId{};
    check_error(validate_list_budget_reservations_request(reservations),
                "budget.invalid_actor");
    reservations = list_reservations_request();
    reservations.unit = "Credit";
    check_error(validate_list_budget_reservations_request(reservations),
                "budget.invalid_unit");
    reservations = list_reservations_request();
    reservations.period_no = 0;
    check_error(validate_list_budget_reservations_request(reservations),
                "budget.invalid_period_no");

    auto report = period_report_request();
    report.actor = PrincipalId{};
    check_error(validate_budget_period_report_request(report), "budget.invalid_actor");
    report = period_report_request();
    report.tenant = cell::TenantId{};
    check_error(validate_budget_period_report_request(report), "budget.invalid_tenant");
    report = period_report_request();
    report.unit = "Credit";
    check_error(validate_budget_period_report_request(report), "budget.invalid_unit");
    report = period_report_request();
    report.period_no = 0;
    check_error(validate_budget_period_report_request(report), "budget.invalid_period_no");
}

TEST_CASE("Budget governance role grant owner list validators enforce bounds and pairs",
          "[budget]") {
    const auto tenant = tenant_a();
    const auto actor = make_id<PrincipalId>(0x201);
    const auto other = make_id<PrincipalId>(0x202);

    ListBudgetRolesRequest roles;
    roles.tenant = tenant;
    roles.actor = actor;
    CHECK(validate_list_budget_roles_request(roles).has_value());
    roles.after_role_name = "alpha";
    check_error(validate_list_budget_roles_request(roles), "budget.invalid_cursor");
    roles.after_role_name.reset();
    roles.after_revision = 1;
    check_error(validate_list_budget_roles_request(roles), "budget.invalid_cursor");
    roles.after_role_name = "alpha";
    roles.after_revision = 1;
    CHECK(validate_list_budget_roles_request(roles).has_value());
    roles.after_revision = 0;
    check_error(validate_list_budget_roles_request(roles), "budget.invalid_cursor");
    roles.after_revision = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1;
    check_error(validate_list_budget_roles_request(roles), "budget.invalid_cursor");
    roles.after_revision = 1;
    roles.after_role_name = "";
    check_error(validate_list_budget_roles_request(roles), "budget.invalid_role");
    roles.after_role_name = "owner";
    check_error(validate_list_budget_roles_request(roles), "budget.invalid_role");
    roles.after_role_name = "BadName";
    check_error(validate_list_budget_roles_request(roles), "budget.invalid_role");
    roles.after_role_name = "alpha";
    roles.limit = 0;
    check_error(validate_list_budget_roles_request(roles), "budget.invalid_page");
    roles.limit = max_budget_role_page + 1;
    check_error(validate_list_budget_roles_request(roles), "budget.invalid_page");
    roles.limit = max_budget_role_page;
    roles.tenant = cell::TenantId{};
    check_error(validate_list_budget_roles_request(roles), "budget.invalid_tenant");
    roles.tenant = tenant;
    roles.actor = PrincipalId{};
    check_error(validate_list_budget_roles_request(roles), "budget.invalid_actor");

    ListBudgetGrantsRequest grants;
    grants.tenant = tenant;
    grants.actor = actor;
    grants.principal = other;
    grants.after_grant = make_id<BudgetGrantId>(0x303);
    CHECK(validate_list_budget_grants_request(grants).has_value());
    grants.principal = PrincipalId{};
    check_error(validate_list_budget_grants_request(grants), "budget.invalid_principal");
    grants.principal = other;
    grants.after_grant = BudgetGrantId{};
    check_error(validate_list_budget_grants_request(grants), "budget.invalid_cursor");
    grants.after_grant.reset();
    grants.limit = 0;
    check_error(validate_list_budget_grants_request(grants), "budget.invalid_page");
    grants.limit = max_budget_grant_page + 1;
    check_error(validate_list_budget_grants_request(grants), "budget.invalid_page");
    grants.limit = 1;
    grants.actor = PrincipalId{};
    check_error(validate_list_budget_grants_request(grants), "budget.invalid_actor");

    ListBudgetOwnersRequest owners;
    owners.tenant = tenant;
    owners.actor = actor;
    owners.after_principal = other;
    CHECK(validate_list_budget_owners_request(owners).has_value());
    owners.after_principal = PrincipalId{};
    check_error(validate_list_budget_owners_request(owners), "budget.invalid_cursor");
    owners.after_principal.reset();
    owners.limit = 0;
    check_error(validate_list_budget_owners_request(owners), "budget.invalid_page");
    owners.limit = max_budget_owner_page + 1;
    check_error(validate_list_budget_owners_request(owners), "budget.invalid_page");
    owners.limit = max_budget_owner_page;
    CHECK(validate_list_budget_owners_request(owners).has_value());
}
