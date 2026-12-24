#include "oly/core/bytes.hpp"

namespace oly {
namespace {

constexpr char kDigits[] = "0123456789abcdef";

uint32_t hex_value(char c) {
    if (c >= '0' && c <= '9') return static_cast<uint32_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<uint32_t>(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return static_cast<uint32_t>(c - 'A' + 10);
    return 0xFFFF'FFFFu;
}

}   // namespace

std::string to_hex(std::span<const std::byte> data) {
    std::string out;
    out.reserve(data.size() * 2);
    for (auto byte : data) {
        const uint32_t v = std::to_integer<uint32_t>(byte);
        out.push_back(kDigits[v >> 4]);
        out.push_back(kDigits[v & 0xF]);
    }
    return out;
}

std::optional<std::vector<std::byte>> from_hex(std::string_view text) {
    if (text.size() % 2 != 0) return std::nullopt;
    std::vector<std::byte> out;
    out.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const uint32_t hi = hex_value(text[i]);
        const uint32_t lo = hex_value(text[i + 1]);
        if (hi == 0xFFFF'FFFFu || lo == 0xFFFF'FFFFu) return std::nullopt;
        out.push_back(std::byte{static_cast<uint8_t>((hi << 4) | lo)});
    }
    return out;
}

std::string to_base64url(const std::span<const std::byte> data) {
    constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    std::size_t i = 0;
    while (i + 3 <= data.size()) {
        const uint32_t v = (std::to_integer<uint32_t>(data[i]) << 16) |
                           (std::to_integer<uint32_t>(data[i + 1]) << 8) |
                           std::to_integer<uint32_t>(data[i + 2]);
        out.push_back(kAlphabet[(v >> 18) & 0x3F]);
        out.push_back(kAlphabet[(v >> 12) & 0x3F]);
        out.push_back(kAlphabet[(v >> 6) & 0x3F]);
        out.push_back(kAlphabet[v & 0x3F]);
        i += 3;
    }
    const auto remaining = data.size() - i;
    if (remaining == 1) {
        const uint32_t v = std::to_integer<uint32_t>(data[i]) << 16;
        out.push_back(kAlphabet[(v >> 18) & 0x3F]);
        out.push_back(kAlphabet[(v >> 12) & 0x3F]);
    } else if (remaining == 2) {
        const uint32_t v = (std::to_integer<uint32_t>(data[i]) << 16) |
                           (std::to_integer<uint32_t>(data[i + 1]) << 8);
        out.push_back(kAlphabet[(v >> 18) & 0x3F]);
        out.push_back(kAlphabet[(v >> 12) & 0x3F]);
        out.push_back(kAlphabet[(v >> 6) & 0x3F]);
    }
    return out;
}

std::optional<std::vector<std::byte>> from_base64url(const std::string_view text) {
    const auto value_of = [](const char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '-') return 62;
        if (c == '_') return 63;
        return -1;
    };
    if (text.size() % 4 == 1) return std::nullopt;
    std::vector<std::byte> out;
    out.reserve(text.size() / 4 * 3 + 2);
    std::size_t i = 0;
    while (i + 4 <= text.size()) {
        int v[4];
        for (int k = 0; k < 4; ++k) {
            v[k] = value_of(text[i + static_cast<std::size_t>(k)]);
            if (v[k] < 0) return std::nullopt;
        }
        const uint32_t bits = (static_cast<uint32_t>(v[0]) << 18) |
                              (static_cast<uint32_t>(v[1]) << 12) |
                              (static_cast<uint32_t>(v[2]) << 6) |
                              static_cast<uint32_t>(v[3]);
        out.push_back(std::byte{static_cast<uint8_t>((bits >> 16) & 0xFF)});
        out.push_back(std::byte{static_cast<uint8_t>((bits >> 8) & 0xFF)});
        out.push_back(std::byte{static_cast<uint8_t>(bits & 0xFF)});
        i += 4;
    }
    const auto remaining = text.size() - i;
    if (remaining == 0) return out;
    int v[3] = {0, 0, 0};
    for (std::size_t k = 0; k < remaining; ++k) {
        v[k] = value_of(text[i + k]);
        if (v[k] < 0) return std::nullopt;
    }
    if (remaining == 2) {
        // 12 significant bits: the low 4 bits of the second symbol must be zero.
        if ((v[1] & 0x0F) != 0) return std::nullopt;
        const uint32_t bits = (static_cast<uint32_t>(v[0]) << 18) |
                              (static_cast<uint32_t>(v[1]) << 12);
        out.push_back(std::byte{static_cast<uint8_t>((bits >> 16) & 0xFF)});
    } else if (remaining == 3) {
        // 18 significant bits: the low 2 bits of the third symbol must be zero.
        if ((v[2] & 0x03) != 0) return std::nullopt;
        const uint32_t bits = (static_cast<uint32_t>(v[0]) << 18) |
                              (static_cast<uint32_t>(v[1]) << 12) |
                              (static_cast<uint32_t>(v[2]) << 6);
        out.push_back(std::byte{static_cast<uint8_t>((bits >> 16) & 0xFF)});
        out.push_back(std::byte{static_cast<uint8_t>((bits >> 8) & 0xFF)});
    }
    return out;
}

}   // namespace oly
