#include "oly/api/external_login.hpp"

#include "oly/core/bytes.hpp"
#include "oly/core/hash.hpp"
#include "oly/net/outbound_http.hpp"

#include <boost/json.hpp>

#include <openssl/rand.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace oly::api {
namespace {

namespace bj = boost::json;

Error login_error(const char* code, const char* message) {
    return Error{code, message};
}

bool visible_ascii(const std::string_view text, const std::size_t max_chars) {
    if (text.empty() || text.size() > max_chars) return false;
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        if (c < 0x21 || c > 0x7e) return false;
    }
    return true;
}

bool ascii_iequals(const std::string_view lhs, const std::string_view rhs) {
    if (lhs.size() != rhs.size()) return false;
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        auto a = static_cast<unsigned char>(lhs[i]);
        auto b = static_cast<unsigned char>(rhs[i]);
        if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

// application/x-www-form-urlencoded 百分号编码：仅保留 RFC 3986 unreserved 字符。
std::string form_encode(const std::string_view text) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size());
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

// 标准 base64（带 `=` 填充）：HTTP Basic 客户端认证凭据（RFC 7617/6749 §2.3.1）。
std::string base64_standard(const std::span<const std::byte> data) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    std::size_t i = 0;
    while (i + 3 <= data.size()) {
        const std::uint32_t n = (std::to_integer<std::uint32_t>(data[i]) << 16) |
                                (std::to_integer<std::uint32_t>(data[i + 1]) << 8) |
                                std::to_integer<std::uint32_t>(data[i + 2]);
        out.push_back(kAlphabet[(n >> 18) & 0x3f]);
        out.push_back(kAlphabet[(n >> 12) & 0x3f]);
        out.push_back(kAlphabet[(n >> 6) & 0x3f]);
        out.push_back(kAlphabet[n & 0x3f]);
        i += 3;
    }
    if (i + 1 == data.size()) {
        const std::uint32_t n = std::to_integer<std::uint32_t>(data[i]) << 16;
        out.push_back(kAlphabet[(n >> 18) & 0x3f]);
        out.push_back(kAlphabet[(n >> 12) & 0x3f]);
        out.push_back('=');
        out.push_back('=');
    } else if (i + 2 == data.size()) {
        const std::uint32_t n = (std::to_integer<std::uint32_t>(data[i]) << 16) |
                                (std::to_integer<std::uint32_t>(data[i + 1]) << 8);
        out.push_back(kAlphabet[(n >> 18) & 0x3f]);
        out.push_back(kAlphabet[(n >> 12) & 0x3f]);
        out.push_back(kAlphabet[(n >> 6) & 0x3f]);
        out.push_back('=');
    }
    return out;
}

bool valid_runtime_url(const std::string_view text) {
    return visible_ascii(text, net::kMaxOutboundUrlChars) &&
           text.find('#') == std::string_view::npos &&
           net::parse_outbound_url(text).has_value();
}

std::optional<std::string> random_b64url(const std::size_t bytes) {
    std::vector<unsigned char> buffer(bytes);
    if (RAND_bytes(buffer.data(), static_cast<int>(buffer.size())) != 1) {
        return std::nullopt;
    }
    std::string out = to_base64url(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(buffer.data()),
                                   buffer.size()));
    std::fill(buffer.begin(), buffer.end(), 0);
    return out;
}

std::string_view bytes_as_text(const std::vector<std::byte>& bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

}  // namespace

std::string oidc_pkce_s256_challenge(const std::string_view code_verifier) {
    const auto digest = sha256(std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(code_verifier.data()), code_verifier.size()));
    return to_base64url(std::span<const std::byte>(digest.bytes.data(), digest.bytes.size()));
}

struct ExternalLoginLedger::Impl {
    explicit Impl(const std::size_t max_entries) : capacity(max_entries == 0 ? 1 : max_entries) {}

    std::size_t capacity;
    mutable std::mutex mu;
    std::unordered_map<std::string, ExternalLoginPending> pending;
};

ExternalLoginLedger::ExternalLoginLedger(const std::size_t capacity)
    : impl_(std::make_unique<Impl>(capacity)) {}
ExternalLoginLedger::~ExternalLoginLedger() = default;

Result<ExternalAuthorizationStart> ExternalLoginLedger::begin(const ExternalIssuer& config,
                                                              const std::uint64_t now_ms) {
    if (!config.oidc_client.has_value()) {
        return unexpected(login_error("external_oidc.client_unconfigured",
                                      "OIDC login client is not configured for this issuer"));
    }
    if (!valid_runtime_url(config.authorization_endpoint)) {
        return unexpected(login_error("external_oidc.endpoints_unavailable",
                                      "OIDC authorization endpoint is unavailable"));
    }
    if (config.jwks == nullptr) {
        return unexpected(login_error("external_oidc.jwks_unavailable",
                                      "OIDC issuer has no resolved JWKS"));
    }
    const auto& client = *config.oidc_client;
    if (!visible_ascii(client.client_id, kMaxOidcClientIdChars) ||
        !valid_runtime_url(client.redirect_uri)) {
        return unexpected(login_error("external_oidc.client_unconfigured",
                                      "OIDC login client configuration is incomplete"));
    }
    const auto state = random_b64url(32);
    const auto nonce = random_b64url(32);
    const auto verifier = random_b64url(32);
    if (!state.has_value() || !nonce.has_value() || !verifier.has_value()) {
        return unexpected(login_error("external_oidc.random_failed",
                                      "OIDC login state generation failed"));
    }
    const auto challenge = oidc_pkce_s256_challenge(*verifier);
    std::string url = config.authorization_endpoint;
    url.push_back(url.find('?') == std::string::npos ? '?' : '&');
    url += "response_type=code&client_id=" + form_encode(client.client_id);
    url += "&redirect_uri=" + form_encode(client.redirect_uri);
    url += "&scope=openid";
    url += "&state=" + form_encode(*state);
    url += "&nonce=" + form_encode(*nonce);
    url += "&code_challenge=" + form_encode(challenge);
    url += "&code_challenge_method=S256";
    const std::uint64_t expires_at_ms =
        now_ms <= std::numeric_limits<std::uint64_t>::max() - kExternalLoginTtlMs
            ? now_ms + kExternalLoginTtlMs
            : std::numeric_limits<std::uint64_t>::max();

    ExternalLoginPending entry;
    entry.issuer = config.issuer;
    entry.state = *state;
    entry.nonce = *nonce;
    entry.code_verifier = *verifier;
    entry.expires_at_ms = expires_at_ms;
    {
        std::lock_guard lock(impl_->mu);
        for (auto it = impl_->pending.begin(); it != impl_->pending.end();) {
            if (it->second.expires_at_ms <= now_ms) {
                it = impl_->pending.erase(it);
            } else {
                ++it;
            }
        }
        if (impl_->pending.size() >= impl_->capacity) {
            return unexpected(login_error("external_oidc.state_capacity",
                                          "too many pending OIDC login requests"));
        }
        if (impl_->pending.contains(*state)) {
            return unexpected(login_error("external_oidc.random_failed",
                                          "OIDC login state generation collided"));
        }
        impl_->pending.emplace(*state, std::move(entry));
    }
    ExternalAuthorizationStart out;
    out.issuer = config.issuer;
    out.state = std::move(*state);
    out.authorization_url = std::move(url);
    out.expires_at_ms = expires_at_ms;
    return out;
}

Result<ExternalLoginPending> ExternalLoginLedger::consume(const std::string_view state,
                                                          const std::uint64_t now_ms) {
    if (!visible_ascii(state, kMaxExternalLoginStateChars)) {
        return unexpected(login_error("external_oidc.state_invalid",
                                      "pending OIDC login state is invalid or already used"));
    }
    const std::string key{state};
    std::lock_guard lock(impl_->mu);
    const auto it = impl_->pending.find(key);
    if (it == impl_->pending.end()) {
        for (auto scan = impl_->pending.begin(); scan != impl_->pending.end();) {
            if (scan->second.expires_at_ms <= now_ms) {
                scan = impl_->pending.erase(scan);
            } else {
                ++scan;
            }
        }
        return unexpected(login_error("external_oidc.state_invalid",
                                      "pending OIDC login state is invalid or already used"));
    }
    ExternalLoginPending entry = std::move(it->second);
    impl_->pending.erase(it);
    if (entry.expires_at_ms <= now_ms) {
        return unexpected(login_error("external_oidc.state_expired",
                                      "pending OIDC login request has expired"));
    }
    return entry;
}

std::size_t ExternalLoginLedger::size() const {
    std::lock_guard lock(impl_->mu);
    return impl_->pending.size();
}

Result<VerifiedOidcIdToken> complete_oidc_authorization(
    const ExternalIssuer& issuer, const ExternalLoginPending& pending,
    const std::string_view code, const std::uint64_t now_ms,
    const ExternalLoginHttpOptions& http_options) {
    if (!issuer.oidc_client.has_value()) {
        return unexpected(login_error("external_oidc.client_unconfigured",
                                      "OIDC login client is not configured for this issuer"));
    }
    if (pending.issuer != issuer.issuer) {
        return unexpected(login_error("external_oidc.state_invalid",
                                      "pending OIDC login does not belong to this issuer"));
    }
    if (!valid_runtime_url(issuer.token_endpoint)) {
        return unexpected(login_error("external_oidc.endpoints_unavailable",
                                      "OIDC token endpoint is unavailable"));
    }
    if (issuer.jwks == nullptr) {
        return unexpected(login_error("external_oidc.jwks_unavailable",
                                      "OIDC issuer has no resolved JWKS"));
    }
    if (code.empty() || code.size() > kMaxOidcAuthorizationCodeChars ||
        std::any_of(code.begin(), code.end(), [](const char raw) {
            const auto c = static_cast<unsigned char>(raw);
            return c < 0x21 || c > 0x7e;
        })) {
        return unexpected(login_error("external_oidc.code_invalid",
                                      "OIDC authorization code is invalid"));
    }
    if (!visible_ascii(pending.nonce, kMaxExternalLoginStateChars) ||
        !visible_ascii(pending.code_verifier, kMaxExternalLoginStateChars)) {
        return unexpected(login_error("external_oidc.state_invalid",
                                      "pending OIDC login request is malformed"));
    }
    const auto& client = *issuer.oidc_client;
    if (!visible_ascii(client.client_id, kMaxOidcClientIdChars) ||
        !valid_runtime_url(client.redirect_uri)) {
        return unexpected(login_error("external_oidc.client_unconfigured",
                                      "OIDC login client configuration is incomplete"));
    }

    std::string body;
    body.reserve(256 + code.size());
    body += "grant_type=authorization_code";
    body += "&code=" + form_encode(code);
    body += "&redirect_uri=" + form_encode(client.redirect_uri);
    body += "&client_id=" + form_encode(client.client_id);
    body += "&code_verifier=" + form_encode(pending.code_verifier);

    net::OutboundHttpPostOptions options;
    options.timeout = http_options.timeout;
    options.ca_file = http_options.ca_file;
    options.max_response_bytes =
        std::min(options.max_response_bytes, kMaxOidcTokenResponseBytes);
    switch (client.auth_method) {
        case OidcClientAuthMethod::client_secret_basic: {
            const std::string credentials =
                form_encode(client.client_id) + ":" + form_encode(bytes_as_text(client.client_secret));
            options.authorization =
                "Basic " + base64_standard(std::span<const std::byte>(
                              reinterpret_cast<const std::byte*>(credentials.data()),
                              credentials.size()));
            break;
        }
        case OidcClientAuthMethod::client_secret_post:
            body += "&client_secret=" + form_encode(bytes_as_text(client.client_secret));
            break;
        case OidcClientAuthMethod::none:
            break;
        default:
            return unexpected(login_error("external_issuer.client_auth_method_invalid",
                                          "OIDC client auth method is invalid"));
    }

    auto response = net::outbound_http_post(issuer.token_endpoint, body, options);
    if (!response.has_value()) {
        return unexpected(login_error("external_oidc.token_request_failed",
                                      "OIDC token endpoint request failed"));
    }
    if (response->status != 200) {
        return unexpected(login_error("external_oidc.token_http_status",
                                      "OIDC token endpoint returned a non-success status"));
    }
    bj::value parsed;
    try {
        parsed = bj::parse(response->body);
    } catch (...) {
        return unexpected(login_error("external_oidc.token_response_invalid",
                                      "OIDC token response is not valid JSON"));
    }
    if (!parsed.is_object()) {
        return unexpected(login_error("external_oidc.token_response_invalid",
                                      "OIDC token response is not an object"));
    }
    const auto& root = parsed.as_object();
    const auto type_it = root.find("token_type");
    if (type_it == root.end() || !type_it->value().is_string() ||
        !ascii_iequals(type_it->value().as_string(), "Bearer")) {
        return unexpected(login_error("external_oidc.token_response_invalid",
                                      "OIDC token response token_type must be Bearer"));
    }
    // access_token 是协议必填项，但本服务不使用、不落盘也不回显，只校验存在且有界。
    const auto access_it = root.find("access_token");
    if (access_it == root.end() || !access_it->value().is_string() ||
        access_it->value().as_string().empty() ||
        access_it->value().as_string().size() > (64u << 10)) {
        return unexpected(login_error("external_oidc.token_response_invalid",
                                      "OIDC token response access_token is missing or invalid"));
    }
    const auto id_it = root.find("id_token");
    if (id_it == root.end() || !id_it->value().is_string()) {
        return unexpected(login_error("external_oidc.token_response_invalid",
                                      "OIDC token response id_token is missing"));
    }
    const std::string_view id_token{id_it->value().as_string()};
    if (id_token.empty() || id_token.size() > kMaxOidcIdTokenBytes) {
        return unexpected(login_error("external_oidc.token_response_invalid",
                                      "OIDC token response id_token is out of bounds"));
    }
    return verify_oidc_id_token(id_token, issuer, pending.nonce, now_ms);
}

}  // namespace oly::api
