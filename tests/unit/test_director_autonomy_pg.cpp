// Real PostgreSQL tests for the F5++++++ autonomy run checkpoint store and the
// CellService retry command: schema 0037 gate, canonical non-materializing default,
// optimistic revision CAS across updates, permission/world lifecycle/session seal
// gates, direct-SQL guard rejection and explicit failed-step recovery.
#include "support/world_pg_fixture.hpp"

#include <oly/cell_svc/cell_service.hpp>
#include <oly/director/autonomy.hpp>
#include <oly/director_pg/postgres_director_store.hpp>
#include <oly/world/world.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

using namespace oly;
using namespace oly::director;
using namespace oly::test;
namespace cell = oly::cell;
namespace dp = oly::director_pg;
namespace w = oly::world;

namespace {
using PgFixture = cell_pg::Fixture;

struct Env {
    PgFixture& pg;
    DirectorScope scope;
    PrincipalId owner;
    PrincipalId other;
    std::shared_ptr<dp::PostgresDirectorStore> store;

    explicit Env(PgFixture& fixture)
        : pg(fixture), owner(pg.next_id<PrincipalId>()), other(pg.next_id<PrincipalId>()) {
        cell::TenantId tenant{};
        const auto world = world_pg::next_unassigned_world_with_tenant(pg, tenant);
        scope = {tenant, world};
        world_pg::seed_world_owner(pg, w::WorldKey{tenant, world}, owner);
        dp::PostgresDirectorStoreOptions options;
        options.connection_string = pg.dsn;
        options.pool_size = 2;
        options.connect_timeout_seconds = 10;
        options.statement_timeout_ms = 30000;
        options.lock_timeout_ms = 5000;
        auto opened = dp::PostgresDirectorStore::open(std::move(options));
        if (!opened) FAIL("director store open: " << opened.error().code);
        store = std::shared_ptr<dp::PostgresDirectorStore>{std::move(*opened)};
    }

    SessionId seed_session(std::uint64_t committed_seq = 4, bool sealed = false) {
        const SessionId session = pg.next_id<SessionId>();
        const SessionId canon = pg.next_id<SessionId>();
        cell_pg::Args args;
        args.id(scope.tenant);
        args.id(scope.world);
        args.id(session);
        args.id(canon);
        args.integer(static_cast<std::int64_t>(committed_seq));
        args.integer(sealed ? world_pg::wall_now(pg.conn) : -1);
        cell_pg::sql(pg.conn,
            "INSERT INTO oly_cell.lineage_sessions (tenant_id, world_id, session_id, "
            "parent_session_id, fork_offset, canon_session_id, committed_seq, depth, "
            "sandbox, sealed_at_ms, revision, created_at_ms, updated_at_ms) "
            "VALUES ($1, $2, $3, NULL, 0, $4, $5, 0, false, "
            "NULLIF($6::bigint, -1), 1, oly_cell.wall_ms(), oly_cell.wall_ms())", args);
        return session;
    }

    void seal_session(SessionId session) {
        cell_pg::Args args;
        args.id(scope.tenant);
        args.id(scope.world);
        args.id(session);
        cell_pg::sql(pg.conn,
            "UPDATE oly_cell.lineage_sessions SET sealed_at_ms = oly_cell.wall_ms(), "
            "updated_at_ms = oly_cell.wall_ms(), revision = revision + 1 "
            "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3", args);
    }

    void grant_role(PrincipalId grantee, std::string_view role_name,
                    w::PermissionMask permissions) {
        const auto now = world_pg::wall_now(pg.conn);
        cell_pg::Args role;
        role.id(scope.tenant);
        role.id(scope.world);
        role.add(std::string{role_name});
        role.integer(static_cast<std::int64_t>(permissions));
        role.id(owner);
        cell_pg::sql(pg.conn,
            "INSERT INTO oly_cell.world_roles (tenant_id, world_id, role_name, revision, "
            "permissions, max_delegation_depth, created_at_ms, created_by) "
            "VALUES ($1, $2, $3, 1, $4, 0, oly_cell.wall_ms(), $5)", role);
        const auto grant_id = pg.next_id<w::GrantId>();
        cell_pg::Args grant;
        grant.id(scope.tenant);
        grant.id(scope.world);
        grant.id(grant_id);
        grant.id(grantee);
        grant.add(std::string{role_name});
        grant.id(owner);
        grant.integer(now - 1000);
        cell_pg::sql(pg.conn,
            "INSERT INTO oly_cell.world_grants (tenant_id, world_id, grant_id, "
            "principal_id, role_name, role_revision, extra_permissions, parent_grant_id, "
            "delegation_depth, remaining_delegation, granted_by, issued_at_ms, "
            "expires_at_ms) VALUES ($1, $2, $3, $4, $5, 1, 0, NULL, 0, 0, $6, $7, NULL)", grant);
    }

    SaveAutonomyRunRequest save_req(SessionId session, std::uint64_t expected,
                                    const DirectorAutonomyRun& next,
                                    std::optional<PrincipalId> actor = std::nullopt) {
        SaveAutonomyRunRequest request;
        request.ledger_scope = {scope, session};
        request.expected_revision = expected;
        request.next = next;
        request.next.ledger_scope = {scope, session};
        request.actor = actor.value_or(owner);
        return request;
    }

    DirectorAutonomyRun get(SessionId session, std::optional<PrincipalId> reader = std::nullopt) {
        GetAutonomyRunRequest request;
        request.ledger_scope = {scope, session};
        request.reader = reader.value_or(owner);
        auto run = store->get_autonomy_run(request);
        REQUIRE(run);
        return *run;
    }

    std::shared_ptr<cell_svc::CellService> make_service() {
        cell_svc::CellServiceOptions options;
        options.store.connection_string = pg.dsn;
        options.store.connect_timeout_seconds = 10;
        options.store.statement_timeout_ms = 30000;
        options.store.lock_timeout_ms = 5000;
        options.store.verify_schema = true;
        options.signing_key.generation = cell::Generation{1};
        options.signing_key.secret.fill(std::byte{0x57});
        options.signing_key.issue_from = cell::UnixMillis{pg.now - 86400000};
        options.signing_key.issue_until = cell::UnixMillis{pg.now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        options.director_store = store;
        auto opened = cell_svc::CellService::open(std::move(options));
        if (!opened) FAIL("CellService::open: " << opened.error().code);
        return std::move(*opened);
    }
};

DirectorAutonomyRun make_active(DirectorTurnId turn_id, std::int64_t ts,
                                std::uint32_t step, std::uint32_t turns) {
    DirectorAutonomyRun next;
    next.active_turn = turn_id;
    next.active_turn_seq = 1;
    next.active_turn_created_at_ms = ts;
    next.active_turn_turns = turns;
    next.active_turn_injection_watermark = 2;
    next.active_step = step;
    return next;
}

} // namespace

TEST_CASE("Autonomy checkpoint store serves canonical idle and CAS updates without rewriting identity",
          "[integration][cell_pg][director][autonomy]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL autonomy integration skipped");
    Env env(*pg);
    const SessionId session = env.seed_session(9);

    const auto initial = env.get(session);
    CHECK(initial.revision == 0);
    CHECK_FALSE(initial.active_turn.has_value());
    CHECK(initial.step_state == AutonomyStepState::none);
    CHECK_FALSE(initial.created_at_ms.has_value());
    cell_pg::Args key;
    key.id(env.scope.tenant);
    key.id(env.scope.world);
    key.id(session);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.director_autonomy_runs "
        "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3", key) == 0);

    // Missing session is director.session_not_found, never an idle row.
    GetAutonomyRunRequest missing;
    missing.ledger_scope = {env.scope, env.pg.next_id<SessionId>()};
    missing.reader = env.owner;
    auto miss = env.store->get_autonomy_run(missing);
    REQUIRE_FALSE(miss);
    CHECK(miss.error().code == "director.session_not_found");

    // expected_revision 0 inserts revision 1; a second expected_revision 0 conflicts.
    const auto turn_id = pg->next_id<DirectorTurnId>();
    const auto ts = world_pg::wall_now(pg->conn) - 1000;
    auto next = make_active(turn_id, ts, 0, 3);
    next.step_state = AutonomyStepState::submitted;
    next.step_command = pg->next_id<CommandId>();
    auto saved1 = env.store->save_autonomy_run(env.save_req(session, 0, next));
    REQUIRE(saved1);
    CHECK(saved1->revision == 1);
    CHECK(saved1->active_turn == turn_id);
    CHECK(saved1->step_state == AutonomyStepState::submitted);
    CHECK(saved1->step_command == next.step_command);
    REQUIRE(saved1->created_at_ms.has_value());
    CHECK(saved1->created_at_ms == saved1->updated_at_ms);
    auto dup_insert = env.store->save_autonomy_run(env.save_req(session, 0, next));
    REQUIRE_FALSE(dup_insert);
    CHECK(dup_insert.error().code == "director.autonomy_conflict");

    // Multiple sequential UPDATEs (previously broken by parameter mis-binding).
    for (std::uint32_t expected = 1; expected <= 3; ++expected) {
        auto update = *saved1;
        update.active_step = expected % 3;
        update.step_attempts = expected - 1;
        update.step_state = expected == 3 ? AutonomyStepState::failed : AutonomyStepState::submitted;
        update.step_command = pg->next_id<CommandId>();
        update.step_error = expected == 3 ? "text_task.upstream_failed" : std::string{};
        auto saved = env.store->save_autonomy_run(
            env.save_req(session, expected, update));
        INFO("CAS update at expected revision " << expected
             << " error=" << (saved ? std::string{} : saved.error().code + " / " + saved.error().message));
        REQUIRE(saved);
        CHECK(saved->revision == expected + 1);
        CHECK(saved->active_step == expected % 3);
        CHECK(saved->step_attempts == expected - 1);
        CHECK(saved->step_state == update.step_state);
        CHECK(saved->step_error == update.step_error);
        CHECK(*saved->created_at_ms == *saved1->created_at_ms);
        CHECK(*saved->updated_at_ms >= *saved1->updated_at_ms);
        CHECK(env.get(session) == *saved);
    }

    // Stale expected_revision is a CAS conflict and leaves the stored row untouched.
    const auto before_conflict = env.get(session);
    auto stale = env.store->save_autonomy_run(env.save_req(session, 2, before_conflict));
    REQUIRE_FALSE(stale);
    CHECK(stale.error().code == "director.autonomy_conflict");
    CHECK(env.get(session) == before_conflict);

    // Shape-invalid save is rejected before SQL.
    auto invalid_next = before_conflict;
    invalid_next.step_error = "bad\nerror";
    auto invalid = env.store->save_autonomy_run(env.save_req(session, 4, invalid_next));
    REQUIRE_FALSE(invalid);
    CHECK(invalid.error().code == "director.invalid_autonomy_run");

    // Direct SQL guards backstop every write path (all scoped to this test's row).
    // DELETE trigger fires per matching row, so delete only our own seeded session row.
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.director_autonomy_runs "
        "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3",
        key, "autonomy_delete_denied");
    world_pg::expect_sql_error(pg->conn,
        "TRUNCATE oly_cell.director_autonomy_runs", {}, "autonomy_truncate_denied");
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_autonomy_runs SET revision = revision + 2 "
        "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3",
        key, "autonomy_revision_invalid");
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_autonomy_runs SET created_at_ms = created_at_ms + 1, "
        "revision = revision + 1 WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3",
        key, "autonomy_identity_immutable");
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_autonomy_runs SET updated_at_ms = updated_at_ms - 1000, "
        "revision = revision + 1 WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3",
        key, "autonomy_time_regressed");
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_autonomy_runs SET step_attempts = 9, "
        "revision = revision + 1 WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3",
        key, "violates check constraint");
}

TEST_CASE("Autonomy checkpoint enforces world permissions, lifecycle and session seal",
          "[integration][cell_pg][director][autonomy]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL autonomy integration skipped");
    Env env(*pg);
    const SessionId session = env.seed_session(5);

    GetAutonomyRunRequest read_other;
    read_other.ledger_scope = {env.scope, session};
    read_other.reader = env.other;
    auto denied_read = env.store->get_autonomy_run(read_other);
    REQUIRE_FALSE(denied_read);
    CHECK(denied_read.error().code == "director.permission_denied");

    auto next = make_active(pg->next_id<DirectorTurnId>(),
                            world_pg::wall_now(pg->conn) - 500, 0, 1);
    auto denied_save = env.store->save_autonomy_run(env.save_req(session, 0, next, env.other));
    REQUIRE_FALSE(denied_save);
    CHECK(denied_save.error().code == "director.permission_denied");

    // Read-only role can read but cannot checkpoint.
    env.grant_role(env.other, "autonomy-reader", w::perm_read_world);
    REQUIRE(env.store->get_autonomy_run(read_other));
    denied_save = env.store->save_autonomy_run(env.save_req(session, 0, next, env.other));
    REQUIRE_FALSE(denied_save);
    CHECK(denied_save.error().code == "director.permission_denied");

    // Director role (perm_read_world | perm_director) can both read and CAS-save.
    env.grant_role(env.other, "autonomy-director", w::perm_read_world | w::perm_director);
    auto granted = env.store->save_autonomy_run(env.save_req(session, 0, next, env.other));
    REQUIRE(granted);
    CHECK(granted->revision == 1);

    // Sealed sessions reject new checkpoint writes with director.session_sealed.
    env.seal_session(session);
    auto sealed_next = *granted;
    sealed_next.step_state = AutonomyStepState::none;
    sealed_next.step_command = CommandId{};
    auto sealed_save = env.store->save_autonomy_run(env.save_req(session, 1, sealed_next, env.other));
    REQUIRE_FALSE(sealed_save);
    CHECK(sealed_save.error().code == "director.session_sealed");
    // Reads on sealed sessions still work.
    CHECK(env.get(session).revision == 1);

    // World-level lifecycle freeze denies checkpoint writes; director get uses perm_read_world.
    cell_pg::Args wargs;
    wargs.id(env.scope.tenant);
    wargs.id(env.scope.world);
    cell_pg::sql(pg->conn,
        "UPDATE oly_cell.worlds SET lifecycle = 'frozen' WHERE tenant_id = $1 AND world_id = $2",
        wargs);
    auto frozen_save = env.store->save_autonomy_run(env.save_req(session, 1, sealed_next));
    REQUIRE_FALSE(frozen_save);
    CHECK(frozen_save.error().code == "director.lifecycle_denied");
}

TEST_CASE("CellService retry_director_autonomy_run resets only failed steps under CAS and perm_director",
          "[integration][cell_pg][director][autonomy]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL autonomy integration skipped");
    Env env(*pg);
    auto service = env.make_service();
    CHECK_FALSE(service->text_tasks_enabled());  // text tasks not configured in this unit service
    const SessionId session = env.seed_session(6);

    cell_svc::DirectorAutonomyRunQuery query;
    query.scope = env.scope;
    query.session = session;
    query.reader = env.owner;
    auto idle = service->get_director_autonomy_run(query);
    REQUIRE(idle);
    CHECK(idle->revision == 0);

    cell_svc::RetryDirectorAutonomyRunCommand retry;
    retry.scope = env.scope;
    retry.session = session;
    retry.expected_revision = 0;
    retry.actor = env.owner;
    // Uninitialized run is canonical revision 0 (expected_revision 0 matches, so the
    // non-failed guard rejects it with director.autonomy_not_failed without inserting).
    auto r0 = service->retry_director_autonomy_run(retry);
    REQUIRE_FALSE(r0);
    CHECK(r0.error().code == "director.autonomy_not_failed");
    cell_pg::Args one_t;
    one_t.id(env.scope.tenant);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.director_autonomy_runs WHERE tenant_id = $1",
        one_t) == 0);

    auto base = make_active(pg->next_id<DirectorTurnId>(),
                            world_pg::wall_now(pg->conn) - 500, 0, 2);
    cell_svc::SaveDirectorAutonomyRunCommand save;
    save.scope = env.scope;
    save.session = session;
    save.expected_revision = 0;
    save.next = base;
    save.actor = env.owner;
    auto s1 = service->save_director_autonomy_run(save);
    INFO("service s1 error=" << (s1 ? std::string{} : s1.error().code + " / " + s1.error().message));
    REQUIRE(s1);
    CHECK(s1->step_state == AutonomyStepState::none);

    // Non-failed step cannot be retried.
    retry.expected_revision = 1;
    auto r_not_failed = service->retry_director_autonomy_run(retry);
    REQUIRE_FALSE(r_not_failed);
    CHECK(r_not_failed.error().code == "director.autonomy_not_failed");

    // Transition to failed (attempts=3, error code) then retry.
    auto failed_next = base;
    failed_next.step_state = AutonomyStepState::failed;
    failed_next.step_attempts = 3;
    failed_next.step_command = pg->next_id<CommandId>();
    failed_next.step_error = "model-text-failed";
    save.next = failed_next;
    save.expected_revision = 1;
    auto s2 = service->save_director_autonomy_run(save);
    REQUIRE(s2);
    CHECK(s2->step_state == AutonomyStepState::failed);

    // Stale revision retry conflicts and preserves failed state.
    retry.expected_revision = 1;
    auto stale = service->retry_director_autonomy_run(retry);
    REQUIRE_FALSE(stale);
    CHECK(stale.error().code == "director.autonomy_conflict");
    CHECK(service->get_director_autonomy_run(query)->step_state == AutonomyStepState::failed);

    // Unauthorized actor is rejected.
    cell_svc::RetryDirectorAutonomyRunCommand other_retry = retry;
    other_retry.expected_revision = 2;
    other_retry.actor = env.other;
    auto denied = service->retry_director_autonomy_run(other_retry);
    REQUIRE_FALSE(denied);
    CHECK(denied.error().code == "director.permission_denied");

    retry.expected_revision = 2;
    auto recovered = service->retry_director_autonomy_run(retry);
    REQUIRE(recovered);
    CHECK(recovered->revision == 3);
    CHECK(recovered->step_state == AutonomyStepState::none);
    CHECK(recovered->step_attempts == 0);
    CHECK(recovered->step_command.is_nil());
    CHECK(recovered->step_error.empty());
    CHECK(recovered->active_turn == base.active_turn);
    CHECK(recovered->active_turn_seq == base.active_turn_seq);
    CHECK(recovered->active_step == base.active_step);
}
