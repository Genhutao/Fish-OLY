#include <oly/api/external_identity.hpp>
#include <oly/api/oidc_discovery.hpp>

#include "support/external_jwt.hpp"
#include "support/http_test_server.hpp"
#include <oly/core/bytes.hpp>
#include <oly/core/hash.hpp>
#include <oly/core/ulid.hpp>

#include <catch2/catch_test_macros.hpp>

#include <boost/json.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

namespace bj = boost::json;
using oly::api::ExternalIdentity;
using oly::api::ExternalIdentityDirectory;
using oly::api::ExternalIssuer;
using oly::api::ExternalReplayCache;
using oly::ContentId;
using oly::PrincipalId;

PrincipalId pid(const char* text) { return PrincipalId::from_string(text).value(); }

std::vector<std::byte> secret_bytes(const std::size_t n, const std::uint8_t seed) {
    std::vector<std::byte> out(n);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = std::byte{static_cast<std::uint8_t>(seed + i)};
    }
    return out;
}

std::span<const std::byte> text_bytes(const std::string_view text) {
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

std::string b64(const std::string_view text) {
    return oly::to_base64url(text_bytes(text));
}

std::string sign_jwt(const bj::object& header, const bj::object& payload,
                     const std::vector<std::byte>& secret) {
    const auto head = b64(bj::serialize(header));
    const auto body = b64(bj::serialize(payload));
    const std::string signing = head + "." + body;
    const auto mac = oly::hmac_sha256(secret, text_bytes(signing));
    return signing + "." + oly::to_base64url(mac);
}

ExternalIssuer issuer_fixture() {
    return ExternalIssuer{
        "https://idp.example.test", "oly-engine", secret_bytes(32, 0x41)};
}

bj::object header_fixture() {
    return bj::object{{"alg", "HS256"}, {"typ", "JWT"}};
}

bj::object claims_fixture(const std::uint64_t now_ms, const std::uint64_t ttl_s = 300) {
    const auto now_s = now_ms / 1000;
    return bj::object{{"iss", "https://idp.example.test"},
                      {"sub", "alice@example.test"},
                      {"aud", "oly-engine"},
                      {"iat", now_s},
                      {"exp", now_s + ttl_s},
                      {"jti", "jti-0001"}};
}

std::filesystem::path temp_dir() {
    return std::filesystem::temp_directory_path() /
           ("oly-external-identity-" + oly::UlidFactory{}.next().str());
}

struct TempDir {
    std::filesystem::path path = temp_dir();
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}  // namespace

TEST_CASE("external identity bindings are unique, idempotent and revocable",
          "[api][external_identity]") {
    ExternalIdentityDirectory directory;
    const auto alice = pid("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto bob = pid("01ARZ3NDEKTSV4RRFFQ69G5FBW");

    auto first = directory.bind("https://idp.example.test", "alice", alice, 1'700'000'000'000ull);
    REQUIRE(first.has_value());
    CHECK(first->created);
    CHECK(first->identity.principal == alice);
    CHECK(first->identity.bound_at_ms == 1'700'000'000'000ull);
    CHECK(directory.size() == 1);
    CHECK(directory.resolve("https://idp.example.test", "alice") == std::optional<PrincipalId>{alice});
    CHECK_FALSE(directory.resolve("https://idp.example.test", "Alice").has_value());

    // Same pair and principal is an idempotent confirmation, preserving first bound_at.
    auto repeat = directory.bind("https://idp.example.test", "alice", alice, 1'700'000'001'000ull);
    REQUIRE(repeat.has_value());
    CHECK_FALSE(repeat->created);
    CHECK(repeat->identity.bound_at_ms == 1'700'000'000'000ull);

    // Same pair bound to another principal is a conflict.
    auto conflict = directory.bind("https://idp.example.test", "alice", bob, 1'700'000'002'000ull);
    REQUIRE_FALSE(conflict.has_value());
    CHECK(conflict.error().code == "external_identity.conflict");
    CHECK(directory.resolve("https://idp.example.test", "alice") == std::optional<PrincipalId>{alice});

    // One principal may be linked from multiple issuers; entries sort deterministically.
    REQUIRE(directory.bind("https://idp2.example.test", "alice-2", alice, 1'700'000'003'000ull)
                .has_value());
    REQUIRE(directory.bind("https://idp.example.test", "alice2", bob, 1'700'000'004'000ull)
                .has_value());
    const auto entries = directory.entries();
    REQUIRE(entries.size() == 3);
    CHECK(entries[0].issuer == "https://idp.example.test");
    CHECK(entries[0].subject == "alice");
    CHECK(entries[1].issuer == "https://idp.example.test");
    CHECK(entries[1].subject == "alice2");
    CHECK(entries[2].issuer == "https://idp2.example.test");

    const std::vector<std::string> bad_issuers{
        "", "has space", "tab\tinside", "line\nbreak", std::string(257, 'i')};
    for (const auto& bad : bad_issuers) {
        auto result = directory.bind(bad, "alice", alice, 1);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "external_identity.issuer_invalid");
    }
    const std::vector<std::string> bad_subjects{
        "", "has space", "utf8-\xc3\xa9", std::string(256, 's')};
    for (const auto& bad : bad_subjects) {
        auto result = directory.bind("https://idp.example.test", bad, alice, 1);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "external_identity.subject_invalid");
    }
    auto nil = directory.bind("https://idp.example.test", "nobody", PrincipalId{}, 1);
    REQUIRE_FALSE(nil.has_value());
    CHECK(nil.error().code == "external_identity.principal_invalid");

    auto removed = directory.revoke("https://idp.example.test", "alice");
    REQUIRE(removed.has_value());
    CHECK(removed->principal == alice);
    CHECK_FALSE(directory.resolve("https://idp.example.test", "alice").has_value());
    CHECK(directory.size() == 2);
    auto missing = directory.revoke("https://idp.example.test", "alice");
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().code == "external_identity.not_found");
}

TEST_CASE("external identity snapshot persists deterministically and fails closed",
          "[api][external_identity]") {
    TempDir dir;
    const auto file = dir.path / "nested" / "external_identities.v1.json";
    CHECK(oly::api::load_external_identity_file(file).value().empty());

    const auto alice = pid("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto bob = pid("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const std::vector<ExternalIdentity> input{
        ExternalIdentity{"https://idp2.example.test", "bob", bob, 20},
        ExternalIdentity{"https://idp.example.test", "alice", alice, 10},
    };
    REQUIRE(oly::api::save_external_identity_file(file, input).has_value());
    const auto loaded = oly::api::load_external_identity_file(file);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->size() == 2);
    CHECK((*loaded)[0].issuer == "https://idp.example.test");
    CHECK((*loaded)[0].subject == "alice");
    CHECK((*loaded)[0].principal == alice);
    CHECK((*loaded)[0].bound_at_ms == 10);
    CHECK((*loaded)[1].issuer == "https://idp2.example.test");
    CHECK((*loaded)[1].bound_at_ms == 20);

    ExternalIdentityDirectory directory;
    REQUIRE(directory.replace_entries(*loaded).has_value());
    CHECK(directory.resolve("https://idp2.example.test", "bob") == std::optional<PrincipalId>{bob});

    const auto corrupt_case = [&](const std::string_view text, const char* code) {
        const auto broken = dir.path / ("broken-" + oly::UlidFactory{}.next().str() + ".json");
        std::ofstream out(broken, std::ios::binary | std::ios::trunc);
        out << text;
        out.close();
        auto result = oly::api::load_external_identity_file(broken);
        INFO(text);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
    };
    corrupt_case("{not-json", "external_identity.corrupt");
    corrupt_case(R"({"version":2,"identities":[]})", "external_identity.corrupt");
    corrupt_case(R"({"version":1,"identities":{}})", "external_identity.corrupt");
    corrupt_case(R"({"version":1,"identities":[{"issuer":"https://idp","subject":"a","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV"}]})",
                 "external_identity.corrupt");
    corrupt_case(R"({"version":1,"identities":[{"issuer":"https://idp","subject":"a","principal":"bad","bound_at_ms":1}]})",
                 "external_identity.corrupt");
    corrupt_case(R"({"version":1,"identities":[{"issuer":"bad issuer","subject":"a","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","bound_at_ms":1}]})",
                 "external_identity.corrupt");
    corrupt_case(R"({"version":1,"identities":[{"issuer":"https://idp","subject":"a","principal":"01ARZ3NDEKTSV4RRFFQ69G5FAV","bound_at_ms":1},{"issuer":"https://idp","subject":"a","principal":"01ARZ3NDEKTSV4RRFFQ69G5FBW","bound_at_ms":2}]})",
                 "external_identity.corrupt");

    // Capacity bound is enforced before any persistence or partial publish.
    std::vector<ExternalIdentity> oversized;
    oversized.reserve(oly::api::kMaxExternalIdentities + 1);
    for (std::size_t i = 0; i <= oly::api::kMaxExternalIdentities; ++i) {
        oversized.push_back(ExternalIdentity{"https://idp.example.test",
                                             "s-" + std::to_string(i), alice, 1});
    }
    auto too_many = directory.replace_entries(std::move(oversized));
    REQUIRE_FALSE(too_many.has_value());
    CHECK(too_many.error().code == "external_identity.capacity");
    CHECK(directory.size() == 2);

    // Duplicate entries in replace_entries are corrupt rather than silently merged.
    auto duplicate = directory.replace_entries(
        {ExternalIdentity{"https://idp.example.test", "alice", alice, 1},
         ExternalIdentity{"https://idp.example.test", "alice", bob, 2}});
    REQUIRE_FALSE(duplicate.has_value());
    CHECK(duplicate.error().code == "external_identity.corrupt");
}

TEST_CASE("trusted issuer configuration is parsed strictly without echoing secrets",
          "[api][external_identity]") {
    TempDir dir;
    std::filesystem::create_directories(dir.path);
    const std::string secret_hex =
        "4100000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000";
    const auto write = [&](const std::string_view body) {
        const auto file = dir.path / ("issuers-" + oly::UlidFactory{}.next().str() + ".json");
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << body;
        out.close();
        return file;
    };
    const auto good = write(
        R"({"version":1,"issuers":[{"issuer":"https://idp.example.test","audience":"oly-engine","secret_hex":")" +
        secret_hex.substr(0, 64) + R"("}]})");
    auto loaded = oly::api::load_external_issuer_file(good);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->size() == 1);
    CHECK((*loaded)[0].issuer == "https://idp.example.test");
    CHECK((*loaded)[0].audience == "oly-engine");
    CHECK((*loaded)[0].secret.size() == 32);
    REQUIRE(oly::api::validate_external_issuers(*loaded).has_value());

    const auto expect_bad = [&](const std::string_view body, const char* code) {
        const auto file = write(body);
        auto result = oly::api::load_external_issuer_file(file);
        INFO(body);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
        CHECK(result.error().message.find("deadbeef") == std::string::npos);
    };
    expect_bad(R"({"version":5,"issuers":[]})", "external_issuer.file_corrupt");
    expect_bad(R"({"version":1,"issuers":[],"extra":1})", "external_issuer.file_corrupt");
    expect_bad(R"({"version":1,"issuers":{}})", "external_issuer.file_corrupt");
    expect_bad(R"({"version":1,"issuers":[{"issuer":"https://idp","audience":"a"}]})",
               "external_issuer.file_corrupt");
    expect_bad(R"({"version":1,"issuers":[{"issuer":"https://idp","audience":"a","secret_hex":"zz"}]})",
               "external_issuer.file_corrupt");
    expect_bad(R"({"version":1,"issuers":[{"issuer":"https://idp","audience":"a","secret_hex":"deadbeef"}]})",
               "external_issuer.secret_invalid");
    expect_bad(R"({"version":1,"issuers":[{"issuer":"bad issuer","audience":"a","secret_hex":")" +
                   secret_hex.substr(0, 64) + R"("}]})",
               "external_issuer.issuer_invalid");
    expect_bad(R"({"version":1,"issuers":[{"issuer":"https://idp","audience":"bad aud","secret_hex":")" +
                   secret_hex.substr(0, 64) + R"("}]})",
               "external_issuer.audience_invalid");
    expect_bad(R"({"version":1,"issuers":[{"issuer":"https://idp","audience":"a","secret_hex":")" +
                   secret_hex.substr(0, 64) + R"("},{"issuer":"https://idp","audience":"b","secret_hex":")" +
                   secret_hex.substr(0, 64) + R"("}]})",
               "external_issuer.duplicate");

    // Library-boundary validation: secret bounds, duplicate issuer, count limit.
    auto short_secret = issuer_fixture();
    short_secret.secret.resize(31);
    CHECK(oly::api::validate_external_issuers(std::span<const ExternalIssuer>(&short_secret, 1))
              .error().code == "external_issuer.secret_invalid");
    auto long_secret = issuer_fixture();
    long_secret.secret.resize(65);
    CHECK(oly::api::validate_external_issuers(std::span<const ExternalIssuer>(&long_secret, 1))
              .error().code == "external_issuer.secret_invalid");
    const ExternalIssuer first = issuer_fixture();
    const ExternalIssuer second = issuer_fixture();
    const std::array<ExternalIssuer, 2> duplicate_pair{first, second};
    CHECK(oly::api::validate_external_issuers(duplicate_pair).error().code ==
          "external_issuer.duplicate");
    std::vector<ExternalIssuer> many;
    for (std::size_t i = 0; i <= oly::api::kMaxExternalIssuers; ++i) {
        ExternalIssuer item = issuer_fixture();
        item.issuer = "https://idp" + std::to_string(i) + ".example.test";
        many.push_back(std::move(item));
    }
    CHECK(oly::api::validate_external_issuers(many).error().code == "external_issuer.too_many");
}

TEST_CASE("HS256 external assertions verify signature, audience and time bounds",
          "[api][external_identity]") {
    const std::uint64_t now_ms = 1'700'000'000'000ull;
    const auto issuer = issuer_fixture();
    const std::vector<ExternalIssuer> issuers{issuer};

    auto ok_token = sign_jwt(header_fixture(), claims_fixture(now_ms), issuer.secret);
    auto verified = oly::api::verify_external_assertion(ok_token, issuers, now_ms);
    REQUIRE(verified.has_value());
    CHECK(verified->issuer == "https://idp.example.test");
    CHECK(verified->subject == "alice@example.test");
    CHECK(verified->jti == "jti-0001");
    CHECK(verified->expires_at_ms == (now_ms / 1000 + 300) * 1000);

    // aud may be an array containing the configured audience.
    auto array_aud = claims_fixture(now_ms);
    array_aud["aud"] = bj::array{"other-service", "oly-engine"};
    REQUIRE(oly::api::verify_external_assertion(
                sign_jwt(header_fixture(), array_aud, issuer.secret), issuers, now_ms)
                .has_value());

    const auto expect_fail = [&](const std::string& token, const std::uint64_t at_ms,
                                 const char* code) {
        auto result = oly::api::verify_external_assertion(token, issuers, at_ms);
        INFO(code);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
    };
    // Signature: wrong secret, tampered payload, malformed/empty/padded segments.
    expect_fail(sign_jwt(header_fixture(), claims_fixture(now_ms), secret_bytes(32, 0x99)),
                now_ms, "external_assertion.signature_invalid");
    expect_fail(ok_token + "x", now_ms, "external_assertion.signature_invalid");
    expect_fail("", now_ms, "external_assertion.malformed");
    expect_fail("a.b", now_ms, "external_assertion.malformed");
    {
        const std::string head = b64(bj::serialize(header_fixture()));
        const std::string body = b64(bj::serialize(claims_fixture(now_ms)));
        expect_fail(head + "." + body + ".AAAA", now_ms,
                    "external_assertion.signature_invalid");
    }
    expect_fail(std::string(oly::api::kMaxAssertionBytes + 1, 'a'), now_ms,
                "external_assertion.malformed");
    {
        auto padded = ok_token;
        const auto last = padded.rfind('.');
        padded.insert(last, "=");
        expect_fail(padded, now_ms, "external_assertion.malformed");
    }

    // Header constraints: unsupported alg rejected; typ must be JWT; crit unsupported.
    for (const auto* alg : {"none", "HS512", "RS384"}) {
        auto header = header_fixture();
        header["alg"] = alg;
        expect_fail(sign_jwt(header, claims_fixture(now_ms), issuer.secret), now_ms,
                    "external_assertion.malformed");
    }
    {
        // Asymmetric alg against a shared-secret issuer: fail closed (no key confusion).
        auto header = header_fixture();
        header["alg"] = "RS256";
        expect_fail(sign_jwt(header, claims_fixture(now_ms), issuer.secret), now_ms,
                    "external_assertion.algorithm_mismatch");
    }
    {
        auto header = header_fixture();
        header["typ"] = "at+jwt";
        expect_fail(sign_jwt(header, claims_fixture(now_ms), issuer.secret), now_ms,
                    "external_assertion.malformed");
        header["typ"] = "jwt";
        REQUIRE(oly::api::verify_external_assertion(
                    sign_jwt(header, claims_fixture(now_ms), issuer.secret), issuers, now_ms)
                    .has_value());
    }
    {
        auto header = header_fixture();
        header["crit"] = bj::array{"exp"};
        expect_fail(sign_jwt(header, claims_fixture(now_ms), issuer.secret), now_ms,
                    "external_assertion.malformed");
    }

    // Claims: unknown issuer, audience mismatch, invalid/missing claims.
    {
        auto claims = claims_fixture(now_ms);
        claims["iss"] = "https://evil.example.test";
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.issuer_unknown");
    }
    {
        auto claims = claims_fixture(now_ms);
        claims["aud"] = "someone-else";
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.audience_mismatch");
        claims["aud"] = bj::array{"other"};
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.audience_mismatch");
        claims.erase("aud");
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.claims_invalid");
        claims["aud"] = 7;
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.claims_invalid");
    }
    {
        auto claims = claims_fixture(now_ms);
        claims.erase("sub");
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.claims_invalid");
        claims = claims_fixture(now_ms);
        claims.erase("jti");
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.claims_invalid");
        claims = claims_fixture(now_ms);
        claims["jti"] = "has space";
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.claims_invalid");
        claims = claims_fixture(now_ms);
        claims.erase("exp");
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.claims_invalid");
    }

    // Time bounds: expiry, horizon, not-before leeway, iat future and ordering.
    {
        auto claims = claims_fixture(now_ms);
        claims["exp"] = now_ms / 1000;
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.expired");
        claims = claims_fixture(now_ms);
        claims["exp"] = now_ms / 1000 + 86'401;
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.claims_invalid");
        claims = claims_fixture(now_ms);
        claims["nbf"] = now_ms / 1000 + 6;
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.not_yet_valid");
        // Within the 5s leeway, nbf is accepted.
        claims["nbf"] = now_ms / 1000 + 5;
        REQUIRE(oly::api::verify_external_assertion(
                    sign_jwt(header_fixture(), claims, issuer.secret), issuers, now_ms)
                    .has_value());
        claims = claims_fixture(now_ms);
        claims["iat"] = now_ms / 1000 + 61;
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.claims_invalid");
        claims = claims_fixture(now_ms);
        claims["iat"] = now_ms / 1000 + 10;
        claims["exp"] = now_ms / 1000 + 5;
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.claims_invalid");
        claims = claims_fixture(now_ms);
        claims["iat"] = now_ms / 1000 - 90'000;
        claims["exp"] = now_ms / 1000 + 100;
        expect_fail(sign_jwt(header_fixture(), claims, issuer.secret), now_ms,
                    "external_assertion.claims_invalid");
    }
}

TEST_CASE("external assertion replay cache rejects duplicates and evicts only expired entries",
          "[api][external_identity]") {
    ExternalReplayCache cache(2);
    const std::uint64_t now_ms = 1'700'000'000'000ull;
    REQUIRE(cache.consume("https://idp.example.test", "jti-1", now_ms + 1000, now_ms).has_value());
    CHECK(cache.size() == 1);
    auto duplicate = cache.consume("https://idp.example.test", "jti-1", now_ms + 1000, now_ms);
    REQUIRE_FALSE(duplicate.has_value());
    CHECK(duplicate.error().code == "external_assertion.replay");
    REQUIRE(cache.consume("https://idp.example.test", "jti-2", now_ms + 2000, now_ms).has_value());
    CHECK(cache.size() == 2);

    // Capacity full with live entries rejects; expired entries are pruned first.
    auto full = cache.consume("https://idp.example.test", "jti-3", now_ms + 3000, now_ms);
    REQUIRE_FALSE(full.has_value());
    CHECK(full.error().code == "external_assertion.replay_capacity");
    REQUIRE(cache.consume("https://idp.example.test", "jti-3", now_ms + 4000, now_ms + 1500)
                .has_value());
    CHECK(cache.size() == 2);
    cache.clear();
    CHECK(cache.size() == 0);
}

TEST_CASE("JWKS documents accept RSA and P-256 signature keys and reject malformed sets",
          "[api][external_identity]") {
    auto rsa = oly::test::generate_rsa_key();
    auto ec = oly::test::generate_ec_p256_key();
    const auto rsa_jwk = oly::test::rsa_public_jwk(rsa.get(), "rsa-1");
    const auto ec_jwk = oly::test::ec_public_jwk(ec.get(), "ec-1");
    bj::object jwks;
    jwks["keys"] = bj::array{rsa_jwk, ec_jwk};
    auto parsed = oly::api::parse_external_jwks(bj::serialize(jwks));
    REQUIRE(parsed.has_value());
    // The parsed set cannot be smuggled past issuer validation: exactly one key
    // source is allowed, and a shared secret is 32..64 bytes.
    {
        ExternalIssuer both = issuer_fixture();
        both.jwks = *parsed;
        REQUIRE_FALSE(
            oly::api::validate_external_issuers(std::span<const ExternalIssuer>(&both, 1))
                .has_value());
        CHECK(oly::api::validate_external_issuers(std::span<const ExternalIssuer>(&both, 1))
                  .error().code == "external_issuer.key_material_invalid");
        ExternalIssuer neither;
        neither.issuer = "https://idp.example.test";
        neither.audience = "oly-engine";
        CHECK(oly::api::validate_external_issuers(std::span<const ExternalIssuer>(&neither, 1))
                  .error().code == "external_issuer.key_material_invalid");
    }

    const auto expect_bad = [](const std::string_view text, const char* code) {
        auto result = oly::api::parse_external_jwks(text);
        INFO(std::string{text});
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
    };
    expect_bad("", "external_jwks.corrupt");
    expect_bad("not json", "external_jwks.corrupt");
    expect_bad(R"({"keys":{}})", "external_jwks.corrupt");
    expect_bad(R"({"keys":[{"kty":"RSA","kid":7}]})", "external_jwks.corrupt");
    expect_bad(R"({"keys":[]})", "external_jwks.empty");
    expect_bad(R"({"keys":[{"kty":"oct","k":"AAAA"}]})", "external_jwks.unsupported_key");
    expect_bad(R"({"keys":[{"kty":"RSA","kid":"k1","n":"AQAB"}]})", "external_jwks.key_invalid");
    expect_bad(R"({"keys":[{"kty":"RSA","kid":"k1","n":"bad!","e":"AQAB"}]})",
               "external_jwks.key_invalid");

    // 1024-bit RSA is below the accepted strength floor.
    auto weak = oly::test::generate_rsa_key(1024);
    bj::object weak_doc;
    weak_doc["keys"] = bj::array{oly::test::rsa_public_jwk(weak.get(), "weak")};
    expect_bad(bj::serialize(weak_doc), "external_jwks.key_invalid");

    // EC coordinate pair outside the curve is rejected (all-zero point).
    const std::array<unsigned char, 32> zeros{};
    bj::object bad_ec = ec_jwk;
    bad_ec["x"] = oly::test::b64url(zeros.data(), zeros.size());
    bj::object bad_ec_doc;
    bad_ec_doc["keys"] = bj::array{bad_ec};
    expect_bad(bj::serialize(bad_ec_doc), "external_jwks.key_invalid");

    // Duplicate key ids are ambiguous.
    bj::object dup;
    dup["keys"] = bj::array{rsa_jwk, rsa_jwk};
    expect_bad(bj::serialize(dup), "external_jwks.duplicate_kid");

    // Non-signature keys are skipped while usable keys still parse.
    bj::object enc = rsa_jwk;
    enc["use"] = "enc";
    enc["kid"] = "enc-1";
    bj::object mixed;
    mixed["keys"] = bj::array{enc, ec_jwk};
    REQUIRE(oly::api::parse_external_jwks(bj::serialize(mixed)).has_value());
    bj::object only_enc;
    only_enc["keys"] = bj::array{enc};
    expect_bad(bj::serialize(only_enc), "external_jwks.empty");

    // key_ops without verify and unsupported alg are skipped as well.
    bj::object ops = rsa_jwk;
    ops["key_ops"] = bj::array{"encrypt"};
    bj::object only_ops;
    only_ops["keys"] = bj::array{ops};
    expect_bad(bj::serialize(only_ops), "external_jwks.empty");
    bj::object other_alg = rsa_jwk;
    other_alg["alg"] = "RS512";
    bj::object only_other;
    only_other["keys"] = bj::array{other_alg};
    expect_bad(bj::serialize(only_other), "external_jwks.empty");
}

TEST_CASE("RS256 and ES256 external assertions verify via JWKS without algorithm confusion",
          "[api][external_identity]") {
    const std::uint64_t now_ms = 1'700'000'000'000ull;
    auto rsa = oly::test::generate_rsa_key();
    auto ec = oly::test::generate_ec_p256_key();
    bj::object jwks;
    jwks["keys"] = bj::array{oly::test::rsa_public_jwk(rsa.get(), "rsa-1"),
                             oly::test::ec_public_jwk(ec.get(), "ec-1")};
    auto parsed = oly::api::parse_external_jwks(bj::serialize(jwks));
    REQUIRE(parsed.has_value());
    ExternalIssuer asym;
    asym.issuer = "https://idp.example.test";
    asym.audience = "oly-engine";
    asym.jwks = *parsed;
    const std::vector<ExternalIssuer> asymmetric_issuers{asym};
    REQUIRE(oly::api::validate_external_issuers(asymmetric_issuers).has_value());
    const auto secret = secret_bytes(32, 0x41);
    ExternalIssuer symmetric = issuer_fixture();
    const std::vector<ExternalIssuer> symmetric_issuers{symmetric};

    const auto header = [](const char* alg, const char* kid) {
        bj::object out{{"alg", alg}, {"typ", "JWT"}};
        if (kid != nullptr) out["kid"] = kid;
        return out;
    };
    const auto rsa_token = [&](const char* kid, const bj::object& claims) {
        return oly::test::make_jws(header("RS256", kid), claims, [&](std::string_view input) {
            return oly::test::rsa_sign(rsa.get(), input);
        });
    };
    const auto ec_token = [&](const char* kid, const bj::object& claims) {
        return oly::test::make_jws(header("ES256", kid), claims, [&](std::string_view input) {
            return oly::test::ec_sign(ec.get(), input);
        });
    };

    // kid selects the matching key; without kid each key of the algorithm is tried.
    auto verified_rsa = oly::api::verify_external_assertion(
        rsa_token("rsa-1", claims_fixture(now_ms)), asymmetric_issuers, now_ms);
    REQUIRE(verified_rsa.has_value());
    CHECK(verified_rsa->subject == "alice@example.test");
    auto verified_ec = oly::api::verify_external_assertion(
        ec_token("ec-1", claims_fixture(now_ms)), asymmetric_issuers, now_ms);
    REQUIRE(verified_ec.has_value());
    CHECK(verified_ec->subject == "alice@example.test");
    REQUIRE(oly::api::verify_external_assertion(rsa_token(nullptr, claims_fixture(now_ms)),
                                                asymmetric_issuers, now_ms)
                .has_value());
    REQUIRE(oly::api::verify_external_assertion(ec_token(nullptr, claims_fixture(now_ms)),
                                                asymmetric_issuers, now_ms)
                .has_value());

    const auto expect_fail = [&](const std::string& token, const char* code) {
        auto result = oly::api::verify_external_assertion(token, asymmetric_issuers, now_ms);
        INFO(code);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
    };
    expect_fail(rsa_token("missing", claims_fixture(now_ms)), "external_assertion.key_unknown");
    expect_fail(rsa_token("ec-1", claims_fixture(now_ms)), "external_assertion.key_unknown");
    {
        auto other = oly::test::generate_rsa_key();
        auto token = oly::test::make_jws(header("RS256", "rsa-1"), claims_fixture(now_ms),
                                         [&](std::string_view input) {
                                             return oly::test::rsa_sign(other.get(), input);
                                         });
        expect_fail(token, "external_assertion.signature_invalid");
    }
    {
        auto other = oly::test::generate_ec_p256_key();
        auto token = oly::test::make_jws(header("ES256", "ec-1"), claims_fixture(now_ms),
                                         [&](std::string_view input) {
                                             return oly::test::ec_sign(other.get(), input);
                                         });
        expect_fail(token, "external_assertion.signature_invalid");
    }
    {
        // Signature from a different payload over the same header/payload prefix.
        auto original = rsa_token("rsa-1", claims_fixture(now_ms));
        auto other_claims = claims_fixture(now_ms);
        other_claims["jti"] = "jti-other";
        auto other_token = rsa_token("rsa-1", other_claims);
        auto swapped = original.substr(0, original.rfind('.') + 1) +
                       other_token.substr(other_token.rfind('.') + 1);
        expect_fail(swapped, "external_assertion.signature_invalid");
    }
    {
        // ES256 signatures must be 64-byte P1363; truncation is rejected.
        auto token = oly::test::make_jws(header("ES256", "ec-1"), claims_fixture(now_ms),
                                         [&](std::string_view input) {
                                             auto sig = oly::test::ec_sign(ec.get(), input);
                                             sig.pop_back();
                                             return sig;
                                         });
        expect_fail(token, "external_assertion.signature_invalid");
    }
    {
        auto bad_kid = header("RS256", nullptr);
        bad_kid["kid"] = 7;
        auto token = oly::test::make_jws(bad_kid, claims_fixture(now_ms),
                                         [&](std::string_view input) {
                                             return oly::test::rsa_sign(rsa.get(), input);
                                         });
        expect_fail(token, "external_assertion.malformed");
    }
    {
        // Claims checks still run after a valid asymmetric signature.
        auto claims = claims_fixture(now_ms);
        claims["exp"] = now_ms / 1000;
        expect_fail(rsa_token("rsa-1", claims), "external_assertion.expired");
        claims = claims_fixture(now_ms);
        claims["aud"] = "someone-else";
        expect_fail(ec_token("ec-1", claims), "external_assertion.audience_mismatch");
    }

    // Algorithm confusion: an asymmetric issuer never accepts HS256, and a
    // shared-secret issuer never accepts RS256/ES256, regardless of key bytes.
    {
        auto token = sign_jwt(header_fixture(), claims_fixture(now_ms), secret);
        auto result = oly::api::verify_external_assertion(token, asymmetric_issuers, now_ms);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "external_assertion.algorithm_mismatch");
    }
    {
        auto token = rsa_token("rsa-1", claims_fixture(now_ms));
        auto result = oly::api::verify_external_assertion(token, symmetric_issuers, now_ms);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "external_assertion.algorithm_mismatch");
    }
    {
        auto header_obj = header("ES256", "ec-1");
        auto token = oly::test::make_jws(header_obj, claims_fixture(now_ms),
                                         [&](std::string_view input) {
                                             return oly::test::ec_sign(ec.get(), input);
                                         });
        auto result = oly::api::verify_external_assertion(token, symmetric_issuers, now_ms);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "external_assertion.algorithm_mismatch");
    }
}

TEST_CASE("issuer config v2 loads JWKS sources and the ring hot-reloads atomically",
          "[api][external_identity]") {
    TempDir dir;
    std::filesystem::create_directories(dir.path);
    const auto write_file = [&](const std::string& name, const std::string& body) {
        const auto file = dir.path / name;
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << body;
        out.close();
        return file;
    };
    const auto hs_secret = [](const std::uint8_t seed) {
        return secret_bytes(32, seed);
    };
    const std::string hex_a = oly::to_hex(hs_secret(0x41));
    const std::string hex_b = oly::to_hex(hs_secret(0x42));
    const std::string hex_c = oly::to_hex(hs_secret(0x43));

    auto rsa1 = oly::test::generate_rsa_key();
    auto rsa2 = oly::test::generate_rsa_key();
    auto ec1 = oly::test::generate_ec_p256_key();
    write_file("idp.jwks.json",
               bj::serialize(bj::object{
                   {"keys", bj::array{oly::test::rsa_public_jwk(rsa1.get(), "rsa-1")}}}));

    // v2 config with all three key sources: shared secret, JWKS file, inline JWKS.
    const auto write_config = [&](const std::string& hex, const std::string& padding) {
        bj::object doc;
        doc["version"] = 2;
        bj::array issuers;
        issuers.push_back(bj::object{{"issuer", "https://idp.example.test"},
                                     {"audience", "oly-engine"},
                                     {"secret_hex", hex}});
        issuers.push_back(bj::object{{"issuer", "https://rsa.example.test"},
                                     {"audience", "oly-engine"},
                                     {"jwks_file", "idp.jwks.json"}});
        bj::object inline_jwks{
            {"keys", bj::array{oly::test::ec_public_jwk(ec1.get(), "ec-1")}}};
        issuers.push_back(bj::object{{"issuer", "https://ec.example.test"},
                                     {"audience", "oly-engine"},
                                     {"jwks", inline_jwks}});
        doc["issuers"] = std::move(issuers);
        return write_file("issuers.json", bj::serialize(doc) + padding);
    };
    const auto config = write_config(hex_a, "");
    auto loaded = oly::api::load_external_issuer_file(config);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->size() == 3);
    CHECK((*loaded)[1].jwks != nullptr);
    CHECK((*loaded)[1].jwks_file == (dir.path / "idp.jwks.json").lexically_normal());
    CHECK((*loaded)[2].jwks != nullptr);
    CHECK((*loaded)[2].jwks_file.empty());

    // Strict v2 shape validation.
    const auto expect_config_bad = [&](const std::string_view body, const char* code) {
        const auto file = write_file("bad-" + oly::UlidFactory{}.next().str() + ".json",
                                     std::string{body});
        auto result = oly::api::load_external_issuer_file(file);
        INFO(std::string{body});
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
    };
    expect_config_bad(
        R"({"version":2,"issuers":[{"issuer":"https://idp","audience":"a"}]})",
        "external_issuer.file_corrupt");
    expect_config_bad(
        R"({"version":2,"issuers":[{"issuer":"https://idp","audience":"a","secret_hex":")" +
            hex_a + R"(","jwks":{"keys":[]}}]})",
        "external_issuer.file_corrupt");
    expect_config_bad(
        R"({"version":2,"issuers":[{"issuer":"https://idp","audience":"a","jwks":{"keys":[]}}]})",
        "external_jwks.empty");
    expect_config_bad(
        R"({"version":2,"issuers":[{"issuer":"https://idp","audience":"a","jwks_file":"missing.json"}]})",
        "external_jwks.unreadable");

    auto opened = oly::api::ExternalIssuerRing::open(config, std::chrono::milliseconds{0});
    REQUIRE(opened.has_value());
    const auto ring = *opened;
    CHECK(ring->issuer_count() == 3);
    const std::uint64_t now_ms = 1'700'000'000'000ull;
    const auto claims_for = [&](const char* issuer) {
        auto claims = claims_fixture(now_ms);
        claims["iss"] = issuer;
        return claims;
    };
    const auto header_for = [](const char* alg, const char* kid) {
        bj::object out{{"alg", alg}, {"typ", "JWT"}};
        if (kid != nullptr) out["kid"] = kid;
        return out;
    };
    const auto verify_with_ring = [&](const std::string& assertion) {
        auto snapshot = ring->current();
        return oly::api::verify_external_assertion(assertion, *snapshot, now_ms);
    };
    const auto hs_token = [&](const std::vector<std::byte>& secret) {
        return sign_jwt(header_fixture(), claims_fixture(now_ms), secret);
    };
    const auto rsa_token = [&](EVP_PKEY* key, const char* kid, const char* issuer) {
        return oly::test::make_jws(header_for("RS256", kid), claims_for(issuer),
                                   [&](std::string_view input) {
                                       return oly::test::rsa_sign(key, input);
                                   });
    };
    const auto ec_token = [&]() {
        return oly::test::make_jws(header_for("ES256", "ec-1"),
                                   claims_for("https://ec.example.test"),
                                   [&](std::string_view input) {
                                       return oly::test::ec_sign(ec1.get(), input);
                                   });
    };

    REQUIRE(verify_with_ring(hs_token(hs_secret(0x41))).has_value());
    REQUIRE(verify_with_ring(rsa_token(rsa1.get(), "rsa-1", "https://rsa.example.test"))
                .has_value());
    REQUIRE(verify_with_ring(ec_token()).has_value());
    CHECK(ring->reload_generation() == 0);

    // Rotate the shared secret; same-length content plus a length-changing pad so
    // the file-stamp check is deterministic across filesystems.
    write_config(hex_b, " ");
    REQUIRE(ring->current()->size() == 3);
    CHECK(ring->reload_generation() == 1);
    REQUIRE(verify_with_ring(hs_token(hs_secret(0x42))).has_value());
    {
        auto stale = verify_with_ring(hs_token(hs_secret(0x41)));
        REQUIRE_FALSE(stale.has_value());
        CHECK(stale.error().code == "external_assertion.signature_invalid");
    }

    // Corrupt intermediate state keeps the previous snapshot and counts failures.
    write_file("issuers.json", "{not-json");
    auto kept = ring->current();
    REQUIRE(kept->size() == 3);
    CHECK(ring->reload_generation() == 1);
    CHECK(ring->reload_failures() == 1);
    REQUIRE(verify_with_ring(hs_token(hs_secret(0x42))).has_value());
    auto forced = ring->reload();
    REQUIRE_FALSE(forced.has_value());
    CHECK(forced.error().code == "external_issuer.file_corrupt");
    // With a zero reload interval every `current()` call retries the broken file,
    // so the verify above already added one failed attempt before the forced reload.
    CHECK(ring->reload_failures() == 3);
    REQUIRE(verify_with_ring(hs_token(hs_secret(0x42))).has_value());

    // Repair with a third secret and pad once more.
    write_config(hex_c, "  ");
    REQUIRE(ring->current()->size() == 3);
    CHECK(ring->reload_generation() == 2);
    REQUIRE(verify_with_ring(hs_token(hs_secret(0x43))).has_value());
    {
        auto stale = verify_with_ring(hs_token(hs_secret(0x42)));
        REQUIRE_FALSE(stale.has_value());
        CHECK(stale.error().code == "external_assertion.signature_invalid");
    }

    // Rotate the referenced JWKS file (no config rewrite): watcher reloads it too.
    write_file("idp.jwks.json",
               bj::serialize(bj::object{{"keys", bj::array{
                                            oly::test::rsa_public_jwk(rsa2.get(), "rsa-2-rotated")}}}));
    REQUIRE(ring->current()->size() == 3);
    CHECK(ring->reload_generation() == 3);
    REQUIRE(verify_with_ring(rsa_token(rsa2.get(), "rsa-2-rotated", "https://rsa.example.test"))
                .has_value());
    {
        auto stale = verify_with_ring(rsa_token(rsa1.get(), "rsa-1", "https://rsa.example.test"));
        REQUIRE_FALSE(stale.has_value());
        CHECK(stale.error().code == "external_assertion.key_unknown");
    }

    // Corrupt JWKS file changes are also rejected while keeping the last good set.
    write_file("idp.jwks.json", "{\"keys\":[]}");
    auto still = ring->current();
    REQUIRE(still->size() == 3);
    CHECK(ring->reload_generation() == 3);
    // Four failed attempts accrued while the config file was corrupt (each zero-interval
    // `current()` retried); this rejected JWKS change is the fifth.
    CHECK(ring->reload_failures() == 5);
    REQUIRE(verify_with_ring(rsa_token(rsa2.get(), "rsa-2-rotated", "https://rsa.example.test"))
                .has_value());
}

namespace {

template <typename Predicate>
bool wait_for_predicate(Predicate&& predicate,
                        const std::chrono::milliseconds timeout = std::chrono::milliseconds{5000}) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    return predicate();
}

}  // namespace

TEST_CASE("OIDC discovery documents are validated strictly", "[api][external_identity]") {
    const std::string iss = "https://idp.example.test";
    const std::string required =
        R"("issuer":"https://idp.example.test","jwks_uri":"https://idp.example.test/jwks",)"
        R"("authorization_endpoint":"https://idp.example.test/auth",)"
        R"("token_endpoint":"https://idp.example.test/token",)"
        R"("response_types_supported":["code"])";
    auto doc = oly::api::parse_oidc_discovery(
        "{" + required +
            R"(,"grant_types_supported":["authorization_code"],)"
            R"("code_challenge_methods_supported":["S256"],)"
            R"("token_endpoint_auth_methods_supported":["client_secret_basic","client_secret_post"],)"
            R"("id_token_signing_alg_values_supported":["RS256","ES256"]})",
        iss);
    REQUIRE(doc.has_value());
    CHECK(doc->issuer == iss);
    CHECK(doc->jwks_uri == "https://idp.example.test/jwks");
    CHECK(doc->authorization_endpoint == "https://idp.example.test/auth");
    CHECK(doc->token_endpoint == "https://idp.example.test/token");
    REQUIRE(doc->token_auth_methods_declared);
    REQUIRE(doc->token_auth_methods.size() == 2);
    CHECK(doc->token_auth_methods[0] == "client_secret_basic");
    CHECK(doc->token_auth_methods[1] == "client_secret_post");

    // Minimal document: optional metadata omitted; loopback http endpoints are allowed.
    auto loopback = oly::api::parse_oidc_discovery(
        R"({"issuer":"https://idp.example.test","jwks_uri":"http://127.0.0.1:8080/jwks","authorization_endpoint":"http://127.0.0.1:8080/auth","token_endpoint":"http://127.0.0.1:8080/token","response_types_supported":["code"]})",
        iss);
    REQUIRE(loopback.has_value());
    CHECK_FALSE(loopback->token_auth_methods_declared);
    auto no_alg = oly::api::parse_oidc_discovery("{" + required + "}", iss);
    REQUIRE(no_alg.has_value());

    const auto expect_bad = [&](const std::string& body, const char* code) {
        auto result = oly::api::parse_oidc_discovery(body, iss);
        INFO(body);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
    };
    expect_bad(
        "{\"issuer\":\"https://other.example.test\",\"jwks_uri\":\"https://idp.example.test/jwks\","
        "\"authorization_endpoint\":\"https://idp.example.test/auth\","
        "\"token_endpoint\":\"https://idp.example.test/token\",\"response_types_supported\":[\"code\"]}",
        "external_oidc.issuer_mismatch");
    expect_bad(R"({"issuer":"https://idp.example.test"})", "external_oidc.corrupt");
    expect_bad(R"({"jwks_uri":"https://idp.example.test/jwks"})", "external_oidc.corrupt");
    expect_bad(
        R"({"issuer":"https://idp.example.test","jwks_uri":"http://idp.example.test/jwks","authorization_endpoint":"https://idp.example.test/auth","token_endpoint":"https://idp.example.test/token","response_types_supported":["code"]})",
        "external_oidc.jwks_uri_invalid");
    expect_bad(
        R"({"issuer":"https://idp.example.test","jwks_uri":"not-a-url","authorization_endpoint":"https://idp.example.test/auth","token_endpoint":"https://idp.example.test/token","response_types_supported":["code"]})",
        "external_oidc.jwks_uri_invalid");
    expect_bad(
        R"({"issuer":"https://idp.example.test","jwks_uri":"https://idp.example.test/jwks","authorization_endpoint":"http://idp.example.test/auth","token_endpoint":"https://idp.example.test/token","response_types_supported":["code"]})",
        "external_oidc.authorization_endpoint_invalid");
    expect_bad(
        R"({"issuer":"https://idp.example.test","jwks_uri":"https://idp.example.test/jwks","authorization_endpoint":"https://idp.example.test/auth#frag","token_endpoint":"https://idp.example.test/token","response_types_supported":["code"]})",
        "external_oidc.authorization_endpoint_invalid");
    expect_bad(
        R"({"issuer":"https://idp.example.test","jwks_uri":"https://idp.example.test/jwks","authorization_endpoint":"https://idp.example.test/auth","token_endpoint":"http://idp.example.test/token","response_types_supported":["code"]})",
        "external_oidc.token_endpoint_invalid");
    expect_bad(
        R"({"issuer":"https://idp.example.test","jwks_uri":"https://idp.example.test/jwks","authorization_endpoint":"https://idp.example.test/auth","token_endpoint":"https://idp.example.test/token"})",
        "external_oidc.corrupt");
    expect_bad(
        R"({"issuer":"https://idp.example.test","jwks_uri":"https://idp.example.test/jwks","authorization_endpoint":"https://idp.example.test/auth","token_endpoint":"https://idp.example.test/token","response_types_supported":["id_token"]})",
        "external_oidc.unsupported_response_type");
    expect_bad(
        "{" + required + R"(,"grant_types_supported":["client_credentials"]})",
        "external_oidc.unsupported_grant");
    expect_bad(
        "{" + required + R"(,"code_challenge_methods_supported":["plain"]})",
        "external_oidc.unsupported_pkce");
    expect_bad(
        "{" + required +
            R"(,"id_token_signing_alg_values_supported":["HS256","PS256"]})",
        "external_oidc.unsupported_alg");
    expect_bad(
        "{" + required +
            R"(,"id_token_signing_alg_values_supported":"RS256"})",
        "external_oidc.corrupt");
    expect_bad("{" + required + R"(,"id_token_signing_alg_values_supported":[1]})",
               "external_oidc.corrupt");
    expect_bad("{" + required + R"(,"token_endpoint_auth_methods_supported":"none"})",
               "external_oidc.corrupt");
    expect_bad("{" + required + R"(,"response_types_supported":"code"})",
               "external_oidc.corrupt");
    expect_bad("not json", "external_oidc.corrupt");
    expect_bad("[]", "external_oidc.corrupt");
    std::string oversized = "{" + required + "}";
    oversized.append(oly::api::kMaxOidcDiscoveryBytes, ' ');
    expect_bad(oversized, "external_oidc.corrupt");
}

TEST_CASE("OIDC issuer ring resolves discovery, refreshes rotated keys and keeps last good keys",
          "[api][external_identity]") {
    TempDir dir;
    std::filesystem::create_directories(dir.path);
    auto rsa1 = oly::test::generate_rsa_key();
    auto rsa2 = oly::test::generate_rsa_key();
    auto rsa3 = oly::test::generate_rsa_key();
    const auto jwks_for = [](EVP_PKEY* key, const std::string& kid) {
        return bj::serialize(
            bj::object{{"keys", bj::array{oly::test::rsa_public_jwk(key, kid)}}});
    };
    struct StubState {
        std::mutex mu;
        std::string jwks;
        int jwks_status = 200;
        std::string discovery_issuer = "https://idp.example.test";
        std::uint64_t discovery_hits = 0;
        std::uint64_t jwks_hits = 0;
    } stub;
    stub.jwks = jwks_for(rsa1.get(), "rsa-1");
    std::string stub_base;
    oly::test::HttpTestServer server([&](const std::string_view method,
                                         const std::string_view target) {
        oly::test::HttpTestReply reply;
        std::lock_guard lock(stub.mu);
        if (method != "GET") {
            reply.status = 405;
            reply.body = "{}";
            return reply;
        }
        if (target == "/.well-known/openid-configuration") {
            ++stub.discovery_hits;
            reply.body = bj::serialize(bj::object{
                {"issuer", stub.discovery_issuer},
                {"jwks_uri", stub_base + "/jwks"},
                {"authorization_endpoint", stub_base + "/authorize"},
                {"token_endpoint", stub_base + "/token"},
                {"response_types_supported", bj::array{"code"}},
                {"code_challenge_methods_supported", bj::array{"S256"}},
                {"id_token_signing_alg_values_supported", bj::array{"RS256", "ES256"}}});
            return reply;
        }
        if (target == "/jwks") {
            ++stub.jwks_hits;
            reply.status = static_cast<unsigned>(stub.jwks_status);
            reply.body = stub.jwks;
            return reply;
        }
        reply.status = 404;
        reply.body = "{}";
        return reply;
    });
    REQUIRE(server.error().empty());
    stub_base = server.base_url();
    REQUIRE(server.start());

    const auto write_file = [&](const std::string& name, const std::string& body) {
        const auto file = dir.path / name;
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << body;
        out.close();
        return file;
    };
    const std::string discovery_url = stub_base + "/.well-known/openid-configuration";
    const auto config = write_file(
        "issuers.json",
        bj::serialize(bj::object{
            {"version", 3},
            {"issuers", bj::array{bj::object{{"issuer", "https://idp.example.test"},
                                             {"audience", "oly-engine"},
                                             {"oidc_discovery_url", discovery_url}}}}}));
    auto loaded = oly::api::load_external_issuer_file(config);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->size() == 1);
    CHECK((*loaded)[0].oidc_discovery_url == discovery_url);
    CHECK((*loaded)[0].jwks == nullptr);
    CHECK(oly::api::validate_external_issuers(*loaded).error().code ==
          "external_issuer.key_material_invalid");

    const auto expect_config_bad = [&](const std::string_view body, const char* code) {
        const auto file = write_file("bad-" + oly::UlidFactory{}.next().str() + ".json",
                                     std::string{body});
        auto result = oly::api::load_external_issuer_file(file);
        INFO(std::string{body});
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
    };
    expect_config_bad(R"({"version":5,"issuers":[]})", "external_issuer.file_corrupt");
    expect_config_bad(
        R"({"version":2,"issuers":[{"issuer":"https://idp","audience":"a","oidc_discovery_url":"https://idp/.well-known/openid-configuration"}]})",
        "external_issuer.file_corrupt");
    expect_config_bad(
        R"({"version":3,"issuers":[{"issuer":"https://idp","audience":"a","oidc_discovery_url":"http://example.com/.well-known/openid-configuration"}]})",
        "external_issuer.oidc_discovery_url_invalid");
    expect_config_bad(
        R"({"version":3,"issuers":[{"issuer":"https://idp","audience":"a","oidc_discovery_url":"not a url"}]})",
        "external_issuer.oidc_discovery_url_invalid");
    expect_config_bad(
        R"({"version":3,"issuers":[{"issuer":"https://idp","audience":"a","oidc_discovery_url":5}]})",
        "external_issuer.file_corrupt");
    expect_config_bad(
        R"({"version":3,"issuers":[{"issuer":"https://idp","audience":"a","oidc_discovery_url":"https://idp/d","jwks":{"keys":[]}}]})",
        "external_issuer.file_corrupt");

    oly::api::ExternalIssuerRingOptions options;
    options.min_reload_interval = std::chrono::milliseconds{0};
    options.oidc_refresh_interval = std::chrono::milliseconds{60000};
    options.oidc_retry_interval = std::chrono::milliseconds{20};
    options.oidc_http_timeout = std::chrono::milliseconds{1000};
    auto opened = oly::api::ExternalIssuerRing::open(config, options);
    REQUIRE(opened.has_value());
    auto ring = *opened;
    CHECK(ring->issuer_count() == 1);
    CHECK(ring->reload_generation() == 0);
    CHECK(ring->oidc_refresh_successes() == 0);
    CHECK(ring->oidc_refresh_failures() == 0);
    {
        std::lock_guard lock(stub.mu);
        CHECK(stub.discovery_hits == 1);
        CHECK(stub.jwks_hits == 1);
    }

    const std::uint64_t now_ms = 1'700'000'000'000ull;
    const auto claims = [&] {
        auto out = claims_fixture(now_ms);
        out["iss"] = "https://idp.example.test";
        return out;
    };
    const auto token_for = [&](EVP_PKEY* key, const char* kid) {
        return oly::test::make_jws(
            bj::object{{"alg", "RS256"}, {"typ", "JWT"}, {"kid", kid}}, claims(),
            [&](const std::string_view input) { return oly::test::rsa_sign(key, input); });
    };
    const auto verify = [&](const std::string& assertion) {
        const auto snapshot = ring->current();
        return oly::api::verify_external_assertion(assertion, *snapshot, now_ms);
    };

    REQUIRE(verify(token_for(rsa1.get(), "rsa-1")).has_value());
    {
        auto missing = verify(token_for(rsa2.get(), "rsa-2"));
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == "external_assertion.key_unknown");
    }

    // Rotate the JWKS on the stub, then nudge the ring like a failed verification would.
    {
        std::lock_guard lock(stub.mu);
        stub.jwks = jwks_for(rsa2.get(), "rsa-2");
    }
    ring->request_refresh();
    REQUIRE(wait_for_predicate([&] { return ring->oidc_refresh_successes() >= 1; }));
    CHECK(ring->reload_generation() == 1);
    REQUIRE(verify(token_for(rsa2.get(), "rsa-2")).has_value());
    {
        auto old = verify(token_for(rsa1.get(), "rsa-1"));
        REQUIRE_FALSE(old.has_value());
        CHECK(old.error().code == "external_assertion.key_unknown");
    }

    // A failed refresh keeps the last good key set and counts the failure.
    {
        std::lock_guard lock(stub.mu);
        stub.jwks_status = 503;
    }
    ring->request_refresh();
    REQUIRE(wait_for_predicate([&] { return ring->oidc_refresh_failures() >= 1; }));
    CHECK(ring->issuer_count() == 1);
    CHECK(ring->reload_generation() == 1);
    REQUIRE(verify(token_for(rsa2.get(), "rsa-2")).has_value());

    // Explicit reload fails synchronously but preserves the snapshot.
    auto failed_reload = ring->reload();
    REQUIRE_FALSE(failed_reload.has_value());
    CHECK(failed_reload.error().code == "external_oidc.jwks_http_status");
    REQUIRE(verify(token_for(rsa2.get(), "rsa-2")).has_value());

    // Explicit reload recovers and rotates to a third key.
    {
        std::lock_guard lock(stub.mu);
        stub.jwks_status = 200;
        stub.jwks = jwks_for(rsa3.get(), "rsa-3");
    }
    const auto successes_before = ring->oidc_refresh_successes();
    auto reloaded = ring->reload();
    REQUIRE(reloaded.has_value());
    CHECK(ring->reload_generation() == 2);
    CHECK(ring->oidc_refresh_successes() == successes_before + 1);
    REQUIRE(verify(token_for(rsa3.get(), "rsa-3")).has_value());
    {
        auto old = verify(token_for(rsa2.get(), "rsa-2"));
        REQUIRE_FALSE(old.has_value());
        CHECK(old.error().code == "external_assertion.key_unknown");
    }

    // Discovery issuer mismatch fails closed at startup.
    {
        std::lock_guard lock(stub.mu);
        stub.discovery_issuer = "https://evil.example.test";
    }
    auto mismatch = oly::api::ExternalIssuerRing::open(config, options);
    REQUIRE_FALSE(mismatch.has_value());
    CHECK(mismatch.error().code == "external_oidc.issuer_mismatch");

    ring.reset();
}
