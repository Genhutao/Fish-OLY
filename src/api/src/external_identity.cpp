#include "oly/api/external_identity.hpp"

#include "oly/core/bytes.hpp"
#include "oly/core/hash.hpp"
#include "oly/api/oidc_discovery.hpp"
#include "oly/core/ulid.hpp"
#include "oly/net/outbound_http.hpp"

#include <boost/json.hpp>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/params.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace oly::api {
namespace {

namespace bj = boost::json;

constexpr std::uint64_t kIdentityFileVersion = 1;
constexpr std::uint64_t kIssuerFileVersion = 1;

Error ext_error(const char* code, std::string message) {
    return Error{code, std::move(message)};
}

bool visible_ascii(const std::string_view text, const std::size_t max_chars) {
    if (text.empty() || text.size() > max_chars) return false;
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        if (c < 0x21 || c > 0x7e) return false;
    }
    return true;
}

bool constant_time_equal(const std::span<const std::byte> lhs,
                         const std::span<const std::byte> rhs) {
    if (lhs.size() != rhs.size()) return false;
    volatile unsigned char diff = 0;
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        diff = static_cast<unsigned char>(
            diff | (std::to_integer<unsigned char>(lhs[i]) ^
                    std::to_integer<unsigned char>(rhs[i])));
    }
    return diff == 0;
}

std::optional<std::uint64_t> json_u64(const bj::value& value) {
    if (value.is_uint64()) return value.as_uint64();
    if (value.is_int64() && value.as_int64() >= 0) {
        return static_cast<std::uint64_t>(value.as_int64());
    }
    return std::nullopt;
}

bool key_less(const ExternalIdentity& entry, const std::string_view issuer,
              const std::string_view subject) {
    if (entry.issuer != issuer) return entry.issuer < issuer;
    return entry.subject < subject;
}

std::string replay_key(const std::string_view issuer, const std::string_view jti) {
    std::string key;
    key.reserve(issuer.size() + 1 + jti.size());
    key.append(issuer);
    key.push_back('\n');
    key.append(jti);
    return key;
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

std::optional<std::string> claim_string(const bj::object& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->value().is_string()) return std::nullopt;
    return std::string{it->value().as_string()};
}

std::optional<std::uint64_t> claim_time_seconds(const bj::object& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end()) return std::nullopt;
    return json_u64(it->value());
}

Result<std::vector<std::byte>> decode_segment(const std::string_view text) {
    auto decoded = from_base64url(text);
    if (!decoded.has_value()) {
        return unexpected(ext_error("external_assertion.malformed",
                                    "assertion segment is not valid base64url"));
    }
    return *decoded;
}

}   // namespace

bool valid_external_issuer(const std::string_view value) noexcept {
    return visible_ascii(value, kMaxExternalIssuerChars);
}

bool valid_external_subject(const std::string_view value) noexcept {
    return visible_ascii(value, kMaxExternalSubjectChars);
}

const char* oidc_client_auth_method_name(const OidcClientAuthMethod method) noexcept {
    switch (method) {
        case OidcClientAuthMethod::client_secret_basic:
            return "client_secret_basic";
        case OidcClientAuthMethod::client_secret_post:
            return "client_secret_post";
        case OidcClientAuthMethod::none:
            return "none";
    }
    return nullptr;
}

// ── 非对称断言：JWKS 公钥集（RS256/ES256）──────────────────────────────────
// 只解析验签所需的最小 JWK 子集，并直接用 OpenSSL 3 EVP 公钥存储；解析结果
// 不可变，可在多个请求线程间共享读取。任何格式偏差都 fail closed。
namespace {

struct PkeyDeleter {
    void operator()(EVP_PKEY* key) const noexcept {
        if (key != nullptr) EVP_PKEY_free(key);
    }
};
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyDeleter>;

struct ExternalJwkKey {
    std::string alg;   // "RS256" 或 "ES256"
    std::string kid;
    bool has_kid = false;
    PkeyPtr pkey;
};

constexpr std::size_t kRsaExponentMaxBytes = 8;
constexpr std::size_t kEcCoordinateBytes = 32;
constexpr std::size_t kEs256SignatureBytes = 64;

PkeyPtr make_rsa_public_key(const BIGNUM* n, const BIGNUM* e) {
    OSSL_PARAM_BLD* bld = OSSL_PARAM_BLD_new();
    if (bld == nullptr) return {};
    bool ok = OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_N, n) == 1 &&
              OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_E, e) == 1;
    OSSL_PARAM* params = ok ? OSSL_PARAM_BLD_to_param(bld) : nullptr;
    OSSL_PARAM_BLD_free(bld);
    if (params == nullptr) return {};
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr);
    EVP_PKEY* key = nullptr;
    ok = ctx != nullptr && EVP_PKEY_fromdata_init(ctx) > 0 &&
         EVP_PKEY_fromdata(ctx, &key, EVP_PKEY_PUBLIC_KEY, params) > 0;
    if (ctx != nullptr) EVP_PKEY_CTX_free(ctx);
    OSSL_PARAM_free(params);
    if (!ok) {
        if (key != nullptr) EVP_PKEY_free(key);
        return {};
    }
    return PkeyPtr(key);
}

PkeyPtr make_ec_p256_public_key(const std::array<unsigned char, 1 + 64>& point) {
    static constexpr char kGroup[] = "prime256v1";
    OSSL_PARAM_BLD* bld = OSSL_PARAM_BLD_new();
    if (bld == nullptr) return {};
    bool ok = OSSL_PARAM_BLD_push_utf8_string(
                  bld, OSSL_PKEY_PARAM_GROUP_NAME, kGroup, sizeof(kGroup) - 1) == 1 &&
              OSSL_PARAM_BLD_push_octet_string(
                  bld, OSSL_PKEY_PARAM_PUB_KEY, point.data(), point.size()) == 1;
    OSSL_PARAM* params = ok ? OSSL_PARAM_BLD_to_param(bld) : nullptr;
    OSSL_PARAM_BLD_free(bld);
    if (params == nullptr) return {};
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr);
    EVP_PKEY* key = nullptr;
    ok = ctx != nullptr && EVP_PKEY_fromdata_init(ctx) > 0 &&
         EVP_PKEY_fromdata(ctx, &key, EVP_PKEY_PUBLIC_KEY, params) > 0;
    if (ctx != nullptr) EVP_PKEY_CTX_free(ctx);
    OSSL_PARAM_free(params);
    if (ok) {
        EVP_PKEY_CTX* check = EVP_PKEY_CTX_new_from_pkey(nullptr, key, nullptr);
        ok = check != nullptr && EVP_PKEY_public_check(check) == 1;
        if (check != nullptr) EVP_PKEY_CTX_free(check);
    }
    if (!ok) {
        if (key != nullptr) EVP_PKEY_free(key);
        return {};
    }
    return PkeyPtr(key);
}

// JWS ES256 签名是 64 字节 P1363（r||s），OpenSSL 需要 DER 编码的 ECDSA-Sig-Value。
void append_der_uint(std::vector<unsigned char>& out, const unsigned char* bytes,
                     std::size_t size) {
    while (size > 0 && *bytes == 0) {
        ++bytes;
        --size;
    }
    if (size == 0) {
        out.push_back(0x02);
        out.push_back(0x01);
        out.push_back(0x00);
        return;
    }
    const bool pad = (bytes[0] & 0x80u) != 0;
    out.push_back(0x02);
    out.push_back(static_cast<unsigned char>(size + (pad ? 1 : 0)));
    if (pad) out.push_back(0x00);
    out.insert(out.end(), bytes, bytes + size);
}

bool p1363_to_der(const unsigned char* raw, std::vector<unsigned char>& der) {
    std::vector<unsigned char> body;
    body.reserve(70);
    append_der_uint(body, raw, 32);
    append_der_uint(body, raw + 32, 32);
    if (body.size() >= 0x80) return false;
    der.clear();
    der.reserve(body.size() + 2);
    der.push_back(0x30);
    der.push_back(static_cast<unsigned char>(body.size()));
    der.insert(der.end(), body.begin(), body.end());
    return true;
}

bool verify_jwk_signature(const ExternalJwkKey& key, const std::string_view signing_input,
                          const std::span<const std::byte> signature) {
    const unsigned char* sig_ptr = reinterpret_cast<const unsigned char*>(signature.data());
    std::size_t sig_len = signature.size();
    std::vector<unsigned char> der;
    if (key.alg == "ES256") {
        if (signature.size() != kEs256SignatureBytes) return false;
        if (!p1363_to_der(sig_ptr, der)) return false;
        sig_ptr = der.data();
        sig_len = der.size();
    } else {
        if (key.alg != "RS256") return false;
        const int expected = EVP_PKEY_get_size(key.pkey.get());
        if (expected <= 0 || sig_len != static_cast<std::size_t>(expected)) return false;
    }
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (ctx == nullptr) return false;
    bool ok = false;
    if (EVP_DigestVerifyInit(ctx, nullptr, EVP_sha256(), nullptr, key.pkey.get()) == 1) {
        ok = EVP_DigestVerify(
                 ctx, sig_ptr, sig_len,
                 reinterpret_cast<const unsigned char*>(signing_input.data()),
                 signing_input.size()) == 1;
    }
    EVP_MD_CTX_free(ctx);
    return ok;
}

}  // namespace

struct ExternalJwks {
    std::vector<ExternalJwkKey> keys;
};

namespace {

Result<std::shared_ptr<const ExternalJwks>> parse_external_jwks_value(const bj::value& value) {
    const auto corrupt = [](const char* detail) {
        return unexpected(ext_error("external_jwks.corrupt",
                                    std::string{"JWKS is invalid: "} + detail));
    };
    const auto key_invalid = [](const char* detail) {
        return unexpected(ext_error("external_jwks.key_invalid",
                                    std::string{"JWKS key is invalid: "} + detail));
    };
    if (!value.is_object()) return corrupt("root must be an object");
    const auto& root = value.as_object();
    const auto keys_it = root.find("keys");
    if (keys_it == root.end() || !keys_it->value().is_array()) {
        return corrupt("keys array missing");
    }
    const auto& array = keys_it->value().as_array();
    if (array.size() > kMaxExternalJwksKeys) return corrupt("too many keys");
    auto parsed = std::make_shared<ExternalJwks>();
    for (const auto& item : array) {
        if (!item.is_object()) return corrupt("key entry must be an object");
        const auto& object = item.as_object();
        std::string kid;
        bool has_kid = false;
        if (const auto kid_it = object.find("kid"); kid_it != object.end()) {
            if (!kid_it->value().is_string()) return corrupt("kid must be a string");
            kid = std::string{kid_it->value().as_string()};
            if (!visible_ascii(kid, kMaxExternalKidChars)) return corrupt("kid is invalid");
            has_kid = true;
        }
        if (const auto use_it = object.find("use"); use_it != object.end()) {
            if (!use_it->value().is_string()) return corrupt("use must be a string");
            if (std::string_view{use_it->value().as_string()} != "sig") continue;
        }
        if (const auto ops_it = object.find("key_ops"); ops_it != object.end()) {
            if (!ops_it->value().is_array()) return corrupt("key_ops must be an array");
            bool can_verify = false;
            for (const auto& op : ops_it->value().as_array()) {
                if (!op.is_string()) return corrupt("key_ops entries must be strings");
                if (std::string_view{op.as_string()} == "verify") can_verify = true;
            }
            if (!can_verify) continue;
        }
        std::string claimed_alg;
        if (const auto alg_it = object.find("alg"); alg_it != object.end()) {
            if (!alg_it->value().is_string()) return corrupt("alg must be a string");
            claimed_alg = std::string{alg_it->value().as_string()};
            if (claimed_alg != "RS256" && claimed_alg != "ES256") continue;
        }
        const auto kty_it = object.find("kty");
        if (kty_it == object.end() || !kty_it->value().is_string()) {
            return corrupt("kty missing");
        }
        const std::string_view kty{kty_it->value().as_string()};
        ExternalJwkKey key;
        if (kty == "RSA") {
            if (!claimed_alg.empty() && claimed_alg != "RS256") continue;
            const auto n_it = object.find("n");
            const auto e_it = object.find("e");
            if (n_it == object.end() || !n_it->value().is_string() || e_it == object.end() ||
                !e_it->value().is_string()) {
                return key_invalid("RSA key requires n and e");
            }
            const auto n_raw = from_base64url(std::string_view{n_it->value().as_string()});
            const auto e_raw = from_base64url(std::string_view{e_it->value().as_string()});
            if (!n_raw.has_value() || !e_raw.has_value() || n_raw->empty() ||
                n_raw->size() > 513 || e_raw->empty() ||
                e_raw->size() > kRsaExponentMaxBytes) {
                return key_invalid("RSA parameters are malformed");
            }
            BIGNUM* n = BN_bin2bn(reinterpret_cast<const unsigned char*>(n_raw->data()),
                                  static_cast<int>(n_raw->size()), nullptr);
            BIGNUM* e = BN_bin2bn(reinterpret_cast<const unsigned char*>(e_raw->data()),
                                  static_cast<int>(e_raw->size()), nullptr);
            if (n == nullptr || e == nullptr) {
                if (n != nullptr) BN_free(n);
                if (e != nullptr) BN_free(e);
                return key_invalid("RSA parameters are malformed");
            }
            const int bits = BN_num_bits(n);
            const bool e_ok = BN_is_odd(e) && BN_num_bits(e) >= 2;
            if (bits < static_cast<int>(kMinExternalRsaBits) ||
                bits > static_cast<int>(kMaxExternalRsaBits) || !e_ok) {
                BN_free(n);
                BN_free(e);
                return key_invalid("RSA modulus or exponent is outside the accepted range");
            }
            key.pkey = make_rsa_public_key(n, e);
            BN_free(n);
            BN_free(e);
            if (!key.pkey) return key_invalid("RSA public key could not be constructed");
            key.alg = "RS256";
        } else if (kty == "EC") {
            const auto crv_it = object.find("crv");
            if (crv_it == object.end() || !crv_it->value().is_string()) {
                return key_invalid("EC key requires crv");
            }
            if (std::string_view{crv_it->value().as_string()} != "P-256") continue;
            if (!claimed_alg.empty() && claimed_alg != "ES256") continue;
            const auto x_it = object.find("x");
            const auto y_it = object.find("y");
            if (x_it == object.end() || !x_it->value().is_string() || y_it == object.end() ||
                !y_it->value().is_string()) {
                return key_invalid("EC key requires x and y");
            }
            const auto x_raw = from_base64url(std::string_view{x_it->value().as_string()});
            const auto y_raw = from_base64url(std::string_view{y_it->value().as_string()});
            if (!x_raw.has_value() || !y_raw.has_value() ||
                x_raw->size() != kEcCoordinateBytes || y_raw->size() != kEcCoordinateBytes) {
                return key_invalid("EC coordinates are malformed");
            }
            std::array<unsigned char, 1 + 64> point{};
            point[0] = 0x04;
            std::memcpy(point.data() + 1, x_raw->data(), kEcCoordinateBytes);
            std::memcpy(point.data() + 1 + kEcCoordinateBytes, y_raw->data(),
                        kEcCoordinateBytes);
            key.pkey = make_ec_p256_public_key(point);
            if (!key.pkey) return key_invalid("EC public key is not a valid P-256 point");
            key.alg = "ES256";
        } else {
            return unexpected(ext_error("external_jwks.unsupported_key",
                                        "JWKS contains an unsupported key type"));
        }
        if (has_kid) {
            for (const auto& existing : parsed->keys) {
                if (existing.has_kid && existing.kid == kid) {
                    return unexpected(ext_error("external_jwks.duplicate_kid",
                                                "JWKS contains duplicate key ids"));
                }
            }
        }
        key.kid = std::move(kid);
        key.has_kid = has_kid;
        parsed->keys.push_back(std::move(key));
    }
    if (parsed->keys.empty()) {
        return unexpected(ext_error("external_jwks.empty",
                                    "JWKS contains no usable signature keys"));
    }
    return std::shared_ptr<const ExternalJwks>(std::move(parsed));
}

}  // namespace

Result<std::shared_ptr<const ExternalJwks>> parse_external_jwks(const std::string_view json_text) {
    if (json_text.empty() || json_text.size() > kMaxExternalJwksBytes) {
        return unexpected(ext_error("external_jwks.corrupt", "JWKS size out of bounds"));
    }
    bj::value parsed;
    try {
        std::string text{json_text};
        parsed = bj::parse(text);
    } catch (...) {
        return unexpected(ext_error("external_jwks.corrupt", "JWKS is not valid JSON"));
    }
    return parse_external_jwks_value(parsed);
}

namespace {

Result<std::shared_ptr<const ExternalJwks>> load_external_jwks_file(
    const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return unexpected(ext_error("external_jwks.unreadable",
                                    "JWKS file is not a readable regular file"));
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        return unexpected(ext_error("external_jwks.unreadable", "JWKS file size unreadable"));
    }
    if (size > kMaxExternalJwksFileBytes) {
        return unexpected(ext_error("external_jwks.too_large", "JWKS file exceeds size limit"));
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) return unexpected(ext_error("external_jwks.unreadable", "JWKS file unreadable"));
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) return unexpected(ext_error("external_jwks.unreadable", "JWKS file unreadable"));
    return parse_external_jwks(text);
}

}  // namespace

struct ExternalIdentityDirectory::Impl {
    std::atomic<std::shared_ptr<const std::vector<ExternalIdentity>>> entries{
        std::make_shared<const std::vector<ExternalIdentity>>()};
};

ExternalIdentityDirectory::ExternalIdentityDirectory() : impl_(std::make_unique<Impl>()) {}
ExternalIdentityDirectory::~ExternalIdentityDirectory() = default;

std::optional<PrincipalId> ExternalIdentityDirectory::resolve(
    const std::string_view issuer, const std::string_view subject) const {
    const auto entry = find(issuer, subject);
    return entry.has_value() ? std::optional<PrincipalId>{entry->principal} : std::nullopt;
}

std::optional<ExternalIdentity> ExternalIdentityDirectory::find(
    const std::string_view issuer, const std::string_view subject) const {
    const auto current = impl_->entries.load(std::memory_order_acquire);
    const auto it = std::lower_bound(
        current->begin(), current->end(),
        std::pair<std::string_view, std::string_view>{issuer, subject},
        [](const ExternalIdentity& entry, const std::pair<std::string_view, std::string_view>& key) {
            return key_less(entry, key.first, key.second);
        });
    if (it == current->end() || it->issuer != issuer || it->subject != subject) {
        return std::nullopt;
    }
    return *it;
}

Result<ExternalIdentityDirectory::BindOutcome> ExternalIdentityDirectory::bind(
    std::string issuer, std::string subject, const PrincipalId principal,
    const std::uint64_t now_ms) {
    if (!valid_external_issuer(issuer)) {
        return unexpected(ext_error("external_identity.issuer_invalid",
                                    "issuer must be 1..256 visible ASCII characters"));
    }
    if (!valid_external_subject(subject)) {
        return unexpected(ext_error("external_identity.subject_invalid",
                                    "subject must be 1..255 visible ASCII characters"));
    }
    if (principal.is_nil()) {
        return unexpected(ext_error("external_identity.principal_invalid",
                                    "principal must be a non-nil ULID"));
    }
    for (;;) {
        auto current = impl_->entries.load(std::memory_order_acquire);
        const auto it = std::lower_bound(
            current->begin(), current->end(),
            std::pair<std::string_view, std::string_view>{issuer, subject},
            [](const ExternalIdentity& entry,
               const std::pair<std::string_view, std::string_view>& key) {
                return key_less(entry, key.first, key.second);
            });
        if (it != current->end() && it->issuer == issuer && it->subject == subject) {
            if (it->principal != principal) {
                return unexpected(ext_error("external_identity.conflict",
                                            "external identity is bound to another principal"));
            }
            return BindOutcome{*it, false};
        }
        if (current->size() >= kMaxExternalIdentities) {
            return unexpected(ext_error("external_identity.capacity",
                                        "external identity directory is full"));
        }
        auto next = std::make_shared<std::vector<ExternalIdentity>>(*current);
        ExternalIdentity entry{issuer, subject, principal, now_ms};
        const auto position = next->begin() + (it - current->begin());
        const auto inserted = next->insert(position, std::move(entry));
        const ExternalIdentity copy = *inserted;
        std::shared_ptr<const std::vector<ExternalIdentity>> published = std::move(next);
        if (impl_->entries.compare_exchange_weak(current, published, std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
            return BindOutcome{copy, true};
        }
    }
}

Result<ExternalIdentity> ExternalIdentityDirectory::revoke(const std::string_view issuer,
                                                           const std::string_view subject) {
    if (!valid_external_issuer(issuer)) {
        return unexpected(ext_error("external_identity.issuer_invalid",
                                    "issuer must be 1..256 visible ASCII characters"));
    }
    if (!valid_external_subject(subject)) {
        return unexpected(ext_error("external_identity.subject_invalid",
                                    "subject must be 1..255 visible ASCII characters"));
    }
    for (;;) {
        auto current = impl_->entries.load(std::memory_order_acquire);
        const auto it = std::lower_bound(
            current->begin(), current->end(),
            std::pair<std::string_view, std::string_view>{issuer, subject},
            [](const ExternalIdentity& entry,
               const std::pair<std::string_view, std::string_view>& key) {
                return key_less(entry, key.first, key.second);
            });
        if (it == current->end() || it->issuer != issuer || it->subject != subject) {
            return unexpected(ext_error("external_identity.not_found",
                                        "external identity is not bound"));
        }
        const ExternalIdentity removed = *it;
        auto next = std::make_shared<std::vector<ExternalIdentity>>(*current);
        next->erase(next->begin() + (it - current->begin()));
        std::shared_ptr<const std::vector<ExternalIdentity>> published = std::move(next);
        if (impl_->entries.compare_exchange_weak(current, published, std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {
            return removed;
        }
    }
}

Result<void> ExternalIdentityDirectory::replace_entries(std::vector<ExternalIdentity> entries) {
    if (entries.size() > kMaxExternalIdentities) {
        return unexpected(ext_error("external_identity.capacity",
                                    "external identity directory is full"));
    }
    for (auto& entry : entries) {
        if (!valid_external_issuer(entry.issuer)) {
            return unexpected(ext_error("external_identity.corrupt",
                                        "issuer is invalid"));
        }
        if (!valid_external_subject(entry.subject)) {
            return unexpected(ext_error("external_identity.corrupt",
                                        "subject is invalid"));
        }
        if (entry.principal.is_nil()) {
            return unexpected(ext_error("external_identity.corrupt",
                                        "principal is invalid"));
        }
    }
    std::sort(entries.begin(), entries.end(),
              [](const ExternalIdentity& lhs, const ExternalIdentity& rhs) {
                  if (lhs.issuer != rhs.issuer) return lhs.issuer < rhs.issuer;
                  return lhs.subject < rhs.subject;
              });
    for (std::size_t i = 1; i < entries.size(); ++i) {
        if (entries[i - 1].issuer == entries[i].issuer &&
            entries[i - 1].subject == entries[i].subject) {
            return unexpected(ext_error("external_identity.corrupt",
                                        "duplicate external identity binding"));
        }
    }
    impl_->entries.store(std::make_shared<const std::vector<ExternalIdentity>>(std::move(entries)),
                         std::memory_order_release);
    return {};
}

std::vector<ExternalIdentity> ExternalIdentityDirectory::entries() const {
    const auto current = impl_->entries.load(std::memory_order_acquire);
    return *current;
}

std::size_t ExternalIdentityDirectory::size() const noexcept {
    return impl_->entries.load(std::memory_order_acquire)->size();
}

namespace {

bool valid_oidc_runtime_url(const std::string_view text, const std::size_t max_chars) {
    if (text.empty() || text.size() > max_chars) return false;
    if (text.find('#') != std::string_view::npos) return false;
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        if (c <= 0x20 || c >= 0x7f) return false;
    }
    return net::parse_outbound_url(text).has_value();
}

// Runtime validation (allow_unresolved_discovery=false): every issuer has exactly one
// usable key source (secret or JWKS), including discovery issuers after resolution.
// Config-load validation (true): discovery entries may carry only the source URL.
Result<void> validate_issuer_list(const std::span<const ExternalIssuer> issuers,
                                  const bool allow_unresolved_discovery) {
    if (issuers.size() > kMaxExternalIssuers) {
        return unexpected(ext_error("external_issuer.too_many",
                                    "too many trusted external issuers"));
    }
    for (std::size_t i = 0; i < issuers.size(); ++i) {
        const auto& issuer = issuers[i];
        if (!valid_external_issuer(issuer.issuer)) {
            return unexpected(ext_error("external_issuer.issuer_invalid",
                                        "issuer must be 1..256 visible ASCII characters"));
        }
        if (!visible_ascii(issuer.audience, kMaxExternalIssuerChars)) {
            return unexpected(ext_error("external_issuer.audience_invalid",
                                        "audience must be 1..256 visible ASCII characters"));
        }
        const bool has_secret = !issuer.secret.empty();
        const bool has_jwks = issuer.jwks != nullptr;
        const bool has_discovery = !issuer.oidc_discovery_url.empty();
        if (has_discovery) {
            if (has_secret || !issuer.jwks_file.empty()) {
                return unexpected(ext_error("external_issuer.key_material_invalid",
                                            "OIDC discovery issuer must not carry local keys"));
            }
            if (!allow_unresolved_discovery && !has_jwks) {
                return unexpected(ext_error("external_issuer.key_material_invalid",
                                            "discovery issuer has no resolved JWKS"));
            }
        } else if (has_secret == has_jwks) {
            return unexpected(ext_error("external_issuer.key_material_invalid",
                                        "issuer must configure exactly one of secret or JWKS"));
        }
        if (has_secret && (issuer.secret.size() < kMinExternalSecretBytes ||
                           issuer.secret.size() > kMaxExternalSecretBytes)) {
            return unexpected(ext_error("external_issuer.secret_invalid",
                                        "issuer secret must be 32..64 bytes"));
        }
        if (has_jwks && issuer.jwks->keys.empty()) {
            return unexpected(ext_error("external_issuer.key_material_invalid",
                                        "issuer JWKS must contain at least one key"));
        }
        if (issuer.oidc_client.has_value()) {
            const auto& client = *issuer.oidc_client;
            if (!has_discovery) {
                return unexpected(ext_error("external_issuer.oidc_client_invalid",
                                            "oidc_client requires oidc_discovery_url"));
            }
            if (!visible_ascii(client.client_id, kMaxOidcClientIdChars)) {
                return unexpected(ext_error(
                    "external_issuer.client_id_invalid",
                    "OIDC client_id must be 1..256 visible ASCII characters"));
            }
            if (!valid_oidc_runtime_url(client.redirect_uri, net::kMaxOutboundUrlChars)) {
                return unexpected(ext_error("external_issuer.redirect_uri_invalid",
                                            "OIDC redirect_uri is invalid"));
            }
            if (oidc_client_auth_method_name(client.auth_method) == nullptr) {
                return unexpected(ext_error("external_issuer.client_auth_method_invalid",
                                            "OIDC client auth method is invalid"));
            }
            if (client.auth_method == OidcClientAuthMethod::none) {
                if (!client.client_secret.empty()) {
                    return unexpected(ext_error(
                        "external_issuer.client_secret_invalid",
                        "public OIDC client (auth_method none) must not carry a secret"));
                }
            } else if (client.client_secret.size() < kMinOidcClientSecretBytes ||
                       client.client_secret.size() > kMaxOidcClientSecretBytes) {
                return unexpected(ext_error("external_issuer.client_secret_invalid",
                                            "OIDC client secret must be 16..128 bytes"));
            }
            if (!allow_unresolved_discovery &&
                (!valid_oidc_runtime_url(issuer.authorization_endpoint,
                                         net::kMaxOutboundUrlChars) ||
                 !valid_oidc_runtime_url(issuer.token_endpoint,
                                         net::kMaxOutboundUrlChars))) {
                return unexpected(ext_error(
                    "external_issuer.oidc_endpoints_unavailable",
                    "OIDC login issuer has no resolved authorization/token endpoints"));
            }
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (issuers[j].issuer == issuer.issuer) {
                return unexpected(ext_error("external_issuer.duplicate",
                                            "duplicate trusted external issuer"));
            }
        }
    }
    return {};
}

}  // namespace

Result<void> validate_external_issuers(const std::span<const ExternalIssuer> issuers) {
    return validate_issuer_list(issuers, /*allow_unresolved_discovery=*/false);
}

Result<std::vector<ExternalIdentity>> load_external_identity_file(
    const std::filesystem::path& path) {
    std::error_code ec;
    const auto exists = std::filesystem::exists(path, ec);
    if (ec) {
        return unexpected(ext_error("external_identity.unreadable",
                                    "identity store cannot be inspected"));
    }
    if (!exists) return std::vector<ExternalIdentity>{};
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return unexpected(ext_error("external_identity.unreadable",
                                    "identity store is not a regular file"));
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        return unexpected(ext_error("external_identity.unreadable",
                                    "identity store size cannot be read"));
    }
    if (size > kMaxExternalIdentityFileBytes) {
        return unexpected(ext_error("external_identity.too_large",
                                    "identity store exceeds size limit"));
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return unexpected(ext_error("external_identity.unreadable",
                                    "identity store cannot be opened"));
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        return unexpected(ext_error("external_identity.unreadable",
                                    "identity store read failed"));
    }
    const auto corrupt = [](const char* detail) {
        return unexpected(ext_error("external_identity.corrupt",
                                    std::string{"identity store is invalid: "} + detail));
    };
    bj::value parsed;
    try {
        parsed = bj::parse(text);
    } catch (...) {
        return corrupt("malformed JSON");
    }
    if (!parsed.is_object()) return corrupt("root must be an object");
    const auto& root = parsed.as_object();
    const auto version_it = root.find("version");
    const auto identities_it = root.find("identities");
    if (version_it == root.end() || identities_it == root.end()) {
        return corrupt("missing version or identities");
    }
    const auto version = json_u64(version_it->value());
    if (!version.has_value() || *version != kIdentityFileVersion) {
        return corrupt("unsupported version");
    }
    if (!identities_it->value().is_array()) return corrupt("identities must be an array");
    const auto& array = identities_it->value().as_array();
    if (array.size() > kMaxExternalIdentities) return corrupt("too many records");
    std::vector<ExternalIdentity> out;
    out.reserve(array.size());
    for (const auto& item : array) {
        if (!item.is_object()) return corrupt("identity must be an object");
        const auto& object = item.as_object();
        const auto issuer_it = object.find("issuer");
        const auto subject_it = object.find("subject");
        const auto principal_it = object.find("principal");
        const auto bound_it = object.find("bound_at_ms");
        if (issuer_it == object.end() || !issuer_it->value().is_string()) {
            return corrupt("issuer missing");
        }
        if (subject_it == object.end() || !subject_it->value().is_string()) {
            return corrupt("subject missing");
        }
        if (principal_it == object.end() || !principal_it->value().is_string()) {
            return corrupt("principal missing");
        }
        if (bound_it == object.end()) return corrupt("bound_at_ms missing");
        const auto bound = json_u64(bound_it->value());
        if (!bound.has_value()) return corrupt("bound_at_ms invalid");
        ExternalIdentity entry;
        entry.issuer = std::string{issuer_it->value().as_string()};
        entry.subject = std::string{subject_it->value().as_string()};
        if (!valid_external_issuer(entry.issuer)) return corrupt("issuer invalid");
        if (!valid_external_subject(entry.subject)) return corrupt("subject invalid");
        const auto principal = PrincipalId::from_string(principal_it->value().as_string());
        if (!principal.has_value() || principal->is_nil()) return corrupt("principal invalid");
        entry.principal = *principal;
        entry.bound_at_ms = *bound;
        out.push_back(std::move(entry));
    }
    std::sort(out.begin(), out.end(),
              [](const ExternalIdentity& lhs, const ExternalIdentity& rhs) {
                  if (lhs.issuer != rhs.issuer) return lhs.issuer < rhs.issuer;
                  return lhs.subject < rhs.subject;
              });
    for (std::size_t i = 1; i < out.size(); ++i) {
        if (out[i - 1].issuer == out[i].issuer && out[i - 1].subject == out[i].subject) {
            return corrupt("duplicate binding");
        }
    }
    return out;
}

Result<void> save_external_identity_file(const std::filesystem::path& path,
                                         std::vector<ExternalIdentity> entries) {
    if (path.empty()) {
        return unexpected(ext_error("external_identity.write_failed",
                                    "identity store path is empty"));
    }
    if (entries.size() > kMaxExternalIdentities) {
        return unexpected(ext_error("external_identity.write_failed",
                                    "identity store exceeds record limit"));
    }
    std::sort(entries.begin(), entries.end(),
              [](const ExternalIdentity& lhs, const ExternalIdentity& rhs) {
                  if (lhs.issuer != rhs.issuer) return lhs.issuer < rhs.issuer;
                  return lhs.subject < rhs.subject;
              });
    for (std::size_t i = 1; i < entries.size(); ++i) {
        if (entries[i - 1].issuer == entries[i].issuer &&
            entries[i - 1].subject == entries[i].subject) {
            return unexpected(ext_error("external_identity.write_failed",
                                        "duplicate external identity binding"));
        }
    }
    bj::array array;
    array.reserve(entries.size());
    for (const auto& entry : entries) {
        bj::object item;
        item["issuer"] = entry.issuer;
        item["subject"] = entry.subject;
        item["principal"] = entry.principal.str();
        item["bound_at_ms"] = entry.bound_at_ms;
        array.push_back(std::move(item));
    }
    bj::object root;
    root["version"] = kIdentityFileVersion;
    root["identities"] = std::move(array);
    std::string text;
    try {
        text = bj::serialize(root);
    } catch (...) {
        return unexpected(ext_error("external_identity.write_failed",
                                    "identity store serialization failed"));
    }
    const auto parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return unexpected(ext_error("external_identity.write_failed",
                                        "identity store directory unavailable"));
        }
    }
    const auto temp =
        path.parent_path() / (path.filename().string() + ".tmp-" + UlidFactory{}.next().str());
    const auto fail = [&]() {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        return unexpected(ext_error("external_identity.write_failed",
                                    "identity store write failed"));
    };
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return fail();
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) return fail();
    }
#if defined(_WIN32)
    const int fd = _wopen(temp.c_str(), _O_WRONLY | _O_BINARY);
    if (fd < 0) return fail();
    const int synced = _commit(fd);
    _close(fd);
    if (synced != 0) return fail();
#else
    (void)::chmod(temp.c_str(), S_IRUSR | S_IWUSR);
    const int fd = ::open(temp.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail();
    const int synced = ::fsync(fd);
    ::close(fd);
    if (synced != 0) return fail();
#endif
#if defined(_WIN32)
    if (MoveFileExW(temp.c_str(), path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        return fail();
    }
#else
    std::error_code ec;
    std::filesystem::rename(temp, path, ec);
    if (ec) return fail();
#endif
#if !defined(_WIN32)
    if (!parent.empty()) {
        const int dfd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            (void)::fsync(dfd);
            ::close(dfd);
        }
    }
#endif
    return {};
}

Result<std::vector<ExternalIssuer>> load_external_issuer_file(
    const std::filesystem::path& path) {
    const auto fail = [](const char* code, const char* message) {
        return unexpected(ext_error(code, message));
    };
    if (path.empty()) {
        return fail("external_issuer.file_unreadable", "issuer configuration path is empty");
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return fail("external_issuer.file_unreadable",
                    "issuer configuration is not a readable regular file");
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        return fail("external_issuer.file_unreadable", "issuer configuration size unreadable");
    }
    if (size > kMaxExternalIssuerFileBytes) {
        return fail("external_issuer.file_too_large", "issuer configuration too large");
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) return fail("external_issuer.file_unreadable", "issuer configuration unreadable");
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) return fail("external_issuer.file_unreadable", "issuer configuration unreadable");
    const auto corrupt = [](const char* detail) {
        return unexpected(ext_error("external_issuer.file_corrupt",
                                    std::string{"issuer configuration is invalid: "} + detail));
    };
    bj::value parsed;
    try {
        parsed = bj::parse(text);
    } catch (...) {
        return corrupt("malformed JSON");
    }
    if (!parsed.is_object()) return corrupt("root must be an object");
    const auto& root = parsed.as_object();
    if (root.size() != 2 || !root.contains("version") || !root.contains("issuers")) {
        return corrupt("root must contain exactly version and issuers");
    }
    const auto version = json_u64(root.at("version"));
    if (!version.has_value() || *version < kIssuerFileVersion || *version > 4) {
        return corrupt("unsupported version");
    }
    const auto is_v1 = *version == kIssuerFileVersion;
    const auto is_v3 = *version == 3;
    const auto is_v4 = *version == 4;
    if (!root.at("issuers").is_array()) return corrupt("issuers must be an array");
    const auto& array = root.at("issuers").as_array();
    if (array.size() > kMaxExternalIssuers) {
        return fail("external_issuer.too_many", "too many trusted external issuers");
    }
    std::vector<ExternalIssuer> out;
    out.reserve(array.size());
    for (const auto& item : array) {
        if (!item.is_object()) return corrupt("issuer entry must be an object");
        const auto& object = item.as_object();
        if (!object.contains("issuer") || !object.contains("audience") ||
            !object.at("issuer").is_string() || !object.at("audience").is_string()) {
            return corrupt("issuer entry must contain string issuer and audience");
        }
        const bool has_secret = object.contains("secret_hex");
        const bool has_jwks = object.contains("jwks");
        const bool has_jwks_file = object.contains("jwks_file");
        const bool has_oidc = object.contains("oidc_discovery_url");
        const bool has_client = object.contains("oidc_client");
        const int sources = static_cast<int>(has_secret) + static_cast<int>(has_jwks) +
                            static_cast<int>(has_jwks_file) + static_cast<int>(has_oidc);
        if (is_v1) {
            if (object.size() != 3 || !has_secret || has_client) {
                return corrupt("issuer entry must contain exactly issuer, audience and secret_hex");
            }
        } else if (!is_v4) {
            if (object.size() != 3 || sources != 1 || has_client) {
                return corrupt(
                    "issuer entry must contain issuer, audience and exactly one key source");
            }
            if (has_oidc && !is_v3) {
                return corrupt("oidc_discovery_url requires issuer configuration version 3");
            }
        } else {
            const std::size_t expected = has_client ? 4u : 3u;
            if (object.size() != expected || sources != 1) {
                return corrupt(
                    "issuer entry must contain issuer, audience, exactly one key source and optional oidc_client");
            }
            if (has_client && !has_oidc) {
                return corrupt("oidc_client requires oidc_discovery_url");
            }
        }
        ExternalIssuer issuer;
        issuer.issuer = std::string{object.at("issuer").as_string()};
        issuer.audience = std::string{object.at("audience").as_string()};
        if (has_secret) {
            if (!object.at("secret_hex").is_string()) {
                return corrupt("issuer secret_hex must be a string");
            }
            const auto raw = from_hex(object.at("secret_hex").as_string());
            if (!raw.has_value()) {
                return corrupt("issuer secret_hex is not valid hexadecimal");
            }
            issuer.secret = *raw;
        } else if (has_jwks) {
            if (!object.at("jwks").is_object()) return corrupt("issuer jwks must be an object");
            auto parsed_jwks = parse_external_jwks_value(object.at("jwks"));
            if (!parsed_jwks.has_value()) return unexpected(parsed_jwks.error());
            issuer.jwks = std::move(*parsed_jwks);
        } else if (has_jwks_file) {
            if (!object.at("jwks_file").is_string()) {
                return corrupt("issuer jwks_file must be a string");
            }
            const std::string raw_path{object.at("jwks_file").as_string()};
            if (raw_path.empty() || raw_path.size() > 4096 ||
                raw_path.find('\0') != std::string::npos) {
                return corrupt("issuer jwks_file path is invalid");
            }
            std::filesystem::path resolved{raw_path};
            if (resolved.is_relative()) resolved = path.parent_path() / resolved;
            resolved = resolved.lexically_normal();
            auto loaded_jwks = load_external_jwks_file(resolved);
            if (!loaded_jwks.has_value()) return unexpected(loaded_jwks.error());
            issuer.jwks = std::move(*loaded_jwks);
            issuer.jwks_file = resolved;
        } else {
            if (!object.at("oidc_discovery_url").is_string()) {
                return corrupt("issuer oidc_discovery_url must be a string");
            }
            const std::string raw_url{object.at("oidc_discovery_url").as_string()};
            if (raw_url.empty() || raw_url.size() > net::kMaxOutboundUrlChars) {
                return fail("external_issuer.oidc_discovery_url_invalid",
                            "issuer oidc_discovery_url is invalid");
            }
            auto parsed_url = net::parse_outbound_url(raw_url);
            if (!parsed_url.has_value()) {
                return fail("external_issuer.oidc_discovery_url_invalid",
                            "issuer oidc_discovery_url is invalid");
            }
            issuer.oidc_discovery_url = raw_url;
        }
        if (has_client) {
            if (!object.at("oidc_client").is_object()) {
                return fail("external_issuer.oidc_client_invalid",
                            "issuer oidc_client must be an object");
            }
            const auto& client = object.at("oidc_client").as_object();
            for (const auto& field : client) {
                const std::string_view key{field.key()};
                if (key != "client_id" && key != "auth_method" &&
                    key != "client_secret_hex" && key != "redirect_uri") {
                    return fail("external_issuer.oidc_client_invalid",
                                "issuer oidc_client contains an unknown field");
                }
            }
            if (!client.contains("client_id") || !client.contains("auth_method") ||
                !client.contains("redirect_uri") || !client.at("client_id").is_string() ||
                !client.at("auth_method").is_string() ||
                !client.at("redirect_uri").is_string()) {
                return fail(
                    "external_issuer.oidc_client_invalid",
                    "issuer oidc_client requires string client_id, auth_method and redirect_uri");
            }
            ExternalOidcClient parsed_client;
            parsed_client.client_id = std::string{client.at("client_id").as_string()};
            parsed_client.redirect_uri = std::string{client.at("redirect_uri").as_string()};
            const std::string_view auth_method{client.at("auth_method").as_string()};
            if (auth_method == "client_secret_basic") {
                parsed_client.auth_method = OidcClientAuthMethod::client_secret_basic;
            } else if (auth_method == "client_secret_post") {
                parsed_client.auth_method = OidcClientAuthMethod::client_secret_post;
            } else if (auth_method == "none") {
                parsed_client.auth_method = OidcClientAuthMethod::none;
            } else {
                return fail("external_issuer.client_auth_method_invalid",
                            "issuer oidc_client auth_method must be client_secret_basic, "
                            "client_secret_post or none");
            }
            const bool has_client_secret = client.contains("client_secret_hex");
            if (parsed_client.auth_method == OidcClientAuthMethod::none) {
                if (has_client_secret) {
                    return fail("external_issuer.client_secret_invalid",
                                "issuer oidc_client auth_method none must omit client_secret_hex");
                }
            } else {
                if (!has_client_secret || !client.at("client_secret_hex").is_string()) {
                    return fail(
                        "external_issuer.client_secret_invalid",
                        "issuer oidc_client requires client_secret_hex for confidential clients");
                }
                const auto raw = from_hex(client.at("client_secret_hex").as_string());
                if (!raw.has_value()) {
                    return fail("external_issuer.client_secret_invalid",
                                "issuer oidc_client client_secret_hex is not valid hexadecimal");
                }
                parsed_client.client_secret = *raw;
            }
            issuer.oidc_client = std::move(parsed_client);
        }
        out.push_back(std::move(issuer));
    }
    auto validated = validate_issuer_list(out, /*allow_unresolved_discovery=*/true);
    if (!validated.has_value()) return unexpected(validated.error());
    return out;
}

Result<VerifiedExternalAssertion> verify_external_assertion(
    const std::string_view assertion, const std::span<const ExternalIssuer> issuers,
    const std::uint64_t now_ms) {
    const auto malformed = [](const char* detail) {
        return unexpected(ext_error("external_assertion.malformed", detail));
    };
    const auto claims_invalid = [](const char* detail) {
        return unexpected(ext_error("external_assertion.claims_invalid", detail));
    };
    if (assertion.empty() || assertion.size() > kMaxAssertionBytes) {
        return malformed("assertion size out of bounds");
    }
    const auto dot1 = assertion.find('.');
    const auto dot2 = dot1 == std::string_view::npos ? std::string_view::npos
                                                     : assertion.find('.', dot1 + 1);
    if (dot1 == std::string_view::npos || dot2 == std::string_view::npos ||
        assertion.find('.', dot2 + 1) != std::string_view::npos) {
        return malformed("assertion must have three compact segments");
    }
    const auto header_seg = assertion.substr(0, dot1);
    const auto payload_seg = assertion.substr(dot1 + 1, dot2 - dot1 - 1);
    const auto signature_seg = assertion.substr(dot2 + 1);
    if (header_seg.empty() || payload_seg.empty() || signature_seg.empty() ||
        header_seg.size() > 1024 || payload_seg.size() > 6144 || signature_seg.size() > 2048) {
        return malformed("assertion segment missing or too large");
    }
    const auto header_raw = decode_segment(header_seg);
    if (!header_raw.has_value()) return unexpected(header_raw.error());
    const auto payload_raw = decode_segment(payload_seg);
    if (!payload_raw.has_value()) return unexpected(payload_raw.error());
    const auto signature_raw = decode_segment(signature_seg);
    if (!signature_raw.has_value()) return unexpected(signature_raw.error());

    const auto parse_json = [&](const std::vector<std::byte>& raw) -> std::optional<bj::object> {
        try {
            std::string text(reinterpret_cast<const char*>(raw.data()), raw.size());
            auto value = bj::parse(text);
            if (!value.is_object()) return std::nullopt;
            return std::move(value.as_object());
        } catch (...) {
            return std::nullopt;
        }
    };
    auto header = parse_json(*header_raw);
    if (!header.has_value()) return malformed("header is not a JSON object");
    const auto alg_it = header->find("alg");
    if (alg_it == header->end() || !alg_it->value().is_string()) {
        return malformed("assertion alg missing");
    }
    const std::string_view alg{alg_it->value().as_string()};
    if (alg != "HS256" && alg != "RS256" && alg != "ES256") {
        return malformed("assertion alg is not supported");
    }
    if (const auto typ_it = header->find("typ"); typ_it != header->end()) {
        if (!typ_it->value().is_string() ||
            !ascii_iequals(typ_it->value().as_string(), "JWT")) {
            return malformed("assertion typ must be JWT");
        }
    }
    if (header->contains("crit")) {
        return malformed("critical header extensions are not supported");
    }
    std::string kid;
    bool has_kid = false;
    if (const auto kid_it = header->find("kid"); kid_it != header->end()) {
        if (!kid_it->value().is_string()) return malformed("assertion kid must be a string");
        kid = std::string{kid_it->value().as_string()};
        if (!visible_ascii(kid, kMaxExternalKidChars)) {
            return malformed("assertion kid is invalid");
        }
        has_kid = true;
    }

    auto payload = parse_json(*payload_raw);
    if (!payload.has_value()) return malformed("payload is not a JSON object");
    const auto issuer_claim = claim_string(*payload, "iss");
    if (!issuer_claim.has_value() || !valid_external_issuer(*issuer_claim)) {
        return claims_invalid("iss claim missing or invalid");
    }
    const ExternalIssuer* trusted = nullptr;
    for (const auto& candidate : issuers) {
        if (candidate.issuer == *issuer_claim) {
            trusted = &candidate;
            break;
        }
    }
    if (trusted == nullptr) {
        return unexpected(ext_error("external_assertion.issuer_unknown",
                                    "assertion issuer is not trusted"));
    }
    std::string signing_input;
    signing_input.reserve(dot2);
    signing_input.append(header_seg);
    signing_input.push_back('.');
    signing_input.append(payload_seg);
    if (alg == "HS256") {
        if (trusted->secret.empty()) {
            return unexpected(ext_error("external_assertion.algorithm_mismatch",
                                        "assertion algorithm does not match the issuer key"));
        }
        const auto expected = hmac_sha256(
            trusted->secret,
            std::span<const std::byte>(reinterpret_cast<const std::byte*>(signing_input.data()),
                                       signing_input.size()));
        if (signature_raw->size() != expected.size() ||
            !constant_time_equal(*signature_raw,
                                 std::span<const std::byte>(expected.data(), expected.size()))) {
            return unexpected(ext_error("external_assertion.signature_invalid",
                                        "assertion signature verification failed"));
        }
    } else {
        if (trusted->jwks == nullptr) {
            return unexpected(ext_error("external_assertion.algorithm_mismatch",
                                        "assertion algorithm does not match the issuer key"));
        }
        bool matched_key = false;
        bool verified = false;
        for (const auto& key : trusted->jwks->keys) {
            if (key.alg != alg) continue;
            if (has_kid && (!key.has_kid || key.kid != kid)) continue;
            matched_key = true;
            if (verify_jwk_signature(key, signing_input,
                                     std::span<const std::byte>(signature_raw->data(),
                                                                signature_raw->size()))) {
                verified = true;
                break;
            }
        }
        if (!matched_key) {
            return unexpected(ext_error("external_assertion.key_unknown",
                                        "assertion signing key is not trusted"));
        }
        if (!verified) {
            return unexpected(ext_error("external_assertion.signature_invalid",
                                        "assertion signature verification failed"));
        }
    }

    const auto subject_claim = claim_string(*payload, "sub");
    if (!subject_claim.has_value() || !valid_external_subject(*subject_claim)) {
        return claims_invalid("sub claim missing or invalid");
    }
    const auto aud_it = payload->find("aud");
    bool audience_ok = false;
    if (aud_it == payload->end()) return claims_invalid("aud claim missing");
    if (aud_it->value().is_string()) {
        audience_ok = aud_it->value().as_string() == trusted->audience;
    } else if (aud_it->value().is_array()) {
        for (const auto& element : aud_it->value().as_array()) {
            if (!element.is_string()) return claims_invalid("aud array must contain strings");
            if (element.as_string() == trusted->audience) audience_ok = true;
        }
    } else {
        return claims_invalid("aud claim has invalid type");
    }
    if (!audience_ok) {
        return unexpected(ext_error("external_assertion.audience_mismatch",
                                    "assertion audience does not include this service"));
    }
    const auto exp_it = payload->find("exp");
    if (exp_it == payload->end()) return claims_invalid("exp claim missing");
    const auto exp_s = json_u64(exp_it->value());
    if (!exp_s.has_value() || *exp_s > std::numeric_limits<std::uint64_t>::max() / 1000) {
        return claims_invalid("exp claim invalid");
    }
    const auto exp_ms = *exp_s * 1000;
    if (now_ms >= exp_ms) {
        return unexpected(ext_error("external_assertion.expired", "assertion has expired"));
    }
    if (exp_ms - now_ms > kExternalAssertionMaxTtlMs) {
        return claims_invalid("exp claim exceeds the maximum assertion horizon");
    }
    if (payload->contains("nbf")) {
        const auto nbf_s = claim_time_seconds(*payload, "nbf");
        if (!nbf_s.has_value() || *nbf_s > std::numeric_limits<std::uint64_t>::max() / 1000) {
            return claims_invalid("nbf claim invalid");
        }
        const auto nbf_ms = *nbf_s * 1000;
        if (now_ms + kExternalAssertionNbfLeewayMs < nbf_ms) {
            return unexpected(ext_error("external_assertion.not_yet_valid",
                                        "assertion is not valid yet"));
        }
    }
    if (payload->contains("iat")) {
        const auto iat_s = claim_time_seconds(*payload, "iat");
        if (!iat_s.has_value() || *iat_s > std::numeric_limits<std::uint64_t>::max() / 1000) {
            return claims_invalid("iat claim invalid");
        }
        const auto iat_ms = *iat_s * 1000;
        if (iat_ms > now_ms + kExternalAssertionFutureSkewMs) {
            return claims_invalid("iat claim is in the future");
        }
        if (exp_ms <= iat_ms) return claims_invalid("exp must be after iat");
        if (exp_ms - iat_ms > kExternalAssertionMaxTtlMs) {
            return claims_invalid("assertion lifetime exceeds the maximum");
        }
    }
    const auto jti = claim_string(*payload, "jti");
    if (!jti.has_value() || !visible_ascii(*jti, kMaxExternalJtiChars)) {
        return claims_invalid("jti claim missing or invalid");
    }
    VerifiedExternalAssertion out;
    out.issuer = std::move(*issuer_claim);
    out.subject = std::move(*subject_claim);
    out.jti = std::move(*jti);
    out.expires_at_ms = exp_ms;
    return out;
}

Result<VerifiedOidcIdToken> verify_oidc_id_token(const std::string_view id_token,
                                                  const ExternalIssuer& issuer,
                                                  const std::string_view expected_nonce,
                                                  const std::uint64_t now_ms) {
    const auto malformed = [](const char* detail) {
        return unexpected(ext_error("external_oidc.id_token_malformed", detail));
    };
    const auto claims_invalid = [](const char* detail) {
        return unexpected(ext_error("external_oidc.claims_invalid", detail));
    };
    if (!issuer.oidc_client.has_value()) {
        return unexpected(ext_error("external_oidc.client_unconfigured",
                                    "OIDC client is not configured"));
    }
    if (issuer.jwks == nullptr) {
        return unexpected(ext_error("external_oidc.jwks_unavailable",
                                    "OIDC issuer has no resolved JWKS"));
    }
    if (id_token.empty() || id_token.size() > kMaxOidcIdTokenBytes) {
        return malformed("id_token size out of bounds");
    }
    const auto dot1 = id_token.find('.');
    const auto dot2 = dot1 == std::string_view::npos
                          ? std::string_view::npos
                          : id_token.find('.', dot1 + 1);
    if (dot1 == std::string_view::npos || dot2 == std::string_view::npos ||
        id_token.find('.', dot2 + 1) != std::string_view::npos) {
        return malformed("id_token must have three compact segments");
    }
    const auto header_seg = id_token.substr(0, dot1);
    const auto payload_seg = id_token.substr(dot1 + 1, dot2 - dot1 - 1);
    const auto signature_seg = id_token.substr(dot2 + 1);
    if (header_seg.empty() || payload_seg.empty() || signature_seg.empty() ||
        header_seg.size() > 1024 || payload_seg.size() > 8192 || signature_seg.size() > 2048) {
        return malformed("id_token segment missing or too large");
    }
    auto header_raw = from_base64url(header_seg);
    if (!header_raw.has_value()) return malformed("id_token header is not valid base64url");
    auto payload_raw = from_base64url(payload_seg);
    if (!payload_raw.has_value()) return malformed("id_token payload is not valid base64url");
    auto signature_raw = from_base64url(signature_seg);
    if (!signature_raw.has_value()) return malformed("id_token signature is not valid base64url");

    const auto parse_object = [](const std::vector<std::byte>& raw) -> std::optional<bj::object> {
        try {
            const std::string text(reinterpret_cast<const char*>(raw.data()), raw.size());
            auto value = bj::parse(text);
            if (!value.is_object()) return std::nullopt;
            return std::move(value.as_object());
        } catch (...) {
            return std::nullopt;
        }
    };
    auto header = parse_object(*header_raw);
    if (!header.has_value()) return malformed("id_token header is not a JSON object");
    const auto alg_it = header->find("alg");
    if (alg_it == header->end() || !alg_it->value().is_string()) {
        return malformed("id_token alg header is missing");
    }
    const std::string_view alg{alg_it->value().as_string()};
    if (alg != "RS256" && alg != "ES256") {
        return unexpected(ext_error("external_oidc.algorithm_unsupported",
                                    "id_token algorithm is not asymmetric RS256/ES256"));
    }
    if (const auto typ_it = header->find("typ"); typ_it != header->end()) {
        if (!typ_it->value().is_string() ||
            !ascii_iequals(typ_it->value().as_string(), "JWT")) {
            return malformed("id_token typ must be JWT");
        }
    }
    if (header->contains("crit")) {
        return malformed("critical header extensions are not supported");
    }
    std::string kid;
    bool has_kid = false;
    if (const auto kid_it = header->find("kid"); kid_it != header->end()) {
        if (!kid_it->value().is_string()) return malformed("id_token kid must be a string");
        kid = std::string{kid_it->value().as_string()};
        if (!visible_ascii(kid, kMaxExternalKidChars)) return malformed("id_token kid is invalid");
        has_kid = true;
    }
    const std::string_view signing_input = id_token.substr(0, dot2);
    bool matched_key = false;
    bool verified = false;
    for (const auto& key : issuer.jwks->keys) {
        if (key.alg != alg) continue;
        if (has_kid && (!key.has_kid || key.kid != kid)) continue;
        matched_key = true;
        if (verify_jwk_signature(key, signing_input, *signature_raw)) {
            verified = true;
            break;
        }
    }
    if (!matched_key) {
        return unexpected(ext_error("external_oidc.key_unknown",
                                    "id_token signing key is not trusted"));
    }
    if (!verified) {
        return unexpected(ext_error("external_oidc.signature_invalid",
                                    "id_token signature verification failed"));
    }

    auto payload = parse_object(*payload_raw);
    if (!payload.has_value()) return malformed("id_token payload is not a JSON object");
    const auto issuer_claim = claim_string(*payload, "iss");
    if (!issuer_claim.has_value() || !valid_external_issuer(*issuer_claim)) {
        return claims_invalid("iss claim missing or invalid");
    }
    if (*issuer_claim != issuer.issuer) {
        return unexpected(ext_error("external_oidc.issuer_mismatch",
                                    "id_token issuer does not match the configured issuer"));
    }
    const auto subject_claim = claim_string(*payload, "sub");
    if (!subject_claim.has_value() || !valid_external_subject(*subject_claim)) {
        return claims_invalid("sub claim missing or invalid");
    }
    const std::string& client_id = issuer.oidc_client->client_id;
    const auto aud_it = payload->find("aud");
    if (aud_it == payload->end()) return claims_invalid("aud claim missing");
    bool audience_ok = false;
    bool multiple_audiences = false;
    if (aud_it->value().is_string()) {
        audience_ok = aud_it->value().as_string() == client_id;
    } else if (aud_it->value().is_array()) {
        const auto& array = aud_it->value().as_array();
        if (array.empty()) return claims_invalid("aud claim must not be empty");
        multiple_audiences = array.size() > 1;
        for (const auto& element : array) {
            if (!element.is_string()) return claims_invalid("aud array must contain strings");
            if (element.as_string() == client_id) audience_ok = true;
        }
    } else {
        return claims_invalid("aud claim has invalid type");
    }
    if (!audience_ok) {
        return unexpected(ext_error("external_oidc.audience_mismatch",
                                    "id_token audience does not include the OIDC client"));
    }
    const auto azp_it = payload->find("azp");
    if (azp_it != payload->end()) {
        if (!azp_it->value().is_string() || azp_it->value().as_string() != client_id) {
            return claims_invalid("azp claim does not match the OIDC client");
        }
    } else if (multiple_audiences) {
        return claims_invalid("azp claim is required for multiple audiences");
    }
    const auto nonce_claim = claim_string(*payload, "nonce");
    if (!nonce_claim.has_value()) return claims_invalid("nonce claim missing or invalid");
    const std::span<const std::byte> expected_nonce_bytes(
        reinterpret_cast<const std::byte*>(expected_nonce.data()), expected_nonce.size());
    const std::span<const std::byte> actual_nonce_bytes(
        reinterpret_cast<const std::byte*>(nonce_claim->data()), nonce_claim->size());
    if (!constant_time_equal(expected_nonce_bytes, actual_nonce_bytes)) {
        return unexpected(ext_error("external_oidc.nonce_mismatch",
                                    "id_token nonce does not match the login request"));
    }
    const auto exp_it = payload->find("exp");
    if (exp_it == payload->end()) return claims_invalid("exp claim missing");
    const auto exp_s = json_u64(exp_it->value());
    if (!exp_s.has_value() || *exp_s > std::numeric_limits<std::uint64_t>::max() / 1000) {
        return claims_invalid("exp claim invalid");
    }
    const auto exp_ms = *exp_s * 1000;
    if (now_ms >= exp_ms) {
        return unexpected(ext_error("external_oidc.expired", "id_token has expired"));
    }
    const auto iat_s = claim_time_seconds(*payload, "iat");
    if (!iat_s.has_value() || *iat_s > std::numeric_limits<std::uint64_t>::max() / 1000) {
        return claims_invalid("iat claim missing or invalid");
    }
    const auto iat_ms = *iat_s * 1000;
    if (iat_ms > now_ms + kExternalAssertionFutureSkewMs) {
        return claims_invalid("iat claim is in the future");
    }
    if (exp_ms <= iat_ms) return claims_invalid("exp must be after iat");
    if (payload->contains("nbf")) {
        const auto nbf_s = claim_time_seconds(*payload, "nbf");
        if (!nbf_s.has_value() || *nbf_s > std::numeric_limits<std::uint64_t>::max() / 1000) {
            return claims_invalid("nbf claim invalid");
        }
        if (now_ms + kExternalAssertionNbfLeewayMs < *nbf_s * 1000) {
            return unexpected(ext_error("external_oidc.not_yet_valid",
                                        "id_token is not valid yet"));
        }
    }
    VerifiedOidcIdToken out;
    out.issuer = std::move(*issuer_claim);
    out.subject = std::move(*subject_claim);
    return out;
}

struct ExternalReplayCache::Impl {
    explicit Impl(const std::size_t max_entries) : capacity(max_entries) {}

    std::size_t capacity;
    std::mutex mu;
    std::unordered_map<std::string, std::uint64_t> entries;
};

ExternalReplayCache::ExternalReplayCache(const std::size_t capacity)
    : impl_(std::make_unique<Impl>(capacity == 0 ? 1 : capacity)) {}
ExternalReplayCache::~ExternalReplayCache() = default;

Result<void> ExternalReplayCache::consume(const std::string_view issuer,
                                          const std::string_view jti,
                                          const std::uint64_t expires_at_ms,
                                          const std::uint64_t now_ms) {
    auto key = replay_key(issuer, jti);
    std::lock_guard lock(impl_->mu);
    for (auto it = impl_->entries.begin(); it != impl_->entries.end();) {
        if (it->second <= now_ms) {
            it = impl_->entries.erase(it);
        } else {
            ++it;
        }
    }
    if (impl_->entries.contains(key)) {
        return unexpected(ext_error("external_assertion.replay",
                                    "assertion jti was already consumed"));
    }
    if (impl_->entries.size() >= impl_->capacity) {
        return unexpected(ext_error("external_assertion.replay_capacity",
                                    "assertion replay cache is full"));
    }
    impl_->entries.emplace(std::move(key), expires_at_ms);
    return {};
}

void ExternalReplayCache::clear() {
    std::lock_guard lock(impl_->mu);
    impl_->entries.clear();
}

std::size_t ExternalReplayCache::size() const {
    std::lock_guard lock(impl_->mu);
    return impl_->entries.size();
}

namespace {

struct IssuerFileStamp {
    bool exists = false;
    std::uintmax_t size = 0;
    std::filesystem::file_time_type mtime{};
    bool operator==(const IssuerFileStamp&) const = default;
};

IssuerFileStamp issuer_file_stamp(const std::filesystem::path& path) {
    std::error_code ec;
    const bool exists = std::filesystem::is_regular_file(path, ec);
    if (ec || !exists) return {};
    IssuerFileStamp stamp;
    stamp.exists = true;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return {};
    stamp.size = size;
    const auto mtime = std::filesystem::last_write_time(path, ec);
    if (ec) return {};
    stamp.mtime = mtime;
    return stamp;
}

std::vector<std::pair<std::filesystem::path, IssuerFileStamp>> watch_issuer_files(
    const std::filesystem::path& config, const std::vector<ExternalIssuer>& issuers) {
    std::vector<std::pair<std::filesystem::path, IssuerFileStamp>> watched;
    watched.emplace_back(config, issuer_file_stamp(config));
    for (const auto& issuer : issuers) {
        if (issuer.jwks_file.empty()) continue;
        bool known = false;
        for (const auto& entry : watched) {
            if (entry.first == issuer.jwks_file) {
                known = true;
                break;
            }
        }
        if (!known) watched.emplace_back(issuer.jwks_file, issuer_file_stamp(issuer.jwks_file));
    }
    return watched;
}

}  // namespace

struct ExternalIssuerRing::Impl {
    struct OidcState {
        std::string discovery_url;
        std::shared_ptr<const ExternalJwks> jwks;
        std::string authorization_endpoint;
        std::string token_endpoint;
        bool fresh{false};
    };

    struct RefreshOutcome {
        std::string issuer;
        std::string discovery_url;
        bool ok{false};
        std::shared_ptr<const ExternalJwks> jwks;
        OidcDiscoveryDocument document;
        Error error;
    };

    std::filesystem::path path;
    ExternalIssuerRingOptions options;
    mutable std::mutex mu;
    // Serializes network refresh/reload operations; lock order refresh_mu -> mu.
    std::mutex refresh_mu;
    std::condition_variable cv;
    std::thread worker;
    bool stop = false;
    bool refresh_requested = false;
    std::chrono::steady_clock::time_point last_attempt{};
    std::chrono::steady_clock::time_point next_refresh{};
    std::shared_ptr<const std::vector<ExternalIssuer>> snapshot;
    std::vector<std::pair<std::filesystem::path, IssuerFileStamp>> watched;
    std::vector<ExternalIssuer> config;
    std::unordered_map<std::string, OidcState> oidc;
    std::chrono::steady_clock::time_point next_check{};
    std::uint64_t generation = 0;
    std::uint64_t failures = 0;
    std::uint64_t oidc_successes = 0;
    std::uint64_t oidc_failures = 0;
    bool has_oidc = false;

    net::OutboundHttpGetOptions http_options() const {
        net::OutboundHttpGetOptions http;
        http.timeout = options.oidc_http_timeout;
        http.ca_file = options.oidc_ca_file;
        return http;
    }

    bool has_pending_locked() const {
        if (!has_oidc) return false;
        for (const auto& entry : config) {
            if (entry.oidc_discovery_url.empty()) continue;
            const auto it = oidc.find(entry.issuer);
            if (it == oidc.end() || !it->second.fresh) return true;
        }
        return false;
    }

    std::vector<ExternalIssuer> oidc_configs_locked() const {
        std::vector<ExternalIssuer> out;
        for (const auto& entry : config) {
            if (!entry.oidc_discovery_url.empty()) out.push_back(entry);
        }
        return out;
    }

    void rebuild_snapshot_locked() {
        std::vector<ExternalIssuer> out;
        out.reserve(config.size());
        for (const auto& entry : config) {
            ExternalIssuer runtime = entry;
            if (!entry.oidc_discovery_url.empty()) {
                const auto it = oidc.find(entry.issuer);
                if (it == oidc.end() || it->second.discovery_url != entry.oidc_discovery_url ||
                    it->second.jwks == nullptr) {
                    continue;  // fail closed: unresolved discovery issuer is not trusted
                }
                runtime.jwks = it->second.jwks;
                runtime.authorization_endpoint = it->second.authorization_endpoint;
                runtime.token_endpoint = it->second.token_endpoint;
            }
            out.push_back(std::move(runtime));
        }
        snapshot = std::make_shared<const std::vector<ExternalIssuer>>(std::move(out));
    }

    // Merge a freshly parsed config with cached OIDC keys; returns true when any OIDC
    // entry still needs a fetch.
    bool apply_config_locked(std::vector<ExternalIssuer> loaded) {
        std::unordered_map<std::string, OidcState> next_oidc;
        bool pending = false;
        bool any_oidc = false;
        for (const auto& entry : loaded) {
            if (entry.oidc_discovery_url.empty()) continue;
            any_oidc = true;
            OidcState state;
            state.discovery_url = entry.oidc_discovery_url;
            const auto existing = oidc.find(entry.issuer);
            if (existing != oidc.end() &&
                existing->second.discovery_url == entry.oidc_discovery_url &&
                existing->second.jwks != nullptr) {
                state.jwks = existing->second.jwks;
                state.authorization_endpoint = existing->second.authorization_endpoint;
                state.token_endpoint = existing->second.token_endpoint;
                state.fresh = existing->second.fresh;
            }
            if (!state.fresh) pending = true;
            next_oidc.emplace(entry.issuer, std::move(state));
        }
        config = std::move(loaded);
        oidc = std::move(next_oidc);
        has_oidc = any_oidc;
        watched = watch_issuer_files(path, config);
        if (!any_oidc) refresh_requested = false;
        rebuild_snapshot_locked();
        return pending;
    }

    std::vector<RefreshOutcome> fetch_all(const std::vector<ExternalIssuer>& items) {
        std::vector<RefreshOutcome> outcomes;
        outcomes.reserve(items.size());
        const auto http = http_options();
        for (const auto& item : items) {
            {
                std::lock_guard lock(mu);
                if (stop) break;
            }
            RefreshOutcome outcome;
            outcome.issuer = item.issuer;
            outcome.discovery_url = item.oidc_discovery_url;
            try {
                auto fetched = fetch_oidc_discovery(item, http);
                if (fetched.has_value()) {
                    outcome.ok = true;
                    outcome.jwks = std::move(fetched->jwks);
                    outcome.document = std::move(fetched->document);
                } else {
                    outcome.error = fetched.error();
                }
            } catch (...) {
                outcome.error = ext_error("external_oidc.fetch_failed",
                                          "OIDC discovery/JWKS fetch failed");
            }
            outcomes.push_back(std::move(outcome));
        }
        return outcomes;
    }

    // Applies fetch outcomes under mu (caller holds mu) and schedules the next attempt.
    void apply_refresh_locked(std::vector<RefreshOutcome>& outcomes, const bool count_stats) {
        bool changed = false;
        bool any_failed = false;
        for (auto& outcome : outcomes) {
            const auto config_it = std::find_if(
                config.begin(), config.end(), [&](const ExternalIssuer& entry) {
                    return entry.issuer == outcome.issuer;
                });
            if (config_it == config.end() ||
                config_it->oidc_discovery_url != outcome.discovery_url) {
                continue;  // config changed while fetching
            }
            auto& state = oidc[outcome.issuer];
            state.discovery_url = outcome.discovery_url;
            if (outcome.ok && outcome.jwks != nullptr) {
                state.jwks = std::move(outcome.jwks);
                state.authorization_endpoint = std::move(outcome.document.authorization_endpoint);
                state.token_endpoint = std::move(outcome.document.token_endpoint);
                state.fresh = true;
                changed = true;
                if (count_stats) ++oidc_successes;
            } else {
                any_failed = true;
                if (count_stats) ++oidc_failures;
            }
        }
        if (changed) {
            rebuild_snapshot_locked();
            ++generation;
        }
        last_attempt = std::chrono::steady_clock::now();
        next_refresh = last_attempt + (any_failed ? options.oidc_retry_interval
                                                  : options.oidc_refresh_interval);
    }

    void worker_loop() {
        std::unique_lock lock(mu);
        while (!stop) {
            const auto now = std::chrono::steady_clock::now();
            const bool pending = has_pending_locked();
            const bool due = has_oidc && now >= next_refresh;
            const bool requested = refresh_requested && has_oidc;
            if (!pending && !due && !requested) {
                cv.wait(lock, [&] { return stop || refresh_requested; });
                continue;
            }
            const auto earliest = last_attempt + options.oidc_retry_interval;
            if (now < earliest) {
                cv.wait_until(lock, earliest, [&] { return stop; });
                continue;
            }
            if (!pending && !requested && now < next_refresh) {
                cv.wait_until(lock, next_refresh, [&] { return stop || refresh_requested; });
                continue;
            }
            refresh_requested = false;
            auto items = oidc_configs_locked();
            lock.unlock();
            std::vector<RefreshOutcome> outcomes;
            {
                std::lock_guard refresh_guard(refresh_mu);
                outcomes = fetch_all(items);
            }
            lock.lock();
            if (stop) return;
            apply_refresh_locked(outcomes, /*count_stats=*/true);
        }
    }

    void shutdown() noexcept {
        {
            std::lock_guard lock(mu);
            stop = true;
            cv.notify_all();
        }
        if (worker.joinable()) worker.join();
    }
};

ExternalIssuerRing::ExternalIssuerRing(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ExternalIssuerRing::~ExternalIssuerRing() {
    if (impl_ != nullptr) impl_->shutdown();
}

Result<std::shared_ptr<ExternalIssuerRing>> ExternalIssuerRing::open(
    const std::filesystem::path& path, const std::chrono::milliseconds min_reload_interval) {
    ExternalIssuerRingOptions options;
    options.min_reload_interval = min_reload_interval;
    return open(path, options);
}

Result<std::shared_ptr<ExternalIssuerRing>> ExternalIssuerRing::open(
    const std::filesystem::path& path, ExternalIssuerRingOptions options) {
    if (options.min_reload_interval.count() < 0 ||
        options.oidc_refresh_interval.count() < 1 ||
        options.oidc_retry_interval.count() < 1 ||
        options.oidc_http_timeout.count() < 1) {
        return unexpected(ext_error("external_issuer.options_invalid",
                                    "issuer ring refresh options are invalid"));
    }
    auto loaded = load_external_issuer_file(path);
    if (!loaded.has_value()) return unexpected(loaded.error());
    auto impl = std::make_unique<Impl>();
    impl->path = path;
    impl->options = options;
    impl->next_check = std::chrono::steady_clock::now() + options.min_reload_interval;

    std::vector<ExternalIssuer> initial_oidc;
    for (const auto& entry : *loaded) {
        if (!entry.oidc_discovery_url.empty()) {
            impl->has_oidc = true;
            initial_oidc.push_back(entry);
        }
    }
    const auto http = impl->http_options();
    for (const auto& item : initial_oidc) {
        auto fetched = fetch_oidc_discovery(item, http);
        if (!fetched.has_value()) return unexpected(fetched.error());
        Impl::OidcState state;
        state.discovery_url = item.oidc_discovery_url;
        state.jwks = std::move(fetched->jwks);
        state.authorization_endpoint = std::move(fetched->document.authorization_endpoint);
        state.token_endpoint = std::move(fetched->document.token_endpoint);
        state.fresh = true;
        impl->oidc.emplace(item.issuer, std::move(state));
    }
    impl->config = std::move(*loaded);
    impl->watched = watch_issuer_files(path, impl->config);
    impl->rebuild_snapshot_locked();
    auto validated = validate_external_issuers(*impl->snapshot);
    if (!validated.has_value()) return unexpected(validated.error());
    impl->next_refresh =
        std::chrono::steady_clock::now() + options.oidc_refresh_interval;

    auto ring = std::shared_ptr<ExternalIssuerRing>(
        new ExternalIssuerRing(std::move(impl)));
    ring->impl_->worker = std::thread([raw = ring->impl_.get()] { raw->worker_loop(); });
    return ring;
}

std::shared_ptr<const std::vector<ExternalIssuer>> ExternalIssuerRing::current() const {
    std::lock_guard lock(impl_->mu);
    const auto now = std::chrono::steady_clock::now();
    if (now < impl_->next_check) return impl_->snapshot;
    impl_->next_check = now + impl_->options.min_reload_interval;
    bool changed = false;
    for (const auto& [file, stamp] : impl_->watched) {
        if (!(issuer_file_stamp(file) == stamp)) {
            changed = true;
            break;
        }
    }
    if (!changed) return impl_->snapshot;
    auto loaded = load_external_issuer_file(impl_->path);
    if (loaded.has_value()) {
        const bool pending = impl_->apply_config_locked(std::move(*loaded));
        ++impl_->generation;
        if (pending) {
            // Newly added or changed discovery issuers stay untrusted until fetched.
            impl_->refresh_requested = true;
            impl_->cv.notify_all();
        }
    } else {
        // 配置文件可能正处同步中间态：保留上一份可用快照，下一间隔再重试。
        ++impl_->failures;
    }
    return impl_->snapshot;
}

Result<void> ExternalIssuerRing::reload() {
    auto& im = *impl_;
    std::lock_guard refresh_guard(im.refresh_mu);
    auto loaded = load_external_issuer_file(im.path);
    if (!loaded.has_value()) {
        std::lock_guard lock(im.mu);
        ++im.failures;
        return unexpected(loaded.error());
    }
    std::vector<ExternalIssuer> oidc_items;
    for (const auto& entry : *loaded) {
        if (!entry.oidc_discovery_url.empty()) oidc_items.push_back(entry);
    }
    auto outcomes = im.fetch_all(oidc_items);
    {
        std::lock_guard lock(im.mu);
        if (im.stop) {
            return unexpected(ext_error("external_issuer.stopped",
                                        "issuer ring is shutting down"));
        }
        bool failed = false;
        Error first_error{"external_oidc.refresh_failed", "OIDC discovery refresh failed"};
        for (const auto& outcome : outcomes) {
            if (!outcome.ok) {
                ++im.oidc_failures;
                if (!failed) {
                    failed = true;
                    first_error = outcome.error;
                }
            }
        }
        if (failed) {
            // Keep the previous snapshot/config intact; retry schedule is accelerated.
            const auto now = std::chrono::steady_clock::now();
            im.last_attempt = now;
            im.next_refresh = now + im.options.oidc_retry_interval;
            return unexpected(first_error);
        }
        im.config = std::move(*loaded);
        im.oidc.clear();
        for (auto& outcome : outcomes) {
            Impl::OidcState state;
            state.discovery_url = outcome.discovery_url;
            state.jwks = std::move(outcome.jwks);
            state.authorization_endpoint = std::move(outcome.document.authorization_endpoint);
            state.token_endpoint = std::move(outcome.document.token_endpoint);
            state.fresh = true;
            im.oidc.emplace(outcome.issuer, std::move(state));
        }
        im.has_oidc = !outcomes.empty();
        im.watched = watch_issuer_files(im.path, im.config);
        im.rebuild_snapshot_locked();
        const auto now = std::chrono::steady_clock::now();
        im.last_attempt = now;
        im.next_refresh = now + im.options.oidc_refresh_interval;
        im.oidc_successes += outcomes.size();
        im.refresh_requested = false;
        im.next_check = now + im.options.min_reload_interval;
        ++im.generation;
    }
    return {};
}

void ExternalIssuerRing::request_refresh() noexcept {
    std::lock_guard lock(impl_->mu);
    if (impl_->stop || !impl_->has_oidc || !impl_->worker.joinable()) return;
    impl_->refresh_requested = true;
    impl_->cv.notify_all();
}

ExternalIssuerRingOptions ExternalIssuerRing::options() const {
    std::lock_guard lock(impl_->mu);
    return impl_->options;
}

std::uint64_t ExternalIssuerRing::reload_generation() const noexcept {
    std::lock_guard lock(impl_->mu);
    return impl_->generation;
}

std::uint64_t ExternalIssuerRing::reload_failures() const noexcept {
    std::lock_guard lock(impl_->mu);
    return impl_->failures;
}

std::uint64_t ExternalIssuerRing::oidc_refresh_successes() const noexcept {
    std::lock_guard lock(impl_->mu);
    return impl_->oidc_successes;
}

std::uint64_t ExternalIssuerRing::oidc_refresh_failures() const noexcept {
    std::lock_guard lock(impl_->mu);
    return impl_->oidc_failures;
}

std::size_t ExternalIssuerRing::issuer_count() const {
    std::lock_guard lock(impl_->mu);
    return impl_->snapshot->size();
}

}   // namespace oly::api
