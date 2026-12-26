// OLY · app: adapts the PostgreSQL CellService to the API's storage-agnostic CellGateway.
// This is the only place that knows both the HTTP contract types and the cell_svc request
// types; the api module never links libpq.
#pragma once

#include "oly/api/cell_gateway.hpp"

#include "oly/cell_svc/cell_service.hpp"

#include <cstdint>
#include <memory>

namespace oly::app {

class CellServiceGateway final : public api::CellGateway {
public:
    explicit CellServiceGateway(std::shared_ptr<cell_svc::CellService> service);

    // Creation requires explicit non-nil stream and command IDs. Clients must retain
    // both before sending and reuse them, together with the request body, on retry.
    api::CellCreateOutcome create_stream(const api::CellCreateRequest& request) override;
    api::CellAppendOutcome append_message(const api::CellAppendRequest& request) override;
    api::CellAppendOutcome change_member(const api::CellChangeMemberRequest& request) override;
    api::CellModelTaskOutcome submit_model_task(const api::CellModelTaskRequest& request) override;
    api::CellModelTaskCancelOutcome cancel_model_task(
        const api::CellModelTaskCancelRequest& request) override;
    api::CellCommandCancelOutcome cancel_command(
        const api::CellCommandCancelRequest& request) override;
    api::CellCreateWorldOutcome create_world(const api::CellCreateWorldRequest& request) override;
    api::CellWorldCommandOutcome publish_world_role(
        const api::CellPublishWorldRoleRequest& request) override;
    api::CellWorldCommandOutcome issue_world_grant(
        const api::CellIssueWorldGrantRequest& request) override;
    api::CellWorldCommandOutcome revoke_world_grant(
        const api::CellRevokeWorldGrantRequest& request) override;
    api::CellWorldCommandOutcome add_world_owner(
        const api::CellAddWorldOwnerRequest& request) override;
    api::CellWorldCommandOutcome remove_world_owner(
        const api::CellRemoveWorldOwnerRequest& request) override;
    api::CellWorldCommandOutcome set_world_lifecycle(
        const api::CellSetWorldLifecycleRequest& request) override;
    Result<world::WorldView> get_world(const api::CellWorldReadRequest& request) override;
    Result<world::WorldPage> list_worlds(const api::CellWorldListRequest& request) override;
    Result<world::RolePage> list_world_roles(
        const api::CellWorldRoleListRequest& request) override;
    Result<world::GrantPage> list_world_grants(
        const api::CellWorldGrantListRequest& request) override;
    Result<world::OwnerPage> list_world_owners(
        const api::CellWorldOwnerListRequest& request) override;
    api::CellWorldCommandOutcome create_scene(
        const api::CellCreateSceneRequest& request) override;
    api::CellWorldCommandOutcome update_scene(
        const api::CellUpdateSceneRequest& request) override;
    api::CellWorldCommandOutcome set_scene_lifecycle(
        const api::CellSetSceneLifecycleRequest& request) override;
    api::CellWorldCommandOutcome grant_scene_visitor(
        const api::CellGrantSceneVisitorRequest& request) override;
    api::CellWorldCommandOutcome revoke_scene_visitor(
        const api::CellRevokeSceneVisitorRequest& request) override;
    scene::ScenePresenceOutcome enter_scene(
        const api::CellEnterSceneRequest& request) override;
    scene::SceneLeaveOutcome leave_scene(const api::CellLeaveSceneRequest& request) override;
    scene::ScenePresenceOutcome heartbeat_scene(
        const api::CellHeartbeatSceneRequest& request) override;
    scene::SceneMessageOutcome send_scene_message(
        const api::CellSendSceneMessageRequest& request) override;
    Result<scene::SceneView> get_scene(const api::CellSceneReadRequest& request) override;
    Result<scene::ScenePage> list_scenes(
        const api::CellSceneListRequest& request) override;
    Result<scene::SceneParticipantPage> list_scene_participants(
        const api::CellSceneParticipantListRequest& request) override;
    Result<scene::ScenePresencePage> list_scene_presence(
        const api::CellScenePresenceListRequest& request) override;
    Result<scene::SceneVisitorPage> list_scene_visitors(
        const api::CellSceneVisitorListRequest& request) override;
    Result<scene::SceneMessagePage> list_scene_messages(
        const api::CellSceneMessageReadRequest& request) override;
    scene::SceneModerationOutcome moderate_scene_message(
        const api::CellModerateSceneMessageRequest& request) override;
    scene::SceneRetentionOutcome set_scene_retention(
        const api::CellSetSceneRetentionRequest& request) override;
    Result<scene::SceneRetentionPolicyView> get_scene_retention(
        const api::CellSceneReadRequest& request) override;
    Result<scene::SceneModerationPage> list_scene_message_moderation(
        const api::CellSceneModerationReadRequest& request) override;
    Result<api::CellAuthority> authority(const cell::StreamKey& stream,
                                         oly::PrincipalId reader,
                                         std::uint64_t required_permissions) override;
    Result<cell::HistoryPage> history(const cell::HistoryPageRequest& request) override;
    Result<cell::ReceiptLookup> lookup(const cell::CommandIdentity& identity,
                                       oly::PrincipalId reader) override;
    api::CellMemoryPutOutcome put_memory_revision(
        const api::CellMemoryPutRequest& request) override;
    api::CellMemoryReviewOutcome review_memory(
        const api::CellMemoryReviewRequest& request) override;
    Result<memory::MemoryRecordView> get_memory(
        const api::CellMemoryGetRequest& request) override;
    Result<memory::MemoryListPage> list_memories(
        const memory::MemoryListRequest& request) override;
    Result<memory::MemoryRecallResult> recall_memory(
        const memory::MemoryRecallRequest& request) override;
    Result<memory::MemoryExplainResult> explain_memory(
        const memory::MemoryRecallRequest& request) override;
    Result<memory::MemoryContextView> pin_memory_context(
        const memory::MemoryContextPinRequest& request) override;
    Result<memory::MemoryContextView> get_memory_context(
        const memory::GetMemoryContextRequest& request) override;
    api::CellMemoryShareOutcome issue_memory_share(
        const api::CellIssueMemoryShareRequest& request) override;
    api::CellMemoryShareOutcome revoke_memory_share(
        const api::CellRevokeMemoryShareRequest& request) override;
    Result<memory::MemoryShareGrant> get_memory_share(
        const memory::MemoryShareGetRequest& request) override;
    Result<memory::MemorySharePage> list_memory_shares(
        const memory::MemoryShareListRequest& request) override;
    api::CellMemoryRetentionOutcome set_memory_retention(
        const api::CellMemoryRetentionRequest& request) override;
    Result<memory::MemoryRetentionPolicyView> get_memory_retention(
        const memory::MemoryScope& scope) override;
    api::CellMemoryForgetOutcome forget_memory(
        const api::CellMemoryForgetRequest& request) override;
    Result<memory::MemoryForgetView> get_memory_forget(
        const memory::MemoryScope& scope, oly::MemoryId memory) override;
    api::CellBudgetPeriodOpenOutcome open_budget_period(
        const api::CellBudgetOpenPeriodRequest& request) override;
    api::CellBudgetPeriodStateOutcome begin_close_budget_period(
        const api::CellBudgetBeginClosePeriodRequest& request) override;
    api::CellBudgetPeriodStateOutcome close_budget_period(
        const api::CellBudgetClosePeriodRequest& request) override;
    api::CellBudgetGrantOutcome grant_budget(
        const api::CellBudgetGrantRequest& request) override;
    api::CellBudgetGrantOutcome downgrade_budget(
        const api::CellBudgetDowngradeRequest& request) override;
    api::CellBudgetAllocationOutcome allocate_budget(
        const api::CellBudgetAllocateRequest& request) override;
    api::CellBudgetAllocationOutcome reclaim_budget(
        const api::CellBudgetReclaimRequest& request) override;
    api::CellBudgetReservationOutcome reserve_budget(
        const api::CellBudgetReserveRequest& request) override;
    api::CellBudgetReservationOutcome settle_budget(
        const api::CellBudgetSettleRequest& request) override;
    api::CellBudgetReservationOutcome release_budget(
        const api::CellBudgetReleaseRequest& request) override;
    api::CellBudgetReservationOutcome expire_budget_reservation(
        const api::CellBudgetExpireRequest& request) override;
    api::CellBudgetRoleOutcome publish_budget_role(
        const api::CellBudgetPublishRoleRequest& request) override;
    api::CellBudgetGrantIssueOutcome issue_budget_grant(
        const api::CellBudgetIssueGrantRequest& request) override;
    api::CellBudgetGrantRevokeOutcome revoke_budget_grant(
        const api::CellBudgetRevokeGrantRequest& request) override;
    api::CellBudgetOwnerOutcome add_budget_owner(
        const api::CellBudgetAddOwnerRequest& request) override;
    api::CellBudgetOwnerOutcome remove_budget_owner(
        const api::CellBudgetRemoveOwnerRequest& request) override;
    Result<budget::BudgetPeriodView> get_budget_period(
        const api::CellBudgetGetPeriodRequest& request) override;
    Result<budget::BudgetPeriodPage> list_budget_periods(
        const api::CellBudgetListPeriodsRequest& request) override;
    Result<budget::BudgetNodeView> get_budget_node(
        const api::CellBudgetGetNodeRequest& request) override;
    Result<budget::BudgetNodePage> list_budget_nodes(
        const api::CellBudgetListNodesRequest& request) override;
    Result<budget::BudgetEntryPage> list_budget_entries(
        const api::CellBudgetListEntriesRequest& request) override;
    Result<budget::BudgetUsageView> budget_usage(
        const api::CellBudgetUsageRequest& request) override;
    Result<budget::BudgetRolePage> list_budget_roles(
        const api::CellBudgetListRolesRequest& request) override;
    Result<budget::BudgetGrantPage> list_budget_grants(
        const api::CellBudgetListGrantsRequest& request) override;
    Result<budget::BudgetOwnerPage> list_budget_owners(
        const api::CellBudgetListOwnersRequest& request) override;
    Result<budget::BudgetEffectivePermissions> budget_effective_permissions(
        const api::CellBudgetPermissionsRequest& request) override;
    api::CellBudgetTransferOutcome transfer_budget(
        const api::CellBudgetTransferRequest& request) override;
    Result<budget::BudgetReservationPage> list_budget_reservations(
        const api::CellBudgetListReservationsRequest& request) override;
    Result<budget::BudgetPeriodReport> budget_period_report(
        const api::CellBudgetPeriodReportRequest& request) override;
    Result<budget::BudgetReservationPage> list_due_budget_reservations(
        const api::CellBudgetListDueReservationsRequest& request) override;
    api::CellTimelineNodeOutcome register_timeline_root(
        const api::CellTimelineRegisterRootRequest& request) override;
    api::CellTimelineNodeOutcome advance_timeline(
        const api::CellTimelineAdvanceRequest& request) override;
    api::CellTimelineNodeOutcome fork_timeline(
        const api::CellTimelineForkRequest& request) override;
    api::CellTimelineDiscardOutcome discard_timeline(
        const api::CellTimelineDiscardRequest& request) override;
    api::CellTimelineNodeOutcome rollback_timeline(
        const api::CellTimelineRollbackRequest& request) override;
    api::CellTimelineCutpointOutcome create_timeline_cutpoint(
        const api::CellTimelineCutpointCreateRequest& request) override;
    api::CellTimelineCutpointOutcome pin_timeline_cutpoint(
        const api::CellTimelineCutpointPinRequest& request) override;
    api::CellTimelineCutpointOutcome release_timeline_cutpoint(
        const api::CellTimelineCutpointReleaseRequest& request) override;
    api::CellTimelineReapOutcome reap_timeline_cutpoints(
        const api::CellTimelineCutpointReapRequest& request) override;
    Result<timeline::TimelineNode> get_timeline_node(
        const api::CellTimelineNodeReadRequest& request) override;
    Result<timeline::TimelineNodePage> list_timeline_nodes(
        const api::CellTimelineNodeListRequest& request) override;
    Result<timeline::TimelineChain> get_timeline_chain(
        const api::CellTimelineChainReadRequest& request) override;
    Result<timeline::TimelineCutpoint> get_timeline_cutpoint(
        const api::CellTimelineCutpointReadRequest& request) override;
    Result<timeline::TimelineCutpointPage> list_timeline_cutpoints(
        const api::CellTimelineCutpointListRequest& request) override;
    api::CellDirectorStateOutcome pause_director(
        const api::CellDirectorPauseRequest& request) override;
    api::CellDirectorStateOutcome resume_director(
        const api::CellDirectorResumeRequest& request) override;
    api::CellDirectorStateOutcome step_director(
        const api::CellDirectorStepRequest& request) override;
    api::CellDirectorStateOutcome set_director_rate(
        const api::CellDirectorRateRequest& request) override;
    api::CellDirectorInjectionOutcome inject_director(
        const api::CellDirectorInjectRequest& request) override;
    api::CellDirectorRecallOutcome recall_director(
        const api::CellDirectorRecallRequest& request) override;
    Result<director::DirectorState> get_director_state(
        const api::CellDirectorStateReadRequest& request) override;
    Result<director::DirectorInjectionPage> list_director_injections(
        const api::CellDirectorInjectionsRequest& request) override;
    Result<director::DirectorRecallPage> list_director_recalls(
        const api::CellDirectorRecallsRequest& request) override;
    api::CellDirectorTurnOutcome tick_director(
        const api::CellDirectorTickRequest& request) override;
    Result<director::DirectorTurn> get_director_turn(
        const api::CellDirectorTurnReadRequest& request) override;
    Result<director::DirectorTurnPage> list_director_turns(
        const api::CellDirectorTurnsRequest& request) override;
    api::CellDirectorAckOutcome ack_director_cursor(
        const api::CellDirectorAckRequest& request) override;
    Result<director::DirectorCursor> get_director_cursor(
        const api::CellDirectorCursorReadRequest& request) override;
    Result<director::DirectorPending> list_director_pending(
        const api::CellDirectorPendingRequest& request) override;
    Result<director::DirectorAutonomyRun> get_director_autonomy_run(
        const api::CellDirectorAutonomyReadRequest& request) override;
    Result<director::DirectorAutonomyRun> retry_director_autonomy_run(
        const api::CellDirectorAutonomyRetryRequest& request) override;
    api::CellDirectorInjectionRecallOutcome recall_director_injection(
        const api::CellDirectorRecallInjectionRequest& request) override;
    Result<api::CellDirectorMemoryApplyResult> apply_director_memory_translations(
        const api::CellDirectorMemoryApplyRequest& request) override;
    Result<director::DirectorMemoryTranslationPage> list_director_memory_translations(
        const api::CellDirectorMemoryTranslationsRequest& request) override;
    api::CellDirectorBatchOutcome batch_director(
        const api::CellDirectorBatchRequest& request) override;
    Result<director::DirectorBatchView> get_director_batch(
        const api::CellDirectorBatchReadRequest& request) override;
    Result<director::DirectorBatchPage> list_director_batches(
        const api::CellDirectorBatchesRequest& request) override;
    api::CellEntitlementSubscriptionOutcome subscribe_entitlement(
        const api::CellEntitlementSubscribeRequest& request) override;
    api::CellEntitlementSubscriptionOutcome upgrade_entitlement(
        const api::CellEntitlementUpgradeRequest& request) override;
    api::CellEntitlementSubscriptionOutcome downgrade_entitlement(
        const api::CellEntitlementDowngradeRequest& request) override;
    api::CellEntitlementSubscriptionOutcome cancel_entitlement(
        const api::CellEntitlementCancelRequest& request) override;
    Result<api::CellEntitlementApplyResult> apply_entitlement_translations(
        const api::CellEntitlementApplyRequest& request) override;
    Result<entitlement::EntitlementSubscription> get_entitlement_subscription(
        const api::CellEntitlementSubscriptionReadRequest& request) override;
    Result<entitlement::EntitlementSubscriptionPage> list_entitlement_subscriptions(
        const api::CellEntitlementSubscriptionsRequest& request) override;
    Result<entitlement::EntitlementTranslationPage>
    list_entitlement_subscription_translations(
        const api::CellEntitlementSubscriptionTranslationsRequest& request) override;
    Result<entitlement::EntitlementTranslationPage> list_entitlement_translations(
        const api::CellEntitlementTranslationsRequest& request) override;
    Result<entitlement::EntitlementRoleTranslationPage>
    list_entitlement_subscription_role_translations(
        const api::CellEntitlementSubscriptionRoleTranslationsRequest& request) override;
    Result<entitlement::EntitlementRoleTranslationPage>
    list_entitlement_role_translations(
        const api::CellEntitlementRoleTranslationsRequest& request) override;

private:
    std::shared_ptr<cell_svc::CellService> service_;
};

} // namespace oly::app
