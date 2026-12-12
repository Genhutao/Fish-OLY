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

} // namespace oly::cell_svc
