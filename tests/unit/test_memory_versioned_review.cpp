#include <oly/memory/versioned_review.hpp>

#include <oly/codec/codec.hpp>
#include <oly/events/envelope.hpp>

#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <limits>
#include <span>
#include <utility>
#include <vector>

using namespace oly;
using namespace oly::memory;

namespace {

template <typename Id>
Id review_id(unsigned char suffix) {
    Ulid::Bytes bytes{};
    bytes[0] = std::byte{1};
    bytes[15] = static_cast<std::byte>(suffix);
    return Id::from_bytes(bytes);
}

IdentityBinding review_binding() {
    ContentId fp;
    fp.bytes.fill(std::byte{0x5a});
    return {{review_id<cell::TenantId>(1), review_id<PrincipalId>(2),
             review_id<PrincipalId>(3), review_id<SessionId>(4)}, review_id<MemoryId>(5), fp, 1};
}

cell::CommandIdentity review_command(const IdentityBinding& binding, unsigned char nonce,
                                     const char* action = versioned_review_action) {
    cell::IdentitySigningKey issuer;
    issuer.generation = cell::Generation{1};
    issuer.secret.fill(std::byte{0x5a});
    issuer.issue_from = cell::UnixMillis{1000};
    issuer.issue_until = cell::UnixMillis{2000};
    issuer.max_window_ms = 1000;
    return cell::issue_identity(
        {{binding.scope.tenant, cell::StreamId::from_bytes(binding.scope.session.bytes())},
         binding.scope.owner, action, review_id<CommandId>(nonce)},
        cell::UnixMillis{1100}, cell::UnixMillis{1500}, issuer).value();
}

void register_target(IdentityRegistry& registry, const IdentityBinding& binding, unsigned char nonce = 10) {
    auto fact = make_identity_registration(binding, review_command(binding, nonce, memory_identity_action));
    REQUIRE(fact);
    REQUIRE(registry.apply(*fact));
}

VersionedReviewFact review_fact(const IdentityBinding& binding, std::uint64_t expected,
                                ReviewOp op, unsigned char nonce, std::string text = {},
                                double importance = 0) {
    return make_versioned_review(
        {binding.scope, binding.memory, binding.candidate_revision, expected, op, std::move(text), importance},
        review_command(binding, nonce)).value();
}

events::EventEnvelope review_event(const VersionedReviewFact& fact, std::uint64_t seq) {
    auto event = versioned_review_event(fact).value();
    event.seq = seq;
    event.wall_ms = 1200;
    events::seal(event);
    return event;
}

void same_overlay(const Overlay& a, const Overlay& b) {
    REQUIRE(a.deleted == b.deleted);
    REQUIRE(a.content == b.content);
    REQUIRE(a.importance == b.importance);
    REQUIRE(a.merge_with == b.merge_with);
    REQUIRE(a.last_op == b.last_op);
}

} // namespace

TEST_CASE("Versioned reviews fold Edit Delete Pin Restore without changing candidate identity",
          "[unit][memory][versioned_review]") {
    const auto binding = review_binding();
    IdentityRegistry identities;
    register_target(identities, binding);
    VersionedReviewStore store;
    auto initial = store.get(identities, binding.scope, binding.memory);
    REQUIRE(initial);
    REQUIRE(initial->overlay_revision == 0);
    REQUIRE_FALSE(initial->overlay.content);
    const auto edit = review_fact(binding, 0, ReviewOp::Edit, 20, "corrected");
    REQUIRE(store.apply(identities, edit)->state.overlay_revision == 1);
    REQUIRE(store.apply(identities, review_fact(binding, 1, ReviewOp::Delete, 21))->state.overlay.deleted);
    auto pinned = store.apply(identities, review_fact(binding, 2, ReviewOp::PinImportance, 22, {}, 0.8));
    REQUIRE(pinned);
    REQUIRE(pinned->state.overlay.deleted); // Pin cannot restore hidden material.
    REQUIRE(pinned->state.overlay.content == "corrected");
    REQUIRE(pinned->state.overlay.importance == 0.8);
    auto restored = store.apply(identities, review_fact(binding, 3, ReviewOp::Restore, 23));
    REQUIRE(restored);
    REQUIRE_FALSE(restored->state.overlay.deleted);
    REQUIRE(restored->state.overlay.content == "corrected");
    REQUIRE(restored->state.overlay.importance == 0.8);
    REQUIRE(restored->state.overlay_revision == 4);
    REQUIRE(restored->state.binding == binding);
    REQUIRE(identities.resolve(binding.scope, binding.memory).value() == binding);
    REQUIRE(store.apply(identities, review_fact(binding, 4, ReviewOp::Delete, 24)));
    auto edited = store.apply(identities, review_fact(binding, 5, ReviewOp::Edit, 25, "edited again"));
    REQUIRE(edited);
    REQUIRE_FALSE(edited->state.overlay.deleted); // Existing Edit also clears hidden.
    REQUIRE(edited->state.overlay.importance == 0.8);
    auto replay = store.apply(identities, edit);
    REQUIRE(replay);
    REQUIRE(replay->replayed);
    REQUIRE(replay->state.overlay_revision == 1); // Original command result, not current state.
    REQUIRE(replay->state.overlay.content == "corrected");
    REQUIRE_FALSE(replay->state.overlay.importance);
    REQUIRE(store.get(identities, binding.scope, binding.memory)->overlay_revision == 6);
    IdentityRegistry unavailable;
    REQUIRE(store.apply(unavailable, edit).error().code == "memory.identity_unknown");
}

TEST_CASE("Versioned reviews reject stale candidate and optimistic overlay revisions atomically",
          "[unit][memory][versioned_review][revision]") {
    const auto binding = review_binding();
    IdentityRegistry identities;
    register_target(identities, binding);
    VersionedReviewStore store;
    const auto first = review_fact(binding, 0, ReviewOp::Edit, 20, "winner");
    REQUIRE(store.apply(identities, first));
    auto loser = review_fact(binding, 0, ReviewOp::Delete, 21);
    REQUIRE(store.apply(identities, loser).error().code == "memory.review_overlay_conflict");
    loser.request.expected_overlay_revision = 2;
    loser = make_versioned_review(loser.request, loser.identity).value();
    REQUIRE(store.apply(identities, loser).error().code == "memory.review_overlay_conflict");
    loser.request.expected_overlay_revision = 1;
    loser.request.candidate_revision = 2;
    loser = make_versioned_review(loser.request, loser.identity).value();
    REQUIRE(store.apply(identities, loser).error().code == "memory.review_candidate_conflict");
    REQUIRE_FALSE(export_legacy_review(identities, loser));
    auto current = store.get(identities, binding.scope, binding.memory).value();
    REQUIRE(current.overlay_revision == 1);
    REQUIRE(current.overlay.content == "winner");
    REQUIRE_FALSE(current.overlay.deleted);
    // Rejected commands never reserve an identity/result or consume an overlay revision.
    loser.request.candidate_revision = 1;
    loser = make_versioned_review(loser.request, loser.identity).value();
    REQUIRE(store.apply(identities, loser)->state.overlay_revision == 2);
    VersionedReviewStore rebuilding;
    REQUIRE(rebuilding.replay(identities, review_event(loser, 3)).error().code ==
            "memory.review_overlay_conflict");
    REQUIRE(rebuilding.get(identities, binding.scope, binding.memory)->overlay_revision == 0);
    REQUIRE(rebuilding.replay(identities, review_event(first, 2)));
    REQUIRE(rebuilding.replay(identities, review_event(loser, 3))->state.overlay_revision == 2);
}

TEST_CASE("Versioned review retry binds original identity revisions and operation content",
          "[unit][memory][versioned_review][identity]") {
    const auto binding = review_binding();
    IdentityRegistry identities;
    register_target(identities, binding);
    VersionedReviewStore store;
    const auto original = review_fact(binding, 0, ReviewOp::Edit, 20, "original");
    REQUIRE(store.apply(identities, original));
    auto changed = original;
    SECTION("text") { changed.request.content = "replacement"; }
    SECTION("operation") { changed.request.op = ReviewOp::Delete; changed.request.content.clear(); }
    SECTION("candidate revision") { changed.request.candidate_revision = 2; }
    SECTION("overlay revision") { changed.request.expected_overlay_revision = 1; }
    SECTION("target") { changed.request.memory = review_id<MemoryId>(9); }
    SECTION("owner") { changed.request.scope.owner = review_id<PrincipalId>(9); }
    SECTION("persona") { changed.request.scope.persona = review_id<PrincipalId>(9); }
    SECTION("authentication") { changed.identity.authentication.bytes.back() ^= std::byte{1}; }
    SECTION("issuer") { changed.identity.issuer_generation = cell::Generation{2}; }
    SECTION("issued time") { changed.identity.issued_at = cell::UnixMillis{1101}; }
    SECTION("window") { changed.identity.admission_until = cell::UnixMillis{1501}; }
    changed = make_versioned_review(changed.request, changed.identity).value();
    auto result = store.apply(identities, changed);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == "memory.review_identity_conflict");
    REQUIRE(store.get(identities, binding.scope, binding.memory)->overlay_revision == 1);
    REQUIRE(store.apply(identities, original)->replayed);
}

TEST_CASE("Versioned pin changes bind the exact numeric payload to the command",
          "[unit][memory][versioned_review][identity]") {
    const auto binding = review_binding();
    IdentityRegistry identities;
    register_target(identities, binding);
    VersionedReviewStore store;
    auto pin = review_fact(binding, 0, ReviewOp::PinImportance, 20, {}, 0.2);
    REQUIRE(store.apply(identities, pin));
    pin.request.importance = 0.3;
    auto mismatched = store.apply(identities, pin);
    REQUIRE_FALSE(mismatched);
    REQUIRE(mismatched.error().code == "memory.review_identity_conflict");
    pin = make_versioned_review(pin.request, pin.identity).value();
    REQUIRE(store.apply(identities, pin).error().code == "memory.review_identity_conflict");
    REQUIRE(store.get(identities, binding.scope, binding.memory)->overlay.importance == 0.2);
}

TEST_CASE("Versioned review facts rebuild solely from canonical persisted events",
          "[unit][memory][versioned_review][persist]") {
    const auto binding = review_binding();
    auto registration = make_identity_registration(binding, review_command(binding, 10, memory_identity_action)).value();
    auto registered = identity_registration_event(registration).value();
    registered.seq = 1;
    events::seal(registered);
    auto registration_wire = events::encode_envelope(registered);
    IdentityRegistry identities;
    REQUIRE(identities.replay(events::decode_envelope(registration_wire).value()));
    VersionedReviewStore live;
    VersionedReviewStore rebuilt;
    std::vector<VersionedReviewFact> facts{
        review_fact(binding, 0, ReviewOp::Edit, 20, "corrected text"),
        review_fact(binding, 1, ReviewOp::PinImportance, 21, {}, 0.9),
        review_fact(binding, 2, ReviewOp::Delete, 22),
        review_fact(binding, 3, ReviewOp::Restore, 23)};
    ContentId previous = registered.hash;
    for (std::size_t i = 0; i < facts.size(); ++i) {
        CAPTURE(i);
        auto payload = encode_versioned_review(facts[i]);
        REQUIRE(payload);
        auto decoded = decode_versioned_review(*payload);
        REQUIRE(decoded);
        REQUIRE(encode_versioned_review(*decoded).value() == *payload);
        REQUIRE(decoded->identity.authentication == facts[i].identity.authentication);
        REQUIRE(decoded->identity.admission_until == facts[i].identity.admission_until);
        REQUIRE(decoded->digest == facts[i].digest);
        auto event = review_event(*decoded, i + 2);
        event.prev_hash = previous;
        events::seal(event);
        previous = event.hash;
        auto wire = events::encode_envelope(event);
        auto recovered_event = events::decode_envelope(wire);
        REQUIRE(recovered_event);
        auto restored = rebuilt.replay(identities, *recovered_event);
        auto applied = live.apply(identities, facts[i]);
        REQUIRE(restored);
        REQUIRE(applied);
        REQUIRE(restored->state.overlay_revision == i + 1);
        same_overlay(restored->state.overlay, applied->state.overlay);
        REQUIRE(restored->state.binding == binding);
    }
    REQUIRE(rebuilt.apply(identities, facts[0])->replayed);
    REQUIRE(rebuilt.get(identities, binding.scope, binding.memory)->overlay_revision == 4);
}

TEST_CASE("Versioned review codec bounds text rejects all truncations and consumes exact payload",
          "[unit][memory][versioned_review][codec]") {
    const auto binding = review_binding();
    const auto fact = review_fact(binding, 0, ReviewOp::Edit, 20, "text");
    const auto payload = encode_versioned_review(fact).value();
    for (std::size_t length = 0; length < payload.size(); ++length) {
        CAPTURE(length);
        REQUIRE_FALSE(decode_versioned_review(std::span{payload}.first(length)));
    }
    auto changed = payload;
    changed.push_back(std::byte{0});
    REQUIRE_FALSE(decode_versioned_review(changed));
    changed = payload;
    changed[0] = std::byte{2};
    REQUIRE(decode_versioned_review(changed).error().code == "memory.review_schema_unsupported");
    changed = payload;
    // schema + full scope + target + candidate/overlay revisions + op precede u32 text length.
    const std::size_t text_length_offset = 2 + 4 * 16 + 16 + 2 * 8 + 1;
    for (std::size_t i = 0; i < 4; ++i) changed[text_length_offset + i] = std::byte{0xff};
    REQUIRE(decode_versioned_review(changed).error().code == "memory.review_payload_too_large");
    changed = payload;
    changed[text_length_offset + 4] ^= std::byte{1};
    REQUIRE(decode_versioned_review(changed).error().code == "memory.review_identity_conflict");
    auto maximum = review_fact(binding, 0, ReviewOp::Edit, 20, std::string(max_versioned_review_text, 'x'));
    auto full = encode_versioned_review(maximum);
    REQUIRE(full);
    REQUIRE(full->size() == max_versioned_review_payload);
    REQUIRE(decode_versioned_review(*full));
    full->push_back(std::byte{0});
    REQUIRE(decode_versioned_review(*full).error().code == "memory.review_payload_too_large");
    maximum.request.content.push_back('x');
    REQUIRE_FALSE(make_versioned_review(maximum.request, maximum.identity));
}

TEST_CASE("Versioned review Delete wire pins schema operation and revision encoding",
          "[unit][memory][versioned_review][codec]") {
    const auto fact = review_fact(review_binding(), 3, ReviewOp::Delete, 20);
    codec::Encoder expected;
    expected.u16(1);
    expected.ulid(fact.request.scope.tenant.bytes());
    expected.ulid(fact.request.scope.owner.bytes());
    expected.ulid(fact.request.scope.persona.bytes());
    expected.ulid(fact.request.scope.session.bytes());
    expected.ulid(fact.request.memory.bytes());
    expected.u64(1);
    expected.u64(3);
    expected.u8(3); // Existing ReviewOp::Delete wire value.
    expected.text("");
    expected.u64(0);
    expected.u32(1);
    expected.ulid(fact.identity.key.resource.tenant.bytes());
    expected.ulid(fact.identity.key.resource.stream.bytes());
    expected.ulid(fact.identity.key.principal.bytes());
    expected.ulid(fact.identity.key.command.bytes());
    expected.i64(1);
    expected.i64(1100);
    expected.i64(1500);
    expected.content(fact.identity.authentication.bytes);
    expected.u32(fact.digest.version);
    expected.content(fact.digest.hash.bytes);
    REQUIRE(encode_versioned_review(fact).value() == std::move(expected).take());
}

TEST_CASE("Versioned review rejects unsupported operations invalid numbers and identity scope",
          "[unit][memory][versioned_review][validation]") {
    auto fact = review_fact(review_binding(), 0, ReviewOp::PinImportance, 20, {}, 0.5);
    SECTION("Accept") { fact.request.op = ReviewOp::Accept; fact.request.importance = 0; }
    SECTION("Merge") { fact.request.op = ReviewOp::Merge; }
    SECTION("unknown op") { fact.request.op = static_cast<ReviewOp>(255); }
    SECTION("NaN") { fact.request.importance = std::numeric_limits<double>::quiet_NaN(); }
    SECTION("infinite") { fact.request.importance = std::numeric_limits<double>::infinity(); }
    SECTION("negative") { fact.request.importance = -0.1; }
    SECTION("too large") { fact.request.importance = 1.1; }
    SECTION("negative zero") { fact.request.importance = -0.0; }
    SECTION("empty edit") { fact.request.op = ReviewOp::Edit; fact.request.importance = 0; }
    SECTION("irrelevant pin text") { fact.request.content = "ignored?"; }
    SECTION("irrelevant delete importance") { fact.request.op = ReviewOp::Delete; }
    SECTION("tenant absent") { fact.request.scope.tenant = cell::TenantId{}; }
    SECTION("tenant mismatch") { fact.identity.key.resource.tenant = review_id<cell::TenantId>(9); }
    SECTION("session mismatch") { fact.identity.key.resource.stream = review_id<cell::StreamId>(9); }
    SECTION("wrong action") { fact.identity.key.action = memory_identity_action; }
    SECTION("nil command") { fact.identity.key.command = CommandId{}; }
    SECTION("zero candidate revision") { fact.request.candidate_revision = 0; }
    SECTION("revision overflow") { fact.request.expected_overlay_revision = std::numeric_limits<std::uint64_t>::max(); }
    REQUIRE_FALSE(make_versioned_review(fact.request, fact.identity));
}

TEST_CASE("Versioned review scopes isolate full tenant owner persona and session IDs",
          "[unit][memory][versioned_review][scope]") {
    const auto binding = review_binding();
    auto other = binding;
    SECTION("tenant") { other.scope.tenant = review_id<cell::TenantId>(9); }
    SECTION("owner") { other.scope.owner = review_id<PrincipalId>(9); }
    SECTION("persona") { other.scope.persona = review_id<PrincipalId>(9); }
    SECTION("session") { other.scope.session = review_id<SessionId>(9); }
    IdentityRegistry identities;
    register_target(identities, binding);
    VersionedReviewStore store;
    auto unknown = review_fact(other, 0, ReviewOp::Delete, 20);
    REQUIRE(store.apply(identities, unknown).error().code == "memory.identity_unknown");
    REQUIRE_FALSE(export_legacy_review(identities, unknown));
    register_target(identities, other, 11);
    REQUIRE(store.apply(identities, review_fact(binding, 0, ReviewOp::Edit, 21, "first")));
    REQUIRE(store.apply(identities, review_fact(other, 0, ReviewOp::Edit, 22, "second")));
    REQUIRE(store.get(identities, binding.scope, binding.memory)->overlay.content == "first");
    REQUIRE(store.get(identities, other.scope, other.memory)->overlay.content == "second");
}

TEST_CASE("Versioned exported operations match existing Store field folding without applying automatically",
          "[unit][memory][versioned_review][legacy]") {
    auto binding = review_binding();
    LongTermEntry candidate;
    candidate.owner = binding.scope.owner;
    candidate.persona = binding.scope.persona;
    candidate.session = binding.scope.session;
    candidate.source_seqs = {1};
    candidate.content = "original";
    candidate.importance = 0.2;
    binding.legacy_fingerprint = fingerprint(candidate);
    IdentityRegistry identities;
    register_target(identities, binding);
    Store legacy;
    REQUIRE(legacy.submit_candidates(std::span{&candidate, 1}) == 1);
    legacy.publish();
    VersionedReviewStore store;
    const std::vector<VersionedReviewFact> facts{
        review_fact(binding, 0, ReviewOp::Edit, 20, "corrected"),
        review_fact(binding, 1, ReviewOp::Delete, 21),
        review_fact(binding, 2, ReviewOp::PinImportance, 22, {}, 0.9),
        review_fact(binding, 3, ReviewOp::Restore, 23),
        review_fact(binding, 4, ReviewOp::Delete, 24),
        review_fact(binding, 5, ReviewOp::Edit, 25, "new edit")};
    for (const auto& fact : facts) {
        auto result = store.apply(identities, fact);
        REQUIRE(result);
        auto exported = export_legacy_review(identities, fact);
        REQUIRE(exported);
        REQUIRE(exported->first == binding.legacy_fingerprint);
        REQUIRE(exported->second.by == fact.identity.key.principal);
        REQUIRE(exported->second.op == fact.request.op);
        REQUIRE(legacy.review(exported->first, exported->second));
        legacy.publish();
        const auto view = legacy.view();
        REQUIRE(view->state_at(0) == (result->state.overlay.deleted ? OverlayState::Deleted : OverlayState::Active));
        REQUIRE(view->effective_content_at(0) == result->state.overlay.content.value_or(candidate.content));
        REQUIRE(view->effective_importance_at(0) == result->state.overlay.importance.value_or(candidate.importance));
    }
    // Projection/export alone leave a fresh old Store untouched, preserving the runtime boundary.
    Store untouched;
    REQUIRE(untouched.submit_candidates(std::span{&candidate, 1}) == 1);
    untouched.publish();
    REQUIRE(untouched.view()->effective_content_at(0) == "original");
    REQUIRE(untouched.overlay_count() == 0);
}

TEST_CASE("Versioned review replay checks envelope identity schema and hash before folding",
          "[unit][memory][versioned_review][persist]") {
    const auto binding = review_binding();
    IdentityRegistry identities;
    register_target(identities, binding);
    auto event = review_event(review_fact(binding, 0, ReviewOp::Delete, 20), 2);
    bool reseal = true;
    SECTION("schema") { event.schema_ver = 2; }
    SECTION("type") { event.type = "memory.reviewed"; }
    SECTION("kind") { event.kind = events::EventKind::Denied; }
    SECTION("actor") { event.actor = review_id<PrincipalId>(9); }
    SECTION("command") { event.command = review_id<CommandId>(9); }
    SECTION("stream") { event.stream.id = review_id<SessionId>(9).bytes(); }
    SECTION("stream kind") { event.stream.kind = events::StreamKind::Identity; }
    SECTION("seq") { event.seq = 0; }
    SECTION("delegation") { event.on_behalf_of = review_id<PrincipalId>(9); }
    SECTION("hash") { event.wall_ms += 1; reseal = false; }
    if (reseal) events::seal(event);
    VersionedReviewStore recovered;
    REQUIRE_FALSE(recovered.replay(identities, event));
    REQUIRE(recovered.get(identities, binding.scope, binding.memory)->overlay_revision == 0);
}
