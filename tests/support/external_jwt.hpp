// Test support: OpenSSL-generated RSA/EC keys, public JWK rendering and compact
// JWS signing (RS256 PKCS#1 v1.5, ES256 P1363). Test-only; never production code.
#pragma once

#include <oly/core/bytes.hpp>

#include <boost/json.hpp>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace oly::test {

struct PkeyDeleter {
    void operator()(EVP_PKEY* key) const noexcept {
        if (key != nullptr) EVP_PKEY_free(key);
    }
};
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyDeleter>;

inline PkeyPtr generate_rsa_key(const unsigned bits = 2048) {
    EVP_PKEY* key = EVP_RSA_gen(bits);
    if (key == nullptr) throw std::runtime_error("EVP_RSA_gen failed");
    return PkeyPtr(key);
}

inline PkeyPtr generate_ec_p256_key() {
    EVP_PKEY* key = EVP_EC_gen("P-256");
    if (key == nullptr) throw std::runtime_error("EVP_EC_gen failed");
    return PkeyPtr(key);
}

inline std::string b64url(const unsigned char* data, const std::size_t size) {
    return oly::to_base64url(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(data), size));
}

inline std::string b64url(const std::vector<unsigned char>& bytes) {
    return b64url(bytes.data(), bytes.size());
}

inline std::vector<unsigned char> bignum_bytes(const BIGNUM* value) {
    std::vector<unsigned char> out(static_cast<std::size_t>(BN_num_bytes(value)));
    if (!out.empty()) BN_bn2bin(value, out.data());
    return out;
}

inline std::vector<unsigned char> der_to_p1363(const std::vector<unsigned char>& der) {
    std::size_t pos = 0;
    if (der.size() < 8 || der[pos++] != 0x30) {
        throw std::runtime_error("unexpected ECDSA signature DER");
    }
    std::size_t seq_len = der[pos++];
    if ((seq_len & 0x80u) != 0) {
        const std::size_t n = seq_len & 0x7fu;
        seq_len = 0;
        for (std::size_t i = 0; i < n; ++i) seq_len = (seq_len << 8) | der[pos++];
    }
    if (pos + seq_len != der.size()) throw std::runtime_error("bad DER sequence length");
    std::array<unsigned char, 32> r{};
    std::array<unsigned char, 32> s{};
    const auto read_int = [&](std::array<unsigned char, 32>& out) {
        if (pos + 2 > der.size() || der[pos] != 0x02) {
            throw std::runtime_error("bad DER integer");
        }
        ++pos;
        const std::size_t len = der[pos++];
        if (pos + len > der.size()) throw std::runtime_error("bad DER integer length");
        const unsigned char* bytes = der.data() + pos;
        std::size_t usable = len;
        if (usable > 0 && bytes[0] == 0x00) {
            ++bytes;
            --usable;
        }
        if (usable > out.size()) throw std::runtime_error("DER integer too large");
        std::memcpy(out.data() + (out.size() - usable), bytes, usable);
        pos += len;
    };
    read_int(r);
    read_int(s);
    std::vector<unsigned char> out;
    out.reserve(64);
    out.insert(out.end(), r.begin(), r.end());
    out.insert(out.end(), s.begin(), s.end());
    return out;
}

inline std::vector<unsigned char> digest_sign(EVP_PKEY* key, const std::string_view input) {
    using MdCtxPtr = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    MdCtxPtr ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!ctx || EVP_DigestSignInit(ctx.get(), nullptr, EVP_sha256(), nullptr, key) != 1 ||
        EVP_DigestSignUpdate(ctx.get(), input.data(), input.size()) != 1) {
        throw std::runtime_error("EVP_DigestSignInit failed");
    }
    std::size_t len = 0;
    if (EVP_DigestSignFinal(ctx.get(), nullptr, &len) != 1) {
        throw std::runtime_error("EVP_DigestSign size failed");
    }
    std::vector<unsigned char> sig(len);
    if (EVP_DigestSignFinal(ctx.get(), sig.data(), &len) != 1) {
        throw std::runtime_error("EVP_DigestSign failed");
    }
    sig.resize(len);
    return sig;
}

inline boost::json::object rsa_public_jwk(EVP_PKEY* key, const std::string& kid,
                                         const std::string& alg = "RS256") {
    BIGNUM* n = nullptr;
    BIGNUM* e = nullptr;
    if (EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_N, &n) != 1 ||
        EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_E, &e) != 1) {
        if (n != nullptr) BN_free(n);
        if (e != nullptr) BN_free(e);
        throw std::runtime_error("RSA public parameters unavailable");
    }
    const auto n_bytes = bignum_bytes(n);
    const auto e_bytes = bignum_bytes(e);
    BN_free(n);
    BN_free(e);
    boost::json::object jwk;
    jwk["kty"] = "RSA";
    if (!kid.empty()) jwk["kid"] = kid;
    jwk["alg"] = alg;
    jwk["use"] = "sig";
    jwk["n"] = b64url(n_bytes);
    jwk["e"] = b64url(e_bytes);
    return jwk;
}

inline boost::json::object ec_public_jwk(EVP_PKEY* key, const std::string& kid,
                                         const std::string& alg = "ES256") {
    std::array<unsigned char, 65> point{};
    std::size_t len = 0;
    if (EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PUB_KEY, point.data(),
                                        point.size(), &len) != 1 ||
        len != point.size() || point[0] != 0x04) {
        throw std::runtime_error("EC public point unavailable");
    }
    boost::json::object jwk;
    jwk["kty"] = "EC";
    if (!kid.empty()) jwk["kid"] = kid;
    jwk["alg"] = alg;
    jwk["use"] = "sig";
    jwk["crv"] = "P-256";
    jwk["x"] = b64url(point.data() + 1, 32);
    jwk["y"] = b64url(point.data() + 33, 32);
    return jwk;
}

inline std::vector<unsigned char> rsa_sign(EVP_PKEY* key, const std::string_view input) {
    return digest_sign(key, input);
}

inline std::vector<unsigned char> ec_sign(EVP_PKEY* key, const std::string_view input) {
    return der_to_p1363(digest_sign(key, input));
}

inline std::string make_jws(
    const boost::json::object& header, const boost::json::object& payload,
    const std::function<std::vector<unsigned char>(std::string_view)>& signer) {
    const std::string head_text = boost::json::serialize(header);
    const std::string body_text = boost::json::serialize(payload);
    const std::string head = b64url(reinterpret_cast<const unsigned char*>(head_text.data()),
                                    head_text.size());
    const std::string body = b64url(reinterpret_cast<const unsigned char*>(body_text.data()),
                                    body_text.size());
    const std::string signing = head + "." + body;
    const auto sig = signer(signing);
    return signing + "." + b64url(sig);
}

}  // namespace oly::test
