// OLY · cell_svc: N1 vertical slice over the PostgreSQL CellStore candidate.
// Composes command-identity issuance, authority reads, append (admit+commit with bounded
// version retry), history and receipt lookup. It never upgrades local_flush or turns an
// unknown commit into failure.
#pragma once

#include "oly/cell_pg/postgres_store.hpp"
#include "oly/cell_svc/budget_service.hpp"
#include "oly/cell_svc/director_service.hpp"
#include "oly/cell_svc/entitlement_service.hpp"
#include "oly/cell_svc/memory_service.hpp"
#include "oly/cell_svc/scene_service.hpp"
#include "oly/cell_svc/timeline_service.hpp"
#include "oly/cell_svc/world_service.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace oly::cell_svc {

namespace cell = oly::cell;

inline constexpr const char* stream_genesis_action = "stream.genesis";
inline constexpr const char* message_send_action = "message.send";
inline constexpr const char* default_genesis_kind = "stream.genesis";
inline constexpr const char* default_message_kind = "message.sent";
inline constexpr const char* member_change_action = "member.change";
inline constexpr const char* default_member_changed_kind = "member.changed";
// Server-owned action for pure-text model tasks. The client never supplies an action,
// provider, model or permission mask; the service binds all four into the signed
// identity/digest and the versioned task envelope.
inline constexpr const char* model_text_action = "model.text.generate";
// N1 Cell ACL policy, independent of platform token scopes and legacy domain roles.
// Callers may add requirements but cannot lower these service-owned write/manage masks.
// A member holding member_manage_permission may grant or revoke any permission bits,
// including its own. Platform token scopes are checked separately at the HTTP edge.
inline constexpr std::uint64_t read_permission = 1ull << 0;
inline constexpr std::uint64_t message_write_permission = 1ull << 1;
inline constexpr std::uint64_t member_manage_permission = 1ull << 2;

// Trusted composition only: clients never supply raw charges or select a pricing rule.
struct FixedChargeRule {
    std::string version; // Global immutable rule identity within this policy.
    std::string unit;    // ASCII letters/digits/_.-, 1..64 bytes.
    std::int64_t cost{}; // Strictly positive, synchronously reserved and settled in full.
};
struct FixedPricingWindow {
    cell::UnixMillis from;
    cell::UnixMillis until; // [from, until), selected by command ULID time, never restart time.
    FixedChargeRule append_message;
    FixedChargeRule change_member;
    // Optional pure-text task price. Absent means model.text.generate commands admitted
    // in this window stay unpriced; present reserves the fixed charge with the task.
    std::optional<FixedChargeRule> text_task;
};
struct FixedPricingPolicy {
    // Ordered, contiguous windows covering the entire signing issue interval. Keep old
    // windows on every restart. The trusted publisher must never rewrite historical rules;
    // open checks same-version consistency within this snapshot, not across restarts.
    // Repricing an existing key conflicts with its persisted digest; it cannot debit twice.
    std::vector<FixedPricingWindow> schedule;
};

struct CellServiceOptions {
    cell::PostgresStoreOptions store;
    // F3 scoped memory authority/projection port. Null keeps memory endpoints closed
    // with memory.unavailable; it never falls back to a legacy in-process ledger.
    std::shared_ptr<memory::ScopedMemoryStore> memory_store;
    // F4 tenant budget authority port. Null keeps every budget endpoint closed with
    // budget.unavailable; no in-process ledger or "unlimited" fallback exists.
    std::shared_ptr<budget::BudgetStore> budget_store;
    // F5 persistent timeline/lineage authority port. Null keeps every timeline endpoint
    // closed with timeline.unavailable and makes memory include_ancestors fail closed with
    // timeline.lineage_unavailable; there is no in-process lineage fallback.
    std::shared_ptr<timeline::TimelineStore> timeline_store;
    // Persistent director control plane over timeline sessions. Null keeps every director
    // endpoint closed with director.unavailable; no in-process control fallback exists.
    std::shared_ptr<director::DirectorStore> director_store;
    // F4+ subscription/entitlement intent ledger. Null (or a missing budget_store) keeps
    // every entitlement endpoint closed with entitlement.unavailable; translations only
    // reconcile through the budget store's root grant/downgrade path.
    std::shared_ptr<entitlement::EntitlementStore> entitlement_store;
    // Trusted application composition key. The service signs fresh admissions; it never
    // re-signs an old command with a later window.
    cell::IdentitySigningKey signing_key;
    std::uint32_t max_append_attempts{3};
    std::int64_t identity_window_ms{60000};
    std::int64_t receipt_retention_ms{7 * 24 * 60 * 60 * 1000};
    // Explicit single-cell bootstrap/control-plane opt-in. Normal data-plane composition
    // leaves it false and fails closed when partition/issuer rows are missing. When true,
    // create_stream atomically ensures the stream partition owner and tenant issuer window
    // before genesis; existing incompatible ownership/material is refused, never overwritten.
    bool bootstrap_authority{false};
    std::string issuer_key_reference{"env:OLY_CELL_SIGNING_KEY"};
    // nullopt preserves legacy digests/behavior. Explicitly enabled empty/invalid schedules
    // fail closed. Only append_message/change_member and an optional text_task rule are
    // priced; genesis remains uncharged and absent text_task leaves tasks unpriced.
    std::optional<FixedPricingPolicy> fixed_pricing;
    // Trusted composition only: the server fixes the text-task supplier identity. Submit
    // refuses without all three values; it never accepts a client-selected model or
    // provider. max_output_bytes_limit is the per-task hard ceiling (1..65536).
    std::string text_task_provider;
    std::string text_task_model;
    std::string text_task_config_version;
    std::uint32_t max_output_bytes_limit{64 * 1024};
    // Trusted deployment scope. When set, submissions for streams outside this virtual
    // partition are refused: one TaskRunner binds one partition and could never serve a
    // task accepted into another partition.
    std::optional<cell::PartitionId> text_task_partition;
};

struct CreateStreamRequest {
    cell::StreamKey stream;
    oly::PrincipalId creator;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    // Empty means a single creator entry with permissions 0x1ff. Otherwise the creator must
    // be present with non-zero permissions.
    std::vector<cell::AclChange> initial_acl;
    // Stable caller-retry key. If nil the service allocates one and returns it in the receipt.
    oly::CommandId command;
    std::vector<std::byte> current_state;
    std::uint32_t state_schema{1};
    std::string genesis_kind{default_genesis_kind};
    std::vector<std::byte> genesis_payload;
    std::vector<std::byte> canonical_input;
};

struct AppendMessageRequest {
    cell::StreamKey stream;
    oly::PrincipalId sender; // Authenticated application principal, supplied by the trusted edge.
    // Stable caller-retry key; same key means the same command, never a second effect.
    oly::CommandId command;
    std::uint64_t required_permissions{message_write_permission};
    // Legacy action override only when pricing is disabled; priced append rejects other actions.
    std::string action{message_send_action};
    std::string kind{default_message_kind};
    std::vector<std::byte> payload;
    std::vector<std::byte> canonical_input;
};

struct ChangeMemberRequest {
    cell::StreamKey stream;
    oly::PrincipalId actor; // Authenticated application principal; also the fixed-charge payer.
    oly::PrincipalId member;
    // Exact replacement mask, bits 0..62; zero preserves an explicit revoked entry.
    std::uint64_t permissions{};
    // Required stable retry key, including after an UnknownCommit. Unlike append, this
    // endpoint rejects nil so an uncertain ACL change never loses its retry identity.
    oly::CommandId command;
};

// Pure-text model task submission. The prompt is UTF-8 raw bytes (1..65536) and
// max_output_bytes is 1..max_output_bytes_limit. The service fixes action, permission
// mask, provider, model and config_version; callers cannot override them.
struct SubmitTextTaskRequest {
    cell::StreamKey stream;
    oly::PrincipalId principal; // Authenticated caller; must hold message_write_permission.
    // Required stable caller-retry key; the same command replays the original task.
    oly::CommandId command;
    std::string prompt;
    std::uint32_t max_output_bytes{};
};

struct AppendResult {
    cell::Receipt receipt;
    cell::StreamVersion version;
    cell::CommitEvidence evidence;
    bool replayed{};
    std::uint32_t attempts{1};
};

using AppendOutcome = std::variant<AppendResult, cell::NotCommitted, cell::UnknownCommit>;
using GenesisOutcome = cell::GenesisOutcome;

// Task admission result. `task` is present exactly when the admission carried a task:
// fresh insertion or the original record replayed for the same command. Absence on a
// task-bearing response is a store invariant failure, never "no task".
struct SubmitTaskResult {
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
    std::optional<cell::TaskRecord> task;
};
using SubmitTaskOutcome = std::variant<SubmitTaskResult, cell::NotCommitted, cell::UnknownCommit>;

// Explicit cancellation of a caller-owned pending text task. Cancellation is allowed
// only before any dispatch intent/attempt, result journal, candidate, charge or outbox
// evidence exists. Repeating the exact key returns the stored cancelled receipt.
struct CancelTextTaskRequest {
    cell::StreamKey stream;
    oly::PrincipalId principal; // Authenticated original submitter; current write required.
    oly::CommandId command;     // Original non-nil submission command.
};
struct CancelTextTaskResult {
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
};
using CancelTextTaskOutcome =
    std::variant<CancelTextTaskResult, cell::NotCommitted, cell::UnknownCommit>;

// Explicit cancellation of any caller-owned pending command (message, member change,
// text task, ...) identified by its original action/command. Same safety boundary as
// cancel_text_task: no attempt/journal/candidate/charge/outbox evidence may exist.
struct CancelSubmittedCommandRequest {
    cell::StreamKey stream;
    oly::PrincipalId principal; // Original command principal.
    std::string action;
    oly::CommandId command;
    // Authenticated actor; nil means principal. A different actor needs current
    // member_manage_permission on the stream; self-cancellation needs message_write.
    oly::PrincipalId actor;
};
using CancelCommandOutcome = CancelTextTaskOutcome;

class CellService final {
public:
    static Result<std::unique_ptr<CellService>> open(CellServiceOptions options);

    ~CellService();
    CellService(const CellService&) = delete;
    CellService& operator=(const CellService&) = delete;

    // Issues a genesis identity and atomically creates head/ACL/first fact/receipt/inbox.
    // Repeating the exact request returns the original genesis; another key is refused.
    GenesisOutcome create_stream(const CreateStreamRequest& request);

    // Authority read -> admit -> commit, retrying only version conflicts within the configured
    // attempt budget. Duplicate command keys replay the original receipt/result.
    AppendOutcome append_message(const AppendMessageRequest& request);

    // Atomically records a member.changed fact, ACL replacement/revocation and receipt.
    // Requires the actor's CURRENT member_manage_permission, including on replay; changing
    // one's own ACL does not grant authority to perform that change.
    AppendOutcome change_member(const ChangeMemberRequest& request);

    // Issues a server identity and admits one durable text task and its pending receipt/
    // inbox in a single store transaction. When fixed pricing carries a text_task rule,
    // the fixed charge is bound into the digest and reserved atomically with the task.
    // Same command + digest replays the original receipt and task; a different digest is
    // an identity conflict. UnknownCommit is returned unchanged and must be reconciled
    // under the same command.
    SubmitTaskOutcome submit_text_task(const SubmitTextTaskRequest& request);

    // Cancels a pending text task before any dispatch/result evidence exists. Requires
    // the submitter's current message_write_permission and active stream/partition.
    CancelTextTaskOutcome cancel_text_task(const CancelTextTaskRequest& request);

    // Cancels a pending caller-owned command for an explicit action before any
    // dispatch/result/candidate/charge/outbox evidence exists. Requires the principal's
    // current message_write_permission, active partition and stream lifecycle.
    CancelCommandOutcome cancel_submitted_command(
        const CancelSubmittedCommandRequest& request);

    Result<cell::AuthorityRead> authority(const cell::StreamKey& stream, oly::PrincipalId reader,
                                          std::uint64_t required_permissions);
    Result<cell::HistoryPage> get_history(const cell::HistoryPageRequest& request);
    Result<cell::ReceiptLookup> get_receipt(const cell::CommandIdentity& identity,
                                            oly::PrincipalId reader);

    // Reads the receipt of a previously submitted pure-text task by re-deriving the
    // deterministic command identity from the original command ULID (same issued_at and
    // signing key, so the same trusted composition must stay stable). The reader must
    // hold read permission on the stream. `absent` means no receipt exists and the
    // admission window is still open; `expired` means no receipt exists and that window
    // passed, so the command can no longer be admitted. The returned identity is never
    // used to resubmit with a changed digest.
    Result<cell::ReceiptLookup> lookup_text_task_receipt(const cell::StreamKey& stream,
                                                         oly::PrincipalId principal,
                                                         const CommandId& command,
                                                         oly::PrincipalId reader);

    // Server-fixed per-task output byte ceiling (1..65536); exposed so runtime executors
    // can clamp configured task output sizes instead of failing every submission.
    std::uint32_t text_task_max_output_bytes() const noexcept;
    // True when the trusted provider/model/config_version triple is configured, so
    // assembly can refuse to start a model-task runtime that could never submit.
    bool text_tasks_enabled() const noexcept;

    // F1 world / role / permission operations. Mutations issue signed Cell command
    // identities/digests and reuse durable receipt/epoch/UnknownCommit semantics;
    // reads require current world read permission and never mutate or activate.
    WorldCreateOutcome create_world(const CreateWorldRequest& request);
    WorldCommandOutcome publish_world_role(const PublishWorldRoleRequest& request);
    WorldCommandOutcome issue_world_grant(const IssueWorldGrantRequest& request);
    WorldCommandOutcome revoke_world_grant(const RevokeWorldGrantRequest& request);
    WorldCommandOutcome add_world_owner(const AddWorldOwnerRequest& request);
    WorldCommandOutcome remove_world_owner(const RemoveWorldOwnerRequest& request);
    WorldCommandOutcome set_world_lifecycle(const SetWorldLifecycleRequest& request);
    Result<world::WorldView> get_world(const WorldReadRequest& request);
    Result<world::WorldPage> list_worlds(const ListWorldsRequest& request);
    Result<world::RolePage> list_world_roles(const ListWorldRolesRequest& request);
    Result<world::GrantPage> list_world_grants(const ListWorldGrantsRequest& request);
    Result<world::OwnerPage> list_world_owners(const ListWorldOwnersRequest& request);

    // F2 scene / co-presence operations. Control-plane mutations ride the world
    // control stream and retain F1 identity/receipt/UnknownCommit semantics. Data-plane
    // writes validate the world partition guard and return explicit scene outcomes.
    WorldCommandOutcome create_scene(const CreateSceneRequest& request);
    WorldCommandOutcome update_scene(const UpdateSceneRequest& request);
    WorldCommandOutcome set_scene_lifecycle(const SetSceneLifecycleRequest& request);
    WorldCommandOutcome grant_scene_visitor(const GrantSceneVisitorRequest& request);
    WorldCommandOutcome revoke_scene_visitor(const RevokeSceneVisitorRequest& request);
    scene::ScenePresenceOutcome enter_scene(const EnterSceneRequest& request);
    scene::SceneLeaveOutcome leave_scene(const LeaveSceneRequest& request);
    scene::ScenePresenceOutcome heartbeat_scene(const HeartbeatSceneRequest& request);
    scene::SceneMessageOutcome send_scene_message(const SendSceneMessageRequest& request);
    scene::SceneModerationOutcome moderate_scene_message(
        const ModerateSceneMessageRequest& request);
    scene::SceneRetentionOutcome set_scene_retention(const SetSceneRetentionRequest& request);
    Result<scene::SceneView> get_scene(const SceneReadRequest& request);
    Result<scene::ScenePage> list_scenes(const SceneListRequest& request);
    Result<scene::SceneParticipantPage> list_scene_participants(
        const SceneParticipantListRequest& request);
    Result<scene::ScenePresencePage> list_scene_presence(
        const ScenePresenceListRequest& request);
    Result<scene::SceneVisitorPage> list_scene_visitors(
        const SceneVisitorListRequest& request);
    Result<scene::SceneMessagePage> list_scene_messages(const SceneMessageReadRequest& request);
    Result<scene::SceneRetentionPolicyView> get_scene_retention(
        const SceneRetentionQuery& request);
    Result<scene::SceneModerationPage> list_scene_message_moderation(
        const SceneModerationQuery& request);

    // F3 scoped memories. Mutations issue signed command identities over the session's
    // deterministic Cell stream identity; storage retains idempotent receipts and full
    // candidate/overlay revisions. Reads enforce the complete owner/privacy scope.
    MemoryPutOutcome put_memory_revision(const PutMemoryRevisionRequest& request);
    MemoryReviewOutcome review_memory(const ReviewMemoryRequest& request);
    MemoryRetentionOutcome set_memory_retention(const SetMemoryRetentionRequest& request);
    MemoryForgetOutcome forget_memory(const ForgetMemoryRequest& request);
    Result<memory::MemoryRetentionPolicyView> get_memory_retention(
        const GetMemoryRetentionRequest& request);
    Result<memory::MemoryForgetView> get_memory_forget(
        const GetMemoryForgetRequest& request);
    Result<memory::MemoryRecordView> get_memory(const GetMemoryRequest& request);
    Result<memory::MemoryListPage> list_memories(const memory::MemoryListRequest& request);
    Result<memory::MemoryRecallResult> recall_memory(
        const memory::MemoryRecallRequest& request);
    Result<memory::MemoryExplainResult> explain_memory(
        const memory::MemoryRecallRequest& request);
    Result<memory::MemoryContextView> pin_memory_context(
        const memory::MemoryContextPinRequest& request);
    Result<memory::MemoryContextView> get_memory_context(
        const memory::GetMemoryContextRequest& request);
    MemoryShareOutcome issue_memory_share(const IssueMemoryShareRequest& request);
    MemoryShareOutcome revoke_memory_share(const RevokeMemoryShareRequest& request);
    Result<memory::MemoryShareGrant> get_memory_share(
        const memory::MemoryShareGetRequest& request);
    Result<memory::MemorySharePage> list_memory_shares(
        const memory::MemoryShareListRequest& request);
    Result<memory::MemoryRebuildResult> rebuild_memory_scope(
        const memory::MemoryScope& scope);
    Result<memory::MemoryIndexStats> memory_index_stats(const memory::MemoryScope& scope);

    // F4 tenant budget accounting and governance. Mutations issue signed command
    // identities over the tenant budget control resource and keep durable receipts;
    // reads require the caller's effective tenant budget permission.
    BudgetPeriodOpenOutcome open_budget_period(const OpenBudgetPeriodRequest& request);
    BudgetPeriodStateOutcome begin_close_budget_period(
        const BeginCloseBudgetPeriodRequest& request);
    BudgetPeriodStateOutcome close_budget_period(const CloseBudgetPeriodRequest& request);
    BudgetGrantOutcome grant_budget(const GrantBudgetRequest& request);
    BudgetGrantOutcome downgrade_budget(const DowngradeBudgetRequest& request);
    BudgetAllocationOutcome allocate_budget(const AllocateBudgetRequest& request);
    BudgetAllocationOutcome reclaim_budget(const ReclaimBudgetRequest& request);
    BudgetTransferOutcome transfer_budget(const TransferBudgetRequest& request);
    BudgetReservationOutcome reserve_budget(const ReserveBudgetRequest& request);
    BudgetReservationOutcome settle_budget(const SettleBudgetRequest& request);
    BudgetReservationOutcome release_budget(const ReleaseBudgetRequest& request);
    BudgetReservationOutcome expire_budget_reservation(
        const ExpireBudgetReservationRequest& request);
    BudgetRoleOutcome publish_budget_role(const PublishBudgetRoleRequest& request);
    BudgetGrantIssueOutcome issue_budget_grant(const IssueBudgetGrantRequest& request);
    BudgetGrantRevokeOutcome revoke_budget_grant(const RevokeBudgetGrantRequest& request);
    BudgetOwnerOutcome add_budget_owner(const AddBudgetOwnerRequest& request);
    BudgetOwnerOutcome remove_budget_owner(const RemoveBudgetOwnerRequest& request);
    Result<budget::BudgetPeriodView> get_budget_period(const GetBudgetPeriodQuery& query);
    Result<budget::BudgetPeriodPage> list_budget_periods(const ListBudgetPeriodsQuery& query);
    Result<budget::BudgetNodeView> get_budget_node(const GetBudgetNodeQuery& query);
    Result<budget::BudgetNodePage> list_budget_nodes(const ListBudgetNodesQuery& query);
    Result<budget::BudgetEntryPage> list_budget_entries(const ListBudgetEntriesQuery& query);
    Result<budget::BudgetReservationPage> list_budget_reservations(
        const ListBudgetReservationsQuery& query);
    Result<budget::BudgetReservationPage> list_due_budget_reservations(
        const ListDueBudgetReservationsQuery& query);
    Result<budget::BudgetUsageView> budget_usage(const BudgetUsageQuery& query);
    Result<budget::BudgetPeriodReport> budget_period_report(
        const BudgetPeriodReportQuery& query);
    Result<budget::BudgetRolePage> list_budget_roles(const ListBudgetRolesQuery& query);
    Result<budget::BudgetGrantPage> list_budget_grants(const ListBudgetGrantsQuery& query);
    Result<budget::BudgetOwnerPage> list_budget_owners(const ListBudgetOwnersQuery& query);
    Result<budget::BudgetEffectivePermissions> budget_effective_permissions(
        const BudgetEffectivePermissionsQuery& query);

    // F5 persistent timeline/lineage branches. Mutations issue signed command identities
    // over the deterministic (tenant, world) timeline control resource and keep durable
    // receipts; reads require the caller's current timeline read permission. Sealed,
    // depth, watermark and cutpoint decisions stay inside the store transaction.
    TimelineNodeOutcome register_timeline_root(const RegisterTimelineRootCommand& command);
    TimelineNodeOutcome advance_timeline(const AdvanceTimelineCommand& command);
    TimelineNodeOutcome fork_timeline(const ForkTimelineCommand& command);
    TimelineDiscardOutcome discard_timeline(const DiscardTimelineCommand& command);
    TimelineNodeOutcome rollback_timeline(const RollbackTimelineCommand& command);
    TimelineCutpointOutcome create_timeline_cutpoint(
        const CreateTimelineCutpointCommand& command);
    TimelineCutpointOutcome pin_timeline_cutpoint(const PinTimelineCutpointCommand& command);
    TimelineCutpointOutcome release_timeline_cutpoint(
        const ReleaseTimelineCutpointCommand& command);
    TimelineReapOutcome reap_timeline_cutpoints(
        const ReapTimelineCutpointsCommand& command);
    Result<timeline::TimelineNode> get_timeline_node(const TimelineGetNodeQuery& query);
    Result<timeline::TimelineNodePage> list_timeline_nodes(
        const TimelineListNodesQuery& query);
    Result<timeline::TimelineChain> get_timeline_chain(const TimelineChainQuery& query);
    Result<timeline::TimelineCutpoint> get_timeline_cutpoint(
        const TimelineGetCutpointQuery& query);
    Result<timeline::TimelineCutpointPage> list_timeline_cutpoints(
        const TimelineListCutpointsQuery& query);
    // Root -> viewer chain converted into the pure lineage graph. This is the seam F3
    // memory recall/explain uses for include_ancestors; it never mutates the timeline.
    Result<lineage::Lineage> timeline_lineage(const timeline::TimelineScope& timeline_scope,
                                              SessionId viewer, PrincipalId reader);

    // Persistent director control plane over timeline sessions. Mutations issue signed
    // command identities over the deterministic (tenant, world) director control resource;
    // the store checks world `perm_director`, session seals, mode transitions and recall
    // bounds inside its transaction. Reads require `perm_read_world`.
    DirectorStateOutcome pause_director(const PauseDirectorCommand& command);
    DirectorStateOutcome resume_director(const ResumeDirectorCommand& command);
    DirectorStateOutcome step_director(const StepDirectorCommand& command);
    DirectorStateOutcome set_director_rate(const SetDirectorRateCommand& command);
    DirectorInjectionOutcome inject_director(const InjectDirectorCommand& command);
    DirectorRecallOutcome recall_director(const RecallDirectorCommand& command);
    Result<director::DirectorState> get_director_state(const DirectorStateQuery& query);
    Result<director::DirectorInjectionPage> list_director_injections(
        const DirectorListInjectionsQuery& query);
    Result<director::DirectorRecallPage> list_director_recalls(
        const DirectorListRecallsQuery& query);

    // F5++ runtime turn ledger. `tick` appends one immutable autonomous-intent turn over
    // the same director control resource; it never mutates timeline committed_seq. Reads
    // require `perm_read_world` and are checked inside the store transaction.
    DirectorTurnOutcome tick_director(const TickDirectorCommand& command);
    Result<director::DirectorTurn> get_director_turn(const DirectorGetTurnQuery& query);
    Result<director::DirectorTurnPage> list_director_turns(
        const DirectorListTurnsQuery& query);

    // F5+++ consumption cursor. `ack` moves the session's turn/injection watermarks
    // strictly forward as a signed director.ack command with a durable receipt; reads
    // require `perm_read_world` and are checked inside the store transaction. A pending
    // read never returns a consumed turn or a recalled injection.
    DirectorAckOutcome ack_director_cursor(const AckDirectorCommand& command);
    Result<director::DirectorCursor> get_director_cursor(const DirectorCursorQuery& query);
    Result<director::DirectorPending> list_director_pending(const DirectorPendingQuery& query);
    DirectorInjectionRecallOutcome recall_director_injection(
        const RecallDirectorInjectionCommand& command);

    // F5++++ director injection -> memory translation. `apply` reconciles pending
    // translations through the F3 memory authority using deterministic memory commands;
    // `list_director_memory_translations` is the bounded per-session evidence read.
    Result<DirectorMemoryApplyResult> apply_director_memory_translations(
        const ApplyDirectorMemoryTranslationsCommand& command);
    Result<director::DirectorMemoryTranslationPage> list_director_memory_translations(
        const DirectorMemoryTranslationsQuery& query);

    // F5+++++ world-level batch director control. One signed batch command applies
    // pause/resume/step to a bounded sorted set of sessions of one world in one
    // transaction; reads require perm_read_world and return immutable batch evidence.
    DirectorBatchOutcome batch_director(const BatchDirectorCommand& command);
    Result<director::DirectorBatchView> get_director_batch(const DirectorBatchQuery& query);
    Result<director::DirectorBatchPage> list_director_batches(
        const DirectorListBatchesQuery& query);

    // F5++++++ autonomy executor checkpoint. `get_director_autonomy_run` returns the
    // canonical default (revision 0, idle) without materializing a row; the save is an
    // optimistic revision CAS that requires current perm_director. An ambiguous save
    // COMMIT is reported as director.commit_unknown and is safe to retry by re-reading.
    Result<director::DirectorAutonomyRun> get_director_autonomy_run(
        const DirectorAutonomyRunQuery& query);
    Result<director::DirectorAutonomyRun> save_director_autonomy_run(
        const SaveDirectorAutonomyRunCommand& command);
    // Resets one parked ('failed') step to 'none' under optimistic CAS and current
    // perm_director. Revision mismatch is director.autonomy_conflict; a non-failed step
    // is director.autonomy_not_failed. Never acks the cursor or touches timeline heads.
    Result<director::DirectorAutonomyRun> retry_director_autonomy_run(
        const RetryDirectorAutonomyRunCommand& command);

    // F4+ subscription/entitlement ledger. Mutations issue signed command identities over
    // the deterministic per-tenant entitlement control resource; the store owns
    // subscription lifecycle, translation ordering and receipts. Permission checks reuse
    // tenant budget governance. Translation apply reconciles pending rows into budget
    // root grants/downgrades with deterministic budget commands.
    EntitlementSubscriptionOutcome subscribe_entitlement(
        const SubscribeEntitlementCommand& command);
    EntitlementSubscriptionOutcome upgrade_entitlement(
        const UpgradeEntitlementCommand& command);
    EntitlementSubscriptionOutcome downgrade_entitlement(
        const DowngradeEntitlementCommand& command);
    EntitlementSubscriptionOutcome cancel_entitlement(
        const CancelEntitlementCommand& command);
    Result<EntitlementApplyResult> apply_entitlement_translations(
        const ApplyEntitlementTranslationsCommand& command);
    Result<entitlement::EntitlementSubscription> get_entitlement_subscription(
        const EntitlementSubscriptionQuery& query);
    Result<entitlement::EntitlementSubscriptionPage> list_entitlement_subscriptions(
        const EntitlementListSubscriptionsQuery& query);
    Result<entitlement::EntitlementTranslationPage>
    list_entitlement_subscription_translations(
        const EntitlementSubscriptionTranslationsQuery& query);
    Result<entitlement::EntitlementTranslationPage> list_entitlement_translations(
        const EntitlementListTranslationsQuery& query);
    Result<entitlement::EntitlementRoleTranslationPage>
    list_entitlement_subscription_role_translations(
        const EntitlementSubscriptionRoleTranslationsQuery& query);
    Result<entitlement::EntitlementRoleTranslationPage> list_entitlement_role_translations(
        const EntitlementListRoleTranslationsQuery& query);

private:
    struct Impl;
    explicit CellService(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::cell_svc
