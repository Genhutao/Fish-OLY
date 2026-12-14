// Bounded canonical transport for durable install candidates.
#pragma once

#include "oly/cell/store.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace oly::cell {

inline constexpr std::uint32_t commit_batch_codec_version = 1;
// Exact whole-frame cap, including magic, versions and all framing overhead.
inline constexpr std::size_t max_commit_batch_payload_bytes = 16 * 1024 * 1024;

// Wire v1: ASCII OLYB, big-endian u32 codec version and u32 cell schema version,
// then all 16 CommitBatch fields in declaration order, recursively. Integers are
// big endian; signed values use two's-complement i64. IDs/hashes are raw 16/32
// bytes. Enums use declaration-order u8 tags; optional tags are exactly 0/1.
// Strings (opaque bytes), blobs and vectors use u32 lengths/counts. Vector order
// is preserved; counts obey validate_batch. Trailing bytes are forbidden.
// Decode preflights the entire structure without allocating owned data, then
// decodes and calls validate_batch; encode also calls validate_batch. Empty
// current_state is valid here; its meaning belongs to the installing adapter.
// Full authentication bytes are preserved. Neither operation authenticates,
// establishes freshness, authorizes installation, nor replaces transaction checks.
Result<std::vector<std::byte>> encode_commit_batch(const CommitBatch& value);
Result<CommitBatch> decode_commit_batch(std::span<const std::byte> payload);

// Stable reference material for a durable candidate. The command ID is derived
// from the full TaskResultKey and canonical OLYB bytes; the digest covers OLYB
// bytes only. This is identity/deduplication material, not authorization.
// Use the same encoding pass for page byte accounting and reference verification.
struct MeasuredInstallCandidateRef {
    InstallCandidateRef ref;
    std::size_t encoded_bytes{};
};
Result<MeasuredInstallCandidateRef> measure_install_candidate_ref(const TaskResultKey& key,
                                                                 const CommitBatch& batch);
Result<InstallCandidateRef> install_candidate_ref(const TaskResultKey& key,
                                                   const CommitBatch& batch);

} // namespace oly::cell
