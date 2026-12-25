// Real PostgreSQL tests for the persistent director control-plane adapter: schema gate,
// uninitialized default reads, pause/resume/step/rate state machine with replay and
// identity conflicts, immutable injections and recalls with bounded keyset pages, world
// permission/lifecycle/Grant enforcement, sealed-session writes and restart replay,
// concurrent writes serialized on the session head, and direct-SQL tamper rejection.
//
// OLY_PG_DSN is an explicit opt-in to a dedicated test database; without it every case
// SKIPs. Shared tables are never cleared: each case allocates a fresh random
// (tenant, world) scope, so retained rows from earlier runs never collide.
#include "support/world_pg_fixture.hpp"

#include <oly/cell/command_identity.hpp>
#include <oly/cell_svc/director_service.hpp>
#include <oly/cell_svc/timeline_service.hpp>
#include <oly/director/director.hpp>
#include <oly/director_pg/postgres_director_store.hpp>
#include <oly/timeline/timeline.hpp>
#include <oly/timeline_pg/postgres_timeline_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <barrier>
#include <algorithm>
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
using namespace oly::director;
using namespace oly::test;
namespace cell = oly::cell;
namespace w = oly::world;
namespace dp = oly::director_pg;
namespace tp = oly::timeline_pg;

namespace {

using PgFixture = oly::test::cell_pg::Fixture;

struct DirectorScopeFixture {
    DirectorScope scope;
    PrincipalId owner;
};

struct DirectorHarness {
    explicit DirectorHarness(PgFixture& fixture)
        : pg(fixture), now(world_pg::wall_now(fixture.conn)), store(open_store(fixture.dsn)),
          timeline(open_timeline_store(fixture.dsn)) {
        signing.generation = cell::Generation{1};
        signing.secret.fill(std::byte{0x6b});
        signing.issue_from = cell::UnixMillis{now - 2 * 86400000};
        signing.issue_until = cell::UnixMillis{now + 2 * 86400000};
        signing.max_window_ms = 4 * 86400000;
    }

    template <typename Id>
    Id new_id() {
        return pg.next_id<Id>();
    }

    static std::shared_ptr<dp::PostgresDirectorStore> open_store(const std::string& dsn,
                                                                 int pool_size = 2) {
        dp::PostgresDirectorStoreOptions options;
        options.connection_string = dsn;
        options.connect_timeout_seconds = 10;
        options.statement_timeout_ms = 30000;
        options.lock_timeout_ms = 5000;
        options.client_query_timeout_ms = 30000;
        options.pool_size = pool_size;
        options.pool_acquire_timeout_ms = 5000;
        auto opened = dp::PostgresDirectorStore::open(std::move(options));
        REQUIRE(opened);
        return std::shared_ptr<dp::PostgresDirectorStore>(std::move(*opened));
    }

    static std::shared_ptr<tp::PostgresTimelineStore> open_timeline_store(
        const std::string& dsn) {
        tp::PostgresTimelineStoreOptions options;
        options.connection_string = dsn;
        options.connect_timeout_seconds = 10;
        options.statement_timeout_ms = 30000;
        options.lock_timeout_ms = 5000;
        options.client_query_timeout_ms = 30000;
        options.pool_size = 2;
        options.pool_acquire_timeout_ms = 5000;
        auto opened = tp::PostgresTimelineStore::open(std::move(options));
        REQUIRE(opened);
        return std::shared_ptr<tp::PostgresTimelineStore>(std::move(*opened));
    }

    cell::CommandIdentity issue_identity(const cell::StreamKey& stream, PrincipalId actor,
                                         std::string_view action, CommandId command) {
        const cell::CommandKey key{stream, actor, std::string{action}, command};
        auto issued = cell::issue_identity(key, cell::UnixMillis{now - 4000},
                                           cell::UnixMillis{now + 86400000}, signing);
        REQUIRE(issued);
        return *issued;
    }

    DirectorScopeFixture new_scope() {
        DirectorScopeFixture fixture;
        cell::TenantId tenant{};
        const auto world = world_pg::next_unassigned_world_with_tenant(pg, tenant);
        fixture.scope = DirectorScope{tenant, world};
        fixture.owner = new_id<PrincipalId>();
        world_pg::seed_world_owner(pg, w::WorldKey{fixture.scope.tenant, fixture.scope.world},
                                   fixture.owner);
        return fixture;
    }

    cell::StreamId director_stream(const DirectorScope& scope) const {
        return cell_svc::director_control_resource(scope);
    }

    CommandId new_command() { return new_id<CommandId>(); }

    // ── Requests (digest filled from the canonical encoding) ────────────────

    PauseDirectorRequest pause_request(const DirectorScope& scope, SessionId session,
                                       PrincipalId actor, DirectorMode mode,
                                       std::optional<CommandId> command = std::nullopt) {
        PauseDirectorRequest request;
        request.scope = scope;
        request.session = session;
        request.mode = mode;
        request.identity = issue_identity(
            cell::StreamKey{scope.tenant, director_stream(scope)}, actor,
            director_action_pause, command.value_or(new_command()));
        request.digest = digest_pause_director(request).value();
        return request;
    }

    ResumeDirectorRequest resume_request(const DirectorScope& scope, SessionId session,
                                         PrincipalId actor) {
        ResumeDirectorRequest request;
        request.scope = scope;
        request.session = session;
        request.identity = issue_identity(
            cell::StreamKey{scope.tenant, director_stream(scope)}, actor,
            director_action_resume, new_command());
        request.digest = digest_resume_director(request).value();
        return request;
    }

    StepDirectorRequest step_request(const DirectorScope& scope, SessionId session,
                                     PrincipalId actor, std::uint32_t count) {
        StepDirectorRequest request;
        request.scope = scope;
        request.session = session;
        request.count = count;
        request.identity = issue_identity(
            cell::StreamKey{scope.tenant, director_stream(scope)}, actor,
            director_action_step, new_command());
        request.digest = digest_step_director(request).value();
        return request;
    }

    SetDirectorRateRequest rate_request(const DirectorScope& scope, SessionId session,
                                        PrincipalId actor, std::uint32_t rate_q16) {
        SetDirectorRateRequest request;
        request.scope = scope;
        request.session = session;
        request.rate_q16 = rate_q16;
        request.identity = issue_identity(
            cell::StreamKey{scope.tenant, director_stream(scope)}, actor,
            director_action_set_rate, new_command());
        request.digest = digest_set_director_rate(request).value();
        return request;
    }

    InjectDirectorRequest inject_request(const DirectorScope& scope, SessionId session,
                                         PrincipalId actor, DirectorInjectionKind kind,
                                         std::string text) {
        InjectDirectorRequest request;
        request.scope = scope;
        request.session = session;
        request.kind = kind;
        request.text = std::move(text);
        request.identity = issue_identity(
            cell::StreamKey{scope.tenant, director_stream(scope)}, actor,
            director_action_inject, new_command());
        request.digest = digest_inject_director(request).value();
        return request;
    }

    RecallDirectorRequest recall_request(const DirectorScope& scope, SessionId session,
                                         PrincipalId actor, std::uint64_t target_seq,
                                         std::string reason) {
        RecallDirectorRequest request;
        request.scope = scope;
        request.session = session;
        request.target_seq = target_seq;
        request.reason = std::move(reason);
        request.identity = issue_identity(
            cell::StreamKey{scope.tenant, director_stream(scope)}, actor,
            director_action_recall, new_command());
        request.digest = digest_recall_director(request).value();
        return request;
    }

    GetDirectorStateRequest state_request(const DirectorScope& scope, SessionId session,
                                          PrincipalId reader) const {
        GetDirectorStateRequest request;
        request.scope = scope;
        request.session = session;
        request.reader = reader;
        return request;
    }

    ListDirectorInjectionsRequest injections_request(const DirectorScope& scope,
                                                     SessionId session, PrincipalId reader,
                                                     std::uint32_t limit = 64,
                                                     std::optional<std::uint64_t> after =
                                                         std::nullopt) const {
        ListDirectorInjectionsRequest request;
        request.scope = scope;
        request.session = session;
        request.reader = reader;
        request.limit = limit;
        request.after_seq = after;
        return request;
    }

    ListDirectorRecallsRequest recalls_request(const DirectorScope& scope, SessionId session,
                                               PrincipalId reader,
                                               std::uint32_t limit = 64,
                                               std::optional<std::uint64_t> after =
                                                   std::nullopt) const {
        ListDirectorRecallsRequest request;
        request.scope = scope;
        request.session = session;
        request.reader = reader;
        request.limit = limit;
        request.after_seq = after;
        return request;
    }

    TickDirectorRequest tick_request(const DirectorScope& scope, SessionId session,
                                     PrincipalId actor, std::uint32_t ticks) {
        TickDirectorRequest request;
        request.ledger_scope = DirectorTurnScope{scope, session};
        request.ticks = ticks;
        request.identity = issue_identity(
            cell::StreamKey{scope.tenant, director_stream(scope)}, actor,
            director_action_tick, new_command());
        request.digest = digest_tick_director(request).value();
        return request;
    }

    GetDirectorTurnRequest get_turn_request(const DirectorScope& scope, SessionId session,
                                            PrincipalId reader) const {
        GetDirectorTurnRequest request;
        request.ledger_scope = DirectorTurnScope{scope, session};
        request.reader = reader;
        return request;
    }

    ListDirectorTurnsRequest turns_request(const DirectorScope& scope, SessionId session,
                                            PrincipalId reader, std::uint32_t limit = 64,
                                            std::optional<std::uint64_t> after =
                                                std::nullopt) const {
        ListDirectorTurnsRequest request;
        request.ledger_scope = DirectorTurnScope{scope, session};
        request.reader = reader;
        request.limit = limit;
        request.after_seq = after;
        return request;
    }

    // ── Consumption cursor requests (F5+++) ─────────────────────────────────

    AckDirectorRequest ack_request(const DirectorScope& scope, SessionId session,
                                   PrincipalId actor,
                                   std::optional<std::uint64_t> turn_seq,
                                   std::optional<std::uint64_t> injection_seq,
                                   std::optional<CommandId> command = std::nullopt) {
        AckDirectorRequest request;
        request.ledger_scope = DirectorTurnScope{scope, session};
        request.turn_seq = turn_seq;
        request.injection_seq = injection_seq;
        request.identity = issue_identity(
            cell::StreamKey{scope.tenant, director_stream(scope)}, actor,
            director_action_ack, command.value_or(new_command()));
        request.digest = digest_ack_director(request).value();
        return request;
    }

    GetDirectorCursorRequest cursor_request(const DirectorScope& scope, SessionId session,
                                            PrincipalId reader) const {
        GetDirectorCursorRequest request;
        request.ledger_scope = DirectorTurnScope{scope, session};
        request.reader = reader;
        return request;
    }

    ListDirectorPendingRequest pending_request(
        const DirectorScope& scope, SessionId session, PrincipalId reader,
        std::uint32_t limit = 64, std::optional<std::uint64_t> after_turn = std::nullopt,
        std::optional<std::uint64_t> after_injection = std::nullopt) const {
        ListDirectorPendingRequest request;
        request.ledger_scope = DirectorTurnScope{scope, session};
        request.reader = reader;
        request.limit = limit;
        request.after_turn_seq = after_turn;
        request.after_injection_seq = after_injection;
        return request;
    }

    RecallDirectorInjectionRequest recall_injection_request(const DirectorScope& scope,
                                                             SessionId session,
                                                             PrincipalId actor,
                                                             std::uint64_t injection_seq,
                                                             std::string reason) {
        RecallDirectorInjectionRequest request;
        request.scope = scope;
        request.session = session;
        request.injection_seq = injection_seq;
        request.reason = std::move(reason);
        request.identity = issue_identity(
            cell::StreamKey{scope.tenant, director_stream(scope)}, actor,
            director_action_recall_injection, new_command());
        request.digest = digest_recall_director_injection(request).value();
        return request;
    }

    // ── Real timeline sessions via the F5 authority ─────────────────────────

    SessionId register_root(const DirectorScope& scope, PrincipalId actor,
                            std::uint64_t committed_seq = 0) {
        const timeline::TimelineScope ts{scope.tenant, scope.world};
        const cell::StreamKey stream{scope.tenant,
                                     cell_svc::timeline_control_resource(ts)};
        const SessionId session = new_id<SessionId>();
        timeline::RegisterTimelineRootRequest request;
        request.scope = ts;
        request.session = session;
        request.canon = new_id<SessionId>();
        request.identity = issue_identity(stream, actor,
                                          timeline::timeline_action_register_root,
                                          new_command());
        request.digest = timeline::digest_register_timeline_root(request).value();
        auto registered = timeline->register_root(request);
        REQUIRE(registered);
        if (committed_seq > 0) advance_session(scope, actor, session, committed_seq);
        return session;
    }

    void advance_session(const DirectorScope& scope, PrincipalId actor, SessionId session,
                         std::uint64_t committed_seq) {
        const timeline::TimelineScope ts{scope.tenant, scope.world};
        const cell::StreamKey stream{scope.tenant,
                                     cell_svc::timeline_control_resource(ts)};
        timeline::AdvanceTimelineRequest request;
        request.scope = ts;
        request.session = session;
        request.committed_seq = committed_seq;
        request.identity = issue_identity(stream, actor,
                                          timeline::timeline_action_advance,
                                          new_command());
        request.digest = timeline::digest_advance_timeline(request).value();
        auto advanced = timeline->advance(request);
        REQUIRE(advanced);
    }

    // Forks a branch at offset 0 and discards it, returning the sealed branch session.
    SessionId fork_and_discard(const DirectorScope& scope, PrincipalId actor,
                               SessionId parent) {
        const SessionId branch = fork_branch(scope, actor, parent, new_id<SessionId>(), true);
        discard_branch(scope, actor, branch);
        return branch;
    }

    // Forks `branch` from `parent` at offset 0 (valid for any parent watermark).
    SessionId fork_branch(const DirectorScope& scope, PrincipalId actor, SessionId parent,
                          SessionId branch, bool sandbox) {
        const timeline::TimelineScope ts{scope.tenant, scope.world};
        const cell::StreamKey stream{scope.tenant,
                                     cell_svc::timeline_control_resource(ts)};
        timeline::ForkTimelineRequest fork;
        fork.scope = ts;
        fork.parent = parent;
        fork.fork_offset = 0;
        fork.new_session = branch;
        fork.canon = std::nullopt;
        fork.sandbox = sandbox;
        fork.identity = issue_identity(stream, actor, timeline::timeline_action_fork,
                                       new_command());
        fork.digest = timeline::digest_fork_timeline(fork).value();
        auto forked = timeline->fork(fork);
        REQUIRE(forked);
        return branch;
    }

    // Recursively seals the branch and all of its descendants.
    void discard_branch(const DirectorScope& scope, PrincipalId actor, SessionId branch) {
        const timeline::TimelineScope ts{scope.tenant, scope.world};
        const cell::StreamKey stream{scope.tenant,
                                     cell_svc::timeline_control_resource(ts)};
        timeline::DiscardTimelineRequest discard;
        discard.scope = ts;
        discard.branch = branch;
        discard.identity = issue_identity(stream, actor, timeline::timeline_action_discard,
                                          new_command());
        discard.digest = timeline::digest_discard_timeline(discard).value();
        auto discarded = timeline->discard(discard);
        REQUIRE(discarded);
    }

    // ── World role/grant fixtures for permission tests ──────────────────────

    w::GrantId grant_role(const DirectorScope& scope, PrincipalId owner, PrincipalId grantee,
                          std::string_view role_name, w::PermissionMask permissions,
                          std::int64_t issued_at,
                          std::optional<std::int64_t> expires_at = std::nullopt) {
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
        const auto grant_id = new_id<w::GrantId>();
        cell_pg::Args grant;
        grant.id(scope.tenant);
        grant.id(scope.world);
        grant.id(grant_id);
        grant.id(grantee);
        grant.add(std::string{role_name});
        grant.id(owner);
        grant.integer(issued_at);
        grant.integer(expires_at.value_or(-1));
        cell_pg::sql(pg.conn,
            "INSERT INTO oly_cell.world_grants (tenant_id, world_id, grant_id, "
            "principal_id, role_name, role_revision, extra_permissions, parent_grant_id, "
            "delegation_depth, remaining_delegation, granted_by, issued_at_ms, "
            "expires_at_ms) VALUES ($1, $2, $3, $4, $5, 1, 0, NULL, 0, 0, $6, $7, "
            "NULLIF($8::bigint, -1))", grant);
        return grant_id;
    }

    void revoke_grant(const DirectorScope& scope, w::GrantId grant_id) {
        cell_pg::Args args;
        args.id(scope.tenant);
        args.id(scope.world);
        args.id(grant_id);
        cell_pg::sql(pg.conn,
            "UPDATE oly_cell.world_grants SET revoked_at_ms = oly_cell.wall_ms() "
            "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3", args);
    }

    void set_world_lifecycle(const DirectorScope& scope, const char* lifecycle) {
        cell_pg::Args args;
        args.id(scope.tenant);
        args.id(scope.world);
        args.add(std::string{lifecycle});
        cell_pg::sql(pg.conn,
            "UPDATE oly_cell.worlds SET lifecycle = $3::oly_cell.lifecycle "
            "WHERE tenant_id = $1 AND world_id = $2", args);
    }

    BatchDirectorRequest batch_request(const DirectorScope& scope,
                                       DirectorBatchAction action,
                                       std::vector<SessionId> sessions, PrincipalId actor,
                                       DirectorMode mode = DirectorMode::paused_autonomy,
                                       std::uint32_t step_count = 0,
                                       std::optional<CommandId> command = std::nullopt) {
        BatchDirectorRequest request;
        request.scope = scope;
        request.action = action;
        request.mode = mode;
        request.step_count = step_count;
        request.sessions = std::move(sessions);
        const char* action_name =
            action == DirectorBatchAction::pause
                ? director_action_batch_pause
                : action == DirectorBatchAction::resume ? director_action_batch_resume
                                                         : director_action_batch_step;
        request.identity = issue_identity(
            cell::StreamKey{scope.tenant, director_stream(scope)}, actor, action_name,
            command.value_or(new_command()));
        request.digest = digest_batch_director(request).value();
        return request;
    }

    GetDirectorBatchRequest get_batch_request(const DirectorScope& scope,
                                              DirectorBatchId batch,
                                              PrincipalId reader) const {
        GetDirectorBatchRequest request;
        request.scope = scope;
        request.batch = batch;
        request.reader = reader;
        return request;
    }

    ListDirectorBatchesRequest batches_request(const DirectorScope& scope, PrincipalId reader,
                                               std::uint32_t limit = 64,
                                               std::optional<DirectorBatchId> after =
                                                   std::nullopt) const {
        ListDirectorBatchesRequest request;
        request.scope = scope;
        request.reader = reader;
        request.limit = limit;
        request.after_batch = after;
        return request;
    }

    PgFixture& pg;
    std::int64_t now;
    cell::IdentitySigningKey signing;
    std::shared_ptr<dp::PostgresDirectorStore> store;
    std::shared_ptr<tp::PostgresTimelineStore> timeline;
};

template <typename T>
void check_error(const Result<T>& result, const char* code) {
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == code);
}

std::int64_t count_director_rows(PgFixture& pg, const DirectorScope& scope,
                                 const char* table) {
    cell_pg::Args args;
    args.id(scope.tenant);
    args.id(scope.world);
    return world_pg::count_rows(pg.conn,
        ("SELECT count(*) FROM oly_cell." + std::string{table} +
         " WHERE tenant_id = $1 AND world_id = $2").c_str(), args);
}

} // namespace

TEST_CASE("Director PG gates schema 0029 and serves canonical default state",
          "[integration][cell_pg][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director integration skipped");
    DirectorHarness h(*pg);

    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.schema_migrations WHERE version = 23 "
        "AND candidate = '0023_director'") == 1);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.schema_migrations WHERE version = 27 "
        "AND candidate = '0027_director_consumption'") == 1);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.schema_migrations WHERE version = 28 "
        "AND candidate = '0028_director_memory'") == 1);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.schema_migrations WHERE version = 29 "
        "AND candidate = '0029_director_batches'") == 1);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.schema_migrations WHERE version = 37 "
        "AND candidate = '0037_director_autonomy_default_pause'") == 1);
    CHECK(cell_pg::text(cell_pg::sql(pg->conn,
        "SELECT column_default FROM information_schema.columns "
        "WHERE table_schema='oly_cell' AND table_name='director_states' "
        "AND column_name='mode'"), 0, 0) == "'paused_autonomy'::text");
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = 'oly_cell' AND c.relname IN ('director_states',"
        "'director_injections','director_recalls','director_commands')") == 4);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM (VALUES ('oly_cell.director_cursors'), "
        "('oly_cell.director_cursor_commands'), "
        "('oly_cell.director_injection_recalls'), "
        "('oly_cell.director_memory_translations'), "
        "('oly_cell.director_batches'), ('oly_cell.director_batch_items'), "
        "('oly_cell.director_autonomy_runs')) "
        "AS expected(name) WHERE to_regclass(expected.name) IS NOT NULL") == 7);
    // 10 from 0023, 5 from 0026, 7 from 0027, 2 from 0028, 6 from 0029 and 2 from 0036;
    // foreign-key triggers are internal.
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM pg_trigger t JOIN pg_class c ON c.oid = t.tgrelid "
        "JOIN pg_namespace n ON n.oid = c.relnamespace WHERE n.nspname = 'oly_cell' "
        "AND c.relname LIKE 'director_%' AND NOT t.tgisinternal") == 32);

    const auto fixture = h.new_scope();
    const auto session = h.register_root(fixture.scope, fixture.owner, 4);
    const auto outsider = h.new_id<PrincipalId>();

    auto state = h.store->get_state(h.state_request(fixture.scope, session, fixture.owner));
    REQUIRE(state.has_value());
    CHECK_FALSE(state->initialized);
    CHECK(state->mode == DirectorMode::paused_autonomy);
    CHECK(state->rate_q16 == director_default_rate_q16);
    CHECK(state->steps_issued == 0);
    CHECK(state->injections_total == 0);
    CHECK(state->recalls_total == 0);
    CHECK(state->revision == 0);
    CHECK_FALSE(state->created_at_ms.has_value());
    CHECK_FALSE(state->updated_at_ms.has_value());
    CHECK(state->scope == fixture.scope);
    CHECK(state->session == session);
    // A read must never materialize a state row.
    CHECK(count_director_rows(*pg, fixture.scope, "director_states") == 0);

    // The consumption cursor mirrors that shape: canonical default, never materialized.
    auto cursor = h.store->get_cursor(h.cursor_request(fixture.scope, session, fixture.owner));
    REQUIRE(cursor.has_value());
    CHECK_FALSE(cursor->initialized);
    CHECK(cursor->turn_seq == 0);
    CHECK(cursor->injection_seq == 0);
    CHECK(cursor->revision == 0);
    CHECK_FALSE(cursor->created_at_ms.has_value());
    CHECK_FALSE(cursor->updated_at_ms.has_value());
    CHECK(cursor->ledger_scope.scope == fixture.scope);
    CHECK(cursor->ledger_scope.session == session);
    CHECK(count_director_rows(*pg, fixture.scope, "director_cursors") == 0);
    auto pending = h.store->list_pending(h.pending_request(fixture.scope, session,
                                                           fixture.owner));
    REQUIRE(pending.has_value());
    CHECK(pending->cursor == *cursor);
    CHECK(pending->turns.turns.empty());
    CHECK_FALSE(pending->turns.truncated);
    CHECK(pending->injections.injections.empty());
    CHECK_FALSE(pending->injections.truncated);

    check_error(h.store->get_state(h.state_request(fixture.scope, h.new_id<SessionId>(),
                                                   fixture.owner)),
                "director.session_not_found");
    const DirectorScope missing_scope{h.new_id<cell::TenantId>(), h.new_id<w::WorldId>()};
    check_error(h.store->get_state(h.state_request(missing_scope, session, fixture.owner)),
                "director.world_not_found");
    check_error(h.store->get_state(h.state_request(fixture.scope, session, outsider)),
                "director.permission_denied");
    check_error(h.store->get_cursor(h.cursor_request(fixture.scope, h.new_id<SessionId>(),
                                                     fixture.owner)),
                "director.session_not_found");
    check_error(h.store->get_cursor(h.cursor_request(missing_scope, session, fixture.owner)),
                "director.world_not_found");
    check_error(h.store->get_cursor(h.cursor_request(fixture.scope, session, outsider)),
                "director.permission_denied");
    check_error(h.store->list_pending(h.pending_request(fixture.scope, session, outsider)),
                "director.permission_denied");

    auto injections =
        h.store->list_injections(h.injections_request(fixture.scope, session, fixture.owner));
    REQUIRE(injections.has_value());
    CHECK(injections->injections.empty());
    CHECK_FALSE(injections->truncated);
    auto recalls =
        h.store->list_recalls(h.recalls_request(fixture.scope, session, fixture.owner));
    REQUIRE(recalls.has_value());
    CHECK(recalls->recalls.empty());
    CHECK_FALSE(recalls->truncated);

    // Public shape validation is shared by all callers.
    auto bad_limit = h.injections_request(fixture.scope, session, fixture.owner, 0);
    check_error(h.store->list_injections(bad_limit), "director.invalid_page");
    bad_limit.limit = max_director_page_rows + 1;
    check_error(h.store->list_injections(bad_limit), "director.invalid_page");
    auto bad_cursor =
        h.recalls_request(fixture.scope, session, fixture.owner, 10, 0);
    check_error(h.store->list_recalls(bad_cursor), "director.invalid_cursor");
    auto bad_reader = h.state_request(fixture.scope, session, PrincipalId{});
    check_error(h.store->get_state(bad_reader), "director.invalid_reader");
    auto bad_step = h.step_request(fixture.scope, session, fixture.owner, 0);
    check_error(h.store->step(bad_step), "director.invalid_step");
    auto bad_rate = h.rate_request(fixture.scope, session, fixture.owner, 100);
    check_error(h.store->set_rate(bad_rate), "director.invalid_rate");
    auto bad_pause = h.pause_request(fixture.scope, session, fixture.owner,
                                     DirectorMode::running);
    check_error(h.store->pause(bad_pause), "director.invalid_mode");
    auto bad_inject = h.inject_request(fixture.scope, session, fixture.owner,
                                       DirectorInjectionKind::narration, "");
    check_error(h.store->inject(bad_inject), "director.invalid_text");
    auto bad_recall = h.recall_request(fixture.scope, session, fixture.owner, 1, "非ASCII");
    check_error(h.store->recall(bad_recall), "director.invalid_reason");

    // ...and by the consumption faces.
    auto bad_pending = h.pending_request(fixture.scope, session, fixture.owner, 0);
    check_error(h.store->list_pending(bad_pending), "director.invalid_page");
    bad_pending.limit = max_director_page_rows + 1;
    check_error(h.store->list_pending(bad_pending), "director.invalid_page");
    bad_pending.limit = 8;
    bad_pending.after_turn_seq = 0;
    check_error(h.store->list_pending(bad_pending), "director.invalid_cursor");
    bad_pending.after_turn_seq = std::nullopt;
    bad_pending.after_injection_seq = 0;
    check_error(h.store->list_pending(bad_pending), "director.invalid_cursor");
    check_error(h.store->list_pending(h.pending_request(fixture.scope, session,
                                                        PrincipalId{})),
                "director.invalid_reader");
    check_error(h.store->get_cursor(h.cursor_request(fixture.scope, session, PrincipalId{})),
                "director.invalid_reader");
    check_error(h.store->ack_cursor(h.ack_request(fixture.scope, session, fixture.owner,
                                                  std::nullopt, std::nullopt)),
                "director.invalid_ack");
    check_error(h.store->ack_cursor(h.ack_request(fixture.scope, session, fixture.owner,
                                                  max_director_counter + 1, std::nullopt)),
                "director.invalid_ack");
    check_error(h.store->recall_injection(
                    h.recall_injection_request(fixture.scope, session, fixture.owner, 0, "")),
                "director.invalid_target");
    check_error(h.store->recall_injection(
                    h.recall_injection_request(fixture.scope, session, fixture.owner, 1,
                                               "非ASCII")),
                "director.invalid_reason");
    // Rejected commands never leave a cursor, receipt or recall behind.
    CHECK(count_director_rows(*pg, fixture.scope, "director_cursors") == 0);
    CHECK(count_director_rows(*pg, fixture.scope, "director_cursor_commands") == 0);
    CHECK(count_director_rows(*pg, fixture.scope, "director_injection_recalls") == 0);
}

TEST_CASE("Director PG pause/resume/step/rate lifecycle replays and conflicts",
          "[integration][cell_pg][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director integration skipped");
    DirectorHarness h(*pg);
    const auto fixture = h.new_scope();
    const auto session = h.register_root(fixture.scope, fixture.owner, 2);
    const auto other_session = h.register_root(fixture.scope, fixture.owner, 0);

    const auto pause = h.pause_request(fixture.scope, session, fixture.owner,
                                       DirectorMode::paused_autonomy);
    REQUIRE(h.store->resume(h.resume_request(fixture.scope, session, fixture.owner))
                .has_value());
    auto paused = h.store->pause(pause);
    REQUIRE(paused.has_value());
    CHECK_FALSE(paused->replayed);
    CHECK(paused->state.mode == DirectorMode::paused_autonomy);
    CHECK(paused->state.revision == 2);
    CHECK(paused->state.initialized);
    REQUIRE(paused->state.created_at_ms.has_value());
    REQUIRE(paused->state.updated_at_ms.has_value());
    CHECK(*paused->state.created_at_ms >= h.now);
    CHECK(*paused->state.updated_at_ms >= *paused->state.created_at_ms);
    const auto first_state = paused->state;

    auto replay = h.store->pause(pause);
    REQUIRE(replay.has_value());
    CHECK(replay->replayed);
    CHECK(replay->state == first_state);

    // A fresh command targeting the same mode is a conflict; row count stays one.
    check_error(h.store->pause(h.pause_request(fixture.scope, session, fixture.owner,
                                               DirectorMode::paused_autonomy)),
                "director.state_conflict");

    const auto step = h.step_request(fixture.scope, session, fixture.owner, 2);
    auto stepped = h.store->step(step);
    REQUIRE(stepped.has_value());
    CHECK_FALSE(stepped->replayed);
    CHECK(stepped->state.steps_issued == 2);
    CHECK(stepped->state.mode == DirectorMode::paused_autonomy);
    CHECK(stepped->state.revision == 3);
    check_error(h.store->step(h.step_request(fixture.scope, session, fixture.owner, 17)),
                "director.invalid_step");
    check_error(h.store->step(h.step_request(fixture.scope, session, fixture.owner, 0)),
                "director.invalid_step");

    auto escalated = h.store->pause(h.pause_request(fixture.scope, session, fixture.owner,
                                                    DirectorMode::paused_full));
    REQUIRE(escalated.has_value());
    CHECK(escalated->state.mode == DirectorMode::paused_full);
    CHECK(escalated->state.revision == 4);
    check_error(h.store->pause(h.pause_request(fixture.scope, session, fixture.owner,
                                               DirectorMode::paused_full)),
                "director.state_conflict");
    check_error(h.store->pause(h.pause_request(fixture.scope, session, fixture.owner,
                                               DirectorMode::paused_autonomy)),
                "director.state_conflict");

    // Old step replay after the head moved returns the current head without re-adding steps.
    auto late_step_replay = h.store->step(step);
    REQUIRE(late_step_replay.has_value());
    CHECK(late_step_replay->replayed);
    CHECK(late_step_replay->state.steps_issued == 2);
    CHECK(late_step_replay->state.revision == 4);
    CHECK(late_step_replay->state.mode == DirectorMode::paused_full);

    const auto resume = h.resume_request(fixture.scope, session, fixture.owner);
    auto resumed = h.store->resume(resume);
    REQUIRE(resumed.has_value());
    CHECK(resumed->state.mode == DirectorMode::running);
    CHECK(resumed->state.revision == 5);
    check_error(h.store->resume(h.resume_request(fixture.scope, session, fixture.owner)),
                "director.state_conflict");
    check_error(h.store->step(h.step_request(fixture.scope, session, fixture.owner, 1)),
                "director.not_paused");

    auto rated = h.store->set_rate(
        h.rate_request(fixture.scope, session, fixture.owner, 32768));
    REQUIRE(rated.has_value());
    CHECK(rated->state.rate_q16 == 32768);
    CHECK(rated->state.mode == DirectorMode::running);
    CHECK(rated->state.revision == 6);
    check_error(h.store->set_rate(
                    h.rate_request(fixture.scope, session, fixture.owner, 32768)),
                "director.state_conflict");
    auto rated_again = h.store->set_rate(
        h.rate_request(fixture.scope, session, fixture.owner, 1048576));
    REQUIRE(rated_again.has_value());
    CHECK(rated_again->state.rate_q16 == 1048576);
    CHECK(rated_again->state.revision == 7);
    CHECK(rated_again->state.steps_issued == 2);

    // Same command id with a different canonical request is an identity conflict.
    auto conflict = resume;
    conflict.session = other_session;
    conflict.digest = digest_resume_director(conflict).value();
    check_error(h.store->resume(conflict), "director.identity_conflict");
    // Same command id reused for another action is also a conflict.
    auto cross_action = h.pause_request(fixture.scope, session, fixture.owner,
                                        DirectorMode::paused_full, resume.identity.key.command);
    check_error(h.store->pause(cross_action), "director.identity_conflict");

    // A failed/conflicting command never creates a receipt or a state row elsewhere.
    CHECK(count_director_rows(*pg, fixture.scope, "director_states") == 1);
    CHECK(count_director_rows(*pg, fixture.scope, "director_commands") == 7);

    // A fresh session starts from canonical defaults and can pause directly to full.
    auto direct_full = h.store->pause(h.pause_request(fixture.scope, other_session,
                                                      fixture.owner,
                                                      DirectorMode::paused_full));
    REQUIRE(direct_full.has_value());
    CHECK(direct_full->state.mode == DirectorMode::paused_full);
    CHECK(direct_full->state.revision == 1);
    CHECK(direct_full->state.rate_q16 == director_default_rate_q16);
}

TEST_CASE("Director PG injections and recalls are immutable, bounded and replayable",
          "[integration][cell_pg][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director integration skipped");
    DirectorHarness h(*pg);
    const auto fixture = h.new_scope();
    const auto session = h.register_root(fixture.scope, fixture.owner, 5);
    const auto other = h.new_id<PrincipalId>();

    const auto inject_one = h.inject_request(fixture.scope, session, fixture.owner,
                                             DirectorInjectionKind::narration,
                                             "初雪\n落在港口。");
    auto first = h.store->inject(inject_one);
    REQUIRE(first.has_value());
    CHECK_FALSE(first->replayed);
    CHECK(first->injection.seq == 1);
    CHECK(first->injection.kind == DirectorInjectionKind::narration);
    CHECK(first->injection.text == "初雪\n落在港口。");
    CHECK(first->injection.scope == fixture.scope);
    CHECK(first->injection.session == session);
    CHECK(first->injection.actor == fixture.owner);
    CHECK(first->injection.command == inject_one.identity.key.command);
    CHECK(first->injection.digest == inject_one.digest);
    CHECK_FALSE(first->injection.injection_id.is_nil());
    CHECK(first->state.injections_total == 1);
    CHECK(first->state.revision == 1);
    CHECK(first->injection.created_at_ms >= h.now);

    check_error(h.store->inject(h.inject_request(fixture.scope, session, other,
                                                 DirectorInjectionKind::ambient, "wind")),
                "director.permission_denied");

    auto second = h.store->inject(h.inject_request(fixture.scope, session, fixture.owner,
                                                   DirectorInjectionKind::ambient, "wind"));
    REQUIRE(second.has_value());
    CHECK(second->injection.seq == 2);
    CHECK(second->state.injections_total == 2);
    CHECK(second->state.revision == 2);
    CHECK(second->injection.injection_id != first->injection.injection_id);

    // Same command + same request replays the original row and current head.
    auto replay_first = h.store->inject(inject_one);
    REQUIRE(replay_first.has_value());
    CHECK(replay_first->replayed);
    CHECK(replay_first->injection == first->injection);
    CHECK(replay_first->state.revision == 2);
    CHECK(replay_first->state.injections_total == 2);

    // Same command with different text (digest recomputed) conflicts.
    auto conflicting_inject = inject_one;
    conflicting_inject.text = "different";
    conflicting_inject.digest = digest_inject_director(conflicting_inject).value();
    check_error(h.store->inject(conflicting_inject), "director.identity_conflict");

    // Different command with the same text appends a new directive.
    auto third = h.store->inject(h.inject_request(fixture.scope, session, fixture.owner,
                                                  DirectorInjectionKind::narration, "wind"));
    REQUIRE(third.has_value());
    CHECK(third->injection.seq == 3);
    CHECK(third->injection.injection_id != second->injection.injection_id);

    // Recall marks only an already committed target; the target is unique.
    auto recall_one = h.recall_request(fixture.scope, session, fixture.owner, 3,
                                       "out-of-character");
    auto recalled = h.store->recall(recall_one);
    REQUIRE(recalled.has_value());
    CHECK_FALSE(recalled->replayed);
    CHECK(recalled->recall.target_seq == 3);
    CHECK(recalled->recall.reason == "out-of-character");
    CHECK(recalled->recall.scope == fixture.scope);
    CHECK(recalled->recall.session == session);
    CHECK_FALSE(recalled->recall.recall_id.is_nil());
    CHECK(recalled->state.recalls_total == 1);
    CHECK(recalled->state.revision == 4);

    auto replay_recall = h.store->recall(recall_one);
    REQUIRE(replay_recall.has_value());
    CHECK(replay_recall->replayed);
    CHECK(replay_recall->recall == recalled->recall);
    CHECK(replay_recall->state.recalls_total == 1);
    check_error(h.store->recall(h.recall_request(fixture.scope, session, fixture.owner, 3,
                                                 "again")),
                "director.already_recalled");
    check_error(h.store->recall(h.recall_request(fixture.scope, session, fixture.owner, 6,
                                                 "future")),
                "director.target_not_committed");
    auto recalled_five = h.store->recall(
        h.recall_request(fixture.scope, session, fixture.owner, 5, ""));
    REQUIRE(recalled_five.has_value());
    CHECK(recalled_five->recall.reason.empty());
    CHECK(recalled_five->state.recalls_total == 2);

    // Bounded keyset pages over both immutable tables.
    auto page_one =
        h.store->list_injections(h.injections_request(fixture.scope, session, fixture.owner, 2));
    REQUIRE(page_one.has_value());
    REQUIRE(page_one->injections.size() == 2);
    CHECK(page_one->injections[0].seq == 1);
    CHECK(page_one->injections[1].seq == 2);
    CHECK(page_one->truncated);
    auto page_two = h.store->list_injections(
        h.injections_request(fixture.scope, session, fixture.owner, 2, 2));
    REQUIRE(page_two.has_value());
    REQUIRE(page_two->injections.size() == 1);
    CHECK(page_two->injections[0].seq == 3);
    CHECK(page_two->injections[0].injection_id == third->injection.injection_id);
    CHECK_FALSE(page_two->truncated);

    auto recall_page_one =
        h.store->list_recalls(h.recalls_request(fixture.scope, session, fixture.owner, 1));
    REQUIRE(recall_page_one.has_value());
    REQUIRE(recall_page_one->recalls.size() == 1);
    CHECK(recall_page_one->recalls[0].target_seq == 3);
    CHECK(recall_page_one->truncated);
    auto recall_page_two = h.store->list_recalls(
        h.recalls_request(fixture.scope, session, fixture.owner, 1, 3));
    REQUIRE(recall_page_two.has_value());
    REQUIRE(recall_page_two->recalls.size() == 1);
    CHECK(recall_page_two->recalls[0].target_seq == 5);
    CHECK_FALSE(recall_page_two->truncated);
    check_error(h.store->list_injections(
                    h.injections_request(fixture.scope, session, fixture.owner, 10, 0)),
                "director.invalid_cursor");

    CHECK(count_director_rows(*pg, fixture.scope, "director_injections") == 3);
    CHECK(count_director_rows(*pg, fixture.scope, "director_recalls") == 2);
    CHECK(count_director_rows(*pg, fixture.scope, "director_states") == 1);
}

TEST_CASE("Director PG enforces world grants and lifecycle while staying auditable",
          "[integration][cell_pg][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director integration skipped");
    DirectorHarness h(*pg);
    const auto fixture = h.new_scope();
    const auto session = h.register_root(fixture.scope, fixture.owner, 1);
    const auto reader = h.new_id<PrincipalId>();
    const auto writer = h.new_id<PrincipalId>();
    const auto expired = h.new_id<PrincipalId>();

    const auto now = world_pg::wall_now(pg->conn);
    const auto read_grant =
        h.grant_role(fixture.scope, fixture.owner, reader, "director_reader",
                     w::perm_read_world, now - 1000, std::nullopt);
    h.grant_role(fixture.scope, fixture.owner, writer, "director_ctrl",
                 w::perm_read_world | w::perm_director, now - 1000, std::nullopt);
    h.grant_role(fixture.scope, fixture.owner, expired, "director_expired",
                 w::perm_read_world | w::perm_director, now - 10000, now - 5000);

    // Reader can read but cannot mutate.
    REQUIRE(h.store->get_state(h.state_request(fixture.scope, session, reader)).has_value());
    REQUIRE(h.store->list_injections(
                h.injections_request(fixture.scope, session, reader))
                .has_value());
    check_error(h.store->pause(h.pause_request(fixture.scope, session, reader,
                                               DirectorMode::paused_autonomy)),
                "director.permission_denied");

    // Writer with perm_director can mutate and read; expired grant is already denied.
    auto paused = h.store->pause(h.pause_request(fixture.scope, session, writer,
                                                 DirectorMode::paused_full));
    REQUIRE(paused.has_value());
    CHECK(paused->state.mode == DirectorMode::paused_full);
    check_error(h.store->get_state(h.state_request(fixture.scope, session, expired)),
                "director.permission_denied");
    check_error(h.store->pause(h.pause_request(fixture.scope, session, expired,
                                               DirectorMode::paused_autonomy)),
                "director.permission_denied");

    // Revocation takes effect immediately in the same transaction check.
    h.revoke_grant(fixture.scope, read_grant);
    check_error(h.store->get_state(h.state_request(fixture.scope, session, reader)),
                "director.permission_denied");
    check_error(h.store->list_recalls(h.recalls_request(fixture.scope, session, reader)),
                "director.permission_denied");

    // Owner remains implicit all-permission.
    REQUIRE(h.store->resume(h.resume_request(fixture.scope, session, fixture.owner))
                .has_value());

    // Frozen/archived world rejects writes but remains readable for audit.
    h.set_world_lifecycle(fixture.scope, "frozen");
    check_error(h.store->pause(h.pause_request(fixture.scope, session, writer,
                                               DirectorMode::paused_autonomy)),
                "director.lifecycle_denied");
    check_error(h.store->inject(h.inject_request(fixture.scope, session, fixture.owner,
                                                 DirectorInjectionKind::narration, "held")),
                "director.lifecycle_denied");
    REQUIRE(h.store->get_state(h.state_request(fixture.scope, session, fixture.owner))
                .has_value());
    h.set_world_lifecycle(fixture.scope, "archived");
    check_error(h.store->resume(h.resume_request(fixture.scope, session, fixture.owner)),
                "director.lifecycle_denied");
    REQUIRE(h.store->get_state(h.state_request(fixture.scope, session, fixture.owner))
                .has_value());
    CHECK(count_director_rows(*pg, fixture.scope, "director_injections") == 0);
}

TEST_CASE("Director PG rejects writes on sealed branches but keeps audit and replay",
          "[integration][cell_pg][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director integration skipped");
    DirectorHarness h(*pg);
    const auto fixture = h.new_scope();
    const auto root = h.register_root(fixture.scope, fixture.owner, 3);
    const auto branch = h.fork_and_discard(fixture.scope, fixture.owner, root);

    // The discarded branch is sealed: writes fail closed.
    check_error(h.store->pause(h.pause_request(fixture.scope, branch, fixture.owner,
                                               DirectorMode::paused_autonomy)),
                "director.session_sealed");
    check_error(h.store->inject(h.inject_request(fixture.scope, branch, fixture.owner,
                                                 DirectorInjectionKind::narration, "late")),
                "director.session_sealed");
    check_error(h.store->recall(h.recall_request(fixture.scope, branch, fixture.owner, 0, "")),
                "director.session_sealed");
    auto sealed_state = h.store->get_state(h.state_request(fixture.scope, branch,
                                                           fixture.owner));
    REQUIRE(sealed_state.has_value());
    CHECK_FALSE(sealed_state->initialized);
    CHECK(sealed_state->mode == DirectorMode::paused_autonomy);

    // A branch that had director state before sealing keeps its readable audit head and
    // a previously committed command still replays without repeating effects.
    const auto fixture2 = h.new_scope();
    const auto root2 = h.register_root(fixture2.scope, fixture2.owner, 2);
    const auto branch2 = h.new_id<SessionId>();
    {
        const timeline::TimelineScope ts{fixture2.scope.tenant, fixture2.scope.world};
        const cell::StreamKey stream{fixture2.scope.tenant,
                                     cell_svc::timeline_control_resource(ts)};
        timeline::ForkTimelineRequest fork;
        fork.scope = ts;
        fork.parent = root2;
        fork.fork_offset = 0;
        fork.new_session = branch2;
        fork.canon = std::nullopt;
        fork.sandbox = false;
        fork.identity = h.issue_identity(stream, fixture2.owner, timeline::timeline_action_fork,
                                         h.new_command());
        fork.digest = timeline::digest_fork_timeline(fork).value();
        REQUIRE(h.timeline->fork(fork).has_value());
    }
    const auto pause_branch = h.pause_request(fixture2.scope, branch2, fixture2.owner,
                                              DirectorMode::paused_autonomy);
    REQUIRE(h.store->resume(h.resume_request(fixture2.scope, branch2, fixture2.owner))
                .has_value());
    auto branch_paused = h.store->pause(pause_branch);
    REQUIRE(branch_paused.has_value());
    const auto inject_branch = h.inject_request(fixture2.scope, branch2, fixture2.owner,
                                                DirectorInjectionKind::ambient, "mist");
    REQUIRE(h.store->inject(inject_branch).has_value());
    {
        const timeline::TimelineScope ts{fixture2.scope.tenant, fixture2.scope.world};
        const cell::StreamKey stream{fixture2.scope.tenant,
                                     cell_svc::timeline_control_resource(ts)};
        timeline::DiscardTimelineRequest discard;
        discard.scope = ts;
        discard.branch = branch2;
        discard.identity = h.issue_identity(stream, fixture2.owner,
                                            timeline::timeline_action_discard, h.new_command());
        discard.digest = timeline::digest_discard_timeline(discard).value();
        REQUIRE(h.timeline->discard(discard).has_value());
    }
    check_error(h.store->resume(h.resume_request(fixture2.scope, branch2, fixture2.owner)),
                "director.session_sealed");
    auto audit_state = h.store->get_state(
        h.state_request(fixture2.scope, branch2, fixture2.owner));
    REQUIRE(audit_state.has_value());
    CHECK(audit_state->initialized);
    CHECK(audit_state->mode == DirectorMode::paused_autonomy);
    CHECK(audit_state->injections_total == 1);
    CHECK(audit_state->revision == 3);
    auto audit_injections = h.store->list_injections(
        h.injections_request(fixture2.scope, branch2, fixture2.owner));
    REQUIRE(audit_injections.has_value());
    REQUIRE(audit_injections->injections.size() == 1);
    CHECK(audit_injections->injections[0].text == "mist");
    auto replayed = h.store->inject(inject_branch);
    REQUIRE(replayed.has_value());
    CHECK(replayed->replayed);
    CHECK(replayed->injection.text == "mist");
    CHECK(replayed->state.revision == 3);
}

TEST_CASE("Director PG replays across restart and rejects direct SQL tampering",
          "[integration][cell_pg][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director integration skipped");
    DirectorHarness h(*pg);
    const auto fixture = h.new_scope();
    const auto session = h.register_root(fixture.scope, fixture.owner, 4);

    const auto pause = h.pause_request(fixture.scope, session, fixture.owner,
                                       DirectorMode::paused_autonomy);
    REQUIRE(h.store->resume(h.resume_request(fixture.scope, session, fixture.owner))
                .has_value());
    REQUIRE(h.store->pause(pause).has_value());
    const auto inject = h.inject_request(fixture.scope, session, fixture.owner,
                                         DirectorInjectionKind::narration, "persisted");
    auto injected = h.store->inject(inject);
    REQUIRE(injected.has_value());
    const auto recall = h.recall_request(fixture.scope, session, fixture.owner, 2, "note");
    REQUIRE(h.store->recall(recall).has_value());

    // Restart: a fresh pool/store over the same database replays original evidence.
    h.store = DirectorHarness::open_store(pg->dsn);
    auto state = h.store->get_state(h.state_request(fixture.scope, session, fixture.owner));
    REQUIRE(state.has_value());
    CHECK(state->initialized);
    CHECK(state->mode == DirectorMode::paused_autonomy);
    CHECK(state->injections_total == 1);
    CHECK(state->recalls_total == 1);
    CHECK(state->revision == 4);
    auto replayed_inject = h.store->inject(inject);
    REQUIRE(replayed_inject.has_value());
    CHECK(replayed_inject->replayed);
    CHECK(replayed_inject->injection == injected->injection);
    auto replayed_recall = h.store->recall(recall);
    REQUIRE(replayed_recall.has_value());
    CHECK(replayed_recall->replayed);
    CHECK(replayed_recall->recall.target_seq == 2);
    auto replayed_pause = h.store->pause(pause);
    REQUIRE(replayed_pause.has_value());
    CHECK(replayed_pause->replayed);
    CHECK(replayed_pause->state.revision == 4);

    // Direct SQL tampering is rejected by triggers.
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_injections SET body = 'tampered'", "director.injection_immutable");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.director_injections", "director.injection_immutable");
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_recalls SET reason = 'tampered'", "director.recall_immutable");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.director_recalls", "director.recall_immutable");
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_commands SET action = 'tampered'", "director.command_immutable");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.director_commands", "director.command_immutable");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.director_states", "director.state_delete_denied");
    for (const char* table : {"director_states", "director_recalls", "director_commands"}) {
        world_pg::expect_sql_error(pg->conn,
            ("TRUNCATE oly_cell." + std::string{table}).c_str(), "director.truncate_denied");
    }
    // The 0028 translation ledger references injections with ON DELETE RESTRICT, so a
    // single-table TRUNCATE of injections is rejected by the foreign key before the
    // per-table guard can fire.
    world_pg::expect_sql_error(pg->conn, "TRUNCATE oly_cell.director_injections",
                               "foreign key constraint");

    // Illegal de-escalation paused_full -> paused_autonomy is rejected even with a valid
    // revision/timestamp step; use a dedicated full-paused session so the audit session
    // above stays at paused_autonomy.
    const auto full_session = h.register_root(fixture.scope, fixture.owner, 0);
    REQUIRE(h.store->pause(h.pause_request(fixture.scope, full_session, fixture.owner,
                                           DirectorMode::paused_full))
                .has_value());
    {
        cell_pg::Args args;
        args.id(fixture.scope.tenant);
        args.id(fixture.scope.world);
        args.id(full_session);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.director_states SET mode = 'paused_autonomy', "
            "revision = revision + 1, updated_at_ms = updated_at_ms + 1 "
            "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3", args,
            "director.state_transition_invalid");
    }
    // Revision jump is rejected.
    {
        cell_pg::Args args;
        args.id(fixture.scope.tenant);
        args.id(fixture.scope.world);
        args.id(session);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.director_states SET revision = revision + 2, "
            "updated_at_ms = updated_at_ms + 1 WHERE tenant_id = $1 AND world_id = $2 "
            "AND session_id = $3", args, "director.state_revision_invalid");
    }
    // Counter decrease is rejected.
    {
        cell_pg::Args args;
        args.id(fixture.scope.tenant);
        args.id(fixture.scope.world);
        args.id(session);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.director_states SET recalls_total = recalls_total - 1, "
            "revision = revision + 1, updated_at_ms = updated_at_ms + 1 "
            "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3", args,
            "director.state_counter_invalid");
    }
    // Timestamp regression is rejected.
    {
        cell_pg::Args args;
        args.id(fixture.scope.tenant);
        args.id(fixture.scope.world);
        args.id(session);
        world_pg::expect_sql_error(pg->conn,
            "UPDATE oly_cell.director_states SET revision = revision + 1, "
            "updated_at_ms = updated_at_ms - 1 WHERE tenant_id = $1 AND world_id = $2 "
            "AND session_id = $3", args, "director.state_timestamp_invalid");
    }
    // Recall beyond the committed watermark is rejected by the insert guard.
    {
        cell_pg::Args args;
        args.id(fixture.scope.tenant);
        args.id(fixture.scope.world);
        args.id(session);
        args.id(h.new_id<DirectorRecallId>());
        args.id(h.new_id<PrincipalId>());
        args.id(h.new_id<CommandId>());
        world_pg::expect_sql_error(pg->conn,
            "INSERT INTO oly_cell.director_recalls (tenant_id, world_id, session_id, "
            "target_seq, recall_id, reason, actor_id, command_id, request_digest, "
            "created_at_ms) VALUES ($1, $2, $3, 5, $4, '', $5, $6, "
            "decode(repeat('11', 32), 'hex'), oly_cell.wall_ms())", args,
            "director.target_not_committed");
    }
    // Injection/state inserts for a nonexistent session are rejected.
    {
        cell_pg::Args args;
        args.id(fixture.scope.tenant);
        args.id(fixture.scope.world);
        const auto ghost = h.new_id<SessionId>();
        args.id(ghost);
        args.id(h.new_id<DirectorInjectionId>());
        args.id(h.new_id<PrincipalId>());
        args.id(h.new_id<CommandId>());
        world_pg::expect_sql_error(pg->conn,
            "INSERT INTO oly_cell.director_injections (tenant_id, world_id, session_id, "
            "injection_seq, injection_id, kind, body, actor_id, command_id, "
            "request_digest, created_at_ms) VALUES ($1, $2, $3, 1, $4, 'narration', "
            "'x', $5, $6, decode(repeat('22', 32), 'hex'), oly_cell.wall_ms())", args,
            "director.session_not_found");
    }
    // State rows never insert below sealed sessions or with non-opening revision.
    {
        const auto sealed = h.fork_and_discard(fixture.scope, fixture.owner, session);
        cell_pg::Args args;
        args.id(fixture.scope.tenant);
        args.id(fixture.scope.world);
        args.id(sealed);
        world_pg::expect_sql_error(pg->conn,
            "INSERT INTO oly_cell.director_states (tenant_id, world_id, session_id, mode, "
            "rate_q16, steps_issued, injections_total, recalls_total, revision, "
            "created_at_ms, updated_at_ms) VALUES ($1, $2, $3, 'running', 65536, 0, 0, 0, "
            "1, oly_cell.wall_ms(), oly_cell.wall_ms())", args,
            "director.session_sealed");
        cell_pg::Args other;
        other.id(fixture.scope.tenant);
        other.id(fixture.scope.world);
        other.id(h.new_id<SessionId>());
        world_pg::expect_sql_error(pg->conn,
            "INSERT INTO oly_cell.director_states (tenant_id, world_id, session_id, mode, "
            "rate_q16, steps_issued, injections_total, recalls_total, revision, "
            "created_at_ms, updated_at_ms) VALUES ($1, $2, $3, 'running', 65536, 0, 0, 0, "
            "1, oly_cell.wall_ms(), oly_cell.wall_ms())", other,
            "director.session_not_found");
    }
    // Original evidence stayed intact after every rejected tamper.
    auto final_state =
        h.store->get_state(h.state_request(fixture.scope, session, fixture.owner));
    REQUIRE(final_state.has_value());
    CHECK(final_state->revision == 4);
    CHECK(h.store->list_injections(h.injections_request(fixture.scope, session,
                                                        fixture.owner))
              .value()
              .injections.size() == 1);
}

TEST_CASE("Director PG serializes concurrent writes on the session head",
          "[integration][cell_pg][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director integration skipped");
    DirectorHarness h(*pg);
    const auto fixture = h.new_scope();
    const auto session = h.register_root(fixture.scope, fixture.owner, 1);

    auto inject_a = h.inject_request(fixture.scope, session, fixture.owner,
                                     DirectorInjectionKind::narration, "from connection A");
    auto inject_b = h.inject_request(fixture.scope, session, fixture.owner,
                                     DirectorInjectionKind::narration, "from connection B");
    std::optional<Result<DirectorInjectionResult>> result_a;
    std::optional<Result<DirectorInjectionResult>> result_b;
    {
        std::barrier start{2};
        std::thread a([&] {
            start.arrive_and_wait();
            result_a.emplace(h.store->inject(inject_a));
        });
        std::thread b([&] {
            start.arrive_and_wait();
            result_b.emplace(h.store->inject(inject_b));
        });
        a.join();
        b.join();
    }
    REQUIRE(result_a.has_value());
    REQUIRE(result_b.has_value());
    REQUIRE(result_a->has_value());
    REQUIRE(result_b->has_value());
    CHECK_FALSE((*result_a)->replayed);
    CHECK_FALSE((*result_b)->replayed);
    const auto seq_a = (*result_a)->injection.seq;
    const auto seq_b = (*result_b)->injection.seq;
    CHECK(seq_a != seq_b);
    CHECK(((seq_a == 1 && seq_b == 2) || (seq_a == 2 && seq_b == 1)));
    auto state = h.store->get_state(h.state_request(fixture.scope, session, fixture.owner));
    REQUIRE(state.has_value());
    CHECK(state->injections_total == 2);
    CHECK(state->revision == 2);
    CHECK(count_director_rows(*pg, fixture.scope, "director_injections") == 2);
    auto page = h.store->list_injections(
        h.injections_request(fixture.scope, session, fixture.owner, 10));
    REQUIRE(page.has_value());
    REQUIRE(page->injections.size() == 2);
    CHECK(page->injections[0].seq == 1);
    CHECK(page->injections[1].seq == 2);

    // Two concurrent steps on a paused head both apply; no lost increment or revision.
    REQUIRE(h.store->pause(h.pause_request(fixture.scope, session, fixture.owner,
                                           DirectorMode::paused_full))
                .has_value());
    auto step_a = h.step_request(fixture.scope, session, fixture.owner, 1);
    auto step_b = h.step_request(fixture.scope, session, fixture.owner, 2);
    std::optional<Result<DirectorStateResult>> step_result_a;
    std::optional<Result<DirectorStateResult>> step_result_b;
    {
        std::barrier start{2};
        std::thread a([&] {
            start.arrive_and_wait();
            step_result_a.emplace(h.store->step(step_a));
        });
        std::thread b([&] {
            start.arrive_and_wait();
            step_result_b.emplace(h.store->step(step_b));
        });
        a.join();
        b.join();
    }
    REQUIRE(step_result_a.has_value());
    REQUIRE(step_result_b.has_value());
    REQUIRE(step_result_a->has_value());
    REQUIRE(step_result_b->has_value());
    auto final_state =
        h.store->get_state(h.state_request(fixture.scope, session, fixture.owner));
    REQUIRE(final_state.has_value());
    CHECK(final_state->steps_issued == 3);
    // inject A + inject B + pause + two steps
    CHECK(final_state->revision == 5);
}

// ── F5++ runtime turn ledger ───────────────────────────────────────────────

TEST_CASE("Director PG appends bounded turn intents with replay, conflict and paging",
          "[integration][cell_pg][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director integration skipped");
    DirectorHarness h(*pg);
    const auto fixture = h.new_scope();
    const auto session = h.register_root(fixture.scope, fixture.owner, 5);

    // Schema 26 gate: both new tables exist.
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM (VALUES ('oly_cell.director_turns'), "
        "('oly_cell.director_turn_commands')) AS expected(name) "
        "WHERE to_regclass(expected.name) IS NOT NULL") == 2);

    // A fresh session is safely paused. Explicit resume is required before a tick can
    // grant autonomous work.
    auto resumed = h.store->resume(h.resume_request(fixture.scope, session, fixture.owner));
    REQUIRE(resumed.has_value());
    CHECK(resumed->state.mode == DirectorMode::running);

    // Running director at default 1.0 rate, one beat -> one autonomous turn, zero fraction.
    auto first_request = h.tick_request(fixture.scope, session, fixture.owner, 1);
    auto first = h.store->tick(first_request);
    REQUIRE(first.has_value());
    CHECK_FALSE(first->replayed);
    CHECK(first->turn.mode == DirectorMode::running);
    CHECK(first->turn.rate_q16 == director_default_rate_q16);
    CHECK(first->turn.turns == 1);
    CHECK(first->turn.accumulator == 0);
    CHECK(first->turn.injection_watermark == 0);
    CHECK(first->turn.recall_watermark == 0);
    CHECK(first->turn.seq == 1);
    CHECK_FALSE(first->turn.turn_id.is_nil());

    // Same command replays the identical turn without appending a second row.
    auto replay = h.store->tick(first_request);
    REQUIRE(replay.has_value());
    CHECK(replay->replayed);
    CHECK(replay->turn == first->turn);
    {
        world_pg::Args tenant_args;
        tenant_args.id(fixture.scope.tenant);
        CHECK(world_pg::count_rows(pg->conn,
            "SELECT count(*) FROM oly_cell.director_turns WHERE tenant_id = $1",
            tenant_args) == 1);
    }

    // Same command id with a divergent digest is an identity conflict.
    auto conflict = first_request;
    conflict.ticks = 4;
    conflict.digest = digest_tick_director(conflict).value();
    check_error(h.store->tick(conflict), "director.identity_conflict");

    // Half rate: each tick is an independent decision (no cross-tick carry), so a single
    // beat grants zero whole turns and records the 0.5 remainder; two beats grant one.
    REQUIRE(h.store->set_rate(h.rate_request(fixture.scope, session, fixture.owner, 32768))
                .has_value());
    auto half_a = h.store->tick(h.tick_request(fixture.scope, session, fixture.owner, 1));
    REQUIRE(half_a.has_value());
    CHECK(half_a->turn.turns == 0);
    CHECK(half_a->turn.accumulator == 32768);
    auto half_b = h.store->tick(h.tick_request(fixture.scope, session, fixture.owner, 2));
    REQUIRE(half_b.has_value());
    CHECK(half_b->turn.turns == 1);
    CHECK(half_b->turn.accumulator == 0);
    CHECK(half_b->turn.seq == 3);

    // Paused director grants no autonomous turns and holds the fraction.
    REQUIRE(h.store->pause(h.pause_request(fixture.scope, session, fixture.owner,
                                           DirectorMode::paused_autonomy))
                .has_value());
    auto paused = h.store->tick(h.tick_request(fixture.scope, session, fixture.owner, 4));
    REQUIRE(paused.has_value());
    CHECK(paused->turn.mode == DirectorMode::paused_autonomy);
    CHECK(paused->turn.turns == 0);

    // Latest-turn read and keyset page.
    auto latest = h.store->get_turn(h.get_turn_request(fixture.scope, session, fixture.owner));
    REQUIRE(latest.has_value());
    CHECK(*latest == paused->turn);
    auto page = h.store->list_turns(h.turns_request(fixture.scope, session, fixture.owner, 2));
    REQUIRE(page.has_value());
    CHECK(page->turns.size() == 2);
    CHECK(page->truncated);
    CHECK(page->turns[0].seq == 1);
    auto next = h.store->list_turns(
        h.turns_request(fixture.scope, session, fixture.owner, 2, page->turns[1].seq));
    REQUIRE(next.has_value());
    CHECK(next->turns[0].seq == 3);

    // Outsider cannot read the ledger; world read permission is checked in transaction.
    const auto outsider = h.new_id<PrincipalId>();
    check_error(h.store->list_turns(h.turns_request(fixture.scope, session, outsider)),
                "director.permission_denied");

    // Direct SQL tampering is rejected by triggers.
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_turns SET turns = 16", "director.turn_immutable");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.director_turns", "director.turn_immutable");
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_turn_commands SET action = 'tampered'",
        "director.turn_command_immutable");
    world_pg::expect_sql_error(pg->conn,
        "TRUNCATE oly_cell.director_turns", "director.turn_truncate_denied");
}

TEST_CASE("Director PG injects one memory translation and reconciles with evidence",
          "[integration][cell_pg][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director integration skipped");
    DirectorHarness h(*pg);
    const auto fixture = h.new_scope();
    const auto session = h.register_root(fixture.scope, fixture.owner, 0);

    // The first injection commits together with exactly one pending translation.
    auto first_request = h.inject_request(fixture.scope, session, fixture.owner,
                                          DirectorInjectionKind::narration,
                                          "A storm gathers over the harbor.");
    auto first = h.store->inject(first_request);
    REQUIRE(first.has_value());
    CHECK_FALSE(first->replayed);
    const auto first_translation =
        director_memory_translation_id_for(first->injection.injection_id);
    CHECK(count_director_rows(*pg, fixture.scope, "director_memory_translations") == 1);

    ListDirectorMemoryTranslationsRequest list_request;
    list_request.scope = fixture.scope;
    list_request.session = session;
    list_request.reader = fixture.owner;
    auto page = h.store->list_memory_translations(list_request);
    REQUIRE(page.has_value());
    REQUIRE(page->translations.size() == 1);
    CHECK_FALSE(page->truncated);
    const auto& first_row = page->translations[0];
    CHECK(first_row.translation_id == first_translation);
    CHECK(first_row.injection_id == first->injection.injection_id);
    CHECK(first_row.injection_seq == first->injection.seq);
    CHECK(first_row.kind == DirectorInjectionKind::narration);
    CHECK(first_row.owner == fixture.owner);
    CHECK(first_row.memory == director_memory_id_for(first_translation));
    CHECK(first_row.command == first_request.identity.key.command);
    CHECK(first_row.digest == first_request.digest);
    CHECK(first_row.memory_command ==
          director_memory_command_id_for(first_translation,
                                         first_request.identity.key.command));
    CHECK(first_row.status == DirectorMemoryTranslationStatus::pending);
    CHECK(first_row.error_code.empty());
    CHECK_FALSE(first_row.candidate_revision.has_value());
    CHECK(first_row.created_at_ms == first->injection.created_at_ms);
    CHECK(first_row.updated_at_ms == first_row.created_at_ms);
    CHECK_FALSE(first_row.applied_at_ms.has_value());

    // Replaying the inject command never appends a second translation.
    auto replayed = h.store->inject(first_request);
    REQUIRE(replayed.has_value());
    CHECK(replayed->replayed);
    CHECK(count_director_rows(*pg, fixture.scope, "director_memory_translations") == 1);

    // Status filter, outsider read permission and shape request validation.
    auto applied_page = list_request;
    applied_page.status = DirectorMemoryTranslationStatus::applied;
    auto none = h.store->list_memory_translations(applied_page);
    REQUIRE(none.has_value());
    CHECK(none->translations.empty());
    const auto outsider = h.new_id<PrincipalId>();
    auto forbidden = list_request;
    forbidden.reader = outsider;
    check_error(h.store->list_memory_translations(forbidden),
                "director.permission_denied");
    auto bad_list = list_request;
    bad_list.limit = 0;
    check_error(h.store->list_memory_translations(bad_list), "director.invalid_page");
    auto bad_after = list_request;
    bad_after.after_translation = DirectorMemoryTranslationId{};
    check_error(h.store->list_memory_translations(bad_after),
                "director.invalid_cursor");

    // Tenant-wide prepare selects nothing for an actor without perm_director, then the
    // owner receives the pending work item with the immutable injection body joined.
    PrepareDirectorMemoryTranslationsRequest prepare;
    prepare.tenant = fixture.scope.tenant;
    prepare.limit = max_director_memory_translation_batch;
    prepare.actor = outsider;
    auto denied_batch = h.store->prepare_memory_translations(prepare);
    REQUIRE(denied_batch.has_value());
    CHECK(denied_batch->items.empty());
    CHECK_FALSE(denied_batch->truncated);
    prepare.actor = fixture.owner;
    auto batch = h.store->prepare_memory_translations(prepare);
    REQUIRE(batch.has_value());
    REQUIRE(batch->items.size() == 1);
    CHECK_FALSE(batch->truncated);
    CHECK(batch->items[0].translation.translation_id == first_translation);
    CHECK(batch->items[0].translation.status ==
          DirectorMemoryTranslationStatus::pending);
    CHECK(batch->items[0].text == "A storm gathers over the harbor.");

    // Applied completion records the candidate revision and replays idempotently.
    CompleteDirectorMemoryTranslationRequest complete;
    complete.tenant = fixture.scope.tenant;
    complete.translation = first_translation;
    complete.applied = true;
    complete.candidate_revision = 1;
    auto completed = h.store->complete_memory_translation(complete);
    REQUIRE(completed.has_value());
    CHECK_FALSE(completed->replayed);
    CHECK(completed->translation.status ==
          DirectorMemoryTranslationStatus::applied);
    CHECK(completed->translation.candidate_revision == 1);
    CHECK(completed->translation.error_code.empty());
    REQUIRE(completed->translation.applied_at_ms.has_value());
    CHECK(*completed->translation.applied_at_ms >=
          completed->translation.created_at_ms);
    CHECK(*completed->translation.applied_at_ms <=
          completed->translation.updated_at_ms);
    auto replay_complete = h.store->complete_memory_translation(complete);
    REQUIRE(replay_complete.has_value());
    CHECK(replay_complete->replayed);
    CHECK(replay_complete->translation == completed->translation);
    auto conflicting = complete;
    conflicting.candidate_revision = 2;
    check_error(h.store->complete_memory_translation(conflicting),
                "director.state_conflict");
    auto blocked_after = complete;
    blocked_after.applied = false;
    blocked_after.candidate_revision.reset();
    blocked_after.error_code = "memory.failed";
    check_error(h.store->complete_memory_translation(blocked_after),
                "director.state_conflict");

    // A second injection gets its own deterministic translation.
    auto second_request = h.inject_request(fixture.scope, session, fixture.owner,
                                           DirectorInjectionKind::ambient,
                                           "Rain begins to fall.");
    auto second = h.store->inject(second_request);
    REQUIRE(second.has_value());
    const auto second_translation =
        director_memory_translation_id_for(second->injection.injection_id);
    CHECK(second_translation != first_translation);
    CHECK(count_director_rows(*pg, fixture.scope, "director_memory_translations") == 2);

    // Block a deterministic rejection; retry_blocked resets only blocked rows.
    CompleteDirectorMemoryTranslationRequest block;
    block.tenant = fixture.scope.tenant;
    block.translation = second_translation;
    block.applied = false;
    block.error_code = "memory.invalid_content";
    auto blocked = h.store->complete_memory_translation(block);
    REQUIRE(blocked.has_value());
    CHECK(blocked->translation.status == DirectorMemoryTranslationStatus::blocked);
    CHECK(blocked->translation.error_code == "memory.invalid_content");
    CHECK_FALSE(blocked->translation.candidate_revision.has_value());
    CHECK_FALSE(blocked->translation.applied_at_ms.has_value());
    auto blocked_replay = h.store->complete_memory_translation(block);
    REQUIRE(blocked_replay.has_value());
    CHECK(blocked_replay->replayed);
    auto different_block = block;
    different_block.error_code = "memory.failed";
    check_error(h.store->complete_memory_translation(different_block),
                "director.state_conflict");

    prepare.retry_blocked = false;
    auto none_pending = h.store->prepare_memory_translations(prepare);
    REQUIRE(none_pending.has_value());
    CHECK(none_pending->items.empty());
    prepare.retry_blocked = true;
    auto retried = h.store->prepare_memory_translations(prepare);
    REQUIRE(retried.has_value());
    REQUIRE(retried->items.size() == 1);
    CHECK(retried->items[0].translation.translation_id == second_translation);
    CHECK(retried->items[0].translation.status ==
          DirectorMemoryTranslationStatus::pending);
    CHECK(retried->items[0].translation.error_code.empty());
    CHECK(retried->items[0].translation.updated_at_ms >=
          blocked->translation.updated_at_ms);
    CHECK(retried->items[0].text == "Rain begins to fall.");

    // Keyset paging over the per-session evidence.
    auto first_page = list_request;
    first_page.limit = 1;
    auto p1 = h.store->list_memory_translations(first_page);
    REQUIRE(p1.has_value());
    CHECK(p1->translations.size() == 1);
    CHECK(p1->truncated);
    auto second_page = first_page;
    second_page.after_translation = p1->translations[0].translation_id;
    auto p2 = h.store->list_memory_translations(second_page);
    REQUIRE(p2.has_value());
    CHECK(p2->translations.size() == 1);
    CHECK_FALSE(p2->truncated);
    CHECK(p2->translations[0].translation_id !=
          p1->translations[0].translation_id);

    // Frozen worlds refuse reconciliation writes while evidence stays readable.
    h.set_world_lifecycle(fixture.scope, "frozen");
    auto frozen_batch = h.store->prepare_memory_translations(prepare);
    REQUIRE(frozen_batch.has_value());
    CHECK(frozen_batch->items.empty());
    auto frozen_list = h.store->list_memory_translations(list_request);
    REQUIRE(frozen_list.has_value());
    CHECK(frozen_list->translations.size() == 2);
    h.set_world_lifecycle(fixture.scope, "active");

    // The retried translation can now be applied; unknown translations are explicit.
    auto second_done = h.store->complete_memory_translation(
        CompleteDirectorMemoryTranslationRequest{fixture.scope.tenant, second_translation,
                                                 true, 1, {}});
    REQUIRE(second_done.has_value());
    CHECK(second_done->translation.status ==
          DirectorMemoryTranslationStatus::applied);
    CHECK(second_done->translation.candidate_revision == 1);
    auto missing = complete;
    missing.translation = h.new_id<DirectorMemoryTranslationId>();
    check_error(h.store->complete_memory_translation(missing),
                "director.memory_translation_not_found");

    // Request validation is shared by every caller.
    auto bad_prepare = prepare;
    bad_prepare.limit = 0;
    check_error(h.store->prepare_memory_translations(bad_prepare),
                "director.invalid_page");
    bad_prepare.limit = max_director_memory_translation_batch + 1;
    check_error(h.store->prepare_memory_translations(bad_prepare),
                "director.invalid_page");
    auto bad_complete = complete;
    bad_complete.candidate_revision.reset();
    check_error(h.store->complete_memory_translation(bad_complete),
                "director.invalid_completion");

    // Direct SQL tampering is rejected by the schema guards and constraints.
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_memory_translations SET created_at_ms = "
        "created_at_ms + 1", "director.memory_translation_immutable");
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_memory_translations SET status = 'pending', "
        "candidate_revision = NULL, error_code = NULL, applied_at_ms = NULL, "
        "updated_at_ms = updated_at_ms + 1 WHERE status = 'applied'",
        "director.memory_translation_applied_terminal");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.director_memory_translations",
        "director.memory_translation_delete_denied");
    world_pg::expect_sql_error(pg->conn,
        "TRUNCATE oly_cell.director_memory_translations",
        "director.memory_translation_truncate_denied");
    // A blocked row with an invalid error code violates the table CHECK constraint.
    auto third_request = h.inject_request(fixture.scope, session, fixture.owner,
                                          DirectorInjectionKind::narration, "Third.");
    auto third = h.store->inject(third_request);
    REQUIRE(third.has_value());
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_memory_translations SET status = 'blocked', "
        "error_code = 'Bad.Code' WHERE status = 'pending'", "constraint");
}

TEST_CASE("Director PG runs atomic bounded batch control and audits snapshots",
          "[integration][cell_pg][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director integration skipped");
    DirectorHarness h(*pg);
    const auto fixture = h.new_scope();
    const auto session_a = h.register_root(fixture.scope, fixture.owner, 3);
    const auto session_b = h.register_root(fixture.scope, fixture.owner, 3);
    const auto session_c = h.register_root(fixture.scope, fixture.owner, 3);
    const auto outsider = h.new_id<PrincipalId>();

    REQUIRE(h.store->resume(h.resume_request(fixture.scope, session_a, fixture.owner))
                .has_value());
    REQUIRE(h.store->resume(h.resume_request(fixture.scope, session_b, fixture.owner))
                .has_value());
    REQUIRE(h.store->resume(h.resume_request(fixture.scope, session_c, fixture.owner))
                .has_value());
    auto pause_result = h.store->batch(h.batch_request(
        fixture.scope, DirectorBatchAction::pause, {session_b, session_a},
        fixture.owner, DirectorMode::paused_autonomy));
    REQUIRE(pause_result.has_value());
    CHECK_FALSE(pause_result->replayed);
    const auto first_batch = *pause_result;
    const auto ordered = canonical_director_batch_sessions({session_b, session_a});
    CHECK_FALSE(first_batch.batch.batch_id.is_nil());
    CHECK(first_batch.batch.scope == fixture.scope);
    CHECK(first_batch.batch.action == DirectorBatchAction::pause);
    CHECK(first_batch.batch.mode == DirectorMode::paused_autonomy);
    CHECK_FALSE(first_batch.batch.step_count.has_value());
    CHECK(first_batch.batch.actor == fixture.owner);
    CHECK(first_batch.batch.session_count == 2);
    CHECK(first_batch.batch.created_at_ms > 0);
    REQUIRE(first_batch.items.size() == 2);
    for (std::size_t i = 0; i < first_batch.items.size(); ++i) {
        const auto& item = first_batch.items[i];
        CHECK(item.batch_id == first_batch.batch.batch_id);
        CHECK(item.scope == fixture.scope);
        CHECK(item.ordinal == static_cast<std::uint32_t>(i));
        CHECK(item.session == ordered[i]);
        CHECK(item.command ==
              director_batch_item_command_id_for(first_batch.batch.command,
                                                 first_batch.batch.batch_id,
                                                 item.session));
        CHECK(item.state.scope == fixture.scope);
        CHECK(item.state.session == item.session);
        CHECK(item.state.initialized);
        CHECK(item.state.mode == DirectorMode::paused_autonomy);
        CHECK(item.state.revision == 2);
        CHECK(item.state.rate_q16 == director_default_rate_q16);
        CHECK(item.state.created_at_ms.has_value());
        CHECK(item.state.updated_at_ms.has_value());
        CHECK(*item.state.updated_at_ms >= *item.state.created_at_ms);
    }
    CHECK(count_director_rows(*pg, fixture.scope, "director_batches") == 1);
    for (const auto session : {session_a, session_b}) {
        auto state = h.store->get_state(h.state_request(fixture.scope, session,
                                                        fixture.owner));
        REQUIRE(state.has_value());
        CHECK(state->initialized);
        CHECK(state->mode == DirectorMode::paused_autonomy);
        CHECK(state->revision == 2);
    }
    auto unbatched_c = h.store->get_state(
        h.state_request(fixture.scope, session_c, fixture.owner));
    REQUIRE(unbatched_c.has_value());
    CHECK(unbatched_c->initialized);
    CHECK(unbatched_c->mode == DirectorMode::running);

    // Exact replay returns the original immutable evidence without repeating writes.
    BatchDirectorRequest exact_replay;
    exact_replay.scope = fixture.scope;
    exact_replay.action = DirectorBatchAction::pause;
    exact_replay.mode = DirectorMode::paused_autonomy;
    exact_replay.sessions = {session_b, session_a};
    exact_replay.identity = h.issue_identity(
        cell::StreamKey{fixture.scope.tenant, h.director_stream(fixture.scope)},
        fixture.owner, director_action_batch_pause, first_batch.batch.command);
    exact_replay.digest = digest_batch_director(exact_replay).value();
    auto replayed = h.store->batch(exact_replay);
    REQUIRE(replayed.has_value());
    CHECK(replayed->replayed);
    CHECK(replayed->batch == first_batch.batch);
    CHECK(replayed->items == first_batch.items);
    CHECK(count_director_rows(*pg, fixture.scope, "director_batches") == 1);
    auto conflicting = exact_replay;
    conflicting.mode = DirectorMode::paused_full;
    conflicting.digest = digest_batch_director(conflicting).value();
    check_error(h.store->batch(conflicting), "director.identity_conflict");

    // A failing target rejects the whole transaction: no state, batch or item writes.
    auto fail_step = h.batch_request(fixture.scope, DirectorBatchAction::step,
                                     {session_a, session_b, session_c}, fixture.owner,
                                     DirectorMode::paused_autonomy, 3);
    check_error(h.store->batch(fail_step), "director.not_paused");
    auto after_fail_a = h.store->get_state(
        h.state_request(fixture.scope, session_a, fixture.owner));
    REQUIRE(after_fail_a.has_value());
    CHECK(after_fail_a->revision == 2);
    auto after_fail_c = h.store->get_state(
        h.state_request(fixture.scope, session_c, fixture.owner));
    REQUIRE(after_fail_c.has_value());
    CHECK(after_fail_c->initialized);
    CHECK(after_fail_c->mode == DirectorMode::running);

    auto step_result = h.store->batch(h.batch_request(
        fixture.scope, DirectorBatchAction::step, {session_a, session_b},
        fixture.owner, DirectorMode::paused_autonomy, 3));
    REQUIRE(step_result.has_value());
    CHECK_FALSE(step_result->replayed);
    CHECK(step_result->batch.action == DirectorBatchAction::step);
    CHECK_FALSE(step_result->batch.mode.has_value());
    CHECK(step_result->batch.step_count == 3);
    for (const auto& item : step_result->items) {
        CHECK(item.state.mode == DirectorMode::paused_autonomy);
        CHECK(item.state.steps_issued == 3);
        CHECK(item.state.revision == 3);
    }

    auto pause_full_result = h.store->batch(h.batch_request(
        fixture.scope, DirectorBatchAction::pause, {session_a, session_b},
        fixture.owner, DirectorMode::paused_full));
    REQUIRE(pause_full_result.has_value());
    CHECK(pause_full_result->batch.mode == DirectorMode::paused_full);
    for (const auto& item : pause_full_result->items) {
        CHECK(item.state.mode == DirectorMode::paused_full);
        CHECK(item.state.revision == 4);
        CHECK(item.state.steps_issued == 3);
    }

    auto resume_result = h.store->batch(h.batch_request(
        fixture.scope, DirectorBatchAction::resume, {session_b}, fixture.owner));
    REQUIRE(resume_result.has_value());
    CHECK(resume_result->batch.action == DirectorBatchAction::resume);
    CHECK_FALSE(resume_result->batch.mode.has_value());
    REQUIRE(resume_result->items.size() == 1);
    CHECK(resume_result->items[0].session == session_b);
    CHECK(resume_result->items[0].state.mode == DirectorMode::running);
    CHECK(resume_result->items[0].state.revision == 5);

    // One running target fails the step; the paused target is not partially advanced.
    auto step_fail_running = h.store->batch(h.batch_request(
        fixture.scope, DirectorBatchAction::step, {session_a, session_b},
        fixture.owner, DirectorMode::paused_autonomy, 1));
    check_error(step_fail_running, "director.not_paused");
    auto state_a_after = h.store->get_state(
        h.state_request(fixture.scope, session_a, fixture.owner));
    REQUIRE(state_a_after.has_value());
    CHECK(state_a_after->revision == 4);
    CHECK(state_a_after->mode == DirectorMode::paused_full);

    const auto missing_session = h.new_id<SessionId>();
    check_error(h.store->batch(h.batch_request(
                    fixture.scope, DirectorBatchAction::resume,
                    {session_a, missing_session}, fixture.owner)),
                "director.session_not_found");
    const auto sealed_session =
        h.fork_and_discard(fixture.scope, fixture.owner, session_a);
    check_error(h.store->batch(h.batch_request(
                    fixture.scope, DirectorBatchAction::resume,
                    {session_a, sealed_session}, fixture.owner)),
                "director.session_sealed");
    auto outsider_request = h.batch_request(
        fixture.scope, DirectorBatchAction::resume, {session_a}, outsider);
    check_error(h.store->batch(outsider_request), "director.permission_denied");
    check_error(h.store->get_batch(
                    h.get_batch_request(fixture.scope, first_batch.batch.batch_id,
                                        outsider)),
                "director.permission_denied");
    check_error(h.store->list_batches(
                    h.batches_request(fixture.scope, outsider)),
                "director.permission_denied");

    // Read faces return immutable batch snapshots and keyset pages; a frozen world
    // refuses new batches while remaining auditable.
    auto first_view = h.store->get_batch(h.get_batch_request(
        fixture.scope, first_batch.batch.batch_id, fixture.owner));
    REQUIRE(first_view.has_value());
    CHECK(first_view->batch == first_batch.batch);
    CHECK(first_view->items == first_batch.items);
    auto other_fixture = h.new_scope();
    check_error(h.store->get_batch(
                    h.get_batch_request(other_fixture.scope,
                                        first_batch.batch.batch_id,
                                        other_fixture.owner)),
                "director.batch_not_found");
    check_error(h.store->get_batch(
                    h.get_batch_request(fixture.scope,
                                        h.new_id<DirectorBatchId>(), fixture.owner)),
                "director.batch_not_found");
    h.set_world_lifecycle(fixture.scope, "frozen");
    check_error(h.store->batch(h.batch_request(
                    fixture.scope, DirectorBatchAction::resume, {session_a},
                    fixture.owner)),
                "director.lifecycle_denied");
    REQUIRE(h.store->get_batch(h.get_batch_request(
                fixture.scope, first_batch.batch.batch_id, fixture.owner))
                .has_value());
    h.set_world_lifecycle(fixture.scope, "active");

    // Four committed batch success cases preceded the frozen attempt: two pauses, one
    // step and one resume. Page through them by batch_id without gaps or duplicates.
    std::vector<DirectorBatchId> listed;
    std::optional<DirectorBatchId> after_batch;
    for (int page_index = 0; page_index < 10; ++page_index) {
        auto page = h.store->list_batches(
            h.batches_request(fixture.scope, fixture.owner, 1, after_batch));
        REQUIRE(page.has_value());
        REQUIRE(page->batches.size() == 1);
        const auto id = page->batches[0].batch_id;
        CHECK(std::find(listed.begin(), listed.end(), id) == listed.end());
        listed.push_back(id);
        after_batch = id;
        if (!page->truncated) break;
    }
    CHECK(listed.size() == 4);
    auto all = h.store->list_batches(h.batches_request(fixture.scope, fixture.owner));
    REQUIRE(all.has_value());
    CHECK(all->batches.size() == 4);
    CHECK_FALSE(all->truncated);
    auto bad_page = h.batches_request(fixture.scope, fixture.owner);
    bad_page.limit = 0;
    check_error(h.store->list_batches(bad_page), "director.invalid_page");
    bad_page = h.batches_request(fixture.scope, fixture.owner);
    bad_page.after_batch = DirectorBatchId{};
    check_error(h.store->list_batches(bad_page), "director.invalid_cursor");

    // Direct SQL tampering is rejected by the immutable guards and deferred completeness.
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_batches SET session_count = session_count",
        "director.batch_immutable");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.director_batches", "director.batch_delete_denied");
    // Items reference batches with RESTRICT, so PostgreSQL rejects the parent
    // TRUNCATE at the foreign key before the batch truncate guard fires.
    world_pg::expect_sql_error(pg->conn,
        "TRUNCATE oly_cell.director_batches", "foreign key constraint");
    world_pg::expect_sql_error(pg->conn,
        "UPDATE oly_cell.director_batch_items SET revision = revision",
        "director.batch_item_immutable");
    world_pg::expect_sql_error(pg->conn,
        "DELETE FROM oly_cell.director_batch_items", "director.batch_item_delete_denied");
    world_pg::expect_sql_error(pg->conn,
        "TRUNCATE oly_cell.director_batch_items",
        "director.batch_item_truncate_denied");
    // A resume batch with no items fails the deferred completeness check at COMMIT.
    const std::string resume_incomplete_sql =
        "BEGIN; INSERT INTO oly_cell.director_batches "
        "(tenant_id, batch_id, world_id, actor_id, action, mode, step_count, command_id, "
        " request_digest, session_count, created_at_ms) VALUES ("
        "decode('" + world_pg::hex_of(fixture.scope.tenant.bytes()) + "','hex'), "
        "decode('aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa','hex'), "
        "decode('" + world_pg::hex_of(fixture.scope.world.bytes()) + "','hex'), "
        "decode('" + world_pg::hex_of(fixture.owner.bytes()) + "','hex'), "
        "'resume', NULL, NULL, decode('bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb','hex'), "
        "decode(repeat('cc',32),'hex'), 1, 100); COMMIT;";
    world_pg::expect_sql_error(pg->conn, resume_incomplete_sql.c_str(),
                               "director.batch_incomplete");
}
