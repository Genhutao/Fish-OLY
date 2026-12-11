// OLY · Cell N0: complete identities and persisted counters (docs/07 C-ID/C-MOVE).
#pragma once

#include <oly/core/id.hpp>
#include <oly/core/result.hpp>

#include <compare>
#include <cstdint>
#include <initializer_list>
#include <limits>

namespace oly::cell {

struct TagTenant {};
struct TagStream {};
struct TagTask {};
struct TagOutbox {};
struct TagTicket {};
struct TagCell {};
using TenantId = UlidId<TagTenant>;
using StreamId = UlidId<TagStream>;
using TaskId = UlidId<TagTask>;
using OutboxId = UlidId<TagOutbox>;
using TicketId = UlidId<TagTicket>;
using CellId = UlidId<TagCell>;

// Explicit construction prevents mixing seq, state/ACL revisions, epochs and timestamps.
// Persisted counters use PostgreSQL bigint's positive range; validate at port boundaries.
template <typename Tag, typename Rep = std::int64_t>
struct Number {
    Rep value{};
    explicit constexpr Number(Rep v = {}) noexcept : value(v) {}
    friend constexpr bool operator==(Number, Number) = default;
    friend constexpr auto operator<=>(Number, Number) = default;
};
using Sequence = Number<struct TagSequence>;
using Revision = Number<struct TagRevision>;
using OwnerEpoch = Number<struct TagOwnerEpoch>;
using Generation = Number<struct TagGeneration>;
using Attempt = Number<struct TagAttempt>;
using UnixMillis = Number<struct TagUnixMillis>;
using PartitionId = Number<struct TagPartition, std::uint32_t>;

struct StreamKey {
    TenantId tenant;
    StreamId stream;
    friend bool operator==(const StreamKey&, const StreamKey&) = default;
    friend auto operator<=>(const StreamKey&, const StreamKey&) = default;
};

// Candidate mapping v1: FNV-1a-64 over tenant[16] || stream[16], low 16 bits.
// Persist these constants in the partition directory. Changing either is a migration.
// Worker/loop count is deliberately absent; hash equality never means entity equality.
inline constexpr std::uint32_t partition_mapping_version = 1;
inline constexpr std::uint32_t virtual_partition_count = 65536;
inline constexpr const char* partition_hash_algorithm = "fnv1a64-tenant-stream-v1";
inline PartitionId partition_for(const StreamKey& key) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (const auto& bytes : {key.tenant.bytes(), key.stream.bytes()}) {
        for (const auto byte : bytes) {
            hash ^= std::to_integer<std::uint8_t>(byte);
            hash *= 1099511628211ull;
        }
    }
    return PartitionId{static_cast<std::uint32_t>(hash % virtual_partition_count)};
}

struct StreamVersion {
    Sequence head;
    Revision state;
    Revision policy;
    Revision acl;
    friend bool operator==(const StreamVersion&, const StreamVersion&) = default;
};

enum class PartitionPhase { active, sealed, copying, retired };
enum class Lifecycle { active, frozen, archived };
struct PartitionOwner {
    PartitionId partition;
    CellId cell;
    OwnerEpoch epoch;
    PartitionPhase phase{PartitionPhase::sealed};
};

inline Result<Sequence> advance(Sequence current, std::uint64_t count) {
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    if (current.value < 0 || count > static_cast<std::uint64_t>(maximum - current.value)) {
        return unexpected(err("cell.sequence_exhausted"));
    }
    return Sequence{current.value + static_cast<std::int64_t>(count)};
}

} // namespace oly::cell
