#pragma once

#include "oly/core/result.hpp"
#include "oly/events/envelope.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

namespace oly::logdb {

class SegmentStore;
class JournalDomain;

struct JournalWriteTarget {
    JournalDomain* domain = nullptr;
    events::StreamRef stream;
};

// Non-owning physical destination. Shared writes also carry the bound logical stream.
using WriteTarget = std::variant<std::nullptr_t, SegmentStore*, JournalWriteTarget>;

struct TailRead {
    std::vector<events::EventEnvelope> events;   // ascending seq
    bool truncated = false;   // scan budget exhausted, not end of history
};

// One logical stream. Const reads may run concurrently with the writer and may do
// disk I/O; serve them off the reactor. The caller supplies its own publication fence.
class StreamReader {
public:
    virtual ~StreamReader() = default;
    // Identity is stable for the lifetime of the handle; ranges use the stream's own seq.
    virtual const events::StreamRef& stream_ref() const noexcept = 0;

    // Up to limit consecutive records from the inclusive lower bound. A short result
    // denotes the readable end, not an internal page-size limit.
    virtual Result<std::vector<events::EventEnvelope>> read_range(uint64_t from_seq,
                                                                  std::size_t limit) const = 0;
    // Up to limit matches older than before_seq, returned in ascending order.
    virtual Result<TailRead> read_tail(uint64_t before_seq, std::size_t limit,
                                      std::string_view type_filter = {},
                                      std::size_t record_budget = 0) const = 0;
};

// The owner uses the same stream for boot/settlement, replay and the write lane.
// Direct append requires exclusive write ownership; live writes go to the lane.
class StreamLog : public StreamReader {
public:
    virtual Result<void> append(std::span<events::EventEnvelope> batch) = 0;
    // Stable while the handle is resident; target writes must be visible through this reader.
    virtual WriteTarget write_target() noexcept = 0;

    virtual uint64_t head_seq() const noexcept = 0;
    virtual std::optional<uint64_t> committed_seq() const noexcept = 0;  // readable, not a proof of sync
    // Check the policy before using the sync cursor as evidence. After reopen,
    // sync_recovered_prefix must establish that evidence before publishing it.
    virtual bool sync_is_durable() const noexcept = 0;
    virtual std::optional<uint64_t> durable_seq() const noexcept = 0;

    // Exclusive recovery: establish proof for this stream before exposing it. Shared
    // targets may reuse the proof from the same verified, synchronized domain reopen.
    virtual Result<void> sync_recovered_prefix() = 0;
};

}   // namespace oly::logdb
