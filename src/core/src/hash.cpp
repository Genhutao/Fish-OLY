#include "oly/core/hash.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace oly {
namespace {

constexpr std::array<uint32_t, 64> kRoundK = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u};

uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

class Sha256State {
public:
    void update(std::span<const std::byte> data) {
        // SHA-256 encodes the bit length modulo 2^64. Keep that arithmetic
        // unsigned, without ever adding the sizes of separate input spans.
        bit_len_ += static_cast<uint64_t>(data.size()) * uint64_t{8};
        if (tail_size_ != 0 && !data.empty()) {
            const std::size_t take = std::min(data.size(), 64 - tail_size_);
            std::memcpy(tail_.data() + tail_size_, data.data(), take);
            tail_size_ += take;
            data = data.subspan(take);
            if (tail_size_ == 64) {
                compress(tail_.data());
                tail_size_ = 0;
            }
        }
        while (data.size() >= 64) {
            compress(data.data());
            data = data.subspan(64);
        }
        if (!data.empty()) {
            std::memcpy(tail_.data(), data.data(), data.size());
            tail_size_ = data.size();
        }
    }

    ContentId finish() {
        tail_[tail_size_++] = std::byte{0x80};
        const std::size_t padded_size = tail_size_ <= 56 ? 64 : 128;
        std::fill(tail_.begin() + tail_size_, tail_.begin() + padded_size, std::byte{0});
        for (std::size_t i = 0; i < 8; ++i) {
            tail_[padded_size - 1 - i] = std::byte{static_cast<uint8_t>(bit_len_ >> (8 * i))};
        }
        compress(tail_.data());
        if (padded_size == 128) compress(tail_.data() + 64);

        ContentId out{};
        for (std::size_t i = 0; i < 8; ++i) {
            for (int k = 3; k >= 0; --k) {
                out.bytes[i * 4 + static_cast<std::size_t>(3 - k)] =
                    std::byte{static_cast<uint8_t>((h[i] >> (8 * k)) & 0xFFu)};
            }
        }
        return out;
    }

private:
    void compress(const std::byte* block) {
        std::array<uint32_t, 64> w{};
        for (std::size_t t = 0; t < 16; ++t) {
            uint32_t v = 0;
            for (std::size_t k = 0; k < 4; ++k) {
                v = (v << 8) | std::to_integer<uint32_t>(block[t * 4 + k]);
            }
            w[t] = v;
        }
        for (std::size_t t = 16; t < 64; ++t) {
            const uint32_t s0 = rotr(w[t - 15], 7) ^ rotr(w[t - 15], 18) ^ (w[t - 15] >> 3);
            const uint32_t s1 = rotr(w[t - 2], 17) ^ rotr(w[t - 2], 19) ^ (w[t - 2] >> 10);
            w[t] = w[t - 16] + s0 + w[t - 7] + s1;
        }

        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (std::size_t t = 0; t < 64; ++t) {
            const uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ (~e & g);
            const uint32_t t1 = hh + s1 + ch + kRoundK[t] + w[t];
            const uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = s0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    std::array<std::byte, 128> tail_{};
    std::size_t tail_size_ = 0;
    uint64_t bit_len_ = 0;
};

}   // namespace

ContentId sha256(const std::span<const std::byte> data) {
    Sha256State state;
    state.update(data);
    return state.finish();
}

ContentId sha256_concat(const std::span<const std::byte> prefix,
                        const std::span<const std::byte> suffix) {
    Sha256State state;
    state.update(prefix);
    state.update(suffix);
    return state.finish();
}

ContentId chain_hash(const ContentId& prev, const std::span<const std::byte> canonical) {
    return sha256_concat(prev.bytes, canonical);
}

std::array<std::byte, 32> hmac_sha256(const std::span<const std::byte> key,
                                      const std::span<const std::byte> data) {
    std::array<std::byte, 64> block{};
    if (key.size() > block.size()) {
        const auto hashed = sha256(key);
        std::copy(hashed.bytes.begin(), hashed.bytes.end(), block.begin());
    } else {
        std::copy(key.begin(), key.end(), block.begin());
    }
    std::array<std::byte, 64> inner_pad{};
    std::array<std::byte, 64> outer_pad{};
    for (std::size_t i = 0; i < block.size(); ++i) {
        const auto byte = std::to_integer<uint8_t>(block[i]);
        inner_pad[i] = std::byte{static_cast<uint8_t>(byte ^ 0x36u)};
        outer_pad[i] = std::byte{static_cast<uint8_t>(byte ^ 0x5cu)};
    }
    Sha256State inner;
    inner.update(inner_pad);
    inner.update(data);
    const auto inner_digest = inner.finish();
    Sha256State outer;
    outer.update(outer_pad);
    outer.update(inner_digest.bytes);
    const auto digest = outer.finish();
    return digest.bytes;
}

uint32_t crc32c(const std::span<const std::byte> data, uint32_t crc) {
    static constexpr uint32_t kPoly = 0x82F63B78u;   // 反射 Castagnoli
    static const std::array<uint32_t, 256> kTable = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (c >> 1) ^ kPoly : (c >> 1);
            t[i] = c;
        }
        return t;
    }();

    uint32_t cur = ~crc;
    for (auto byte : data) {
        cur = kTable[(cur ^ std::to_integer<uint32_t>(byte)) & 0xFFu] ^ (cur >> 8);
    }
    return ~cur;
}

}   // namespace oly
