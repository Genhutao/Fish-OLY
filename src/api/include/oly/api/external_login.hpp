// OLY · api —— 外部 IdP 的 OIDC 授权码登录流程（PKCE S256 + nonce + 一次性 state）。
//
// 起始（begin）：生成 256-bit 随机 state/nonce/code_verifier（只保存在进程内有界
// 待完成台账，不落盘），返回拼装好的 authorization_endpoint URL（response_type=code、
// scope=openid、S256 PKCE、redirect_uri、client_id）。待完成请求 TTL 10 分钟、容量
// 4096，只清理过期项、不驱逐未过期项。服务重启会丢弃在途登录，用户重新发起即可。
//
// 完成（consume + complete）：consume 单次消费 state 并取出 nonce/verifier（过期或
// 未知显式失败）；complete 在 token_endpoint 以有界出站 POST 交换授权码、校验 token
// 响应结构，再以 issuer 的 JWKS 公钥校验 ID Token（只接受 RS256/ES256，校验
// iss/sub/aud(+azp)/iat/exp/nbf 与一次性 nonce）。state 在任何完成尝试前已消费，
// 因此失败后需重新发起登录；错误码稳定且不回显授权码、令牌或密钥。
#pragma once

#include "oly/api/external_identity.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace oly::api {

inline constexpr std::size_t kMaxPendingExternalLogins = 4096;
inline constexpr std::uint64_t kExternalLoginTtlMs = 10ull * 60 * 1000;
inline constexpr std::size_t kMaxExternalLoginStateChars = 128;
inline constexpr std::size_t kMaxOidcAuthorizationCodeChars = 2048;
inline constexpr std::size_t kMaxOidcTokenResponseBytes = 64u << 10;

// RFC 7636 S256：base64url(SHA-256(ASCII(code_verifier)))。
[[nodiscard]] std::string oidc_pkce_s256_challenge(std::string_view code_verifier);

struct ExternalAuthorizationStart {
    std::string issuer;
    std::string state;
    std::string authorization_url;
    std::uint64_t expires_at_ms{0};
};

struct ExternalLoginPending {
    std::string issuer;
    std::string state;
    std::string nonce;
    std::string code_verifier;
    std::uint64_t expires_at_ms{0};
};

class ExternalLoginLedger {
public:
    explicit ExternalLoginLedger(std::size_t capacity = kMaxPendingExternalLogins);
    ~ExternalLoginLedger();
    ExternalLoginLedger(const ExternalLoginLedger&) = delete;
    ExternalLoginLedger& operator=(const ExternalLoginLedger&) = delete;

    // 生成并登记待完成登录；错误码：external_oidc.client_unconfigured /
    // endpoints_unavailable / jwks_unavailable / random_failed / state_capacity。
    Result<ExternalAuthorizationStart> begin(const ExternalIssuer& config,
                                             std::uint64_t now_ms);
    // 单次消费 state；成功返回 nonce/verifier。错误码：external_oidc.state_invalid /
    // external_oidc.state_expired。
    Result<ExternalLoginPending> consume(std::string_view state, std::uint64_t now_ms);
    // 当前台账条目数（含尚未按时间清理的过期条目，直到下次 begin/consume 清理）。
    [[nodiscard]] std::size_t size() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 授权码换 token 出站 POST 的传输选项（沿用受信任 issuer 环的 CA 信任与总超时）。
struct ExternalLoginHttpOptions {
    std::chrono::milliseconds timeout{5000};
    std::filesystem::path ca_file;  // 空 = 系统默认信任库
};

// 授权码换 token + ID Token 校验（同步阻塞，只可在专用有界执行域调用）。错误码：
// external_oidc.client_unconfigured / endpoints_unavailable / jwks_unavailable /
// state_invalid / code_invalid / client_auth_method_invalid / token_request_failed /
// token_http_status / token_response_invalid / id_token_malformed /
// algorithm_unsupported / key_unknown / signature_invalid / issuer_mismatch /
// audience_mismatch / claims_invalid / nonce_mismatch / expired / not_yet_valid。
Result<VerifiedOidcIdToken> complete_oidc_authorization(
    const ExternalIssuer& issuer, const ExternalLoginPending& pending,
    std::string_view code, std::uint64_t now_ms,
    const ExternalLoginHttpOptions& http_options = {});

}  // namespace oly::api
