// OLY · core —— 哈希原语：SHA-256（事件哈希链 + 内容寻址）与 CRC-32C（段批次校验）。
// 当前为独立实现；sha256 的接口即换型点（libcrypto/EVP，05 §10），调用方无感。
#pragma once

#include "oly/core/id.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace oly {

ContentId sha256(std::span<const std::byte> data);

// SHA-256(prefix ‖ suffix)，不分配或复制拼接输入缓冲。
ContentId sha256_concat(std::span<const std::byte> prefix, std::span<const std::byte> suffix);

// 链式哈希：hash = SHA-256(prev ‖ canonical)。事件流哈希链（04 §3）。
ContentId chain_hash(const ContentId& prev, std::span<const std::byte> canonical);

// HMAC-SHA256（RFC 2104）：外部身份断言签名校验。密钥任意长度（>64 字节先哈希）；
// 返回原始 32 字节标签，比较由调用方以常量时间完成。
std::array<std::byte, 32> hmac_sha256(std::span<const std::byte> key,
                                      std::span<const std::byte> data);

// CRC-32C（Castagnoli）：段文件批次完整性（05 §2）。crc 为前段续算值。
uint32_t crc32c(std::span<const std::byte> data, uint32_t crc = 0);

}   // namespace oly
