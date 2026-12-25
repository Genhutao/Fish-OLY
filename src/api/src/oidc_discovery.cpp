#include "oly/api/oidc_discovery.hpp"

#include <boost/json.hpp>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace oly::api {
namespace {

namespace bj = boost::json;

Error oidc_error(const char* code, const char* message) {
    return Error{code, message};
}

bool contains_string(const std::vector<std::string>& items, const std::string_view needle) {
    for (const auto& item : items) {
        if (item == needle) return true;
    }
    return false;
}

// 有界字符串数组（最多 64 项、每项 1..128 可见字符）；非数组/类型不符/超限均 false。
bool read_string_array(const bj::value& value, std::vector<std::string>& out) {
    if (!value.is_array()) return false;
    const auto& array = value.as_array();
    if (array.size() > 64) return false;
    out.clear();
    out.reserve(array.size());
    for (const auto& item : array) {
        if (!item.is_string()) return false;
        std::string text{item.as_string()};
        if (text.empty() || text.size() > 128) return false;
        out.push_back(std::move(text));
    }
    return true;
}

bool valid_endpoint_url(const std::string& text) {
    if (text.empty() || text.size() > net::kMaxOutboundUrlChars) return false;
    if (text.find('#') != std::string::npos) return false;
    return net::parse_outbound_url(text).has_value();
}

Result<std::string> require_endpoint(const bj::object& root, const char* key, const char* code,
                                     const char* message) {
    const auto* value = root.if_contains(key);
    if (value == nullptr || !value->is_string()) {
        return unexpected(oidc_error("external_oidc.corrupt",
                                     "OIDC discovery document is invalid"));
    }
    std::string text{value->as_string()};
    if (!valid_endpoint_url(text)) return unexpected(oidc_error(code, message));
    return text;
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
    if (issuer_value == nullptr || !issuer_value->is_string()) return corrupt();
    const std::string issuer{issuer_value->as_string()};
    if (issuer != expected_issuer) {
        return unexpected(oidc_error("external_oidc.issuer_mismatch",
                                     "discovery issuer does not match configured issuer"));
    }
    auto jwks_uri = require_endpoint(root, "jwks_uri", "external_oidc.jwks_uri_invalid",
                                     "discovery jwks_uri is invalid");
    if (!jwks_uri.has_value()) return unexpected(jwks_uri.error());
    auto authorization_endpoint =
        require_endpoint(root, "authorization_endpoint",
                         "external_oidc.authorization_endpoint_invalid",
                         "discovery authorization_endpoint is invalid");
    if (!authorization_endpoint.has_value()) return unexpected(authorization_endpoint.error());
    auto token_endpoint = require_endpoint(root, "token_endpoint", "external_oidc.token_endpoint_invalid",
                                           "discovery token_endpoint is invalid");
    if (!token_endpoint.has_value()) return unexpected(token_endpoint.error());

    // response_types_supported 在 OIDC Discovery 中必填，且必须声明 authorization code。
    std::vector<std::string> response_types;
    {
        const auto* value = root.if_contains("response_types_supported");
        if (value == nullptr || !read_string_array(*value, response_types)) return corrupt();
        if (!contains_string(response_types, "code")) {
            return unexpected(oidc_error("external_oidc.unsupported_response_type",
                                         "discovery does not advertise the code response type"));
        }
    }
    if (const auto* value = root.if_contains("grant_types_supported"); value != nullptr) {
        std::vector<std::string> grant_types;
        if (!read_string_array(*value, grant_types)) return corrupt();
        if (!contains_string(grant_types, "authorization_code")) {
            return unexpected(oidc_error("external_oidc.unsupported_grant",
                                         "discovery does not advertise the authorization_code grant"));
        }
    }
    if (const auto* value = root.if_contains("code_challenge_methods_supported");
        value != nullptr) {
        std::vector<std::string> pkce_methods;
        if (!read_string_array(*value, pkce_methods)) return corrupt();
        if (!contains_string(pkce_methods, "S256")) {
            return unexpected(oidc_error("external_oidc.unsupported_pkce",
                                         "discovery does not advertise PKCE S256"));
        }
    }
    if (const auto* algs = root.if_contains("id_token_signing_alg_values_supported");
        algs != nullptr) {
        std::vector<std::string> alg_values;
        if (!read_string_array(*algs, alg_values)) return corrupt();
        if (!contains_string(alg_values, "RS256") && !contains_string(alg_values, "ES256")) {
            return unexpected(oidc_error("external_oidc.unsupported_alg",
                                         "discovery advertises no supported signing alg"));
        }
    }
    OidcDiscoveryDocument out;
    out.issuer = issuer;
    out.jwks_uri = std::move(*jwks_uri);
    out.authorization_endpoint = std::move(*authorization_endpoint);
    out.token_endpoint = std::move(*token_endpoint);
    if (const auto* methods = root.if_contains("token_endpoint_auth_methods_supported");
        methods != nullptr) {
        if (!read_string_array(*methods, out.token_auth_methods)) return corrupt();
        out.token_auth_methods_declared = true;
    }
    return out;
}

Result<OidcDiscoveryResolution> fetch_oidc_discovery(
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
    if (config.oidc_client.has_value()) {
        const auto& client = *config.oidc_client;
        const char* method = oidc_client_auth_method_name(client.auth_method);
        if (method == nullptr) {
            return unexpected(oidc_error("external_issuer.client_auth_method_invalid",
                                         "OIDC client auth method is invalid"));
        }
        bool supported = false;
        if (document->token_auth_methods_declared) {
            supported = contains_string(document->token_auth_methods, method);
        } else {
            // OIDC Discovery 1.0：未声明时默认仅 client_secret_basic。
            supported = client.auth_method == OidcClientAuthMethod::client_secret_basic;
        }
        if (!supported) {
            return unexpected(oidc_error(
                "external_oidc.auth_method_unsupported",
                "discovery does not allow the configured token endpoint auth method"));
        }
    }

    auto jwks_options = http_options;
    jwks_options.max_response_bytes =
        std::min(jwks_options.max_response_bytes, kMaxExternalJwksBytes);
    auto jwks_response = net::outbound_http_get(document->jwks_uri, jwks_options);
    if (!jwks_response.has_value()) return unexpected(jwks_response.error());
    if (jwks_response->status != 200) {
        return unexpected(oidc_error("external_oidc.jwks_http_status",
                                     "OIDC jwks_uri returned non-200 status"));
    }
    auto jwks = parse_external_jwks(jwks_response->body);
    if (!jwks.has_value()) return unexpected(jwks.error());
    OidcDiscoveryResolution out;
    out.document = std::move(*document);
    out.jwks = std::move(*jwks);
    return out;
}

Result<std::shared_ptr<const ExternalJwks>> fetch_oidc_jwks(
    const ExternalIssuer& config, const net::OutboundHttpGetOptions& http_options) {
    auto resolution = fetch_oidc_discovery(config, http_options);
    if (!resolution.has_value()) return unexpected(resolution.error());
    return std::move(resolution->jwks);
}

}  // namespace oly::api
