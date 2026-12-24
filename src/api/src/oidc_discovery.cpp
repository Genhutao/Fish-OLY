#include "oly/api/oidc_discovery.hpp"

#include <boost/json.hpp>

#include <algorithm>
#include <string>

namespace oly::api {
namespace {

namespace bj = boost::json;

Error oidc_error(const char* code, const char* message) {
    return Error{code, message};
}

}  // namespace

Result<OidcDiscoveryDocument> parse_oidc_discovery(const std::string_view json_text,
                                                   const std::string_view expected_issuer) {
    const auto corrupt = [] {
        return unexpected(oidc_error("external_oidc.corrupt",
                                     "OIDC discovery document is invalid"));
    };
    if (json_text.empty() || json_text.size() > kMaxOidcDiscoveryBytes) return corrupt();
    bj::value parsed;
    try {
        parsed = bj::parse(json_text);
    } catch (...) {
        return corrupt();
    }
    if (!parsed.is_object()) return corrupt();
    const auto& root = parsed.as_object();
    const auto* issuer_value = root.if_contains("issuer");
    const auto* jwks_uri_value = root.if_contains("jwks_uri");
    if (issuer_value == nullptr || jwks_uri_value == nullptr || !issuer_value->is_string() ||
        !jwks_uri_value->is_string()) {
        return corrupt();
    }
    const std::string issuer{issuer_value->as_string()};
    if (issuer != expected_issuer) {
        return unexpected(oidc_error("external_oidc.issuer_mismatch",
                                     "discovery issuer does not match configured issuer"));
    }
    const std::string jwks_uri{jwks_uri_value->as_string()};
    if (jwks_uri.empty() || jwks_uri.size() > net::kMaxOutboundUrlChars) {
        return unexpected(oidc_error("external_oidc.jwks_uri_invalid",
                                     "discovery jwks_uri is invalid"));
    }
    auto validated_uri = net::parse_outbound_url(jwks_uri);
    if (!validated_uri.has_value()) {
        return unexpected(oidc_error("external_oidc.jwks_uri_invalid",
                                     "discovery jwks_uri is invalid"));
    }
    if (const auto* algs = root.if_contains("id_token_signing_alg_values_supported");
        algs != nullptr) {
        if (!algs->is_array()) return corrupt();
        bool supported = false;
        for (const auto& item : algs->as_array()) {
            if (!item.is_string()) return corrupt();
            const std::string_view alg{item.as_string()};
            if (alg == "RS256" || alg == "ES256") supported = true;
        }
        if (!supported) {
            return unexpected(oidc_error("external_oidc.unsupported_alg",
                                         "discovery advertises no supported signing alg"));
        }
    }
    OidcDiscoveryDocument out;
    out.issuer = issuer;
    out.jwks_uri = jwks_uri;
    return out;
}

Result<std::shared_ptr<const ExternalJwks>> fetch_oidc_jwks(
    const ExternalIssuer& config, const net::OutboundHttpGetOptions& http_options) {
    if (config.oidc_discovery_url.empty()) {
        return unexpected(oidc_error("external_oidc.discovery_url_missing",
                                     "issuer has no OIDC discovery URL"));
    }
    auto discovery_options = http_options;
    discovery_options.max_response_bytes =
        std::min(discovery_options.max_response_bytes, kMaxOidcDiscoveryBytes);
    auto discovery_response =
        net::outbound_http_get(config.oidc_discovery_url, discovery_options);
    if (!discovery_response.has_value()) return unexpected(discovery_response.error());
    if (discovery_response->status != 200) {
        return unexpected(oidc_error("external_oidc.discovery_http_status",
                                     "OIDC discovery endpoint returned non-200 status"));
    }
    auto document = parse_oidc_discovery(discovery_response->body, config.issuer);
    if (!document.has_value()) return unexpected(document.error());

    auto jwks_options = http_options;
    jwks_options.max_response_bytes =
        std::min(jwks_options.max_response_bytes, kMaxExternalJwksBytes);
    auto jwks_response = net::outbound_http_get(document->jwks_uri, jwks_options);
    if (!jwks_response.has_value()) return unexpected(jwks_response.error());
    if (jwks_response->status != 200) {
        return unexpected(oidc_error("external_oidc.jwks_http_status",
                                     "OIDC jwks_uri returned non-200 status"));
    }
    return parse_external_jwks(jwks_response->body);
}

}  // namespace oly::api
