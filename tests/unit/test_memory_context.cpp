// RMContext immutable pinned recall context tests:
// - pure domain key derivation and option validation
// - in-memory store replay with pinned revision content and current forget/expiry/delete/share redaction
// - real PostgreSQL ledger shared by independent PostgresMemoryStore instances
//   (including pool_size=1 materialization without self-deadlock, concurrent pinning
//   convergence, cross-owner capability revocation override, SQL immutability/GC
//   trigger guards and expired-only garbage collection).
#include "support/world_pg_fixture.hpp"

#include <oly/memory/memory_context.hpp>
#include <oly/memory/scoped_memory_store.hpp>
#include <oly/memory_pg/postgres_memory_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace oly;
namespace mem = oly::memory;
namespace mp = oly::memory_pg;
namespace world_pg = oly::test::world_pg;
namespace cell_pg = oly::test::cell_pg;

namespace {

std::atomic<std::uint64_t> g_seq{0x100000};

template <typename Id>
Id next_test_id() {
    Ulid::Bytes b{};
    const auto n = ++g_seq;
    for (int i = 0; i < 8; ++i) {
        b[8 + i] = static_cast<std::byte>((n >> (i * 8)) & 0xffu);
    }
    b[0] = std::byte{0x01};
    return Id::from_bytes(b);
}

cell::CommandIdentity make_identity(const mem::MemoryScope& scope, const char* action,
                                    const CommandId& command) {
    cell::CommandIdentity id;
    id.format = cell::command_identity_version;
    id.key.resource = cell::StreamKey{scope.tenant, cell::StreamId::from_bytes(scope.session.bytes())};
    id.key.principal = scope.owner;
    id.key.action = action;
    id.key.command = command;
    id.issuer_generation = cell::Generation{1};
    id.issued_at = cell::UnixMillis{1700000000000};
    id.admission_until = cell::UnixMillis{1700000060000};
    id.authentication.bytes.fill(std::byte{0x3c});
    return id;
}

cell::CommandIdentity share_identity(cell::TenantId tenant, world::WorldId world,
                                     PrincipalId grantor, const char* action,
                                     const CommandId& command) {
    const mem::MemoryScope scope{tenant, world, grantor, grantor,
                                 mem::memory_share_control_session(tenant, world, grantor)};
    return make_identity(scope, action, command);
}

void put_doc(mem::ScopedMemoryStore& store, const mem::MemoryScope& scope,
             const MemoryId& memory, std::string content) {
    mem::MemoryPutRevisionRequest req;
    req.scope = scope;
    req.memory = memory;
    req.expected_revision = 0;
    req.input.content = std::move(content);
    req.input.kind = mem::MemoryKind::fact;
    req.input.source_seq = 1;
    req.input.observed_at_ms = 1000;
    req.input.importance = 0.8;
    req.input.confidence = 1.0;
    const auto cmd = next_test_id<CommandId>();
    req.identity = make_identity(scope, mem::memory_revision_put_action, cmd);
    req.digest = mem::digest_memory_put_revision(req).value();
    auto res = store.put_revision(req);
    INFO("put doc error: " << (res ? "" : res.error().code + " " + res.error().message));
    REQUIRE(res.has_value());
}

void review_doc(mem::ScopedMemoryStore& store, const mem::MemoryScope& scope,
                const MemoryId& memory, mem::MemoryOverlayOp op,
                std::uint64_t overlay_rev, std::string content) {
    mem::MemoryReviewRequest req;
    req.scope = scope;
    req.memory = memory;
    req.expected_candidate_revision = 1;
    req.expected_overlay_revision = overlay_rev;
    req.op = op;
    req.content = std::move(content);
    req.importance = 0.0;
    req.identity = make_identity(scope, mem::memory_review_action,
                                 next_test_id<CommandId>());
    req.digest = mem::digest_memory_review(req).value();
    auto res = store.review(req);
    INFO("review error: " << (res ? "" : res.error().code + " " + res.error().message));
    REQUIRE(res.has_value());
}

void forget_doc(mem::ScopedMemoryStore& store, const mem::MemoryScope& scope,
                const MemoryId& memory) {
    mem::MemoryForgetRequest req;
    req.scope = scope;
    req.memory = memory;
    req.reason = "context-redaction-test";
    req.identity = make_identity(scope, mem::memory_forget_action,
                                 next_test_id<CommandId>());
    req.digest = mem::digest_memory_forget(req).value();
    auto res = store.forget(req);
    INFO("forget error: " << (res ? "" : res.error().code + " " + res.error().message));
    REQUIRE(res.has_value());
}

mem::MemoryShareGrant issue_share(mem::ScopedMemoryStore& store,
                                  cell::TenantId tenant, world::WorldId world,
                                  PrincipalId grantor, PrincipalId grantee,
                                  PrincipalId persona, std::optional<SessionId> session) {
    mem::MemoryShareIssueRequest req;
    req.tenant = tenant;
    req.world = world;
    req.grantor = grantor;
    req.grantee = grantee;
    req.persona = persona;
    req.session = std::move(session);
    req.permissions = mem::memory_share_perm_recall;
    req.grant_id = next_test_id<mem::MemoryShareId>();
    const auto cmd = next_test_id<CommandId>();
    req.identity = share_identity(tenant, world, grantor,
                                  mem::memory_share_issue_action, cmd);
    req.digest = mem::digest_memory_share_issue(req).value();
    auto res = store.issue_share(req);
    INFO("issue share error: " << (res ? "" : res.error().code + " " + res.error().message));
    REQUIRE(res.has_value());
    return res->grant;
}

void revoke_share(mem::ScopedMemoryStore& store, const mem::MemoryShareGrant& grant) {
    mem::MemoryShareRevokeRequest req;
    req.tenant = grant.tenant;
    req.world = grant.world;
    req.grant = grant.grant;
    req.grantor = grant.grantor;
    req.identity = share_identity(grant.tenant, grant.world, grant.grantor,
                                  mem::memory_share_revoke_action,
                                  next_test_id<CommandId>());
    req.digest = mem::digest_memory_share_revoke(req).value();
    auto res = store.revoke_share(req);
    INFO("revoke share error: " << (res ? "" : res.error().code + " " + res.error().message));
    REQUIRE(res.has_value());
}

std::shared_ptr<mp::PostgresMemoryStore> open_pg_store(const std::string& dsn,
                                                      int pool_size) {
    mp::PostgresMemoryStoreOptions opts;
    opts.connection_string = dsn;
    opts.pool_size = pool_size;
    opts.connect_timeout_seconds = 10;
    opts.statement_timeout_ms = 30000;
    opts.client_query_timeout_ms = 30000;
    auto opened = mp::PostgresMemoryStore::open(std::move(opts));
    INFO("open pg store: " << (opened ? "ok" : opened.error().code));
    REQUIRE(opened);
    return std::shared_ptr<mp::PostgresMemoryStore>{std::move(*opened)};
}

} // namespace

TEST_CASE("Memory context domain keys and in-memory replay overrides", "[memory_context]") {
    std::int64_t now_ms = 1000000;
    mem::InMemoryScopedMemoryStore store([&now_ms] { return now_ms; });

    const auto tenant = next_test_id<cell::TenantId>();
    const auto world = next_test_id<world::WorldId>();
    const auto owner = next_test_id<PrincipalId>();
    const auto persona = next_test_id<PrincipalId>();
    const auto session = next_test_id<SessionId>();
    const mem::MemoryScope scope{tenant, world, owner, persona, session};

    const MemoryId m1 = next_test_id<MemoryId>();
    const MemoryId m2 = next_test_id<MemoryId>();
    put_doc(store, scope, m1, "silver compass points north");
    put_doc(store, scope, m2, "silver compass backup north");

    mem::MemoryContextPinRequest pin;
    pin.recall.scope = scope;
    pin.recall.query = "compass";
    pin.recall.limit = 2;
    pin.turn_seq = 7;
    pin.ttl_ms = 5000;
    pin.policy_label = "unit-test";

    // Pure derivations are deterministic and domain-separated by inputs.
    const auto pd = mem::memory_context_policy_digest(pin);
    const auto bk = mem::memory_context_binding_key(tenant, world, session, 7, pd);
    const auto cid = mem::memory_context_derive_id(tenant, world, bk);
    CHECK(mem::memory_context_policy_digest(pin) == pd);
    CHECK(mem::memory_context_binding_key(tenant, world, session, 7, pd) == bk);
    CHECK(mem::memory_context_derive_id(tenant, world, bk) == cid);
    pin.turn_seq = 8;
    CHECK(mem::memory_context_binding_key(tenant, world, session, 8, pd) != bk);
    pin.turn_seq = 7;

    // Invalid validation boundaries.
    auto bad_pin = pin;
    bad_pin.ttl_ms = mem::min_memory_context_ttl_ms - 1;
    CHECK_FALSE(mem::validate_memory_context_pin_request(bad_pin).has_value());
    bad_pin = pin;
    bad_pin.recall.limit = 65;
    CHECK_FALSE(mem::validate_memory_context_pin_request(bad_pin).has_value());
    bad_pin = pin;
    bad_pin.policy_label.assign(97, 'x');
    CHECK_FALSE(mem::validate_memory_context_pin_request(bad_pin).has_value());
    mem::GetMemoryContextRequest bad_get{tenant, world, owner, cid, session, 7, pd};
    CHECK_FALSE(mem::validate_get_memory_context_request(bad_get).has_value());
    mem::GetMemoryContextRequest empty_get{tenant, world, owner, std::nullopt, std::nullopt, 0, std::nullopt};
    CHECK_FALSE(mem::validate_get_memory_context_request(empty_get).has_value());

    auto v1 = store.materialize_memory_context(pin);
    INFO("materialize error: " << (v1 ? "" : v1.error().code + " " + v1.error().message));
    REQUIRE(v1.has_value());
    CHECK_FALSE(v1->replayed);
    CHECK(v1->header.context_id == cid);
    CHECK(v1->header.item_count == 2);
    REQUIRE(v1->items.size() == 2);
    CHECK(v1->items[0].score.total_q16 > 0u);
    const std::string pinned_content_0 = v1->items[0].content;
    const MemoryId first_memory = v1->items[0].memory;
    const MemoryId second_memory = v1->items[1].memory;
    CHECK(((first_memory == m1 && second_memory == m2) ||
           (first_memory == m2 && second_memory == m1)));

    // Add a new matching doc AFTER pin: pinned context never gains it.
    put_doc(store, scope, next_test_id<MemoryId>(), "silver compass extra north");
    auto v2 = store.materialize_memory_context(pin);
    REQUIRE(v2.has_value());
    CHECK(v2->replayed);
    CHECK(v2->items == v1->items);

    // Lookup by binding tuple without knowing context_id.
    mem::GetMemoryContextRequest get_by_binding;
    get_by_binding.tenant = tenant;
    get_by_binding.world = world;
    get_by_binding.requester = owner;
    get_by_binding.session = session;
    get_by_binding.turn_seq = 7;
    get_by_binding.policy_digest = pd;
    auto got = store.get_memory_context(get_by_binding);
    REQUIRE(got.has_value());
    CHECK(got->items == v1->items);

    // Another principal cannot read this context handle.
    auto wrong_req = get_by_binding;
    wrong_req.requester = next_test_id<PrincipalId>();
    CHECK(store.get_memory_context(wrong_req).error().code == "memory.permission_denied");

    // Overlay edit + forget redact current visibility while preserving pinned content.
    const MemoryId keep_memory = first_memory;
    const MemoryId drop_memory = second_memory;
    review_doc(store, scope, keep_memory, mem::MemoryOverlayOp::Edit, 0,
               "EDITED compass content that should not leak into snapshot");
    review_doc(store, scope, drop_memory, mem::MemoryOverlayOp::Delete, 0, {});
    auto after_overlay = store.get_memory_context(get_by_binding);
    REQUIRE(after_overlay.has_value());
    REQUIRE(after_overlay->items.size() == 1);
    CHECK(after_overlay->redacted_count == 1);
    CHECK(after_overlay->items[0].memory == keep_memory);
    CHECK(after_overlay->items[0].content == pinned_content_0);

    forget_doc(store, scope, keep_memory);
    auto after_forget = store.get_memory_context(get_by_binding);
    REQUIRE(after_forget.has_value());
    CHECK(after_forget->items.empty());
    CHECK(after_forget->redacted_count == 2);

    // Cross-owner pinned context fails closed for the whole request on grant revoke.
    const PrincipalId grantee = next_test_id<PrincipalId>();
    const auto grant = issue_share(store, tenant, world, owner, grantee, persona,
                                  std::optional<SessionId>{session});
    mem::MemoryContextPinRequest cross_pin = pin;
    cross_pin.turn_seq = 9;
    cross_pin.ttl_ms = 60000; // outlives the 5s own context when clock advances
    cross_pin.recall.requester = grantee;
    cross_pin.recall.share_grant = grant.grant;
    // seed a fresh own-scope doc for cross-owner recall visibility
    const MemoryId m3 = next_test_id<MemoryId>();
    put_doc(store, scope, m3, "amber lantern cross owner secret");
    cross_pin.recall.query = "amber";
    auto cross_view = store.materialize_memory_context(cross_pin);
    INFO("cross pin error: " << (cross_view ? "" : cross_view.error().code));
    REQUIRE(cross_view.has_value());
    REQUIRE(cross_view->items.size() == 1);

    mem::GetMemoryContextRequest cross_get;
    cross_get.tenant = tenant;
    cross_get.world = world;
    cross_get.requester = grantee;
    cross_get.context_id = cross_view->header.context_id;
    CHECK(store.get_memory_context(cross_get).has_value());

    revoke_share(store, grant);
    CHECK(store.get_memory_context(cross_get).error().code == "memory.permission_denied");
    // Cross-owner materialization with revoked grant cannot proceed either (recall denies).
    cross_pin.turn_seq = 10;
    CHECK(store.materialize_memory_context(cross_pin).error().code ==
          "memory.permission_denied");

    // Expiry -> memory.context_expired; GC removes only expired contexts.
    mem::GetMemoryContextRequest own_get;
    own_get.tenant = tenant;
    own_get.world = world;
    own_get.requester = owner;
    own_get.context_id = cid;
    CHECK(store.get_memory_context(own_get).has_value());
    now_ms += 6000; // pin ttl was 5000 ms
    CHECK(store.get_memory_context(own_get).error().code == "memory.context_expired");
    auto removed = store.gc_expired_memory_contexts(tenant, 16);
    REQUIRE(removed.has_value());
    CHECK(*removed == 1); // cross context still unexpired
    CHECK(store.get_memory_context(own_get).error().code == "memory.context_not_found");
}

TEST_CASE("PostgreSQL memory context ledger shares snapshots across instances with redaction",
          "[integration][cell_pg][memory_context]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    const std::string dsn = fixture->dsn;

    // pool_size=1 exercises non-nested lease acquisition during materialization.
    auto store_a = open_pg_store(dsn, 1);
    auto store_b = open_pg_store(dsn, 2); // independent failover/takeover instance

    const auto tenant = fixture->next_id<cell::TenantId>();
    const auto world = fixture->next_id<world::WorldId>();
    const auto owner = fixture->next_id<PrincipalId>();
    const auto persona = next_test_id<PrincipalId>(); // non-owner persona to test scope fidelity
    const auto session = fixture->next_id<SessionId>();
    const mem::MemoryScope scope{tenant, world, owner, persona, session};

    put_doc(*store_a, scope, fixture->next_id<MemoryId>(), "cobalt telescope lens north");
    put_doc(*store_a, scope, fixture->next_id<MemoryId>(), "cobalt telescope mount north");
    put_doc(*store_a, scope, fixture->next_id<MemoryId>(), "cobalt telescope cap north");

    mem::MemoryContextPinRequest pin;
    pin.recall.scope = scope;
    pin.recall.query = "telescope";
    pin.recall.limit = 3;
    pin.turn_seq = 42;
    pin.ttl_ms = 60000;

    auto pinned_a = store_a->materialize_memory_context(pin);
    INFO("pg materialize error: " << (pinned_a ? "" : pinned_a.error().code + " " + pinned_a.error().message));
    REQUIRE(pinned_a.has_value());
    CHECK_FALSE(pinned_a->replayed);
    REQUIRE(pinned_a->items.size() == 3);

    // Instance B materializing same logical key reuses A's pinned snapshot without
    // including a brand-new doc written before B's call.
    put_doc(*store_a, scope, fixture->next_id<MemoryId>(), "cobalt telescope newcomer lens");
    auto pinned_b = store_b->materialize_memory_context(pin);
    REQUIRE(pinned_b.has_value());
    CHECK(pinned_b->replayed);
    CHECK(pinned_b->header.context_id == pinned_a->header.context_id);
    CHECK(pinned_b->items == pinned_a->items);

    // Concurrent independent pins on B converge to the exact same single ledger row.
    std::vector<std::thread> threads;
    std::vector<bool> ok(4, false);
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] { ok[t] = store_b->materialize_memory_context(pin).has_value(); });
    }
    for (auto& th : threads) th.join();
    for (bool v : ok) CHECK(v);
    world_pg::Args qargs;
    qargs.id(tenant);
    qargs.id(pinned_a->header.context_id);
    auto count_rows = cell_pg::sql(
        fixture->conn,
        "SELECT count(*) FROM oly_cell.memory_contexts WHERE tenant_id=$1 AND context_id=$2",
        qargs);
    REQUIRE(PQntuples(static_cast<PGresult*>(count_rows)) == 1);
    CHECK(cell_pg::integer(count_rows, 0, 0) == 1);

    // Identify items by memory id so we can edit/forget/delete specific ones.
    const auto id0 = pinned_a->items[0].memory;
    const auto id1 = pinned_a->items[1].memory;
    const auto id2 = pinned_a->items[2].memory;
    const std::string pinned0_content = pinned_a->items[0].content;

    review_doc(*store_a, scope, id0, mem::MemoryOverlayOp::Edit, 0,
               "MUTATED telescope text that must stay out of pinned snapshot");
    forget_doc(*store_a, scope, id1);

    mem::GetMemoryContextRequest get_a;
    get_a.tenant = tenant;
    get_a.world = world;
    get_a.requester = owner;
    get_a.context_id = pinned_a->header.context_id;
    auto view_after = store_b->get_memory_context(get_a);
    INFO("after redaction get: " << (view_after ? "ok" : view_after.error().code));
    REQUIRE(view_after.has_value());
    CHECK(view_after->redacted_count == 1);
    REQUIRE(view_after->items.size() == 2);
    CHECK(view_after->items[0].content != "MUTATED telescope text that must stay out of pinned snapshot");

    // Delete the second surviving item too -> only the edited item survives with pinned bytes.
    review_doc(*store_a, scope, id2, mem::MemoryOverlayOp::Delete, 0, {});
    auto view_after2 = store_b->get_memory_context(get_a);
    REQUIRE(view_after2.has_value());
    CHECK(view_after2->redacted_count == 2);
    REQUIRE(view_after2->items.size() == 1);
    CHECK(view_after2->items[0].memory == id0);
    CHECK(view_after2->items[0].content == pinned0_content);

    // Cross-owner share revocation overrides replay on another instance.
    const PrincipalId grantee = next_test_id<PrincipalId>();
    const auto grant = issue_share(*store_a, tenant, world, owner, grantee, persona,
                                  std::optional<SessionId>{session});
    put_doc(*store_a, scope, fixture->next_id<MemoryId>(), "topaz astrolabe shared item");
    mem::MemoryContextPinRequest cross_pin;
    cross_pin.recall.scope = scope;
    cross_pin.recall.requester = grantee;
    cross_pin.recall.share_grant = grant.grant;
    cross_pin.recall.query = "astrolabe";
    cross_pin.recall.limit = 4;
    cross_pin.turn_seq = 77;
    cross_pin.ttl_ms = 60000;
    auto cross_a = store_a->materialize_memory_context(cross_pin);
    INFO("cross pg pin: " << (cross_a ? "ok" : cross_a.error().code));
    REQUIRE(cross_a.has_value());
    REQUIRE(!cross_a->items.empty());

    mem::GetMemoryContextRequest cross_get;
    cross_get.tenant = tenant;
    cross_get.world = world;
    cross_get.requester = grantee;
    cross_get.session = session;
    cross_get.turn_seq = 77;
    cross_get.policy_digest = cross_a->header.policy_digest;
    CHECK(store_b->get_memory_context(cross_get).has_value());
    revoke_share(*store_a, grant);
    CHECK(store_b->get_memory_context(cross_get).error().code == "memory.permission_denied");

    // SQL guards: UPDATE, DELETE of unexpired row, TRUNCATE all rejected.
    world_pg::Args targs;
    targs.id(tenant);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.memory_contexts SET policy_label = 'hack' WHERE tenant_id = $1",
        targs, "memory.context_immutable");
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.memory_context_items SET content = 'hack' WHERE tenant_id = $1",
        targs, "memory.context_immutable");
    world_pg::expect_sql_error(fixture->conn,
        "DELETE FROM oly_cell.memory_contexts WHERE tenant_id = $1",
        targs, "memory.context_immutable");
    world_pg::expect_sql_error(fixture->conn,
        "DELETE FROM oly_cell.memory_context_items WHERE tenant_id = $1",
        targs, "memory.context_immutable");
    world_pg::expect_sql_error(fixture->conn,
        std::string{"TRUNCATE oly_cell.memory_contexts, oly_cell.memory_context_items"},
        "memory.truncate_denied");
    world_pg::expect_sql_error(fixture->conn,
        std::string{"TRUNCATE oly_cell.memory_context_items"}, "memory.truncate_denied");

    // GC never touches live contexts; expired contexts are deleted items-first then header.
    mem::MemoryContextPinRequest short_pin = pin;
    short_pin.turn_seq = 99;
    short_pin.ttl_ms = mem::min_memory_context_ttl_ms; // 100 ms
    auto short_view = store_a->materialize_memory_context(short_pin);
    REQUIRE(short_view.has_value());
    // Try deleting expired header before its items via raw SQL once expired: FK rejects.
    std::this_thread::sleep_for(std::chrono::milliseconds(180));
    CHECK(store_b->get_memory_context(get_a).has_value()); // live 60s context untouched
    world_pg::Args hdel;
    hdel.id(tenant);
    hdel.id(short_view->header.context_id);
    world_pg::PgResult fk_probe{PQexecParams(
        fixture->conn,
        "DELETE FROM oly_cell.memory_contexts WHERE tenant_id=$1 AND context_id=$2",
        2, nullptr, hdel.values.data(), nullptr, nullptr, 0)};
    // hdel.values pointers were used synchronously by PQexecParams above.
    REQUIRE(static_cast<PGresult*>(fk_probe) != nullptr);
    CHECK(PQresultStatus(static_cast<PGresult*>(fk_probe)) == PGRES_FATAL_ERROR);
    CHECK(std::string{PQresultErrorField(static_cast<PGresult*>(fk_probe), PG_DIAG_SQLSTATE)} == "23503");

    // Store GC removes expired items + header cleanly and leaves live contexts alone.
    const auto removed = store_b->gc_expired_memory_contexts(tenant, 32);
    INFO("gc error: " << (removed ? "" : removed.error().code + " " + removed.error().message));
    REQUIRE(removed.has_value());
    CHECK(*removed >= 1);
    mem::GetMemoryContextRequest short_get;
    short_get.tenant = tenant;
    short_get.world = world;
    short_get.requester = owner;
    short_get.context_id = short_view->header.context_id;
    CHECK(store_b->get_memory_context(short_get).error().code == "memory.context_not_found");
    CHECK(store_b->get_memory_context(get_a).has_value());
}
