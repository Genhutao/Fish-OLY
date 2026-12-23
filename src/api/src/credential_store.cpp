#include "oly/api/credential_store.hpp"

#include "oly/core/bytes.hpp"
#include "oly/core/ulid.hpp"

#include <boost/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <system_error>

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

constexpr std::uint64_t kCredentialFileVersion = 1;

Error store_error(const char* code, std::string message) {
    return Error{code, std::move(message)};
}

std::optional<ContentId> parse_digest(const std::string_view text) {
    if (text.size() != 64) return std::nullopt;
    const auto raw = from_hex(text);
    if (!raw.has_value() || raw->size() != 32) return std::nullopt;
    std::array<std::byte, 32> bytes{};
    std::copy(raw->begin(), raw->end(), bytes.begin());
    return ContentId::from_bytes(bytes);
}

std::optional<std::uint64_t> json_u64(const bj::value& value) {
    if (value.is_uint64()) return value.as_uint64();
    if (value.is_int64() && value.as_int64() >= 0) {
        return static_cast<std::uint64_t>(value.as_int64());
    }
    return std::nullopt;
}

std::optional<std::uint64_t> optional_ms(const bj::object& object, const char* key,
                                         bool& ok) {
    const auto it = object.find(key);
    if (it == object.end()) {
        ok = false;
        return std::nullopt;
    }
    if (it->value().is_null()) return std::nullopt;
    const auto value = json_u64(it->value());
    if (!value.has_value()) {
        ok = false;
        return std::nullopt;
    }
    return value;
}

Result<std::vector<CredentialRecord>> corrupt(const char* detail) {
    return unexpected(store_error("api.credentials_corrupt",
                                  std::string{"credential store is invalid: "} + detail));
}

}   // namespace

Result<std::vector<CredentialRecord>> load_credential_file(
    const std::filesystem::path& path) {
    std::error_code ec;
    const auto exists = std::filesystem::exists(path, ec);
    if (ec) {
        return unexpected(store_error("api.credentials_unreadable",
                                      "credential store cannot be inspected"));
    }
    if (!exists) return std::vector<CredentialRecord>{};
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return unexpected(store_error("api.credentials_unreadable",
                                      "credential store is not a regular file"));
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        return unexpected(store_error("api.credentials_unreadable",
                                      "credential store size cannot be read"));
    }
    if (size > kMaxCredentialFileBytes) {
        return unexpected(store_error("api.credentials_too_large",
                                      "credential store exceeds size limit"));
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return unexpected(store_error("api.credentials_unreadable",
                                      "credential store cannot be opened"));
    }
    std::string text((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    if (in.bad()) {
        return unexpected(store_error("api.credentials_unreadable",
                                      "credential store read failed"));
    }

    bj::value parsed;
    try {
        parsed = bj::parse(text);
    } catch (...) {
        return corrupt("malformed JSON");
    }
    if (!parsed.is_object()) return corrupt("root must be an object");
    const auto& root = parsed.as_object();
    const auto version_it = root.find("version");
    if (version_it == root.end()) return corrupt("missing version");
    const auto version = json_u64(version_it->value());
    if (!version.has_value() || *version != kCredentialFileVersion) {
        return corrupt("unsupported version");
    }
    const auto credentials_it = root.find("credentials");
    if (credentials_it == root.end() || !credentials_it->value().is_array()) {
        return corrupt("missing credentials array");
    }
    const auto& array = credentials_it->value().as_array();
    if (array.size() > kMaxCredentialRecords) return corrupt("too many records");

    std::vector<CredentialRecord> out;
    out.reserve(array.size());
    for (const auto& item : array) {
        if (!item.is_object()) return corrupt("credential must be an object");
        const auto& object = item.as_object();
        const auto digest_it = object.find("digest");
        const auto principal_it = object.find("principal");
        const auto kind_it = object.find("kind");
        const auto scopes_it = object.find("scopes");
        const auto created_it = object.find("created_at_ms");
        if (digest_it == object.end() || !digest_it->value().is_string()) {
            return corrupt("digest missing");
        }
        const auto digest = parse_digest(digest_it->value().as_string().c_str());
        if (!digest.has_value()) return corrupt("digest invalid");
        if (principal_it == object.end() || !principal_it->value().is_string()) {
            return corrupt("principal missing");
        }
        const auto principal =
            PrincipalId::from_string(principal_it->value().as_string().c_str());
        if (!principal.has_value() || principal->is_nil()) {
            return corrupt("principal invalid");
        }
        if (kind_it == object.end() || !kind_it->value().is_string()) {
            return corrupt("kind missing");
        }
        const auto kind_text = kind_it->value().as_string();
        TokenKind kind{};
        if (kind_text == "user") {
            kind = TokenKind::User;
        } else if (kind_text == "service") {
            kind = TokenKind::Service;
        } else {
            return corrupt("kind invalid");
        }
        if (scopes_it == object.end()) return corrupt("scopes missing");
        const auto scopes_value = json_u64(scopes_it->value());
        if (!scopes_value.has_value() || *scopes_value > kScopeAll) {
            return corrupt("scopes invalid");
        }
        if (kind == TokenKind::Service && *scopes_value == 0) {
            return corrupt("service scopes empty");
        }
        if (kind == TokenKind::User && *scopes_value != kScopeAll) {
            return corrupt("user scopes invalid");
        }
        if (created_it == object.end()) return corrupt("created_at_ms missing");
        const auto created = json_u64(created_it->value());
        if (!created.has_value()) return corrupt("created_at_ms invalid");
        bool expires_ok = true;
        bool revoked_ok = true;
        const auto expires = optional_ms(object, "expires_at_ms", expires_ok);
        if (!expires_ok) return corrupt("expires_at_ms invalid");
        const auto revoked = optional_ms(object, "revoked_at_ms", revoked_ok);
        if (!revoked_ok) return corrupt("revoked_at_ms invalid");
        if (expires.has_value() && *expires < *created) {
            return corrupt("expires_at_ms before created_at_ms");
        }
        if (revoked.has_value() && *revoked < *created) {
            return corrupt("revoked_at_ms before created_at_ms");
        }

        Credential credential;
        credential.principal = *principal;
        credential.kind = kind;
        credential.scopes = static_cast<std::uint32_t>(*scopes_value);
        credential.created_at_ms = *created;
        credential.expires_at_ms = expires;
        credential.revoked_at_ms = revoked;
        out.push_back(CredentialRecord{*digest, credential});
    }
    std::sort(out.begin(), out.end(),
              [](const CredentialRecord& lhs, const CredentialRecord& rhs) {
                  return lhs.digest < rhs.digest;
              });
    for (std::size_t i = 1; i < out.size(); ++i) {
        if (out[i - 1].digest == out[i].digest) return corrupt("duplicate digest");
    }
    return out;
}

Result<void> save_credential_file(const std::filesystem::path& path,
                                  std::vector<CredentialRecord> records) {
    if (path.empty()) {
        return unexpected(store_error("api.credentials_write_failed",
                                      "credential store path is empty"));
    }
    if (records.size() > kMaxCredentialRecords) {
        return unexpected(store_error("api.credentials_write_failed",
                                      "credential store exceeds record limit"));
    }
    std::sort(records.begin(), records.end(),
              [](const CredentialRecord& lhs, const CredentialRecord& rhs) {
                  return lhs.digest < rhs.digest;
              });
    for (std::size_t i = 1; i < records.size(); ++i) {
        if (records[i - 1].digest == records[i].digest) {
            return unexpected(store_error("api.credentials_write_failed",
                                          "duplicate credential digest"));
        }
    }

    bj::array array;
    array.reserve(records.size());
    for (const auto& record : records) {
        bj::object item;
        item["digest"] = record.digest.str();
        item["principal"] = record.credential.principal.str();
        item["kind"] = record.credential.is_service() ? "service" : "user";
        item["scopes"] = record.credential.scopes;
        item["created_at_ms"] = record.credential.created_at_ms;
        if (record.credential.expires_at_ms.has_value()) {
            item["expires_at_ms"] = *record.credential.expires_at_ms;
        } else {
            item["expires_at_ms"] = nullptr;
        }
        if (record.credential.revoked_at_ms.has_value()) {
            item["revoked_at_ms"] = *record.credential.revoked_at_ms;
        } else {
            item["revoked_at_ms"] = nullptr;
        }
        array.push_back(std::move(item));
    }
    bj::object root;
    root["version"] = kCredentialFileVersion;
    root["credentials"] = std::move(array);
    std::string text;
    try {
        text = bj::serialize(root);
    } catch (...) {
        return unexpected(store_error("api.credentials_write_failed",
                                      "credential store serialization failed"));
    }

    const auto parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return unexpected(store_error("api.credentials_write_failed",
                                          "credential store directory unavailable"));
        }
    }
    const auto temp =
        path.parent_path() / (path.filename().string() + ".tmp-" + UlidFactory{}.next().str());
    const auto fail = [&]() {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        return unexpected(store_error("api.credentials_write_failed",
                                      "credential store write failed"));
    };
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return fail();
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) return fail();
    }
    // Flush file contents to stable storage before the rename makes them visible.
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
    // std::filesystem::rename does not consistently replace an existing file on
    // Windows; MoveFileExW with REPLACE_EXISTING is the atomic-replace primitive.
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

}   // namespace oly::api
