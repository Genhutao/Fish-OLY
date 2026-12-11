#include "oly/cell/command_identity.hpp"

#include <oly/core/hash.hpp>

#include <algorithm>
#include <limits>
#include <string_view>

namespace oly::cell {
namespace {
using Bytes = std::vector<std::byte>;

void append_u64(Bytes& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xffu));
    }
}
void append_bytes(Bytes& out, std::span<const std::byte> bytes) {
    append_u64(out, bytes.size());
    out.insert(out.end(), bytes.begin(), bytes.end());
}
void append_text(Bytes& out, std::string_view text) {
    append_bytes(out, std::as_bytes(std::span{text.data(), text.size()}));
}
bool valid_name(std::string_view value) {
    if (value.empty() || value.size() > 128) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
    });
}
Result<void> valid_scope(const CommandKey& key) {
    if (key.resource.tenant.is_nil() || key.resource.stream.is_nil() ||
        key.principal.is_nil() || key.command.is_nil() || !valid_name(key.action)) {
        return unexpected(err("cell.invalid_command_key"));
    }
    return {};
}
void append_scope(Bytes& bytes, const CommandKey& key) {
    append_bytes(bytes, key.resource.tenant.bytes());
    append_bytes(bytes, key.principal.bytes());
    append_bytes(bytes, key.resource.stream.bytes());
    append_text(bytes, key.action);
}
Bytes identity_message(const CommandIdentity& identity) {
    Bytes bytes;
    append_text(bytes, "oly.cell.command-identity");
    append_u64(bytes, identity.format);
    append_scope(bytes, identity.key);
    append_bytes(bytes, identity.key.command.bytes());
    append_u64(bytes, static_cast<std::uint64_t>(identity.issuer_generation.value));
    append_u64(bytes, static_cast<std::uint64_t>(identity.issued_at.value));
    append_u64(bytes, static_cast<std::uint64_t>(identity.admission_until.value));
    return bytes;
}
ContentId hmac_sha256(const std::array<std::byte, 32>& key, std::span<const std::byte> message) {
    Bytes inner(64, std::byte{0x36});
    Bytes outer(64, std::byte{0x5c});
    for (std::size_t i = 0; i < key.size(); ++i) {
        inner[i] ^= key[i];
        outer[i] ^= key[i];
    }
    inner.insert(inner.end(), message.begin(), message.end());
    const auto hash = sha256(inner);
    outer.insert(outer.end(), hash.bytes.begin(), hash.bytes.end());
    return sha256(outer);
}
Result<void> valid_window(const CommandIdentity& identity, const IdentitySigningKey& issuer) {
    if (auto valid = valid_scope(identity.key); !valid) return valid;
    if (identity.format != command_identity_version || issuer.generation.value <= 0 ||
        identity.issuer_generation != issuer.generation || issuer.issue_from.value < 0 ||
        issuer.issue_until <= issuer.issue_from || issuer.max_window_ms <= 0 ||
        issuer.secret == std::array<std::byte, 32>{} ||
        identity.issued_at < issuer.issue_from || identity.issued_at >= issuer.issue_until ||
        identity.admission_until <= identity.issued_at ||
        identity.admission_until.value - identity.issued_at.value > issuer.max_window_ms) {
        return unexpected(err("cell.invalid_identity"));
    }
    return {};
}
} // namespace

Result<CommandIdentity> issue_identity(const CommandKey& key, UnixMillis issued_at,
                                      UnixMillis admission_until, const IdentitySigningKey& issuer) {
    CommandIdentity identity{command_identity_version, key, issuer.generation,
                             issued_at, admission_until, {}};
    if (auto valid = valid_window(identity, issuer); !valid) return unexpected(valid.error());
    identity.authentication = hmac_sha256(issuer.secret, identity_message(identity));
    return identity;
}

Result<void> authenticate_identity(const CommandIdentity& identity, const IdentitySigningKey& issuer) {
    if (auto valid = valid_window(identity, issuer); !valid) return valid;
    const auto expected = hmac_sha256(issuer.secret, identity_message(identity));
    // Fixed-length accumulated comparison; no early exit on the first differing byte.
    unsigned difference = 0;
    for (std::size_t i = 0; i < expected.bytes.size(); ++i) {
        difference |= std::to_integer<unsigned>(expected.bytes[i] ^ identity.authentication.bytes[i]);
    }
    if (difference != 0) return unexpected(err("cell.identity_authentication_failed"));
    return {};
}

Result<void> check_new_admission(const CommandIdentity& identity, const IdentitySigningKey& issuer,
                                 UnixMillis authoritative_now) {
    if (auto authenticated = authenticate_identity(identity, issuer); !authenticated) return authenticated;
    if (authoritative_now < identity.issued_at) return unexpected(err("cell.identity_not_yet_valid"));
    if (authoritative_now >= identity.admission_until) return unexpected(err("cell.identity_expired"));
    return {};
}

Result<RequestDigest> digest_request(const CommandKey& scope, const CanonicalRequest& request) {
    if (auto valid = valid_scope(scope); !valid) return unexpected(valid.error());
    if (request.schema_version == 0 || request.fields.size() > max_canonical_request_fields) {
        return unexpected(err("cell.invalid_request_schema"));
    }
    std::vector<const RequestField*> fields;
    fields.reserve(request.fields.size());
    std::size_t size = 256; // Includes fixed identity and framing overhead.
    for (const auto& field : request.fields) {
        if (!valid_name(field.name)) return unexpected(err("cell.invalid_request_field"));
        const auto overhead = field.name.size() + 16;
        if (size > max_canonical_request_bytes - overhead ||
            field.value.size() > max_canonical_request_bytes - size - overhead) {
            return unexpected(err("cell.request_too_large"));
        }
        size += overhead + field.value.size();
        fields.push_back(&field);
    }
    std::sort(fields.begin(), fields.end(), [](const auto* a, const auto* b) { return a->name < b->name; });
    Bytes bytes;
    bytes.reserve(size);
    append_text(bytes, "oly.cell.canonical-request");
    append_u64(bytes, request_digest_version);
    append_scope(bytes, scope);
    append_u64(bytes, request.schema_version);
    append_u64(bytes, fields.size());
    std::string_view previous;
    for (const auto* field : fields) {
        if (field->name == previous) return unexpected(err("cell.duplicate_request_field"));
        append_text(bytes, field->name);
        append_bytes(bytes, field->value);
        previous = field->name;
    }
    if (bytes.size() > max_canonical_request_bytes) return unexpected(err("cell.request_too_large"));
    return RequestDigest{request_digest_version, sha256(bytes)};
}

} // namespace oly::cell
