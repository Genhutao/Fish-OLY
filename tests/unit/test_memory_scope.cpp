// F3 pure scoped memory domain tests: scope isolation, stable revisions,
// independent overlays, exact legacy fingerprint migration, lineage cutoffs,
// structured temporal scoring, shared recall/explain and incremental indexes.
#include <oly/memory/scoped_memory_store.hpp>

#include <oly/core/hash.hpp>
#include <oly/lineage/lineage.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::memory;

namespace {

template <typename Id>
Id test_id(unsigned char group, unsigned char suffix) {
    Ulid::Bytes bytes{};
    bytes[0] = static_cast<std::byte>(0x02);
    bytes[14] = static_cast<std::byte>(group);
    bytes[15] = static_cast<std::byte>(suffix);
    return Id::from_bytes(bytes);
}

MemoryScope make_scope(unsigned char owner = 1, unsigned char persona = 2,
                       unsigned char session = 3, unsigned char world = 4,
                       unsigned char tenant = 5) {
    return MemoryScope{test_id<cell::TenantId>(9, tenant),
                       test_id<world::WorldId>(8, world),
                       test_id<PrincipalId>(1, owner),
                       test_id<PrincipalId>(2, persona),
                       test_id<SessionId>(3, session)};
}

ContentId fingerprint(unsigned char suffix, std::uint16_t prefix = 0x33) {
    ContentId fp;
    fp.bytes.fill(static_cast<std::byte>(prefix));
    fp.bytes.back() = static_cast<std::byte>(suffix);
    return fp;
}

cell::CommandIdentity command_identity(const MemoryScope& scope, const char* action,
                                       unsigned char nonce) {
    cell::CommandIdentity identity;
    identity.format = cell::command_identity_version;
    identity.key.resource =
        cell::StreamKey{scope.tenant, cell::StreamId::from_bytes(scope.session.bytes())};
    identity.key.principal = scope.owner;
    identity.key.action = action;
    identity.key.command = test_id<CommandId>(7, nonce);
    identity.issuer_generation = cell::Generation{1};
    identity.issued_at = cell::UnixMillis{1000};
    identity.admission_until = cell::UnixMillis{2000};
    identity.authentication = fingerprint(0xaa, 0x44);
    return identity;
}

MemoryPutRevisionRequest put_request(const MemoryScope& scope, MemoryId memory,
                                     std::uint64_t expected, std::string content,
                                     unsigned char nonce, std::uint64_t source_seq = 1,
                                     std::int64_t observed_at = 1000) {
    MemoryPutRevisionRequest request;
    request.scope = scope;
    request.memory = memory;
    request.expected_revision = expected;
    request.input.content = std::move(content);
    request.input.source_seq = source_seq;
    request.input.observed_at_ms = observed_at;
    request.identity = command_identity(scope, memory_revision_put_action, nonce);
    request.digest = digest_memory_put_revision(request).value();
    return request;
}

MemoryReviewRequest review_request(const MemoryScope& scope, MemoryId memory,
                                   std::uint64_t expected_candidate,
                                   std::uint64_t expected_overlay, MemoryOverlayOp op,
                                   std::string content, double importance,
                                   MemoryId merge_target, unsigned char nonce) {
    MemoryReviewRequest request;
    request.scope = scope;
    request.memory = memory;
    request.expected_candidate_revision = expected_candidate;
    request.expected_overlay_revision = expected_overlay;
    request.op = op;
    request.content = std::move(content);
    request.importance = importance;
    request.merge_target = merge_target;
    request.identity = command_identity(scope, memory_review_action, nonce);
    request.digest = digest_memory_review(request).value();
    return request;
}

MemoryLegacyBindRequest bind_request(const MemoryScope& scope, ContentId legacy,
                                     MemoryId memory, std::uint64_t revision,
                                     unsigned char nonce) {
    MemoryLegacyBindRequest request;
    request.scope = scope;
    request.legacy_fingerprint = legacy;
    request.memory = memory;
    request.candidate_revision = revision;
    request.identity = command_identity(scope, memory_legacy_bind_action, nonce);
    request.digest = digest_memory_legacy_bind(request).value();
    return request;
}

MemoryRecallRequest query_for(const MemoryScope& scope, std::string query) {
    MemoryRecallRequest request;
    request.scope = scope;
    request.query = std::move(query);
    request.reference_time_ms = 1000;
    return request;
}

} // namespace

TEST_CASE("F3 validation, tokenizer, and command digests are strict",
          "[memory_scope]") {
    const MemoryScope scope = make_scope();
    InMemoryScopedMemoryStore store;

    CHECK(validate_memory_scope(scope));
    MemoryScope nil_scope = scope;
    nil_scope.world = world::WorldId{};
    CHECK_FALSE(validate_memory_scope(nil_scope));

    auto bad_utf8 = put_request(scope, test_id<MemoryId>(0, 1), 0, "ok", 1);
    bad_utf8.input.content = std::string("\xc3\x28", 2);
    bad_utf8.digest = digest_memory_put_revision(bad_utf8).value();
    auto bad_utf8_result = store.put_revision(bad_utf8);
    REQUIRE_FALSE(bad_utf8_result);
    CHECK(bad_utf8_result.error().code == "memory.invalid_content");

    auto bad_digest = put_request(scope, test_id<MemoryId>(0, 2), 0, "ok", 2);
    bad_digest.digest.hash = fingerprint(0x01);
    auto bad_digest_result = store.put_revision(bad_digest);
    REQUIRE_FALSE(bad_digest_result);
    CHECK(bad_digest_result.error().code == "memory.identity_conflict");

    auto bad_structure = put_request(scope, test_id<MemoryId>(0, 3), 0, "ok", 3);
    MemoryStructure structure{"v1", "subject", "BadPredicate", "object",
                              MemoryObjectType::entity};
    bad_structure.input.structure = structure;
    bad_structure.digest = digest_memory_put_revision(bad_structure).value();
    auto bad_structure_result = store.put_revision(bad_structure);
    REQUIRE_FALSE(bad_structure_result);
    CHECK(bad_structure_result.error().code == "memory.invalid_structure");

    auto bad_confidence = put_request(scope, test_id<MemoryId>(0, 4), 0, "ok", 4);
    bad_confidence.input.confidence = -0.0;
    bad_confidence.digest = digest_memory_put_revision(bad_confidence).value();
    REQUIRE_FALSE(store.put_revision(bad_confidence));
    CHECK(store.put_revision(bad_confidence).error().code == "memory.invalid_confidence");

    auto bad_review = review_request(scope, test_id<MemoryId>(0, 5), 1, 0,
                                     MemoryOverlayOp::Delete, "unexpected", 0.0,
                                     MemoryId{}, 5);
    REQUIRE_FALSE(store.review(bad_review));
    CHECK(store.review(bad_review).error().code == "memory.review_invalid");

    auto wrong_identity = put_request(scope, test_id<MemoryId>(0, 6), 0, "ok", 6);
    wrong_identity.identity.key.principal = test_id<PrincipalId>(1, 99);
    wrong_identity.digest = digest_memory_put_revision(wrong_identity).value();
    REQUIRE_FALSE(store.put_revision(wrong_identity));
    CHECK(store.put_revision(wrong_identity).error().code == "memory.invalid_identity");

    const auto english = memory_document_terms("Copper Lock copper!");
    REQUIRE(english);
    REQUIRE(english->size() == 2);
    CHECK((*english)[0] == MemoryTermFrequency{"copper", 2});
    CHECK((*english)[1] == MemoryTermFrequency{"lock", 1});

    const auto chinese = memory_document_terms("铜锁为旧制");
    REQUIRE(chinese);
    REQUIRE(chinese->size() == 4);
    bool saw_tong_suo = false;
    bool saw_jiu_zhi = false;
    for (const auto& term : *chinese) {
        saw_tong_suo |= term.term == "铜锁";
        saw_jiu_zhi |= term.term == "旧制";
    }
    CHECK(saw_tong_suo);
    CHECK(saw_jiu_zhi);

    auto bad_term = memory_document_terms(std::string("\xff", 1));
    REQUIRE_FALSE(bad_term);
    CHECK(bad_term.error().code == "memory.invalid_text");

    auto bad_limit = query_for(scope, "x");
    bad_limit.limit = 0;
    CHECK_FALSE(store.recall(bad_limit));
    CHECK(store.recall(bad_limit).error().code == "memory.invalid_limit");
    bad_limit = query_for(scope, "x");
    bad_limit.candidate_limit = 1025;
    CHECK_FALSE(store.recall(bad_limit));
    CHECK(store.recall(bad_limit).error().code == "memory.invalid_candidate_limit");
}

TEST_CASE("F3 stable revisions and versioned overlays preserve authority",
          "[memory_scope]") {
    const MemoryScope scope = make_scope(1, 2, 3);
    InMemoryScopedMemoryStore store;
    const MemoryId memory = test_id<MemoryId>(0, 1);
    const MemoryId other = test_id<MemoryId>(0, 2);

    auto created = store.put_revision(put_request(scope, memory, 0, "base content", 1));
    REQUIRE(created);
    CHECK(created->revision == 1);
    CHECK(created->overlay_revision == 0);
    CHECK(created->effective_state == MemoryEffectiveState::active);
    CHECK_FALSE(created->replayed);

    auto replayed_request = put_request(scope, memory, 0, "different content", 1);
    // Same command key + same digest is replay; a changed request conflicts before state.
    auto replay = store.put_revision(replayed_request);
    REQUIRE_FALSE(replay);
    CHECK(replay.error().code == "memory.identity_conflict");

    auto stale = store.put_revision(put_request(scope, memory, 0, "stale", 2));
    REQUIRE_FALSE(stale);
    CHECK(stale.error().code == "memory.revision_conflict");

    auto edited = store.review(review_request(scope, memory, 1, 0, MemoryOverlayOp::Edit,
                                              "manually edited", 0.0, MemoryId{}, 3));
    REQUIRE(edited);
    CHECK(edited->overlay_revision == 1);
    CHECK(edited->overlay_base_revision == 1);
    CHECK(edited->overlay.last_op == MemoryOverlayOp::Edit);
    CHECK(edited->overlay.edited_content == std::optional<std::string>{"manually edited"});

    auto second = store.put_revision(put_request(scope, memory, 1, "base revision two", 4));
    REQUIRE(second);
    CHECK(second->revision == 2);
    CHECK(second->overlay_revision == 1);
    CHECK(second->overlay_base_revision == 1);

    auto view = store.get(MemoryGetRequest{scope, memory});
    REQUIRE(view);
    CHECK(view->candidate_revision == 2);
    CHECK(view->revision.content == "base revision two");
    CHECK(view->effective_content == "manually edited");
    CHECK(view->overlay.base_candidate_revision == 1);
    CHECK(view->reviewed);

    auto candidate_conflict =
        store.review(review_request(scope, memory, 1, 1, MemoryOverlayOp::Delete, "", 0.0,
                                    MemoryId{}, 5));
    REQUIRE_FALSE(candidate_conflict);
    CHECK(candidate_conflict.error().code == "memory.review_candidate_conflict");
    auto overlay_conflict =
        store.review(review_request(scope, memory, 2, 0, MemoryOverlayOp::Delete, "", 0.0,
                                    MemoryId{}, 6));
    REQUIRE_FALSE(overlay_conflict);
    CHECK(overlay_conflict.error().code == "memory.review_overlay_conflict");

    auto deleted = store.review(review_request(scope, memory, 2, 1, MemoryOverlayOp::Delete, "",
                                               0.0, MemoryId{}, 7));
    REQUIRE(deleted);
    CHECK(deleted->effective_state == MemoryEffectiveState::deleted);
    auto hidden_query = query_for(scope, "manually");
    REQUIRE(store.recall(hidden_query));
    CHECK(store.recall(hidden_query)->hits.empty());
    CHECK(store.get(MemoryGetRequest{scope, memory})->effective_state ==
          MemoryEffectiveState::deleted);

    auto restored = store.review(review_request(scope, memory, 2, 2, MemoryOverlayOp::Restore,
                                                "", 0.0, MemoryId{}, 8));
    REQUIRE(restored);
    CHECK(restored->effective_state == MemoryEffectiveState::active);
    CHECK(store.recall(hidden_query)->hits.size() == 1);

    auto pin = store.review(review_request(scope, memory, 2, 3,
                                           MemoryOverlayOp::PinImportance, "", 0.75,
                                           MemoryId{}, 9));
    REQUIRE(pin);
    CHECK(pin->overlay.importance == std::optional<double>{0.75});
    CHECK(store.recall(hidden_query)->hits.front().effective_importance == 0.75);

    REQUIRE(store.put_revision(put_request(scope, other, 0, "merge target", 10)));
    auto merge = store.review(review_request(scope, memory, 2, 4, MemoryOverlayOp::Merge, "",
                                             0.0, other, 11));
    REQUIRE(merge);
    CHECK(merge->effective_state == MemoryEffectiveState::merged);
    CHECK(merge->overlay.merge_target == std::optional<MemoryId>{other});
    CHECK(store.recall(hidden_query)->hits.empty());

    auto missing_merge =
        store.review(review_request(scope, memory, 2, 5, MemoryOverlayOp::Merge, "", 0.0,
                                    test_id<MemoryId>(0, 99), 12));
    REQUIRE_FALSE(missing_merge);
    CHECK(missing_merge.error().code == "memory.review_merge_target_missing");

    auto accepted = store.review(review_request(scope, memory, 2, 5, MemoryOverlayOp::Accept,
                                                "", 0.0, MemoryId{}, 13));
    REQUIRE(accepted);
    CHECK(accepted->effective_state == MemoryEffectiveState::active);
    CHECK_FALSE(accepted->overlay.merge_target.has_value());
    CHECK(accepted->overlay.edited_content == std::optional<std::string>{"manually edited"});

    auto duplicate_review =
        store.review(review_request(scope, memory, 2, 5, MemoryOverlayOp::Accept, "", 0.0,
                                    MemoryId{}, 13));
    REQUIRE(duplicate_review);
    CHECK(duplicate_review->replayed);
    CHECK(duplicate_review->overlay_revision == 6);

    auto duplicate_put = store.put_revision(put_request(scope, other, 0, "merge target", 10));
    REQUIRE(duplicate_put);
    CHECK(duplicate_put->replayed);
    CHECK(duplicate_put->revision == 1);
}

TEST_CASE("F3 scopes and sessions isolate identical memory ids",
          "[memory_scope]") {
    InMemoryScopedMemoryStore store;
    const MemoryScope scope = make_scope(1, 2, 3, 4, 5);
    const MemoryId memory = test_id<MemoryId>(0, 1);

    const MemoryScope other_owner = make_scope(11, 2, 3, 4, 5);
    const MemoryScope other_persona = make_scope(1, 12, 3, 4, 5);
    const MemoryScope other_session = make_scope(1, 2, 13, 4, 5);
    const MemoryScope other_world = make_scope(1, 2, 3, 14, 5);
    const MemoryScope other_tenant = make_scope(1, 2, 3, 4, 15);

    REQUIRE(store.put_revision(put_request(scope, memory, 0, "owner one secret", 1)));
    REQUIRE(store.put_revision(put_request(other_owner, memory, 0, "owner two secret", 1)));
    REQUIRE(store.put_revision(put_request(other_session, memory, 0, "session two secret", 1)));

    auto q = query_for(scope, "secret");
    auto result = store.recall(q);
    REQUIRE(result);
    REQUIRE(result->hits.size() == 1);
    CHECK(result->hits.front().content == "owner one secret");
    CHECK(result->hits.front().scope == scope);

    for (const MemoryScope& different :
         {other_persona, other_world, other_tenant}) {
        auto hidden = store.recall(query_for(different, "secret"));
        REQUIRE(hidden);
        CHECK(hidden->hits.empty());
    }
    auto other_owner_result = store.recall(query_for(other_owner, "secret"));
    REQUIRE(other_owner_result);
    REQUIRE(other_owner_result->hits.size() == 1);
    CHECK(other_owner_result->hits.front().content == "owner two secret");

    auto exact_session = store.recall(query_for(other_session, "secret"));
    REQUIRE(exact_session);
    REQUIRE(exact_session->hits.size() == 1);
    CHECK(exact_session->hits.front().content == "session two secret");

    auto missing = store.get(MemoryGetRequest{other_persona, memory});
    REQUIRE_FALSE(missing);
    CHECK(missing.error().code == "memory.not_found");
}

TEST_CASE("F3 lineage filtering enforces fork cutoffs and branch isolation",
          "[memory_scope]") {
    InMemoryScopedMemoryStore store;
    const MemoryScope root = make_scope(1, 2, 3);
    MemoryScope child = root;
    child.session = test_id<SessionId>(3, 30);
    MemoryScope sibling = root;
    sibling.session = test_id<SessionId>(3, 31);
    MemoryScope unknown = root;
    unknown.session = test_id<SessionId>(3, 32);

    lineage::Lineage lineage;
    REQUIRE(lineage.register_root(root.session, test_id<SessionId>(3, 99)));
    REQUIRE(lineage.advance(root.session, 10));
    REQUIRE(lineage.fork(root.session, 5, child.session));
    REQUIRE(lineage.advance(child.session, 6));
    REQUIRE(lineage.fork(root.session, 4, sibling.session));
    REQUIRE(lineage.advance(sibling.session, 5));

    const MemoryId root_early = test_id<MemoryId>(0, 1);
    const MemoryId root_late = test_id<MemoryId>(0, 2);
    const MemoryId child_mem = test_id<MemoryId>(0, 3);
    const MemoryId sibling_mem = test_id<MemoryId>(0, 4);
    REQUIRE(store.put_revision(put_request(root, root_early, 0, "shared root fact", 1, 2)));
    REQUIRE(store.put_revision(put_request(root, root_late, 0, "late parent fact", 2, 7)));
    REQUIRE(store.put_revision(put_request(child, child_mem, 0, "child branch fact", 3, 6)));
    REQUIRE(store.put_revision(put_request(sibling, sibling_mem, 0, "sibling branch fact", 4,
                                           5)));

    auto child_query = query_for(child, "fact");
    child_query.lineage = &lineage;
    auto from_child = store.recall(child_query);
    REQUIRE(from_child);
    REQUIRE(from_child->hits.size() == 2);
    bool saw_early = false;
    bool saw_child = false;
    for (const auto& hit : from_child->hits) {
        saw_early |= hit.memory == root_early;
        saw_child |= hit.memory == child_mem;
        CHECK(hit.memory != root_late);
        CHECK(hit.memory != sibling_mem);
    }
    CHECK(saw_early);
    CHECK(saw_child);
    CHECK(from_child->stats.visible_scopes == 2);

    auto sibling_query = query_for(sibling, "fact");
    sibling_query.lineage = &lineage;
    auto from_sibling = store.recall(sibling_query);
    REQUIRE(from_sibling);
    REQUIRE(from_sibling->hits.size() == 2);
    for (const auto& hit : from_sibling->hits) {
        CHECK(hit.memory != child_mem);
        CHECK(hit.memory != root_late);
    }

    auto root_query = query_for(root, "fact");
    root_query.lineage = &lineage;
    auto from_root = store.recall(root_query);
    REQUIRE(from_root);
    REQUIRE(from_root->hits.size() == 2);
    for (const auto& hit : from_root->hits) {
        CHECK((hit.memory == root_early || hit.memory == root_late));
    }

    auto unknown_query = query_for(unknown, "fact");
    unknown_query.lineage = &lineage;
    auto unknown_result = store.recall(unknown_query);
    REQUIRE_FALSE(unknown_result);
    CHECK(unknown_result.error().code == "memory.lineage_unknown");

    auto exact = store.recall(query_for(root, "fact"));
    REQUIRE(exact);
    REQUIRE(exact->hits.size() == 2);
    for (const auto& hit : exact->hits) CHECK(hit.scope.session == root.session);
    CHECK(exact->stats.visible_scopes == 1);
}

TEST_CASE("F3 legacy fingerprint bindings are exact and conflicts never rewrite",
          "[memory_scope]") {
    const MemoryScope scope = make_scope(1, 2, 3);
    InMemoryScopedMemoryStore store;
    const MemoryId memory_a = test_id<MemoryId>(0, 1);
    const MemoryId memory_b = test_id<MemoryId>(0, 2);
    REQUIRE(store.put_revision(put_request(scope, memory_a, 0, "alpha memory", 1)));
    REQUIRE(store.put_revision(put_request(scope, memory_b, 0, "beta memory", 2)));

    const ContentId fp_a = fingerprint(1, 0x77);
    const ContentId fp_b = fingerprint(2, 0x77);
    CHECK(std::equal(fp_a.bytes.begin(), fp_a.bytes.begin() + 16, fp_b.bytes.begin()));
    CHECK(fp_a != fp_b);

    auto bound_a = store.bind_legacy(bind_request(scope, fp_a, memory_a, 1, 3));
    REQUIRE(bound_a);
    CHECK(bound_a->memory == memory_a);
    CHECK_FALSE(bound_a->replayed);
    auto bound_b = store.bind_legacy(bind_request(scope, fp_b, memory_b, 1, 4));
    REQUIRE(bound_b);

    const auto resolved_a = store.resolve_legacy(MemoryLegacyResolveRequest{scope, fp_a});
    REQUIRE(resolved_a);
    CHECK(resolved_a->memory == memory_a);
    CHECK(resolved_a->candidate_revision == 1);
    const auto resolved_b = store.resolve_legacy(MemoryLegacyResolveRequest{scope, fp_b});
    REQUIRE(resolved_b);
    CHECK(resolved_b->memory == memory_b);
    CHECK(resolved_b->candidate_revision == 1);

    auto conflict = store.bind_legacy(bind_request(scope, fp_a, memory_b, 1, 5));
    REQUIRE_FALSE(conflict);
    CHECK(conflict.error().code == "memory.legacy_binding_conflict");
    const auto still_a = store.resolve_legacy(MemoryLegacyResolveRequest{scope, fp_a});
    REQUIRE(still_a);
    CHECK(still_a->memory == memory_a);

    auto reverse_conflict =
        store.bind_legacy(bind_request(scope, fingerprint(3, 0x77), memory_a, 1, 6));
    REQUIRE_FALSE(reverse_conflict);
    CHECK(reverse_conflict.error().code == "memory.legacy_binding_conflict");

    auto unknown =
        store.resolve_legacy(MemoryLegacyResolveRequest{scope, fingerprint(9, 0x77)});
    REQUIRE_FALSE(unknown);
    CHECK(unknown.error().code == "memory.legacy_fingerprint_unknown");

    auto target_missing =
        store.bind_legacy(bind_request(scope, fingerprint(4, 0x77), memory_a, 2, 7));
    REQUIRE_FALSE(target_missing);
    CHECK(target_missing.error().code == "memory.legacy_target_missing");

    // Migrating an old overlay resolves the full fingerprint first and then targets
    // only that stable memory; an identical prefix never selects memory B.
    struct PendingLegacyOverlay {
        ContentId old_fingerprint;
        std::string content;
    };
    const std::vector<PendingLegacyOverlay> old_overlays{
        {fp_a, "migrated overlay text"}};
    for (const auto& old : old_overlays) {
        auto target = store.resolve_legacy(MemoryLegacyResolveRequest{scope,
                                                                      old.old_fingerprint});
        REQUIRE(target);
        auto reviewed = store.review(review_request(scope, target->memory,
                                                    target->candidate_revision, 0,
                                                    MemoryOverlayOp::Edit, old.content, 0.0,
                                                    MemoryId{}, 8));
        REQUIRE(reviewed);
    }
    CHECK(store.get(MemoryGetRequest{scope, memory_a})->effective_content ==
          "migrated overlay text");
    CHECK(store.get(MemoryGetRequest{scope, memory_b})->effective_content == "beta memory");
}

TEST_CASE("F3 temporal, structure, decay scoring and explain share one source",
          "[memory_scope]") {
    const MemoryScope scope = make_scope(1, 2, 3);
    InMemoryScopedMemoryStore store;

    auto structured = put_request(scope, test_id<MemoryId>(0, 1), 0, "copper lock old", 1, 1,
                                  1000);
    structured.input.valid_from_ms = 100;
    structured.input.valid_to_ms = 200;
    structured.input.observed_at_ms = 50;
    structured.input.importance = 1.0;
    structured.input.decay_half_life_ms = 1000;
    structured.input.structure = MemoryStructure{"v1", "台灯", "has_part", "铜锁",
                                                 MemoryObjectType::entity};
    structured.digest = digest_memory_put_revision(structured).value();
    REQUIRE(store.put_revision(structured));

    auto plain = put_request(scope, test_id<MemoryId>(0, 2), 0, "copper lock other", 2, 1,
                             1000);
    plain.input.observed_at_ms = 1000;
    plain.digest = digest_memory_put_revision(plain).value();
    REQUIRE(store.put_revision(plain));

    auto valid = query_for(scope, "copper");
    valid.valid_at_ms = 150;
    valid.subject = "台灯";
    valid.predicate = "has_part";
    valid.object = "铜锁";
    auto filtered = store.recall(valid);
    REQUIRE(filtered);
    REQUIRE(filtered->hits.size() == 1);
    CHECK(filtered->hits.front().memory == test_id<MemoryId>(0, 1));
    CHECK(filtered->hits.front().score.structure_q16 == 65536);
    CHECK(filtered->hits.front().score.matched_terms ==
          std::vector<std::string>{"copper"});

    valid.valid_at_ms = 200;
    CHECK(store.recall(valid)->hits.empty());
    valid.valid_at_ms = 99;
    CHECK(store.recall(valid)->hits.empty());

    auto observed = query_for(scope, "copper");
    observed.as_of_ms = 49;
    CHECK(store.recall(observed)->hits.empty());
    observed.as_of_ms = 50;
    REQUIRE(store.recall(observed)->hits.size() == 1);
    CHECK(store.recall(observed)->hits.front().memory == test_id<MemoryId>(0, 1));

    auto early = query_for(scope, "copper lock other");
    early.reference_time_ms = 1000;
    early.recency_window_ms = 1000;
    auto early_res = store.recall(early);
    REQUIRE(early_res);
    REQUIRE_FALSE(early_res->hits.empty());
    const MemoryId plain_memory = test_id<MemoryId>(0, 2);
    const auto find_hit = [](const MemoryRecallResult& result,
                             const MemoryId id) -> const MemoryHit* {
        for (const auto& hit : result.hits) {
            if (hit.memory == id) return &hit;
        }
        return nullptr;
    };
    const MemoryHit* early_plain = find_hit(*early_res, plain_memory);
    REQUIRE(early_plain != nullptr);

    auto late = early;
    late.reference_time_ms = 11000;
    auto late_res = store.recall(late);
    REQUIRE(late_res);
    const MemoryHit* late_plain = find_hit(*late_res, plain_memory);
    REQUIRE(late_plain != nullptr);
    CHECK(late_plain->score.recency_q16 < early_plain->score.recency_q16);
    CHECK(late_plain->score.total_q16 < early_plain->score.total_q16);

    auto decay_query = query_for(scope, "copper");
    decay_query.reference_time_ms = 1050;
    decay_query.subject = "台灯";
    auto decayed = store.recall(decay_query);
    REQUIRE(decayed);
    REQUIRE(decayed->hits.size() == 1);
    CHECK(decayed->hits.front().score.decay_factor_q16 == 32768);
    CHECK(decayed->hits.front().score.importance_q16 == 32768);

    auto pin = store.review(review_request(scope, test_id<MemoryId>(0, 1), 1, 0,
                                           MemoryOverlayOp::PinImportance, "", 1.0,
                                           MemoryId{}, 3));
    REQUIRE(pin);
    auto pinned = store.recall(decay_query);
    REQUIRE(pinned);
    REQUIRE(pinned->hits.size() == 1);
    CHECK(pinned->hits.front().score.decay_factor_q16 == 65536);
    CHECK(pinned->hits.front().score.importance_q16 == 65536);

    auto recourse = query_for(scope, "copper lock");
    auto recall_result = store.recall(recourse);
    auto explain_result = store.explain(recourse);
    REQUIRE(recall_result);
    REQUIRE(explain_result);
    CHECK(explain_result->recall == *recall_result);
    CHECK(explain_result->query_terms == std::vector<std::string>{"copper", "lock"});
    CHECK(explain_result->candidate_limit == recourse.candidate_limit);
    REQUIRE(explain_result->visibility.size() == 1);
    CHECK(explain_result->visibility.front().session == scope.session);
    CHECK(explain_result->visibility.front().from_seq == 1);

    auto capped = recourse;
    capped.candidate_limit = 1;
    auto capped_result = store.recall(capped);
    REQUIRE(capped_result);
    CHECK(capped_result->hits.size() <= 1);
    CHECK(capped_result->stats.candidates_considered <= 1);
    CHECK(capped_result->stats.truncated);
}

TEST_CASE("F3 incremental index updates one memory and rebuild is equivalent",
          "[memory_scope]") {
    const MemoryScope scope = make_scope(1, 2, 3);
    InMemoryScopedMemoryStore store;
    const std::vector<MemoryId> ids{test_id<MemoryId>(0, 1), test_id<MemoryId>(0, 2),
                                    test_id<MemoryId>(0, 3)};
    REQUIRE(store.put_revision(put_request(scope, ids[0], 0, "alpha one", 1)));
    REQUIRE(store.put_revision(put_request(scope, ids[1], 0, "beta two", 2)));
    REQUIRE(store.put_revision(put_request(scope, ids[2], 0, "gamma three", 3)));

    auto stats = store.index_stats(scope);
    REQUIRE(stats);
    CHECK(stats->watermark == 3);
    CHECK(stats->active_docs == 3);
    CHECK(stats->index_version == memory_index_version);

    auto edit = store.review(review_request(scope, ids[0], 1, 0, MemoryOverlayOp::Edit,
                                            "delta replacement", 0.0, MemoryId{}, 4));
    REQUIRE(edit);
    stats = store.index_stats(scope);
    REQUIRE(stats);
    CHECK(stats->watermark == 4);
    CHECK(stats->active_docs == 3);
    CHECK(stats->last_update_changed_records == 1);
    CHECK(stats->last_update_terms_added >= 2);
    CHECK(stats->last_update_terms_removed >= 2);

    CHECK(store.recall(query_for(scope, "alpha"))->hits.empty());
    auto delta = store.recall(query_for(scope, "delta"));
    REQUIRE(delta);
    REQUIRE(delta->hits.size() == 1);
    CHECK(delta->hits.front().memory == ids[0]);
    CHECK(store.recall(query_for(scope, "beta"))->hits.size() == 1);
    CHECK(store.recall(query_for(scope, "gamma"))->hits.size() == 1);

    auto before_recall = store.recall(query_for(scope, "delta beta gamma"));
    auto before_explain = store.explain(query_for(scope, "delta beta gamma"));
    REQUIRE(before_recall);
    REQUIRE(before_explain);

    auto rebuilt = store.rebuild_scope(scope);
    REQUIRE(rebuilt);
    CHECK(rebuilt->rebuilt_records == 3);
    CHECK(rebuilt->active_docs == 3);
    CHECK(rebuilt->watermark == 4);
    const auto after_stats = store.index_stats(scope);
    REQUIRE(after_stats);
    CHECK(after_stats->last_rebuild_records == 3);
    CHECK(after_stats->watermark == 4);

    auto after_recall = store.recall(query_for(scope, "delta beta gamma"));
    auto after_explain = store.explain(query_for(scope, "delta beta gamma"));
    REQUIRE(after_recall);
    REQUIRE(after_explain);
    CHECK(*after_recall == *before_recall);
    CHECK(after_recall->hits.size() == 3);
    CHECK(after_explain->recall == before_explain->recall);

    REQUIRE(store.review(review_request(scope, ids[0], 1, 1, MemoryOverlayOp::Delete, "", 0.0,
                                        MemoryId{}, 5)));
    auto hidden_stats = store.index_stats(scope);
    REQUIRE(hidden_stats);
    CHECK(hidden_stats->active_docs == 2);
    CHECK(hidden_stats->watermark == 5);
    CHECK(store.recall(query_for(scope, "delta"))->hits.empty());
    REQUIRE(store.review(review_request(scope, ids[0], 1, 2, MemoryOverlayOp::Restore, "", 0.0,
                                        MemoryId{}, 6)));
    CHECK(store.recall(query_for(scope, "delta"))->hits.size() == 1);
    CHECK(store.index_stats(scope)->active_docs == 3);
}


TEST_CASE("F3 retention policies and irreversible forget override read paths",
          "[memory_scope]") {
    CHECK(valid_memory_retention_ms(0));
    CHECK_FALSE(valid_memory_retention_ms(-1));
    CHECK_FALSE(valid_memory_retention_ms(99));
    CHECK(valid_memory_retention_ms(100));
    CHECK(valid_memory_retention_ms(max_scoped_memory_retention_ms));
    CHECK_FALSE(valid_memory_retention_ms(max_scoped_memory_retention_ms + 1));
    CHECK(validate_memory_retention_reason("").has_value());
    CHECK(validate_memory_retention_reason(std::string(200, 'a')).has_value());
    CHECK_FALSE(validate_memory_retention_reason(std::string(201, 'a')).has_value());
    CHECK_FALSE(validate_memory_retention_reason("bad\nreason").has_value());
    CHECK_FALSE(validate_memory_retention_reason(std::string("\xff", 1)).has_value());
    CHECK(std::string{memory_retention_state_name(MemoryRetentionState::retained)} ==
          "retained");
    CHECK(std::string{memory_retention_state_name(MemoryRetentionState::expired)} ==
          "expired");
    CHECK(std::string{memory_retention_state_name(MemoryRetentionState::forgotten)} ==
          "forgotten");
    CHECK(compute_memory_retention_state(true, 100, 0, 0) ==
          MemoryRetentionState::forgotten);
    CHECK(compute_memory_retention_state(false, 0, 0, 999999) ==
          MemoryRetentionState::retained);
    CHECK(compute_memory_retention_state(false, 100, 1000, 1099) ==
          MemoryRetentionState::retained);
    CHECK(compute_memory_retention_state(false, 100, 1000, 1100) ==
          MemoryRetentionState::expired);
    CHECK(compute_memory_retention_state(false, 100, 1000, 900) ==
          MemoryRetentionState::retained);

    const MemoryScope scope = make_scope(41, 42, 43);
    const auto make_set = [&](std::int64_t retention_ms, unsigned char nonce) {
        MemorySetRetentionRequest request;
        request.scope = scope;
        request.retention_ms = retention_ms;
        request.identity = command_identity(scope, memory_retention_set_action, nonce);
        request.digest = digest_memory_set_retention(request).value();
        return request;
    };
    const auto make_forget = [&](MemoryId memory, std::string reason,
                                 unsigned char nonce) {
        MemoryForgetRequest request;
        request.scope = scope;
        request.memory = memory;
        request.reason = std::move(reason);
        request.identity = command_identity(scope, memory_forget_action, nonce);
        request.digest = digest_memory_forget(request).value();
        return request;
    };

    auto set_request = make_set(100, 40);
    CHECK(set_request.digest == make_set(100, 40).digest);
    CHECK_FALSE(make_set(101, 40).digest == set_request.digest);
    CHECK(validate_memory_set_retention_request(set_request).has_value());
    auto bad_retention = make_set(50, 41);
    CHECK_FALSE(validate_memory_set_retention_request(bad_retention).has_value());
    CHECK(validate_memory_set_retention_request(bad_retention).error().code ==
          "memory.invalid_retention");
    auto wrong_action = set_request;
    wrong_action.identity.key.action = memory_forget_action;
    CHECK_FALSE(validate_memory_set_retention_request(wrong_action).has_value());
    auto wrong_digest = set_request;
    wrong_digest.digest.hash.bytes[0] ^= std::byte{1};
    CHECK_FALSE(validate_memory_set_retention_request(wrong_digest).has_value());
    CHECK(validate_memory_set_retention_request(wrong_digest).error().code ==
          "memory.identity_conflict");

    auto forget_request = make_forget(test_id<MemoryId>(0, 51), "user request", 50);
    CHECK(validate_memory_forget_request(forget_request).has_value());
    auto bad_reason = make_forget(test_id<MemoryId>(0, 51), "bad\nline", 51);
    CHECK(validate_memory_forget_request(bad_reason).error().code ==
          "memory.invalid_reason");
    auto nil_memory = make_forget(MemoryId{}, "", 52);
    CHECK(validate_memory_forget_request(nil_memory).error().code ==
          "memory.invalid_memory");
    auto second_forget = make_forget(test_id<MemoryId>(0, 52), "", 53);
    CHECK(second_forget.digest == make_forget(test_id<MemoryId>(0, 52), "", 53).digest);
    CHECK_FALSE(make_forget(test_id<MemoryId>(0, 53), "", 53).digest ==
                second_forget.digest);

    std::int64_t now = 1000;
    InMemoryScopedMemoryStore store([&now]() { return now; });
    const MemoryId m1 = test_id<MemoryId>(0, 61);
    const MemoryId m2 = test_id<MemoryId>(0, 62);
    const MemoryId m3 = test_id<MemoryId>(0, 63);
    REQUIRE(store.put_revision(put_request(scope, m1, 0, "alpha copper", 61)));
    REQUIRE(store.put_revision(put_request(scope, m2, 0, "beta copper", 62)));
    REQUIRE(store.put_revision(put_request(scope, m3, 0, "gamma copper", 63)));

    auto default_policy = store.get_retention(scope);
    REQUIRE(default_policy);
    CHECK(default_policy->revision == 0);
    CHECK(default_policy->retention_ms == 0);
    CHECK(default_policy->updated_by.is_nil());
    CHECK(default_policy->command.is_nil());
    CHECK(default_policy->updated_at_ms == 0);
    auto initial = store.get({scope, m1});
    REQUIRE(initial);
    CHECK(initial->retention_state == MemoryRetentionState::retained);

    auto applied = store.set_retention(set_request);
    REQUIRE(applied);
    CHECK_FALSE(applied->replayed);
    CHECK(applied->policy.revision == 1);
    CHECK(applied->policy.retention_ms == 100);
    CHECK(applied->policy.updated_by == scope.owner);
    CHECK(applied->policy.command == set_request.identity.key.command);
    CHECK(applied->policy.updated_at_ms == 1000);
    auto replayed = store.set_retention(set_request);
    REQUIRE(replayed);
    CHECK(replayed->replayed);
    CHECK(replayed->policy == applied->policy);
    auto same_command_conflict = store.set_retention(make_set(0, 40));
    REQUIRE_FALSE(same_command_conflict);
    CHECK(same_command_conflict.error().code == "memory.identity_conflict");
    auto current_policy = store.get_retention(scope);
    REQUIRE(current_policy);
    CHECK(*current_policy == applied->policy);

    now = 1099;
    auto boundary = store.get({scope, m1});
    REQUIRE(boundary);
    CHECK(boundary->retention_state == MemoryRetentionState::retained);
    auto before_expiry = store.recall(query_for(scope, "copper"));
    REQUIRE(before_expiry);
    CHECK(before_expiry->hits.size() == 3);

    now = 1100;
    auto expired = store.get({scope, m1});
    REQUIRE(expired);
    CHECK(expired->retention_state == MemoryRetentionState::expired);
    auto filtered = store.recall(query_for(scope, "copper"));
    REQUIRE(filtered);
    CHECK(filtered->hits.empty());
    CHECK(filtered->stats.rejected_retention == 3);
    auto explained = store.explain(query_for(scope, "copper"));
    REQUIRE(explained);
    CHECK(explained->recall == *filtered);

    now = 1200;
    auto cleared = store.set_retention(make_set(0, 41));
    REQUIRE(cleared);
    CHECK(cleared->policy.revision == 2);
    CHECK(cleared->policy.retention_ms == 0);
    auto visible_again = store.get({scope, m1});
    REQUIRE(visible_again);
    CHECK(visible_again->retention_state == MemoryRetentionState::retained);
    auto restored = store.recall(query_for(scope, "copper"));
    REQUIRE(restored);
    CHECK(restored->hits.size() == 3);

    auto forget_one = make_forget(m1, "user asked to forget", 70);
    auto forgotten = store.forget(forget_one);
    REQUIRE(forgotten);
    CHECK_FALSE(forgotten->replayed);
    CHECK(forgotten->forget.scope == scope);
    CHECK(forgotten->forget.memory == m1);
    CHECK(forgotten->forget.reason == "user asked to forget");
    CHECK(forgotten->forget.actor == scope.owner);
    CHECK(forgotten->forget.command == forget_one.identity.key.command);
    CHECK(forgotten->forget.forgotten_at_ms == 1200);
    auto evidence = store.get_forget(scope, m1);
    REQUIRE(evidence);
    CHECK(*evidence == forgotten->forget);
    auto replayed_forget = store.forget(forget_one);
    REQUIRE(replayed_forget);
    CHECK(replayed_forget->replayed);
    CHECK(replayed_forget->forget == forgotten->forget);
    auto same_command = store.forget(make_forget(m1, "other reason", 70));
    REQUIRE_FALSE(same_command);
    CHECK(same_command.error().code == "memory.identity_conflict");
    auto again = store.forget(make_forget(m1, "again", 71));
    REQUIRE_FALSE(again);
    CHECK(again.error().code == "memory.forget_conflict");
    auto missing = store.forget(make_forget(test_id<MemoryId>(0, 99), "missing", 72));
    REQUIRE_FALSE(missing);
    CHECK(missing.error().code == "memory.not_found");
    auto no_evidence = store.get_forget(scope, m2);
    REQUIRE_FALSE(no_evidence);
    CHECK(no_evidence.error().code == "memory.forget_not_found");

    auto kept = store.get({scope, m1});
    REQUIRE(kept);
    CHECK(kept->retention_state == MemoryRetentionState::forgotten);
    CHECK(kept->effective_content == "alpha copper");
    auto without_forgotten = store.recall(query_for(scope, "copper"));
    REQUIRE(without_forgotten);
    CHECK(without_forgotten->hits.size() == 2);
    auto alpha = store.recall(query_for(scope, "alpha"));
    REQUIRE(alpha);
    CHECK(alpha->hits.empty());

    auto revived = store.put_revision(put_request(scope, m1, 1, "revived", 73));
    REQUIRE_FALSE(revived);
    CHECK(revived.error().code == "memory.forgotten_terminal");
    auto restore_review =
        store.review(review_request(scope, m1, 1, 0, MemoryOverlayOp::Restore, "",
                                    0.0, MemoryId{}, 74));
    REQUIRE_FALSE(restore_review);
    CHECK(restore_review.error().code == "memory.forgotten_terminal");
    auto legacy = store.bind_legacy(bind_request(scope, fingerprint(0x91), m1, 1, 75));
    REQUIRE_FALSE(legacy);
    CHECK(legacy.error().code == "memory.forgotten_terminal");
    auto merge_into =
        store.review(review_request(scope, m2, 1, 0, MemoryOverlayOp::Merge, "", 0.0,
                                    m1, 76));
    REQUIRE_FALSE(merge_into);
    CHECK(merge_into.error().code == "memory.forgotten_terminal");

    auto rebuilt = store.rebuild_scope(scope);
    REQUIRE(rebuilt);
    CHECK(rebuilt->rebuilt_records == 3);
    CHECK(rebuilt->active_docs == 2);
    auto after_rebuild = store.recall(query_for(scope, "copper"));
    REQUIRE(after_rebuild);
    CHECK(after_rebuild->hits.size() == 2);

    auto restricted = store.set_retention(make_set(100, 42));
    REQUIRE(restricted);
    CHECK(restricted->policy.revision == 3);
    now = 1300;
    auto expired_again = store.get({scope, m2});
    REQUIRE(expired_again);
    CHECK(expired_again->retention_state == MemoryRetentionState::expired);
    auto forget_expired = store.forget(make_forget(m2, "", 77));
    REQUIRE(forget_expired);
    CHECK(forget_expired->forget.reason.empty());
    auto forgotten_again = store.get({scope, m2});
    REQUIRE(forgotten_again);
    CHECK(forgotten_again->retention_state == MemoryRetentionState::forgotten);
}

TEST_CASE("F3 scope memory listing filters states and paginates by memory id",
          "[memory_scope]") {
    CHECK(std::string{memory_kind_name(MemoryKind::fact)} == "fact");
    CHECK(std::string{memory_kind_name(MemoryKind::summary)} == "summary");
    CHECK(std::string{memory_kind_name(MemoryKind::episode)} == "episode");
    CHECK(default_scoped_memory_list_limit == 32);
    CHECK(max_scoped_memory_list_limit == 64);

    std::int64_t now = 1000;
    InMemoryScopedMemoryStore store([&now]() { return now; });
    const MemoryScope scope = make_scope(51, 52, 53);
    const MemoryScope other_scope = make_scope(51, 52, 54);
    const MemoryId m1 = test_id<MemoryId>(0, 101);
    const MemoryId m2 = test_id<MemoryId>(0, 102);
    const MemoryId m3 = test_id<MemoryId>(0, 103);
    const MemoryId m4 = test_id<MemoryId>(0, 104);
    const MemoryId m5 = test_id<MemoryId>(0, 105);
    const MemoryId m6 = test_id<MemoryId>(0, 106);
    const MemoryId m7 = test_id<MemoryId>(0, 107);

    const auto put_kind = [&](const MemoryScope& target, MemoryId memory,
                              MemoryKind kind, std::string content,
                              unsigned char nonce) {
        auto request = put_request(target, memory, 0, std::move(content), nonce);
        request.input.kind = kind;
        request.digest = digest_memory_put_revision(request).value();
        return store.put_revision(request);
    };
    const auto make_forget = [&](const MemoryScope& target, MemoryId memory,
                                 unsigned char nonce) {
        MemoryForgetRequest request;
        request.scope = target;
        request.memory = memory;
        request.reason = "retired";
        request.identity = command_identity(target, memory_forget_action, nonce);
        request.digest = digest_memory_forget(request).value();
        return request;
    };

    // m7 is recorded (command issue time 500) before the retention window starts;
    // m1..m6 are recorded at 1000, so at now=1200 only m7 is expired under a 600 ms
    // window while the rest stay retained.
    now = 1000;
    {
        auto old_request = put_request(scope, m7, 0, "eta shared", 110);
        old_request.identity.issued_at = cell::UnixMillis{500};
        old_request.digest = digest_memory_put_revision(old_request).value();
        REQUIRE(store.put_revision(old_request));
    }
    {
        MemorySetRetentionRequest policy;
        policy.scope = scope;
        policy.retention_ms = 600;
        policy.identity = command_identity(scope, memory_retention_set_action, 111);
        policy.digest = digest_memory_set_retention(policy).value();
        REQUIRE(store.set_retention(policy));
    }
    now = 1000;
    REQUIRE(put_kind(scope, m1, MemoryKind::fact, "alpha shared", 101));
    REQUIRE(put_kind(scope, m2, MemoryKind::summary, "beta shared", 102));
    REQUIRE(put_kind(scope, m3, MemoryKind::episode, "gamma shared", 103));
    REQUIRE(put_kind(scope, m4, MemoryKind::fact, "delta shared", 104));
    REQUIRE(put_kind(scope, m5, MemoryKind::fact, "epsilon shared", 105));
    REQUIRE(put_kind(scope, m6, MemoryKind::fact, "zeta shared", 106));
    REQUIRE(store.review(review_request(scope, m4, 1, 0, MemoryOverlayOp::Delete, "",
                                        0.0, MemoryId{}, 120)));
    REQUIRE(store.review(review_request(scope, m5, 1, 0, MemoryOverlayOp::Merge, "",
                                        0.0, m1, 121)));
    REQUIRE(store.forget(make_forget(scope, m6, 122)));
    REQUIRE(put_kind(other_scope, m1, MemoryKind::fact, "other scope shared", 130));
    now = 1200;

    const auto list = [&](MemoryListRequest request) { return store.list(request); };
    const auto page_ids = [](const MemoryListPage& page) {
        std::vector<MemoryId> ids;
        for (const auto& view : page.memories) ids.push_back(view.memory);
        return ids;
    };

    // Validation fails closed before any store row is touched.
    {
        MemoryListRequest invalid;
        invalid.scope = MemoryScope{};
        auto rejected = list(invalid);
        REQUIRE_FALSE(rejected);
        CHECK(rejected.error().code == "memory.invalid_scope");
        invalid.scope = scope;
        invalid.limit = 0;
        rejected = list(invalid);
        CHECK(rejected.error().code == "memory.invalid_limit");
        invalid.limit = max_scoped_memory_list_limit + 1;
        rejected = list(invalid);
        CHECK(rejected.error().code == "memory.invalid_limit");
        invalid.limit = default_scoped_memory_list_limit;
        invalid.after_memory = MemoryId{};
        rejected = list(invalid);
        CHECK(rejected.error().code == "memory.invalid_memory");
        invalid.after_memory.reset();
        invalid.kind = static_cast<MemoryKind>(9);
        rejected = list(invalid);
        CHECK(rejected.error().code == "memory.invalid_kind");
        invalid.kind.reset();
        invalid.effective_state = static_cast<MemoryEffectiveState>(9);
        rejected = list(invalid);
        CHECK(rejected.error().code == "memory.invalid_query");
        invalid.effective_state = MemoryEffectiveState::active;
        invalid.retention_state = static_cast<MemoryRetentionState>(9);
        rejected = list(invalid);
        CHECK(rejected.error().code == "memory.invalid_query");
    }

    // Default listing is the live recallable set: active + retained, no forgotten or
    // expired rows, sorted by stable memory id.
    MemoryListRequest base;
    base.scope = scope;
    auto live = list(base);
    REQUIRE(live);
    CHECK(page_ids(*live) == std::vector<MemoryId>{m1, m2, m3});
    CHECK_FALSE(live->truncated);
    CHECK(live->memories[0].scope == scope);
    CHECK(live->memories[0].effective_content == "alpha shared");
    CHECK(live->memories[0].revision.kind == MemoryKind::fact);
    CHECK(live->memories[0].retention_state == MemoryRetentionState::retained);
    CHECK(live->memories[0].effective_state == MemoryEffectiveState::active);
    CHECK_FALSE(live->memories[0].reviewed);
    CHECK(live->memories[1].revision.kind == MemoryKind::summary);
    CHECK(live->memories[2].revision.kind == MemoryKind::episode);

    // The same memory id in another scope never leaks into this scope page.
    MemoryListRequest other;
    other.scope = other_scope;
    auto other_page = list(other);
    REQUIRE(other_page);
    REQUIRE(other_page->memories.size() == 1);
    CHECK(other_page->memories[0].memory == m1);
    CHECK(other_page->memories[0].effective_content == "other scope shared");

    // Explicit kind/state/retention filters compose orthogonally.
    {
        MemoryListRequest request = base;
        request.kind = MemoryKind::episode;
        auto page = list(request);
        REQUIRE(page);
        CHECK(page_ids(*page) == std::vector<MemoryId>{m3});
    }
    {
        MemoryListRequest request = base;
        request.effective_state = MemoryEffectiveState::deleted;
        auto page = list(request);
        REQUIRE(page);
        REQUIRE(page->memories.size() == 1);
        CHECK(page->memories[0].memory == m4);
        CHECK(page->memories[0].effective_state == MemoryEffectiveState::deleted);
        CHECK(page->memories[0].effective_content == "delta shared");
    }
    {
        MemoryListRequest request = base;
        request.effective_state = MemoryEffectiveState::merged;
        auto page = list(request);
        REQUIRE(page);
        REQUIRE(page->memories.size() == 1);
        CHECK(page->memories[0].memory == m5);
        CHECK(page->memories[0].overlay.merge_target == m1);
    }
    {
        MemoryListRequest request = base;
        request.retention_state = MemoryRetentionState::expired;
        auto page = list(request);
        REQUIRE(page);
        REQUIRE(page->memories.size() == 1);
        CHECK(page->memories[0].memory == m7);
        CHECK(page->memories[0].retention_state == MemoryRetentionState::expired);
        CHECK(page->memories[0].effective_content == "eta shared");
    }
    {
        MemoryListRequest request = base;
        request.retention_state = MemoryRetentionState::forgotten;
        auto page = list(request);
        REQUIRE(page);
        REQUIRE(page->memories.size() == 1);
        CHECK(page->memories[0].memory == m6);
        CHECK(page->memories[0].retention_state == MemoryRetentionState::forgotten);
        CHECK(page->memories[0].effective_content == "zeta shared");
    }
    {
        MemoryListRequest request = base;
        request.effective_state.reset();
        auto page = list(request);
        REQUIRE(page);
        CHECK(page_ids(*page) == std::vector<MemoryId>{m1, m2, m3, m4, m5});
    }
    {
        MemoryListRequest request = base;
        request.effective_state.reset();
        request.retention_state.reset();
        auto page = list(request);
        REQUIRE(page);
        CHECK(page_ids(*page) == std::vector<MemoryId>{m1, m2, m3, m4, m5, m6, m7});
    }
    {
        // A kind filter still applies to the widened audit view.
        MemoryListRequest request = base;
        request.effective_state.reset();
        request.retention_state.reset();
        request.kind = MemoryKind::fact;
        auto page = list(request);
        REQUIRE(page);
        CHECK(page_ids(*page) == std::vector<MemoryId>{m1, m4, m5, m6, m7});
    }

    // Keyset pagination: strict ascending order, one lookahead row marks truncation and
    // the cursor is an id boundary (not a page index).
    {
        MemoryListRequest request = base;
        request.limit = 1;
        auto first = list(request);
        REQUIRE(first);
        CHECK(page_ids(*first) == std::vector<MemoryId>{m1});
        CHECK(first->truncated);
        request.after_memory = m1;
        auto second = list(request);
        REQUIRE(second);
        CHECK(page_ids(*second) == std::vector<MemoryId>{m2});
        CHECK(second->truncated);
        request.after_memory = m2;
        auto last = list(request);
        REQUIRE(last);
        CHECK(page_ids(*last) == std::vector<MemoryId>{m3});
        CHECK_FALSE(last->truncated);
        request.after_memory = m3;
        auto done = list(request);
        REQUIRE(done);
        CHECK(done->memories.empty());
        CHECK_FALSE(done->truncated);
        // An after_memory cursor below the live set first id starts from the beginning.
        request.after_memory = test_id<MemoryId>(0, 100);
        auto restarted = list(request);
        REQUIRE(restarted);
        CHECK(page_ids(*restarted) == std::vector<MemoryId>{m1});
        CHECK(restarted->truncated);
    }
    {
        MemoryListRequest request = base;
        request.effective_state.reset();
        request.retention_state.reset();
        request.limit = 2;
        auto first = list(request);
        REQUIRE(first);
        CHECK(page_ids(*first) == std::vector<MemoryId>{m1, m2});
        CHECK(first->truncated);
        request.after_memory = m2;
        auto second = list(request);
        REQUIRE(second);
        CHECK(page_ids(*second) == std::vector<MemoryId>{m3, m4});
        CHECK(second->truncated);
        request.after_memory = m4;
        auto third = list(request);
        REQUIRE(third);
        CHECK(page_ids(*third) == std::vector<MemoryId>{m5, m6});
        CHECK(third->truncated);
        request.after_memory = m6;
        auto last = list(request);
        REQUIRE(last);
        CHECK(page_ids(*last) == std::vector<MemoryId>{m7});
        CHECK_FALSE(last->truncated);
        request.after_memory = m7;
        auto done = list(request);
        REQUIRE(done);
        CHECK(done->memories.empty());
        CHECK_FALSE(done->truncated);
    }
    {
        // A deleted memory as cursor boundary skips exactly up to it.
        MemoryListRequest request = base;
        request.effective_state.reset();
        request.retention_state.reset();
        request.after_memory = m4;
        auto page = list(request);
        REQUIRE(page);
        CHECK(page_ids(*page) == std::vector<MemoryId>{m5, m6, m7});
        CHECK_FALSE(page->truncated);
    }
}

TEST_CASE("Memory list merges caller-owned scopes with composite keyset cursors",
          "[memory_scope]") {
    InMemoryScopedMemoryStore store;
    const MemoryScope scope_a1{make_scope(1, 10, 5)};
    const MemoryScope scope_a2{make_scope(1, 10, 6)};
    const MemoryScope scope_b1{make_scope(1, 20, 5)};
    const MemoryScope foreign = make_scope(2, 10, 5);   // another owner entirely

    const MemoryId m1 = test_id<MemoryId>(7, 1);
    const MemoryId m2 = test_id<MemoryId>(7, 2);
    const MemoryId m3 = test_id<MemoryId>(7, 3);
    const MemoryId m4 = test_id<MemoryId>(7, 4);
    const MemoryId m5 = test_id<MemoryId>(7, 5);
    const MemoryId mf = test_id<MemoryId>(7, 6);

    unsigned char nonce = 10;
    for (const auto& item : {std::pair{scope_a1, m1}, std::pair{scope_a1, m2},
                             std::pair{scope_a2, m3}, std::pair{scope_b1, m4},
                             std::pair{scope_b1, m5}, std::pair{foreign, mf}}) {
        REQUIRE(store.put_revision(put_request(item.first, item.second, 0,
                                               "merged scope content", nonce++)));
    }

    const auto scope_of = [](const MemoryScope& s) {
        return MemoryListScope{s.tenant, s.world, s.owner};
    };
    const auto check_order = [](const MemoryListPage& page) {
        for (std::size_t i = 1; i < page.memories.size(); ++i) {
            const auto& a = page.memories[i - 1].scope;
            const auto& b = page.memories[i].scope;
            const bool ordered =
                (a < b) || (a == b && page.memories[i - 1].memory < page.memories[i].memory);
            CHECK(ordered);
        }
    };

    // Persona filter alone merges sessions of that persona only, ordered by session id.
    {
        MemoryListRequest req;
        req.scope = scope_of(scope_a1);
        req.scope.persona = scope_a1.persona;
        const auto page = store.list(req);
        REQUIRE(page.has_value());
        CHECK(page->memories.size() == 3);
        CHECK_FALSE(page->truncated);
        check_order(*page);
        for (const auto& v : page->memories) CHECK(v.scope.persona == scope_a1.persona);
        CHECK(page->memories[2].scope.session == scope_a2.session);
        CHECK(page->memories[2].memory == m3);
    }

    // Session filter alone merges personas sharing session suffix 5 (scope_a1 + scope_b1).
    {
        MemoryListRequest req;
        req.scope = scope_of(scope_a1);
        req.scope.session = scope_a1.session;
        const auto page = store.list(req);
        REQUIRE(page.has_value());
        REQUIRE(page->memories.size() == 4);
        for (const auto& v : page->memories) CHECK(v.scope.session == scope_a1.session);
        CHECK(page->memories[0].scope.persona == scope_a1.persona);
        CHECK(page->memories[1].scope.persona == scope_a1.persona);
        CHECK(page->memories[2].scope.persona == scope_b1.persona);
        CHECK(page->memories[3].scope.persona == scope_b1.persona);
    }

    // Fully merged owner listing: all 5 own memories, zero foreign-owner leakage.
    MemoryListRequest merged;
    merged.scope = scope_of(scope_a1);
    merged.limit = 2;
    const auto full = store.list([&] {
        auto r = merged;
        r.limit = 64;
        return r;
    }());
    REQUIRE(full.has_value());
    REQUIRE(full->memories.size() == 5);
    check_order(*full);
    for (const auto& v : full->memories) CHECK(v.scope.owner == scope_a1.owner);

    std::vector<MemoryId> walked;
    MemoryListRequest cursor_req = merged;
    while (true) {
        const auto page = store.list(cursor_req);
        REQUIRE(page.has_value());
        for (const auto& v : page->memories) walked.push_back(v.memory);
        if (!page->truncated) break;
        REQUIRE(!page->memories.empty());
        const auto& last = page->memories.back().scope;
        cursor_req.after_persona = last.persona;
        cursor_req.after_session = last.session;
        cursor_req.after_memory = page->memories.back().memory;
    }
    std::vector<MemoryId> expected;
    for (const auto& v : full->memories) expected.push_back(v.memory);
    CHECK(walked == expected);

    // Cursor after the last item yields an empty non-truncated page.
    const auto& last_scope = full->memories.back().scope;
    cursor_req.after_persona = last_scope.persona;
    cursor_req.after_session = last_scope.session;
    cursor_req.after_memory = full->memories.back().memory;
    const auto tail = store.list(cursor_req);
    REQUIRE(tail.has_value());
    CHECK(tail->memories.empty());
    CHECK_FALSE(tail->truncated);

    // Invalid/ambiguous cursors and nil filter ids are rejected before row access.
    auto bad = merged;
    bad.after_persona.reset();
    bad.after_session.reset();
    bad.after_memory = m1;
    auto r = store.list(bad);
    CHECK_FALSE(r.has_value());
    CHECK(r.error().code == "memory.invalid_query");

    bad = merged;
    bad.after_persona = scope_a1.persona;
    r = store.list(bad);
    CHECK_FALSE(r.has_value());
    CHECK(r.error().code == "memory.invalid_query");

    bad = merged;
    bad.after_persona = scope_a1.persona;
    bad.after_session = scope_a1.session;
    r = store.list(bad);
    CHECK_FALSE(r.has_value());
    CHECK(r.error().code == "memory.invalid_query");

    bad = merged;
    bad.scope.persona = PrincipalId{};
    r = store.list(bad);
    CHECK_FALSE(r.has_value());
    CHECK(r.error().code == "memory.invalid_scope");
}


TEST_CASE("F3 recall filters kind, merges persona sessions and caps candidates by recency",
          "[memory_scope]") {
    InMemoryScopedMemoryStore store;
    const MemoryScope s1 = make_scope(1, 2, 10, 4, 5);
    MemoryScope s2 = s1;
    s2.session = test_id<SessionId>(3, 11);
    MemoryScope other_persona = s1;
    other_persona.persona = test_id<PrincipalId>(2, 99);
    other_persona.session = test_id<SessionId>(3, 12);
    MemoryScope other_owner = s1;
    other_owner.owner = test_id<PrincipalId>(1, 77);
    other_owner.session = test_id<SessionId>(3, 13);

    const MemoryId m_low = test_id<MemoryId>(40, 1);
    const MemoryId m_high = test_id<MemoryId>(40, 9);
    const MemoryId m_s2 = test_id<MemoryId>(40, 5);
    const MemoryId m_op = test_id<MemoryId>(40, 20);
    const MemoryId m_oo = test_id<MemoryId>(40, 21);

    struct Seed {
        MemoryScope scope;
        MemoryId memory;
        MemoryKind kind;
        std::int64_t observed;
        double importance;
        unsigned char nonce;
        std::string content;
    };
    const std::vector<Seed> seeds = {
        {s1, m_low, MemoryKind::fact, 1000, 0.4, 1, "copper lock low"},
        {s1, m_high, MemoryKind::episode, 2000, 0.8, 2, "copper lock high"},
        {s2, m_s2, MemoryKind::fact, 1500, 0.6, 3, "copper lock other session"},
        {other_persona, m_op, MemoryKind::fact, 3000, 0.5, 4, "copper lock foreign persona"},
        {other_owner, m_oo, MemoryKind::fact, 3000, 0.5, 5, "copper lock foreign owner"},
    };
    for (const auto& seed : seeds) {
        auto req = put_request(seed.scope, seed.memory, 0, seed.content, seed.nonce, 1,
                               seed.observed);
        req.input.kind = seed.kind;
        req.input.importance = seed.importance;
        req.digest = digest_memory_put_revision(req).value();
        REQUIRE(store.put_revision(req).has_value());
    }

    MemoryRecallRequest q;
    q.scope = s1;
    q.query = "copper lock";
    q.reference_time_ms = 10000;
    const auto exact = store.recall(q);
    REQUIRE(exact.has_value());
    REQUIRE(exact->hits.size() == 2);
    CHECK(exact->hits[0].memory == m_high);
    CHECK(exact->hits[1].memory == m_low);
    CHECK(exact->hits[0].kind == MemoryKind::episode);
    CHECK(exact->hits[1].kind == MemoryKind::fact);
    CHECK(exact->stats.visible_scopes == 1);

    auto kind_q = q;
    kind_q.kind = MemoryKind::fact;
    const auto facts = store.recall(kind_q);
    REQUIRE(facts.has_value());
    REQUIRE(facts->hits.size() == 1);
    CHECK(facts->hits[0].memory == m_low);
    const auto facts_explain = store.explain(kind_q);
    REQUIRE(facts_explain.has_value());
    CHECK(facts_explain->recall == *facts);
    CHECK(facts_explain->recall.stats.rejected_kind == 1);
    CHECK(facts_explain->recall.stats.candidates_considered == 1);

    auto merged = q;
    merged.include_persona_sessions = true;
    const auto cross = store.recall(merged);
    REQUIRE(cross.has_value());
    REQUIRE(cross->hits.size() == 3);
    CHECK(cross->hits[0].memory == m_high);
    CHECK(cross->hits[1].memory == m_s2);
    CHECK(cross->hits[2].memory == m_low);
    CHECK(cross->stats.visible_scopes == 2);
    for (const auto& hit : cross->hits) {
        CHECK(hit.scope.owner == s1.owner);
        CHECK(hit.scope.persona == s1.persona);
        CHECK(hit.memory != m_op);
        CHECK(hit.memory != m_oo);
    }
    const auto cross_explain = store.explain(merged);
    REQUIRE(cross_explain.has_value());
    REQUIRE(cross_explain->visibility.size() == 2);
    CHECK(cross_explain->visibility[0].session == s1.session);
    CHECK(cross_explain->visibility[1].session == s2.session);

    merged.kind = MemoryKind::fact;
    const auto cross_facts = store.recall(merged);
    REQUIRE(cross_facts.has_value());
    REQUIRE(cross_facts->hits.size() == 2);
    CHECK(cross_facts->hits[0].memory == m_s2);
    CHECK(cross_facts->hits[1].memory == m_low);

    // Pre-limit candidate ordering is observed_at_ms DESC, not MemoryId ASC: m_low has
    // the smaller MemoryId but m_high is more recent and must win candidate_limit=1.
    auto capped = q;
    capped.include_persona_sessions = true;
    capped.candidate_limit = 1;
    capped.limit = 1;
    const auto cap_result = store.recall(capped);
    REQUIRE(cap_result.has_value());
    REQUIRE(cap_result->hits.size() == 1);
    CHECK(cap_result->hits[0].memory == m_high);
    CHECK(cap_result->stats.candidates_considered == 1);
    CHECK(cap_result->stats.truncated);

    // Invalid enum kind and mutually exclusive visibility modes fail closed.
    auto bad_kind = q;
    bad_kind.kind = static_cast<MemoryKind>(99);
    CHECK(validate_memory_recall_request(bad_kind).error().code == "memory.invalid_kind");
    auto conflict = merged;
    conflict.kind.reset();
    conflict.include_ancestors = true;
    auto rejected = store.recall(conflict);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code == "memory.invalid_query");

    // Visibility bound: 65 distinct sessions of the same owner/persona exceed 64.
    InMemoryScopedMemoryStore bounded;
    for (unsigned char i = 1; i <= max_scoped_memory_persona_sessions + 1; ++i) {
        MemoryScope s = make_scope(5, 6, i, 4, 9);
        auto req = put_request(s, test_id<MemoryId>(41, i), 0, "copper", i, 1, 1000);
        REQUIRE(bounded.put_revision(req).has_value());
    }
    MemoryRecallRequest wide;
    wide.scope = make_scope(5, 6, 1, 4, 9);
    wide.query = "copper";
    wide.include_persona_sessions = true;
    const auto overflow = bounded.recall(wide);
    REQUIRE_FALSE(overflow.has_value());
    CHECK(overflow.error().code == "memory.visibility_limit_exceeded");
}


namespace {
oly::memory::MemoryShareIssueRequest share_issue_req(const MemoryScope& s,
                                                     PrincipalId grantee,
                                                     std::uint64_t perms,
                                                     std::optional<SessionId> session,
                                                     std::optional<std::int64_t> expires,
                                                     unsigned char nonce) {
    oly::memory::MemoryShareIssueRequest r;
    r.tenant = s.tenant;
    r.world = s.world;
    r.grantor = s.owner;
    r.grantee = grantee;
    r.persona = s.persona;
    r.session = session;
    r.permissions = perms;
    r.expires_at_ms = expires;
    r.grant_id = memory_share_derive_id(s.tenant, s.world, s.owner, test_id<CommandId>(7, nonce));
    r.identity = command_identity(s, memory_share_issue_action, nonce);
    r.identity.key.resource.stream = cell::StreamId::from_bytes(
        memory_share_control_session(s.tenant, s.world, s.owner).bytes());
    r.digest = digest_memory_share_issue(r).value();
    return r;
}

oly::memory::MemoryShareRevokeRequest RevokeReqForTest(const MemoryScope& s, MemoryShareId gid,
                                                       unsigned char nonce,
                                                       PrincipalId grantor_actor) {
    oly::memory::MemoryShareRevokeRequest r;
    r.tenant = s.tenant;
    r.world = s.world;
    r.grant = gid;
    r.grantor = grantor_actor;
    r.identity = command_identity(s, memory_share_revoke_action, nonce);
    r.identity.key.principal = grantor_actor;
    r.identity.key.resource.stream = cell::StreamId::from_bytes(
        memory_share_control_session(s.tenant, s.world, grantor_actor).bytes());
    r.digest = digest_memory_share_revoke(r).value();
    return r;
}

oly::memory::MemoryGetRequest get_ma_with_share(MemoryShareId gid, PrincipalId reader) {
    oly::memory::MemoryGetRequest g;
    g.scope = make_scope(1, 2, 10, 4, 5);
    g.memory = test_id<MemoryId>(50, 1);
    g.share_grant = gid;
    g.requester = reader;
    return g;
}
} // namespace



TEST_CASE("F3 cross-owner memory shares enforce dual capabilities expiry and revocation",
          "[memory_scope]") {
    std::int64_t now = 100000;
    InMemoryScopedMemoryStore store([&now]() { return now; });
    const MemoryScope a = make_scope(1, 2, 10, 4, 5);
    MemoryScope b = a;
    b.session = test_id<SessionId>(3, 11);
    MemoryScope c = a;
    c.persona = test_id<PrincipalId>(2, 88);
    c.session = test_id<SessionId>(3, 12);

    const MemoryId ma = test_id<MemoryId>(50, 1);
    const MemoryId mb = test_id<MemoryId>(50, 2);
    const MemoryId mc = test_id<MemoryId>(50, 3);
    for (const auto& item : std::vector<std::pair<MemoryScope, MemoryId>>{{a, ma}, {b, mb}, {c, mc}}) {
        auto req = put_request(item.first, item.second, 0, "copper lock shared", 1, 1, 90000);
        REQUIRE(store.put_revision(req).has_value());
    }

    const PrincipalId reader = test_id<PrincipalId>(1, 42);
    // Cross-owner without share handle is rejected at validation.
    MemoryGetRequest get_b{a, mb};
    get_b.requester = reader;
    REQUIRE_FALSE(store.get(get_b).has_value());

    auto iss = share_issue_req(a, reader, memory_share_perm_read, std::nullopt,
                               std::int64_t{now + 5000}, 20);
    const auto issued = store.issue_share(iss);
    REQUIRE(issued.has_value());
    CHECK_FALSE(issued->replayed);
    const MemoryShareId gid = issued->grant.grant;
    const auto replay = store.issue_share(iss);
    REQUIRE(replay.has_value());
    CHECK(replay->replayed);
    CHECK(replay->grant == issued->grant);

    // Same command identity with changed terms must conflict.
    auto tampered = iss;
    tampered.permissions = memory_share_all_permissions;
    tampered.digest = digest_memory_share_issue(tampered).value();
    const auto conflict = store.issue_share(tampered);
    REQUIRE_FALSE(conflict.has_value());
    CHECK(conflict.error().code == "memory.identity_conflict");

    // read bit allows get/list but NOT recall/explain.
    MemoryGetRequest get_ma{a, ma};
    get_ma.requester = reader;
    get_ma.share_grant = gid;
    CHECK(store.get(get_ma).has_value());
    // Persona-wide grant covers session b of the same persona too.
    get_b.scope = b;
    get_b.share_grant = gid;
    CHECK(store.get(get_b).has_value());
    // But persona c is outside the grant's persona boundary -> 403 permission_denied.
    MemoryGetRequest get_mc{c, mc};
    get_mc.requester = reader;
    get_mc.share_grant = gid;
    const auto denied_c = store.get(get_mc);
    REQUIRE_FALSE(denied_c.has_value());
    CHECK(denied_c.error().code == "memory.permission_denied");

    // List with omitted persona narrows to granted persona (only persona a items).
    MemoryListRequest list_req;
    list_req.scope = MemoryListScope{a.tenant, a.world, a.owner};
    list_req.requester = reader;
    list_req.share_grant = gid;
    const auto listed = store.list(list_req);
    REQUIRE(listed.has_value());
    CHECK(listed->memories.size() == 2); // ma, mb only, never mc

    // recall bit missing -> recall denied.
    MemoryRecallRequest rq;
    rq.scope = a;
    rq.query = "copper";
    rq.requester = reader;
    rq.share_grant = gid;
    const auto rec_denied = store.recall(rq);
    REQUIRE_FALSE(rec_denied.has_value());
    CHECK(rec_denied.error().code == "memory.permission_denied");

    // Issue a second session-scoped recall-only share (permissions = recall bit).
    auto iss2 = share_issue_req(a, reader, memory_share_perm_recall, a.session,
                                std::nullopt, 21);
    const auto issued2 = store.issue_share(iss2);
    REQUIRE(issued2.has_value());
    const MemoryShareId gid2 = issued2->grant.grant;

    MemoryRecallRequest rq2;
    rq2.scope = a;
    rq2.query = "copper";
    rq2.requester = reader;
    rq2.share_grant = gid2;
    const auto r2 = store.recall(rq2);
    REQUIRE(r2.has_value());
    REQUIRE(r2->hits.size() == 1);
    CHECK(r2->hits[0].memory == ma);
    // recall bit alone does not grant get/list.
    CHECK_FALSE(store.get(get_ma_with_share(gid2, reader)).has_value());

    // Cross-session pool request under session-scoped grant narrows to session a only.
    auto rq_pool = rq2;
    rq_pool.include_persona_sessions = true;
    const auto pool_res = store.recall(rq_pool);
    REQUIRE(pool_res.has_value());
    REQUIRE(pool_res->hits.size() == 1);
    CHECK(pool_res->hits[0].memory == ma);

    // get_share access rules and list_shares pagination / directions.
    MemoryShareGetRequest sg{ a.tenant, a.world, gid, reader };
    CHECK(store.get_share(sg).has_value());
    MemoryShareGetRequest sg_third{ a.tenant, a.world, gid, test_id<PrincipalId>(1, 77) };
    CHECK(store.get_share(sg_third).error().code == "memory.permission_denied");

    MemoryShareListRequest l_issued{a.tenant, a.world, a.owner, MemoryShareDirection::issued};
    l_issued.limit = 1;
    const auto page1 = store.list_shares(l_issued);
    REQUIRE(page1.has_value());
    CHECK(page1->grants.size() == 1);
    CHECK(page1->truncated);
    l_issued.after_grant = page1->grants[0].grant;
    const auto page2 = store.list_shares(l_issued);
    REQUIRE(page2.has_value());
    CHECK(page2->grants.size() == 1);
    CHECK(page2->grants[0].grant != page1->grants[0].grant);
    CHECK_FALSE(page2->truncated);

    MemoryShareListRequest l_recv{a.tenant, a.world, reader, MemoryShareDirection::received};
    l_recv.state = MemoryShareState::all;
    CHECK(store.list_shares(l_recv)->grants.size() == 2);

    // Non-grantor cannot revoke; owner revokes and cross-owner read stops immediately.
    auto bad_revoke = RevokeReqForTest(a, gid2, 30, reader);
    CHECK(store.revoke_share(bad_revoke).error().code == "memory.permission_denied");
    auto revoke1 = RevokeReqForTest(a, gid, 31, a.owner);
    const auto rv = store.revoke_share(revoke1);
    REQUIRE(rv.has_value());
    CHECK_FALSE(rv->replayed);
    CHECK(rv->grant.revoked_at_ms.has_value());
    CHECK(store.revoke_share(revoke1)->replayed);
    CHECK(store.revoke_share(RevokeReqForTest(a, gid, 32, a.owner)).error().code ==
          "memory.share_already_revoked");
    const auto after_revoke_get = store.get(get_ma);
    REQUIRE_FALSE(after_revoke_get.has_value());
    CHECK(after_revoke_get.error().code == "memory.permission_denied");

    // Expiry uses clock and cuts off both read and recall without deletion.
    now = 105000;
    const auto expired_get = store.get(get_b);
    REQUIRE_FALSE(expired_get.has_value());
    CHECK(expired_get.error().code == "memory.permission_denied");
    // Session-scoped recall share (no expiry) still valid until revoked.
    CHECK(store.recall(rq2).has_value());
}
