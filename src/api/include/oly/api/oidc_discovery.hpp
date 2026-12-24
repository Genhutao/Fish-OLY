// OLY · api —— OIDC Discovery 与远程 JWKS 解析（版本 3 issuer 配置的解析器）。
//
// 只实现登录面需要的最小子集：抓取 discovery 文档，要求 `issuer` 与本地配置完全
// 一致（防止 issuer mix-up），`jwks_uri` 必须是 https 或回环 http（由 Oly::net 统一
// 校验），可选 `id_token_signing_alg_values_supported` 必须包含 RS256 或 ES256。
// 抓取与大小/超时/重定向限制由 Oly::net 承担，错误码不回显响应体或密钥材料。
#pragma once

#include "oly/api/external_identity.hpp"
#include "oly/net/outbound_http.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace oly::api {

inline constexpr std::size_t kMaxOidcDiscoveryBytes = 64u << 10;

struct OidcDiscoveryDocument {
    std::string issuer;
    std::string jwks_uri;
};

// 解析并校验 discovery 文档。错误码：external_oidc.corrupt / issuer_mismatch /
// jwks_uri_invalid / unsupported_alg。
Result<OidcDiscoveryDocument> parse_oidc_discovery(std::string_view json_text,
                                                   std::string_view expected_issuer);

// 按配置的 `oidc_discovery_url` 抓取 discovery 与 jwks_uri，返回解析后的公钥集。
// 错误码：net.http.*（网络/超时/大小限制）、external_oidc.*（文档/状态码）、
// external_jwks.*（公钥集）。
Result<std::shared_ptr<const ExternalJwks>> fetch_oidc_jwks(
    const ExternalIssuer& config, const net::OutboundHttpGetOptions& http_options);

}  // namespace oly::api
