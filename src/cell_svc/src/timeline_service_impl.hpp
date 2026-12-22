// OLY · cell_svc internal F5 timeline operation helpers.
#pragma once

#include "oly/cell_svc/cell_service.hpp"
#include "oly/cell_svc/timeline_service.hpp"

namespace oly::cell_svc::detail {

TimelineNodeOutcome execute_register_timeline_root(const CellServiceOptions& options,
                                                   const RegisterTimelineRootCommand& command);
TimelineNodeOutcome execute_advance_timeline(const CellServiceOptions& options,
                                             const AdvanceTimelineCommand& command);
TimelineNodeOutcome execute_fork_timeline(const CellServiceOptions& options,
                                          const ForkTimelineCommand& command);
TimelineDiscardOutcome execute_discard_timeline(const CellServiceOptions& options,
                                                const DiscardTimelineCommand& command);
TimelineNodeOutcome execute_rollback_timeline(const CellServiceOptions& options,
                                              const RollbackTimelineCommand& command);
TimelineCutpointOutcome execute_create_timeline_cutpoint(
    const CellServiceOptions& options, const CreateTimelineCutpointCommand& command);
TimelineCutpointOutcome execute_pin_timeline_cutpoint(
    const CellServiceOptions& options, const PinTimelineCutpointCommand& command);
TimelineCutpointOutcome execute_release_timeline_cutpoint(
    const CellServiceOptions& options, const ReleaseTimelineCutpointCommand& command);
TimelineReapOutcome execute_reap_timeline_cutpoints(
    const CellServiceOptions& options, const ReapTimelineCutpointsCommand& command);

Result<timeline::TimelineNode> read_timeline_node(const CellServiceOptions& options,
                                                  const TimelineGetNodeQuery& query);
Result<timeline::TimelineNodePage> list_timeline_nodes(const CellServiceOptions& options,
                                                       const TimelineListNodesQuery& query);
Result<timeline::TimelineChain> read_timeline_chain(const CellServiceOptions& options,
                                                    const TimelineChainQuery& query);
Result<timeline::TimelineCutpoint> read_timeline_cutpoint(
    const CellServiceOptions& options, const TimelineGetCutpointQuery& query);
Result<timeline::TimelineCutpointPage> list_timeline_cutpoints(
    const CellServiceOptions& options, const TimelineListCutpointsQuery& query);

// Loads the persisted root -> viewer chain and converts it into the pure lineage graph so
// F3 recall/explain can reuse exactly the same ancestor/sibling isolation rules. A read
// failure or an unregistered viewer fails closed; there is no partial-chain fallback.
Result<lineage::Lineage> timeline_lineage(const CellServiceOptions& options,
                                          const timeline::TimelineScope& timeline_scope,
                                          SessionId viewer, PrincipalId reader);

} // namespace oly::cell_svc::detail
