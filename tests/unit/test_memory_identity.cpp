#include <oly/memory/identity_registry.hpp>

#include <oly/codec/codec.hpp>
#include <oly/events/envelope.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <span>
#include <utility>

using namespace oly;
using namespace oly::memory;

namespace {

template <typename Id>
Id registry_id(unsigned char suffix) {
    Ulid::Bytes bytes{};
    // Deliberately identical first 15 bytes: prefix/bucket keys must not define equality.
    bytes[0] = std::byte{0x01};
    bytes[15] = static_cast<std::byte>(suffix);
    return Id::from_bytes(bytes);
}

ContentId registry_fingerprint(unsigned char suffix) {
    ContentId fp;
    fp.bytes.fill(std::byte{0x5a});
    fp.bytes.back() = static_cast<std::byte>(suffix);
    return fp;
}

IdentityBinding binding() {
    return {{registry_id<cell::TenantId>(8), registry_id<PrincipalId>(1),
             registry_id<PrincipalId>(2), registry_id<SessionId>(3)},
            registry_id<MemoryId>(4), registry_fingerprint(5), 1};
}

cell::CommandIdentity command_for(const IdentityBinding& value, unsigned char nonce = 6) {
    cell::IdentitySigningKey issuer;
    issuer.generation = cell::Generation{7};
    issuer.secret.fill(std::byte{0x0b});
    issuer.issue_from = cell::UnixMillis{1000};
    issuer.issue_until = cell::UnixMillis{2000};
    issuer.max_window_ms = 1000;
    cell::CommandKey key{{value.scope.tenant,
                          cell::StreamId::from_bytes(value.scope.session.bytes())},
                         value.scope.owner, memory_identity_action, registry_id<CommandId>(nonce)};
    return cell::issue_identity(key, cell::UnixMillis{1100}, cell::UnixMillis{1500}, issuer).value();
}

IdentityRegistration registration(const IdentityBinding& value, unsigned char nonce = 6) {
    return make_identity_registration(value, command_for(value, nonce)).value();
}

events::EventEnvelope committed_event(const IdentityRegistration& fact, std::uint64_t seq = 1) {
    auto event = identity_registration_event(fact).value();
    event.seq = seq;
    event.wall_ms = 1200;
    events::seal(event);
    return event;
}

MemoryId old_id(ContentId fp) {
    Ulid::Bytes prefix{};
    std::copy_n(fp.bytes.begin(), prefix.size(), prefix.begin());
    return MemoryId::from_bytes(prefix);
}

} // namespace

TEST_CASE("Memory identity registration has canonical versioned recovery bytes",
          "[unit][memory][identity][persist]") {
    const auto fact = registration(binding());
    auto payload = encode_identity_registration(fact);
    REQUIRE(payload);
    REQUIRE(payload->size() == max_memory_identity_payload);
    // Pin the field order and codec widths independently of the registration encoder.
    codec::Encoder expected;
    expected.u16(1);
    expected.ulid(fact.binding.scope.tenant.bytes());
    expected.ulid(fact.binding.scope.owner.bytes());
    expected.ulid(fact.binding.scope.persona.bytes());
    expected.ulid(fact.binding.scope.session.bytes());
    expected.ulid(fact.binding.memory.bytes());
    expected.content(fact.binding.legacy_fingerprint.bytes);
    expected.u64(1);
    expected.u32(fact.identity.format);
    expected.ulid(fact.identity.key.resource.tenant.bytes());
    expected.ulid(fact.identity.key.resource.stream.bytes());
    expected.ulid(fact.identity.key.principal.bytes());
    expected.ulid(fact.identity.key.command.bytes());
    expected.i64(7);
    expected.i64(1100);
    expected.i64(1500);
    expected.content(fact.identity.authentication.bytes);
    expected.u32(fact.digest.version);
    expected.content(fact.digest.hash.bytes);
    REQUIRE(*payload == std::move(expected).take());
    auto decoded = decode_identity_registration(*payload);
    REQUIRE(decoded);
    REQUIRE(decoded->binding == fact.binding);
    REQUIRE(decoded->identity.authentication == fact.identity.authentication);
    REQUIRE(decoded->identity.key == fact.identity.key);
    REQUIRE(decoded->identity.issued_at == fact.identity.issued_at);
    REQUIRE(decoded->identity.admission_until == fact.identity.admission_until);
    REQUIRE(decoded->digest == fact.digest);
    REQUIRE(encode_identity_registration(*decoded).value() == *payload);

    const auto event = committed_event(fact);
    auto wire = events::encode_envelope(event);
    auto restored_event = events::decode_envelope(wire);
    REQUIRE(restored_event);
    IdentityRegistry recovered;
    auto result = recovered.replay(*restored_event);
    REQUIRE(result);
    REQUIRE_FALSE(result->replayed);
    REQUIRE(recovered.resolve(fact.binding.scope, fact.binding.memory).value() == fact.binding);
    REQUIRE(recovered.resolve_legacy(fact.binding.scope, fact.binding.legacy_fingerprint).value() ==
            fact.binding);
    REQUIRE(recovered.resolve_legacy_id(fact.binding.scope, old_id(fact.binding.legacy_fingerprint))
                .value() == fact.binding);
    REQUIRE(recovered.replay(*restored_event)->replayed);
    REQUIRE(recovered.size() == 1);
}

TEST_CASE("Memory registration rejects truncated oversized unknown and altered payloads",
          "[unit][memory][identity][persist]") {
    const auto fact = registration(binding());
    const auto bytes = encode_identity_registration(fact).value();
    for (std::size_t length = 0; length < bytes.size(); ++length) {
        CAPTURE(length);
        REQUIRE_FALSE(decode_identity_registration(std::span{bytes}.first(length)));
    }
    auto changed = bytes;
    changed.push_back(std::byte{0});
    auto oversized = decode_identity_registration(changed);
    REQUIRE_FALSE(oversized);
    REQUIRE(oversized.error().code == "memory.identity_payload_too_large");
    changed = bytes;
    changed[0] = std::byte{2};
    REQUIRE(decode_identity_registration(changed).error().code == "memory.identity_schema_unsupported");
    changed = bytes;
    // Alter the binding while retaining the original digest.
    changed[2 + 4 * 16 + 15] ^= std::byte{1};
    REQUIRE(decode_identity_registration(changed).error().code == "memory.identity_conflict");
    auto mismatched = fact;
    mismatched.digest.hash.bytes.back() ^= std::byte{1};
    REQUIRE_FALSE(encode_identity_registration(mismatched));
}

TEST_CASE("Memory command replay binds complete identity original window and digest",
          "[unit][memory][identity]") {
    const auto original = registration(binding());
    IdentityRegistry registry;
    REQUIRE(registry.apply(original));
    REQUIRE(registry.apply(original)->replayed);
    auto changed = original;
    SECTION("digest") { changed.digest.hash.bytes.back() ^= std::byte{1}; }
    SECTION("authentication") { changed.identity.authentication.bytes.back() ^= std::byte{1}; }
    SECTION("issuer generation") { changed.identity.issuer_generation = cell::Generation{8}; }
    SECTION("issued at") { changed.identity.issued_at = cell::UnixMillis{1101}; }
    SECTION("admission deadline") { changed.identity.admission_until = cell::UnixMillis{1501}; }
    SECTION("memory") {
        changed.binding.memory = registry_id<MemoryId>(9);
        changed = make_identity_registration(changed.binding, changed.identity).value();
    }
    SECTION("fingerprint") {
        changed.binding.legacy_fingerprint = registry_fingerprint(9);
        changed = make_identity_registration(changed.binding, changed.identity).value();
    }
    SECTION("scope owner") {
        changed.binding.scope.owner = registry_id<PrincipalId>(9);
        changed = make_identity_registration(changed.binding, changed.identity).value();
    }
    auto result = registry.apply(changed);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == "memory.identity_conflict");
    REQUIRE(registry.size() == 1);
    REQUIRE(registry.resolve(original.binding.scope, original.binding.memory).value() == original.binding);
}

TEST_CASE("Memory bindings enforce one-to-one registration before changing state",
          "[unit][memory][identity]") {
    const auto original = registration(binding());
    IdentityRegistry registry;
    REQUIRE(registry.apply(original));
    auto other = original.binding;
    SECTION("same fingerprint another memory") { other.memory = registry_id<MemoryId>(9); }
    SECTION("same memory another fingerprint") { other.legacy_fingerprint = registry_fingerprint(9); }
    auto conflict = registry.apply(registration(other, 10));
    REQUIRE_FALSE(conflict);
    REQUIRE(conflict.error().code == "memory.identity_binding_conflict");
    REQUIRE(registry.size() == 1);
    // A refused command was not installed; a valid binding can use that command afterward.
    other.memory = registry_id<MemoryId>(11);
    other.legacy_fingerprint = registry_fingerprint(12);
    REQUIRE(registry.apply(registration(other, 10)));
    REQUIRE(registry.size() == 2);
}

TEST_CASE("Memory identical bindings retain both distinct command replay records",
          "[unit][memory][identity]") {
    const auto first = registration(binding());
    const auto second = registration(first.binding, 10);
    IdentityRegistry registry;
    REQUIRE(registry.apply(first));
    const auto result = registry.apply(second);
    REQUIRE(result);
    REQUIRE_FALSE(result->replayed);
    REQUIRE(result->binding == first.binding);
    REQUIRE(registry.size() == 1);
    REQUIRE(registry.resolve(first.binding.scope, first.binding.memory).value() == first.binding);
    REQUIRE(registry.resolve_legacy(first.binding.scope, first.binding.legacy_fingerprint).value() ==
            first.binding);
    REQUIRE(registry.apply(first)->replayed);
    REQUIRE(registry.apply(second)->replayed);

    // The second command must have its own replay record even though neither
    // binding index needed a new node.
    auto changed = first.binding;
    changed.memory = registry_id<MemoryId>(11);
    changed.legacy_fingerprint = registry_fingerprint(12);
    REQUIRE(registry.apply(registration(changed, 10)).error().code == "memory.identity_conflict");
    REQUIRE(registry.size() == 1);
    REQUIRE(registry.apply(second)->replayed);
}

TEST_CASE("Memory scope equality keeps all tenant owner persona and session bytes",
          "[unit][memory][identity][scope]") {
    const auto base = binding();
    IdentityRegistry registry;
    REQUIRE(registry.apply(registration(base)));
    auto other = base;
    SECTION("tenant") { other.scope.tenant = registry_id<cell::TenantId>(19); }
    SECTION("owner") { other.scope.owner = registry_id<PrincipalId>(19); }
    SECTION("persona") { other.scope.persona = registry_id<PrincipalId>(19); }
    SECTION("session") { other.scope.session = registry_id<SessionId>(19); }
    REQUIRE(other.scope != base.scope);
    REQUIRE(registry.resolve(other.scope, base.memory).error().code == "memory.identity_unknown");
    REQUIRE(registry.resolve_legacy(other.scope, base.legacy_fingerprint).error().code ==
            "memory.identity_unknown");
    REQUIRE(registry.resolve_legacy_id(other.scope, old_id(base.legacy_fingerprint)).error().code ==
            "memory.identity_unknown");
    // Same legacy fingerprint can belong to another complete scope with its own stable ID.
    other.memory = registry_id<MemoryId>(20);
    REQUIRE(registry.apply(registration(other, 21)));
    REQUIRE(registry.resolve_legacy(base.scope, base.legacy_fingerprint)->memory == base.memory);
    REQUIRE(registry.resolve_legacy(other.scope, base.legacy_fingerprint)->memory == other.memory);
    REQUIRE(registry.size() == 2);
    IdentityRegistry recovered;
    REQUIRE(recovered.replay(committed_event(registration(base))));
    REQUIRE(recovered.replay(committed_event(registration(other, 21), 2)));
    REQUIRE(recovered.resolve_legacy(base.scope, base.legacy_fingerprint)->memory == base.memory);
    REQUIRE(recovered.resolve_legacy(other.scope, base.legacy_fingerprint)->memory == other.memory);
    REQUIRE(recovered.resolve_legacy_id(base.scope, old_id(base.legacy_fingerprint))->memory == base.memory);
    REQUIRE(recovered.resolve_legacy_id(other.scope, old_id(base.legacy_fingerprint))->memory == other.memory);
}

TEST_CASE("Memory old truncated references explicitly reject ambiguity and unknown targets",
          "[unit][memory][identity][legacy]") {
    auto first = binding();
    auto second = first;
    second.memory = registry_id<MemoryId>(9);
    second.legacy_fingerprint = registry_fingerprint(10); // Same first 31 bytes.
    IdentityRegistry registry;
    REQUIRE(registry.apply(registration(first)));
    REQUIRE(registry.apply(registration(second, 11)));
    auto ambiguous = registry.resolve_legacy_id(first.scope, old_id(first.legacy_fingerprint));
    REQUIRE_FALSE(ambiguous);
    REQUIRE(ambiguous.error().code == "memory.identity_ambiguous");
    REQUIRE(registry.resolve_legacy(first.scope, first.legacy_fingerprint)->memory == first.memory);
    REQUIRE(registry.resolve_legacy(first.scope, second.legacy_fingerprint)->memory == second.memory);
    REQUIRE(registry.resolve_legacy(first.scope, registry_fingerprint(12)).error().code ==
            "memory.identity_unknown");
    REQUIRE(registry.resolve_legacy_id(first.scope, registry_id<MemoryId>(12)).error().code ==
            "memory.identity_unknown");
    // All mappings and the ambiguity survive rebuilding solely from encoded facts.
    IdentityRegistry recovered;
    REQUIRE(recovered.replay(committed_event(registration(first))));
    REQUIRE(recovered.replay(committed_event(registration(second, 11), 2)));
    REQUIRE(recovered.resolve_legacy_id(first.scope, old_id(first.legacy_fingerprint)).error().code ==
            "memory.identity_ambiguous");
}

TEST_CASE("Memory replay rejects envelope substitutions even when resealed",
          "[unit][memory][identity][persist]") {
    auto event = committed_event(registration(binding()));
    SECTION("actor") { event.actor = registry_id<PrincipalId>(9); }
    SECTION("command") { event.command = registry_id<CommandId>(9); }
    SECTION("session") { event.stream.id = registry_id<SessionId>(9).bytes(); }
    SECTION("stream kind") { event.stream.kind = events::StreamKind::Identity; }
    SECTION("kind") { event.kind = events::EventKind::Denied; }
    SECTION("type") { event.type = "memory.reviewed"; }
    SECTION("unassigned seq") { event.seq = 0; }
    SECTION("delegation") { event.on_behalf_of = registry_id<PrincipalId>(9); }
    SECTION("schema") { event.schema_ver = 2; }
    events::seal(event);
    IdentityRegistry recovered;
    REQUIRE_FALSE(recovered.replay(event));
    REQUIRE(recovered.size() == 0);
}

TEST_CASE("Memory registration validates scope IDs revision and command action",
          "[unit][memory][identity]") {
    auto value = binding();
    auto command = command_for(value);
    SECTION("tenant absent") { value.scope.tenant = cell::TenantId{}; }
    SECTION("command tenant mismatch") { command.key.resource.tenant = registry_id<cell::TenantId>(9); }
    SECTION("owner") { value.scope.owner = PrincipalId{}; }
    SECTION("persona") { value.scope.persona = PrincipalId{}; }
    SECTION("session") { value.scope.session = SessionId{}; }
    SECTION("memory") { value.memory = MemoryId{}; }
    SECTION("fingerprint") { value.legacy_fingerprint = ContentId{}; }
    SECTION("revision") { value.candidate_revision = 2; }
    SECTION("action") { command.key.action = "message.send"; }
    SECTION("command") { command.key.command = CommandId{}; }
    SECTION("resource") { command.key.resource.stream = registry_id<cell::StreamId>(9); }
    SECTION("identity format") { command.format = 2; }
    SECTION("window") { command.admission_until = command.issued_at; }
    REQUIRE_FALSE(make_identity_registration(value, command));
}

TEST_CASE("Memory replay verifies hash and does not treat it as signature authentication",
          "[unit][memory][identity][persist]") {
    const auto fact = registration(binding());
    auto event = committed_event(fact);
    event.wall_ms += 1;
    IdentityRegistry recovered;
    REQUIRE_FALSE(recovered.replay(event));
    REQUIRE(recovered.size() == 0);
    events::seal(event);
    REQUIRE(recovered.replay(event));
    // No fresh clock is used: already committed work retains its original absolute window.
    event.wall_ms = 100000;
    events::seal(event);
    REQUIRE(recovered.replay(event)->replayed);
}
