#pragma once

#include "oly/logdb/stream_log.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace oly::logdb {

struct JournalCursor {
    // One past the last confirmed sequence, or zero for an empty stream.
    [[nodiscard]] uint64_t next_seq() const noexcept {
        return next_seq_.load(std::memory_order_acquire);
    }

private:
    friend class SharedJournal;
    std::atomic<uint64_t> next_seq_{0};
};

struct JournalBatch {
    std::span<events::EventEnvelope> facts;  // Non-empty, from one exact StreamRef.
};

// One independently durable append domain. There is no implicit repair/truncation:
// open verifies and re-syncs the entire file before exposing any state. commit_ready
// requires an external single writer. Concurrent observers are supported; cold reads
// do synchronous disk I/O and must be called from a read execution domain.
class SharedJournal {
public:
    static constexpr std::size_t kMaxEmptyCursors = 4096;

    struct Options {
        // Recovery policy for a torn tail in the last live segment.
        // Reject (default) keeps the strict "no implicit repair" contract: every byte of the
        // file must be covered by a verified group. Group-segment mode opts into discarding
        // only bytes after the last complete, CRC- and chain-valid group. A complete frame is
        // never discarded, even when its CRC is wrong: it may already have been synced and
        // acknowledged, and a torn write can also extend a file to a full frame length.
        enum class TailRecovery : uint8_t {
            Reject = 0,
            TruncateIncompleteActiveGroup = 1,
        };
        TailRecovery tail_recovery = TailRecovery::Reject;
        // Bounds can only lower the on-disk format limits. A smaller configured bound also
        // applies when reopening an existing file.
        // max_file_bytes is the per-segment limit. A group that no longer fits the active
        // segment seals it and rolls to "<path>.NNNNNN". max_segments bounds total capacity
        // (max_file_bytes * max_segments); reaching it rejects new commits, never deletes
        // confirmed data.
        std::uint64_t max_file_bytes = 512ull << 20;
        std::size_t max_group_bytes = 8u << 20;
        std::uint32_t max_segments = 64;
        // Optional archive directory for sealed segments. Empty = archive disabled.
        // The archive holds byte-identical segment copies plus a CRC catalog; live
        // copies are removed only at a later open, after the catalog is durable.
        std::filesystem::path archive_root;
        // Sealed live segments to keep besides the active one. The startup archive
        // pass moves older sealed segments out until this bound is met.
        std::uint32_t retain_live_segments = 2;
        // Test seam, invoked after a successful real sync and before publication.
        // Returning true reports failure; the seam never replaces or skips the sync.
        bool (*force_sync_failure_for_test)() noexcept = nullptr;
    };

    // Capacity/segment snapshot for operator read surfaces. `active_segment` is the
    // ordinal currently receiving appends; `segment_count` counts all contiguous
    // segments on disk (including archived ones). `total_bytes` includes headers.
    struct Status {
        std::uint32_t active_segment = 0;
        std::size_t segment_count = 0;
        std::size_t live_segments = 0;
        std::size_t archived_segments = 0;
        std::uint64_t total_bytes = 0;
        std::uint64_t live_bytes = 0;
        std::uint64_t archived_bytes = 0;
        std::uint64_t max_file_bytes = 0;
        std::size_t max_group_bytes = 0;
        std::uint32_t max_segments = 0;
        std::uint32_t retain_live_segments = 0;
        std::uint64_t capacity_bytes = 0;
        std::filesystem::path archive_root;
    };

    // Create or recover a journal in an existing directory. An existing empty base file is
    // corrupt; only a trailing rollover segment may be repaired from an interrupted header.
    static Result<std::unique_ptr<SharedJournal>> open(const std::filesystem::path& path);
    static Result<std::unique_ptr<SharedJournal>> open(const std::filesystem::path& path,
                                                      Options options);
    ~SharedJournal();
    SharedJournal(const SharedJournal&) = delete;
    SharedJournal& operator=(const SharedJournal&) = delete;

    // Appends and syncs at most one group. The return value counts whole, non-empty
    // leading batches committed by this call; an empty input returns zero without syncing.
    // Sealed heads, indexes and durable sequences are published only on success.
    Result<std::size_t> commit_ready(std::span<JournalBatch> batches);
    std::uint64_t sync_attempts() const noexcept;
    std::size_t segment_count() const;
    std::uint64_t total_bytes() const noexcept;
    Status status() const;
    std::optional<std::uint64_t> durable_seq(const events::StreamRef& stream) const;
    // True when the confirmed prefix at entry contains at least one record for the stream.
    // Unlike pin_cursor, this never reserves an empty cursor for an unknown stream.
    bool contains(const events::StreamRef& stream) const;
    // Stable for this journal lifetime, including before the first commit. At most
    // kMaxEmptyCursors distinct uncommitted streams can be reserved at once; a first
    // commit frees its reservation. Existing streams are not subject to that quota.
    Result<std::shared_ptr<const JournalCursor>> pin_cursor(const events::StreamRef& stream);

    // Confirmed streams present at entry. The snapshot only feeds discovery/recovery;
    // it is not a cursor and grants no write or read visibility by itself.
    std::vector<events::StreamRef> stream_refs() const;

    // Inclusive lower bound in the confirmed prefix captured at entry; bounded by
    // both the requested limit and the journal's per-window record/byte limits.
    // Continue from the last returned seq + 1.
    Result<std::vector<events::EventEnvelope>> read_range(const events::StreamRef& stream,
                                                          std::uint64_t from_seq,
                                                          std::size_t limit) const;
    // Up to limit matches strictly older than before, ascending and capped by the
    // confirmed prefix at entry. Like SegmentStore, truncated means the scan budget
    // ran out before the limit was met and while older candidates still remained.
    Result<TailRead> read_tail(const events::StreamRef& stream, std::uint64_t before,
                               std::size_t limit, std::string_view type = {},
                               std::size_t budget = 0) const;

private:
    struct Impl;
    explicit SharedJournal(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}   // namespace oly::logdb
