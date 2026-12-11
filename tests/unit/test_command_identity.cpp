#include <oly/cell/command_identity.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string_view>

using namespace oly;
using namespace oly::cell;

namespace {
template <typename Id>
Id identity_id(unsigned char value) {
    Ulid::Bytes bytes{};
    bytes[15] = static_cast<std::byte>(value);
    return Id::from_bytes(bytes);
}
CommandKey key() {
    return {{identity_id<TenantId>(1), identity_id<StreamId>(2)}, identity_id<PrincipalId>(3),
            "message.send", identity_id<CommandId>(4)};
}
IdentitySigningKey issuer() {
    IdentitySigningKey result;
    result.generation = Generation{7};
    result.secret.fill(std::byte{0x0b});
    result.issue_from = UnixMillis{1000};
    result.issue_until = UnixMillis{2000};
    result.max_window_ms = 1000;
    return result;
}
std::vector<std::byte> bytes(std::string_view value) {
    const auto data = std::as_bytes(std::span{value.data(), value.size()});
    return {data.begin(), data.end()};
}
CommandIdentity issued() {
    return issue_identity(key(), UnixMillis{1100}, UnixMillis{1500}, issuer()).value();
}
CanonicalRequest request() {
    return {1, {{"text", bytes("hello")}, {"format", bytes("plain")}}};
}
} // namespace

TEST_CASE("Command identity authenticates complete scope and exclusive admission deadline", "[cell][identity]") {
    const auto identity = issued();
    REQUIRE(authenticate_identity(identity, issuer()));
    REQUIRE(check_new_admission(identity, issuer(), UnixMillis{1100}));
    REQUIRE(check_new_admission(identity, issuer(), UnixMillis{1499}));
    REQUIRE(check_new_admission(identity, issuer(), UnixMillis{1500}).error().code == "cell.identity_expired");
    REQUIRE(check_new_admission(identity, issuer(), UnixMillis{1099}).error().code == "cell.identity_not_yet_valid");
    // Recovery repeats the ORIGINAL absolute time window; expiration is never reset.
    const auto recovered = identity;
    REQUIRE_FALSE(check_new_admission(recovered, issuer(), UnixMillis{5000}));
    REQUIRE(authenticate_identity(recovered, issuer())); // Accepted work remains queryable.
}

TEST_CASE("Command identity rejects timestamp edits and every scope substitution", "[cell][identity]") {
    const auto original = issued();
    auto tampered = original;
    SECTION("tenant") { tampered.key.resource.tenant = identity_id<TenantId>(9); }
    SECTION("resource") { tampered.key.resource.stream = identity_id<StreamId>(9); }
    SECTION("principal") { tampered.key.principal = identity_id<PrincipalId>(9); }
    SECTION("action") { tampered.key.action = "member.modify"; }
    SECTION("nonce") { tampered.key.command = identity_id<CommandId>(9); }
    SECTION("issued time") { tampered.issued_at = UnixMillis{1101}; }
    SECTION("deadline") { tampered.admission_until = UnixMillis{1501}; }
    SECTION("generation") { tampered.issuer_generation = Generation{8}; }
    SECTION("authentication") { tampered.authentication.bytes[31] ^= std::byte{1}; }
    REQUIRE_FALSE(authenticate_identity(tampered, issuer()));
}

TEST_CASE("Command identity refuses unauthorized signing generations and oversized windows", "[cell][identity]") {
    auto other = issuer();
    other.secret[0] ^= std::byte{1};
    REQUIRE_FALSE(authenticate_identity(issued(), other));
    other = issuer();
    other.generation = Generation{8};
    REQUIRE_FALSE(authenticate_identity(issued(), other));
    REQUIRE_FALSE(issue_identity(key(), UnixMillis{999}, UnixMillis{1500}, issuer()));
    REQUIRE_FALSE(issue_identity(key(), UnixMillis{2000}, UnixMillis{2500}, issuer()));
    REQUIRE_FALSE(issue_identity(key(), UnixMillis{1100}, UnixMillis{2101}, issuer()));
    REQUIRE_FALSE(issue_identity(key(), UnixMillis{1100}, UnixMillis{1100}, issuer()));
    other = issuer();
    other.secret.fill(std::byte{0});
    REQUIRE_FALSE(issue_identity(key(), UnixMillis{1100}, UnixMillis{1500}, other));
}

TEST_CASE("Command canonical digest sorts fields but preserves schema and complete resource scope", "[cell][identity][digest]") {
    const auto original = digest_request(key(), request());
    REQUIRE(original);
    auto reordered = request();
    std::reverse(reordered.fields.begin(), reordered.fields.end());
    REQUIRE(digest_request(key(), reordered).value() == original.value());
    auto different = request();
    different.schema_version = 2;
    REQUIRE(digest_request(key(), different).value() != original.value());
    different = request();
    different.fields.front().value = bytes("Hello");
    REQUIRE(digest_request(key(), different).value() != original.value());
    auto scope = key();
    scope.resource.tenant = identity_id<TenantId>(9);
    REQUIRE(digest_request(scope, request()).value() != original.value());
    scope = key();
    scope.resource.stream = identity_id<StreamId>(9);
    REQUIRE(digest_request(scope, request()).value() != original.value());
    scope = key();
    scope.principal = identity_id<PrincipalId>(9);
    REQUIRE(digest_request(scope, request()).value() != original.value());
    scope = key();
    scope.action = "message.edit";
    REQUIRE(digest_request(scope, request()).value() != original.value());
    // Nonce is the lookup key, not business payload. Same request under a new nonce
    // has the same digest, without claiming the two command identities are equal.
    scope = key();
    scope.command = identity_id<CommandId>(9);
    REQUIRE(digest_request(scope, request()).value() == original.value());
    REQUIRE(scope != key());
}

TEST_CASE("Command canonical framing separates boundaries, absence, empty and binary values", "[cell][identity][digest]") {
    const CanonicalRequest one{1, {{"a", bytes("bc")}}};
    const CanonicalRequest two{1, {{"ab", bytes("c")}}};
    REQUIRE(digest_request(key(), one).value() != digest_request(key(), two).value());
    const CanonicalRequest missing{1, {}};
    const CanonicalRequest empty{1, {{"a", {}}}};
    REQUIRE(digest_request(key(), missing).value() != digest_request(key(), empty).value());
    const CanonicalRequest binary{1, {{"a", {std::byte{0}, std::byte{1}}}}};
    const CanonicalRequest truncated{1, {{"a", {std::byte{0}}}}};
    REQUIRE(digest_request(key(), binary).value() != digest_request(key(), truncated).value());
}

TEST_CASE("Command canonical digest rejects ambiguous and unbounded requests", "[cell][identity][digest]") {
    auto input = request();
    input.fields.push_back(input.fields.front());
    REQUIRE(digest_request(key(), input).error().code == "cell.duplicate_request_field");
    input = request();
    input.fields.front().value.resize(max_canonical_request_bytes);
    REQUIRE(digest_request(key(), input).error().code == "cell.request_too_large");
    input = request();
    input.fields.resize(max_canonical_request_fields + 1);
    REQUIRE_FALSE(digest_request(key(), input));
    input = request();
    input.fields.front().name = std::string{"unsafe\0name", 11};
    REQUIRE_FALSE(digest_request(key(), input));
    input = request();
    input.schema_version = 0;
    REQUIRE_FALSE(digest_request(key(), input));
}
