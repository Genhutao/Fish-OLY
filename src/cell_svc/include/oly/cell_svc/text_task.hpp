// OLY · cell_svc: versioned, bounded binary tasks for pure-text model work.
// These codecs are transport/storage contracts, NOT authorization or a runtime executor.
// No JSON is accepted or emitted: the wire form is fixed-width, big endian and length
// framed exactly as documented here. Decoding performs allocation-free bounds checks
// before materializing strings; every length, enum, tag and trailing byte is validated.
#pragma once

#include "oly/cell/contract.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace oly::cell_svc {

// Wire v1 header: ASCII magic, u32 codec version, u32 schema version.
inline constexpr std::uint32_t text_task_codec_version = 1;
inline constexpr std::uint32_t text_task_envelope_schema_version = 1;
inline constexpr std::uint32_t text_task_result_schema_version = 1;

inline constexpr std::size_t max_text_task_prompt_bytes = 64 * 1024;
inline constexpr std::size_t max_text_task_output_bytes = 64 * 1024;
inline constexpr std::size_t max_text_task_name_bytes = 128;
// Executor retention horizon carried in the envelope: >0 and at most 30 days.
inline constexpr std::int64_t max_text_task_receipt_retention_ms =
    30ll * 24 * 60 * 60 * 1000;
// Whole-frame cap. The maximum legal envelope is well below 128 KiB; this bound is
// enforced before decoding and again for every length-prefixed field.
inline constexpr std::size_t max_text_task_envelope_bytes = 128 * 1024;
inline constexpr std::size_t max_text_task_result_bytes = 128 * 1024;

// Envelope v1 carries the complete server-issued origin identity and the canonical
// request digest, so a later claimant can verify scope without re-reading a JSON
// request. provider/model/config_version are server-fixed and bound into the digest.
// prompt is raw valid UTF-8, max_output_bytes is 1..65536, required_permissions is
// non-zero with bit 63 clear.
//
// admission_guard and receipt_retention_ms are trusted server-side derivations, not
// client request fields and not part of the client request digest. The guard is the
// authority snapshot used by the accepting admit transaction; an executor uses it to
// build its first installation batch (and explicitly revalidates before reuse, since
// the stream may have advanced). receipt_retention_ms is the configured, bounded
// retention horizon; an executor computes retain_until from its local wall clock plus
// this duration. Both are validated structurally by the codec.
struct TextTaskEnvelope {
    cell::CommandIdentity origin;
    cell::RequestDigest digest;
    std::string prompt;
    std::uint32_t max_output_bytes{};
    std::string provider;
    std::string model;
    std::string config_version;
    std::uint64_t required_permissions{};
    cell::CommitGuard admission_guard;
    std::int64_t receipt_retention_ms{};
};

// Wire v1, in declaration order:
//   "OLYT", u32 codec, u32 envelope schema,
//   CommandIdentity { u32 format, CommandKey { 16 tenant, 16 stream, 16 principal,
//       u32 action-len + bytes, 16 command }, i64 issuer_generation, i64 issued_at,
//       i64 admission_until, 32 authentication },
//   RequestDigest { u32 version, 32 hash },
//   u32 prompt-len + UTF-8 bytes,
//   u32 max_output_bytes, u32 provider-len + bytes, u32 model-len + bytes,
//   u32 config_version-len + bytes, u64 required_permissions,
//   CommitGuard { u32 partition, i64 epoch, i64 expected.head, i64 expected.state,
//       i64 expected.policy, i64 expected.acl, u64 required_permissions },
//   i64 receipt_retention_ms.
// Signed counters are two's-complement i64; ULIDs/hashes are raw bytes. Trailing
// bytes, unknown versions/enums/tags, nil identities/hashes and out-of-range fields
// are rejected. Authentication is preserved verbatim, never minted here.
// Guard requirements: partition == partition_for(origin stream), epoch > 0, all
// version components >= 0, required_permissions non-zero, bit 63 clear and exactly
// equal to envelope.required_permissions. Retention must be >0 and <=30 days.
Result<std::vector<std::byte>> encode_text_task_envelope(const TextTaskEnvelope& value);
Result<TextTaskEnvelope> decode_text_task_envelope(std::span<const std::byte> payload);

// Result v1 is the bounded terminal output of a text task. Absent token usage is
// represented by an explicit optional tag and must never be read as zero.
struct TextTaskResult {
    std::string output;  // Valid UTF-8, 0..65536 bytes.
    std::string provider; // Printable ASCII, 1..128 bytes.
    std::string model;    // Printable ASCII, 1..128 bytes.
    std::optional<std::uint64_t> input_tokens;
    std::optional<std::uint64_t> output_tokens;
};

// Wire v1: "OLYU", u32 codec, u32 result schema, u32 output-len + bytes,
// u32 provider-len + bytes, u32 model-len + bytes, then each token usage as
// u8 tag (0 absent, 1 present) followed by u64 when present. Trailing bytes
// and tags other than 0/1 are rejected.
Result<std::vector<std::byte>> encode_text_task_result(const TextTaskResult& value);
Result<TextTaskResult> decode_text_task_result(std::span<const std::byte> payload);

} // namespace oly::cell_svc
