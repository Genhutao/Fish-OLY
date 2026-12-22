// Real PostgreSQL tests for the F5 persistent timeline/lineage adapter: schema gate,
// root registration, monotone advance, fork/rollback branches, sandbox discard sealing,
// immutable cutpoints with retention pins, bounded read faces, command replay across a
// restart and direct-SQL tamper rejection.
//
// OLY_PG_DSN is an explicit opt-in to a dedicated test database; without it every case
// SKIPs. Shared tables are never cleared: each case allocates a fresh random
// (tenant, world) scope, so rows retained by earlier runs never collide.
#include "support/world_pg_fixture.hpp"

#include <oly/cell/command_identity.hpp>
#include <oly/core/hash.hpp>
#include <oly/timeline/timeline.hpp>
#include <oly/timeline/timeline_store.hpp>
#include <oly/timeline_pg/postgres_timeline_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::timeline;
using namespace oly::test;
namespace cell = oly::cell;
namespace w = oly::world;
namespace tp = oly::timeline_pg;

namespace {

// ── Harness ────────────────────────────────────────────────────────────────

// One (tenant, world) timeline scope plus the authenticated actor and the deterministic
// timeline control stream every command key of that scope names.
struct TimelineScopeFixture {
    TimelineScope scope;
    PrincipalId actor;
    cell::StreamId stream;
};

std::int64_t wall_now_from(PGconn* conn) { return world_pg::wall_now(conn); }

struct TimelineHarness {
    explicit TimelineHarness(cell_pg::Fixture& fixture)
        : pg(fixture), now(wall_now_from(fixture.conn)), store(open_store(fixture.dsn)) {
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

    // The control resource is derived from the complete scope, matching the documented
    // "one timeline control resource per (tenant, world)" command-key rule.
    static cell::StreamId stream_for(const TimelineScope& scope) {
        std::array<std::byte, 32> seed{};
        std::copy(scope.tenant.bytes().begin(), scope.tenant.bytes().end(), seed.begin());
        std::copy(scope.world.bytes().begin(), scope.world.bytes().end(),
                  seed.begin() + 16);
        const ContentId digest =
            sha256(std::span<const std::byte>{seed.data(), seed.size()});
        Ulid::Bytes raw{};
        std::copy_n(digest.bytes.begin(), raw.size(), raw.begin());
        return cell::StreamId::from_bytes(raw);
    }

    TimelineScopeFixture new_fixture() {
        TimelineScopeFixture fixture;
        fixture.scope = TimelineScope{new_id<cell::TenantId>(), new_id<w::WorldId>()};
        fixture.actor = new_id<PrincipalId>();
        fixture.stream = stream_for(fixture.scope);
        return fixture;
    }

    cell::CommandIdentity identity(const TimelineScopeFixture& fixture,
                                   std::string_view action) {
        cell::CommandKey key;
        key.resource = cell::StreamKey{fixture.scope.tenant, fixture.stream};
        key.principal = fixture.actor;
        key.action = std::string{action};
        key.command = new_id<CommandId>();
        auto issued = cell::issue_identity(key, cell::UnixMillis{now - 4000},
                                           cell::UnixMillis{now + 60000}, signing);
        REQUIRE(issued);
        return *issued;
    }

    static std::shared_ptr<tp::PostgresTimelineStore> open_store(const std::string& dsn,
                                                                 int pool_size = 2) {
        tp::PostgresTimelineStoreOptions options;
        options.connection_string = dsn;
        options.connect_timeout_seconds = 10;
        options.statement_timeout_ms = 30000;
        options.lock_timeout_ms = 5000;
        options.client_query_timeout_ms = 30000;
        options.pool_size = pool_size;
        options.pool_acquire_timeout_ms = 5000;
        auto opened = tp::PostgresTimelineStore::open(std::move(options));
        REQUIRE(opened);
        return std::shared_ptr<tp::PostgresTimelineStore>(std::move(*opened));
    }

    RegisterTimelineRootRequest register_request(const TimelineScopeFixture& fixture,
                                                 SessionId session, SessionId canon) {
        RegisterTimelineRootRequest request;
        request.scope = fixture.scope;
        request.session = session;
        request.canon = canon;
        request.identity = identity(fixture, timeline_action_register_root);
        request.digest = digest_register_timeline_root(request).value();
        return request;
    }

    AdvanceTimelineRequest advance_request(const TimelineScopeFixture& fixture,
                                           SessionId session, std::uint64_t committed_seq) {
        AdvanceTimelineRequest request;
        request.scope = fixture.scope;
        request.session = session;
        request.committed_seq = committed_seq;
        request.identity = identity(fixture, timeline_action_advance);
        request.digest = digest_advance_timeline(request).value();
        return request;
    }

    ForkTimelineRequest fork_request(const TimelineScopeFixture& fixture, SessionId parent,
                                     std::uint64_t fork_offset, SessionId new_session,
                                     std::optional<SessionId> canon, bool sandbox) {
        ForkTimelineRequest request;
        request.scope = fixture.scope;
        request.parent = parent;
        request.fork_offset = fork_offset;
        request.new_session = new_session;
        request.canon = canon;
        request.sandbox = sandbox;
        request.identity = identity(fixture, timeline_action_fork);
        request.digest = digest_fork_timeline(request).value();
        return request;
    }

    DiscardTimelineRequest discard_request(const TimelineScopeFixture& fixture,
                                           SessionId branch) {
        DiscardTimelineRequest request;
        request.scope = fixture.scope;
        request.branch = branch;
        request.identity = identity(fixture, timeline_action_discard);
        request.digest = digest_discard_timeline(request).value();
        return request;
    }

    RollbackTimelineRequest rollback_request(const TimelineScopeFixture& fixture,
                                             SessionId source, std::uint64_t to_seq,
                                             SessionId new_session,
                                             std::optional<SessionId> canon) {
        RollbackTimelineRequest request;
        request.scope = fixture.scope;
        request.source = source;
        request.to_seq = to_seq;
        request.new_session = new_session;
        request.canon = canon;
        request.identity = identity(fixture, timeline_action_rollback);
        request.digest = digest_rollback_timeline(request).value();
        return request;
    }

    CreateTimelineCutpointRequest cutpoint_request(
        const TimelineScopeFixture& fixture, SessionId session, std::uint64_t cut_seq,
        SessionId canon, std::string reason) {
        CreateTimelineCutpointRequest request;
        request.scope = fixture.scope;
        request.session = session;
        request.cut_seq = cut_seq;
        request.canon = canon;
        request.schema_version = timeline_cut_digest_version;
        request.reason = std::move(reason);
        request.identity = identity(fixture, timeline_action_checkpoint);
        request.digest = digest_create_timeline_cutpoint(request).value();
        return request;
    }

    PinTimelineCutpointRequest pin_request(const TimelineScopeFixture& fixture,
                                           TimelineCutId cut, std::string reason) {
        PinTimelineCutpointRequest request;
        request.scope = fixture.scope;
        request.cut = cut;
        request.reason = std::move(reason);
        request.identity = identity(fixture, timeline_action_pin);
        request.digest = digest_pin_timeline_cutpoint(request).value();
        return request;
    }

    ReleaseTimelineCutpointRequest release_request(const TimelineScopeFixture& fixture,
                                                   TimelineCutId cut, TimelinePinId pin) {
        ReleaseTimelineCutpointRequest request;
        request.scope = fixture.scope;
        request.cut = cut;
        request.pin = pin;
        request.identity = identity(fixture, timeline_action_release);
        request.digest = digest_release_timeline_cutpoint(request).value();
        return request;
    }

    GetTimelineNodeRequest get_node_request(const TimelineScopeFixture& fixture,
                                            SessionId session) {
        GetTimelineNodeRequest request;
        request.scope = fixture.scope;
        request.session = session;
        request.reader = fixture.actor;
        return request;
    }

    ListTimelineNodesRequest list_nodes_request(const TimelineScopeFixture& fixture) {
        ListTimelineNodesRequest request;
        request.scope = fixture.scope;
        request.limit = max_timeline_node_page;
        request.reader = fixture.actor;
        return request;
    }

    TimelineChainRequest chain_request(const TimelineScopeFixture& fixture,
                                       SessionId viewer) {
        TimelineChainRequest request;
        request.scope = fixture.scope;
        request.viewer = viewer;
        request.reader = fixture.actor;
        return request;
    }

    GetTimelineCutpointRequest get_cut_request(const TimelineScopeFixture& fixture,
                                               TimelineCutId cut) {
        GetTimelineCutpointRequest request;
        request.scope = fixture.scope;
        request.cut = cut;
        request.reader = fixture.actor;
        return request;
    }

    ListTimelineCutpointsRequest list_cuts_request(const TimelineScopeFixture& fixture) {
        ListTimelineCutpointsRequest request;
        request.scope = fixture.scope;
        request.limit = max_timeline_cutpoint_page;
        request.reader = fixture.actor;
        return request;
    }

    cell_pg::Fixture& pg;
    std::int64_t now;
    cell::IdentitySigningKey signing;
    std::shared_ptr<tp::PostgresTimelineStore> store;
};

// ── Assertion helpers (never hide a failure: the label carries the error) ──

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

// For corner cases where the frozen contract names no exact code: any stable timeline.*
// refusal is accepted, a silent success never is.
template <typename T>
void require_timeline_error(const Result<T>& result, std::string_view label) {
    const std::string detail =
        result ? std::string{"unexpected success"}
               : result.error().code + " / " + result.error().message;
    INFO(std::string{label} + ": " + detail);
    REQUIRE_FALSE(result);
    CHECK(result.error().code.rfind("timeline.", 0) == 0);
}

TimelineNode register_root(TimelineHarness& harness, const TimelineScopeFixture& fixture,
                           SessionId root, SessionId canon) {
    return require_ok(harness.store->register_root(
                          harness.register_request(fixture, root, canon)),
                      "register root")
        .node;
}

} // namespace

// ── 1. Schema gate, option validation and root registration ─────────────────

TEST_CASE("F5 timeline PostgreSQL gates schema 0021 and registers a root once",
          "[integration][cell_pg][timeline]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    TimelineHarness harness{*fixture};

    // Migration 21 is the schema gate; a database without it must never be used.
    CHECK(world_pg::count_rows(fixture->conn,
        "SELECT count(*) FROM oly_cell.schema_migrations WHERE version = 21 "
        "AND candidate = '0021_timeline'") == 1);
    CHECK(world_pg::count_rows(fixture->conn,
        "SELECT count(*) FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = 'oly_cell' AND c.relname IN ('lineage_sessions',"
        "'lineage_cutpoints','lineage_cut_pins','lineage_commands')") == 4);

    // Option validation happens before any connection is opened.
    {
        tp::PostgresTimelineStoreOptions options;
        options.connection_string = fixture->dsn;
        options.pool_size = 0;
        auto opened = tp::PostgresTimelineStore::open(std::move(options));
        REQUIRE_FALSE(opened);
        CHECK(opened.error().code == "timeline.invalid_options");
    }
    {
        tp::PostgresTimelineStoreOptions options;
        options.connection_string = fixture->dsn;
        options.pool_size = 17;
        auto opened = tp::PostgresTimelineStore::open(std::move(options));
        REQUIRE_FALSE(opened);
        CHECK(opened.error().code == "timeline.invalid_options");
    }
    {
        tp::PostgresTimelineStoreOptions options;
        options.connection_string = fixture->dsn;
        options.client_query_timeout_ms = 0;
        auto opened = tp::PostgresTimelineStore::open(std::move(options));
        REQUIRE_FALSE(opened);
        CHECK(opened.error().code == "timeline.invalid_options");
    }
    {
        tp::PostgresTimelineStoreOptions options;
        options.connection_string.clear();
        auto opened = tp::PostgresTimelineStore::open(std::move(options));
        REQUIRE_FALSE(opened);
        CHECK(opened.error().code == "timeline.invalid_options");
    }
    {
        tp::PostgresTimelineStoreOptions options;
        options.connection_string = "postgresql://postgres@127.0.0.1:1/oly_continuous_test";
        options.connect_timeout_seconds = 1;
        options.pool_size = 1;
        auto opened = tp::PostgresTimelineStore::open(std::move(options));
        REQUIRE_FALSE(opened);
        CHECK(opened.error().code == "timeline.unavailable");
    }

    const TimelineScopeFixture fx = harness.new_fixture();
    const SessionId root = harness.new_id<SessionId>();
    const SessionId canon = harness.new_id<SessionId>();
    const auto request = harness.register_request(fx, root, canon);
    auto registered = require_ok(harness.store->register_root(request), "register root");
    CHECK_FALSE(registered.replayed);
    CHECK(registered.node.session == root);
    CHECK(registered.node.tenant == fx.scope.tenant);
    CHECK(registered.node.world == fx.scope.world);
    CHECK_FALSE(registered.node.parent.has_value());
    CHECK(registered.node.fork_offset == 0u);
    CHECK(registered.node.canon == canon);
    CHECK(registered.node.committed_seq == 0u);
    CHECK(registered.node.depth == 0u);
    CHECK_FALSE(registered.node.sandbox);
    CHECK_FALSE(registered.node.sealed);
    CHECK(registered.node.revision == 1u);
    CHECK(registered.node.created_at_ms > 0);
    CHECK(registered.node.updated_at_ms == registered.node.created_at_ms);
    CHECK(timeline_node_state(registered.node) == TimelineNodeState::active);

    // Same command id + same digest replays the committed row.
    auto replayed = require_ok(harness.store->register_root(request), "register replay");
    CHECK(replayed.replayed);
    CHECK(replayed.node == registered.node);

    // The same address from a different command is an explicit duplicate.
    require_error(harness.store->register_root(
                      harness.register_request(fx, root, canon)),
                  "timeline.session_exists", "duplicate root");

    // Reads see the persisted root.
    auto node = require_ok(harness.store->get_node(harness.get_node_request(fx, root)),
                           "get root");
    CHECK(node == registered.node);
    auto page = require_ok(harness.store->list_nodes(harness.list_nodes_request(fx)),
                           "list roots");
    CHECK_FALSE(page.truncated);
    REQUIRE(page.nodes.size() == 1u);
    CHECK(page.nodes.front() == registered.node);
    auto chain = require_ok(harness.store->chain(harness.chain_request(fx, root)),
                            "root chain");
    REQUIRE(chain.nodes.size() == 1u);
    CHECK(chain.nodes.front().session == root);
    CHECK(chain.viewer == root);
    CHECK(chain.tenant == fx.scope.tenant);
    CHECK(chain.world == fx.scope.world);

    // A forged identity or a stale digest never reaches storage.
    auto wrong_action = request;
    wrong_action.identity = harness.identity(fx, timeline_action_fork);
    require_error(harness.store->register_root(wrong_action), "timeline.invalid_identity",
                  "wrong action");
    auto stale_digest = request;
    stale_digest.canon = harness.new_id<SessionId>();
    require_error(harness.store->register_root(stale_digest), "timeline.identity_conflict",
                  "stale digest");
    auto other_tenant = request;
    other_tenant.scope.tenant = harness.new_id<cell::TenantId>();
    require_error(harness.store->register_root(other_tenant), "timeline.invalid_identity",
                  "wrong tenant");
    auto nil_reader = harness.get_node_request(fx, root);
    nil_reader.reader = PrincipalId{};
    require_error(harness.store->get_node(nil_reader), "timeline.invalid_reader",
                  "nil reader");
    require_error(harness.store->get_node(harness.get_node_request(
                      fx, harness.new_id<SessionId>())),
                  "timeline.session_not_found", "missing node");
}

// ── 2. Advance: monotone watermark, equal idempotency, replay ──────────────

TEST_CASE("F5 timeline PostgreSQL advances monotonically and replays the head",
          "[integration][cell_pg][timeline]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    TimelineHarness harness{*fixture};

    const TimelineScopeFixture fx = harness.new_fixture();
    const SessionId root = harness.new_id<SessionId>();
    const TimelineNode registered = register_root(harness, fx, root,
                                                  harness.new_id<SessionId>());
    CHECK(registered.committed_seq == 0u);

    const auto advance_five = harness.advance_request(fx, root, 5);
    auto advanced = require_ok(harness.store->advance(advance_five), "advance five");
    CHECK_FALSE(advanced.replayed);
    CHECK(advanced.node.session == root);
    CHECK(advanced.node.committed_seq == 5u);
    CHECK(advanced.node.revision == 2u);
    CHECK(advanced.node.updated_at_ms >= advanced.node.created_at_ms);

    // A fresh command may only advance the watermark: the current value is not a new
    // commit. Only same-command-same-digest replay is idempotent.
    require_error(harness.store->advance(harness.advance_request(fx, root, 5)),
                  "timeline.watermark_invalid", "advance equal");

    // A lower watermark is a conflict, never a rollback.
    require_error(harness.store->advance(harness.advance_request(fx, root, 4)),
                  "timeline.watermark_invalid", "advance rewind");
    auto unchanged = require_ok(harness.store->get_node(harness.get_node_request(fx, root)),
                                "node after rejected rewind");
    CHECK(unchanged.committed_seq == 5u);
    // register (1) + advance (2); the rejected equal/rewind commands leave no head change.
    CHECK(unchanged.revision == 2u);

    // Replaying the first command re-reads the current authoritative head.
    auto replay = require_ok(harness.store->advance(advance_five), "advance replay");
    CHECK(replay.replayed);
    CHECK(replay.node == unchanged);
    CHECK(replay.node.committed_seq == 5u);

    // Later advances move forward again.
    auto later = require_ok(harness.store->advance(harness.advance_request(fx, root, 9)),
                            "advance nine");
    CHECK(later.node.committed_seq == 9u);
    CHECK(later.node.revision == 3u);

    require_error(harness.store->advance(harness.advance_request(
                      fx, harness.new_id<SessionId>(), 1)),
                  "timeline.session_not_found", "advance missing session");
    auto bad_digest = harness.advance_request(fx, root, 12);
    bad_digest.committed_seq = 13;
    require_error(harness.store->advance(bad_digest), "timeline.identity_conflict",
                  "advance stale digest");
}

// ── 3. Fork: inherited canon, offset/depth bounds and replay ────────────────

TEST_CASE("F5 timeline PostgreSQL forks within committed bounds and enforces depth",
          "[integration][cell_pg][timeline]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    TimelineHarness harness{*fixture};

    const TimelineScopeFixture fx = harness.new_fixture();
    const SessionId root = harness.new_id<SessionId>();
    const SessionId canon = harness.new_id<SessionId>();
    register_root(harness, fx, root, canon);
    require_ok(harness.store->advance(harness.advance_request(fx, root, 10)),
               "advance root to ten");

    const SessionId child = harness.new_id<SessionId>();
    const auto fork_child = harness.fork_request(fx, root, 4, child, std::nullopt, false);
    auto forked = require_ok(harness.store->fork(fork_child), "fork child");
    CHECK_FALSE(forked.replayed);
    CHECK(forked.node.session == child);
    CHECK(forked.node.parent == std::optional<SessionId>{root});
    CHECK(forked.node.fork_offset == 4u);
    CHECK(forked.node.canon == canon);
    CHECK(forked.node.committed_seq == 0u);
    CHECK(forked.node.depth == 1u);
    CHECK_FALSE(forked.node.sandbox);
    CHECK(forked.node.revision == 1u);

    // Replaying the same fork command returns the same child row.
    auto fork_replay = require_ok(harness.store->fork(fork_child), "fork replay");
    CHECK(fork_replay.replayed);
    CHECK(fork_replay.node == forked.node);

    // A fork at the parent watermark is still a committed prefix.
    auto boundary = require_ok(
        harness.store->fork(harness.fork_request(fx, root, 10, harness.new_id<SessionId>(),
                                                 std::nullopt, false)),
        "fork at watermark");
    CHECK(boundary.node.fork_offset == 10u);
    CHECK(boundary.node.depth == 1u);

    // An explicit canon overrides the inherited pointer.
    const SessionId other_canon = harness.new_id<SessionId>();
    auto explicit_canon = require_ok(
        harness.store->fork(harness.fork_request(fx, root, 2, harness.new_id<SessionId>(),
                                                 other_canon, false)),
        "fork explicit canon");
    CHECK(explicit_canon.node.canon == other_canon);

    // Sandbox branches carry the marker, which the state filter maps.
    auto sandbox = require_ok(
        harness.store->fork(harness.fork_request(fx, root, 1, harness.new_id<SessionId>(),
                                                 std::nullopt, true)),
        "fork sandbox");
    CHECK(sandbox.node.sandbox);
    CHECK(timeline_node_state(sandbox.node) == TimelineNodeState::sandbox);
    auto sandbox_page = harness.list_nodes_request(fx);
    sandbox_page.state = TimelineNodeState::sandbox;
    auto sandboxes = require_ok(harness.store->list_nodes(sandbox_page), "list sandboxes");
    CHECK_FALSE(sandboxes.truncated);
    REQUIRE(sandboxes.nodes.size() == 1u);
    CHECK(sandboxes.nodes.front().session == sandbox.node.session);

    // Bounds: past the parent watermark, deeper than the depth limit, missing parent,
    // already existing branch.
    require_error(harness.store->fork(harness.fork_request(
                      fx, root, 11, harness.new_id<SessionId>(), std::nullopt, false)),
                  "timeline.fork_offset_invalid", "fork into parent future");
    require_error(harness.store->fork(harness.fork_request(
                      fx, harness.new_id<SessionId>(), 0, harness.new_id<SessionId>(),
                      std::nullopt, false)),
                  "timeline.parent_not_found", "fork missing parent");
    require_error(harness.store->fork(harness.fork_request(
                      fx, root, 0, child, std::nullopt, false)),
                  "timeline.session_exists", "fork existing branch");
    require_error(harness.store->fork(harness.fork_request(
                      fx, root, 0, root, std::nullopt, false)),
                  "timeline.invalid_fork", "fork onto itself");

    // Depth: root plus eight forks reaches the bound, the ninth hop is rejected.
    SessionId cursor = root;
    for (int hop = 1; hop <= static_cast<int>(max_timeline_depth); ++hop) {
        auto step = require_ok(harness.store->fork(harness.fork_request(
                                   fx, cursor, 0, harness.new_id<SessionId>(),
                                   std::nullopt, false)),
                               "depth fork");
        CHECK(step.node.depth == static_cast<std::uint32_t>(hop));
        CHECK(step.node.parent == std::optional<SessionId>{cursor});
        cursor = step.node.session;
    }
    auto deep_chain = require_ok(harness.store->chain(harness.chain_request(fx, cursor)),
                                 "deep chain");
    CHECK(deep_chain.nodes.size() == static_cast<std::size_t>(max_timeline_depth) + 1u);
    CHECK(deep_chain.nodes.front().depth == 0u);
    CHECK(deep_chain.nodes.back().depth == max_timeline_depth);
    CHECK(deep_chain.nodes.back().session == cursor);
    require_error(harness.store->fork(harness.fork_request(
                      fx, cursor, 0, harness.new_id<SessionId>(), std::nullopt, false)),
                  "timeline.node_deep", "fork beyond depth limit");
}

// ── 4. Discard: recursive sealing, root protection, replay ─────────────────

TEST_CASE("F5 timeline PostgreSQL discards a whole subtree and never revives it",
          "[integration][cell_pg][timeline]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    TimelineHarness harness{*fixture};

    const TimelineScopeFixture fx = harness.new_fixture();
    const SessionId root = harness.new_id<SessionId>();
    register_root(harness, fx, root, harness.new_id<SessionId>());
    require_ok(harness.store->advance(harness.advance_request(fx, root, 10)),
               "advance root");

    const SessionId child = harness.new_id<SessionId>();
    const SessionId grandchild = harness.new_id<SessionId>();
    const SessionId great = harness.new_id<SessionId>();
    const SessionId sibling = harness.new_id<SessionId>();
    require_ok(harness.store->fork(harness.fork_request(fx, root, 4, child, std::nullopt,
                                                       false)),
               "fork child");
    require_ok(harness.store->fork(harness.fork_request(fx, child, 0, grandchild,
                                                       std::nullopt, true)),
               "fork grandchild sandbox");
    require_ok(harness.store->fork(harness.fork_request(fx, grandchild, 0, great,
                                                       std::nullopt, false)),
               "fork great grandchild");
    require_ok(harness.store->fork(harness.fork_request(fx, root, 2, sibling, std::nullopt,
                                                       false)),
               "fork sibling");

    auto page = require_ok(harness.store->list_nodes(harness.list_nodes_request(fx)),
                           "list before discard");
    CHECK_FALSE(page.truncated);
    CHECK(page.nodes.size() == 5u);

    const auto discard_child = harness.discard_request(fx, child);
    auto discarded = require_ok(harness.store->discard(discard_child), "discard child");
    CHECK_FALSE(discarded.replayed);
    CHECK(discarded.sealed_nodes == 3u);

    // The branch and every descendant are sealed; the sibling and the root are not.
    for (const SessionId session : {child, grandchild, great}) {
        auto node = require_ok(harness.store->get_node(harness.get_node_request(fx, session)),
                               "sealed node");
        CHECK(node.sealed);
        CHECK(timeline_node_state(node) == TimelineNodeState::sealed);
    }
    auto root_after = require_ok(harness.store->get_node(harness.get_node_request(fx, root)),
                                 "root after discard");
    CHECK_FALSE(root_after.sealed);
    CHECK(root_after.committed_seq == 10u);
    CHECK(root_after.revision == 2u);
    auto sibling_after = require_ok(
        harness.store->get_node(harness.get_node_request(fx, sibling)), "sibling after");
    CHECK_FALSE(sibling_after.sealed);

    auto sealed_page = harness.list_nodes_request(fx);
    sealed_page.state = TimelineNodeState::sealed;
    auto sealed_nodes = require_ok(harness.store->list_nodes(sealed_page), "list sealed");
    CHECK_FALSE(sealed_nodes.truncated);
    CHECK(sealed_nodes.nodes.size() == 3u);
    auto active_page = harness.list_nodes_request(fx);
    active_page.state = TimelineNodeState::active;
    auto active_nodes = require_ok(harness.store->list_nodes(active_page), "list active");
    CHECK(active_nodes.nodes.size() == 2u);

    // Sealing is terminal: no advance and no fork from a sealed node.
    require_error(harness.store->advance(harness.advance_request(fx, child, 1)),
                  "timeline.session_sealed", "advance sealed");
    require_error(harness.store->fork(harness.fork_request(
                      fx, child, 0, harness.new_id<SessionId>(), std::nullopt, false)),
                  "timeline.session_sealed", "fork sealed parent");
    require_error(harness.store->fork(harness.fork_request(
                      fx, great, 0, harness.new_id<SessionId>(), std::nullopt, false)),
                  "timeline.session_sealed", "fork sealed grandchild");

    // A sealed branch stays readable for audit: the ancestor chain is unchanged.
    auto audit = require_ok(harness.store->chain(harness.chain_request(fx, great)),
                            "chain sealed branch");
    REQUIRE(audit.nodes.size() == 4u);
    CHECK(audit.nodes.front().session == root);
    CHECK(audit.nodes.back().session == great);
    CHECK(audit.nodes.back().sealed);
    CHECK(audit.nodes[1].session == child);
    CHECK(audit.nodes[1].sealed);

    // The root can never be discarded.
    require_error(harness.store->discard(harness.discard_request(fx, root)),
                  "timeline.root_immutable", "discard root");

    // Replaying the original command returns the recorded sealed count.
    auto replay = require_ok(harness.store->discard(discard_child), "discard replay");
    CHECK(replay.replayed);
    CHECK(replay.sealed_nodes == 3u);

    // A *new* discard command against the already sealed branch is refused.
    require_error(harness.store->discard(harness.discard_request(fx, child)),
                  "timeline.session_sealed", "discard sealed again");
    require_error(harness.store->discard(harness.discard_request(
                      fx, harness.new_id<SessionId>())),
                  "timeline.session_not_found", "discard missing branch");

    // Discarding the sibling seals exactly its own subtree.
    auto sibling_discard = require_ok(
        harness.store->discard(harness.discard_request(fx, sibling)), "discard sibling");
    CHECK(sibling_discard.sealed_nodes == 1u);
    auto after_all = require_ok(harness.store->get_node(harness.get_node_request(fx, root)),
                                "root after all discards");
    CHECK(after_all.committed_seq == 10u);
    CHECK_FALSE(after_all.sealed);
    auto remaining = require_ok(harness.store->list_nodes(harness.list_nodes_request(fx)),
                                "list after all discards");
    CHECK(remaining.nodes.size() == 5u);
}

// ── 5. Rollback: append a corrective branch without touching the source ────

TEST_CASE("F5 timeline PostgreSQL rolls back into a new branch and keeps the source",
          "[integration][cell_pg][timeline]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    TimelineHarness harness{*fixture};

    const TimelineScopeFixture fx = harness.new_fixture();
    const SessionId root = harness.new_id<SessionId>();
    const SessionId canon = harness.new_id<SessionId>();
    register_root(harness, fx, root, canon);
    require_ok(harness.store->advance(harness.advance_request(fx, root, 10)),
               "advance source");
    const TimelineNode source_before =
        require_ok(harness.store->get_node(harness.get_node_request(fx, root)),
                   "source before rollback");

    const SessionId branch = harness.new_id<SessionId>();
    const auto rollback = harness.rollback_request(fx, root, 3, branch, std::nullopt);
    auto corrected = require_ok(harness.store->rollback(rollback), "rollback");
    CHECK_FALSE(corrected.replayed);
    CHECK(corrected.node.session == branch);
    CHECK(corrected.node.parent == std::optional<SessionId>{root});
    CHECK(corrected.node.fork_offset == 3u);
    CHECK(corrected.node.depth == 1u);
    CHECK(corrected.node.canon == canon);
    CHECK(corrected.node.committed_seq == 0u);
    CHECK_FALSE(corrected.node.sandbox);

    // The source line is untouched: same watermark, same revision, same timestamps.
    const TimelineNode source_after =
        require_ok(harness.store->get_node(harness.get_node_request(fx, root)),
                   "source after rollback");
    CHECK(source_after == source_before);
    CHECK(source_after.committed_seq == 10u);
    CHECK(source_after.revision == source_before.revision);

    // The new branch sees the shared prefix and the source's full watermark.
    auto chain = require_ok(harness.store->chain(harness.chain_request(fx, branch)),
                            "rollback chain");
    REQUIRE(chain.nodes.size() == 2u);
    CHECK(chain.nodes.front().session == root);
    CHECK(chain.nodes.front().committed_seq == 10u);
    CHECK(chain.nodes.back().session == branch);
    CHECK(chain.nodes.back().fork_offset == 3u);

    // Bounds and identity checks.
    require_error(harness.store->rollback(harness.rollback_request(
                      fx, root, 11, harness.new_id<SessionId>(), std::nullopt)),
                  "timeline.fork_offset_invalid", "rollback beyond watermark");
    require_error(harness.store->rollback(harness.rollback_request(
                      fx, harness.new_id<SessionId>(), 0, harness.new_id<SessionId>(),
                      std::nullopt)),
                  "timeline.source_not_found", "rollback missing source");
    require_error(harness.store->rollback(harness.rollback_request(
                      fx, root, 0, branch, std::nullopt)),
                  "timeline.session_exists", "rollback existing branch");

    // An explicit canon is honoured on the corrective branch.
    const SessionId new_canon = harness.new_id<SessionId>();
    auto recanon = require_ok(harness.store->rollback(harness.rollback_request(
                                  fx, root, 1, harness.new_id<SessionId>(), new_canon)),
                              "rollback explicit canon");
    CHECK(recanon.node.canon == new_canon);

    // Replaying the rollback command re-reads the same branch.
    auto replay = require_ok(harness.store->rollback(rollback), "rollback replay");
    CHECK(replay.replayed);
    CHECK(replay.node == corrected.node);

    // A sealed source refuses a new corrective branch.
    require_ok(harness.store->discard(harness.discard_request(fx, branch)),
               "discard rollback branch");
    require_error(harness.store->rollback(harness.rollback_request(
                      fx, branch, 0, harness.new_id<SessionId>(), std::nullopt)),
                  "timeline.session_sealed", "rollback sealed source");

    // Restart: a fresh adapter instance reads the same persisted rows.
    auto restarted = TimelineHarness::open_store(fixture->dsn, 2);
    auto reloaded = require_ok(restarted->get_node(harness.get_node_request(fx, branch)),
                               "restart read branch");
    CHECK(reloaded.sealed);
    CHECK(reloaded.parent == std::optional<SessionId>{root});
    auto reloaded_source =
        require_ok(restarted->get_node(harness.get_node_request(fx, root)),
                   "restart read source");
    CHECK(reloaded_source == source_before);
    auto reloaded_chain = require_ok(restarted->chain(harness.chain_request(fx, recanon.node.session)),
                                     "restart read chain");
    CHECK(reloaded_chain.nodes.size() == 2u);
}

// ── 6. Cutpoints and retention pins, including two real concurrent pins ────

TEST_CASE("F5 timeline PostgreSQL freezes cutpoints and counts concurrent pins",
          "[integration][cell_pg][timeline]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    TimelineHarness harness{*fixture};

    const TimelineScopeFixture fx = harness.new_fixture();
    const SessionId root = harness.new_id<SessionId>();
    const SessionId canon = harness.new_id<SessionId>();
    register_root(harness, fx, root, canon);
    require_ok(harness.store->advance(harness.advance_request(fx, root, 6)),
               "advance for cutpoints");

    // A prefix beyond the committed watermark can never be frozen.
    require_error(harness.store->create_cutpoint(
                      harness.cutpoint_request(fx, root, 7, canon, "checkpoint")),
                  "timeline.cutpoint_not_committed", "cutpoint future prefix");
    // The canon pointer must match the session's current canon.
    require_error(harness.store->create_cutpoint(harness.cutpoint_request(
                      fx, root, 4, harness.new_id<SessionId>(), "checkpoint")),
                  "timeline.cutpoint_canon_mismatch", "cutpoint canon mismatch");
    require_error(harness.store->create_cutpoint(harness.cutpoint_request(
                      fx, harness.new_id<SessionId>(), 0, canon, "checkpoint")),
                  "timeline.session_not_found", "cutpoint missing session");

    const auto cut_request = harness.cutpoint_request(fx, root, 4, canon, "checkpoint");
    auto created = require_ok(harness.store->create_cutpoint(cut_request), "create cutpoint");
    CHECK_FALSE(created.replayed);
    CHECK(created.cutpoint.cut_id == timeline_cut_id_for(cut_request.identity.key));
    CHECK(created.cutpoint.session == root);
    CHECK(created.cutpoint.cut_seq == 4u);
    CHECK(created.cutpoint.canon == canon);
    CHECK(created.cutpoint.schema_version == timeline_cut_digest_version);
    CHECK(created.cutpoint.pin_count == 1u);
    CHECK(created.cutpoint.created_at_ms > 0);
    const auto expected_digest =
        timeline_cut_digest(fx.scope, root, 4, canon, timeline_cut_digest_version);
    REQUIRE(expected_digest);
    CHECK(created.cutpoint.digest == *expected_digest);
    const TimelineCutId cut = created.cutpoint.cut_id;

    auto cut_replay = require_ok(harness.store->create_cutpoint(cut_request), "cut replay");
    CHECK(cut_replay.replayed);
    CHECK(cut_replay.cutpoint == created.cutpoint);

    // Pin/release are one-way retention evidence; each command is idempotent.
    const auto pin_request = harness.pin_request(fx, cut, "retain");
    auto pinned = require_ok(harness.store->pin_cutpoint(pin_request), "pin cutpoint");
    CHECK_FALSE(pinned.replayed);
    CHECK(pinned.cutpoint.pin_count == 2u);
    auto pin_replay = require_ok(harness.store->pin_cutpoint(pin_request), "pin replay");
    CHECK(pin_replay.replayed);
    CHECK(pin_replay.cutpoint.pin_count == 2u);

    const TimelinePinId initial_pin = timeline_pin_id_for(cut_request.identity.key);
    const auto release = harness.release_request(fx, cut, initial_pin);
    auto released = require_ok(harness.store->release_cutpoint(release), "release pin");
    CHECK_FALSE(released.replayed);
    CHECK(released.cutpoint.pin_count == 1u);
    auto release_replay = require_ok(harness.store->release_cutpoint(release),
                                     "release replay");
    CHECK(release_replay.replayed);
    CHECK(release_replay.cutpoint.pin_count == 1u);
    require_error(harness.store->release_cutpoint(
                      harness.release_request(fx, cut, initial_pin)),
                  "timeline.pin_released", "release already released");
    require_error(harness.store->release_cutpoint(harness.release_request(
                      fx, cut, harness.new_id<TimelinePinId>())),
                  "timeline.pin_not_found", "release missing pin");
    require_error(harness.store->pin_cutpoint(harness.pin_request(
                      fx, harness.new_id<TimelineCutId>(), "retain")),
                  "timeline.cutpoint_not_found", "pin missing cutpoint");

    // Two real connections pin the same cutpoint concurrently: both inserts commit and the
    // unreleased count reflects exactly two extra pins.
    auto store_a = TimelineHarness::open_store(fixture->dsn, 1);
    auto store_b = TimelineHarness::open_store(fixture->dsn, 1);
    auto request_a = harness.pin_request(fx, cut, "concurrent-a");
    auto request_b = harness.pin_request(fx, cut, "concurrent-b");
    std::optional<Result<TimelineCutpointResult>> outcome_a;
    std::optional<Result<TimelineCutpointResult>> outcome_b;
    {
        std::barrier gate{2};
        std::thread first([&]() {
            gate.arrive_and_wait();
            outcome_a.emplace(store_a->pin_cutpoint(request_a));
        });
        std::thread second([&]() {
            gate.arrive_and_wait();
            outcome_b.emplace(store_b->pin_cutpoint(request_b));
        });
        first.join();
        second.join();
    }
    REQUIRE(outcome_a.has_value());
    REQUIRE(outcome_b.has_value());
    REQUIRE(static_cast<bool>(*outcome_a));
    REQUIRE(static_cast<bool>(*outcome_b));
    CHECK_FALSE((*outcome_a)->replayed);
    CHECK_FALSE((*outcome_b)->replayed);
    auto after_race = require_ok(harness.store->get_cutpoint(harness.get_cut_request(fx, cut)),
                                 "cutpoint after concurrent pins");
    CHECK(after_race.pin_count == 3u);

    // Multiple cutpoints on the same session: newest cut_seq first, keyset cursor bounded.
    for (const std::uint64_t seq : {std::uint64_t{1}, std::uint64_t{2}}) {
        require_ok(harness.store->create_cutpoint(
                       harness.cutpoint_request(fx, root, seq, canon, "checkpoint")),
                   "extra cutpoint");
    }
    auto cuts_page = harness.list_cuts_request(fx);
    cuts_page.limit = 2;
    auto first_page = require_ok(harness.store->list_cutpoints(cuts_page), "cutpoint page");
    CHECK(first_page.truncated);
    REQUIRE(first_page.cutpoints.size() == 2u);
    CHECK(first_page.cutpoints[0].cut_seq == 4u);
    CHECK(first_page.cutpoints[1].cut_seq == 2u);
    cuts_page.after_cut = first_page.cutpoints.back().cut_id;
    auto second_page = require_ok(harness.store->list_cutpoints(cuts_page),
                                  "cutpoint page 2");
    CHECK_FALSE(second_page.truncated);
    REQUIRE(second_page.cutpoints.size() == 1u);
    CHECK(second_page.cutpoints.front().cut_seq == 1u);
    cuts_page.after_cut = harness.new_id<TimelineCutId>();
    require_error(harness.store->list_cutpoints(cuts_page), "timeline.invalid_cursor",
                  "unknown cutpoint cursor");
    auto session_filter = harness.list_cuts_request(fx);
    session_filter.session = harness.new_id<SessionId>();
    auto empty_cuts = require_ok(harness.store->list_cutpoints(session_filter),
                                 "cutpoints of unknown session");
    CHECK(empty_cuts.cutpoints.empty());
    CHECK_FALSE(empty_cuts.truncated);
    auto bad_limit = harness.list_cuts_request(fx);
    bad_limit.limit = 0;
    require_error(harness.store->list_cutpoints(bad_limit), "timeline.invalid_page",
                  "invalid cutpoint page limit");

    // A cutpoint is immutable evidence; a second command cannot recreate a different one.
    auto get_cut = require_ok(harness.store->get_cutpoint(harness.get_cut_request(fx, cut)),
                              "get cutpoint");
    CHECK(get_cut == after_race);
    require_error(harness.store->get_cutpoint(harness.get_cut_request(
                      fx, harness.new_id<TimelineCutId>())),
                  "timeline.cutpoint_not_found", "missing cutpoint");
}

// ── 7. Replay across a restart, identity conflicts, tamper rejection ───────

TEST_CASE("F5 timeline PostgreSQL replays across restart and rejects direct SQL tampering",
          "[integration][cell_pg][timeline]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    TimelineHarness harness{*fixture};

    const TimelineScopeFixture fx = harness.new_fixture();
    const SessionId root = harness.new_id<SessionId>();
    const SessionId canon = harness.new_id<SessionId>();
    const auto root_command = harness.register_request(fx, root, canon);
    auto registered = require_ok(harness.store->register_root(root_command), "register root");
    const auto advance = harness.advance_request(fx, root, 5);
    auto advanced = require_ok(harness.store->advance(advance), "advance root");
    const SessionId branch = harness.new_id<SessionId>();
    const auto fork = harness.fork_request(fx, root, 2, branch, std::nullopt, false);
    auto forked = require_ok(harness.store->fork(fork), "fork branch");
    const auto checkpoint = harness.cutpoint_request(fx, root, 5, canon, "restart");
    auto cutpoint = require_ok(harness.store->create_cutpoint(checkpoint), "create cutpoint");
    const auto pin = harness.pin_request(fx, cutpoint.cutpoint.cut_id, "restart");
    auto pinned = require_ok(harness.store->pin_cutpoint(pin), "pin cutpoint");
    const auto release =
        harness.release_request(fx, cutpoint.cutpoint.cut_id,
                                timeline_pin_id_for(checkpoint.identity.key));
    auto released = require_ok(harness.store->release_cutpoint(release), "release pin");

    // A fresh adapter (restart) replays every recorded command from its receipt and
    // re-reads the current authoritative row, never a stale caller-supplied snapshot.
    auto restarted = TimelineHarness::open_store(fixture->dsn, 3);
    auto replay_register = require_ok(restarted->register_root(root_command),
                                      "replay register after restart");
    CHECK(replay_register.replayed);
    CHECK(replay_register.node.committed_seq == advanced.node.committed_seq);
    CHECK(replay_register.node.session == root);
    auto replay_advance = require_ok(restarted->advance(advance), "replay advance");
    CHECK(replay_advance.replayed);
    CHECK(replay_advance.node == advanced.node);
    auto replay_fork = require_ok(restarted->fork(fork), "replay fork");
    CHECK(replay_fork.replayed);
    CHECK(replay_fork.node == forked.node);
    auto replay_cut = require_ok(restarted->create_cutpoint(checkpoint), "replay cutpoint");
    CHECK(replay_cut.replayed);
    CHECK(replay_cut.cutpoint == released.cutpoint);
    auto replay_pin = require_ok(restarted->pin_cutpoint(pin), "replay pin");
    CHECK(replay_pin.replayed);
    CHECK(replay_pin.cutpoint == released.cutpoint);
    auto replay_release = require_ok(restarted->release_cutpoint(release),
                                     "replay release");
    CHECK(replay_release.replayed);
    CHECK(replay_release.cutpoint == released.cutpoint);

    // Same command id with a different digest is an identity conflict, never a replay.
    const TimelineScopeFixture other = harness.new_fixture();
    const SessionId other_root = harness.new_id<SessionId>();
    auto first = harness.register_request(other, other_root, harness.new_id<SessionId>());
    require_ok(harness.store->register_root(first), "register other root");
    auto conflicting = harness.register_request(other, harness.new_id<SessionId>(),
                                                harness.new_id<SessionId>());
    conflicting.identity.key.command = first.identity.key.command;
    conflicting.digest = digest_register_timeline_root(conflicting).value();
    CHECK_FALSE(conflicting.digest == first.digest);
    require_error(harness.store->register_root(conflicting), "timeline.identity_conflict",
                  "same command different digest");

    // A receipt whose authoritative row is gone reports replay_unavailable instead of
    // inventing an answer. lineage_commands has no INSERT guard, so the fixture can seed
    // exactly that edge case.
    const TimelineScopeFixture ghost_scope = harness.new_fixture();
    auto ghost = harness.register_request(ghost_scope, harness.new_id<SessionId>(),
                                          harness.new_id<SessionId>());
    const SessionId ghost_result = harness.new_id<SessionId>();
    {
        world_pg::Args args;
        args.id(ghost_scope.scope.tenant);
        args.id(ghost.identity.key.command);
        args.add(std::string{timeline_action_register_root});
        args.add("\\x" + world_pg::hex_of(std::span<const std::byte>{
                            ghost.digest.hash.bytes.data(),
                            ghost.digest.hash.bytes.size()}));
        args.add(std::string{"session"});
        args.id(ghost_result);
        args.integer(harness.now);
        cell_pg::sql(fixture->conn,
            "INSERT INTO oly_cell.lineage_commands (tenant_id, command_id, action, "
            "request_digest, result_kind, result_id, created_at_ms) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7)", args);
    }
    require_error(harness.store->register_root(ghost), "timeline.replay_unavailable",
                  "receipt without authority row");

    // ── Direct SQL tampering is rejected by the schema triggers ────────────
    const SessionId sealed_branch = harness.new_id<SessionId>();
    require_ok(harness.store->fork(harness.fork_request(fx, root, 1, sealed_branch,
                                                       std::nullopt, false)),
               "fork branch to seal");
    require_ok(harness.store->discard(harness.discard_request(fx, sealed_branch)),
               "seal branch for tamper checks");

    const auto node_args = [&](SessionId session) {
        world_pg::Args args;
        args.id(fx.scope.tenant);
        args.id(fx.scope.world);
        args.id(session);
        return args;
    };

    {
        auto args = node_args(branch);
        args.id(harness.new_id<SessionId>());
        world_pg::expect_sql_error(fixture->conn,
            "UPDATE oly_cell.lineage_sessions SET parent_session_id = $4, "
            "revision = revision + 1 WHERE tenant_id = $1 AND world_id = $2 "
            "AND session_id = $3", args, "timeline.node_immutable");
    }
    {
        auto args = node_args(sealed_branch);
        world_pg::expect_sql_error(fixture->conn,
            "UPDATE oly_cell.lineage_sessions SET sealed_at_ms = NULL, "
            "revision = revision + 1 WHERE tenant_id = $1 AND world_id = $2 "
            "AND session_id = $3", args, "timeline.node_seal_invalid");
    }
    {
        auto args = node_args(sealed_branch);
        world_pg::expect_sql_error(fixture->conn,
            "UPDATE oly_cell.lineage_sessions SET committed_seq = committed_seq + 1, "
            "revision = revision + 1 WHERE tenant_id = $1 AND world_id = $2 "
            "AND session_id = $3", args, "timeline.node_sealed");
    }
    {
        auto args = node_args(root);
        world_pg::expect_sql_error(fixture->conn,
            "UPDATE oly_cell.lineage_sessions SET committed_seq = committed_seq - 1, "
            "revision = revision + 1 WHERE tenant_id = $1 AND world_id = $2 "
            "AND session_id = $3 AND committed_seq > 0", args,
            "timeline.node_watermark_invalid");
    }
    {
        auto args = node_args(branch);
        world_pg::expect_sql_error(fixture->conn,
            "UPDATE oly_cell.lineage_sessions SET revision = revision + 5 "
            "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3", args,
            "timeline.node_revision_invalid");
    }
    {
        auto args = node_args(branch);
        world_pg::expect_sql_error(fixture->conn,
            "DELETE FROM oly_cell.lineage_sessions WHERE tenant_id = $1 AND world_id = $2 "
            "AND session_id = $3", args, "timeline.node_delete_denied");
    }
    {
        world_pg::Args args;
        args.id(cutpoint.cutpoint.cut_id);
        world_pg::expect_sql_error(fixture->conn,
            "UPDATE oly_cell.lineage_cutpoints SET cut_seq = 0 WHERE cut_id = $1", args,
            "timeline.cutpoint_immutable");
    }
    {
        world_pg::Args args;
        args.id(cutpoint.cutpoint.cut_id);
        world_pg::expect_sql_error(fixture->conn,
            "DELETE FROM oly_cell.lineage_cutpoints WHERE cut_id = $1", args,
            "timeline.cutpoint_immutable");
    }
    {
        world_pg::Args args;
        args.id(timeline_pin_id_for(checkpoint.identity.key));
        world_pg::expect_sql_error(fixture->conn,
            "DELETE FROM oly_cell.lineage_cut_pins WHERE pin_id = $1", args,
            "timeline.pin_immutable");
    }
    {
        world_pg::Args args;
        args.id(timeline_pin_id_for(checkpoint.identity.key));
        world_pg::expect_sql_error(fixture->conn,
            "UPDATE oly_cell.lineage_cut_pins SET released_at_ms = NULL WHERE pin_id = $1",
            args, "timeline.pin_released");
    }
    {
        world_pg::Args args;
        args.id(timeline_pin_id_for(checkpoint.identity.key));
        world_pg::expect_sql_error(fixture->conn,
            "UPDATE oly_cell.lineage_cut_pins SET created_at_ms = created_at_ms + 1 "
            "WHERE pin_id = $1", args, "timeline.pin_immutable");
    }
    {
        world_pg::Args args;
        args.id(fx.scope.tenant);
        args.id(root_command.identity.key.command);
        world_pg::expect_sql_error(fixture->conn,
            "UPDATE oly_cell.lineage_commands SET action = 'tampered' "
            "WHERE tenant_id = $1 AND command_id = $2", args, "timeline.command_immutable");
    }
    {
        world_pg::Args args;
        args.id(fx.scope.tenant);
        args.id(root_command.identity.key.command);
        world_pg::expect_sql_error(fixture->conn,
            "DELETE FROM oly_cell.lineage_commands WHERE tenant_id = $1 AND command_id = $2",
            args, "timeline.command_immutable");
    }
    // A branch can never be forked into the parent's future, even by direct SQL.
    {
        world_pg::Args args;
        args.id(fx.scope.tenant);
        args.id(fx.scope.world);
        args.id(harness.new_id<SessionId>());
        args.id(root);
        args.integer(static_cast<std::int64_t>(advanced.node.committed_seq) + 1);
        args.id(canon);
        args.integer(harness.now);
        args.integer(harness.now);
        world_pg::expect_sql_error(fixture->conn,
            "INSERT INTO oly_cell.lineage_sessions (tenant_id, world_id, session_id, "
            "parent_session_id, fork_offset, canon_session_id, committed_seq, depth, "
            "sandbox, revision, created_at_ms, updated_at_ms) "
            "VALUES ($1,$2,$3,$4,$5,$6,0,1,false,1,$7,$8)", args,
            "timeline.node_parent_invalid");
    }
    // Truncate bypasses row triggers, so a statement-level guard covers every table.
    world_pg::expect_sql_error(fixture->conn,
        "TRUNCATE oly_cell.lineage_sessions CASCADE", "timeline.truncate_denied");
    world_pg::expect_sql_error(fixture->conn,
        "TRUNCATE oly_cell.lineage_cutpoints CASCADE", "timeline.truncate_denied");
    world_pg::expect_sql_error(fixture->conn,
        "TRUNCATE oly_cell.lineage_cut_pins", "timeline.truncate_denied");
    world_pg::expect_sql_error(fixture->conn,
        "TRUNCATE oly_cell.lineage_commands", "timeline.truncate_denied");
}

// ── 8. Bounded read faces: node pages, state filters, keyset and chain ─────

TEST_CASE("F5 timeline PostgreSQL bounds node pages and builds ancestor chains",
          "[integration][cell_pg][timeline]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    TimelineHarness harness{*fixture};

    const TimelineScopeFixture fx = harness.new_fixture();
    const SessionId root = harness.new_id<SessionId>();
    register_root(harness, fx, root, harness.new_id<SessionId>());
    require_ok(harness.store->advance(harness.advance_request(fx, root, 7)),
               "advance root");
    std::vector<SessionId> children;
    for (int index = 0; index < 5; ++index) {
        const SessionId child = harness.new_id<SessionId>();
        children.push_back(child);
        require_ok(harness.store->fork(harness.fork_request(fx, root, 0, child,
                                                           std::nullopt, false)),
                   "fork child");
    }
    auto sandbox = require_ok(
        harness.store->fork(harness.fork_request(fx, root, 0, harness.new_id<SessionId>(),
                                                 std::nullopt, true)),
        "fork sandbox child");

    // Page bounded to 1..256 with limit+1 truncation detection and a single-column keyset.
    auto first_page = harness.list_nodes_request(fx);
    first_page.limit = 2;
    auto page_one = require_ok(harness.store->list_nodes(first_page), "node page one");
    CHECK(page_one.truncated);
    REQUIRE(page_one.nodes.size() == 2u);
    CHECK(page_one.nodes[0].session < page_one.nodes[1].session);
    first_page.after_session = page_one.nodes.back().session;
    auto page_two = require_ok(harness.store->list_nodes(first_page), "node page two");
    CHECK(page_two.truncated);
    REQUIRE(page_two.nodes.size() == 2u);
    CHECK(page_two.nodes.front().session > page_one.nodes.back().session);
    first_page.after_session = page_two.nodes.back().session;
    auto page_three = require_ok(harness.store->list_nodes(first_page), "node page three");
    CHECK(page_three.truncated);
    REQUIRE(page_three.nodes.size() == 2u);
    first_page.after_session = page_three.nodes.back().session;
    auto page_four = require_ok(harness.store->list_nodes(first_page), "node page four");
    CHECK_FALSE(page_four.truncated);
    REQUIRE(page_four.nodes.size() == 1u);
    CHECK(page_four.nodes.back().session == sandbox.node.session);

    // Parent and state filters compose with the scope.
    auto children_page = harness.list_nodes_request(fx);
    children_page.parent = root;
    auto root_children = require_ok(harness.store->list_nodes(children_page),
                                    "children of root");
    CHECK_FALSE(root_children.truncated);
    CHECK(root_children.nodes.size() == 6u);
    children_page.state = TimelineNodeState::sandbox;
    auto sandbox_children = require_ok(harness.store->list_nodes(children_page),
                                       "sandbox children");
    CHECK(sandbox_children.nodes.size() == 1u);
    CHECK(sandbox_children.nodes.front().session == sandbox.node.session);
    auto active_page = harness.list_nodes_request(fx);
    active_page.state = TimelineNodeState::active;
    auto active_nodes = require_ok(harness.store->list_nodes(active_page), "active nodes");
    CHECK(active_nodes.nodes.size() == 6u);

    // Page limits, cursors and readers are validated before any query runs.
    auto too_large = harness.list_nodes_request(fx);
    too_large.limit = max_timeline_node_page + 1;
    require_error(harness.store->list_nodes(too_large), "timeline.invalid_page",
                  "node page too large");
    auto zero_limit = harness.list_nodes_request(fx);
    zero_limit.limit = 0;
    require_error(harness.store->list_nodes(zero_limit), "timeline.invalid_page",
                  "node page zero");
    auto nil_cursor = harness.list_nodes_request(fx);
    nil_cursor.after_session = SessionId{};
    require_error(harness.store->list_nodes(nil_cursor), "timeline.invalid_cursor",
                  "nil node cursor");
    auto nil_parent = harness.list_nodes_request(fx);
    nil_parent.parent = SessionId{};
    require_error(harness.store->list_nodes(nil_parent), "timeline.invalid_filter",
                  "nil parent filter");
    auto nil_reader = harness.list_nodes_request(fx);
    nil_reader.reader = PrincipalId{};
    require_error(harness.store->list_nodes(nil_reader), "timeline.invalid_reader",
                  "nil node reader");
    auto empty_scope = harness.list_nodes_request(fx);
    empty_scope.scope.tenant = cell::TenantId{};
    require_error(harness.store->list_nodes(empty_scope), "timeline.invalid_scope",
                  "nil scope");

    // A nine-node ancestor chain is bounded, ordered root -> leaf and depth-consistent.
    SessionId cursor = root;
    for (int hop = 1; hop <= static_cast<int>(max_timeline_depth); ++hop) {
        auto step = require_ok(harness.store->fork(harness.fork_request(
                                   fx, cursor, 0, harness.new_id<SessionId>(),
                                   std::nullopt, false)),
                               "chain hop");
        cursor = step.node.session;
    }
    auto deepest = require_ok(harness.store->chain(harness.chain_request(fx, cursor)),
                              "deepest chain");
    REQUIRE(deepest.nodes.size() == static_cast<std::size_t>(max_timeline_depth) + 1u);
    for (std::size_t index = 0; index < deepest.nodes.size(); ++index) {
        CHECK(deepest.nodes[index].depth == static_cast<std::uint32_t>(index));
        if (index > 0) {
            CHECK(deepest.nodes[index].parent ==
                  std::optional<SessionId>{deepest.nodes[index - 1].session});
        }
    }
    auto mid = require_ok(harness.store->chain(harness.chain_request(
                              fx, deepest.nodes[3].session)),
                          "middle chain");
    CHECK(mid.nodes.size() == 4u);
    CHECK(mid.viewer == deepest.nodes[3].session);
    CHECK(mid.nodes.back().session == deepest.nodes[3].session);

    auto nil_viewer = harness.chain_request(fx, SessionId{});
    require_error(harness.store->chain(nil_viewer), "timeline.invalid_session",
                  "nil chain viewer");
    auto nil_chain_reader = harness.chain_request(fx, root);
    nil_chain_reader.reader = PrincipalId{};
    require_error(harness.store->chain(nil_chain_reader), "timeline.invalid_reader",
                  "nil chain reader");
    require_error(harness.store->chain(harness.chain_request(
                      fx, harness.new_id<SessionId>())),
                  "timeline.session_not_found", "missing chain viewer");

    // A cross-scope viewer never leaks another (tenant, world) timeline.
    const TimelineScopeFixture stranger = harness.new_fixture();
    require_error(harness.store->chain(harness.chain_request(stranger, root)),
                  "timeline.session_not_found", "cross-scope chain");
    require_error(harness.store->get_node(harness.get_node_request(stranger, root)),
                  "timeline.session_not_found", "cross-scope node");
    auto scope_filter = harness.list_nodes_request(fx);
    scope_filter.scope.tenant = stranger.scope.tenant;
    auto empty_page = require_ok(harness.store->list_nodes(scope_filter),
                                 "empty foreign scope");
    CHECK(empty_page.nodes.empty());
    CHECK_FALSE(empty_page.truncated);
}

TEST_CASE("F5 timeline PostgreSQL expires retained cutpoints and reclaims due pins",
          "[integration][cell_pg][timeline]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    TimelineHarness harness{*fixture};

    const TimelineScopeFixture fx = harness.new_fixture();
    const SessionId root = harness.new_id<SessionId>();
    const SessionId canon = harness.new_id<SessionId>();
    register_root(harness, fx, root, canon);
    require_ok(harness.store->advance(harness.advance_request(fx, root, 4)),
               "advance for retention");

    // Invalid retention windows are rejected by the domain before storage.
    auto bad_create = harness.cutpoint_request(fx, root, 1, canon, "short");
    bad_create.retention_ms = 99;
    bad_create.digest = digest_create_timeline_cutpoint(bad_create).value();
    require_error(harness.store->create_cutpoint(bad_create), "timeline.invalid_retention",
                  "cutpoint retention below minimum");
    auto too_long = harness.cutpoint_request(fx, root, 1, canon, "forever");
    too_long.retention_ms = max_timeline_retention_ms + 1;
    too_long.digest = digest_create_timeline_cutpoint(too_long).value();
    require_error(harness.store->create_cutpoint(too_long), "timeline.invalid_retention",
                  "cutpoint retention above maximum");

    // Cutpoint A: 200 ms retention; its creation pin shares that expiry.
    auto create_a = harness.cutpoint_request(fx, root, 1, canon, "short-a");
    create_a.retention_ms = 200;
    create_a.digest = digest_create_timeline_cutpoint(create_a).value();
    auto cut_a = require_ok(harness.store->create_cutpoint(create_a), "create retained A");
    CHECK(cut_a.cutpoint.retention_ms == 200u);
    REQUIRE(cut_a.cutpoint.expires_at_ms.has_value());
    CHECK(*cut_a.cutpoint.expires_at_ms ==
          cut_a.cutpoint.created_at_ms + 200);
    CHECK(cut_a.cutpoint.pin_count == 1u);
    CHECK(cut_a.cutpoint.state == TimelineCutpointState::pinned);

    // Cutpoint B: 200 ms retention plus an explicit 400 ms pin protects it later.
    auto create_b = harness.cutpoint_request(fx, root, 2, canon, "short-b");
    create_b.retention_ms = 200;
    create_b.digest = digest_create_timeline_cutpoint(create_b).value();
    auto cut_b = require_ok(harness.store->create_cutpoint(create_b), "create retained B");
    auto pin_b = harness.pin_request(fx, cut_b.cutpoint.cut_id, "extend");
    pin_b.retention_ms = 400;
    pin_b.digest = digest_pin_timeline_cutpoint(pin_b).value();
    auto pinned_b = require_ok(harness.store->pin_cutpoint(pin_b), "pin B with retention");
    CHECK(pinned_b.cutpoint.pin_count == 2u);
    CHECK(pinned_b.cutpoint.state == TimelineCutpointState::pinned);
    const TimelinePinId extra_pin = timeline_pin_id_for(pin_b.identity.key);
    const TimelinePinId pin_a = timeline_pin_id_for(create_a.identity.key);
    const TimelinePinId pin_b_initial = timeline_pin_id_for(create_b.identity.key);

    auto bad_pin = harness.pin_request(fx, cut_b.cutpoint.cut_id, "bad");
    bad_pin.retention_ms = 50;
    bad_pin.digest = digest_pin_timeline_cutpoint(bad_pin).value();
    require_error(harness.store->pin_cutpoint(bad_pin), "timeline.invalid_retention",
                  "pin retention below minimum");

    auto make_reap = [&](std::uint32_t limit) {
        ReapTimelineCutpointsRequest request;
        request.scope = fx.scope;
        request.limit = limit;
        request.identity = harness.identity(fx, timeline_action_reap);
        request.digest = digest_reap_timeline_cutpoints(request).value();
        return request;
    };
    auto bad_reap = make_reap(0);
    require_error(harness.store->reap_cutpoints(bad_reap), "timeline.invalid_page",
                  "reap limit zero");
    auto huge_reap = make_reap(max_timeline_reap_limit + 1);
    require_error(harness.store->reap_cutpoints(huge_reap), "timeline.invalid_page",
                  "reap limit above maximum");

    // Wait until the 200 ms windows elapsed while B's 400 ms pin is still active.
    std::this_thread::sleep_for(std::chrono::milliseconds(320));

    auto got_a = require_ok(harness.store->get_cutpoint(
                                harness.get_cut_request(fx, cut_a.cutpoint.cut_id)),
                            "get expired A");
    CHECK(got_a.pin_count == 0u);
    CHECK(got_a.state == TimelineCutpointState::expired);
    auto got_b = require_ok(harness.store->get_cutpoint(
                                harness.get_cut_request(fx, cut_b.cutpoint.cut_id)),
                            "get pinned B");
    CHECK(got_b.pin_count == 1u);
    CHECK(got_b.state == TimelineCutpointState::pinned);

    // Ordinary listings hide expired A; explicit audit listings return both with state.
    auto visible_page = require_ok(
        harness.store->list_cutpoints(harness.list_cuts_request(fx)), "default list");
    REQUIRE(visible_page.cutpoints.size() == 1u);
    CHECK(visible_page.cutpoints.front().cut_id == cut_b.cutpoint.cut_id);
    CHECK(visible_page.cutpoints.front().state == TimelineCutpointState::pinned);
    auto audit_request = harness.list_cuts_request(fx);
    audit_request.include_expired = true;
    auto audit_page = require_ok(harness.store->list_cutpoints(audit_request),
                                 "audit list");
    REQUIRE(audit_page.cutpoints.size() == 2u);
    CHECK(audit_page.cutpoints[0].cut_id == cut_b.cutpoint.cut_id);
    CHECK(audit_page.cutpoints[1].cut_id == cut_a.cutpoint.cut_id);
    CHECK(audit_page.cutpoints[1].state == TimelineCutpointState::expired);

    // An expired cutpoint cannot be revived by a new pin.
    require_error(harness.store->pin_cutpoint(
                      harness.pin_request(fx, cut_a.cutpoint.cut_id, "revive")),
                  "timeline.cutpoint_expired", "pin expired cutpoint");

    // Bounded reap releases the two due (expired) pins; A stays expired, B stays pinned.
    auto reap_request = make_reap(8);
    auto reaped = require_ok(harness.store->reap_cutpoints(reap_request), "reap due pins");
    CHECK_FALSE(reaped.replayed);
    CHECK(reaped.released_pins == 2u);
    CHECK(reaped.expired_cutpoints == 1u);
    auto reaped_replay = require_ok(harness.store->reap_cutpoints(reap_request),
                                    "reap replay");
    CHECK(reaped_replay.replayed);
    CHECK(reaped_replay.released_pins == 2u);
    CHECK(reaped_replay.expired_cutpoints == 1u);
    auto reaped_again = require_ok(harness.store->reap_cutpoints(make_reap(8)),
                                   "reap again");
    CHECK_FALSE(reaped_again.replayed);
    CHECK(reaped_again.released_pins == 0u);
    CHECK(reaped_again.expired_cutpoints == 1u);

    // Rows remain intact: two cutpoints, three pins, two released.
    world_pg::Args scope_args;
    scope_args.id(fx.scope.tenant);
    scope_args.id(fx.scope.world);
    CHECK(world_pg::count_rows(fixture->conn,
                               "SELECT count(*) FROM oly_cell.lineage_cutpoints "
                               "WHERE tenant_id = $1 AND world_id = $2",
                               scope_args) == 2);
    CHECK(world_pg::count_rows(fixture->conn,
                               "SELECT count(*) FROM oly_cell.lineage_cut_pins "
                               "WHERE tenant_id = $1 AND world_id = $2",
                               scope_args) == 3);
    CHECK(world_pg::count_rows(fixture->conn,
                               "SELECT count(*) FROM oly_cell.lineage_cut_pins "
                               "WHERE tenant_id = $1 AND world_id = $2 "
                               "AND released_at_ms IS NOT NULL",
                               scope_args) == 2);

    // Retention columns are immutable identity evidence.
    {
        world_pg::Args args;
        args.id(cut_a.cutpoint.cut_id);
        world_pg::expect_sql_error(fixture->conn,
            "UPDATE oly_cell.lineage_cutpoints SET retention_ms = 0 WHERE cut_id = $1",
            args, "timeline.cutpoint_immutable");
    }
    {
        world_pg::Args args;
        args.id(extra_pin);
        world_pg::expect_sql_error(fixture->conn,
            "UPDATE oly_cell.lineage_cut_pins SET expires_at_ms = NULL WHERE pin_id = $1",
            args, "timeline.pin_immutable");
    }

    // Once the explicit pin window elapses too, B becomes expired and the next reap
    // releases its last unreleased pin without deleting either cutpoint.
    std::this_thread::sleep_for(std::chrono::milliseconds(320));
    auto got_b_expired = require_ok(harness.store->get_cutpoint(
                                        harness.get_cut_request(fx, cut_b.cutpoint.cut_id)),
                                    "get expired B");
    CHECK(got_b_expired.pin_count == 0u);
    CHECK(got_b_expired.state == TimelineCutpointState::expired);
    auto final_reap = require_ok(harness.store->reap_cutpoints(make_reap(8)),
                                 "final reap");
    CHECK(final_reap.released_pins == 1u);
    CHECK(final_reap.expired_cutpoints == 2u);
    CHECK(world_pg::count_rows(fixture->conn,
                               "SELECT count(*) FROM oly_cell.lineage_cutpoints "
                               "WHERE tenant_id = $1 AND world_id = $2",
                               scope_args) == 2);
    CHECK(world_pg::count_rows(fixture->conn,
                               "SELECT count(*) FROM oly_cell.lineage_cut_pins "
                               "WHERE tenant_id = $1 AND world_id = $2 "
                               "AND released_at_ms IS NOT NULL",
                               scope_args) == 3);
    // Neither pin_id was ever deleted.
    (void)pin_a;
    (void)pin_b_initial;
}
