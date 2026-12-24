#include "oly/api/external_identity.hpp"

#include "oly/core/bytes.hpp"
#include "oly/core/hash.hpp"
#include "oly/core/ulid.hpp"

#include <boost/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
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

Result<void> validate_external_issuers(const std::span<const ExternalIssuer> issuers) {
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
        if (issuer.secret.size() < kMinExternalSecretBytes ||
            issuer.secret.size() > kMaxExternalSecretBytes) {
            return unexpected(ext_error("external_issuer.secret_invalid",
                                        "issuer secret must be 32..64 bytes"));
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
    if (!version.has_value() || *version != kIssuerFileVersion) {
        return corrupt("unsupported version");
    }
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
        if (object.size() != 3 || !object.contains("issuer") || !object.contains("audience") ||
            !object.contains("secret_hex")) {
            return corrupt("issuer entry must contain exactly issuer, audience and secret_hex");
        }
        if (!object.at("issuer").is_string() || !object.at("audience").is_string() ||
            !object.at("secret_hex").is_string()) {
            return corrupt("issuer entry fields must be strings");
        }
        ExternalIssuer issuer;
        issuer.issuer = std::string{object.at("issuer").as_string()};
        issuer.audience = std::string{object.at("audience").as_string()};
        const auto raw = from_hex(object.at("secret_hex").as_string());
        if (!raw.has_value()) {
            return corrupt("issuer secret_hex is not valid hexadecimal");
        }
        issuer.secret = *raw;
        out.push_back(std::move(issuer));
    }
    auto validated = validate_external_issuers(out);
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
        header_seg.size() > 1024 || payload_seg.size() > 6144 || signature_seg.size() > 512) {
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
    if (alg_it == header->end() || !alg_it->value().is_string() ||
        alg_it->value().as_string() != "HS256") {
        return malformed("assertion alg must be HS256");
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

}   // namespace oly::api
