// Real PostgreSQL integration tests for the World/Role/Permission slice.
// OLY_PG_DSN is an explicit opt-in to a test database; without it every case SKIPs.
// Existing rows/partitions are never cleared or overwritten: each case allocates a
// fresh tenant/world whose partition is unassigned before seeding an ACTIVE owner.
#include "support/world_pg_fixture.hpp"

#include <oly/core/hash.hpp>
#include <oly/world/codec.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::test;
namespace cell = oly::cell;
namespace cs = oly::cell_svc;
namespace w = oly::world;

namespace {

struct WorldHarness {
    explicit WorldHarness(cell_pg::Fixture& fixture)
        : pg(fixture),
          control(fixture.next_unassigned_stream()),
          key{control.tenant, w::WorldId::from_bytes(control.stream.bytes())},
          owner(fixture.next_id<PrincipalId>()),
          authority(fixture.seed(control)),
          service(fixture.make_service()) {}

    PrincipalId new_principal() { return pg.next_id<PrincipalId>(); }
    CommandId new_command() { return pg.next_id<CommandId>(); }

    cell_pg::Fixture& pg;
    cell::StreamKey control;
    w::WorldKey key;
    PrincipalId owner;
    cell_pg::Authority authority;
    std::shared_ptr<cs::CellService> service;
};

cs::CreateWorldRequest create_world_request(WorldHarness& h, CommandId command,
                                            std::string_view canon = "world-canon-v1") {
    cs::CreateWorldRequest request;
    request.key = h.key;
    request.creator = h.owner;
    request.owner_cell = h.authority.owner;
    request.owner_epoch = h.authority.epoch;
    request.canon = world_pg::bytes_of(canon);
    request.canon_schema = 1;
    request.lifecycle = cell::Lifecycle::active;
    request.command = command;
    return request;
}

cs::PublishWorldRoleRequest role_request(WorldHarness& h, PrincipalId actor, CommandId command,
                                         std::string role_name, w::PermissionMask permissions,
                                         std::uint8_t max_delegation_depth) {
    cs::PublishWorldRoleRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.role_name = std::move(role_name);
    request.permissions = permissions;
    request.max_delegation_depth = max_delegation_depth;
    return request;
}

cs::IssueWorldGrantRequest grant_request(WorldHarness& h, PrincipalId actor, CommandId command,
                                         PrincipalId principal, std::string role_name,
                                         std::uint32_t role_revision = 0,
                                         w::PermissionMask extra_permissions = 0,
                                         std::optional<cell::UnixMillis> expires_at = std::nullopt) {
    cs::IssueWorldGrantRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.principal = principal;
    request.role_name = std::move(role_name);
    request.role_revision = role_revision;
    request.extra_permissions = extra_permissions;
    request.expires_at = expires_at;
    return request;
}

cs::RevokeWorldGrantRequest revoke_request(WorldHarness& h, PrincipalId actor, CommandId command,
                                           w::GrantId grant) {
    cs::RevokeWorldGrantRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.grant = grant;
    return request;
}

cs::AddWorldOwnerRequest add_owner_request(WorldHarness& h, PrincipalId actor, CommandId command,
                                           PrincipalId principal) {
    cs::AddWorldOwnerRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.principal = principal;
    return request;
}

cs::RemoveWorldOwnerRequest remove_owner_request(WorldHarness& h, PrincipalId actor,
                                                 CommandId command, PrincipalId principal) {
    cs::RemoveWorldOwnerRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.principal = principal;
    return request;
}

cs::SetWorldLifecycleRequest lifecycle_request(WorldHarness& h, PrincipalId actor,
                                               CommandId command, cell::Lifecycle lifecycle) {
    cs::SetWorldLifecycleRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.lifecycle = lifecycle;
    return request;
}

cs::WorldCreateResult require_world_created(const cs::WorldCreateOutcome& outcome) {
    if (const auto* created = std::get_if<cs::WorldCreateResult>(&outcome)) return *created;
    if (const auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        FAIL("create_world rejected: " << rejected->reason.code << " / "
                                       << rejected->reason.message);
    }
    if (const auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
        FAIL("create_world unknown: " << unknown->observation_error.code << " / "
                                      << unknown->observation_error.message);
    }
    FAIL("unexpected create_world outcome");
    std::abort();
}

std::string require_create_rejected(const cs::WorldCreateOutcome& outcome,
                                    const char* what) {
    if (const auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        return rejected->reason.code;
    }
    if (const auto* created = std::get_if<cs::WorldCreateResult>(&outcome)) {
        FAIL(what << " unexpectedly committed at head=" << created->version.head.value);
    }
    if (const auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
        FAIL(what << " unknown: " << unknown->observation_error.code);
    }
    FAIL("unexpected create_world outcome");
    std::abort();
}

cs::WorldCommandResult require_committed(const cs::WorldCommandOutcome& outcome,
                                         const char* what) {
    if (const auto* committed = std::get_if<cs::WorldCommandResult>(&outcome)) return *committed;
    if (const auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        FAIL(what << " rejected: " << rejected->reason.code << " / "
                  << rejected->reason.message);
    }
    if (const auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
        FAIL(what << " unknown: " << unknown->observation_error.code << " / "
                  << unknown->observation_error.message);
    }
    FAIL("unexpected world command outcome");
    std::abort();
}

std::string require_rejected(const cs::WorldCommandOutcome& outcome, const char* what) {
    if (const auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        return rejected->reason.code;
    }
    if (const auto* committed = std::get_if<cs::WorldCommandResult>(&outcome)) {
        FAIL(what << " unexpectedly committed at head=" << committed->version.head.value);
    }
    if (const auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
        FAIL(what << " unknown: " << unknown->observation_error.code);
    }
    FAIL("unexpected world command outcome");
    std::abort();
}

template <class T>
const T& require_ok(const Result<T>& result, const char* what) {
    if (!result) FAIL(what << " failed: " << result.error().code << " / " << result.error().message);
    return *result;
}

template <class T>
std::string require_read_rejected(const Result<T>& result, const char* what) {
    if (result) FAIL(what << " unexpectedly succeeded");
    return result.error().code;
}

const w::GrantView* find_grant(const w::GrantPage& page, w::GrantId id) {
    for (const auto& view : page.grants) {
        if (view.grant.id == id) return &view;
    }
    return nullptr;
}

const w::OwnerEntry* find_owner(const std::vector<w::OwnerEntry>& owners, PrincipalId principal) {
    for (const auto& owner : owners) {
        if (owner.principal == principal) return &owner;
    }
    return nullptr;
}

cs::WorldCreateResult create_world(WorldHarness& h, CommandId command,
                                   std::string_view canon = "world-canon-v1") {
    return require_world_created(
        h.service->create_world(create_world_request(h, command, canon)));
}

void require_world_fact(const cell_pg::Fixture& pg, const WorldHarness& h,
                        const CommandId& command, const std::string& kind) {
    cell_pg::Args args;
    args.id(h.control.tenant);
    args.id(h.control.stream);
    args.add(kind);
    args.id(command);
    auto rows = cell_pg::sql(pg.conn,
        "SELECT count(*) FROM oly_cell.facts WHERE tenant_id = $1 AND stream_id = $2 "
        "AND kind = $3 AND origin_command_id = $4", args);
    REQUIRE(PQntuples(rows) == 1);
    CHECK(cell_pg::integer(rows, 0, 0) == 1);
}

void require_acl_zero_or_missing(PGconn* conn, const cell::StreamKey& stream,
                                 PrincipalId principal) {
    CHECK(world_pg::acl_permissions_or_zero(conn, stream, principal) == 0);
}

bool identity_conflict_code(std::string_view code) {
    return code.find("identity_conflict") != std::string_view::npos ||
           code == "cell.stream_exists" || code == "world.world_exists";
}

bool permission_denied_code(std::string_view code) {
    return code == "world.permission_denied" || code == "cell.permission_denied";
}

bool lifecycle_denied_code(std::string_view code) {
    return code == "world.lifecycle_denied" || code == "cell.lifecycle_denied";
}

void require_invalid_grant_expiry(std::string_view code) {
    INFO("expiry rejection code: " << code);
    CHECK((code == "world.invalid_grant_expiry" ||
           code.starts_with("world.invalid_grant_expiry")));
}

} // namespace

TEST_CASE("World PG creates atomically and replays genesis idempotently",
          "[integration][cell_pg][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world integration skipped");
    WorldHarness h{*pg};
    const auto command = h.new_command();
    auto request = create_world_request(h, command);

    const auto created = require_world_created(h.service->create_world(request));
    CHECK_FALSE(created.replayed);
    CHECK(created.key == h.key);
    CHECK(created.version.head.value == 1);
    world_pg::require_evidence(created.evidence);
    CHECK(created.receipt.state == cell::CommandState::committed);
    CHECK(created.receipt.identity.key.resource == h.control);
    CHECK(created.receipt.identity.key.principal == h.owner);
    CHECK(created.receipt.identity.key.command == command);
    CHECK_FALSE(created.receipt.identity.key.action.empty());

    const auto replay = require_world_created(h.service->create_world(request));
    CHECK(replay.replayed);
    CHECK(replay.version == created.version);
    CHECK(world_pg::same_receipt(replay.receipt, created.receipt));

    auto other_command = request;
    other_command.command = h.new_command();
    CHECK(identity_conflict_code(require_create_rejected(
              h.service->create_world(other_command), "create different command")));
    auto other_canon = request;
    other_canon.canon = world_pg::bytes_of("different-canon");
    CHECK(identity_conflict_code(require_create_rejected(
              h.service->create_world(other_canon), "create same command different canon")));

    const auto member = h.new_principal();
    const auto owner_view_res = h.service->get_world(cs::WorldReadRequest{h.key, h.owner});
    const auto& owner_view = require_ok(owner_view_res, "get_world owner");
    CHECK(owner_view.world.key == h.key);
    CHECK(owner_view.world.canon == request.canon);
    CHECK(owner_view.world.canon_schema == 1);
    CHECK(owner_view.world.canon_digest == sha256(std::span<const std::byte>{request.canon}));
    CHECK(owner_view.world.lifecycle == cell::Lifecycle::active);
    CHECK(owner_view.world.created_by == h.owner);
    CHECK(owner_view.world.created_at.value > 0);
    REQUIRE(owner_view.world.owners.size() == 1);
    CHECK(owner_view.world.owners[0].principal == h.owner);
    CHECK(owner_view.world.owners[0].granted_by == h.owner);
    CHECK(owner_view.world.owners[0].created_at.value > 0);
    CHECK(owner_view.version.head.value == 1);
    CHECK(owner_view.reader_permissions == w::all_world_permissions);

    CHECK(require_read_rejected(h.service->get_world(cs::WorldReadRequest{h.key, member}),
                                "get_world non-member") == "world.permission_denied");
    CHECK(require_read_rejected(h.service->list_world_roles(cs::ListWorldRolesRequest{h.key, member}),
                                "list roles non-member") == "world.permission_denied");
    CHECK(require_read_rejected(h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, member}),
                                "list grants non-member") == "world.permission_denied");

    const w::WorldKey missing_key{h.control.tenant, pg->next_id<w::WorldId>()};
    CHECK(require_read_rejected(h.service->get_world(cs::WorldReadRequest{missing_key, h.owner}),
                                "get_world missing") == "world.not_found");
    CHECK(require_read_rejected(
              h.service->list_world_roles(cs::ListWorldRolesRequest{missing_key, h.owner}),
              "list roles missing") == "world.not_found");
    CHECK(require_read_rejected(
              h.service->list_world_grants(cs::ListWorldGrantsRequest{missing_key, h.owner}),
              "list grants missing") == "world.not_found");

    cell_pg::Args world_args;
    world_args.id(h.control.tenant);
    world_args.id(h.key.world);
    auto world_rows = cell_pg::sql(pg->conn,
        "SELECT partition_id, encode(canon, 'hex'), canon_schema, "
        "encode(canon_digest, 'hex'), lifecycle::text, created_at_ms, encode(created_by, 'hex') "
        "FROM oly_cell.worlds WHERE tenant_id = $1 AND world_id = $2", world_args);
    REQUIRE(PQntuples(world_rows) == 1);
    CHECK(cell_pg::integer(world_rows, 0, 0) == cell::partition_for(h.control).value);
    CHECK(cell_pg::text(world_rows, 0, 1) == world_pg::hex_of(request.canon));
    CHECK(cell_pg::integer(world_rows, 0, 2) == 1);
    CHECK(cell_pg::text(world_rows, 0, 3) == owner_view.world.canon_digest.str());
    CHECK(cell_pg::text(world_rows, 0, 4) == "active");
    CHECK(cell_pg::integer(world_rows, 0, 5) == owner_view.world.created_at.value);
    CHECK(cell_pg::text(world_rows, 0, 6) == world_pg::id_hex(h.owner));

    cell_pg::Args owner_args;
    owner_args.id(h.control.tenant);
    owner_args.id(h.key.world);
    owner_args.id(h.owner);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.world_owners WHERE tenant_id = $1 AND world_id = $2 "
        "AND principal_id = $3 AND granted_by = $3", owner_args) == 1);
    CHECK(world_pg::acl_permissions(pg->conn, h.control, h.owner) ==
          std::optional<std::int64_t>{static_cast<std::int64_t>(w::all_world_permissions)});

    CHECK(world_pg::fact_count(pg->conn, h.control) == 1);
    CHECK(world_pg::fact_kinds(pg->conn, h.control) ==
          std::vector<std::string>{"world.created"});
    cell_pg::Args fact_args;
    fact_args.id(h.control.tenant);
    fact_args.id(h.control.stream);
    auto fact_rows = cell_pg::sql(pg->conn,
        "SELECT encode(payload, 'hex'), encode(origin_command_id, 'hex') "
        "FROM oly_cell.facts WHERE tenant_id = $1 AND stream_id = $2 ORDER BY seq",
        fact_args);
    REQUIRE(PQntuples(fact_rows) == 1);
    CHECK(cell_pg::text(fact_rows, 0, 1) == world_pg::id_hex(command));
    const auto event_bytes = world_pg::decode_hex_bytea(
        "\\x" + cell_pg::text(fact_rows, 0, 0));
    const auto event = w::decode_world_event(event_bytes);
    const auto& decoded = require_ok(event, "decode world.created event");
    CHECK(decoded.kind == w::WorldEventKind::world_created);
    CHECK(decoded.canon_schema == 1);
    CHECK(decoded.canon_digest == owner_view.world.canon_digest);
    CHECK(decoded.actor == h.owner);
    CHECK(decoded.at.value > 0);

    CHECK(world_pg::terminal_receipt_count(pg->conn, h.control, command) == 1);
    cell_pg::Args receipt_args;
    receipt_args.id(h.control.tenant);
    receipt_args.id(h.control.stream);
    receipt_args.id(command);
    auto receipt_rows = cell_pg::sql(pg->conn,
        "SELECT state::text, terminal_at_ms IS NOT NULL FROM oly_cell.receipts "
        "WHERE tenant_id = $1 AND stream_id = $2 AND command_id = $3", receipt_args);
    REQUIRE(PQntuples(receipt_rows) == 1);
    CHECK(cell_pg::text(receipt_rows, 0, 0) == "committed");
    CHECK(cell_pg::text(receipt_rows, 0, 1) == "t");
}

TEST_CASE("World PG role revisions are immutable and existing grants stay pinned",
          "[integration][cell_pg][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world integration skipped");
    WorldHarness h{*pg};
    create_world(h, h.new_command());

    const auto role_v1_cmd = h.new_command();
    auto role_v1 = role_request(h, h.owner, role_v1_cmd, "editor",
                                w::perm_read_world | w::perm_manage_members, 2);
    const auto published_v1 = require_committed(h.service->publish_world_role(role_v1),
                                                 "publish editor v1");
    CHECK(published_v1.effect.kind == w::WorldEffectKind::role_published);
    CHECK(published_v1.effect.role_name == "editor");
    CHECK(published_v1.effect.role_revision == 1u);
    CHECK(published_v1.version.head.value == 2);
    world_pg::require_evidence(published_v1.evidence);
    CHECK(world_pg::terminal_receipt_count(pg->conn, h.control, role_v1_cmd) == 1);

    const auto roles_one = require_ok(h.service->list_world_roles(cs::ListWorldRolesRequest{h.key, h.owner}),
                                     "list roles v1");
    REQUIRE(roles_one.roles.size() == 1);
    CHECK(roles_one.roles[0].policy.name == "editor");
    CHECK(roles_one.roles[0].policy.revision == 1u);
    CHECK(roles_one.roles[0].policy.permissions == (w::perm_read_world | w::perm_manage_members));
    CHECK(roles_one.roles[0].policy.max_delegation_depth == 2);
    CHECK(roles_one.roles[0].created_by == h.owner);
    CHECK(roles_one.roles[0].created_at.value > 0);

    const auto member_a = h.new_principal();
    const auto grant_a_cmd = h.new_command();
    auto grant_a_req = grant_request(h, h.owner, grant_a_cmd, member_a, "editor");
    const auto granted_a = require_committed(h.service->issue_world_grant(grant_a_req),
                                             "grant editor to A");
    CHECK(granted_a.effect.kind == w::WorldEffectKind::grant_issued);
    CHECK(granted_a.effect.role_name == "editor");
    CHECK(granted_a.effect.role_revision == 1u);
    CHECK_FALSE(granted_a.effect.parent_grant_id.has_value());
    CHECK(granted_a.effect.delegation_depth == 0);
    CHECK(granted_a.effect.remaining_delegation == 2);
    REQUIRE_FALSE(granted_a.effect.grant_id.is_nil());
    const auto grant_a_id = granted_a.effect.grant_id;

    const auto role_v2_cmd = h.new_command();
    auto role_v2 = role_request(h, h.owner, role_v2_cmd, "editor",
                                w::perm_read_world | w::perm_manage_roles, 1);
    const auto published_v2 = require_committed(h.service->publish_world_role(role_v2),
                                                 "publish editor v2");
    CHECK(published_v2.effect.kind == w::WorldEffectKind::role_published);
    CHECK(published_v2.effect.role_revision == 2u);
    CHECK(published_v2.version.head.value == 4);

    const auto roles_two = require_ok(h.service->list_world_roles(cs::ListWorldRolesRequest{h.key, h.owner}),
                                     "list roles v2");
    REQUIRE(roles_two.roles.size() == 1);
    CHECK(roles_two.roles[0].policy.name == "editor");
    CHECK(roles_two.roles[0].policy.revision == 2u);
    CHECK(roles_two.roles[0].policy.permissions == (w::perm_read_world | w::perm_manage_roles));
    CHECK(roles_two.roles[0].policy.max_delegation_depth == 1);
    cell_pg::Args role_count_args;
    role_count_args.id(h.control.tenant);
    role_count_args.id(h.key.world);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.world_roles WHERE tenant_id = $1 AND world_id = $2 "
        "AND role_name = 'editor'", role_count_args) == 2);

    const auto grants_after_v2 = require_ok(
        h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, h.owner}), "list grants v2");
    const auto* pinned = find_grant(grants_after_v2, grant_a_id);
    REQUIRE(pinned != nullptr);
    CHECK(pinned->grant.role_revision == 1u);
    CHECK(pinned->role_permissions == (w::perm_read_world | w::perm_manage_members));
    CHECK(pinned->effective_permissions == (w::perm_read_world | w::perm_manage_members));

    const auto member_b = h.new_principal();
    const auto grant_b_cmd = h.new_command();
    auto grant_b_req = grant_request(h, h.owner, grant_b_cmd, member_b, "editor");
    const auto granted_b = require_committed(h.service->issue_world_grant(grant_b_req),
                                             "grant editor v2 to B");
    CHECK(granted_b.effect.role_revision == 2u);
    const auto grant_b_id = granted_b.effect.grant_id;
    const auto grants_after_b = require_ok(
        h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, h.owner}), "list grants with B");
    const auto* current = find_grant(grants_after_b, grant_b_id);
    REQUIRE(current != nullptr);
    CHECK(current->grant.role_revision == 2u);
    CHECK(current->role_permissions == (w::perm_read_world | w::perm_manage_roles));
    CHECK(current->effective_permissions == (w::perm_read_world | w::perm_manage_roles));

    cell_pg::Args role_args;
    role_args.id(h.control.tenant);
    role_args.id(h.key.world);
    role_args.add("editor");
    role_args.integer(1);
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.world_roles SET permissions = 1 "
        "WHERE tenant_id = $1 AND world_id = $2 AND role_name = $3 AND revision = $4",
        role_args, "world.role_immutable");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.world_roles "
        "WHERE tenant_id = $1 AND world_id = $2 AND role_name = $3 AND revision = $4",
        role_args, "world.role_immutable");

    const auto replay_v1 = require_committed(h.service->publish_world_role(role_v1),
                                             "replay editor v1");
    CHECK(replay_v1.replayed);
    CHECK(replay_v1.version == published_v1.version);
    CHECK(replay_v1.effect == published_v1.effect);
    CHECK(world_pg::same_receipt(replay_v1.receipt, published_v1.receipt));
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.world_roles WHERE tenant_id = $1 AND world_id = $2 "
        "AND role_name = 'editor'", role_count_args) == 2);

    auto conflict_v1 = role_v1;
    conflict_v1.permissions = w::perm_read_world;
    CHECK(require_rejected(h.service->publish_world_role(conflict_v1), "role conflict")
              .find("identity_conflict") != std::string::npos);

    CHECK(world_pg::fact_kinds(pg->conn, h.control) ==
          (std::vector<std::string>{"world.created", "world.role.published",
                                    "world.grant.issued", "world.role.published",
                                    "world.grant.issued"}));
    require_world_fact(*pg, h, role_v1_cmd, "world.role.published");
    require_world_fact(*pg, h, grant_a_cmd, "world.grant.issued");
    require_world_fact(*pg, h, role_v2_cmd, "world.role.published");
    require_world_fact(*pg, h, grant_b_cmd, "world.grant.issued");
}

TEST_CASE("World PG grants enforce delegation bounds expiry and recursive revocation",
          "[integration][cell_pg][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world integration skipped");
    WorldHarness h{*pg};
    create_world(h, h.new_command());
    const auto role_cmd = h.new_command();
    require_committed(h.service->publish_world_role(
        role_request(h, h.owner, role_cmd, "editor",
                     w::perm_read_world | w::perm_manage_members, 1)),
        "publish editor depth 1");

    const auto member_a = h.new_principal();
    const auto member_b = h.new_principal();
    const auto member_c = h.new_principal();
    const auto member_d = h.new_principal();
    const auto member_e = h.new_principal();

    const auto grant_a_cmd = h.new_command();
    const auto granted_a = require_committed(h.service->issue_world_grant(
        grant_request(h, h.owner, grant_a_cmd, member_a, "editor", 0, w::perm_create_scene)),
        "grant editor+extra to A");
    CHECK(granted_a.effect.kind == w::WorldEffectKind::grant_issued);
    CHECK(granted_a.effect.role_revision == 1u);
    CHECK_FALSE(granted_a.effect.parent_grant_id.has_value());
    CHECK(granted_a.effect.delegation_depth == 0);
    CHECK(granted_a.effect.remaining_delegation == 1);
    const auto grant_a_id = granted_a.effect.grant_id;

    const auto grants_a = require_ok(h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, h.owner}),
                                     "list grants A");
    const auto* view_a = find_grant(grants_a, grant_a_id);
    REQUIRE(view_a != nullptr);
    CHECK(view_a->grant.extra_permissions == w::perm_create_scene);
    CHECK(view_a->role_permissions == (w::perm_read_world | w::perm_manage_members));
    CHECK(view_a->effective_permissions ==
          (w::perm_read_world | w::perm_manage_members | w::perm_create_scene));
    const auto world_a = require_ok(h.service->get_world(cs::WorldReadRequest{h.key, member_a}),
                                    "get_world A");
    CHECK(world_a.reader_permissions ==
          (w::perm_read_world | w::perm_manage_members | w::perm_create_scene));

    CHECK(permission_denied_code(require_rejected(h.service->publish_world_role(
              role_request(h, member_a, h.new_command(), "hack", w::perm_read_world, 0)),
              "A publish role")));

    const auto overreach_code = require_rejected(h.service->issue_world_grant(
        grant_request(h, member_a, h.new_command(), member_b, "editor", 0, w::perm_manage_roles)),
        "A overreach grant");
    CHECK((overreach_code == "world.no_delegation_authority" ||
           overreach_code == "world.permission_denied"));

    const auto grant_b_cmd = h.new_command();
    const auto granted_b = require_committed(h.service->issue_world_grant(
        grant_request(h, member_a, grant_b_cmd, member_b, "editor")), "A grant to B");
    CHECK(granted_b.effect.kind == w::WorldEffectKind::grant_issued);
    CHECK(granted_b.effect.parent_grant_id == std::optional<w::GrantId>{grant_a_id});
    CHECK(granted_b.effect.delegation_depth == 1);
    CHECK(granted_b.effect.remaining_delegation == 0);
    CHECK(granted_b.effect.role_revision == 1u);
    const auto grant_b_id = granted_b.effect.grant_id;

    const auto world_b = require_ok(h.service->get_world(cs::WorldReadRequest{h.key, member_b}),
                                    "get_world B");
    CHECK(world_b.reader_permissions == (w::perm_read_world | w::perm_manage_members));

    const auto depth_code = require_rejected(h.service->issue_world_grant(
        grant_request(h, member_b, h.new_command(), member_c, "editor")), "B exhausted delegation");
    CHECK((depth_code == "world.no_delegation_authority" ||
           depth_code == "world.delegation_depth_exhausted"));

    const auto now_ms = world_pg::wall_now(pg->conn);
    const auto expired_now_code = require_rejected(h.service->issue_world_grant(
        grant_request(h, h.owner, h.new_command(), member_c, "editor", 0, 0,
                      cell::UnixMillis{now_ms})), "grant expires now");
    require_invalid_grant_expiry(expired_now_code);
    const auto expired_past_code = require_rejected(h.service->issue_world_grant(
        grant_request(h, h.owner, h.new_command(), member_c, "editor", 0, 0,
                      cell::UnixMillis{now_ms - 1000})), "grant expires past");
    require_invalid_grant_expiry(expired_past_code);

    const auto future_ms = now_ms + 3'600'000;
    const auto grant_d_cmd = h.new_command();
    const auto granted_d = require_committed(h.service->issue_world_grant(
        grant_request(h, h.owner, grant_d_cmd, member_d, "editor", 0, 0,
                      cell::UnixMillis{future_ms})), "grant finite expiry to D");
    CHECK(granted_d.effect.role_revision == 1u);
    CHECK(granted_d.effect.delegation_depth == 0);
    CHECK(granted_d.effect.remaining_delegation == 1);
    const auto grant_d_id = granted_d.effect.grant_id;

    const auto grants_with_d = require_ok(
        h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, h.owner}), "list grants D");
    const auto* view_d = find_grant(grants_with_d, grant_d_id);
    REQUIRE(view_d != nullptr);
    CHECK(view_d->grant.expires_at == std::optional<cell::UnixMillis>{cell::UnixMillis{future_ms}});

    const auto later_code = require_rejected(h.service->issue_world_grant(
        grant_request(h, member_d, h.new_command(), member_e, "editor", 0, 0,
                      cell::UnixMillis{future_ms + 1000})), "child expires later than parent");
    require_invalid_grant_expiry(later_code);
    const auto missing_code = require_rejected(h.service->issue_world_grant(
        grant_request(h, member_d, h.new_command(), member_e, "editor")),
        "child missing expiry under finite parent");
    require_invalid_grant_expiry(missing_code);

    const auto child_expiry = now_ms + 1'800'000;
    const auto grant_e_cmd = h.new_command();
    const auto granted_e = require_committed(h.service->issue_world_grant(
        grant_request(h, member_d, grant_e_cmd, member_e, "editor", 0, 0,
                      cell::UnixMillis{child_expiry})), "D grants valid child expiry to E");
    CHECK(granted_e.effect.parent_grant_id == std::optional<w::GrantId>{grant_d_id});
    CHECK(granted_e.effect.delegation_depth == 1);
    CHECK(granted_e.effect.remaining_delegation == 0);
    const auto grant_e_id = granted_e.effect.grant_id;
    const auto grants_with_e = require_ok(
        h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, h.owner}), "list grants E");
    const auto* view_e = find_grant(grants_with_e, grant_e_id);
    REQUIRE(view_e != nullptr);
    CHECK(view_e->grant.expires_at ==
          std::optional<cell::UnixMillis>{cell::UnixMillis{child_expiry}});

    const auto revoke_cmd = h.new_command();
    auto revoke_a = revoke_request(h, h.owner, revoke_cmd, grant_a_id);
    const auto revoked = require_committed(h.service->revoke_world_grant(revoke_a),
                                           "revoke A");
    CHECK(revoked.effect.kind == w::WorldEffectKind::grant_revoked);
    CHECK(revoked.effect.grant_id == grant_a_id);
    CHECK(revoked.effect.cascaded_revocations == 1u);
    world_pg::require_evidence(revoked.evidence);
    CHECK(world_pg::terminal_receipt_count(pg->conn, h.control, revoke_cmd) == 1);

    CHECK(require_read_rejected(h.service->get_world(cs::WorldReadRequest{h.key, member_a}),
                                "get_world revoked A") == "world.permission_denied");
    CHECK(require_read_rejected(h.service->get_world(cs::WorldReadRequest{h.key, member_b}),
                                "get_world revoked B") == "world.permission_denied");
    CHECK(require_read_rejected(h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, member_a}),
                                "list grants revoked A") == "world.permission_denied");
    require_acl_zero_or_missing(pg->conn, h.control, member_a);
    require_acl_zero_or_missing(pg->conn, h.control, member_b);

    const auto grants_after_revoke = require_ok(
        h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, h.owner}), "list after revoke");
    const auto* revoked_a = find_grant(grants_after_revoke, grant_a_id);
    const auto* revoked_b = find_grant(grants_after_revoke, grant_b_id);
    REQUIRE(revoked_a != nullptr);
    REQUIRE(revoked_b != nullptr);
    CHECK(revoked_a->grant.revoked_at.has_value());
    CHECK(revoked_b->grant.revoked_at.has_value());
    CHECK(revoked_a->effective_permissions == 0);
    CHECK(revoked_b->effective_permissions == 0);
    CHECK(find_grant(grants_after_revoke, grant_d_id) != nullptr);
    CHECK(find_grant(grants_after_revoke, grant_e_id) != nullptr);

    for (const auto& [grant, expected] : {std::pair{grant_a_id, true}, {grant_b_id, true}}) {
        cell_pg::Args args;
        args.id(h.control.tenant);
        args.id(h.key.world);
        args.id(grant);
        CHECK(world_pg::count_rows(pg->conn,
            "SELECT count(*) FROM oly_cell.world_grants WHERE tenant_id = $1 AND world_id = $2 "
            "AND grant_id = $3 AND revoked_at_ms IS NOT NULL", args) == (expected ? 1 : 0));
    }

    const auto replay_revoke = require_committed(h.service->revoke_world_grant(revoke_a),
                                                 "replay revoke A");
    CHECK(replay_revoke.replayed);
    CHECK(replay_revoke.version == revoked.version);
    CHECK(replay_revoke.effect == revoked.effect);
    CHECK(world_pg::same_receipt(replay_revoke.receipt, revoked.receipt));

    const auto missing_revoke_code = require_rejected(h.service->revoke_world_grant(
        revoke_request(h, h.owner, h.new_command(), pg->next_id<w::GrantId>())),
        "revoke missing grant");
    CHECK(missing_revoke_code == "world.grant_not_found");

    auto conflicting_revoke = revoke_request(h, h.owner, revoke_cmd, grant_d_id);
    CHECK(require_rejected(h.service->revoke_world_grant(conflicting_revoke),
                           "revoke command conflict")
              .find("identity_conflict") != std::string::npos);

    cell_pg::Args grant_a_args;
    grant_a_args.id(h.control.tenant);
    grant_a_args.id(h.key.world);
    grant_a_args.id(grant_a_id);
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.world_grants SET revoked_at_ms = NULL "
        "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3",
        grant_a_args, "world.grant_immutable");
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.world_grants SET extra_permissions = extra_permissions + 1 "
        "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3",
        grant_a_args, "world.grant_immutable");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.world_grants "
        "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3",
        grant_a_args, "world.grant_immutable");

    CHECK(world_pg::fact_kinds(pg->conn, h.control) ==
          (std::vector<std::string>{"world.created", "world.role.published",
                                    "world.grant.issued", "world.grant.issued",
                                    "world.grant.issued", "world.grant.issued",
                                    "world.grant.revoked"}));
    require_world_fact(*pg, h, grant_a_cmd, "world.grant.issued");
    require_world_fact(*pg, h, grant_b_cmd, "world.grant.issued");
    require_world_fact(*pg, h, grant_d_cmd, "world.grant.issued");
    require_world_fact(*pg, h, grant_e_cmd, "world.grant.issued");
    require_world_fact(*pg, h, revoke_cmd, "world.grant.revoked");
}

TEST_CASE("World PG owners enforce last-owner protection and ACL mirror removal",
          "[integration][cell_pg][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world integration skipped");
    WorldHarness h{*pg};
    create_world(h, h.new_command());

    const auto reader_role_cmd = h.new_command();
    require_committed(h.service->publish_world_role(
        role_request(h, h.owner, reader_role_cmd, "reader", w::perm_read_world, 0)),
        "publish reader role");

    const auto owner1 = h.owner;
    const auto owner2 = h.new_principal();
    const auto add_owner2_cmd = h.new_command();
    const auto added_owner2 = require_committed(h.service->add_world_owner(
        add_owner_request(h, owner1, add_owner2_cmd, owner2)), "add owner2");
    CHECK(added_owner2.effect.kind == w::WorldEffectKind::owner_added);

    const auto view_owner2 = require_ok(h.service->get_world(cs::WorldReadRequest{h.key, owner2}),
                                        "get_world owner2");
    CHECK(view_owner2.reader_permissions == w::all_world_permissions);
    CHECK(find_owner(view_owner2.world.owners, owner1) != nullptr);
    CHECK(find_owner(view_owner2.world.owners, owner2) != nullptr);
    CHECK(world_pg::acl_permissions(pg->conn, h.control, owner2) ==
          std::optional<std::int64_t>{static_cast<std::int64_t>(w::all_world_permissions)});

    const auto grant_owner1_cmd = h.new_command();
    const auto granted_owner1 = require_committed(h.service->issue_world_grant(
        grant_request(h, owner2, grant_owner1_cmd, owner1, "reader")),
        "grant reader to owner1");
    CHECK(granted_owner1.effect.kind == w::WorldEffectKind::grant_issued);
    const auto owner1_grant_id = granted_owner1.effect.grant_id;

    const auto remove_owner1_cmd = h.new_command();
    const auto removed_owner1 = require_committed(h.service->remove_world_owner(
        remove_owner_request(h, owner2, remove_owner1_cmd, owner1)), "remove owner1");
    CHECK(removed_owner1.effect.kind == w::WorldEffectKind::owner_removed);

    const auto view_owner1_after = require_ok(
        h.service->get_world(cs::WorldReadRequest{h.key, owner1}), "get_world owner1 demoted");
    CHECK(view_owner1_after.reader_permissions == w::perm_read_world);
    CHECK(find_owner(view_owner1_after.world.owners, owner1) == nullptr);
    CHECK(find_owner(view_owner1_after.world.owners, owner2) != nullptr);
    CHECK(world_pg::acl_permissions(pg->conn, h.control, owner1) ==
          std::optional<std::int64_t>{static_cast<std::int64_t>(w::perm_read_world)});
    cell_pg::Args owner_count_args;
    owner_count_args.id(h.control.tenant);
    owner_count_args.id(h.key.world);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.world_owners WHERE tenant_id = $1 AND world_id = $2",
        owner_count_args) == 1);

    CHECK(permission_denied_code(require_rejected(h.service->publish_world_role(
              role_request(h, owner1, h.new_command(), "denied", w::perm_read_world, 0)),
              "demoted owner publish")));
    CHECK(permission_denied_code(require_rejected(h.service->add_world_owner(
              add_owner_request(h, owner1, h.new_command(), h.new_principal())),
              "demoted owner add")));

    const auto owner3 = h.new_principal();
    const auto add_owner3_cmd = h.new_command();
    const auto added_owner3 = require_committed(h.service->add_world_owner(
        add_owner_request(h, owner2, add_owner3_cmd, owner3)), "add owner3");
    CHECK(added_owner3.effect.kind == w::WorldEffectKind::owner_added);
    const auto view_owner3 = require_ok(h.service->get_world(cs::WorldReadRequest{h.key, owner3}),
                                        "get_world owner3");
    CHECK(view_owner3.reader_permissions == w::all_world_permissions);
    CHECK(world_pg::acl_permissions(pg->conn, h.control, owner3) ==
          std::optional<std::int64_t>{static_cast<std::int64_t>(w::all_world_permissions)});

    const auto remove_owner3_cmd = h.new_command();
    const auto removed_owner3 = require_committed(h.service->remove_world_owner(
        remove_owner_request(h, owner2, remove_owner3_cmd, owner3)), "remove owner3");
    CHECK(removed_owner3.effect.kind == w::WorldEffectKind::owner_removed);
    CHECK(require_read_rejected(h.service->get_world(cs::WorldReadRequest{h.key, owner3}),
                                "get_world removed owner3") == "world.permission_denied");
    require_acl_zero_or_missing(pg->conn, h.control, owner3);

    CHECK(require_rejected(h.service->remove_world_owner(
              remove_owner_request(h, owner2, h.new_command(), owner2)),
              "remove last owner") == "world.last_owner");
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.world_owners WHERE tenant_id = $1 AND world_id = $2",
        owner_count_args) == 1);

    cell_pg::Args last_owner_args;
    last_owner_args.id(h.control.tenant);
    last_owner_args.id(h.key.world);
    last_owner_args.id(owner2);
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.world_owners WHERE tenant_id = $1 AND world_id = $2 "
        "AND principal_id = $3", last_owner_args, "world.last_owner");
    cell_pg::Args owner_update_args;
    owner_update_args.id(h.control.tenant);
    owner_update_args.id(h.key.world);
    owner_update_args.id(owner2);
    owner_update_args.id(owner1);
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.world_owners SET granted_by = $4 WHERE tenant_id = $1 "
        "AND world_id = $2 AND principal_id = $3", owner_update_args, "world.owner_immutable");

    cell_pg::Args world_args;
    world_args.id(h.control.tenant);
    world_args.id(h.key.world);
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.worlds SET canon = '\\x00'::bytea WHERE tenant_id = $1 "
        "AND world_id = $2", world_args, "world.immutable");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.worlds WHERE tenant_id = $1 AND world_id = $2",
        world_args, "world.immutable");

    CHECK(world_pg::fact_kinds(pg->conn, h.control) ==
          (std::vector<std::string>{"world.created", "world.role.published",
                                    "world.owner.added", "world.grant.issued",
                                    "world.owner.removed", "world.owner.added",
                                    "world.owner.removed"}));
    require_world_fact(*pg, h, add_owner2_cmd, "world.owner.added");
    require_world_fact(*pg, h, grant_owner1_cmd, "world.grant.issued");
    require_world_fact(*pg, h, remove_owner1_cmd, "world.owner.removed");
    require_world_fact(*pg, h, add_owner3_cmd, "world.owner.added");
    require_world_fact(*pg, h, remove_owner3_cmd, "world.owner.removed");
    (void)owner1_grant_id;
    (void)reader_role_cmd;
}

TEST_CASE("World PG lifecycle gates mutations and archived worlds stay readable",
          "[integration][cell_pg][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world integration skipped");
    WorldHarness h{*pg};
    create_world(h, h.new_command());

    const auto editor_cmd = h.new_command();
    require_committed(h.service->publish_world_role(
        role_request(h, h.owner, editor_cmd, "editor",
                     w::perm_read_world | w::perm_manage_members, 1)),
        "publish editor");

    const auto member = h.new_principal();
    const auto member_grant_cmd = h.new_command();
    const auto granted = require_committed(h.service->issue_world_grant(
        grant_request(h, h.owner, member_grant_cmd, member, "editor")),
        "grant editor to member");
    const auto member_grant_id = granted.effect.grant_id;

    const auto freeze_cmd = h.new_command();
    const auto frozen = require_committed(h.service->set_world_lifecycle(
        lifecycle_request(h, h.owner, freeze_cmd, cell::Lifecycle::frozen)), "freeze world");
    CHECK(frozen.effect.kind == w::WorldEffectKind::lifecycle_changed);
    CHECK(frozen.effect.lifecycle == cell::Lifecycle::frozen);
    CHECK(require_ok(h.service->get_world(cs::WorldReadRequest{h.key, h.owner}),
                     "get_world frozen").world.lifecycle == cell::Lifecycle::frozen);
    cell_pg::Args world_args;
    world_args.id(h.control.tenant);
    world_args.id(h.key.world);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.worlds WHERE tenant_id = $1 AND world_id = $2 "
        "AND lifecycle = 'frozen'", world_args) == 1);
    CHECK(world_pg::fact_count(pg->conn, h.control) == 4);

    CHECK(require_rejected(h.service->publish_world_role(
              role_request(h, h.owner, h.new_command(), "reader", w::perm_read_world, 0)),
              "frozen role publish") == "world.lifecycle_denied");
    CHECK(require_rejected(h.service->add_world_owner(
              add_owner_request(h, h.owner, h.new_command(), h.new_principal())),
              "frozen add owner") == "world.lifecycle_denied");
    CHECK(require_rejected(h.service->issue_world_grant(
              grant_request(h, h.owner, h.new_command(), h.new_principal(), "editor")),
              "frozen grant issue") == "world.lifecycle_denied");
    CHECK(require_rejected(h.service->revoke_world_grant(
              revoke_request(h, h.owner, h.new_command(), member_grant_id)),
              "frozen grant revoke") == "world.lifecycle_denied");
    CHECK(world_pg::fact_count(pg->conn, h.control) == 4);

    const auto frozen_member_view = require_ok(
        h.service->get_world(cs::WorldReadRequest{h.key, member}), "get_world frozen member");
    CHECK(frozen_member_view.reader_permissions ==
          (w::perm_read_world | w::perm_manage_members));
    CHECK(frozen_member_view.world.lifecycle == cell::Lifecycle::frozen);
    CHECK(require_ok(h.service->list_world_roles(cs::ListWorldRolesRequest{h.key, member}),
                     "list roles frozen").roles.size() == 1);
    CHECK(require_ok(h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, member}),
                     "list grants frozen").grants.size() == 1);

    const auto unfreeze_cmd = h.new_command();
    const auto active = require_committed(h.service->set_world_lifecycle(
        lifecycle_request(h, h.owner, unfreeze_cmd, cell::Lifecycle::active)), "unfreeze world");
    CHECK(active.effect.kind == w::WorldEffectKind::lifecycle_changed);
    CHECK(active.effect.lifecycle == cell::Lifecycle::active);
    const auto reader_cmd = h.new_command();
    const auto published_reader = require_committed(h.service->publish_world_role(
        role_request(h, h.owner, reader_cmd, "reader", w::perm_read_world, 0)),
        "publish reader after unfreeze");
    CHECK(published_reader.effect.role_revision == 1u);

    const auto archive_cmd = h.new_command();
    const auto archived = require_committed(h.service->set_world_lifecycle(
        lifecycle_request(h, h.owner, archive_cmd, cell::Lifecycle::archived)), "archive world");
    CHECK(archived.effect.kind == w::WorldEffectKind::lifecycle_changed);
    CHECK(archived.effect.lifecycle == cell::Lifecycle::archived);
    const auto archived_owner = require_ok(
        h.service->get_world(cs::WorldReadRequest{h.key, h.owner}), "get_world archived owner");
    CHECK(archived_owner.world.lifecycle == cell::Lifecycle::archived);
    CHECK(require_ok(h.service->get_world(cs::WorldReadRequest{h.key, member}),
                     "get_world archived member").world.lifecycle == cell::Lifecycle::archived);
    CHECK(require_ok(h.service->list_world_roles(cs::ListWorldRolesRequest{h.key, h.owner}),
                     "list roles archived").roles.size() == 2);
    CHECK(require_ok(h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, h.owner}),
                     "list grants archived").grants.size() == 1);

    CHECK(lifecycle_denied_code(require_rejected(h.service->publish_world_role(
              role_request(h, h.owner, h.new_command(), "third", w::perm_read_world, 0)),
              "archived role publish")));
    CHECK(lifecycle_denied_code(require_rejected(h.service->add_world_owner(
              add_owner_request(h, h.owner, h.new_command(), h.new_principal())),
              "archived add owner")));
    CHECK(lifecycle_denied_code(require_rejected(h.service->issue_world_grant(
              grant_request(h, h.owner, h.new_command(), h.new_principal(), "editor")),
              "archived grant issue")));
    const auto resurrect_code = require_rejected(h.service->set_world_lifecycle(
        lifecycle_request(h, h.owner, h.new_command(), cell::Lifecycle::active)),
        "archived to active");
    CHECK((lifecycle_denied_code(resurrect_code) ||
           resurrect_code.rfind("world.invalid_lifecycle", 0) == 0));

    CHECK(require_ok(h.service->get_world(cs::WorldReadRequest{h.key, h.owner}),
                     "get_world still archived").world.lifecycle == cell::Lifecycle::archived);
    CHECK(world_pg::fact_count(pg->conn, h.control) == 7);
    CHECK(world_pg::fact_kinds(pg->conn, h.control) ==
          (std::vector<std::string>{"world.created", "world.role.published",
                                    "world.grant.issued", "world.lifecycle.changed",
                                    "world.lifecycle.changed", "world.role.published",
                                    "world.lifecycle.changed"}));

    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.worlds SET lifecycle = 'active' WHERE tenant_id = $1 "
        "AND world_id = $2", world_args, "world.lifecycle_denied");
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.worlds SET canon = '\\x00'::bytea WHERE tenant_id = $1 "
        "AND world_id = $2", world_args, "world.immutable");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.worlds WHERE tenant_id = $1 AND world_id = $2",
        world_args, "world.immutable");

    require_world_fact(*pg, h, freeze_cmd, "world.lifecycle.changed");
    require_world_fact(*pg, h, unfreeze_cmd, "world.lifecycle.changed");
    require_world_fact(*pg, h, archive_cmd, "world.lifecycle.changed");
}

TEST_CASE("World PG read lists require permission and commands replay without duplicate facts",
          "[integration][cell_pg][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world integration skipped");
    WorldHarness h{*pg};
    create_world(h, h.new_command());

    const auto outsider = h.new_principal();
    CHECK(require_read_rejected(h.service->list_world_roles(cs::ListWorldRolesRequest{h.key, outsider}),
                                "list roles outsider") == "world.permission_denied");
    CHECK(require_read_rejected(h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, outsider}),
                                "list grants outsider") == "world.permission_denied");

    const auto zeta_cmd = h.new_command();
    auto zeta_req = role_request(h, h.owner, zeta_cmd, "zeta", w::perm_read_world, 0);
    require_committed(h.service->publish_world_role(zeta_req), "publish zeta");
    const auto alpha_cmd = h.new_command();
    auto alpha_req = role_request(h, h.owner, alpha_cmd, "alpha",
                                  w::perm_read_world | w::perm_manage_members, 1);
    const auto published_alpha = require_committed(h.service->publish_world_role(alpha_req),
                                                   "publish alpha");
    auto roles = require_ok(h.service->list_world_roles(cs::ListWorldRolesRequest{h.key, h.owner}),
                            "list roles ordered");
    REQUIRE(roles.roles.size() == 2);
    CHECK(roles.roles[0].policy.name == "alpha");
    CHECK(roles.roles[1].policy.name == "zeta");
    CHECK(roles.roles[0].policy.revision == 1u);
    CHECK(roles.roles[0].policy.permissions == (w::perm_read_world | w::perm_manage_members));
    CHECK(roles.roles[0].policy.max_delegation_depth == 1);
    CHECK(roles.roles[0].created_by == h.owner);
    CHECK(roles.roles[0].created_at.value > 0);
    CHECK(roles.roles[1].policy.permissions == w::perm_read_world);
    CHECK(roles.roles[1].policy.max_delegation_depth == 0);
    CHECK(roles.roles[1].created_by == h.owner);

    const auto member_a = h.new_principal();
    const auto member_b = h.new_principal();
    const auto grant_a_cmd = h.new_command();
    auto grant_a_req = grant_request(h, h.owner, grant_a_cmd, member_a, "alpha");
    const auto granted_a = require_committed(h.service->issue_world_grant(grant_a_req),
                                             "grant alpha A");
    const auto grant_a_id = granted_a.effect.grant_id;
    const auto grant_b_cmd = h.new_command();
    auto grant_b_req = grant_request(h, h.owner, grant_b_cmd, member_b, "zeta");
    const auto granted_b = require_committed(h.service->issue_world_grant(grant_b_req),
                                             "grant zeta B");
    const auto grant_b_id = granted_b.effect.grant_id;

    auto first_grants = require_ok(h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, h.owner}),
                                   "list grants first");
    REQUIRE(first_grants.grants.size() == 2);
    CHECK(first_grants.grants[0].grant.id < first_grants.grants[1].grant.id);
    const auto* view_a = find_grant(first_grants, grant_a_id);
    REQUIRE(view_a != nullptr);
    CHECK(view_a->grant.principal == member_a);
    CHECK(view_a->grant.role_name == "alpha");
    CHECK(view_a->grant.role_revision == 1u);
    CHECK(view_a->grant.extra_permissions == 0);
    CHECK(view_a->role_permissions == (w::perm_read_world | w::perm_manage_members));
    CHECK(view_a->effective_permissions == (w::perm_read_world | w::perm_manage_members));
    CHECK(view_a->grant.granted_by == h.owner);
    CHECK_FALSE(view_a->grant.parent_grant_id.has_value());
    CHECK(view_a->grant.delegation_depth == 0);
    CHECK(view_a->grant.remaining_delegation == 1);
    CHECK(view_a->grant.issued_at.value > 0);
    CHECK_FALSE(view_a->grant.expires_at.has_value());
    CHECK_FALSE(view_a->grant.revoked_at.has_value());
    const auto* view_b = find_grant(first_grants, grant_b_id);
    REQUIRE(view_b != nullptr);
    CHECK(view_b->grant.role_name == "zeta");
    CHECK(view_b->role_permissions == w::perm_read_world);
    CHECK(view_b->effective_permissions == w::perm_read_world);
    CHECK(view_b->grant.remaining_delegation == 0);

    const auto second_grants = require_ok(
        h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, h.owner}), "list grants second");
    CHECK(second_grants == first_grants);
    CHECK(require_ok(h.service->list_world_roles(cs::ListWorldRolesRequest{h.key, member_a}),
                     "list roles member A").roles.size() == 2);
    CHECK(require_ok(h.service->list_world_grants(cs::ListWorldGrantsRequest{h.key, member_b}),
                     "list grants member B").grants.size() == 2);

    const auto replay_alpha = require_committed(h.service->publish_world_role(alpha_req),
                                                "replay alpha");
    CHECK(replay_alpha.replayed);
    CHECK(replay_alpha.version == published_alpha.version);
    CHECK(replay_alpha.effect == published_alpha.effect);
    CHECK(world_pg::same_receipt(replay_alpha.receipt, published_alpha.receipt));
    cell_pg::Args role_count_args;
    role_count_args.id(h.control.tenant);
    role_count_args.id(h.key.world);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.world_roles WHERE tenant_id = $1 AND world_id = $2",
        role_count_args) == 2);
    CHECK(world_pg::fact_count(pg->conn, h.control) == 5);

    auto alpha_conflict = alpha_req;
    alpha_conflict.permissions = w::perm_read_world;
    CHECK(require_rejected(h.service->publish_world_role(alpha_conflict), "alpha conflict")
              .find("identity_conflict") != std::string::npos);

    const auto replay_grant_a = require_committed(h.service->issue_world_grant(grant_a_req),
                                                  "replay grant A");
    CHECK(replay_grant_a.replayed);
    CHECK(replay_grant_a.version == granted_a.version);
    CHECK(replay_grant_a.effect == granted_a.effect);
    CHECK(replay_grant_a.effect.grant_id == grant_a_id);
    CHECK(world_pg::same_receipt(replay_grant_a.receipt, granted_a.receipt));
    cell_pg::Args grant_count_args;
    grant_count_args.id(h.control.tenant);
    grant_count_args.id(h.key.world);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.world_grants WHERE tenant_id = $1 AND world_id = $2",
        grant_count_args) == 2);
    CHECK(world_pg::fact_count(pg->conn, h.control) == 5);

    auto grant_conflict = grant_a_req;
    grant_conflict.principal = member_b;
    CHECK(require_rejected(h.service->issue_world_grant(grant_conflict), "grant conflict")
              .find("identity_conflict") != std::string::npos);

    const auto revoke_cmd = h.new_command();
    auto revoke_a_req = revoke_request(h, h.owner, revoke_cmd, grant_a_id);
    const auto revoked = require_committed(h.service->revoke_world_grant(revoke_a_req),
                                           "revoke grant A");
    CHECK(revoked.effect.kind == w::WorldEffectKind::grant_revoked);
    CHECK(revoked.effect.grant_id == grant_a_id);
    CHECK(revoked.effect.cascaded_revocations == 0u);
    const auto replay_revoke = require_committed(h.service->revoke_world_grant(revoke_a_req),
                                                 "replay revoke A");
    CHECK(replay_revoke.replayed);
    CHECK(replay_revoke.version == revoked.version);
    CHECK(replay_revoke.effect == revoked.effect);
    CHECK(world_pg::same_receipt(replay_revoke.receipt, revoked.receipt));
    CHECK(require_read_rejected(h.service->get_world(cs::WorldReadRequest{h.key, member_a}),
                                "get_world revoked A") == "world.permission_denied");
    CHECK(require_ok(h.service->get_world(cs::WorldReadRequest{h.key, member_b}),
                     "get_world B after revoke").reader_permissions == w::perm_read_world);
    CHECK(world_pg::fact_count(pg->conn, h.control) == 6);
    CHECK(world_pg::fact_kinds(pg->conn, h.control) ==
          (std::vector<std::string>{"world.created", "world.role.published",
                                    "world.role.published", "world.grant.issued",
                                    "world.grant.issued", "world.grant.revoked"}));
}

TEST_CASE("World PG expired grants lose Cell ACL access promptly",
          "[integration][cell_pg][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world integration skipped");
    WorldHarness h{*pg};
    const auto created = create_world(h, h.new_command());
    require_committed(
        h.service->publish_world_role(
            role_request(h, h.owner, h.new_command(), "reader", w::perm_read_world, 0)),
        "publish reader");
    const auto reader = h.new_principal();
    const auto now_ms = world_pg::wall_now(pg->conn);
    const auto expires_ms = now_ms + 1'500;
    require_committed(
        h.service->issue_world_grant(grant_request(
            h, h.owner, h.new_command(), reader, "reader", 0, 0,
            cell::UnixMillis{expires_ms})),
        "grant short-lived reader");

    CHECK(require_ok(h.service->get_world(cs::WorldReadRequest{h.key, reader}),
                     "get_world before expiry").reader_permissions == w::perm_read_world);
    cs::ListWorldsRequest list_before;
    list_before.tenant = h.key.tenant;
    list_before.reader = reader;
    list_before.limit = w::default_world_list_limit;
    const auto listed_before = require_ok(h.service->list_worlds(list_before),
                                          "list worlds before expiry");
    REQUIRE(listed_before.worlds.size() == 1);
    CHECK(listed_before.worlds[0].key == h.key);
    CHECK(listed_before.worlds[0].reader_permissions == w::perm_read_world);
    const auto authority_before = h.service->authority(h.control, reader, cs::read_permission);
    REQUIRE(authority_before.has_value());
    const auto lookup_before = h.service->get_receipt(created.receipt.identity, reader);
    REQUIRE(lookup_before.has_value());

    cell_pg::sql(pg->conn, "SELECT pg_sleep(1.7)");
    CHECK(require_read_rejected(h.service->get_world(cs::WorldReadRequest{h.key, reader}),
                                "get_world after expiry") == "world.permission_denied");
    CHECK(require_ok(h.service->list_worlds(list_before), "list worlds after expiry")
              .worlds.empty());
    const auto authority_after = h.service->authority(h.control, reader, cs::read_permission);
    REQUIRE_FALSE(authority_after.has_value());
    CHECK(authority_after.error().code == "cell.permission_denied");
    const auto lookup_after = h.service->get_receipt(created.receipt.identity, reader);
    REQUIRE_FALSE(lookup_after.has_value());
    CHECK(lookup_after.error().code == "cell.permission_denied");
}

TEST_CASE("World PG lists readable worlds with bounded keyset pagination",
          "[integration][cell_pg][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world integration skipped");
    WorldHarness h{*pg};
    create_world(h, h.new_command(), "canon-w1");

    const auto create_other = [&](std::string_view canon) {
        const auto world_id = world_pg::next_unassigned_world(*pg, h.key.tenant);
        const cell::StreamKey control{h.key.tenant, w::world_stream_id(world_id)};
        const auto cell_id = pg->next_id<cell::CellId>();
        cell_pg::Args partition;
        partition.integer(cell::partition_for(control).value);
        partition.id(cell_id);
        cell_pg::sql(pg->conn,
                     "INSERT INTO oly_cell.partitions (partition_id, cell_id, owner_epoch, "
                     "phase) VALUES ($1, $2, 1, 'active')", partition);
        const cell_pg::Authority authority{cell_id, cell::OwnerEpoch{1}};
        cs::CreateWorldRequest request;
        request.key = w::WorldKey{h.key.tenant, world_id};
        request.creator = h.owner;
        request.owner_cell = authority.owner;
        request.owner_epoch = authority.epoch;
        request.canon = world_pg::bytes_of(canon);
        request.canon_schema = 1;
        request.lifecycle = cell::Lifecycle::active;
        request.command = h.new_command();
        (void)require_world_created(h.service->create_world(request));
        return world_id;
    };
    const auto w2 = create_other("canon-w2");
    const auto w3 = create_other("canon-w3");

    // Archive the last sorted candidate to prove list still exposes archived rows
    // that remain readable by permission.
    std::vector<w::WorldId> sorted{h.key.world, w2, w3};
    std::sort(sorted.begin(), sorted.end());
    {
        const w::WorldId archived_world = sorted[2];
        cs::SetWorldLifecycleRequest lifecycle;
        lifecycle.world = w::WorldKey{h.key.tenant, archived_world};
        lifecycle.actor = h.owner;
        lifecycle.command = h.new_command();
        lifecycle.lifecycle = cell::Lifecycle::archived;
        require_committed(h.service->set_world_lifecycle(lifecycle), "archive prepared world");
    }

    cs::ListWorldsRequest list;
    list.tenant = h.key.tenant;
    list.reader = h.owner;
    list.limit = w::max_world_list_limit;
    const auto all = require_ok(h.service->list_worlds(list), "list worlds owner");
    REQUIRE(all.worlds.size() == 3);
    CHECK_FALSE(all.truncated);
    for (std::size_t i = 0; i < sorted.size(); ++i) {
        CHECK(all.worlds[i].key == w::WorldKey{h.key.tenant, sorted[i]});
    }
    const auto& archived_view = require_ok(
        h.service->get_world(cs::WorldReadRequest{{h.key.tenant, sorted[2]}, h.owner}),
        "detail archived world");
    CHECK(all.worlds[2].lifecycle == cell::Lifecycle::archived);
    CHECK(all.worlds[2].canon_digest == archived_view.world.canon_digest);
    CHECK(all.worlds[2].version == archived_view.version);
    CHECK(all.worlds[2].created_at == archived_view.world.created_at);
    CHECK(all.worlds[2].created_by == archived_view.world.created_by);
    CHECK(all.worlds[2].reader_permissions == w::all_world_permissions);
    const auto& middle_view = require_ok(
        h.service->get_world(cs::WorldReadRequest{{h.key.tenant, sorted[1]}, h.owner}),
        "detail middle world");
    CHECK(all.worlds[1].canon_schema == middle_view.world.canon_schema);
    CHECK(all.worlds[1].canon_digest == middle_view.world.canon_digest);
    CHECK(all.worlds[1].lifecycle == cell::Lifecycle::active);
    CHECK(all.worlds[1].version == middle_view.version);

    // Keyset pagination: strict ascending world_id, one lookahead row marks truncation.
    cs::ListWorldsRequest first_page = list;
    first_page.limit = 1;
    auto page = require_ok(h.service->list_worlds(first_page), "list page one");
    REQUIRE(page.worlds.size() == 1);
    CHECK(page.worlds[0].key.world == sorted[0]);
    CHECK(page.truncated);
    cs::ListWorldsRequest second_page = list;
    second_page.limit = 1;
    second_page.after_world = sorted[0];
    page = require_ok(h.service->list_worlds(second_page), "list page two");
    REQUIRE(page.worlds.size() == 1);
    CHECK(page.worlds[0].key.world == sorted[1]);
    CHECK(page.truncated);
    cs::ListWorldsRequest last_page = list;
    last_page.limit = 2;
    last_page.after_world = sorted[1];
    page = require_ok(h.service->list_worlds(last_page), "list last page");
    REQUIRE(page.worlds.size() == 1);
    CHECK(page.worlds[0].key.world == sorted[2]);
    CHECK_FALSE(page.truncated);
    cs::ListWorldsRequest after_end = list;
    after_end.after_world = sorted[2];
    page = require_ok(h.service->list_worlds(after_end), "list after end");
    CHECK(page.worlds.empty());
    CHECK_FALSE(page.truncated);

    // Server-side lifecycle/created_by filters compose before keyset pagination.
    {
        cs::ListWorldsRequest archived_only = list;
        archived_only.lifecycle = cell::Lifecycle::archived;
        const auto archived_page =
            require_ok(h.service->list_worlds(archived_only), "list archived worlds");
        REQUIRE(archived_page.worlds.size() == 1);
        CHECK(archived_page.worlds[0].key.world == sorted[2]);
        CHECK(archived_page.worlds[0].lifecycle == cell::Lifecycle::archived);
        CHECK_FALSE(archived_page.truncated);

        cs::ListWorldsRequest active_only = list;
        active_only.lifecycle = cell::Lifecycle::active;
        const auto active_page =
            require_ok(h.service->list_worlds(active_only), "list active worlds");
        REQUIRE(active_page.worlds.size() == 2);
        CHECK(active_page.worlds[0].key.world == sorted[0]);
        CHECK(active_page.worlds[1].key.world == sorted[1]);
        CHECK_FALSE(active_page.truncated);

        cs::ListWorldsRequest frozen_only = list;
        frozen_only.lifecycle = cell::Lifecycle::frozen;
        CHECK(require_ok(h.service->list_worlds(frozen_only), "list frozen worlds")
                  .worlds.empty());

        cs::ListWorldsRequest by_creator = list;
        by_creator.created_by = h.owner;
        const auto creator_page =
            require_ok(h.service->list_worlds(by_creator), "list created by owner");
        REQUIRE(creator_page.worlds.size() == 3);
        CHECK_FALSE(creator_page.truncated);

        cs::ListWorldsRequest by_other_creator = list;
        by_other_creator.created_by = h.new_principal();
        CHECK(require_ok(h.service->list_worlds(by_other_creator), "list other creator")
                  .worlds.empty());

        cs::ListWorldsRequest filtered_page = list;
        filtered_page.lifecycle = cell::Lifecycle::active;
        filtered_page.created_by = h.owner;
        filtered_page.limit = 1;
        auto filtered = require_ok(h.service->list_worlds(filtered_page),
                                   "filtered page one");
        REQUIRE(filtered.worlds.size() == 1);
        CHECK(filtered.worlds[0].key.world == sorted[0]);
        CHECK(filtered.truncated);
        filtered_page.after_world = sorted[0];
        filtered = require_ok(h.service->list_worlds(filtered_page),
                              "filtered page two");
        REQUIRE(filtered.worlds.size() == 1);
        CHECK(filtered.worlds[0].key.world == sorted[1]);
        CHECK_FALSE(filtered.truncated);
    }

    // Outsiders see nothing; a read grant reveals only the granted world and its
    // effective permissions, and revoking the grant hides it again.
    const auto member = h.new_principal();
    const auto outsider = h.new_principal();
    cs::ListWorldsRequest member_list = list;
    member_list.reader = member;
    CHECK(require_ok(h.service->list_worlds(member_list), "list member none").worlds.empty());
    cs::ListWorldsRequest outsider_list = list;
    outsider_list.reader = outsider;
    CHECK(require_ok(h.service->list_worlds(outsider_list), "list outsider none")
              .worlds.empty());

    const w::WorldKey granted_world{h.key.tenant, sorted[1]};
    cs::PublishWorldRoleRequest role;
    role.world = granted_world;
    role.actor = h.owner;
    role.command = h.new_command();
    role.role_name = "reader";
    role.permissions = w::perm_read_world;
    role.max_delegation_depth = 0;
    require_committed(h.service->publish_world_role(role), "publish reader on granted world");
    cs::IssueWorldGrantRequest grant;
    grant.world = granted_world;
    grant.actor = h.owner;
    grant.command = h.new_command();
    grant.principal = member;
    grant.role_name = "reader";
    const auto granted = require_committed(h.service->issue_world_grant(grant), "grant reader");
    auto grant_id = granted.effect.grant_id;

    auto visible = require_ok(h.service->list_worlds(member_list), "list member granted");
    REQUIRE(visible.worlds.size() == 1);
    CHECK(visible.worlds[0].key == granted_world);
    CHECK(visible.worlds[0].reader_permissions == w::perm_read_world);
    CHECK_FALSE(visible.truncated);
    CHECK(require_ok(h.service->list_worlds(outsider_list), "list outsider still none")
              .worlds.empty());

    cs::RevokeWorldGrantRequest revoke;
    revoke.world = granted_world;
    revoke.actor = h.owner;
    revoke.command = h.new_command();
    revoke.grant = grant_id;
    require_committed(h.service->revoke_world_grant(revoke), "revoke reader");
    CHECK(require_ok(h.service->list_worlds(member_list), "list member after revoke")
              .worlds.empty());

    // Request validation fails closed in the service before reaching the store.
    cs::ListWorldsRequest invalid;
    invalid.tenant = h.key.tenant;
    invalid.reader = h.owner;
    invalid.limit = 0;
    CHECK(require_read_rejected(h.service->list_worlds(invalid), "list limit zero") ==
          "world.invalid_command");
    invalid.limit = w::max_world_list_limit + 1;
    CHECK(require_read_rejected(h.service->list_worlds(invalid), "list limit too large") ==
          "world.invalid_command");
    invalid.limit = w::default_world_list_limit;
    invalid.reader = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_worlds(invalid), "list nil reader") ==
          "world.invalid_command");
    invalid.reader = h.owner;
    invalid.tenant = cell::TenantId{};
    CHECK(require_read_rejected(h.service->list_worlds(invalid), "list nil tenant") ==
          "world.invalid_command");
    invalid.tenant = h.key.tenant;
    invalid.after_world = w::WorldId{};
    CHECK(require_read_rejected(h.service->list_worlds(invalid), "list nil after") ==
          "world.invalid_command");
    invalid.after_world.reset();
    invalid.created_by = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_worlds(invalid), "list nil creator") ==
          "world.invalid_command");
}

TEST_CASE("World PG pages roles and grants with keyset cursors and filters",
          "[integration][cell_pg][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world integration skipped");
    WorldHarness h{*pg};
    create_world(h, h.new_command(), "canon-page-grants");

    const auto publish = [&](std::string name, w::PermissionMask permissions) {
        require_committed(
            h.service->publish_world_role(
                role_request(h, h.owner, h.new_command(), std::move(name), permissions, 0)),
            "publish paged role");
    };
    publish("alpha", w::perm_read_world);
    publish("beta", w::perm_read_world | w::perm_manage_members);
    publish("gamma", w::perm_read_world | w::perm_create_scene);

    cs::ListWorldRolesRequest roles_request;
    roles_request.world = h.key;
    roles_request.reader = h.owner;
    auto roles_page = require_ok(h.service->list_world_roles(roles_request), "list all roles");
    REQUIRE(roles_page.roles.size() == 3);
    CHECK(roles_page.roles[0].policy.name == "alpha");
    CHECK(roles_page.roles[1].policy.name == "beta");
    CHECK(roles_page.roles[2].policy.name == "gamma");
    CHECK_FALSE(roles_page.truncated);
    CHECK(roles_page.roles[1].policy.permissions ==
          (w::perm_read_world | w::perm_manage_members));
    CHECK(roles_page.roles[2].created_by == h.owner);

    cs::ListWorldRolesRequest prefix_request;
    prefix_request.world = h.key;
    prefix_request.reader = h.owner;
    prefix_request.name_prefix = "ga";
    const auto ga_page =
        require_ok(h.service->list_world_roles(prefix_request), "roles prefix ga");
    REQUIRE(ga_page.roles.size() == 1);
    CHECK(ga_page.roles[0].policy.name == "gamma");
    CHECK_FALSE(ga_page.truncated);
    prefix_request.name_prefix = "r";
    CHECK(require_ok(h.service->list_world_roles(prefix_request), "roles prefix r")
              .roles.empty());

    roles_request.limit = 2;
    roles_page = require_ok(h.service->list_world_roles(roles_request), "roles page one");
    REQUIRE(roles_page.roles.size() == 2);
    CHECK(roles_page.roles[0].policy.name == "alpha");
    CHECK(roles_page.roles[1].policy.name == "beta");
    CHECK(roles_page.truncated);
    roles_request.after_role = "beta";
    roles_page = require_ok(h.service->list_world_roles(roles_request), "roles page two");
    REQUIRE(roles_page.roles.size() == 1);
    CHECK(roles_page.roles[0].policy.name == "gamma");
    CHECK_FALSE(roles_page.truncated);
    roles_request.after_role = "gamma";
    roles_page = require_ok(h.service->list_world_roles(roles_request), "roles after end");
    CHECK(roles_page.roles.empty());
    CHECK_FALSE(roles_page.truncated);
    roles_request.after_role = "aardvark";
    roles_page = require_ok(h.service->list_world_roles(roles_request), "roles restart");
    REQUIRE(roles_page.roles.size() == 2);
    CHECK(roles_page.roles[0].policy.name == "alpha");
    CHECK(roles_page.truncated);

    const auto p1 = h.new_principal();
    const auto p2 = h.new_principal();
    const auto grant1 = require_committed(
        h.service->issue_world_grant(
            grant_request(h, h.owner, h.new_command(), p1, "alpha")),
        "grant 1").effect.grant_id;
    const auto grant2 = require_committed(
        h.service->issue_world_grant(
            grant_request(h, h.owner, h.new_command(), p2, "beta")),
        "grant 2").effect.grant_id;
    const auto expiry = world_pg::wall_now(pg->conn) + 1'500;
    const auto grant3 = require_committed(
        h.service->issue_world_grant(
            grant_request(h, h.owner, h.new_command(), p1, "gamma", 0, 0,
                          cell::UnixMillis{expiry})),
        "grant 3").effect.grant_id;

    const auto sorted_ids = [](std::vector<w::GrantId> ids) {
        std::sort(ids.begin(), ids.end());
        return ids;
    };
    const auto page_ids = [](const w::GrantPage& page) {
        std::vector<w::GrantId> ids;
        for (const auto& view : page.grants) ids.push_back(view.grant.id);
        return ids;
    };
    cs::ListWorldGrantsRequest grants_request;
    grants_request.world = h.key;
    grants_request.reader = h.owner;
    auto grants_page = require_ok(h.service->list_world_grants(grants_request), "list grants");
    CHECK(page_ids(grants_page) == sorted_ids({grant1, grant2, grant3}));
    CHECK_FALSE(grants_page.truncated);

    cell_pg::sql(pg->conn, "SELECT pg_sleep(1.7)");

    grants_request.limit = 2;
    grants_request.state = w::GrantState::active;
    grants_page = require_ok(h.service->list_world_grants(grants_request), "active grants");
    CHECK(page_ids(grants_page) == sorted_ids({grant1, grant2}));
    CHECK_FALSE(grants_page.truncated);
    grants_request.state = w::GrantState::expired;
    grants_page = require_ok(h.service->list_world_grants(grants_request), "expired grants");
    REQUIRE(grants_page.grants.size() == 1);
    CHECK(grants_page.grants[0].grant.id == grant3);
    CHECK(grants_page.grants[0].effective_permissions == 0);
    CHECK_FALSE(grants_page.truncated);
    grants_request.state = w::GrantState::revoked;
    grants_page = require_ok(h.service->list_world_grants(grants_request), "no revoked grants");
    CHECK(grants_page.grants.empty());

    require_committed(h.service->revoke_world_grant(
                          revoke_request(h, h.owner, h.new_command(), grant1)),
                      "revoke grant 1");
    grants_request.limit = w::default_world_grant_list_limit;
    grants_request.state = w::GrantState::revoked;
    grants_page = require_ok(h.service->list_world_grants(grants_request), "revoked grants");
    REQUIRE(grants_page.grants.size() == 1);
    CHECK(grants_page.grants[0].grant.id == grant1);
    CHECK(grants_page.grants[0].grant.revoked_at.has_value());
    CHECK(grants_page.grants[0].effective_permissions == 0);
    grants_request.state = w::GrantState::active;
    grants_page = require_ok(h.service->list_world_grants(grants_request), "active after revoke");
    CHECK(page_ids(grants_page) == sorted_ids({grant2}));
    grants_request.state = w::GrantState::all;
    grants_page = require_ok(h.service->list_world_grants(grants_request), "all after revoke");
    CHECK(page_ids(grants_page) == sorted_ids({grant1, grant2, grant3}));

    grants_request.principal = p1;
    grants_page = require_ok(h.service->list_world_grants(grants_request), "principal grants");
    CHECK(page_ids(grants_page) == sorted_ids({grant1, grant3}));
    grants_request.role_name = "gamma";
    grants_page = require_ok(h.service->list_world_grants(grants_request), "principal+role");
    REQUIRE(grants_page.grants.size() == 1);
    CHECK(grants_page.grants[0].grant.id == grant3);
    grants_request.role_name = "beta";
    grants_page = require_ok(h.service->list_world_grants(grants_request), "principal+no match");
    CHECK(grants_page.grants.empty());

    grants_request.role_name.reset();
    const auto filtered = sorted_ids({grant1, grant3});
    grants_request.limit = 1;
    grants_page = require_ok(h.service->list_world_grants(grants_request), "filtered page one");
    REQUIRE(grants_page.grants.size() == 1);
    CHECK(grants_page.grants[0].grant.id == filtered[0]);
    CHECK(grants_page.truncated);
    grants_request.after_grant = filtered[0];
    grants_page = require_ok(h.service->list_world_grants(grants_request), "filtered page two");
    REQUIRE(grants_page.grants.size() == 1);
    CHECK(grants_page.grants[0].grant.id == filtered[1]);
    CHECK_FALSE(grants_page.truncated);
    grants_request.after_grant = filtered[1];
    grants_page = require_ok(h.service->list_world_grants(grants_request), "filtered after end");
    CHECK(grants_page.grants.empty());
    CHECK_FALSE(grants_page.truncated);

    const auto outsider = h.new_principal();
    cs::ListWorldRolesRequest outsider_roles;
    outsider_roles.world = h.key;
    outsider_roles.reader = outsider;
    CHECK(require_read_rejected(h.service->list_world_roles(outsider_roles),
                                "outsider roles") == "world.permission_denied");
    cs::ListWorldGrantsRequest outsider_grants;
    outsider_grants.world = h.key;
    outsider_grants.reader = outsider;
    CHECK(require_read_rejected(h.service->list_world_grants(outsider_grants),
                                "outsider grants") == "world.permission_denied");

    cs::ListWorldRolesRequest bad_roles;
    bad_roles.world = h.key;
    bad_roles.reader = h.owner;
    bad_roles.limit = 0;
    CHECK(require_read_rejected(h.service->list_world_roles(bad_roles), "roles limit zero") ==
          "world.invalid_command");
    bad_roles.limit = w::max_world_role_list_limit + 1;
    CHECK(require_read_rejected(h.service->list_world_roles(bad_roles), "roles limit big") ==
          "world.invalid_command");
    bad_roles.limit = w::default_world_role_list_limit;
    bad_roles.after_role = "";
    CHECK(require_read_rejected(h.service->list_world_roles(bad_roles), "roles empty after") ==
          "world.invalid_command");
    bad_roles.after_role = "Bad";
    CHECK(require_read_rejected(h.service->list_world_roles(bad_roles), "roles bad after") ==
          "world.invalid_command");
    bad_roles.after_role = "owner";
    CHECK(require_read_rejected(h.service->list_world_roles(bad_roles), "roles owner after") ==
          "world.invalid_command");
    bad_roles.after_role.reset();
    bad_roles.name_prefix = "";
    CHECK(require_read_rejected(h.service->list_world_roles(bad_roles), "roles empty prefix") ==
          "world.invalid_command");
    bad_roles.name_prefix = "Bad";
    CHECK(require_read_rejected(h.service->list_world_roles(bad_roles), "roles bad prefix") ==
          "world.invalid_command");
    bad_roles.name_prefix = "1a";
    CHECK(require_read_rejected(h.service->list_world_roles(bad_roles), "roles digit prefix") ==
          "world.invalid_command");
    bad_roles.name_prefix.reset();
    bad_roles.after_role.reset();
    bad_roles.reader = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_world_roles(bad_roles), "roles nil reader") ==
          "world.invalid_command");
    bad_roles.reader = h.owner;
    bad_roles.world.tenant = cell::TenantId{};
    CHECK(require_read_rejected(h.service->list_world_roles(bad_roles), "roles nil tenant") ==
          "world.invalid_command");

    cs::ListWorldGrantsRequest bad_grants;
    bad_grants.world = h.key;
    bad_grants.reader = h.owner;
    bad_grants.limit = 0;
    CHECK(require_read_rejected(h.service->list_world_grants(bad_grants), "grants limit zero") ==
          "world.invalid_command");
    bad_grants.limit = w::max_world_grant_list_limit + 1;
    CHECK(require_read_rejected(h.service->list_world_grants(bad_grants), "grants limit big") ==
          "world.invalid_command");
    bad_grants.limit = w::default_world_grant_list_limit;
    bad_grants.after_grant = w::GrantId{};
    CHECK(require_read_rejected(h.service->list_world_grants(bad_grants), "grants nil after") ==
          "world.invalid_command");
    bad_grants.after_grant.reset();
    bad_grants.state = static_cast<w::GrantState>(0);
    CHECK(require_read_rejected(h.service->list_world_grants(bad_grants), "grants bad state") ==
          "world.invalid_command");
    bad_grants.state = w::GrantState::all;
    bad_grants.principal = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_world_grants(bad_grants), "grants nil principal") ==
          "world.invalid_command");
    bad_grants.principal.reset();
    bad_grants.role_name = "Bad Role";
    CHECK(require_read_rejected(h.service->list_world_grants(bad_grants), "grants bad role") ==
          "world.invalid_command");
    bad_grants.role_name.reset();
    bad_grants.reader = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_world_grants(bad_grants), "grants nil reader") ==
          "world.invalid_command");
}

TEST_CASE("World PG pages owners with keyset cursors", "[integration][cell_pg][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world integration skipped");
    WorldHarness h{*pg};
    create_world(h, h.new_command(), "canon-page-owners");

    std::vector<PrincipalId> added;
    for (int i = 0; i < 5; ++i) {
        const auto principal = h.new_principal();
        require_committed(h.service->add_world_owner(
                              add_owner_request(h, h.owner, h.new_command(), principal)),
                          "add paged owner");
        added.push_back(principal);
    }
    // A removed owner is not an active owner and must not appear in owner pages.
    const auto removed = h.new_principal();
    require_committed(h.service->add_world_owner(
                          add_owner_request(h, h.owner, h.new_command(), removed)),
                      "add removed owner");
    require_committed(h.service->remove_world_owner(
                          remove_owner_request(h, h.owner, h.new_command(), removed)),
                      "remove owner");
    added.push_back(h.owner);

    cs::ListWorldOwnersRequest all_request;
    all_request.world = h.key;
    all_request.reader = h.owner;
    const auto all_page =
        require_ok(h.service->list_world_owners(all_request), "list all owners");
    REQUIRE(all_page.owners.size() == 6);
    CHECK_FALSE(all_page.truncated);
    for (std::size_t i = 1; i < all_page.owners.size(); ++i) {
        CHECK(all_page.owners[i - 1].principal < all_page.owners[i].principal);
        CHECK(all_page.owners[i].granted_by == h.owner);
        CHECK(all_page.owners[i].created_at.value > 0);
    }

    // Keyset walk: two exact pages of 3, boundary lookahead and terminal empty page.
    cs::ListWorldOwnersRequest page_request;
    page_request.world = h.key;
    page_request.reader = h.owner;
    page_request.limit = 3;
    const auto p1 = require_ok(h.service->list_world_owners(page_request), "owners page one");
    REQUIRE(p1.owners.size() == 3);
    CHECK(p1.truncated);
    CHECK(p1.owners == std::vector<w::OwnerEntry>(all_page.owners.begin(),
                                                 all_page.owners.begin() + 3));
    page_request.after_principal = p1.owners.back().principal;
    const auto p2 = require_ok(h.service->list_world_owners(page_request), "owners page two");
    REQUIRE(p2.owners.size() == 3);
    CHECK_FALSE(p2.truncated);
    CHECK(p2.owners == std::vector<w::OwnerEntry>(all_page.owners.begin() + 3,
                                                 all_page.owners.end()));
    page_request.after_principal = p2.owners.back().principal;
    const auto p3 = require_ok(h.service->list_world_owners(page_request), "owners after end");
    CHECK(p3.owners.empty());
    CHECK_FALSE(p3.truncated);

    // Every listed principal is an active owner; removed owner is absent.
    for (const auto& entry : all_page.owners) {
        CHECK(std::find(added.begin(), added.end(), entry.principal) != added.end());
    }
    for (const auto& principal : added) {
        CHECK(std::any_of(all_page.owners.begin(), all_page.owners.end(),
                          [&](const w::OwnerEntry& e) { return e.principal == principal; }));
    }

    // Read permission suffices; outsider without world read is denied.
    require_committed(h.service->publish_world_role(
                          role_request(h, h.owner, h.new_command(), "reader",
                                       w::perm_read_world, 0)),
                      "publish reader role");
    const auto reader = h.new_principal();
    require_committed(h.service->issue_world_grant(
                          grant_request(h, h.owner, h.new_command(), reader, "reader", 1)),
                      "grant reader role");
    cs::ListWorldOwnersRequest reader_req = all_request;
    reader_req.reader = reader;
    CHECK(require_ok(h.service->list_world_owners(reader_req), "reader owners").owners.size() ==
          6);

    cs::ListWorldOwnersRequest outsider_req = all_request;
    outsider_req.reader = h.new_principal();
    CHECK(require_read_rejected(h.service->list_world_owners(outsider_req), "outsider owners") ==
          "world.permission_denied");

    cs::ListWorldOwnersRequest bad = all_request;
    bad.limit = 0;
    CHECK(require_read_rejected(h.service->list_world_owners(bad), "owners limit zero") ==
          "world.invalid_command");
    bad.limit = w::max_world_owner_list_limit + 1;
    CHECK(require_read_rejected(h.service->list_world_owners(bad), "owners limit big") ==
          "world.invalid_command");
    bad.limit = w::default_world_owner_list_limit;
    bad.after_principal = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_world_owners(bad), "owners nil after") ==
          "world.invalid_command");
    bad.after_principal.reset();
    bad.reader = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_world_owners(bad), "owners nil reader") ==
          "world.invalid_command");
    bad.reader = h.owner;
    bad.world.world = w::WorldId{};
    CHECK(require_read_rejected(h.service->list_world_owners(bad), "owners nil world") ==
          "world.invalid_command");
}
