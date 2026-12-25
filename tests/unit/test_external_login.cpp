#include <oly/api/external_identity.hpp>
#include <oly/api/external_login.hpp>
#include <oly/api/oidc_discovery.hpp>

#include "support/external_jwt.hpp"
#include "support/http_test_server.hpp"
#include <oly/core/bytes.hpp>
#include <oly/core/hash.hpp>
#include <oly/core/ulid.hpp>

#include <catch2/catch_test_macros.hpp>

#include <boost/json.hpp>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace bj = boost::json;
using oly::api::ExternalIssuer;
using oly::api::ExternalJwks;
using oly::api::ExternalLoginLedger;
using oly::api::OidcClientAuthMethod;
using oly::test::PkeyPtr;

constexpr std::uint64_t kNowMs = 1'700'000'000'000ull;
constexpr const char* kIssuer = "https://idp.example.test";
constexpr const char* kClientId = "oly-web";
constexpr const char* kRedirect = "https://app.example.test/auth/callback";

std::vector<std::byte> secret_bytes(const std::size_t n, const std::uint8_t seed) {
    std::vector<std::byte> out(n);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = std::byte{static_cast<std::uint8_t>(seed + i * 7)};
    }
    return out;
}

std::string pct_encode(const std::string_view text) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                                c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0f]);
        }
    }
    return out;
}

std::string standard_b64(const std::string_view text) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    std::size_t i = 0;
    while (i + 3 <= text.size()) {
        const auto n = (static_cast<std::uint32_t>(static_cast<unsigned char>(text[i])) << 16) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(text[i + 1])) << 8) |
                       static_cast<std::uint32_t>(static_cast<unsigned char>(text[i + 2]));
        out.push_back(kAlphabet[(n >> 18) & 0x3f]);
        out.push_back(kAlphabet[(n >> 12) & 0x3f]);
        out.push_back(kAlphabet[(n >> 6) & 0x3f]);
        out.push_back(kAlphabet[n & 0x3f]);
        i += 3;
    }
    if (i + 1 == text.size()) {
        const auto n = static_cast<std::uint32_t>(static_cast<unsigned char>(text[i])) << 16;
        out.push_back(kAlphabet[(n >> 18) & 0x3f]);
        out.push_back(kAlphabet[(n >> 12) & 0x3f]);
        out.push_back('=');
        out.push_back('=');
    } else if (i + 2 == text.size()) {
        const auto n = (static_cast<std::uint32_t>(static_cast<unsigned char>(text[i])) << 16) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(text[i + 1])) << 8);
        out.push_back(kAlphabet[(n >> 18) & 0x3f]);
        out.push_back(kAlphabet[(n >> 12) & 0x3f]);
        out.push_back(kAlphabet[(n >> 6) & 0x3f]);
        out.push_back('=');
    }
    return out;
}

std::string pct_decode(const std::string_view text) {
    std::string out;
    const auto hex = [](const char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            const int hi = hex(text[i + 1]);
            const int lo = hex(text[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(text[i]);
    }
    return out;
}

std::map<std::string, std::string> parse_pairs(const std::string_view text) {
    std::map<std::string, std::string> out;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const auto amp = text.find('&', pos);
        const auto part = text.substr(
            pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
        if (!part.empty()) {
            const auto eq = part.find('=');
            const auto key = pct_decode(part.substr(0, eq));
            const auto value = eq == std::string_view::npos
                                   ? std::string{}
                                   : pct_decode(part.substr(eq + 1));
            out[key] = value;
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    return out;
}

std::map<std::string, std::string> query_of(const std::string& url) {
    const auto q = url.find('?');
    if (q == std::string::npos) return {};
    const auto fragment = url.find('#', q);
    return parse_pairs(std::string_view{url}.substr(
        q + 1, fragment == std::string::npos ? std::string::npos : fragment - q - 1));
}

struct TempDir {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
                                 ("oly-external-login-" + oly::UlidFactory{}.next().str());
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string write_text(const TempDir& dir, const std::string& name, const std::string& text) {
    std::filesystem::create_directories(dir.path);
    const auto file = dir.path / name;
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    return file.string();
}

bj::object id_claims(const std::uint64_t now_ms, const std::string& nonce,
                     const std::string& client_id = kClientId, const std::string& sub = "alice") {
    const auto now_s = static_cast<std::int64_t>(now_ms / 1000);
    return bj::object{{"iss", kIssuer},
                      {"sub", sub},
                      {"aud", client_id},
                      {"iat", now_s},
                      {"exp", now_s + 300},
                      {"nonce", nonce}};
}

std::string make_id_token(EVP_PKEY* key, const std::string& alg, const std::string& kid,
                          const bj::object& claims, const std::string& typ = "JWT",
                          const std::string& extra_header = {}) {
    bj::object header{{"alg", alg}};
    if (!typ.empty()) header["typ"] = typ;
    if (!kid.empty()) header["kid"] = kid;
    if (extra_header == "crit") header["crit"] = bj::array{"x"};
    const bool ec = alg == "ES256";
    return oly::test::make_jws(header, claims, [&](const std::string_view input) {
        if (ec) return oly::test::ec_sign(key, input);
        if (alg == "RS256") return oly::test::rsa_sign(key, input);
        return std::vector<unsigned char>{0x00, 0x01, 0x02};  // unsupported alg fixture
    });
}

std::shared_ptr<const ExternalJwks> two_key_jwks(EVP_PKEY* rsa, EVP_PKEY* ec) {
    const auto text = bj::serialize(bj::object{
        {"keys", bj::array{oly::test::rsa_public_jwk(rsa, "rsa-1"),
                           oly::test::ec_public_jwk(ec, "ec-1")}}});
    auto jwks = oly::api::parse_external_jwks(text);
    REQUIRE(jwks.has_value());
    return *jwks;
}

ExternalIssuer client_issuer(
    std::shared_ptr<const ExternalJwks> jwks,
    const OidcClientAuthMethod method = OidcClientAuthMethod::client_secret_basic,
    const std::string& base = "http://127.0.0.1:1") {
    ExternalIssuer issuer;
    issuer.issuer = kIssuer;
    issuer.audience = "oly-engine";
    issuer.jwks = std::move(jwks);
    issuer.oidc_discovery_url = "https://idp.example.test/.well-known/openid-configuration";
    issuer.authorization_endpoint = base + "/authorize";
    issuer.token_endpoint = base + "/token";
    oly::api::ExternalOidcClient client;
    client.client_id = kClientId;
    client.redirect_uri = kRedirect;
    client.auth_method = method;
    if (method != OidcClientAuthMethod::none) {
        client.client_secret = secret_bytes(24, 0x31);
    }
    issuer.oidc_client = std::move(client);
    return issuer;
}

}  // namespace

TEST_CASE("OIDC PKCE S256 challenge matches RFC 7636 vector", "[api][external_login]") {
    CHECK(oly::api::oidc_pkce_s256_challenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") ==
          "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
}

TEST_CASE("OIDC client configuration version 4 is parsed strictly", "[api][external_login]") {
    TempDir dir;
    const std::string good_basic = bj::serialize(bj::object{
        {"version", 4},
        {"issuers", bj::array{bj::object{
                        {"issuer", kIssuer},
                        {"audience", "oly-engine"},
                        {"oidc_discovery_url",
                         "https://idp.example.test/.well-known/openid-configuration"},
                        {"oidc_client",
                         bj::object{{"client_id", kClientId},
                                    {"auth_method", "client_secret_basic"},
                                    {"client_secret_hex", oly::to_hex(secret_bytes(24, 0x31))},
                                    {"redirect_uri", kRedirect}}}}}}});
    auto loaded = oly::api::load_external_issuer_file(write_text(dir, "v4-basic.json", good_basic));
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->size() == 1);
    const auto& issuer = (*loaded)[0];
    REQUIRE(issuer.oidc_client.has_value());
    CHECK(issuer.oidc_client->client_id == kClientId);
    CHECK(issuer.oidc_client->redirect_uri == kRedirect);
    CHECK(issuer.oidc_client->auth_method == OidcClientAuthMethod::client_secret_basic);
    CHECK(issuer.oidc_client->client_secret == secret_bytes(24, 0x31));
    CHECK(oly::api::oidc_client_auth_method_name(OidcClientAuthMethod::client_secret_post) ==
          std::string{"client_secret_post"});
    CHECK(oly::api::oidc_client_auth_method_name(OidcClientAuthMethod::none) == std::string{"none"});
    // Config load permits unresolved discovery; runtime validation demands resolved JWKS.
    auto runtime = oly::api::validate_external_issuers(*loaded);
    REQUIRE_FALSE(runtime.has_value());
    CHECK(runtime.error().code == "external_issuer.key_material_invalid");

    const auto v4_variant = [&](const std::string& method, const std::string& secret_field) {
        return bj::serialize(bj::object{
            {"version", 4},
            {"issuers", bj::array{bj::object{
                            {"issuer", kIssuer},
                            {"audience", "oly-engine"},
                            {"oidc_discovery_url",
                             "https://idp.example.test/.well-known/openid-configuration"},
                            {"oidc_client",
                             bj::object{{"client_id", "client-2"},
                                        {"auth_method", method},
                                        {"redirect_uri", "http://127.0.0.1:8080/callback"},
                                        {"client_secret_hex", secret_field}}}}}}});
    };
    auto post = oly::api::load_external_issuer_file(write_text(
        dir, "v4-post.json",
        v4_variant("client_secret_post", oly::to_hex(secret_bytes(16, 0x11)))));
    REQUIRE(post.has_value());
    CHECK((*post)[0].oidc_client->auth_method == OidcClientAuthMethod::client_secret_post);
    const auto none_json = bj::serialize(bj::object{
        {"version", 4},
        {"issuers", bj::array{bj::object{
                        {"issuer", kIssuer},
                        {"audience", "oly-engine"},
                        {"oidc_discovery_url",
                         "https://idp.example.test/.well-known/openid-configuration"},
                        {"oidc_client",
                         bj::object{{"client_id", "public-spa"},
                                    {"auth_method", "none"},
                                    {"redirect_uri", "http://127.0.0.1:8080/callback"}}}}}}});
    auto pub = oly::api::load_external_issuer_file(write_text(dir, "v4-none.json", none_json));
    REQUIRE(pub.has_value());
    CHECK((*pub)[0].oidc_client->auth_method == OidcClientAuthMethod::none);
    CHECK((*pub)[0].oidc_client->client_secret.empty());
    // Version 4 without oidc_client remains a plain discovery configuration.
    const auto v4_plain = bj::serialize(bj::object{
        {"version", 4},
        {"issuers", bj::array{bj::object{
                        {"issuer", kIssuer},
                        {"audience", "oly-engine"},
                        {"oidc_discovery_url",
                         "https://idp.example.test/.well-known/openid-configuration"}}}}});
    auto plain = oly::api::load_external_issuer_file(write_text(dir, "v4-plain.json", v4_plain));
    REQUIRE(plain.has_value());
    CHECK_FALSE((*plain)[0].oidc_client.has_value());

    const auto expect_config_bad = [&](const std::string& body, const char* code) {
        const auto file =
            write_text(dir, "bad-" + oly::UlidFactory{}.next().str() + ".json", body);
        auto result = oly::api::load_external_issuer_file(file);
        INFO(body);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
    };
    const std::string secret_hex = oly::to_hex(secret_bytes(24, 0x31));
    const auto entry_with_client = [&](const std::string& client_json,
                                       const std::string& source = "oidc") {
        const std::string source_field =
            source == "oidc"
                ? R"("oidc_discovery_url":"https://idp.example.test/.well-known/openid-configuration",)"
                : R"("secret_hex":")" + secret_hex + R"(",)";
        return std::string{R"({"version":4,"issuers":[{"issuer":")"} + kIssuer +
               R"(","audience":"oly-engine",)" + source_field + R"("oidc_client":)" +
               client_json + "}]}";
    };
    // Version gating and discovery requirement.
    expect_config_bad(
        R"({"version":3,"issuers":[{"issuer":"https://idp.example.test","audience":"oly-engine","oidc_discovery_url":"https://idp.example.test/.well-known/openid-configuration","oidc_client":{"client_id":"x","auth_method":"none","redirect_uri":"http://127.0.0.1:8/cb"}}]})",
        "external_issuer.file_corrupt");
    expect_config_bad(
        entry_with_client(
            R"({"client_id":"x","auth_method":"none","redirect_uri":"http://127.0.0.1:8/cb"})",
            "secret"),
        "external_issuer.file_corrupt");
    expect_config_bad(entry_with_client("[]"), "external_issuer.oidc_client_invalid");
    expect_config_bad(
        entry_with_client(R"({"auth_method":"none","redirect_uri":"http://127.0.0.1:8/cb"})"),
        "external_issuer.oidc_client_invalid");
    expect_config_bad(
        entry_with_client(
            R"({"client_id":"x","auth_method":"none","redirect_uri":"http://127.0.0.1:8/cb","extra":1})"),
        "external_issuer.oidc_client_invalid");
    expect_config_bad(
        entry_with_client(
            R"({"client_id":"x","auth_method":"private_key_jwt","redirect_uri":"http://127.0.0.1:8/cb"})"),
        "external_issuer.client_auth_method_invalid");
    expect_config_bad(
        entry_with_client(
            R"({"client_id":"x","auth_method":"none","redirect_uri":"http://127.0.0.1:8/cb","client_secret_hex":"00112233"})"),
        "external_issuer.client_secret_invalid");
    expect_config_bad(
        entry_with_client(
            R"({"client_id":"x","auth_method":"client_secret_basic","redirect_uri":"http://127.0.0.1:8/cb"})"),
        "external_issuer.client_secret_invalid");
    expect_config_bad(
        entry_with_client(
            R"({"client_id":"x","auth_method":"client_secret_post","redirect_uri":"http://127.0.0.1:8/cb","client_secret_hex":"zz"})"),
        "external_issuer.client_secret_invalid");
    expect_config_bad(
        entry_with_client(
            std::string{
                R"({"client_id":"x","auth_method":"client_secret_basic","redirect_uri":"http://127.0.0.1:8/cb","client_secret_hex":")"} +
            oly::to_hex(secret_bytes(15, 0x31)) + "\"}"),
        "external_issuer.client_secret_invalid");
    expect_config_bad(
        entry_with_client(
            std::string{
                R"({"client_id":"x","auth_method":"client_secret_basic","redirect_uri":"http://127.0.0.1:8/cb","client_secret_hex":")"} +
            oly::to_hex(secret_bytes(129, 0x31)) + "\"}"),
        "external_issuer.client_secret_invalid");
    expect_config_bad(
        entry_with_client(
            R"({"client_id":"has space","auth_method":"none","redirect_uri":"http://127.0.0.1:8/cb"})"),
        "external_issuer.client_id_invalid");
    expect_config_bad(
        entry_with_client(std::string{R"({"client_id":")"} + std::string(257, 'c') +
                          R"(","auth_method":"none","redirect_uri":"http://127.0.0.1:8/cb"})"),
        "external_issuer.client_id_invalid");
    for (const char* bad_redirect :
         {"http://idp.example.test/callback", "https://app.example.test/cb#frag", "/relative/cb", "",
          "https://user:pw@app.example.test/cb"}) {
        expect_config_bad(
            entry_with_client(
                std::string{
                    R"({"client_id":"x","auth_method":"none","redirect_uri":")"} +
                bad_redirect + R"("})"),
            "external_issuer.redirect_uri_invalid");
    }

    // Runtime validation requires discovery-resolved authorization/token endpoints.
    auto rsa = oly::test::generate_rsa_key();
    auto ec = oly::test::generate_ec_p256_key();
    ExternalIssuer unresolved = client_issuer(two_key_jwks(rsa.get(), ec.get()));
    unresolved.authorization_endpoint.clear();
    unresolved.token_endpoint.clear();
    auto checked =
        oly::api::validate_external_issuers(std::span<const ExternalIssuer>(&unresolved, 1));
    REQUIRE_FALSE(checked.has_value());
    CHECK(checked.error().code == "external_issuer.oidc_endpoints_unavailable");
    unresolved.authorization_endpoint = "https://idp.example.test/authorize";
    unresolved.token_endpoint = "https://idp.example.test/token";
    CHECK(oly::api::validate_external_issuers(std::span<const ExternalIssuer>(&unresolved, 1))
              .has_value());
}

TEST_CASE("OIDC discovery enforces the configured token endpoint auth method",
          "[api][external_login]") {
    std::mutex mu;
    std::string auth_methods_json = R"(["client_secret_basic"])";
    bool declare_methods = true;
    std::string base;
    std::string jwks_text;
    oly::test::HttpTestServer stub(oly::test::HttpTestServer::FullHandler(
        [&](const oly::test::HttpTestRequest& req) {
            oly::test::HttpTestReply reply;
            std::lock_guard lock(mu);
            if (req.method != "GET") {
                reply.status = 405;
                return reply;
            }
            if (req.target == "/discovery") {
                std::string doc = R"({"issuer":"https://idp.example.test",)"
                                  R"("jwks_uri":")" +
                                  base + R"(/jwks",)"
                                  R"("authorization_endpoint":")" +
                                  base + R"(/authorize",)"
                                  R"("token_endpoint":")" +
                                  base + R"(/token",)"
                                  R"("response_types_supported":["code"],)"
                                  R"("code_challenge_methods_supported":["S256"])";
                if (declare_methods) {
                    doc += R"(,"token_endpoint_auth_methods_supported":)" + auth_methods_json;
                }
                doc += "}";
                reply.body = std::move(doc);
                return reply;
            }
            if (req.target == "/jwks") {
                reply.body = jwks_text;
                return reply;
            }
            reply.status = 404;
            reply.body = "{}";
            return reply;
        }));
    REQUIRE(stub.error().empty());
    base = stub.base_url();

    auto rsa = oly::test::generate_rsa_key();
    auto ec = oly::test::generate_ec_p256_key();
    jwks_text = bj::serialize(bj::object{
        {"keys", bj::array{oly::test::rsa_public_jwk(rsa.get(), "rsa-1"),
                           oly::test::ec_public_jwk(ec.get(), "ec-1")}}});
    REQUIRE(stub.start());

    const auto issuer_with = [&](const OidcClientAuthMethod method) {
        ExternalIssuer issuer;
        issuer.issuer = kIssuer;
        issuer.audience = "oly-engine";
        issuer.oidc_discovery_url = base + "/discovery";
        oly::api::ExternalOidcClient client;
        client.client_id = kClientId;
        client.redirect_uri = kRedirect;
        client.auth_method = method;
        if (method != OidcClientAuthMethod::none) client.client_secret = secret_bytes(24, 0x31);
        issuer.oidc_client = std::move(client);
        return issuer;
    };
    oly::net::OutboundHttpGetOptions http;
    http.timeout = std::chrono::milliseconds{1500};

    // Declared list permits each listed method; unlisted none (public) is rejected.
    {
        std::lock_guard lock(mu);
        auth_methods_json = R"(["client_secret_basic","client_secret_post"])";
        declare_methods = true;
    }
    auto basic =
        oly::api::fetch_oidc_discovery(issuer_with(OidcClientAuthMethod::client_secret_basic), http);
    REQUIRE(basic.has_value());
    CHECK(basic->document.token_endpoint == base + "/token");
    CHECK(basic->document.authorization_endpoint == base + "/authorize");
    CHECK(basic->document.token_auth_methods_declared);
    REQUIRE(oly::api::fetch_oidc_discovery(
                issuer_with(OidcClientAuthMethod::client_secret_post), http)
                .has_value());
    auto unsupported =
        oly::api::fetch_oidc_discovery(issuer_with(OidcClientAuthMethod::none), http);
    REQUIRE_FALSE(unsupported.has_value());
    CHECK(unsupported.error().code == "external_oidc.auth_method_unsupported");

    // OIDC Discovery default when the metadata is absent: only client_secret_basic.
    {
        std::lock_guard lock(mu);
        declare_methods = false;
    }
    CHECK(oly::api::fetch_oidc_discovery(issuer_with(OidcClientAuthMethod::client_secret_basic),
                                         http)
              .has_value());
    auto post_default =
        oly::api::fetch_oidc_discovery(issuer_with(OidcClientAuthMethod::client_secret_post), http);
    REQUIRE_FALSE(post_default.has_value());
    CHECK(post_default.error().code == "external_oidc.auth_method_unsupported");
}

TEST_CASE("OIDC login ledger issues PKCE authorize URLs with single-use state",
          "[api][external_login]") {
    auto rsa = oly::test::generate_rsa_key();
    auto ec = oly::test::generate_ec_p256_key();
    auto jwks = two_key_jwks(rsa.get(), ec.get());
    auto issuer = client_issuer(jwks);
    issuer.authorization_endpoint = "https://idp.example.test/authorize?prompt=login";
    issuer.oidc_client->client_id = "oly-web/inst:1";  // requires percent-encoding
    issuer.oidc_client->redirect_uri = "https://app.example.test/cb?x=1&y=2";

    ExternalLoginLedger ledger(2);
    auto started = ledger.begin(issuer, kNowMs);
    REQUIRE(started.has_value());
    CHECK(started->issuer == kIssuer);
    CHECK(started->expires_at_ms == kNowMs + oly::api::kExternalLoginTtlMs);
    CHECK(started->state.size() == 43);
    for (const char c : started->state) {
        CHECK((std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '-' || c == '_'));
    }
    CHECK(started->authorization_url.starts_with("https://idp.example.test/authorize?"));
    CHECK(started->authorization_url.find("prompt=login&response_type=code&") !=
          std::string::npos);
    const auto query = query_of(started->authorization_url);
    CHECK(query.at("response_type") == "code");
    CHECK(query.at("client_id") == "oly-web/inst:1");
    CHECK(query.at("redirect_uri") == "https://app.example.test/cb?x=1&y=2");
    CHECK(query.at("scope") == "openid");
    CHECK(query.at("state") == started->state);
    CHECK(query.at("code_challenge_method") == "S256");
    CHECK(query.at("nonce").size() == 43);
    CHECK(query.at("code_challenge").size() == 43);
    CHECK(ledger.size() == 1);

    auto pending = ledger.consume(started->state, kNowMs + 10);
    REQUIRE(pending.has_value());
    CHECK(pending->issuer == kIssuer);
    CHECK(pending->nonce == query.at("nonce"));
    CHECK(oly::api::oidc_pkce_s256_challenge(pending->code_verifier) ==
          query.at("code_challenge"));
    CHECK(ledger.size() == 0);

    // Single use: replaying the same state never yields the pending request again.
    auto replay = ledger.consume(started->state, kNowMs + 11);
    REQUIRE_FALSE(replay.has_value());
    CHECK(replay.error().code == "external_oidc.state_invalid");
    auto garbage = ledger.consume("not-a-state", kNowMs + 12);
    REQUIRE_FALSE(garbage.has_value());
    CHECK(garbage.error().code == "external_oidc.state_invalid");

    // TTL expiry and pruning; capacity only rejects while unexpired entries remain.
    auto first = ledger.begin(issuer, kNowMs);
    REQUIRE(first.has_value());
    auto second = ledger.begin(issuer, kNowMs);
    REQUIRE(second.has_value());
    auto full = ledger.begin(issuer, kNowMs);
    REQUIRE_FALSE(full.has_value());
    CHECK(full.error().code == "external_oidc.state_capacity");
    CHECK(ledger.size() == 2);
    const auto expired_at = kNowMs + oly::api::kExternalLoginTtlMs;
    auto expired = ledger.consume(first->state, expired_at);
    REQUIRE_FALSE(expired.has_value());
    CHECK(expired.error().code == "external_oidc.state_expired");
    auto after_expiry = ledger.begin(issuer, expired_at);
    REQUIRE(after_expiry.has_value());
    CHECK(ledger.size() == 1);  // both expired entries pruned, the new entry added

    // Concurrent consume of one state has exactly one winner.
    auto shared = ledger.begin(issuer, expired_at + 1);
    REQUIRE(shared.has_value());
    std::atomic<int> winners{0};
    std::thread t1([&] {
        if (ledger.consume(shared->state, expired_at + 2).has_value()) ++winners;
    });
    std::thread t2([&] {
        if (ledger.consume(shared->state, expired_at + 2).has_value()) ++winners;
    });
    t1.join();
    t2.join();
    CHECK(winners.load() == 1);

    // Configuration errors are explicit and do not consume capacity.
    auto no_client = issuer;
    no_client.oidc_client.reset();
    auto missing_client = ledger.begin(no_client, kNowMs);
    REQUIRE_FALSE(missing_client.has_value());
    CHECK(missing_client.error().code == "external_oidc.client_unconfigured");
    auto no_endpoint = issuer;
    no_endpoint.authorization_endpoint.clear();
    auto missing_endpoint = ledger.begin(no_endpoint, kNowMs);
    REQUIRE_FALSE(missing_endpoint.has_value());
    CHECK(missing_endpoint.error().code == "external_oidc.endpoints_unavailable");
    auto no_jwks = issuer;
    no_jwks.jwks.reset();
    auto missing_jwks = ledger.begin(no_jwks, kNowMs);
    REQUIRE_FALSE(missing_jwks.has_value());
    CHECK(missing_jwks.error().code == "external_oidc.jwks_unavailable");
}

TEST_CASE("OIDC ID tokens are verified against the issuer JWKS and login nonce",
          "[api][external_login]") {
    auto rsa = oly::test::generate_rsa_key();
    auto rsa_other = oly::test::generate_rsa_key();
    auto ec = oly::test::generate_ec_p256_key();
    auto issuer = client_issuer(two_key_jwks(rsa.get(), ec.get()));
    const std::string nonce = "login-nonce-0001";
    const auto verify_expect = [&](const std::string& token, const char* code,
                                   const std::string_view expected) {
        auto result = oly::api::verify_oidc_id_token(token, issuer, expected, kNowMs);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
    };
    const auto expect_bad = [&](const std::string& token, const char* code) {
        verify_expect(token, code, nonce);
    };

    auto verified = oly::api::verify_oidc_id_token(
        make_id_token(rsa.get(), "RS256", "rsa-1", id_claims(kNowMs, nonce)), issuer, nonce,
        kNowMs);
    REQUIRE(verified.has_value());
    CHECK(verified->issuer == kIssuer);
    CHECK(verified->subject == "alice");
    REQUIRE(oly::api::verify_oidc_id_token(
                make_id_token(ec.get(), "ES256", "ec-1", id_claims(kNowMs, nonce)), issuer, nonce,
                kNowMs)
                .has_value());

    // Claims: audience (string/array + azp), nonce, issuer, subject, exp/iat/nbf.
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", id_claims(kNowMs, nonce, "other")),
               "external_oidc.audience_mismatch");
    auto multi = id_claims(kNowMs, nonce);
    multi["aud"] = bj::array{"other-client", kClientId};
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", multi), "external_oidc.claims_invalid");
    multi["azp"] = kClientId;
    REQUIRE(oly::api::verify_oidc_id_token(
                make_id_token(rsa.get(), "RS256", "rsa-1", multi), issuer, nonce, kNowMs)
                .has_value());
    multi["azp"] = "other-client";
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", multi), "external_oidc.claims_invalid");
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", id_claims(kNowMs, "wrong-nonce")),
               "external_oidc.nonce_mismatch");
    verify_expect(make_id_token(rsa.get(), "RS256", "rsa-1", id_claims(kNowMs, nonce)),
                  "external_oidc.nonce_mismatch", "different-expected");
    auto no_nonce = id_claims(kNowMs, nonce);
    no_nonce.erase("nonce");
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", no_nonce), "external_oidc.claims_invalid");
    auto wrong_iss = id_claims(kNowMs, nonce);
    wrong_iss["iss"] = "https://other.example.test";
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", wrong_iss),
               "external_oidc.issuer_mismatch");
    auto wrong_sub = id_claims(kNowMs, nonce);
    wrong_sub["sub"] = "has space";
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", wrong_sub),
               "external_oidc.claims_invalid");
    auto expired = id_claims(kNowMs, nonce);
    expired["iat"] = static_cast<std::int64_t>(kNowMs / 1000) - 100;
    expired["exp"] = static_cast<std::int64_t>(kNowMs / 1000) - 1;
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", expired), "external_oidc.expired");
    auto future_iat = id_claims(kNowMs, nonce);
    future_iat["iat"] = static_cast<std::int64_t>(kNowMs / 1000) + 120;
    future_iat["exp"] = static_cast<std::int64_t>(kNowMs / 1000) + 600;
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", future_iat),
               "external_oidc.claims_invalid");
    auto bad_order = id_claims(kNowMs, nonce);
    bad_order["iat"] = static_cast<std::int64_t>(kNowMs / 1000) + 5;
    bad_order["exp"] = static_cast<std::int64_t>(kNowMs / 1000) + 5;
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", bad_order),
               "external_oidc.claims_invalid");
    auto future_nbf = id_claims(kNowMs, nonce);
    future_nbf["nbf"] = static_cast<std::int64_t>(kNowMs / 1000) + 60;
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", future_nbf),
               "external_oidc.not_yet_valid");
    auto no_exp = id_claims(kNowMs, nonce);
    no_exp.erase("exp");
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", no_exp), "external_oidc.claims_invalid");
    auto no_iat = id_claims(kNowMs, nonce);
    no_iat.erase("iat");
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", no_iat), "external_oidc.claims_invalid");

    // Algorithm binding and key selection: never symmetric/none; unknown kid fails closed.
    expect_bad(make_id_token(rsa.get(), "HS256", "rsa-1", id_claims(kNowMs, nonce)),
               "external_oidc.algorithm_unsupported");
    expect_bad(make_id_token(rsa.get(), "none", "rsa-1", id_claims(kNowMs, nonce)),
               "external_oidc.algorithm_unsupported");
    expect_bad(make_id_token(rsa.get(), "RS256", "unknown-kid", id_claims(kNowMs, nonce)),
               "external_oidc.key_unknown");
    expect_bad(make_id_token(rsa_other.get(), "RS256", "rsa-1", id_claims(kNowMs, nonce)),
               "external_oidc.signature_invalid");
    expect_bad(make_id_token(rsa.get(), "RS256", "rsa-1", id_claims(kNowMs, nonce), "at+jwt"),
               "external_oidc.id_token_malformed");
    expect_bad(
        make_id_token(rsa.get(), "RS256", "rsa-1", id_claims(kNowMs, nonce), "JWT", "crit"),
        "external_oidc.id_token_malformed");
    for (const char* malformed :
         {"abc", "a.b", "a.b.c", "....", ".eyJ9.e30.", "not base64!.eyJ9.c2ln"}) {
        expect_bad(malformed, "external_oidc.id_token_malformed");
    }

    // Missing login client or unresolved keys are explicit configuration errors.
    auto no_client = issuer;
    no_client.oidc_client.reset();
    auto missing_client = oly::api::verify_oidc_id_token(
        make_id_token(rsa.get(), "RS256", "rsa-1", id_claims(kNowMs, nonce)), no_client, nonce,
        kNowMs);
    REQUIRE_FALSE(missing_client.has_value());
    CHECK(missing_client.error().code == "external_oidc.client_unconfigured");
    auto no_jwks = issuer;
    no_jwks.jwks.reset();
    auto missing_jwks = oly::api::verify_oidc_id_token(
        make_id_token(rsa.get(), "RS256", "rsa-1", id_claims(kNowMs, nonce)), no_jwks, nonce,
        kNowMs);
    REQUIRE_FALSE(missing_jwks.has_value());
    CHECK(missing_jwks.error().code == "external_oidc.jwks_unavailable");
}

TEST_CASE("OIDC authorization-code exchange posts PKCE forms and validates ID tokens",
          "[api][external_login]") {
    auto rsa = oly::test::generate_rsa_key();
    auto ec = oly::test::generate_ec_p256_key();
    const auto jwks_text = bj::serialize(bj::object{
        {"keys", bj::array{oly::test::rsa_public_jwk(rsa.get(), "rsa-1"),
                           oly::test::ec_public_jwk(ec.get(), "ec-1")}}});
    auto jwks = oly::api::parse_external_jwks(jwks_text);
    REQUIRE(jwks.has_value());

    const std::string secret_ascii = "0123456789abcdef-client-secret";
    std::vector<std::byte> secret;
    secret.reserve(secret_ascii.size());
    for (const char ch : secret_ascii) secret.push_back(std::byte{static_cast<unsigned char>(ch)});
    struct Expected {
        std::string method;
        std::string client_id;
        std::string redirect_uri;
        std::string code;
        std::string code_challenge;
        std::string nonce;
        std::string basic_auth;
        std::string mode{"ok"};  // ok | http400 | bad_json | no_id_token | bad_type | wrong_nonce
        int hits{0};
    };
    Expected expected;
    std::mutex mu;
    std::string base;

    oly::test::HttpTestServer stub(oly::test::HttpTestServer::FullHandler(
        [&](const oly::test::HttpTestRequest& req) {
            oly::test::HttpTestReply reply;
            std::lock_guard lock(mu);
            if (req.method != "POST" || req.target != "/token") {
                reply.status = 404;
                reply.body = "{}";
                return reply;
            }
            ++expected.hits;
            if (req.header("content-type") != "application/x-www-form-urlencoded") {
                reply.status = 400;
                reply.body = R"({"error":"bad_content_type"})";
                return reply;
            }
            const auto form = parse_pairs(req.body);
            bool auth_ok = true;
            if (expected.method == "client_secret_basic") {
                auth_ok = req.header("authorization") == "Basic " + expected.basic_auth &&
                          !form.contains("client_secret");
            } else if (expected.method == "client_secret_post") {
                auth_ok = req.header("authorization").empty() &&
                          form.contains("client_secret") && form.at("client_secret") == secret_ascii;
            } else {
                auth_ok = req.header("authorization").empty() && !form.contains("client_secret");
            }
            const std::string verifier =
                form.contains("code_verifier") ? form.at("code_verifier") : std::string{};
            const bool request_ok =
                auth_ok && form.contains("grant_type") &&
                form.at("grant_type") == "authorization_code" && form.contains("code") &&
                form.at("code") == expected.code && form.contains("redirect_uri") &&
                form.at("redirect_uri") == expected.redirect_uri && form.contains("client_id") &&
                form.at("client_id") == expected.client_id &&
                oly::api::oidc_pkce_s256_challenge(verifier) == expected.code_challenge;
            if (!request_ok) {
                reply.status = 400;
                reply.body = R"({"error":"invalid_request"})";
                return reply;
            }
            if (expected.mode == "http400") {
                reply.status = 400;
                reply.body = R"({"error":"invalid_grant"})";
                return reply;
            }
            if (expected.mode == "bad_json") {
                reply.status = 200;
                reply.body = "not json";
                return reply;
            }
            if (expected.mode == "no_id_token") {
                reply.status = 200;
                reply.body = R"({"token_type":"Bearer","access_token":"at-1"})";
                return reply;
            }
            const std::string nonce =
                expected.mode == "wrong_nonce" ? std::string{"someone-else"} : expected.nonce;
            const std::string id_token =
                make_id_token(rsa.get(), "RS256", "rsa-1", id_claims(kNowMs, nonce));
            if (expected.mode == "bad_type") {
                reply.status = 200;
                reply.body =
                    R"({"token_type":"MAC","access_token":"at-1","id_token":")" + id_token + R"("})";
                return reply;
            }
            reply.status = 200;
            reply.body = bj::serialize(bj::object{{"token_type", "Bearer"},
                                                  {"access_token", "at-1"},
                                                  {"expires_in", 300},
                                                  {"id_token", id_token}});
            return reply;
        }));
    REQUIRE(stub.error().empty());
    base = stub.base_url();
    REQUIRE(stub.start());

    ExternalLoginLedger ledger;
    const auto prepare = [&](const OidcClientAuthMethod method, const std::string& method_name,
                             const std::string& code) {
        auto issuer = client_issuer(*jwks, method, base);
        if (method != OidcClientAuthMethod::none) issuer.oidc_client->client_secret = secret;
        auto started = ledger.begin(issuer, kNowMs);
        REQUIRE(started.has_value());
        auto pending = ledger.consume(started->state, kNowMs + 5);
        REQUIRE(pending.has_value());
        {
            std::lock_guard lock(mu);
            expected.method = method_name;
            expected.client_id = kClientId;
            expected.redirect_uri = kRedirect;
            expected.code = code;
            expected.code_challenge =
                oly::api::oidc_pkce_s256_challenge(pending->code_verifier);
            expected.nonce = pending->nonce;
            expected.basic_auth =
                standard_b64(pct_encode(kClientId) + ":" + pct_encode(secret_ascii));
            expected.mode = "ok";
        }
        return std::pair{std::move(issuer), std::move(*pending)};
    };

    // Each client auth method is exercised against the stub's form/protocol checks.
    for (const auto& [method, method_name] :
         {std::pair{OidcClientAuthMethod::client_secret_basic, std::string{"client_secret_basic"}},
          std::pair{OidcClientAuthMethod::client_secret_post, std::string{"client_secret_post"}},
          std::pair{OidcClientAuthMethod::none, std::string{"none"}}}) {
        auto [issuer, pending] = prepare(method, method_name, "code-" + method_name);
        auto completed = oly::api::complete_oidc_authorization(issuer, pending, "code-" + method_name,
                                                               kNowMs + 6);
        REQUIRE(completed.has_value());
        CHECK(completed->issuer == kIssuer);
        CHECK(completed->subject == "alice");
    }
    CHECK(expected.hits == 3);

    // Local validation: malformed code, issuer mismatch, missing token endpoint.
    {
        auto [issuer, pending] = prepare(OidcClientAuthMethod::client_secret_basic,
                                         "client_secret_basic", "unused");
        auto before = expected.hits;
        auto bad_code = oly::api::complete_oidc_authorization(issuer, pending, "code with space",
                                                              kNowMs + 6);
        REQUIRE_FALSE(bad_code.has_value());
        CHECK(bad_code.error().code == "external_oidc.code_invalid");
        auto wrong_issuer = issuer;
        wrong_issuer.issuer = "https://other.example.test";
        auto mismatched = oly::api::complete_oidc_authorization(wrong_issuer, pending,
                                                                 "code-1", kNowMs + 6);
        REQUIRE_FALSE(mismatched.has_value());
        CHECK(mismatched.error().code == "external_oidc.state_invalid");
        auto no_endpoint = issuer;
        no_endpoint.token_endpoint.clear();
        auto missing = oly::api::complete_oidc_authorization(no_endpoint, pending, "code-1",
                                                              kNowMs + 6);
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().code == "external_oidc.endpoints_unavailable");
        CHECK(expected.hits == before);  // none of these reached the IdP
    }

    // IdP rejections and malformed token responses are explicit and never leak the body.
    for (const auto& [mode, code] :
         {std::pair{std::string{"http400"}, std::string{"external_oidc.token_http_status"}},
          std::pair{std::string{"bad_json"}, std::string{"external_oidc.token_response_invalid"}},
          std::pair{std::string{"no_id_token"}, std::string{"external_oidc.token_response_invalid"}},
          std::pair{std::string{"bad_type"}, std::string{"external_oidc.token_response_invalid"}},
          std::pair{std::string{"wrong_nonce"}, std::string{"external_oidc.nonce_mismatch"}}}) {
        auto [issuer, pending] = prepare(OidcClientAuthMethod::client_secret_basic,
                                         "client_secret_basic", "code-" + mode);
        {
            std::lock_guard lock(mu);
            expected.mode = mode;
        }
        auto result = oly::api::complete_oidc_authorization(issuer, pending, "code-" + mode,
                                                            kNowMs + 6);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == code);
    }

    // Transport failure (closed loopback port) maps to token_request_failed.
    {
        std::string dead_base;
        {
            oly::test::HttpTestServer dead([](std::string_view, std::string_view) {
                return oly::test::HttpTestReply{};
            });
            REQUIRE(dead.error().empty());
            dead_base = dead.base_url();
            REQUIRE(dead.start());
        }  // stopped: port is closed
        auto issuer = client_issuer(*jwks, OidcClientAuthMethod::client_secret_basic, dead_base);
        issuer.oidc_client->client_secret = secret;
        auto started = ledger.begin(issuer, kNowMs);
        REQUIRE(started.has_value());
        auto pending = ledger.consume(started->state, kNowMs + 5);
        REQUIRE(pending.has_value());
        oly::api::ExternalLoginHttpOptions http;
        http.timeout = std::chrono::milliseconds{300};
        auto result = oly::api::complete_oidc_authorization(issuer, *pending, "code-x",
                                                             kNowMs + 6, http);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code == "external_oidc.token_request_failed");
    }
}
