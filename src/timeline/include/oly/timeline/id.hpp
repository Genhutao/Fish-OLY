// OLY · timeline: strong identifiers and bounded vocabulary for the F5 persistent
// lineage/timeline slice. Header-only so services, codecs and memory bridging can name
// these types without a link-time dependency cycle.
#pragma once

#include "oly/core/id.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

namespace oly::timeline {

struct TagTimelineCut {};
struct TagTimelinePin {};

using TimelineCutId = UlidId<TagTimelineCut>;
using TimelinePinId = UlidId<TagTimelinePin>;

// Depth matches oly::lineage::kMaxDepth: a branch chain may never exceed 8 fork hops.
inline constexpr std::uint32_t max_timeline_depth = 8;
inline constexpr std::uint32_t max_timeline_node_page = 256;
inline constexpr std::uint32_t max_timeline_cutpoint_page = 128;
inline constexpr std::uint32_t max_timeline_cut_schema_version = 1;
inline constexpr std::size_t max_timeline_retention_reason_bytes = 128;

// A cutpoint names one committed prefix of a session: [0, cut_seq]. The canonical
// digest binds the complete scope/session/prefix/canon/schema tuple so a checkpoint
// can be re-verified after restart without trusting caller-supplied bytes.
inline constexpr std::uint32_t timeline_cut_digest_version = 1;

inline constexpr bool valid_timeline_scope_component(bool non_nil) noexcept { return non_nil; }

} // namespace oly::timeline
