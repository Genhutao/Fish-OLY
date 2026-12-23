// OLY · api —— 持久 API 凭据快照（SHA-256 摘要 + 元数据，绝不落 Bearer 明文）。
// 单文件整体替换：临时文件写入 → flush/fsync → 原子 rename。读取严格校验版本、
// 字段类型、摘要唯一性与上限；损坏/不可读一律 fail closed，不静默丢撤销记录。
#pragma once

#include "oly/api/auth.hpp"
#include "oly/core/result.hpp"

#include <filesystem>
#include <vector>

namespace oly::api {

// 快照文件本身上界（16 MiB）；超过直接拒绝，避免异常文件拖垮启动内存。
inline constexpr std::size_t kMaxCredentialFileBytes = 16u << 20;
// 单文件记录上限（与装配容量上限一致）。
inline constexpr std::size_t kMaxCredentialRecords = 65536;

// 读取凭据快照。文件不存在返回空记录（首次启动）；存在但不可读/超限/损坏返回
// `api.credentials_unreadable` / `api.credentials_too_large` / `api.credentials_corrupt`。
Result<std::vector<CredentialRecord>> load_credential_file(
    const std::filesystem::path& path);

// 原子替换凭据快照（按摘要升序输出，确定性文本）。自动创建父目录。失败返回
// `api.credentials_write_failed`；失败时目标文件保持原内容，临时文件被清理。
Result<void> save_credential_file(const std::filesystem::path& path,
                                  std::vector<CredentialRecord> records);

}   // namespace oly::api
