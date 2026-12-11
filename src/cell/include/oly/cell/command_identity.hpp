// OLY · Cell: server-authenticated command windows and canonical request digests.
#pragma once

#include "oly/cell/types.hpp"

#include <array>
#include <span>
#include <string>
#include <vector>

namespace oly::cell {

inline constexpr std::uint32_t command_identity_version = 1;
inline constexpr std::uint32_t request_digest_version = 1;

struct CommandKey {
    StreamKey resource;
    PrincipalId principal;
    std::string action;
    CommandId command;
    friend bool operator==(const CommandKey&, const CommandKey&) = default;
};

// The signature binds the COMPLETE key, format, issuer generation and absolute times.
// Clients cannot extend an expired key by editing a timestamp. Generation/key retirement
// must retain verification material for the promised identity/audit retention horizon.
struct CommandIdentity {
    std::uint32_t format{command_identity_version};
    CommandKey key;
    Generation issuer_generation;
    UnixMillis issued_at;
    UnixMillis admission_until; // Exclusive; has no authority over accepted work's lifetime.
    ContentId authentication;
};
struct IdentitySigningKey {
    Generation generation;
    std::array<std::byte, 32> secret{};
    UnixMillis issue_from;
    UnixMillis issue_until;
    std::int64_t max_window_ms{};
};

// Trusted application composition supplies a key from a durable, access-controlled
// keyring and a fresh server-allocated CommandId. It MUST NOT re-sign an old command
// nonce with a later window, including after receipt GC. This primitive is not a
// client nonce-signing service. No default key, key generation, transport or IdP is implied.
Result<CommandIdentity> issue_identity(const CommandKey& key, UnixMillis issued_at,
                                      UnixMillis admission_until, const IdentitySigningKey& issuer);
// Authenticity only: use for lookup of accepted/unknown work even after expiry.
Result<void> authenticate_identity(const CommandIdentity& identity, const IdentitySigningKey& issuer);
Result<void> check_new_admission(const CommandIdentity& identity, const IdentitySigningKey& issuer,
                                 UnixMillis authoritative_now);

struct RequestField {
    std::string name;
    std::vector<std::byte> value;
};
struct CanonicalRequest {
    std::uint32_t schema_version{1};
    std::vector<RequestField> fields;
};
struct RequestDigest {
    std::uint32_t version{request_digest_version};
    ContentId hash;
    friend bool operator==(const RequestDigest&, const RequestDigest&) = default;
};

// v1: domain-separated SHA-256, complete scope (excluding command nonce), request
// schema, sorted unique ASCII field names, big-endian u64 lengths and opaque values.
// Values must use the operation schema's canonical encoding; raw JSON is NOT normalized.
// An absent field differs from an empty field. Duplicate names and oversized input fail.
Result<RequestDigest> digest_request(const CommandKey& scope, const CanonicalRequest& request);
inline constexpr std::size_t max_canonical_request_bytes = 1024 * 1024;
inline constexpr std::size_t max_canonical_request_fields = 256;

} // namespace oly::cell
