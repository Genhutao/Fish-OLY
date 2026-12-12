// Bounded framing of owned task recovery evidence; no storage or authority effects.
#pragma once

#include "oly/cell_svc/task_runner.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace oly::cell_svc {

inline constexpr std::uint32_t task_handoff_codec_version = 1;
inline constexpr std::size_t max_task_handoff_snapshot_bytes = 64 * 1024 * 1024;
inline constexpr std::size_t max_task_handoff_known_results = 64;
inline constexpr std::size_t max_task_handoff_unresolved_claims = 192;
inline constexpr std::size_t max_task_handoff_error_code_bytes = 128;
inline constexpr std::size_t max_task_handoff_error_message_bytes = 1024;

struct TaskHandoffSnapshot {
    // Stable, non-secret store identity supplied by assembly, never a connection string.
    ContentId store_namespace;
    // Non-nil, assembly-generated unique identity. This codec cannot establish uniqueness.
    CommandId handoff_id;
    cell::PartitionId partition;
    cell::OwnerEpoch source_epoch;
    TaskRunnerHandoff handoff;
};

// Borrow immutable worker reports without copying their result object graph.
// The referenced handoff must remain alive and unchanged throughout encoding.
struct TaskHandoffSnapshotView {
    ContentId store_namespace;
    CommandId handoff_id;
    cell::PartitionId partition;
    cell::OwnerEpoch source_epoch;
    const TaskRunnerHandoff& handoff;
};

// Wire v1, in order: ASCII OLYH; u32 version, cell schema version, total frame
// bytes; namespace[32]; handoff ULID[16]; u32 partition; i64 source epoch;
// u32 known count, unresolved count; u32-length-prefixed collection error code
// and message; each known entry as u32 length + independent OLYC recovery frame;
// each unresolved entry as u32 length (exactly 72) + task[16], tenant[16],
// stream[16], i64 epoch, generation, attempt; finally SHA-256[32] over ALL
// preceding header and payload bytes. Integers are big endian, strings opaque.
// Counts, lengths, versions, complete consumption, checksum and partition scope
// are checked. All entry structures are preflighted before decoding allocations.
// Ordering, duplicate refs and refs overlapping known results are preserved.
// Original, journal and pending-install epochs may differ from source_epoch.
// The fixed 64 MiB cap INCLUDES framing/checksum and can reject a handoff whose
// individually valid entries fit their own limits. Errors never consume caller
// ownership and never silently truncate. No filesystem, authentication, replay,
// freshness, current ownership or installation authority is provided: decoded
// flags, IDs and epochs are evidence only, to be checked against current state.
Result<std::vector<std::byte>> encode_task_handoff_snapshot(const TaskHandoffSnapshot& value);
Result<std::vector<std::byte>> encode_task_handoff_snapshot(TaskHandoffSnapshotView value);
Result<TaskHandoffSnapshot> decode_task_handoff_snapshot(std::span<const std::byte> payload);

} // namespace oly::cell_svc
