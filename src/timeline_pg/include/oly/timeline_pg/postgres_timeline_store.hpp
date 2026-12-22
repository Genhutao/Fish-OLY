// OLY · timeline_pg: PostgreSQL authority adapter for the F5 persistent lineage/timeline
// slice.
//
// The adapter owns the mutable session heads (committed watermark, sealed marker), the
// immutable fork identity (parent/offset/canon/sandbox/depth), immutable cutpoints, the
// append-only retention pins and the idempotent command receipts. All statements run in
// short transactions over a fixed-size libpq connection pool; row locks follow one
// documented order, every query carries an absolute client deadline, and a COMMIT whose
// reply is not observed is never reported as a definite failure. No libpq type
// (PGconn/PGresult) is exposed through this public header.
#pragma once

#include "oly/timeline/timeline_store.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace oly::timeline_pg {

struct PostgresTimelineStoreOptions {
    // libpq conninfo or URI. Never logged or echoed.
    std::string connection_string;
    int connect_timeout_seconds{10};
    int statement_timeout_ms{30000};
    int lock_timeout_ms{5000};
    // Positive per-query budget (absolute, from the start of the operation). COMMIT sent
    // but unreplied remains unknown.
    int client_query_timeout_ms{30000};
    // Fixed slot bound (1..16). Each operation exclusively leases one connection.
    int pool_size{4};
    int pool_acquire_timeout_ms{5000};
};

class PostgresTimelineStore final : public oly::timeline::TimelineStore {
public:
    static Result<std::unique_ptr<PostgresTimelineStore>> open(PostgresTimelineStoreOptions options);

    ~PostgresTimelineStore() override;
    PostgresTimelineStore(const PostgresTimelineStore&) = delete;
    PostgresTimelineStore& operator=(const PostgresTimelineStore&) = delete;

    // Session lifecycle: register one root per (tenant, world, session), advance the
    // committed watermark, append fork/rollback branches and seal discarded subtrees.
    Result<timeline::TimelineNodeResult> register_root(
        const timeline::RegisterTimelineRootRequest& request) override;
    Result<timeline::TimelineNodeResult> advance(
        const timeline::AdvanceTimelineRequest& request) override;
    Result<timeline::TimelineNodeResult> fork(const timeline::ForkTimelineRequest& request) override;
    Result<timeline::TimelineDiscardResult> discard(
        const timeline::DiscardTimelineRequest& request) override;
    Result<timeline::TimelineNodeResult> rollback(
        const timeline::RollbackTimelineRequest& request) override;

    // Immutable cutpoints and append-only retention pins.
    Result<timeline::TimelineCutpointResult> create_cutpoint(
        const timeline::CreateTimelineCutpointRequest& request) override;
    Result<timeline::TimelineCutpointResult> pin_cutpoint(
        const timeline::PinTimelineCutpointRequest& request) override;
    Result<timeline::TimelineCutpointResult> release_cutpoint(
        const timeline::ReleaseTimelineCutpointRequest& request) override;
    Result<timeline::ReapTimelineCutpointsResult> reap_cutpoints(
        const timeline::ReapTimelineCutpointsRequest& request) override;

    // Bounded read faces. The reader must be authenticated (non-nil); this slice keeps
    // access control in the API service-token scope and has no resource-level ACL.
    Result<timeline::TimelineNode> get_node(
        const timeline::GetTimelineNodeRequest& request) override;
    Result<timeline::TimelineNodePage> list_nodes(
        const timeline::ListTimelineNodesRequest& request) override;
    // Root -> viewer ancestor chain; callers get a validated TimelineChain.
    Result<timeline::TimelineChain> chain(const timeline::TimelineChainRequest& request) override;
    Result<timeline::TimelineCutpoint> get_cutpoint(
        const timeline::GetTimelineCutpointRequest& request) override;
    Result<timeline::TimelineCutpointPage> list_cutpoints(
        const timeline::ListTimelineCutpointsRequest& request) override;

private:
    struct Impl;
    explicit PostgresTimelineStore(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::timeline_pg
