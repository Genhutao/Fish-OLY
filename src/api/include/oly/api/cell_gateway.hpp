// OLY · api: narrow, storage-agnostic cell gateway port.
// The HTTP/WS layer must never include libpq or reach a database directly. The application
// assembly implements this port over a CellService; methods are blocking and are only invoked
// from the bounded cell IO domain, never on a Beast reactor thread.
#pragma once

#include "oly/cell/contract.hpp"
#include "oly/cell/store.hpp"
#include "oly/budget/budget_store.hpp"
#include "oly/director/autonomy.hpp"
#include "oly/director/director.hpp"
#include "oly/entitlement/entitlement.hpp"
#include "oly/memory/scoped_memory.hpp"
#include "oly/memory/memory_context.hpp"
#include "oly/scene/store.hpp"
#include "oly/timeline/timeline.hpp"
#include "oly/world/codec.hpp"
#include "oly/world/world.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace oly::api {

struct CellCreateRequest {
    cell::TenantId tenant;
    // Required non-nil stream identity. Reuse stream and command after a lost response.
    std::optional<cell::StreamId> stream;
    oly::PrincipalId creator;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    // Empty means the gateway grants the creator the full single-cell permission mask.
    std::vector<cell::AclChange> acl;
    std::vector<std::byte> current_state;
    std::uint32_t state_schema{1};
    std::string genesis_kind;
    std::vector<std::byte> genesis_payload;
    // Required non-nil caller-retry key, retained together with the stream identity.
    oly::CommandId command;
};

struct CellCreated {
    cell::StreamKey stream;
    cell::StreamVersion version;
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
};
using CellCreateOutcome = std::variant<CellCreated, cell::NotCommitted, cell::UnknownCommit>;

struct CellAppendRequest {
    cell::StreamKey stream;
    oly::PrincipalId sender;
    oly::CommandId command;
    std::uint64_t required_permissions{1ull << 1};
    std::string action;
    std::string kind;
    std::vector<std::byte> payload;
    std::vector<std::byte> canonical_input;
};

struct CellChangeMemberRequest {
    cell::StreamKey stream;
    oly::PrincipalId actor;
    oly::PrincipalId member;
    // Exact replacement mask, bits 0..62; zero explicitly revokes the member.
    std::uint64_t permissions{};
    // Required non-nil retry key. Reuse the complete request after an uncertain result.
    oly::CommandId command;
};

struct CellAppended {
    cell::Receipt receipt;
    cell::StreamVersion version;
    cell::CommitEvidence evidence;
    bool replayed{};
    std::uint32_t attempts{1};
};
using CellAppendOutcome = std::variant<CellAppended, cell::NotCommitted, cell::UnknownCommit>;

// Pure-text model task admission. The HTTP layer only supplies prompt/output bound;
// action, permissions and the supplier identity remain server-fixed.
struct CellModelTaskRequest {
    cell::StreamKey stream;
    oly::PrincipalId principal;
    oly::CommandId command;
    std::string prompt;
    std::uint32_t max_output_bytes{};
};

struct CellModelTaskAccepted {
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
    // Present on fresh admission and on same-command replay; absent only if the
    // implementation does not support task admissions (it must fail closed instead).
    std::optional<cell::TaskRecord> task;
};
using CellModelTaskOutcome =
    std::variant<CellModelTaskAccepted, cell::NotCommitted, cell::UnknownCommit>;

// Explicit cancellation of a caller-owned pending text task before dispatch/result evidence.
struct CellModelTaskCancelRequest {
    cell::StreamKey stream;
    oly::PrincipalId principal;
    oly::CommandId command;
};
struct CellModelTaskCancelled {
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
};
using CellModelTaskCancelOutcome =
    std::variant<CellModelTaskCancelled, cell::NotCommitted, cell::UnknownCommit>;

// Explicit cancellation of any caller-owned pending command for an explicit action.
struct CellCommandCancelRequest {
    cell::StreamKey stream;
    oly::PrincipalId principal;
    std::string action;
    oly::CommandId command;
    // Authenticated actor; nil means principal. A different actor must currently hold
    // member_manage permission on the stream.
    oly::PrincipalId actor;
};
using CellCommandCancelOutcome = CellModelTaskCancelOutcome;

// ── F1 world / role / permission slice ──────────────────────────────────
// The world control stream shares the Cell ULID space and durable receipt/epoch
// semantics, but has its own canonical projection, role policies and delegated grants.

struct CellCreateWorldRequest {
    world::WorldKey key;
    oly::PrincipalId creator;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::vector<std::byte> canon;
    std::uint32_t canon_schema{1};
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
    oly::CommandId command;
};

struct CellWorldCreated {
    world::WorldKey key;
    cell::StreamVersion version;
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
};
using CellCreateWorldOutcome =
    std::variant<CellWorldCreated, cell::NotCommitted, cell::UnknownCommit>;
using CellWorldCreateOutcome = CellCreateWorldOutcome;

struct CellPublishWorldRoleRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    std::string role_name;
    world::PermissionMask permissions{};
    std::uint8_t max_delegation_depth{};
};

struct CellIssueWorldGrantRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    oly::PrincipalId principal;
    std::string role_name;
    std::uint32_t role_revision{};
    world::PermissionMask extra_permissions{};
    std::optional<cell::UnixMillis> expires_at;
};

struct CellRevokeWorldGrantRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    world::GrantId grant;
};

struct CellAddWorldOwnerRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    oly::PrincipalId principal;
};

struct CellRemoveWorldOwnerRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    oly::PrincipalId principal;
};

struct CellSetWorldLifecycleRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
};

struct CellWorldCommandResult {
    cell::StreamVersion version;
    cell::Receipt receipt;
    cell::CommitEvidence evidence;
    bool replayed{};
    world::WorldCommandEffect effect;
};
using CellWorldCommandOutcome =
    std::variant<CellWorldCommandResult, cell::NotCommitted, cell::UnknownCommit>;

struct CellWorldReadRequest {
    world::WorldKey world;
    oly::PrincipalId reader;
};

struct CellWorldListRequest {
    cell::TenantId tenant;
    oly::PrincipalId reader;
    std::uint32_t limit{world::default_world_list_limit};
    std::optional<world::WorldId> after_world;
    std::optional<cell::Lifecycle> lifecycle;
    std::optional<oly::PrincipalId> created_by;
};

struct CellWorldOwnerListRequest {
    world::WorldKey world;
    oly::PrincipalId reader;
    std::uint32_t limit{world::default_world_owner_list_limit};
    std::optional<oly::PrincipalId> after_principal;
};

struct CellWorldRoleListRequest {
    world::WorldKey world;
    oly::PrincipalId reader;
    std::uint32_t limit{world::default_world_role_list_limit};
    std::optional<std::string> after_role;
    std::optional<std::string> name_prefix;
};

struct CellWorldGrantListRequest {
    world::WorldKey world;
    oly::PrincipalId reader;
    std::uint32_t limit{world::default_world_grant_list_limit};
    std::optional<world::GrantId> after_grant;
    world::GrantState state{world::GrantState::all};
    std::optional<oly::PrincipalId> principal;
    std::optional<std::string> role_name;
};

// ── F2 scene / co-presence slice ─────────────────────────────────────────
// Scene control-plane commands ride the world control stream and reuse the world
// command result/receipt/UnknownCommit envelope. Data-plane writes return scene/store
// outcomes directly and preserve UnknownCommit carrying the original CommandKey.

struct CellCreateSceneRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    scene::SceneId scene;
    std::string title;
    std::uint32_t capacity{};
};

struct CellUpdateSceneRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    scene::SceneId scene;
    std::string title;
    std::uint32_t capacity{};
    std::uint64_t expected_revision{};
};

struct CellSetSceneLifecycleRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    scene::SceneId scene;
    cell::Lifecycle lifecycle{cell::Lifecycle::active};
};

struct CellGrantSceneVisitorRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    scene::SceneId scene;
    oly::PrincipalId principal;
    ::oly::scene::ScenePermissionMask permissions{};
    std::optional<cell::UnixMillis> expires_at;
};

struct CellRevokeSceneVisitorRequest {
    world::WorldKey world;
    oly::PrincipalId actor;
    oly::CommandId command;
    scene::SceneId scene;
    ::oly::scene::SceneVisitorGrantId grant;
};

struct CellSceneReadRequest {
    scene::SceneKey key;
    oly::PrincipalId reader;
};

struct CellSceneListRequest {
    world::WorldKey world;
    oly::PrincipalId reader;
    std::uint32_t limit{scene::default_scene_list_limit};
    std::optional<scene::SceneId> after_scene;
    std::optional<cell::Lifecycle> lifecycle;
    std::optional<std::string> title_prefix;
};

struct CellSceneParticipantListRequest {
    scene::SceneKey key;
    oly::PrincipalId reader;
    std::uint32_t limit{scene::default_scene_member_list_limit};
    std::optional<oly::PrincipalId> after_principal;
};

struct CellScenePresenceListRequest {
    scene::SceneKey key;
    oly::PrincipalId reader;
    std::uint32_t limit{scene::default_scene_member_list_limit};
    std::optional<oly::PrincipalId> after_principal;
};

struct CellSceneVisitorListRequest {
    scene::SceneKey key;
    oly::PrincipalId reader;
    std::uint32_t limit{scene::default_scene_member_list_limit};
    std::optional<scene::SceneVisitorGrantId> after_grant;
    scene::SceneVisitorState state{scene::SceneVisitorState::all};
    std::optional<oly::PrincipalId> principal;
};

struct CellSceneMessageReadRequest {
    scene::SceneKey key;
    oly::PrincipalId reader;
    std::uint64_t after_seq{};
    std::uint32_t limit{64};
    std::uint32_t max_bytes{64 * 1024};
    // Governance read opt-in (requires world perm_moderate_scenes): include hidden and
    // retention-expired messages with their effective state.
    bool include_hidden{false};
};

struct CellModerateSceneMessageRequest {
    scene::SceneKey key;
    oly::PrincipalId actor;
    oly::CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::uint64_t seq{};
    scene::SceneModerationAction action{scene::SceneModerationAction::hide};
    std::string reason;
};

struct CellSetSceneRetentionRequest {
    scene::SceneKey key;
    oly::PrincipalId actor;
    oly::CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::int64_t retention_ms{};
};

struct CellSceneModerationReadRequest {
    scene::SceneKey key;
    oly::PrincipalId reader;
    std::uint64_t seq{};
    std::uint64_t after_revision{};
    std::uint32_t limit{scene::default_scene_moderation_page_rows};
};

struct CellEnterSceneRequest {
    scene::SceneKey key;
    oly::PrincipalId actor;
    oly::CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::int64_t ttl_ms{};
};

struct CellLeaveSceneRequest {
    scene::SceneKey key;
    oly::PrincipalId actor;
    oly::CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
};

struct CellHeartbeatSceneRequest {
    scene::SceneKey key;
    oly::PrincipalId actor;
    oly::CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::uint64_t expected_generation{};
    std::int64_t ttl_ms{};
};

struct CellSendSceneMessageRequest {
    scene::SceneKey key;
    oly::PrincipalId sender;
    oly::CommandId command;
    cell::CellId owner_cell;
    cell::OwnerEpoch owner_epoch;
    std::vector<std::byte> body;
};

// ── F3 scoped memory slice ───────────────────────────────────────────────
// Scope is fully explicit; owner always comes from the authenticated credential at
// the HTTP edge, never from a request body.
struct CellMemoryPutRequest {
    memory::MemoryScope scope;
    oly::MemoryId memory;
    std::uint64_t expected_revision{};
    memory::MemoryRevisionInput input;
    oly::CommandId command;
};
struct CellMemoryReviewRequest {
    memory::MemoryScope scope;
    oly::MemoryId memory;
    std::uint64_t expected_candidate_revision{};
    std::uint64_t expected_overlay_revision{};
    memory::MemoryOverlayOp op{memory::MemoryOverlayOp::Accept};
    std::string content;
    double importance{};
    oly::MemoryId merge_target;
    oly::CommandId command;
};
struct CellMemoryGetRequest {
    memory::MemoryScope scope;
    oly::MemoryId memory;
    PrincipalId requester{};
    std::optional<memory::MemoryShareId> share_grant;
};
struct CellIssueMemoryShareRequest {
    cell::TenantId tenant;
    world::WorldId world;
    PrincipalId actor;
    PrincipalId grantee;
    PrincipalId persona;
    std::optional<SessionId> session;
    std::uint64_t permissions{memory::memory_share_perm_read};
    std::optional<std::int64_t> expires_at_ms;
    oly::CommandId command;
};
struct CellRevokeMemoryShareRequest {
    cell::TenantId tenant;
    world::WorldId world;
    PrincipalId actor;
    memory::MemoryShareId grant;
    oly::CommandId command;
};
struct CellMemoryRetentionRequest {
    memory::MemoryScope scope;
    std::int64_t retention_ms{0};
    oly::CommandId command;
};
struct CellMemoryForgetRequest {
    memory::MemoryScope scope;
    oly::MemoryId memory;
    std::string reason;
    oly::CommandId command;
};
using CellMemoryPutOutcome = std::variant<memory::MemoryRevisionResult,
                                          cell::NotCommitted, cell::UnknownCommit>;
using CellMemoryReviewOutcome = std::variant<memory::MemoryReviewResult,
                                             cell::NotCommitted, cell::UnknownCommit>;
using CellMemoryRetentionOutcome = std::variant<memory::MemoryRetentionResult,
                                                cell::NotCommitted, cell::UnknownCommit>;
using CellMemoryForgetOutcome = std::variant<memory::MemoryForgetResult,
                                             cell::NotCommitted, cell::UnknownCommit>;
using CellMemoryShareOutcome = std::variant<memory::MemoryShareResult,
                                            cell::NotCommitted, cell::UnknownCommit>;

// ── F4 tenant budget slice ───────────────────────────────────────────────
// The tenant is fixed by the server assembly. actor/reader is the authenticated
// principal injected by the HTTP edge, never a client-supplied body or query field.
struct CellBudgetOpenPeriodRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::int64_t starts_at_ms{};
    std::int64_t ends_at_ms{};
    budget::BudgetCarryoverPolicy carryover_policy{budget::BudgetCarryoverPolicy::none};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetBeginClosePeriodRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetClosePeriodRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetGrantRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::int64_t amount{};
    std::string source_ref;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetDowngradeRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::int64_t amount{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetAllocateRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetNodeId parent_node;
    budget::BudgetNodeRef child;
    std::int64_t amount{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetReclaimRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetNodeId node;
    std::int64_t amount{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetTransferRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetNodeId source_node;
    budget::BudgetNodeId target_node;
    std::int64_t amount{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetReserveRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetNodeId node;
    std::int64_t amount{};
    std::optional<std::int64_t> expires_at_ms;
    budget::BudgetExpiryPolicy expiry_policy{budget::BudgetExpiryPolicy::manual};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetSettleRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetReservationId reservation;
    std::int64_t actual_amount{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetReleaseRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetReservationId reservation;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetExpireRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetReservationId reservation;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetPublishRoleRequest {
    cell::TenantId tenant;
    std::string role_name;
    budget::BudgetPermissionMask permissions{};
    std::uint32_t max_delegation_depth{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetIssueGrantRequest {
    cell::TenantId tenant;
    oly::PrincipalId principal;
    std::string role_name;
    std::uint64_t role_revision{};
    budget::BudgetPermissionMask extra_permissions{};
    std::optional<budget::BudgetGrantId> parent_grant;
    std::optional<std::int64_t> expires_at_ms;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetRevokeGrantRequest {
    cell::TenantId tenant;
    budget::BudgetGrantId grant;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetAddOwnerRequest {
    cell::TenantId tenant;
    oly::PrincipalId principal;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetRemoveOwnerRequest {
    cell::TenantId tenant;
    oly::PrincipalId principal;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellBudgetGetPeriodRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    oly::PrincipalId reader;
};

struct CellBudgetListPeriodsRequest {
    cell::TenantId tenant;
    std::optional<std::string> unit;
    std::uint32_t limit{budget::max_budget_period_page};
    std::optional<std::uint64_t> after_period_no;
    oly::PrincipalId reader;
};

struct CellBudgetGetNodeRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    budget::BudgetNodeId node;
    oly::PrincipalId reader;
};

struct CellBudgetListNodesRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<budget::BudgetNodeKind> kind;
    std::optional<budget::BudgetNodeId> parent_node;
    std::uint32_t limit{budget::max_budget_node_page};
    std::optional<budget::BudgetNodeId> after_node;
    oly::PrincipalId reader;
};

struct CellBudgetListEntriesRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<budget::BudgetNodeId> node;
    std::uint32_t limit{budget::max_budget_entry_page};
    std::optional<std::int64_t> after_at_ms;
    std::optional<budget::BudgetEntryId> after_entry;
    oly::PrincipalId reader;
};

struct CellBudgetUsageRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<budget::BudgetNodeId> node;
    std::optional<budget::BudgetEntryKind> kind;
    oly::PrincipalId reader;
};

struct CellBudgetListReservationsRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    std::optional<budget::BudgetReservationState> state;
    std::optional<budget::BudgetNodeId> node;
    std::uint32_t limit{budget::max_budget_reservation_page};
    std::optional<budget::BudgetReservationId> after_reservation;
    oly::PrincipalId reader;
};

struct CellBudgetPeriodReportRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint64_t period_no{};
    oly::PrincipalId reader;
};

struct CellBudgetListDueReservationsRequest {
    cell::TenantId tenant;
    std::string unit;
    std::uint32_t limit{budget::max_budget_due_reservation_page};
    oly::PrincipalId reader;
};

struct CellBudgetListRolesRequest {
    cell::TenantId tenant;
    std::uint32_t limit{budget::max_budget_role_page};
    std::optional<std::string> after_role_name;
    std::optional<std::uint64_t> after_revision;
    oly::PrincipalId reader;
};

struct CellBudgetListGrantsRequest {
    cell::TenantId tenant;
    std::optional<oly::PrincipalId> principal;
    std::uint32_t limit{budget::max_budget_grant_page};
    std::optional<budget::BudgetGrantId> after_grant;
    oly::PrincipalId reader;
};

struct CellBudgetListOwnersRequest {
    cell::TenantId tenant;
    std::uint32_t limit{budget::max_budget_owner_page};
    std::optional<oly::PrincipalId> after_principal;
    oly::PrincipalId reader;
};

struct CellBudgetPermissionsRequest {
    cell::TenantId tenant;
    oly::PrincipalId principal;
    std::optional<std::int64_t> at_ms;
    oly::PrincipalId reader;
};

using CellBudgetPeriodOpenOutcome =
    std::variant<budget::BudgetPeriodOpenResult, cell::NotCommitted, cell::UnknownCommit>;
using CellBudgetPeriodStateOutcome =
    std::variant<budget::BudgetPeriodStateResult, cell::NotCommitted, cell::UnknownCommit>;
using CellBudgetGrantOutcome =
    std::variant<budget::BudgetGrantResult, cell::NotCommitted, cell::UnknownCommit>;
using CellBudgetAllocationOutcome =
    std::variant<budget::BudgetAllocationResult, cell::NotCommitted, cell::UnknownCommit>;
using CellBudgetTransferOutcome =
    std::variant<budget::BudgetTransferResult, cell::NotCommitted, cell::UnknownCommit>;
using CellBudgetReservationOutcome =
    std::variant<budget::BudgetReservationResult, cell::NotCommitted, cell::UnknownCommit>;
using CellBudgetRoleOutcome =
    std::variant<budget::BudgetRoleResult, cell::NotCommitted, cell::UnknownCommit>;
using CellBudgetGrantIssueOutcome =
    std::variant<budget::BudgetGrantIssueResult, cell::NotCommitted, cell::UnknownCommit>;
using CellBudgetGrantRevokeOutcome =
    std::variant<budget::BudgetGrantRevokeResult, cell::NotCommitted, cell::UnknownCommit>;
using CellBudgetOwnerOutcome =
    std::variant<budget::BudgetOwnerResult, cell::NotCommitted, cell::UnknownCommit>;

// ── F5 persistent timeline / lineage slice ───────────────────────────────
// The timeline scope is fixed by the path world plus the assembled tenant; actor/reader
// is the authenticated principal injected by the HTTP edge, never a client body field.
// Mutations carry the complete domain request fields so the adapter only adds the signed
// identity and digest. Reads are answered with the domain views unchanged.
struct CellTimelineRegisterRootRequest {
    timeline::TimelineScope scope;
    oly::SessionId session;
    oly::SessionId canon;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellTimelineAdvanceRequest {
    timeline::TimelineScope scope;
    oly::SessionId session;
    std::uint64_t committed_seq{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellTimelineForkRequest {
    timeline::TimelineScope scope;
    oly::SessionId parent;
    std::uint64_t fork_offset{};
    oly::SessionId new_session;
    std::optional<oly::SessionId> canon;
    bool sandbox{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellTimelineDiscardRequest {
    timeline::TimelineScope scope;
    oly::SessionId branch;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellTimelineRollbackRequest {
    timeline::TimelineScope scope;
    oly::SessionId source;
    std::uint64_t to_seq{};
    oly::SessionId new_session;
    std::optional<oly::SessionId> canon;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellTimelineCutpointCreateRequest {
    timeline::TimelineScope scope;
    oly::SessionId session;
    std::uint64_t cut_seq{};
    oly::SessionId canon;
    std::uint32_t schema_version{timeline::timeline_cut_digest_version};
    std::string reason;
    std::uint64_t retention_ms{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellTimelineCutpointPinRequest {
    timeline::TimelineScope scope;
    timeline::TimelineCutId cut;
    std::string reason;
    std::uint64_t retention_ms{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellTimelineCutpointReleaseRequest {
    timeline::TimelineScope scope;
    timeline::TimelineCutId cut;
    timeline::TimelinePinId pin;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellTimelineNodeReadRequest {
    timeline::TimelineScope scope;
    oly::SessionId session;
    oly::PrincipalId reader;
};

struct CellTimelineNodeListRequest {
    timeline::TimelineScope scope;
    std::optional<oly::SessionId> parent;
    std::optional<timeline::TimelineNodeState> state;
    std::uint32_t limit{timeline::max_timeline_node_page};
    std::optional<oly::SessionId> after_session;
    oly::PrincipalId reader;
};

struct CellTimelineChainReadRequest {
    timeline::TimelineScope scope;
    oly::SessionId viewer;
    oly::PrincipalId reader;
};

struct CellTimelineCutpointReadRequest {
    timeline::TimelineScope scope;
    timeline::TimelineCutId cut;
    oly::PrincipalId reader;
};

struct CellTimelineCutpointListRequest {
    timeline::TimelineScope scope;
    std::optional<oly::SessionId> session;
    bool include_expired{false};
    std::uint32_t limit{timeline::max_timeline_cutpoint_page};
    std::optional<timeline::TimelineCutId> after_cut;
    oly::PrincipalId reader;
};

struct CellTimelineCutpointReapRequest {
    timeline::TimelineScope scope;
    std::uint32_t limit{timeline::default_timeline_reap_limit};
    oly::PrincipalId actor;
    oly::CommandId command;
};

// A cutpoint mutation always names the retention pin it created (create/pin) or released
// (release). The pin identity is derived, never client-supplied, so it is returned to the
// caller that must later address it; the cutpoint view itself stays the domain struct.
struct CellTimelineCutpointCommandResult {
    timeline::TimelineCutpointResult result;
    // Nil only when the implementation cannot derive the pin (must fail closed instead).
    timeline::TimelinePinId pin;
};

using CellTimelineNodeOutcome = std::variant<timeline::TimelineNodeResult,
                                             cell::NotCommitted, cell::UnknownCommit>;
using CellTimelineDiscardOutcome = std::variant<timeline::TimelineDiscardResult,
                                                cell::NotCommitted, cell::UnknownCommit>;
using CellTimelineCutpointOutcome = std::variant<CellTimelineCutpointCommandResult,
                                                 cell::NotCommitted, cell::UnknownCommit>;
using CellTimelineReapOutcome = std::variant<timeline::ReapTimelineCutpointsResult,
                                             cell::NotCommitted, cell::UnknownCommit>;

// ── Persistent director control plane over timeline sessions ───────────────
// Scope is fixed by the path world plus the assembled tenant; actor/reader comes from
// the authenticated principal. Mutations name the target timeline session and their
// domain parameters; the adapter adds the signed identity and canonical digest.
struct CellDirectorPauseRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    director::DirectorMode mode{director::DirectorMode::paused_autonomy};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellDirectorResumeRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellDirectorStepRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::uint32_t count{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellDirectorRateRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::uint32_t rate_q16{director::director_default_rate_q16};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellDirectorInjectRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    director::DirectorInjectionKind kind{director::DirectorInjectionKind::narration};
    std::string text;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellDirectorRecallRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::uint64_t target_seq{};
    std::string reason;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellDirectorStateReadRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    oly::PrincipalId reader;
};

struct CellDirectorInjectionsRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::uint32_t limit{director::default_director_page_rows};
    std::optional<std::uint64_t> after_seq;
    oly::PrincipalId reader;
};

struct CellDirectorRecallsRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::uint32_t limit{director::default_director_page_rows};
    std::optional<std::uint64_t> after_seq;
    oly::PrincipalId reader;
};

// F5++ runtime turn ledger. The tick records bounded autonomous intent evidence; it
// never mutates the timeline committed_seq or any fact.
struct CellDirectorTickRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::uint32_t ticks{1};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellDirectorTurnReadRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    oly::PrincipalId reader;
};

struct CellDirectorTurnsRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::uint32_t limit{director::default_director_page_rows};
    std::optional<std::uint64_t> after_seq;
    oly::PrincipalId reader;
};

// F5+++ consumption cursor. The ack names the exact turn/injection watermarks it
// consumed (absent = untouched); reads are bounded and never return recalled injections.
struct CellDirectorAckRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::optional<std::uint64_t> turn_seq;
    std::optional<std::uint64_t> injection_seq;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellDirectorRecallInjectionRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::uint64_t injection_seq{};
    std::string reason;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellDirectorCursorReadRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    oly::PrincipalId reader;
};

struct CellDirectorPendingRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::uint32_t limit{director::default_director_page_rows};
    std::optional<std::uint64_t> after_turn_seq;
    std::optional<std::uint64_t> after_injection_seq;
    oly::PrincipalId reader;
};

// F5++++++ autonomy executor run checkpoint read face (canonical default when absent).
struct CellDirectorAutonomyReadRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    oly::PrincipalId reader;
};

struct CellDirectorAutonomyRetryRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::uint64_t expected_revision{};
    oly::PrincipalId actor;
};

using CellDirectorStateOutcome = std::variant<director::DirectorStateResult,
                                              cell::NotCommitted, cell::UnknownCommit>;
using CellDirectorInjectionOutcome = std::variant<director::DirectorInjectionResult,
                                                  cell::NotCommitted, cell::UnknownCommit>;
using CellDirectorRecallOutcome = std::variant<director::DirectorRecallResult,
                                               cell::NotCommitted, cell::UnknownCommit>;
using CellDirectorTurnOutcome = std::variant<director::DirectorTurnResult,
                                             cell::NotCommitted, cell::UnknownCommit>;
using CellDirectorAckOutcome = std::variant<director::AckDirectorResult,
                                            cell::NotCommitted, cell::UnknownCommit>;
using CellDirectorInjectionRecallOutcome =
    std::variant<director::DirectorInjectionRecallResult, cell::NotCommitted,
                 cell::UnknownCommit>;
using CellDirectorBatchOutcome = std::variant<director::DirectorBatchResult,
                                              cell::NotCommitted, cell::UnknownCommit>;

// F5+++++ world-level batch director control. One signed batch applies pause/resume/step
// to an explicit bounded set of sessions of one world; reads return immutable audit.
struct CellDirectorBatchRequest {
    director::DirectorScope scope;
    director::DirectorBatchAction action{director::DirectorBatchAction::pause};
    director::DirectorMode mode{director::DirectorMode::paused_autonomy};
    std::uint32_t step_count{};
    std::vector<oly::SessionId> sessions;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellDirectorBatchReadRequest {
    director::DirectorScope scope;
    director::DirectorBatchId batch;
    oly::PrincipalId reader;
};

struct CellDirectorBatchesRequest {
    director::DirectorScope scope;
    std::uint32_t limit{director::default_director_batch_page_rows};
    std::optional<director::DirectorBatchId> after_batch;
    oly::PrincipalId reader;
};

// F5++++ injection -> memory translation. Apply reconciles a bounded tenant-wide batch
// through deterministic memory commands; reads list one session's translation evidence.
struct CellDirectorMemoryTranslationsRequest {
    director::DirectorScope scope;
    oly::SessionId session;
    std::optional<director::DirectorMemoryTranslationStatus> status;
    std::uint32_t limit{director::default_director_memory_translation_page};
    std::optional<director::DirectorMemoryTranslationId> after_translation;
    oly::PrincipalId reader;
};

struct CellDirectorMemoryApplyRequest {
    cell::TenantId tenant;
    std::uint32_t limit{director::max_director_memory_translation_batch};
    bool retry_blocked{};
    oly::PrincipalId actor;
};

struct CellDirectorMemoryApplyItem {
    director::DirectorMemoryTranslationId translation;
    director::DirectorInjectionId injection;
    director::DirectorScope scope;
    oly::SessionId session;
    std::uint64_t injection_seq{};
    oly::MemoryId memory;
    director::DirectorMemoryTranslationStatus status{
        director::DirectorMemoryTranslationStatus::pending};
    std::uint64_t candidate_revision{};
    std::string error_code;
    bool memory_replayed{};
    bool unknown{};
};

struct CellDirectorMemoryApplyResult {
    std::vector<CellDirectorMemoryApplyItem> items;
    std::size_t applied{};
    std::size_t blocked{};
    std::size_t unknown{};
    bool truncated{};
};

struct CellEntitlementSubscribeRequest {
    cell::TenantId tenant;
    std::string unit;
    oly::PrincipalId subscriber;
    std::string plan_id;
    std::int64_t grant_amount{};
    std::uint64_t period_no{};
    std::optional<entitlement::EntitlementRoleBinding> role_binding;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellEntitlementUpgradeRequest {
    cell::TenantId tenant;
    entitlement::EntitlementSubscriptionId subscription;
    std::string plan_id;
    std::int64_t new_grant_amount{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellEntitlementDowngradeRequest {
    cell::TenantId tenant;
    entitlement::EntitlementSubscriptionId subscription;
    std::string plan_id;
    std::int64_t new_grant_amount{};
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellEntitlementCancelRequest {
    cell::TenantId tenant;
    entitlement::EntitlementSubscriptionId subscription;
    oly::PrincipalId actor;
    oly::CommandId command;
};

struct CellEntitlementApplyRequest {
    cell::TenantId tenant;
    std::uint32_t limit{entitlement::default_entitlement_translation_batch};
    bool retry_blocked{};
    oly::PrincipalId actor;
};

struct CellEntitlementSubscriptionReadRequest {
    cell::TenantId tenant;
    entitlement::EntitlementSubscriptionId subscription;
    oly::PrincipalId reader;
};

struct CellEntitlementSubscriptionsRequest {
    cell::TenantId tenant;
    std::optional<std::string> unit;
    std::uint32_t limit{entitlement::default_entitlement_subscription_page};
    std::optional<entitlement::EntitlementSubscriptionId> after_subscription;
    oly::PrincipalId reader;
};

struct CellEntitlementSubscriptionTranslationsRequest {
    cell::TenantId tenant;
    entitlement::EntitlementSubscriptionId subscription;
    std::uint32_t limit{entitlement::default_entitlement_translation_page};
    std::optional<std::uint64_t> after_revision;
    oly::PrincipalId reader;
};

struct CellEntitlementTranslationsRequest {
    cell::TenantId tenant;
    std::optional<entitlement::EntitlementTranslationStatus> status;
    std::uint32_t limit{entitlement::default_entitlement_translation_page};
    std::optional<entitlement::EntitlementTranslationId> after_translation;
    oly::PrincipalId reader;
};

struct CellEntitlementSubscriptionRoleTranslationsRequest {
    cell::TenantId tenant;
    entitlement::EntitlementSubscriptionId subscription;
    std::uint32_t limit{entitlement::default_entitlement_translation_page};
    std::optional<std::uint64_t> after_revision;
    oly::PrincipalId reader;
};

struct CellEntitlementRoleTranslationsRequest {
    cell::TenantId tenant;
    std::optional<entitlement::EntitlementTranslationStatus> status;
    std::uint32_t limit{entitlement::default_entitlement_translation_page};
    std::optional<entitlement::EntitlementRoleTranslationId> after_translation;
    oly::PrincipalId reader;
};

using CellEntitlementSubscriptionOutcome = std::variant<
    entitlement::EntitlementSubscriptionResult, cell::NotCommitted, cell::UnknownCommit>;

struct CellEntitlementApplyItem {
    entitlement::EntitlementTranslationId translation;
    entitlement::EntitlementSubscriptionId subscription;
    std::uint64_t revision{};
    entitlement::EntitlementTranslationAction action{
        entitlement::EntitlementTranslationAction::grant};
    std::int64_t amount{};
    std::string unit;
    std::uint64_t period_no{};
    entitlement::EntitlementTranslationStatus status{
        entitlement::EntitlementTranslationStatus::pending};
    std::optional<budget::BudgetEntryId> budget_entry;
    std::string error_code;
    bool budget_replayed{};
    bool unknown{};
};

struct CellEntitlementRoleApplyItem {
    entitlement::EntitlementRoleTranslationId role_translation;
    entitlement::EntitlementSubscriptionId subscription;
    std::uint64_t revision{};
    entitlement::EntitlementRoleTranslationAction action{
        entitlement::EntitlementRoleTranslationAction::grant_role};
    world::WorldId world;
    std::string role_name;
    oly::PrincipalId principal;
    world::GrantId grant_id;
    entitlement::EntitlementTranslationStatus status{
        entitlement::EntitlementTranslationStatus::pending};
    std::string error_code;
    bool unknown{};
};

struct CellEntitlementApplyResult {
    std::vector<CellEntitlementApplyItem> items;
    std::vector<CellEntitlementRoleApplyItem> role_items;
    std::size_t applied{};
    std::size_t blocked{};
    std::size_t unknown{};
    bool truncated{};
};

// Authority is expressed with the portable contract types only; the api layer never
// includes the PostgreSQL adapter header.
struct CellAuthority {
    cell::AuthoritySnapshot snapshot;
    cell::CommitEvidence evidence;
};

// Blocking port. Implementations own identity issuance, version retries and evidence;
// they must never turn UnknownCommit into a negative terminal answer.
class CellGateway {
public:
    virtual ~CellGateway() = default;

    virtual CellCreateOutcome create_stream(const CellCreateRequest& request) = 0;
    virtual CellAppendOutcome append_message(const CellAppendRequest& request) = 0;
    // Optional for existing adapters; unsupported implementations must fail closed.
    virtual CellAppendOutcome change_member(const CellChangeMemberRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "member changes are not supported")};
    }
    // Optional for existing adapters; unsupported implementations must fail closed.
    virtual CellModelTaskOutcome submit_model_task(const CellModelTaskRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "model tasks are not supported")};
    }
    // Optional for existing adapters; unsupported implementations must fail closed.
    virtual CellModelTaskCancelOutcome cancel_model_task(const CellModelTaskCancelRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "model task cancellation is not supported")};
    }
    // Optional for existing adapters; unsupported implementations must fail closed.
    virtual CellCommandCancelOutcome cancel_command(const CellCommandCancelRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "command cancellation is not supported")};
    }
    // Optional F1 world/role/permission port for existing adapters.
    virtual CellCreateWorldOutcome create_world(const CellCreateWorldRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "world creation is not supported")};
    }
    virtual CellWorldCommandOutcome publish_world_role(const CellPublishWorldRoleRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "world role publishing is not supported")};
    }
    virtual CellWorldCommandOutcome issue_world_grant(const CellIssueWorldGrantRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "world grant issuance is not supported")};
    }
    virtual CellWorldCommandOutcome revoke_world_grant(const CellRevokeWorldGrantRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "world grant revocation is not supported")};
    }
    virtual CellWorldCommandOutcome add_world_owner(const CellAddWorldOwnerRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "world owner addition is not supported")};
    }
    virtual CellWorldCommandOutcome remove_world_owner(const CellRemoveWorldOwnerRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "world owner removal is not supported")};
    }
    virtual CellWorldCommandOutcome set_world_lifecycle(const CellSetWorldLifecycleRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "world lifecycle changes are not supported")};
    }
    virtual Result<world::WorldView> get_world(const CellWorldReadRequest&) {
        return unexpected(err("cell.unsupported", "world reads are not supported"));
    }
    virtual Result<world::WorldPage> list_worlds(const CellWorldListRequest&) {
        return unexpected(err("cell.unsupported", "world listing is not supported"));
    }
    virtual Result<world::RolePage> list_world_roles(const CellWorldRoleListRequest&) {
        return unexpected(err("cell.unsupported", "world role listing is not supported"));
    }
    virtual Result<world::GrantPage> list_world_grants(const CellWorldGrantListRequest&) {
        return unexpected(err("cell.unsupported", "world grant listing is not supported"));
    }
    virtual Result<world::OwnerPage> list_world_owners(const CellWorldOwnerListRequest&) {
        return unexpected(err("cell.unsupported", "world owner listing is not supported"));
    }
    virtual Result<CellAuthority> authority(const cell::StreamKey& stream,
                                            oly::PrincipalId reader,
                                            std::uint64_t required_permissions) = 0;
    virtual Result<cell::HistoryPage> history(const cell::HistoryPageRequest& request) = 0;
    virtual Result<cell::ReceiptLookup> lookup(const cell::CommandIdentity& identity,
                                               oly::PrincipalId reader) = 0;
    // Optional F2 scene/co-presence port for existing adapters (appended after the
    // established virtual surface so adapters compiled against earlier headers keep
    // their existing vtable slots; unsupported implementations fail closed).
    virtual CellWorldCommandOutcome create_scene(const CellCreateSceneRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "scene creation is not supported")};
    }
    virtual CellWorldCommandOutcome update_scene(const CellUpdateSceneRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "scene updates are not supported")};
    }
    virtual CellWorldCommandOutcome set_scene_lifecycle(
        const CellSetSceneLifecycleRequest&) {
        return cell::NotCommitted{err("cell.unsupported",
                                      "scene lifecycle changes are not supported")};
    }
    virtual CellWorldCommandOutcome grant_scene_visitor(
        const CellGrantSceneVisitorRequest&) {
        return cell::NotCommitted{err("cell.unsupported",
                                      "scene visitor grant issuance is not supported")};
    }
    virtual CellWorldCommandOutcome revoke_scene_visitor(
        const CellRevokeSceneVisitorRequest&) {
        return cell::NotCommitted{err("cell.unsupported",
                                      "scene visitor grant revocation is not supported")};
    }
    virtual scene::ScenePresenceOutcome enter_scene(const CellEnterSceneRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "scene entry is not supported")};
    }
    virtual scene::SceneLeaveOutcome leave_scene(const CellLeaveSceneRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "scene leave is not supported")};
    }
    virtual scene::ScenePresenceOutcome heartbeat_scene(const CellHeartbeatSceneRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "scene heartbeats are not supported")};
    }
    virtual scene::SceneMessageOutcome send_scene_message(
        const CellSendSceneMessageRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "scene messages are not supported")};
    }
    virtual Result<scene::SceneView> get_scene(const CellSceneReadRequest&) {
        return unexpected(err("cell.unsupported", "scene reads are not supported"));
    }
    virtual Result<scene::ScenePage> list_scenes(const CellSceneListRequest&) {
        return unexpected(err("cell.unsupported", "scene listing is not supported"));
    }
    virtual Result<scene::SceneParticipantPage> list_scene_participants(
        const CellSceneParticipantListRequest&) {
        return unexpected(err("cell.unsupported", "scene participant listing is not supported"));
    }
    virtual Result<scene::ScenePresencePage> list_scene_presence(
        const CellScenePresenceListRequest&) {
        return unexpected(err("cell.unsupported", "scene presence listing is not supported"));
    }
    virtual Result<scene::SceneVisitorPage> list_scene_visitors(
        const CellSceneVisitorListRequest&) {
        return unexpected(err("cell.unsupported", "scene visitor listing is not supported"));
    }
    virtual Result<scene::SceneMessagePage> list_scene_messages(
        const CellSceneMessageReadRequest&) {
        return unexpected(err("cell.unsupported", "scene message listing is not supported"));
    }
    virtual scene::SceneModerationOutcome moderate_scene_message(
        const CellModerateSceneMessageRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "scene message moderation is not supported")};
    }
    virtual scene::SceneRetentionOutcome set_scene_retention(
        const CellSetSceneRetentionRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "scene retention policy is not supported")};
    }
    virtual Result<scene::SceneRetentionPolicyView> get_scene_retention(
        const CellSceneReadRequest&) {
        return unexpected(
            err("cell.unsupported", "scene retention policy read is not supported"));
    }
    virtual Result<scene::SceneModerationPage> list_scene_message_moderation(
        const CellSceneModerationReadRequest&) {
        return unexpected(
            err("cell.unsupported", "scene moderation history is not supported"));
    }
    // Optional F3 scoped-memory port (appended after the F2 surface).
    virtual CellMemoryPutOutcome put_memory_revision(const CellMemoryPutRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "memory writes are not supported")};
    }
    virtual CellMemoryReviewOutcome review_memory(const CellMemoryReviewRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "memory reviews are not supported")};
    }
    virtual Result<memory::MemoryRecordView> get_memory(const CellMemoryGetRequest&) {
        return unexpected(err("cell.unsupported", "memory reads are not supported"));
    }
    virtual Result<memory::MemoryListPage> list_memories(
        const memory::MemoryListRequest&) {
        return unexpected(err("cell.unsupported", "memory listing is not supported"));
    }
    virtual Result<memory::MemoryRecallResult> recall_memory(
        const memory::MemoryRecallRequest&) {
        return unexpected(err("cell.unsupported", "memory recall is not supported"));
    }
    virtual Result<memory::MemoryExplainResult> explain_memory(
        const memory::MemoryRecallRequest&) {
        return unexpected(err("cell.unsupported", "memory explain is not supported"));
    }
    virtual Result<memory::MemoryContextView> pin_memory_context(
        const memory::MemoryContextPinRequest&) {
        return unexpected(err("cell.unsupported", "memory contexts are not supported"));
    }
    virtual Result<memory::MemoryContextView> get_memory_context(
        const memory::GetMemoryContextRequest&) {
        return unexpected(err("cell.unsupported", "memory contexts are not supported"));
    }
    virtual CellMemoryShareOutcome issue_memory_share(const CellIssueMemoryShareRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "memory shares are not supported")};
    }
    virtual CellMemoryShareOutcome revoke_memory_share(const CellRevokeMemoryShareRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "memory shares are not supported")};
    }
    virtual Result<memory::MemoryShareGrant> get_memory_share(
        const memory::MemoryShareGetRequest&) {
        return unexpected(err("cell.unsupported", "memory shares are not supported"));
    }
    virtual Result<memory::MemorySharePage> list_memory_shares(
        const memory::MemoryShareListRequest&) {
        return unexpected(err("cell.unsupported", "memory shares are not supported"));
    }
    virtual CellMemoryRetentionOutcome set_memory_retention(
        const CellMemoryRetentionRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "memory retention policy writes are not supported")};
    }
    virtual Result<memory::MemoryRetentionPolicyView> get_memory_retention(
        const memory::MemoryScope&) {
        return unexpected(
            err("cell.unsupported", "memory retention policy reads are not supported"));
    }
    virtual CellMemoryForgetOutcome forget_memory(const CellMemoryForgetRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "memory forget is not supported")};
    }
    virtual Result<memory::MemoryForgetView> get_memory_forget(const memory::MemoryScope&,
                                                                oly::MemoryId) {
        return unexpected(
            err("cell.unsupported", "memory forget evidence reads are not supported"));
    }
    // Optional F4 tenant budget port (appended after the F3 surface). Every method is
    // optional so existing adapters keep compiling; unsupported implementations fail
    // closed with budget.unsupported instead of pretending the ledger is unlimited.
    virtual CellBudgetPeriodOpenOutcome open_budget_period(const CellBudgetOpenPeriodRequest&) {
        return cell::NotCommitted{err("budget.unsupported", "budget periods are not supported")};
    }
    virtual CellBudgetPeriodStateOutcome begin_close_budget_period(
        const CellBudgetBeginClosePeriodRequest&) {
        return cell::NotCommitted{
            err("budget.unsupported", "budget period close is not supported")};
    }
    virtual CellBudgetPeriodStateOutcome close_budget_period(
        const CellBudgetClosePeriodRequest&) {
        return cell::NotCommitted{
            err("budget.unsupported", "budget period close is not supported")};
    }
    virtual CellBudgetGrantOutcome grant_budget(const CellBudgetGrantRequest&) {
        return cell::NotCommitted{err("budget.unsupported", "budget grants are not supported")};
    }
    virtual CellBudgetGrantOutcome downgrade_budget(const CellBudgetDowngradeRequest&) {
        return cell::NotCommitted{
            err("budget.unsupported", "budget downgrades are not supported")};
    }
    virtual CellBudgetAllocationOutcome allocate_budget(const CellBudgetAllocateRequest&) {
        return cell::NotCommitted{
            err("budget.unsupported", "budget allocation is not supported")};
    }
    virtual CellBudgetAllocationOutcome reclaim_budget(const CellBudgetReclaimRequest&) {
        return cell::NotCommitted{err("budget.unsupported", "budget reclaim is not supported")};
    }
    virtual CellBudgetReservationOutcome reserve_budget(const CellBudgetReserveRequest&) {
        return cell::NotCommitted{err("budget.unsupported", "budget reserve is not supported")};
    }
    virtual CellBudgetReservationOutcome settle_budget(const CellBudgetSettleRequest&) {
        return cell::NotCommitted{err("budget.unsupported", "budget settle is not supported")};
    }
    virtual CellBudgetReservationOutcome release_budget(const CellBudgetReleaseRequest&) {
        return cell::NotCommitted{err("budget.unsupported", "budget release is not supported")};
    }
    virtual CellBudgetReservationOutcome expire_budget_reservation(
        const CellBudgetExpireRequest&) {
        return cell::NotCommitted{err("budget.unsupported", "budget expiry is not supported")};
    }
    virtual CellBudgetRoleOutcome publish_budget_role(const CellBudgetPublishRoleRequest&) {
        return cell::NotCommitted{err("budget.unsupported", "budget roles are not supported")};
    }
    virtual CellBudgetGrantIssueOutcome issue_budget_grant(
        const CellBudgetIssueGrantRequest&) {
        return cell::NotCommitted{
            err("budget.unsupported", "budget grant issuance is not supported")};
    }
    virtual CellBudgetGrantRevokeOutcome revoke_budget_grant(
        const CellBudgetRevokeGrantRequest&) {
        return cell::NotCommitted{
            err("budget.unsupported", "budget grant revocation is not supported")};
    }
    virtual CellBudgetOwnerOutcome add_budget_owner(const CellBudgetAddOwnerRequest&) {
        return cell::NotCommitted{err("budget.unsupported", "budget owners are not supported")};
    }
    virtual CellBudgetOwnerOutcome remove_budget_owner(const CellBudgetRemoveOwnerRequest&) {
        return cell::NotCommitted{err("budget.unsupported", "budget owners are not supported")};
    }
    virtual Result<budget::BudgetPeriodView> get_budget_period(
        const CellBudgetGetPeriodRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    virtual Result<budget::BudgetPeriodPage> list_budget_periods(
        const CellBudgetListPeriodsRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    virtual Result<budget::BudgetNodeView> get_budget_node(
        const CellBudgetGetNodeRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    virtual Result<budget::BudgetNodePage> list_budget_nodes(
        const CellBudgetListNodesRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    virtual Result<budget::BudgetEntryPage> list_budget_entries(
        const CellBudgetListEntriesRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    virtual Result<budget::BudgetUsageView> budget_usage(const CellBudgetUsageRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    virtual Result<budget::BudgetRolePage> list_budget_roles(
        const CellBudgetListRolesRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    virtual Result<budget::BudgetGrantPage> list_budget_grants(
        const CellBudgetListGrantsRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    virtual Result<budget::BudgetOwnerPage> list_budget_owners(
        const CellBudgetListOwnersRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    virtual Result<budget::BudgetEffectivePermissions> budget_effective_permissions(
        const CellBudgetPermissionsRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    // F4 boundary increment (appended after the original budget surface): escrow
    // transfer between disjoint non-root subtrees, reservation audit listing and period
    // reconciliation report. Optional defaults keep existing adapters compiling and
    // fail closed with budget.unsupported.
    virtual CellBudgetTransferOutcome transfer_budget(const CellBudgetTransferRequest&) {
        return cell::NotCommitted{
            err("budget.unsupported", "budget transfer is not supported")};
    }
    virtual Result<budget::BudgetReservationPage> list_budget_reservations(
        const CellBudgetListReservationsRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    virtual Result<budget::BudgetPeriodReport> budget_period_report(
        const CellBudgetPeriodReportRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    virtual Result<budget::BudgetReservationPage> list_due_budget_reservations(
        const CellBudgetListDueReservationsRequest&) {
        return unexpected(err("budget.unsupported", "budget reads are not supported"));
    }
    // Optional F5 persistent timeline/lineage port (appended after the F4 surface). Every
    // method is optional so existing adapters keep their vtable slots and compile; an
    // unsupported implementation fails closed with cell.unsupported instead of pretending
    // the session graph is empty.
    virtual CellTimelineNodeOutcome register_timeline_root(
        const CellTimelineRegisterRootRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "timeline root registration is not supported")};
    }
    virtual CellTimelineNodeOutcome advance_timeline(const CellTimelineAdvanceRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "timeline advancement is not supported")};
    }
    virtual CellTimelineNodeOutcome fork_timeline(const CellTimelineForkRequest&) {
        return cell::NotCommitted{err("cell.unsupported", "timeline forks are not supported")};
    }
    virtual CellTimelineDiscardOutcome discard_timeline(const CellTimelineDiscardRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "timeline discards are not supported")};
    }
    virtual CellTimelineNodeOutcome rollback_timeline(const CellTimelineRollbackRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "timeline rollbacks are not supported")};
    }
    virtual CellTimelineCutpointOutcome create_timeline_cutpoint(
        const CellTimelineCutpointCreateRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "timeline cutpoints are not supported")};
    }
    virtual CellTimelineCutpointOutcome pin_timeline_cutpoint(
        const CellTimelineCutpointPinRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "timeline cutpoint pins are not supported")};
    }
    virtual CellTimelineCutpointOutcome release_timeline_cutpoint(
        const CellTimelineCutpointReleaseRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "timeline cutpoint releases are not supported")};
    }
    virtual CellTimelineReapOutcome reap_timeline_cutpoints(
        const CellTimelineCutpointReapRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "timeline cutpoint reaping is not supported")};
    }
    virtual Result<timeline::TimelineNode> get_timeline_node(
        const CellTimelineNodeReadRequest&) {
        return unexpected(err("cell.unsupported", "timeline node reads are not supported"));
    }
    virtual Result<timeline::TimelineNodePage> list_timeline_nodes(
        const CellTimelineNodeListRequest&) {
        return unexpected(err("cell.unsupported", "timeline node listing is not supported"));
    }
    virtual Result<timeline::TimelineChain> get_timeline_chain(
        const CellTimelineChainReadRequest&) {
        return unexpected(err("cell.unsupported", "timeline chain reads are not supported"));
    }
    virtual Result<timeline::TimelineCutpoint> get_timeline_cutpoint(
        const CellTimelineCutpointReadRequest&) {
        return unexpected(err("cell.unsupported", "timeline cutpoint reads are not supported"));
    }
    virtual Result<timeline::TimelineCutpointPage> list_timeline_cutpoints(
        const CellTimelineCutpointListRequest&) {
        return unexpected(
            err("cell.unsupported", "timeline cutpoint listing is not supported"));
    }
    // Persistent director control plane. Optional so existing adapters keep compiling;
    // unsupported implementations fail closed instead of pretending the director is
    // running or accepting a no-op command.
    virtual CellDirectorStateOutcome pause_director(const CellDirectorPauseRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "director pause is not supported")};
    }
    virtual CellDirectorStateOutcome resume_director(const CellDirectorResumeRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "director resume is not supported")};
    }
    virtual CellDirectorStateOutcome step_director(const CellDirectorStepRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "director step is not supported")};
    }
    virtual CellDirectorStateOutcome set_director_rate(const CellDirectorRateRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "director rate control is not supported")};
    }
    virtual CellDirectorInjectionOutcome inject_director(
        const CellDirectorInjectRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "director injection is not supported")};
    }
    virtual CellDirectorRecallOutcome recall_director(const CellDirectorRecallRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "director recall is not supported")};
    }
    virtual Result<director::DirectorState> get_director_state(
        const CellDirectorStateReadRequest&) {
        return unexpected(
            err("cell.unsupported", "director state reads are not supported"));
    }
    virtual Result<director::DirectorInjectionPage> list_director_injections(
        const CellDirectorInjectionsRequest&) {
        return unexpected(
            err("cell.unsupported", "director injection listing is not supported"));
    }
    virtual Result<director::DirectorRecallPage> list_director_recalls(
        const CellDirectorRecallsRequest&) {
        return unexpected(
            err("cell.unsupported", "director recall listing is not supported"));
    }
    // F5++ runtime turn ledger. Optional so existing adapters keep compiling; unsupported
    // implementations fail closed instead of pretending the ledger is empty or ticking.
    virtual CellDirectorTurnOutcome tick_director(const CellDirectorTickRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "director tick is not supported")};
    }
    virtual Result<director::DirectorTurn> get_director_turn(
        const CellDirectorTurnReadRequest&) {
        return unexpected(
            err("cell.unsupported", "director turn reads are not supported"));
    }
    virtual Result<director::DirectorTurnPage> list_director_turns(
        const CellDirectorTurnsRequest&) {
        return unexpected(
            err("cell.unsupported", "director turn listing is not supported"));
    }
    // F5+++ consumption cursor. Optional so existing adapters keep compiling; unsupported
    // implementations fail closed instead of pretending nothing is pending or that an
    // ack was recorded.
    virtual CellDirectorAckOutcome ack_director_cursor(const CellDirectorAckRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "director cursor ack is not supported")};
    }
    virtual Result<director::DirectorCursor> get_director_cursor(
        const CellDirectorCursorReadRequest&) {
        return unexpected(
            err("cell.unsupported", "director cursor reads are not supported"));
    }
    virtual Result<director::DirectorPending> list_director_pending(
        const CellDirectorPendingRequest&) {
        return unexpected(
            err("cell.unsupported", "director pending reads are not supported"));
    }
    // F5++++++ autonomy executor run checkpoint. Optional so existing adapters keep
    // compiling; unsupported implementations fail closed instead of reporting idle.
    virtual Result<director::DirectorAutonomyRun> get_director_autonomy_run(
        const CellDirectorAutonomyReadRequest&) {
        return unexpected(
            err("cell.unsupported", "director autonomy run reads are not supported"));
    }
    virtual Result<director::DirectorAutonomyRun> retry_director_autonomy_run(
        const CellDirectorAutonomyRetryRequest&) {
        return unexpected(
            err("cell.unsupported", "director autonomy run retry is not supported"));
    }
    virtual CellDirectorInjectionRecallOutcome recall_director_injection(
        const CellDirectorRecallInjectionRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "director injection recall is not supported")};
    }
    // F5++++ injection -> memory translation. Optional so existing adapters keep
    // compiling; unsupported implementations fail closed instead of reporting an
    // empty batch or an applied reconciliation.
    virtual Result<CellDirectorMemoryApplyResult> apply_director_memory_translations(
        const CellDirectorMemoryApplyRequest&) {
        return unexpected(
            err("cell.unsupported", "director memory reconciliation is not supported"));
    }
    virtual Result<director::DirectorMemoryTranslationPage>
    list_director_memory_translations(const CellDirectorMemoryTranslationsRequest&) {
        return unexpected(err("cell.unsupported",
                              "director memory translation listing is not supported"));
    }
    // F5+++++ world-level batch director control. Optional so existing adapters keep
    // compiling; unsupported implementations fail closed instead of applying a no-op.
    virtual CellDirectorBatchOutcome batch_director(const CellDirectorBatchRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "director batch control is not supported")};
    }
    virtual Result<director::DirectorBatchView> get_director_batch(
        const CellDirectorBatchReadRequest&) {
        return unexpected(
            err("cell.unsupported", "director batch reads are not supported"));
    }
    virtual Result<director::DirectorBatchPage> list_director_batches(
        const CellDirectorBatchesRequest&) {
        return unexpected(
            err("cell.unsupported", "director batch listing is not supported"));
    }

    virtual CellEntitlementSubscriptionOutcome subscribe_entitlement(
        const CellEntitlementSubscribeRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "entitlement subscribe is not supported")};
    }
    virtual CellEntitlementSubscriptionOutcome upgrade_entitlement(
        const CellEntitlementUpgradeRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "entitlement upgrade is not supported")};
    }
    virtual CellEntitlementSubscriptionOutcome downgrade_entitlement(
        const CellEntitlementDowngradeRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "entitlement downgrade is not supported")};
    }
    virtual CellEntitlementSubscriptionOutcome cancel_entitlement(
        const CellEntitlementCancelRequest&) {
        return cell::NotCommitted{
            err("cell.unsupported", "entitlement cancel is not supported")};
    }
    virtual Result<CellEntitlementApplyResult> apply_entitlement_translations(
        const CellEntitlementApplyRequest&) {
        return unexpected(
            err("cell.unsupported", "entitlement translation apply is not supported"));
    }
    virtual Result<entitlement::EntitlementSubscription> get_entitlement_subscription(
        const CellEntitlementSubscriptionReadRequest&) {
        return unexpected(
            err("cell.unsupported", "entitlement subscription reads are not supported"));
    }
    virtual Result<entitlement::EntitlementSubscriptionPage> list_entitlement_subscriptions(
        const CellEntitlementSubscriptionsRequest&) {
        return unexpected(
            err("cell.unsupported", "entitlement subscription listing is not supported"));
    }
    virtual Result<entitlement::EntitlementTranslationPage>
    list_entitlement_subscription_translations(
        const CellEntitlementSubscriptionTranslationsRequest&) {
        return unexpected(
            err("cell.unsupported", "entitlement translation listing is not supported"));
    }
    virtual Result<entitlement::EntitlementTranslationPage> list_entitlement_translations(
        const CellEntitlementTranslationsRequest&) {
        return unexpected(
            err("cell.unsupported", "entitlement translation listing is not supported"));
    }
    virtual Result<entitlement::EntitlementRoleTranslationPage>
    list_entitlement_subscription_role_translations(
        const CellEntitlementSubscriptionRoleTranslationsRequest&) {
        return unexpected(
            err("cell.unsupported", "entitlement role translation listing is not supported"));
    }
    virtual Result<entitlement::EntitlementRoleTranslationPage> list_entitlement_role_translations(
        const CellEntitlementRoleTranslationsRequest&) {
        return unexpected(
            err("cell.unsupported", "entitlement role translation listing is not supported"));
    }
};

} // namespace oly::api
