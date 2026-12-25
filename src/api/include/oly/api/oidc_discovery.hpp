// OLY · api —— OIDC Discovery 与远程 JWKS 解析（版本 3/4 issuer 配置的解析器）。
//
// 只实现登录面需要的最小子集：抓取 discovery 文档，要求 `issuer` 与本地配置完全
// 一致（防止 issuer mix-up），`jwks_uri`/`authorization_endpoint`/`token_endpoint`
// 均通过 Oly::net 的严格 URL 规则（https 或回环 http，拒绝 userinfo/片段/控制字符），
// `response_types_supported` 必须含 `code`；`grant_types_supported`（若声明）必须含
// `authorization_code`，`code_challenge_methods_supported`（若声明）必须含 `S256`，
// `id_token_signing_alg_values_supported`（若声明）必须含 `RS256` 或 `ES256`。
// 抓取与大小/超时/重定向限制由 Oly::net 承担，错误码不回显响应体或密钥材料。
#pragma once

#include "oly/api/external_identity.hpp"
#include "oly/net/outbound_http.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace oly::api {

inline constexpr std::size_t kMaxOidcDiscoveryBytes = 64u << 10;

struct OidcDiscoveryDocument {
    std::string issuer;
    std::string jwks_uri;
    std::string authorization_endpoint;
    std::string token_endpoint;
    // `token_endpoint_auth_methods_supported` 声明值；未声明时为空且 declared=false
    //（OIDC Discovery 默认仅 `client_secret_basic`）。
    std::vector<std::string> token_auth_methods;
    bool token_auth_methods_declared{false};
};

// 解析并校验 discovery 文档。错误码：external_oidc.corrupt / issuer_mismatch /
// jwks_uri_invalid / authorization_endpoint_invalid / token_endpoint_invalid /
// unsupported_response_type / unsupported_grant / unsupported_pkce / unsupported_alg。
Result<OidcDiscoveryDocument> parse_oidc_discovery(std::string_view json_text,
                                                   std::string_view expected_issuer);

struct OidcDiscoveryResolution {
    OidcDiscoveryDocument document;
    std::shared_ptr<const ExternalJwks> jwks;
};

// 按配置的 `oidc_discovery_url` 抓取 discovery 与 jwks_uri，并校验配置的 OIDC
// 登录客户端认证方式被 discovery 接受（未声明 auth methods 时仅 basic）。
// 错误码：net.http.*（网络/超时/大小限制）、external_oidc.*（文档/状态码/认证
// 方式）、external_jwks.*（公钥集）。
Result<OidcDiscoveryResolution> fetch_oidc_discovery(
    const ExternalIssuer& config, const net::OutboundHttpGetOptions& http_options);

// 兼容包装：只返回解析后的公钥集（内部执行同一条 discovery 校验路径）。
Result<std::shared_ptr<const ExternalJwks>> fetch_oidc_jwks(
    const ExternalIssuer& config, const net::OutboundHttpGetOptions& http_options);

}  // namespace oly::api
