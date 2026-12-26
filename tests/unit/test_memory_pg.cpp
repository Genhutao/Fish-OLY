// Real PostgreSQL tests for F3 scoped memory authority and derived projections.
// OLY_PG_DSN is an explicit opt-in to a dedicated test database; without it every
// case SKIPs. Shared tables are never cleared: each case allocates unique scopes.
#include "support/world_pg_fixture.hpp"

#include <oly/lineage/lineage.hpp>
#include <oly/memory/scoped_memory_store.hpp>
#include <oly/memory_pg/postgres_memory_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <chrono>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::test;
namespace cell = oly::cell;
namespace w = oly::world;
namespace mp = oly::memory_pg;
using memory::MemoryEffectiveState;
using oly::MemoryId;
using memory::MemoryKind;
using memory::MemoryLegacyBindRequest;
using memory::MemoryLegacyResolveRequest;
using memory::MemoryObjectType;
using memory::MemoryOverlayOp;
using memory::MemoryPutRevisionRequest;
using memory::MemoryRecallRequest;
using memory::MemoryReviewRequest;
using memory::MemoryRevisionInput;
using memory::MemoryScope;
using memory::MemoryStructure;

namespace {

struct MemoryHarness {
    explicit MemoryHarness(cell_pg::Fixture& fixture)
        : pg(fixture), store(open_store(fixture.dsn)) {}

    PrincipalId new_principal() { return pg.next_id<PrincipalId>(); }
    MemoryId new_memory() { return pg.next_id<MemoryId>(); }
    CommandId new_command() { return pg.next_id<CommandId>(); }
    SessionId new_session() { return pg.next_id<SessionId>(); }

    MemoryScope scope(unsigned char owner_suffix = 1, unsigned char persona_suffix = 2,
                      unsigned char session_suffix = 3, unsigned char world_suffix = 4) {
        MemoryScope value;
        value.tenant = pg.next_id<cell::TenantId>();
        value.world = pg.next_id<w::WorldId>();
        value.owner = pg.next_id<PrincipalId>();
        value.persona = pg.next_id<PrincipalId>();
        value.session = pg.next_id<SessionId>();
        // Suffixes are unused: each scope is a fully random identity to avoid collision
        // with the retained shared test database. The parameters keep call sites readable.
        (void)owner_suffix;
        (void)persona_suffix;
        (void)session_suffix;
        (void)world_suffix;
        return value;
    }

    static std::shared_ptr<mp::PostgresMemoryStore> open_store(const std::string& dsn) {
        mp::PostgresMemoryStoreOptions options;
        options.connection_string = dsn;
        options.connect_timeout_seconds = 10;
        options.statement_timeout_ms = 30000;
        options.lock_timeout_ms = 5000;
        options.client_query_timeout_ms = 30000;
        options.pool_size = 2;
        options.pool_acquire_timeout_ms = 5000;
        auto opened = mp::PostgresMemoryStore::open(std::move(options));
        REQUIRE(opened);
        return std::shared_ptr<mp::PostgresMemoryStore>{std::move(*opened)};
    }

    cell::CommandIdentity identity(const MemoryScope& scope, const char* action,
                                   const CommandId& command,
                                   std::int64_t issued_at = 1000) const {
        cell::CommandIdentity value;
        value.format = cell::command_identity_version;
        value.key.resource =
            cell::StreamKey{scope.tenant, cell::StreamId::from_bytes(scope.session.bytes())};
        value.key.principal = scope.owner;
        value.key.action = action;
        value.key.command = command;
        value.issuer_generation = cell::Generation{1};
        value.issued_at = cell::UnixMillis{issued_at};
        value.admission_until = cell::UnixMillis{issued_at + 1000};
        value.authentication.bytes.fill(std::byte{0xa5});
        return value;
    }

    MemoryPutRevisionRequest put(const MemoryScope& scope, MemoryId memory,
                                  std::uint64_t expected, std::string content,
                                  std::uint64_t source_seq = 1,
                                  std::int64_t observed_at = 1000,
                                  std::int64_t issued_at = 1000) {
        MemoryPutRevisionRequest request;
        request.scope = scope;
        request.memory = memory;
        request.expected_revision = expected;
        request.input.content = std::move(content);
        request.input.source_seq = source_seq;
        request.input.observed_at_ms = observed_at;
        request.identity = identity(scope, memory::memory_revision_put_action, new_command(),
                                    issued_at);
        request.digest = memory::digest_memory_put_revision(request).value();
        return request;
    }

    MemoryReviewRequest review(const MemoryScope& scope, MemoryId memory,
                               std::uint64_t candidate, std::uint64_t overlay,
                               MemoryOverlayOp op, std::string content, double importance,
                               MemoryId merge_target = MemoryId{}) {
        MemoryReviewRequest request;
        request.scope = scope;
        request.memory = memory;
        request.expected_candidate_revision = candidate;
        request.expected_overlay_revision = overlay;
        request.op = op;
        request.content = std::move(content);
        request.importance = importance;
        request.merge_target = merge_target;
        request.identity = identity(scope, memory::memory_review_action, new_command());
        request.digest = memory::digest_memory_review(request).value();
        return request;
    }

    MemoryLegacyBindRequest bind(const MemoryScope& scope, ContentId fingerprint,
                                 MemoryId memory, std::uint64_t revision) {
        MemoryLegacyBindRequest request;
        request.scope = scope;
        request.legacy_fingerprint = fingerprint;
        request.memory = memory;
        request.candidate_revision = revision;
        request.identity = identity(scope, memory::memory_legacy_bind_action, new_command());
        request.digest = memory::digest_memory_legacy_bind(request).value();
        return request;
    }

    MemoryRecallRequest query(const MemoryScope& scope, std::string text) const {
        MemoryRecallRequest request;
        request.scope = scope;
        request.query = std::move(text);
        request.reference_time_ms = 1000;
        return request;
    }

    cell_pg::Fixture& pg;
    std::shared_ptr<mp::PostgresMemoryStore> store;
};

ContentId fingerprint(unsigned char marker) {
    ContentId value;
    value.bytes.fill(std::byte{0x4d});
    value.bytes.back() = static_cast<std::byte>(marker);
    return value;
}

void require_active(const memory::MemoryRevisionResult& result) {
    CHECK(result.effective_state == MemoryEffectiveState::active);
}

template <typename T>
void require_ok(const Result<T>& result, const char* label) {
    const std::string detail =
        result ? std::string{"ok"}
               : result.error().code + " / " + result.error().message;
    INFO(label << ": " << detail);
    REQUIRE(result);
}

} // namespace

TEST_CASE("F3 PostgreSQL revisions persist, replay and reject stale commands",
          "[integration][cell_pg][memory]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    MemoryHarness harness{*fixture};
    const auto scope = harness.scope();
    const MemoryId memory = harness.new_memory();

    auto first_request = harness.put(scope, memory, 0, "copper lock fact");
    auto first = harness.store->put_revision(first_request);
    REQUIRE(first);
    CHECK(first->revision == 1);
    CHECK(first->overlay_revision == 0);
    require_active(*first);

    auto view = harness.store->get(memory::MemoryGetRequest{scope, memory});
    require_ok(view, "get");
    CHECK(view->candidate_revision == 1);
    CHECK(view->revision.content == "copper lock fact");
    CHECK(view->effective_content == "copper lock fact");
    CHECK_FALSE(view->reviewed);

    auto replayed = harness.store->put_revision(first_request);
    REQUIRE(replayed);
    CHECK(replayed->replayed);
    CHECK(replayed->revision == 1);

    auto changed = first_request;
    changed.input.content = "different content";
    changed.digest = memory::digest_memory_put_revision(changed).value();
    auto conflict = harness.store->put_revision(changed);
    REQUIRE_FALSE(conflict);
    CHECK(conflict.error().code == "memory.identity_conflict");

    auto stale = harness.store->put_revision(harness.put(scope, memory, 0, "stale"));
    REQUIRE_FALSE(stale);
    CHECK(stale.error().code == "memory.revision_conflict");

    auto second = harness.store->put_revision(
        harness.put(scope, memory, 1, "second candidate", 2, 1100));
    REQUIRE(second);
    CHECK(second->revision == 2);
    CHECK(harness.store->get(memory::MemoryGetRequest{scope, memory})->revision.content ==
          "second candidate");

    auto reopened = MemoryHarness::open_store(fixture->dsn);
    const auto reopened_view = reopened->get(memory::MemoryGetRequest{scope, memory});
    REQUIRE(reopened_view);
    CHECK(reopened_view->candidate_revision == 2);
    CHECK(reopened_view->revision.content == "second candidate");
}

TEST_CASE("F3 PostgreSQL overlays keep revision bases and immutable history",
          "[integration][cell_pg][memory]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    MemoryHarness harness{*fixture};
    const auto scope = harness.scope();
    const MemoryId memory = harness.new_memory();
    const MemoryId merge_target = harness.new_memory();

    REQUIRE(harness.store->put_revision(harness.put(scope, memory, 0, "base text")));
    REQUIRE(harness.store->put_revision(harness.put(scope, merge_target, 0, "merge text")));

    auto edited = harness.store->review(harness.review(scope, memory, 1, 0,
                                                       MemoryOverlayOp::Edit, "edited text",
                                                       0.0));
    require_ok(edited, "edit");
    CHECK(edited->overlay_revision == 1);
    CHECK(edited->overlay_base_revision == 1);
    CHECK(edited->overlay.edited_content == std::optional<std::string>{"edited text"});
    CHECK(harness.store->get(memory::MemoryGetRequest{scope, memory})->effective_content ==
          "edited text");

    auto second = harness.store->put_revision(
        harness.put(scope, memory, 1, "candidate two", 2, 1200));
    REQUIRE(second);
    CHECK(second->revision == 2);
    CHECK(second->overlay_revision == 1);
    CHECK(second->overlay_base_revision == 1);
    CHECK(harness.store->get(memory::MemoryGetRequest{scope, memory})->effective_content ==
          "edited text");

    auto pin = harness.store->review(harness.review(scope, memory, 2, 1,
                                                    MemoryOverlayOp::PinImportance, "", 0.8));
    REQUIRE(pin);
    CHECK(pin->overlay.importance == std::optional<double>{0.8});

    auto removed = harness.store->review(harness.review(scope, memory, 2, 2,
                                                         MemoryOverlayOp::Delete, "", 0.0));
    REQUIRE(removed);
    CHECK(removed->effective_state == MemoryEffectiveState::deleted);
    auto hidden = harness.store->recall(harness.query(scope, "edited"));
    REQUIRE(hidden);
    CHECK(hidden->hits.empty());

    auto restored = harness.store->review(harness.review(scope, memory, 2, 3,
                                                         MemoryOverlayOp::Restore, "", 0.0));
    REQUIRE(restored);
    CHECK(restored->effective_state == MemoryEffectiveState::active);
    CHECK(harness.store->recall(harness.query(scope, "edited"))->hits.size() == 1);

    auto merged = harness.store->review(harness.review(scope, memory, 2, 4,
                                                       MemoryOverlayOp::Merge, "", 0.0,
                                                       merge_target));
    REQUIRE(merged);
    CHECK(merged->effective_state == MemoryEffectiveState::merged);
    CHECK(harness.store->recall(harness.query(scope, "edited"))->hits.empty());

    auto missing = harness.store->review(harness.review(scope, memory, 2, 5,
                                                        MemoryOverlayOp::Merge, "", 0.0,
                                                        harness.new_memory()));
    REQUIRE_FALSE(missing);
    CHECK(missing.error().code == "memory.review_merge_target_missing");

    auto accepted = harness.store->review(harness.review(scope, memory, 2, 5,
                                                         MemoryOverlayOp::Accept, "", 0.0));
    REQUIRE(accepted);
    CHECK(accepted->effective_state == MemoryEffectiveState::active);
    CHECK(harness.store->recall(harness.query(scope, "edited"))->hits.size() == 1);

    // Direct SQL cannot rewrite immutable authority or make a head state inconsistent.
    world_pg::Args revision_args;
    revision_args.id(scope.tenant);
    revision_args.id(scope.world);
    revision_args.id(scope.owner);
    revision_args.id(scope.persona);
    revision_args.id(scope.session);
    revision_args.id(memory);
    revision_args.integer(1);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.memory_revisions SET content = 'tampered' "
        "WHERE tenant_id=$1 AND world_id=$2 AND owner_id=$3 AND persona_id=$4 "
        "AND session_id=$5 AND memory_id=$6 AND revision=$7",
        revision_args, "memory.revision_immutable");
    world_pg::expect_sql_error(fixture->conn,
        "DELETE FROM oly_cell.memory_overlays "
        "WHERE tenant_id=$1 AND world_id=$2 AND owner_id=$3 AND persona_id=$4 "
        "AND session_id=$5 AND memory_id=$6 AND overlay_revision=$7",
        revision_args, "memory.overlay_immutable");
    world_pg::Args head_args;
    head_args.id(scope.tenant);
    head_args.id(scope.world);
    head_args.id(scope.owner);
    head_args.id(scope.persona);
    head_args.id(scope.session);
    head_args.id(memory);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.memory_heads SET effective_state = 'merged' "
        "WHERE tenant_id=$1 AND world_id=$2 AND owner_id=$3 AND persona_id=$4 "
        "AND session_id=$5 AND memory_id=$6",
        head_args, "memory.head_invalid");
}

TEST_CASE("F3 PostgreSQL legacy fingerprints resolve exactly and never rewrite",
          "[integration][cell_pg][memory]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    MemoryHarness harness{*fixture};
    const auto scope = harness.scope();
    const MemoryId memory_a = harness.new_memory();
    const MemoryId memory_b = harness.new_memory();
    REQUIRE(harness.store->put_revision(harness.put(scope, memory_a, 0, "legacy alpha")));
    REQUIRE(harness.store->put_revision(harness.put(scope, memory_b, 0, "legacy beta")));

    ContentId fp_a = fingerprint(1);
    ContentId fp_b = fingerprint(2);
    CHECK(std::equal(fp_a.bytes.begin(), fp_a.bytes.begin() + 16, fp_b.bytes.begin()));
    CHECK(fp_a != fp_b);

    auto bound_a = harness.store->bind_legacy(harness.bind(scope, fp_a, memory_a, 1));
    REQUIRE(bound_a);
    auto bound_b = harness.store->bind_legacy(harness.bind(scope, fp_b, memory_b, 1));
    REQUIRE(bound_b);
    auto resolved_a = harness.store->resolve_legacy(MemoryLegacyResolveRequest{scope, fp_a});
    REQUIRE(resolved_a);
    CHECK(resolved_a->memory == memory_a);
    auto resolved_b = harness.store->resolve_legacy(MemoryLegacyResolveRequest{scope, fp_b});
    REQUIRE(resolved_b);
    CHECK(resolved_b->memory == memory_b);

    auto conflict = harness.store->bind_legacy(harness.bind(scope, fp_a, memory_b, 1));
    REQUIRE_FALSE(conflict);
    CHECK(conflict.error().code == "memory.legacy_binding_conflict");
    const auto still_a = harness.store->resolve_legacy(
        MemoryLegacyResolveRequest{scope, fp_a});
    REQUIRE(still_a);
    CHECK(still_a->memory == memory_a);

    auto unknown = harness.store->resolve_legacy(
        MemoryLegacyResolveRequest{scope, fingerprint(9)});
    REQUIRE_FALSE(unknown);
    CHECK(unknown.error().code == "memory.legacy_fingerprint_unknown");

    auto target_missing = harness.store->bind_legacy(harness.bind(scope, fp_a, memory_a, 9));
    REQUIRE_FALSE(target_missing);
    CHECK(target_missing.error().code == "memory.legacy_target_missing");
}

TEST_CASE("F3 PostgreSQL scopes isolate reads and projection updates stay incremental",
          "[integration][cell_pg][memory]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    MemoryHarness harness{*fixture};
    const auto scope = harness.scope();
    const auto other_owner = harness.scope();
    const MemoryId memory = harness.new_memory();
    const MemoryId untouched = harness.new_memory();
    REQUIRE(harness.store->put_revision(harness.put(scope, untouched, 0, "stable beta")));
    REQUIRE(harness.store->put_revision(harness.put(scope, memory, 0, "alpha secret")));
    REQUIRE(harness.store->put_revision(harness.put(other_owner, memory, 0,
                                                   "other owner secret")));

    auto own = harness.store->recall(harness.query(scope, "secret"));
    require_ok(own, "recall own");
    REQUIRE(own->hits.size() == 1);
    CHECK(own->hits.front().content == "alpha secret");
    auto other = harness.store->recall(harness.query(other_owner, "secret"));
    REQUIRE(other);
    REQUIRE(other->hits.size() == 1);
    CHECK(other->hits.front().content == "other owner secret");
    CHECK(harness.store->recall(harness.query(scope, "other"))->hits.empty());

    const auto started = std::chrono::steady_clock::now();
    auto edit = harness.store->review(harness.review(scope, memory, 1, 0,
                                                     MemoryOverlayOp::Edit, "delta gamma", 0.0));
    REQUIRE(edit);
    const auto update_elapsed = std::chrono::steady_clock::now() - started;
    CHECK(harness.store->recall(harness.query(scope, "alpha"))->hits.empty());
    auto delta = harness.store->recall(harness.query(scope, "delta"));
    REQUIRE(delta);
    REQUIRE(delta->hits.size() == 1);
    CHECK(delta->hits.front().memory == memory);
    CHECK(harness.store->recall(harness.query(scope, "stable"))->hits.size() == 1);

    // Only the edited memory's projection changed; the untouched memory keeps its rows.
    world_pg::Args untouched_args;
    untouched_args.id(scope.tenant);
    untouched_args.id(scope.world);
    untouched_args.id(scope.owner);
    untouched_args.id(scope.persona);
    untouched_args.id(scope.session);
    untouched_args.id(untouched);
    const auto untouched_posting_rows = world_pg::count_rows(fixture->conn,
        "SELECT count(*) FROM oly_cell.memory_search_terms "
        "WHERE tenant_id=$1 AND world_id=$2 AND owner_id=$3 AND persona_id=$4 "
        "AND session_id=$5 AND memory_id=$6", untouched_args);
    CHECK(untouched_posting_rows >= 2);
    INFO("PostgreSQL scoped memory update elapsed_us="
         << std::chrono::duration_cast<std::chrono::microseconds>(update_elapsed).count());

    auto stats = harness.store->index_stats(scope);
    REQUIRE(stats);
    CHECK(stats->active_docs == 2);
    CHECK(stats->watermark >= 3);

    auto deleted = harness.store->review(harness.review(scope, memory, 1, 1,
                                                        MemoryOverlayOp::Delete, "", 0.0));
    REQUIRE(deleted);
    CHECK(harness.store->recall(harness.query(scope, "delta"))->hits.empty());
    CHECK(harness.store->index_stats(scope)->active_docs == 1);
    auto restored = harness.store->review(harness.review(scope, memory, 1, 2,
                                                         MemoryOverlayOp::Restore, "", 0.0));
    REQUIRE(restored);
    REQUIRE(harness.store->recall(harness.query(scope, "delta"))->hits.size() == 1);
    CHECK(harness.store->index_stats(scope)->active_docs == 2);
}

TEST_CASE("F3 PostgreSQL recall applies lineage cutoffs before scoring",
          "[integration][cell_pg][memory]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    MemoryHarness harness{*fixture};
    MemoryScope root = harness.scope();
    MemoryScope child = root;
    child.session = harness.new_session();
    MemoryScope sibling = root;
    sibling.session = harness.new_session();
    MemoryScope unknown = root;
    unknown.session = harness.new_session();

    lineage::Lineage lineage;
    REQUIRE(lineage.register_root(root.session, harness.new_session()));
    REQUIRE(lineage.advance(root.session, 10));
    REQUIRE(lineage.fork(root.session, 5, child.session));
    REQUIRE(lineage.advance(child.session, 6));
    REQUIRE(lineage.fork(root.session, 4, sibling.session));
    REQUIRE(lineage.advance(sibling.session, 5));

    const MemoryId root_early = harness.new_memory();
    const MemoryId root_late = harness.new_memory();
    const MemoryId child_mem = harness.new_memory();
    const MemoryId sibling_mem = harness.new_memory();
    REQUIRE(harness.store->put_revision(harness.put(root, root_early, 0, "root shared", 2)));
    REQUIRE(harness.store->put_revision(harness.put(root, root_late, 0, "root late", 7)));
    REQUIRE(harness.store->put_revision(harness.put(child, child_mem, 0, "child own", 6)));
    REQUIRE(harness.store->put_revision(harness.put(sibling, sibling_mem, 0, "sibling own",
                                                    5)));
    auto from_child = harness.query(child, "own");
    from_child.lineage = &lineage;
    auto child_result = harness.store->recall(from_child);
    REQUIRE(child_result);
    REQUIRE(child_result->hits.size() == 1);
    CHECK(child_result->hits.front().memory == child_mem);
    auto from_child_shared = harness.query(child, "root");
    from_child_shared.lineage = &lineage;
    auto shared_result = harness.store->recall(from_child_shared);
    require_ok(shared_result, "lineage recall");
    REQUIRE(shared_result->hits.size() == 1);
    CHECK(shared_result->hits.front().memory == root_early);
    CHECK(shared_result->stats.visible_scopes == 2);

    auto from_sibling = harness.query(sibling, "own");
    from_sibling.lineage = &lineage;
    auto sibling_result = harness.store->recall(from_sibling);
    REQUIRE(sibling_result);
    REQUIRE(sibling_result->hits.size() == 1);
    CHECK(sibling_result->hits.front().memory == sibling_mem);

    auto from_root = harness.query(root, "own");
    from_root.lineage = &lineage;
    CHECK(harness.store->recall(from_root)->hits.empty());

    auto unknown_query = harness.query(unknown, "root");
    unknown_query.lineage = &lineage;
    auto unknown_result = harness.store->recall(unknown_query);
    REQUIRE_FALSE(unknown_result);
    CHECK(unknown_result.error().code == "memory.lineage_unknown");

    auto exact = harness.store->recall(harness.query(root, "root"));
    REQUIRE(exact);
    REQUIRE(exact->hits.size() == 2);
    for (const auto& hit : exact->hits) CHECK(hit.scope.session == root.session);
}

TEST_CASE("F3 PostgreSQL recall and explain share one index and rebuild recovers",
          "[integration][cell_pg][memory]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    MemoryHarness harness{*fixture};
    const auto scope = harness.scope();
    const MemoryId structured = harness.new_memory();
    const MemoryId plain = harness.new_memory();

    MemoryPutRevisionRequest structured_request =
        harness.put(scope, structured, 0, "台灯 铜锁 旧制", 1, 1000);
    structured_request.input.valid_from_ms = 100;
    structured_request.input.valid_to_ms = 200;
    structured_request.input.structure =
        MemoryStructure{"v1", "台灯", "has_part", "铜锁", MemoryObjectType::entity};
    structured_request.input.importance = 1.0;
    structured_request.digest =
        memory::digest_memory_put_revision(structured_request).value();
    REQUIRE(harness.store->put_revision(structured_request));
    REQUIRE(harness.store->put_revision(harness.put(scope, plain, 0, "plain copper", 1, 1000)));

    MemoryRecallRequest structured_query = harness.query(scope, "铜锁");
    structured_query.subject = "台灯";
    structured_query.predicate = "has_part";
    structured_query.object = "铜锁";
    structured_query.valid_at_ms = 150;
    auto recall_result = harness.store->recall(structured_query);
    require_ok(recall_result, "structure recall");
    REQUIRE(recall_result->hits.size() == 1);
    CHECK(recall_result->hits.front().memory == structured);
    CHECK(recall_result->hits.front().score.structure_q16 == 65536);
    auto explain_result = harness.store->explain(structured_query);
    REQUIRE(explain_result);
    CHECK(explain_result->recall == *recall_result);
    CHECK(explain_result->query_terms == std::vector<std::string>{"铜锁"});
    CHECK(explain_result->candidate_limit == structured_query.candidate_limit);

    auto word = harness.store->recall(harness.query(scope, "copper"));
    REQUIRE(word);
    REQUIRE(word->hits.size() == 1);
    CHECK(word->hits.front().memory == plain);

    MemoryRecallRequest late_query = harness.query(scope, "copper");
    late_query.recency_window_ms = 1000;
    late_query.reference_time_ms = 11000;
    auto late = harness.store->recall(late_query);
    REQUIRE(late);
    REQUIRE(late->hits.size() == 1);
    CHECK(late->hits.front().score.recency_q16 < 65536);

    // Deliberately make the derived projection stale; reads fail closed and rebuild
    // restores identical hits without changing authority rows.
    world_pg::Args meta_args;
    meta_args.id(scope.tenant);
    meta_args.id(scope.world);
    meta_args.id(scope.owner);
    meta_args.id(scope.persona);
    meta_args.id(scope.session);
    cell_pg::sql(fixture->conn,
        "UPDATE oly_cell.memory_index_meta SET watermark = 0 WHERE tenant_id=$1 "
        "AND world_id=$2 AND owner_id=$3 AND persona_id=$4 AND session_id=$5",
        meta_args);
    auto stale = harness.store->recall(harness.query(scope, "copper"));
    REQUIRE_FALSE(stale);
    CHECK(stale.error().code == "memory.index_stale");

    const auto rebuild_started = std::chrono::steady_clock::now();
    auto rebuilt = harness.store->rebuild_scope(scope);
    REQUIRE(rebuilt);
    const auto rebuild_elapsed = std::chrono::steady_clock::now() - rebuild_started;
    CHECK(rebuilt->rebuilt_records == 2);
    CHECK(rebuilt->active_docs == 2);
    auto restored = harness.store->recall(harness.query(scope, "copper"));
    REQUIRE(restored);
    REQUIRE(restored->hits.size() == 1);
    CHECK(restored->hits.front().memory == plain);
    auto restored_explain = harness.store->explain(harness.query(scope, "copper"));
    REQUIRE(restored_explain);
    CHECK(restored_explain->recall == *restored);
    auto stats = harness.store->index_stats(scope);
    REQUIRE(stats);
    CHECK(stats->active_docs == 2);
    CHECK(stats->watermark == rebuilt->watermark);
    INFO("PostgreSQL scoped memory rebuild elapsed_us="
         << std::chrono::duration_cast<std::chrono::microseconds>(rebuild_elapsed).count());
}


TEST_CASE("F3 PostgreSQL retention policies expire reads and forget is terminal",
          "[integration][cell_pg][memory]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    MemoryHarness harness{*fixture};
    MemoryHarness& h = harness;
    const MemoryScope scope = h.scope();
    const auto plain = h.new_memory();
    const auto old = h.new_memory();
    const auto missing = h.new_memory();
    const auto base = world_pg::wall_now(fixture->conn);
    require_ok(h.store->put_revision(
                   h.put(scope, plain, 0, "shared copper fact", 1, base, base)),
               "put plain");
    require_ok(h.store->put_revision(
                   h.put(scope, old, 0, "shared copper legacy", 1, base, base - 120000)),
               "put old");

    auto make_set = [&](std::int64_t retention_ms) {
        memory::MemorySetRetentionRequest request;
        request.scope = scope;
        request.retention_ms = retention_ms;
        request.identity = h.identity(scope, memory::memory_retention_set_action,
                                      h.new_command(), base);
        request.digest = memory::digest_memory_set_retention(request).value();
        return request;
    };
    auto make_forget = [&](MemoryId memory, std::string reason) {
        memory::MemoryForgetRequest request;
        request.scope = scope;
        request.memory = memory;
        request.reason = std::move(reason);
        request.identity = h.identity(scope, memory::memory_forget_action, h.new_command(),
                                      base);
        request.digest = memory::digest_memory_forget(request).value();
        return request;
    };

    auto default_policy = h.store->get_retention(scope);
    require_ok(default_policy, "default retention policy");
    CHECK(default_policy->revision == 0);
    CHECK(default_policy->retention_ms == 0);
    CHECK(default_policy->updated_by.is_nil());
    CHECK(default_policy->command.is_nil());
    CHECK(default_policy->updated_at_ms == 0);

    auto display = h.store->get(memory::MemoryGetRequest{scope, plain});
    require_ok(display, "get plain");
    CHECK(display->retention_state == memory::MemoryRetentionState::retained);

    const auto retention_request = make_set(60000);
    auto applied = h.store->set_retention(retention_request);
    require_ok(applied, "set retention 60s");
    CHECK_FALSE(applied->replayed);
    CHECK(applied->policy.revision == 1);
    CHECK(applied->policy.retention_ms == 60000);
    CHECK(applied->policy.updated_by == scope.owner);
    CHECK(applied->policy.command == retention_request.identity.key.command);
    CHECK(applied->policy.updated_at_ms == base);
    auto replayed = h.store->set_retention(retention_request);
    require_ok(replayed, "replay retention");
    CHECK(replayed->replayed);
    CHECK(replayed->policy == applied->policy);
    // Reuse the exact command id with a different policy must conflict.
    {
        auto same_command = make_set(0);
        same_command.identity = retention_request.identity;
        same_command.digest = memory::digest_memory_set_retention(same_command).value();
        auto rejected = h.store->set_retention(same_command);
        REQUIRE_FALSE(rejected);
        CHECK(rejected.error().code == "memory.identity_conflict");
    }
    auto fetched_policy = h.store->get_retention(scope);
    require_ok(fetched_policy, "get retention policy");
    CHECK(*fetched_policy == applied->policy);

    auto plain_view = h.store->get(memory::MemoryGetRequest{scope, plain});
    require_ok(plain_view, "get retained plain");
    CHECK(plain_view->retention_state == memory::MemoryRetentionState::retained);
    auto old_view = h.store->get(memory::MemoryGetRequest{scope, old});
    require_ok(old_view, "get expired old");
    CHECK(old_view->retention_state == memory::MemoryRetentionState::expired);
    auto filtered = h.store->recall(h.query(scope, "shared"));
    require_ok(filtered, "recall after expiry");
    REQUIRE(filtered->hits.size() == 1);
    CHECK(filtered->hits.front().memory == plain);
    auto explained = h.store->explain(h.query(scope, "shared"));
    require_ok(explained, "explain after expiry");
    CHECK(explained->recall == *filtered);

    auto disabled = h.store->set_retention(make_set(0));
    require_ok(disabled, "disable retention");
    CHECK(disabled->policy.revision == 2);
    CHECK(disabled->policy.retention_ms == 0);
    auto restored = h.store->recall(h.query(scope, "shared"));
    require_ok(restored, "recall after disabling retention");
    CHECK(restored->hits.size() == 2);

    auto forget_request = make_forget(old, "erase personal data");
    auto forgotten = h.store->forget(forget_request);
    require_ok(forgotten, "forget old");
    CHECK_FALSE(forgotten->replayed);
    CHECK(forgotten->forget.scope == scope);
    CHECK(forgotten->forget.memory == old);
    CHECK(forgotten->forget.reason == "erase personal data");
    CHECK(forgotten->forget.actor == scope.owner);
    CHECK(forgotten->forget.command == forget_request.identity.key.command);
    CHECK(forgotten->forget.forgotten_at_ms == base);
    auto evidence = h.store->get_forget(scope, old);
    require_ok(evidence, "get forget evidence");
    CHECK(*evidence == forgotten->forget);
    auto replay_forget = h.store->forget(forget_request);
    require_ok(replay_forget, "replay forget");
    CHECK(replay_forget->replayed);
    CHECK(replay_forget->forget == forgotten->forget);
    {
        auto same_command = make_forget(old, "different reason");
        same_command.identity = forget_request.identity;
        same_command.digest = memory::digest_memory_forget(same_command).value();
        auto rejected = h.store->forget(same_command);
        REQUIRE_FALSE(rejected);
        CHECK(rejected.error().code == "memory.identity_conflict");
    }
    auto again = h.store->forget(make_forget(old, "again"));
    REQUIRE_FALSE(again);
    CHECK(again.error().code == "memory.forget_conflict");
    auto absent = h.store->forget(make_forget(missing, "missing"));
    REQUIRE_FALSE(absent);
    CHECK(absent.error().code == "memory.not_found");
    auto no_evidence = h.store->get_forget(scope, plain);
    REQUIRE_FALSE(no_evidence);
    CHECK(no_evidence.error().code == "memory.forget_not_found");

    auto forgotten_view = h.store->get(memory::MemoryGetRequest{scope, old});
    require_ok(forgotten_view, "get forgotten evidence");
    CHECK(forgotten_view->retention_state == memory::MemoryRetentionState::forgotten);
    CHECK(forgotten_view->effective_content == "shared copper legacy");
    auto after_forget = h.store->recall(h.query(scope, "shared"));
    require_ok(after_forget, "recall after forget");
    REQUIRE(after_forget->hits.size() == 1);
    CHECK(after_forget->hits.front().memory == plain);
    auto legacy_hits = h.store->recall(h.query(scope, "legacy"));
    require_ok(legacy_hits, "recall forgotten term");
    CHECK(legacy_hits->hits.empty());

    auto revived = h.store->put_revision(
        h.put(scope, old, 1, "revived content", 1, base, base));
    REQUIRE_FALSE(revived);
    CHECK(revived.error().code == "memory.forgotten_terminal");
    auto restore_review = h.store->review(h.review(scope, old, 1, 0,
                                                   MemoryOverlayOp::Restore, "", 0.0));
    REQUIRE_FALSE(restore_review);
    CHECK(restore_review.error().code == "memory.forgotten_terminal");
    auto legacy_bind =
        h.store->bind_legacy(h.bind(scope, fingerprint(0x91), old, 1));
    REQUIRE_FALSE(legacy_bind);
    CHECK(legacy_bind.error().code == "memory.forgotten_terminal");
    auto merge_into = h.store->review(
        h.review(scope, plain, 1, 0, MemoryOverlayOp::Merge, "", 0.0, old));
    REQUIRE_FALSE(merge_into);
    CHECK(merge_into.error().code == "memory.forgotten_terminal");

    auto rebuilt = h.store->rebuild_scope(scope);
    require_ok(rebuilt, "rebuild scoped memory");
    CHECK(rebuilt->rebuilt_records == 2);
    CHECK(rebuilt->active_docs == 1);
    auto after_rebuild = h.store->recall(h.query(scope, "shared"));
    require_ok(after_rebuild, "recall after rebuild");
    REQUIRE(after_rebuild->hits.size() == 1);
    CHECK(after_rebuild->hits.front().memory == plain);

    // Direct SQL cannot rewrite or delete policy/forget evidence, nor revive a
    // forgotten memory through authority inserts or head updates.
    world_pg::Args policy_args;
    policy_args.id(scope.tenant);
    policy_args.id(scope.world);
    policy_args.id(scope.owner);
    policy_args.id(scope.persona);
    policy_args.id(scope.session);
    world_pg::Args forget_args = policy_args;
    forget_args.id(old);
    world_pg::expect_sql_error(
        fixture->conn,
        "UPDATE oly_cell.memory_scope_retention_policies SET retention_ms = 0 "
        "WHERE tenant_id=$1 AND world_id=$2 AND owner_id=$3 AND persona_id=$4 "
        "AND session_id=$5",
        policy_args, "memory.retention_policy_immutable");
    world_pg::expect_sql_error(
        fixture->conn,
        "DELETE FROM oly_cell.memory_scope_retention_policies "
        "WHERE tenant_id=$1 AND world_id=$2 AND owner_id=$3 AND persona_id=$4 "
        "AND session_id=$5",
        policy_args, "memory.retention_policy_immutable");
    world_pg::expect_sql_error(fixture->conn,
                               "TRUNCATE oly_cell.memory_scope_retention_policies",
                               "memory.truncate_denied");
    world_pg::expect_sql_error(
        fixture->conn,
        "UPDATE oly_cell.memory_forgets SET reason = 'x' "
        "WHERE tenant_id=$1 AND world_id=$2 AND owner_id=$3 AND persona_id=$4 "
        "AND session_id=$5 AND memory_id=$6",
        forget_args, "memory.forget_immutable");
    world_pg::expect_sql_error(
        fixture->conn,
        "DELETE FROM oly_cell.memory_forgets "
        "WHERE tenant_id=$1 AND world_id=$2 AND owner_id=$3 AND persona_id=$4 "
        "AND session_id=$5 AND memory_id=$6",
        forget_args, "memory.forget_immutable");
    world_pg::expect_sql_error(fixture->conn, "TRUNCATE oly_cell.memory_forgets",
                               "memory.truncate_denied");
    world_pg::expect_sql_error(
        fixture->conn,
        "INSERT INTO oly_cell.memory_revisions (tenant_id, world_id, owner_id, "
        "persona_id, session_id, memory_id, revision, kind, content, content_digest, "
        "structure_schema, lexicon_version, subject, predicate, object_value, "
        "object_type, valid_from_ms, valid_to_ms, observed_at_ms, confidence, "
        "importance, decay_half_life_ms, source_seq, inducer_version, recorded_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,2,1,'revived',decode(repeat('00',32),'hex'),0,'',"
        "'','','',0,0,NULL,1000,1,0,0,1,'v1',1000)",
        forget_args, "memory.forgotten_terminal");
    world_pg::expect_sql_error(
        fixture->conn,
        "UPDATE oly_cell.memory_heads SET updated_at_ms = updated_at_ms "
        "WHERE tenant_id=$1 AND world_id=$2 AND owner_id=$3 AND persona_id=$4 "
        "AND session_id=$5 AND memory_id=$6",
        forget_args, "memory.forgotten_terminal");
    world_pg::Args overlay_args = forget_args;
    overlay_args.id(scope.owner);
    overlay_args.id(h.new_command());
    world_pg::expect_sql_error(
        fixture->conn,
        "INSERT INTO oly_cell.memory_overlays (tenant_id, world_id, owner_id, "
        "persona_id, session_id, memory_id, overlay_revision, base_candidate_revision, "
        "op, operator_id, command_id, content, importance, merge_target, recorded_at_ms) "
        "VALUES ($1,$2,$3,$4,$5,$6,1,1,'restore',$7,$8,'',0,NULL,1000)",
        overlay_args, "memory.forgotten_terminal");
    world_pg::expect_sql_error(
        fixture->conn,
        "INSERT INTO oly_cell.memory_legacy_bindings (tenant_id, world_id, owner_id, "
        "persona_id, session_id, legacy_fingerprint, memory_id, candidate_revision, "
        "bound_at_ms) VALUES ($1,$2,$3,$4,$5,decode(repeat('77',32),'hex'),$6,1,1000)",
        forget_args, "memory.forgotten_terminal");
}

TEST_CASE("F3 PostgreSQL memory listing filters states and paginates within a scope",
          "[integration][cell_pg][memory]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    MemoryHarness harness{*fixture};
    MemoryHarness& h = harness;
    const MemoryScope scope = h.scope();
    const MemoryScope other_scope = h.scope();
    const auto base = world_pg::wall_now(fixture->conn);

    const auto put_with_kind = [&](const MemoryScope& target, MemoryId memory,
                                   MemoryKind kind, std::string content,
                                   std::int64_t issued_at) {
        auto request = h.put(target, memory, 0, std::move(content), 1, issued_at,
                             issued_at);
        request.input.kind = kind;
        request.digest = memory::digest_memory_put_revision(request).value();
        return h.store->put_revision(request);
    };
    const auto make_forget = [&](const MemoryScope& target, MemoryId memory) {
        memory::MemoryForgetRequest request;
        request.scope = target;
        request.memory = memory;
        request.reason = "retired";
        request.identity = h.identity(target, memory::memory_forget_action, h.new_command(),
                                      base);
        request.digest = memory::digest_memory_forget(request).value();
        return request;
    };

    const auto live_fact = h.new_memory();
    const auto live_episode = h.new_memory();
    const auto deleted = h.new_memory();
    const auto merged = h.new_memory();
    const auto forgotten = h.new_memory();
    const auto expired = h.new_memory();
    const auto other_memory = h.new_memory();

    require_ok(put_with_kind(scope, live_fact, MemoryKind::fact, "live fact one", base),
               "put live fact");
    require_ok(put_with_kind(scope, live_episode, MemoryKind::episode, "episode live",
                             base),
               "put episode");
    require_ok(put_with_kind(scope, deleted, MemoryKind::fact, "deleted fact", base),
               "put deleted");
    require_ok(put_with_kind(scope, merged, MemoryKind::summary, "merged summary", base),
               "put merged");
    require_ok(put_with_kind(scope, forgotten, MemoryKind::fact, "forgotten fact", base),
               "put forgotten");
    require_ok(put_with_kind(scope, expired, MemoryKind::fact, "expired fact",
                             base - 120000),
               "put expired");
    require_ok(put_with_kind(other_scope, other_memory, MemoryKind::fact, "other fact",
                             base),
               "put other scope");
    require_ok(h.store->review(h.review(scope, deleted, 1, 0, MemoryOverlayOp::Delete, "",
                                        0.0)),
               "delete");
    require_ok(h.store->review(h.review(scope, merged, 1, 0, MemoryOverlayOp::Merge, "",
                                        0.0, live_fact)),
               "merge");
    require_ok(h.store->forget(make_forget(scope, forgotten)), "forget");
    {
        memory::MemorySetRetentionRequest policy;
        policy.scope = scope;
        policy.retention_ms = 60000;
        policy.identity = h.identity(scope, memory::memory_retention_set_action,
                                     h.new_command(), base);
        policy.digest = memory::digest_memory_set_retention(policy).value();
        require_ok(h.store->set_retention(policy), "set retention");
    }

    const auto ids_of = [](const memory::MemoryListPage& page) {
        std::vector<MemoryId> ids;
        for (const auto& view : page.memories) ids.push_back(view.memory);
        return ids;
    };
    const auto sorted = [](std::vector<MemoryId> ids) {
        std::sort(ids.begin(), ids.end());
        return ids;
    };

    const auto expect_page = [&](memory::MemoryListRequest request,
                                 std::vector<MemoryId> expected, bool truncated,
                                 const char* label) {
        auto page = h.store->list(request);
        require_ok(page, label);
        const auto expected_sorted = sorted(std::move(expected));
        INFO(label << ": page size " << page->memories.size());
        CHECK(ids_of(*page) == expected_sorted);
        CHECK(page->truncated == truncated);
        for (const auto& view : page->memories) {
            CHECK(view.scope == request.scope);
            CHECK(view.scope.owner == request.scope.owner);
        }
        return *page;
    };

    memory::MemoryListRequest base_request;
    base_request.scope = scope;

    // Default listing: active + retained only, ordered by memory id.
    const auto live = expect_page(base_request, {live_fact, live_episode}, false, "live");
    for (const auto& view : live.memories) {
        CHECK(view.effective_state == MemoryEffectiveState::active);
        CHECK(view.retention_state == memory::MemoryRetentionState::retained);
        CHECK(view.retention_state != memory::MemoryRetentionState::expired);
    }
    for (std::size_t i = 0; i < live.memories.size(); ++i) {
        if (live.memories[i].memory == live_fact) {
            CHECK(live.memories[i].revision.kind == MemoryKind::fact);
            CHECK(live.memories[i].effective_content == "live fact one");
        } else {
            CHECK(live.memories[i].memory == live_episode);
            CHECK(live.memories[i].revision.kind == MemoryKind::episode);
            CHECK(live.memories[i].effective_content == "episode live");
        }
    }

    // Exact-scope isolation: another scope with the same harness never appears.
    {
        memory::MemoryListRequest other;
        other.scope = other_scope;
        const auto page = expect_page(other, {other_memory}, false, "other scope");
        CHECK(page.memories[0].effective_content == "other fact");
    }

    // Orthogonal filters over kind, overlay state and retention class.
    {
        memory::MemoryListRequest request = base_request;
        request.kind = MemoryKind::episode;
        (void)expect_page(request, {live_episode}, false, "kind episode");
    }
    {
        memory::MemoryListRequest request = base_request;
        request.effective_state = MemoryEffectiveState::deleted;
        const auto page =
            expect_page(request, {deleted}, false, "state deleted");
        CHECK(page.memories[0].effective_content == "deleted fact");
    }
    {
        memory::MemoryListRequest request = base_request;
        request.effective_state = MemoryEffectiveState::merged;
        const auto page = expect_page(request, {merged}, false, "state merged");
        CHECK(page.memories[0].revision.kind == MemoryKind::summary);
        CHECK(page.memories[0].overlay.merge_target == live_fact);
    }
    {
        memory::MemoryListRequest request = base_request;
        request.retention_state = memory::MemoryRetentionState::expired;
        const auto page = expect_page(request, {expired}, false, "retention expired");
        CHECK(page.memories[0].effective_content == "expired fact");
        CHECK(page.memories[0].effective_state == MemoryEffectiveState::active);
    }
    {
        memory::MemoryListRequest request = base_request;
        request.retention_state = memory::MemoryRetentionState::forgotten;
        const auto page = expect_page(request, {forgotten}, false, "retention forgotten");
        CHECK(page.memories[0].effective_content == "forgotten fact");
    }
    {
        memory::MemoryListRequest request = base_request;
        request.effective_state.reset();
        (void)expect_page(request, {live_fact, live_episode, deleted, merged},
                          false, "state any");
    }
    {
        memory::MemoryListRequest request = base_request;
        request.effective_state.reset();
        request.retention_state.reset();
        const auto page = expect_page(
            request, {live_fact, live_episode, deleted, merged, forgotten, expired},
            false, "all rows");
        CHECK(page.memories.size() == 6);
    }
    {
        memory::MemoryListRequest request = base_request;
        request.effective_state.reset();
        request.retention_state.reset();
        request.kind = MemoryKind::fact;
        (void)expect_page(request,
                          {live_fact, deleted, forgotten, expired}, false,
                          "all facts");
    }

    // Keyset pagination: strict ascending id order, lookahead marks truncation.
    {
        memory::MemoryListRequest request = base_request;
        request.limit = 1;
        const auto first = expect_page(request, {live_fact < live_episode ? live_fact
                                                                           : live_episode},
                                       true, "live page one");
        request.after_memory = first.memories[0].memory;
        (void)expect_page(request, {live_fact < live_episode ? live_episode : live_fact},
                          false, "live page two");
    }
    {
        memory::MemoryListRequest request = base_request;
        request.effective_state.reset();
        request.retention_state.reset();
        request.limit = 2;
        std::vector<MemoryId> all_ids{live_fact, live_episode, deleted,
                                      merged,    forgotten,   expired};
        std::sort(all_ids.begin(), all_ids.end());
        std::vector<MemoryId> walked;
        for (std::size_t offset = 0; offset < all_ids.size(); offset += 2) {
            const std::size_t remaining = all_ids.size() - offset;
            const std::size_t take = remaining > 2 ? 2 : remaining;
            const bool truncated = remaining > 2;
            std::vector<MemoryId> expected(all_ids.begin() +
                                               static_cast<std::ptrdiff_t>(offset),
                                           all_ids.begin() +
                                               static_cast<std::ptrdiff_t>(offset + take));
            auto page = h.store->list(request);
            require_ok(page, "walk page");
            CHECK(ids_of(*page) == expected);
            CHECK(page->truncated == truncated);
            for (const auto& id : ids_of(*page)) walked.push_back(id);
            request.after_memory = expected.back();
        }
        CHECK(walked == all_ids);
        auto done = h.store->list(request);
        require_ok(done, "after last");
        CHECK(done->memories.empty());
        CHECK_FALSE(done->truncated);
    }

    // Validation fails closed in the service-facing store.
    {
        memory::MemoryListRequest invalid = base_request;
        invalid.limit = 0;
        auto rejected = h.store->list(invalid);
        REQUIRE_FALSE(rejected);
        CHECK(rejected.error().code == "memory.invalid_limit");
        invalid.limit = memory::max_scoped_memory_list_limit + 1;
        rejected = h.store->list(invalid);
        CHECK(rejected.error().code == "memory.invalid_limit");
        invalid.limit = memory::default_scoped_memory_list_limit;
        invalid.after_memory = MemoryId{};
        rejected = h.store->list(invalid);
        CHECK(rejected.error().code == "memory.invalid_memory");
        invalid.after_memory.reset();
        invalid.scope = MemoryScope{};
        rejected = h.store->list(invalid);
        CHECK(rejected.error().code == "memory.invalid_scope");
    }
}

TEST_CASE("Memory PG merges caller-owned scopes with composite keyset cursors",
          "[integration][cell_pg][memory]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    MemoryHarness h{*fixture};

    const MemoryScope root_scope = h.scope();
    const auto tenant = root_scope.tenant;
    const auto world = root_scope.world;
    const auto owner = root_scope.owner;
    const PrincipalId p1 = h.new_principal();
    const PrincipalId p2 = h.new_principal();
    const SessionId s1 = h.new_session();
    const SessionId s2 = h.new_session();

    // Four scopes under the same owner plus a foreign owner's scope.
    const MemoryScope scope_a{tenant, world, owner, p1, s1};
    const MemoryScope scope_b{tenant, world, owner, p1, s2};
    const MemoryScope scope_c{tenant, world, owner, p2, s1};
    const MemoryScope scope_d{tenant, world, owner, p2, s2};
    const MemoryScope foreign{tenant, world, h.new_principal(), p1, s1};

    std::vector<std::pair<MemoryScope, MemoryId>> seeded;
    for (const auto& target : {scope_a, scope_b, scope_c, scope_d}) {
        for (int i = 0; i < 2; ++i) {
            const auto memory = h.new_memory();
            require_ok(h.store->put_revision(h.put(target, memory, 0,
                                                  "cross scope memory " +
                                                      std::to_string(seeded.size()))),
                       "seed cross-scope memory");
            seeded.emplace_back(target, memory);
        }
    }
    const auto foreign_memory = h.new_memory();
    require_ok(h.store->put_revision(h.put(foreign, foreign_memory, 0, "foreign secret")),
               "seed foreign owner memory");

    std::sort(seeded.begin(), seeded.end(), [](const auto& a, const auto& b) {
        if (a.first.persona != b.first.persona) return a.first.persona < b.first.persona;
        if (a.first.session != b.first.session) return a.first.session < b.first.session;
        return a.second < b.second;
    });

    const auto expected_keys = [&] {
        std::vector<MemoryId> out;
        for (const auto& item : seeded) out.push_back(item.second);
        return out;
    }();

    // Fully merged list across all caller-owned personas/sessions.
    memory::MemoryListRequest base;
    base.scope = memory::MemoryListScope{tenant, world, owner};
    const auto full = h.store->list(base);
    require_ok(full, "full merged memory list");
    REQUIRE(full->memories.size() == seeded.size());
    for (std::size_t i = 0; i < full->memories.size(); ++i) {
        CHECK(full->memories[i].memory == expected_keys[i]);
        CHECK(full->memories[i].scope.owner == owner);
    }

    // Keyset walk with limit=3 over composite (persona, session, memory) cursor.
    memory::MemoryListRequest walk = base;
    walk.limit = 3;
    std::vector<MemoryId> walked;
    while (true) {
        auto page = h.store->list(walk);
        require_ok(page, "cross-scope walk page");
        for (const auto& v : page->memories) walked.push_back(v.memory);
        if (!page->truncated) break;
        const auto& last = page->memories.back();
        walk.after_persona = last.scope.persona;
        walk.after_session = last.scope.session;
        walk.after_memory = last.memory;
    }
    CHECK(walked == expected_keys);

    // Single-dimension filters narrow without merging foreign scopes.
    {
        memory::MemoryListRequest by_persona = base;
        by_persona.scope.persona = p1;
        const auto page = h.store->list(by_persona);
        require_ok(page, "persona-only filter");
        CHECK(page->memories.size() == 4);
        for (const auto& v : page->memories) CHECK(v.scope.persona == p1);

        memory::MemoryListRequest by_session = base;
        by_session.scope.session = s2;
        const auto by_s = h.store->list(by_session);
        require_ok(by_s, "session-only filter");
        CHECK(by_s->memories.size() == 4);
        for (const auto& v : by_s->memories) CHECK(v.scope.session == s2);
    }

    // Partial/ambiguous cursors are rejected by both store entry and domain validator.
    auto bad = walk;
    bad.after_persona.reset();
    bad.after_session.reset();
    auto rejected = h.store->list(bad);
    CHECK_FALSE(rejected.has_value());
    CHECK(rejected.error().code == "memory.invalid_query");
}


TEST_CASE("F3 PostgreSQL recall kind filter, persona session pool and reference parity",
          "[integration][cell_pg][memory]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    MemoryHarness harness{*fixture};
    memory::InMemoryScopedMemoryStore reference{[]() { return std::int64_t{1000}; }};

    const MemoryScope base = harness.scope();
    MemoryScope s2 = base;
    s2.session = harness.new_session();
    MemoryScope other_persona = base;
    other_persona.persona = harness.new_principal();
    other_persona.session = harness.new_session();
    MemoryScope other_owner = base;
    other_owner.owner = harness.new_principal();
    other_owner.session = harness.new_session();

    struct Item {
        MemoryScope scope;
        memory::MemoryKind kind;
        std::int64_t observed;
        double importance;
        std::string content;
    };
    const std::vector<Item> items = {
        {base, memory::MemoryKind::fact, 1000, 0.6, "copper lock alpha"},
        {base, memory::MemoryKind::episode, 2000, 0.6, "copper lock beta"},
        {base, memory::MemoryKind::summary, 1500, 0.7, "copper lock gamma"},
        {s2, memory::MemoryKind::fact, 1800, 0.6, "copper lock delta"},
        {s2, memory::MemoryKind::fact, 500, 0.9, "older copper lock epsilon"},
        {other_persona, memory::MemoryKind::fact, 3000, 1.0, "copper lock foreign persona"},
        {other_owner, memory::MemoryKind::fact, 3500, 1.0, "copper lock foreign owner"},
    };
    for (const auto& item : items) {
        auto req = harness.put(item.scope, harness.new_memory(), 0, item.content, 1,
                               item.observed);
        req.input.kind = item.kind;
        req.input.importance = item.importance;
        req.digest = memory::digest_memory_put_revision(req).value();
        require_ok(harness.store->put_revision(req), "pg seed");
        require_ok(reference.put_revision(req), "reference seed");
    }

    auto compare_recall = [&](memory::MemoryRecallRequest request,
                              std::size_t expected_hits) {
        auto pg = harness.store->recall(request);
        auto ref = reference.recall(request);
        require_ok(pg, "pg recall");
        require_ok(ref, "ref recall");
        CHECK(pg->hits == ref->hits);
        CHECK(pg->stats.truncated == ref->stats.truncated);
        CHECK(pg->stats.candidates_considered == ref->stats.candidates_considered);
        CHECK(pg->stats.visible_scopes == ref->stats.visible_scopes);
        CHECK(pg->hits.size() == expected_hits);
        auto explained = harness.store->explain(request);
        require_ok(explained, "pg explain");
        CHECK(explained->recall == *pg);
        auto ref_explained = reference.explain(request);
        require_ok(ref_explained, "ref explain");
        REQUIRE(explained->visibility.size() == ref_explained->visibility.size());
        for (std::size_t i = 0; i < explained->visibility.size(); ++i) {
            CHECK(explained->visibility[i].session ==
                  ref_explained->visibility[i].session);
            CHECK(explained->visibility[i].from_seq ==
                  ref_explained->visibility[i].from_seq);
            CHECK(explained->visibility[i].to_seq ==
                  ref_explained->visibility[i].to_seq);
        }
        return pg->hits;
    };

    MemoryRecallRequest q = harness.query(base, "copper lock");
    q.reference_time_ms = 10000;
    compare_recall(q, 3);

    q.kind = memory::MemoryKind::fact;
    auto fact_hits = compare_recall(q, 1);
    CHECK(fact_hits[0].kind == memory::MemoryKind::fact);
    q.kind.reset();

    q.include_persona_sessions = true;
    auto cross_hits = compare_recall(q, 5);
    for (const auto& hit : cross_hits) {
        CHECK(hit.scope.owner == base.owner);
        CHECK(hit.scope.persona == base.persona);
        CHECK((hit.scope.session == base.session || hit.scope.session == s2.session));
    }

    // Small candidate_limit under cross-session pool: reference and PG must select the
    // exact same top observed_at candidates before scoring.
    q.candidate_limit = 2;
    q.limit = 2;
    auto capped_hits = compare_recall(q, 2);
    REQUIRE(capped_hits.size() == 2);
    bool found_beta = false;
    for (const auto& hit : capped_hits) {
        if (hit.content == "copper lock beta") found_beta = true;
    }
    CHECK(found_beta);

    // Other persona with persona pool never sees base's sessions.
    auto foreign_q = harness.query(other_persona, "copper lock");
    foreign_q.reference_time_ms = 10000;
    foreign_q.include_persona_sessions = true;
    auto foreign = harness.store->recall(foreign_q);
    require_ok(foreign, "foreign persona pool");
    REQUIRE(foreign->hits.size() == 1);
    CHECK(foreign->hits[0].scope.owner == other_persona.owner);
    CHECK(foreign->hits[0].scope.persona == other_persona.persona);

    // Session pool bound fails closed on PG above 64 sessions.
    const MemoryScope overflow_base = harness.scope();
    for (unsigned int i = 0; i <= memory::max_scoped_memory_persona_sessions; ++i) {
        MemoryScope s = overflow_base;
        s.session = harness.new_session();
        auto req = harness.put(s, harness.new_memory(), 0, "bounded token", 1, 1000);
        require_ok(harness.store->put_revision(req), "overflow seed");
    }
    auto overflow_q = harness.query(overflow_base, "bounded");
    overflow_q.include_persona_sessions = true;
    const auto overflow = harness.store->recall(overflow_q);
    REQUIRE_FALSE(overflow.has_value());
    CHECK(overflow.error().code == "memory.visibility_limit_exceeded");
}


namespace {

oly::memory::MemoryShareIssueRequest pg_share_issue(MemoryHarness& h,
                                                    const MemoryScope& scope,
                                                    PrincipalId grantee,
                                                    std::uint64_t perms,
                                                    std::optional<SessionId> session,
                                                    std::optional<std::int64_t> expires) {
    oly::memory::MemoryShareIssueRequest r;
    r.tenant = scope.tenant;
    r.world = scope.world;
    r.grantor = scope.owner;
    r.grantee = grantee;
    r.persona = scope.persona;
    r.session = session;
    r.permissions = perms;
    r.expires_at_ms = expires;
    const auto cmd = h.new_command();
    r.grant_id = memory::memory_share_derive_id(r.tenant, r.world, r.grantor, cmd);
    r.identity = h.identity(scope, memory::memory_share_issue_action, cmd);
    r.identity.key.resource.stream = cell::StreamId::from_bytes(
        memory::memory_share_control_session(r.tenant, r.world, r.grantor).bytes());
    r.digest = memory::digest_memory_share_issue(r).value();
    return r;
}

oly::memory::MemoryShareRevokeRequest pg_share_revoke(MemoryHarness& h,
                                                      const MemoryScope& scope,
                                                      memory::MemoryShareId gid,
                                                      PrincipalId actor) {
    oly::memory::MemoryShareRevokeRequest r;
    r.tenant = scope.tenant;
    r.world = scope.world;
    r.grant = gid;
    r.grantor = actor;
    const auto cmd = h.new_command();
    r.identity = h.identity(scope, memory::memory_share_revoke_action, cmd);
    r.identity.key.principal = actor;
    r.identity.key.resource.stream = cell::StreamId::from_bytes(
        memory::memory_share_control_session(r.tenant, r.world, actor).bytes());
    r.digest = memory::digest_memory_share_revoke(r).value();
    return r;
}

} // namespace

TEST_CASE("F3 PostgreSQL memory shares persist dual grants narrow reads and reject SQL tamper",
          "[integration][cell_pg][memory]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture = cell_pg::Fixture::open();
    REQUIRE(fixture != nullptr);
    MemoryHarness harness{*fixture};

    const MemoryScope s1 = harness.scope();
    MemoryScope s2 = s1;
    s2.session = harness.new_session();
    const PrincipalId reader = harness.new_principal();
    const auto m1 = harness.new_memory();
    const auto m2 = harness.new_memory();
    require_ok(harness.store->put_revision(harness.put(s1, m1, 0, "copper shared one", 1, 1000)),
               "seed s1");
    require_ok(harness.store->put_revision(harness.put(s2, m2, 0, "copper shared two", 1, 1000)),
               "seed s2");

    // read-only persona-wide share.
    auto issue = pg_share_issue(harness, s1, reader, memory::memory_share_perm_read,
                                std::nullopt, std::nullopt);
    auto granted = harness.store->issue_share(issue);
    require_ok(granted, "issue share");
    CHECK_FALSE(granted->replayed);
    const auto gid = granted->grant.grant;
    CHECK(granted->grant.issued_at_ms > 0);
    require_ok(harness.store->issue_share(issue), "replay issue");
    CHECK(harness.store->issue_share(issue)->replayed);

    // Restart durability: a brand new PostgresMemoryStore over the same DSN sees the grant.
    auto reopened = MemoryHarness::open_store(fixture->dsn);
    memory::MemoryShareGetRequest get_g{s1.tenant, s1.world, gid, reader};
    require_ok(reopened->get_share(get_g), "share visible to fresh store instance");

    // Cross-owner recall denied with only read permission, get/list allowed.
    memory::MemoryGetRequest gm1{s1, m1, reader, gid};
    require_ok(harness.store->get(gm1), "cross-owner get with read bit");
    memory::MemoryRecallRequest rq;
    rq.scope = s1;
    rq.query = "copper";
    rq.reference_time_ms = 5000;
    rq.requester = reader;
    rq.share_grant = gid;
    const auto no_recall = harness.store->recall(rq);
    REQUIRE_FALSE(no_recall.has_value());
    CHECK(no_recall.error().code == "memory.permission_denied");

    // Session-scoped recall share narrows recall to session 1 only.
    auto issue_r = pg_share_issue(harness, s1, reader, memory::memory_share_perm_recall,
                                  s1.session, std::nullopt);
    auto granted_r = harness.store->issue_share(issue_r);
    require_ok(granted_r, "issue recall share");
    auto gid_r = granted_r->grant.grant;
    rq.share_grant = gid_r;
    auto rec1 = harness.store->recall(rq);
    require_ok(rec1, "session-scoped recall");
    REQUIRE(rec1->hits.size() == 1);
    CHECK(rec1->hits[0].memory == m1);
    rq.include_persona_sessions = true;
    auto rec_pool = harness.store->recall(rq);
    require_ok(rec_pool, "pool narrowed to session share");
    REQUIRE(rec_pool->hits.size() == 1);
    CHECK(rec_pool->hits[0].memory == m1);

    // Direct SQL tamper backstops (superuser still subject to triggers).
    world_pg::Args targs;
    targs.id(s1.tenant);
    targs.id(s1.world);
    targs.id(gid);
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.memory_shares SET permissions = 3 WHERE tenant_id=$1 AND world_id=$2 AND grant_id=$3", targs,
        "memory.share_immutable");
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.memory_shares SET session_id = NULL WHERE tenant_id=$1 AND world_id=$2 AND grant_id=$3", targs,
        "memory.share_immutable");
    world_pg::expect_sql_error(fixture->conn,
        "DELETE FROM oly_cell.memory_shares WHERE tenant_id=$1 AND world_id=$2 AND grant_id=$3", targs, "memory.share_immutable");
    world_pg::expect_sql_error(fixture->conn,
        std::string{"TRUNCATE oly_cell.memory_shares"}, "memory.truncate_denied");

    // Revoke: non-grantor denied; owner revokes once; replay idempotent.
    const auto foreign_revoke = harness.store->revoke_share(pg_share_revoke(harness, s1, gid, reader));
    REQUIRE_FALSE(foreign_revoke.has_value());
    CHECK(foreign_revoke.error().code == "memory.permission_denied");
    const auto rv_req = pg_share_revoke(harness, s1, gid, s1.owner);
    const auto rv = harness.store->revoke_share(rv_req);
    require_ok(rv, "owner revoke");
    CHECK(rv->grant.revoked_at_ms.has_value());
    CHECK(harness.store->revoke_share(rv_req)->replayed);
    const auto rv2 = harness.store->revoke_share(pg_share_revoke(harness, s1, gid, s1.owner));
    REQUIRE_FALSE(rv2.has_value());
    CHECK(rv2.error().code == "memory.share_already_revoked");

    // Revoked grant can never be un-revoked by SQL and no longer authorizes reads.
    world_pg::expect_sql_error(fixture->conn,
        "UPDATE oly_cell.memory_shares SET revoked_at_ms = NULL WHERE tenant_id=$1 "
        "AND world_id=$2 AND grant_id=$3",
        targs, "memory.share_immutable");
    const auto after_rv = harness.store->get(gm1);
    REQUIRE_FALSE(after_rv.has_value());
    CHECK(after_rv.error().code == "memory.permission_denied");

    // Expiry evaluated on database wall clock: short-lived share expires without revoke.
    const auto wall = world_pg::wall_now(fixture->conn);
    auto short_share = pg_share_issue(harness, s1, reader, memory::memory_share_all_permissions,
                                      std::nullopt, wall + 300);
    auto short_g = harness.store->issue_share(short_share);
    require_ok(short_g, "short share issue");
    memory::MemoryGetRequest gm_short{s1, m1, reader, short_g->grant.grant};
    require_ok(harness.store->get(gm_short), "short share valid before expiry");
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    const auto expired = harness.store->get(gm_short);
    REQUIRE_FALSE(expired.has_value());
    CHECK(expired.error().code == "memory.permission_denied");

    memory::MemoryShareListRequest lq{s1.tenant, s1.world, s1.owner};
    lq.state = memory::MemoryShareState::expired;
    const auto expired_page = harness.store->list_shares(lq);
    require_ok(expired_page, "expired list");
    bool found_expired = false;
    for (const auto& g : expired_page->grants) {
        if (g.grant == short_g->grant.grant) found_expired = true;
    }
    CHECK(found_expired);
}
