// OLY · timeline: persistence port for the F5 lineage/branch/cutpoint slice.
//
// Implementations own the mutable session heads (committed watermark, sealed flag), the
// immutable fork origin fields, immutable cutpoints/pins and idempotent command receipts.
// Callers pass already-signed command identities and canonical request digests; an
// adapter re-checks the digest and never turns an ambiguous COMMIT into a definite
// negative answer.
#pragma once

#include "oly/timeline/timeline.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace oly::timeline {

class TimelineStore {
public:
    virtual ~TimelineStore() = default;

    virtual Result<TimelineNodeResult> register_root(
        const RegisterTimelineRootRequest& request) = 0;
    virtual Result<TimelineNodeResult> advance(const AdvanceTimelineRequest& request) = 0;
    virtual Result<TimelineNodeResult> fork(const ForkTimelineRequest& request) = 0;
    virtual Result<TimelineDiscardResult> discard(const DiscardTimelineRequest& request) = 0;
    virtual Result<TimelineNodeResult> rollback(const RollbackTimelineRequest& request) = 0;
    virtual Result<TimelineCutpointResult> create_cutpoint(
        const CreateTimelineCutpointRequest& request) = 0;
    virtual Result<TimelineCutpointResult> pin_cutpoint(
        const PinTimelineCutpointRequest& request) = 0;
    virtual Result<TimelineCutpointResult> release_cutpoint(
        const ReleaseTimelineCutpointRequest& request) = 0;
    // Bounded reclamation of due expired pins in the scope; cutpoints are never deleted.
    virtual Result<ReapTimelineCutpointsResult> reap_cutpoints(
        const ReapTimelineCutpointsRequest& request) = 0;

    // Bounded read faces. Every read checks the reader's permission inside the same
    // transaction/snapshot that produced the rows.
    virtual Result<TimelineNode> get_node(const GetTimelineNodeRequest& request) = 0;
    virtual Result<TimelineNodePage> list_nodes(
        const ListTimelineNodesRequest& request) = 0;
    // Root -> viewer ancestor chain; missing/unlinked nodes fail closed.
    virtual Result<TimelineChain> chain(const TimelineChainRequest& request) = 0;
    virtual Result<TimelineCutpoint> get_cutpoint(
        const GetTimelineCutpointRequest& request) = 0;
    virtual Result<TimelineCutpointPage> list_cutpoints(
        const ListTimelineCutpointsRequest& request) = 0;
};

} // namespace oly::timeline
