// Versioned, bounded transport for owned task results. This is not authorization.
#pragma once

#include "oly/cell_svc/task_runner.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace oly::cell_svc {

inline constexpr std::uint32_t task_result_codec_version = 1;
// Includes the entire frame, not just CommitBatch's business payload.
using cell::max_task_result_payload_bytes;

// Wire v1: ASCII OLYR, u32 codec version, u32 cell schema version, then claim,
// intent, completion, in declaration field order (recursively, including all 16
// CommitBatch fields). Unsigned integers are big endian; signed counters are
// two's-complement i64. ULIDs/hashes are raw 16/32 bytes. Enums are u8, with
// declaration-order tags starting at zero; bool/optional tags are exactly 0/1.
// Strings, byte blobs and vectors have u32 lengths/counts; strings are opaque
// bytes (no UTF-8 conversion). Optionals contain a tag then the present value.
// Commit vectors follow validate_batch's 1024-item limits. Fact schema_version
// belongs to the application and may be any nonzero version; it is not the
// codec/cell/identity/digest schema. Trailing bytes are forbidden.
// Identity authentication and epochs are preserved, never signed or rebound.
// Structural validation does not replace transactional fencing/authorization.
Result<std::vector<std::byte>> encode_task_known_result(const TaskKnownResult& value);
Result<TaskKnownResult> decode_task_known_result(std::span<const std::byte> payload);

inline constexpr std::uint32_t task_result_recovery_codec_version = 2;
// Exact whole-frame cap: 50,331,904 bytes (3 * 16 MiB + 256 bytes framing).
// Original OLYR frame, journal payload and pending CommitBatch wire data each
// retain their own 16 MiB cap; validate_batch's business limits also apply.
// V2 pending data additionally fits canonical OLYB's 16 MiB whole-frame cap,
// including its 12-byte header (at most 16 MiB - 12 bare CommitBatch bytes).
// V1 needs at most 116 extra bytes; v2 adds exactly 96 (212 total), so both
// fit this existing cap without increasing any component or outer OLYH budget.
inline constexpr std::size_t max_task_result_recovery_record_bytes =
    3 * max_task_result_payload_bytes + 256;

// Recovery v1: ASCII OLYC, u32 recovery codec version, u32 cell schema version,
// then the original claim/intent/completion fields (without an OLYR header),
// optional journal_record (claim, codec_version, payload, payload_digest),
// journal_confirmed, optional pending_install_confirmation, requires_revalidation.
// Recovery v2 appends a required successor binding: predecessor id[16], digest[32],
// successor id[16], digest[32], with no additional optional tag. Only values with
// successor_binding encode as v2; all other values retain the exact v1 encoding.
// Both versions are accepted; unknown versions and trailing bytes are rejected.
// Primitive encodings and CommitBatch fields are identical to OLYR v1 above.
// Journal payload must equal the canonical original OLYR v1 bytes and match its
// SHA-256 digest; journal claim must match task scope. The fresh batch must retain
// full original CommandIdentity and RequestDigest. A binding requires both exact
// journal and pending batch; both refs must be non-nil and distinct. The successor
// must equal install_candidate_ref(full journal TaskResultKey, canonical pending
// batch); the predecessor is preserved exactly, never inferred from original data.
// Journal and fresh guard epochs may differ from the original epoch. Runtime flags
// and candidate references are evidence, not proof of durable state.
// Decode preserves evidence only: it never authorizes installation, even when
// requires_revalidation is false or an exact pending confirmation is present.
Result<std::vector<std::byte>> encode_task_result_recovery_record(const TaskKnownResult& value);
Result<TaskKnownResult> decode_task_result_recovery_record(std::span<const std::byte> payload);
// Full shape, bounds and original/journal/fresh linkage validation without allocating
// a recovery frame. Business validation may allocate; no authority is granted.
Result<void> validate_task_result_recovery_record(const TaskKnownResult& value);
// Allocation-free structural sizing / wire preflight for bounded outer frames.
// These check budgets, wire domains and framing only; encode/decode additionally
// validate business structure, full identity linkage and journal SHA-256/bytes.
// Valid inputs allocate nothing; returning an Error on failure may allocate.
Result<std::size_t> measure_task_result_recovery_record(const TaskKnownResult& value);
Result<void> preflight_task_result_recovery_record(std::span<const std::byte> payload);

} // namespace oly::cell_svc
