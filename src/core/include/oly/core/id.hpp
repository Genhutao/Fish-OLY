// OLY · core —— 强类型 ID（02 §1）：实体用 ULID（时间前缀有序），内容用 SHA-256。
// 标签类型防串用：PrincipalId 与 SessionId 不可能被编译器互换。
#pragma once

#include "oly/core/ulid.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace oly {

// —— 64 位桶键的唯一实现 ——
// 全库所有「把定长标识前 8 字节压成 uint64」的派生键（配额台账主体/世界键、
// 域注册表表键、在场表键、会话分片键、轮式定时器键）都必须走这里。
// 曾有三份手写实现且字节序相反（ulid 小端 / ulid_key 大端 / SessionRuntime::key 大端）；
// 各体系内部自洽故不是活 bug，但多份镜像必然漂移（05 §R10），已收敛为单一定义。

// 首个 8 字节按小端组装（byte[0] 落最低位）。
// 取值：任何「只是要个稳定 64 位散列键」的场合——不要求字典序保序。
inline uint64_t le64_key(const std::byte* p) noexcept {
    uint64_t k = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        k |= static_cast<uint64_t>(std::to_integer<uint8_t>(p[i])) << (8 * i);
    }
    return k;
}

// 首个 8 字节按大端组装（byte[7] 落最低位）——与字节串的字典序同序。
// 取值：需要「键序 == 字节序」的场合（轮式定时器按 key 排序遍历等）。
inline uint64_t be64_key(const std::byte* p) noexcept {
    uint64_t k = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        k = (k << 8) | std::to_integer<uint64_t>(p[i]);
    }
    return k;
}

template <typename Tag>
class UlidId {
public:
    UlidId() = default;
    static UlidId from_bytes(Ulid::Bytes b) { return UlidId{b}; }
    static std::optional<UlidId> from_string(std::string_view s) {
        if (auto raw = decode_ulid(s)) return from_bytes(*raw);
        return std::nullopt;
    }

    const Ulid::Bytes& bytes() const noexcept { return bytes_; }
    std::string str() const { return encode_ulid(bytes_); }
    bool is_nil() const noexcept { return bytes_ == Ulid::Bytes{}; }
    // 64 位桶键（前 8 字节 LE）：配额等键控表的派生键（不要求保序）
    uint64_t key() const noexcept { return le64_key(bytes_.data()); }

    friend bool operator==(const UlidId&, const UlidId&) = default;
    friend auto operator<=>(const UlidId&, const UlidId&) = default;

private:
    explicit UlidId(Ulid::Bytes b) : bytes_(b) {}
    Ulid::Bytes bytes_{};
};

struct TagPrincipal {};
struct TagSession {};
struct TagEvent {};
struct TagCommand {};
struct TagMemory {};

using PrincipalId = UlidId<TagPrincipal>;
using SessionId   = UlidId<TagSession>;
using EventId     = UlidId<TagEvent>;
using CommandId   = UlidId<TagCommand>;
using MemoryId    = UlidId<TagMemory>;

// 内容标识：不可变 blob 的 SHA-256（02 §1 内容寻址）。哈希链值同型（04 §3）。
struct ContentId {
    std::array<std::byte, 32> bytes{};

    static ContentId from_bytes(std::array<std::byte, 32> b) {
        ContentId c;
        c.bytes = b;
        return c;
    }

    bool is_nil() const noexcept { return bytes == std::array<std::byte, 32>{}; }
    std::string str() const;   // 64 位小写 hex

    // 64 位桶键（前 8 字节 LE）：世界预算等键控表的派生键
    uint64_t key() const noexcept { return le64_key(bytes.data()); }

    friend bool operator==(const ContentId&, const ContentId&) = default;
    friend auto operator<=>(const ContentId&, const ContentId&) = default;
};

}   // namespace oly

template <typename Tag>
struct std::hash<oly::UlidId<Tag>> {
    std::size_t operator()(const oly::UlidId<Tag>& id) const noexcept {
        const auto& b = id.bytes();
        std::size_t h = 1469598103934665603ull;   // FNV-1a
        for (auto byte : b) {
            h ^= std::to_integer<std::size_t>(byte);
            h *= 1099511628211ull;
        }
        return h;
    }
};

template <>
struct std::hash<oly::ContentId> {
    std::size_t operator()(const oly::ContentId& id) const noexcept {
        std::size_t h = 1469598103934665603ull;
        for (auto byte : id.bytes) {
            h ^= std::to_integer<std::size_t>(byte);
            h *= 1099511628211ull;
        }
        return h;
    }
};
