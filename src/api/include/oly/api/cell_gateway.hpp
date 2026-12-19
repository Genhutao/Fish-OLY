// OLY · api: narrow, storage-agnostic cell gateway port.
// The HTTP/WS layer must never include libpq or reach a database directly. The application
// assembly implements this port over a CellService; methods are blocking and are only invoked
// from the bounded cell IO domain, never on a Beast reactor thread.
#pragma once

#include "oly/cell/contract.hpp"
#include "oly/cell/store.hpp"
#include "oly/memory/scoped_memory.hpp"
#include "oly/scene/store.hpp"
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
};

struct CellSceneMessageReadRequest {
    scene::SceneKey key;
    oly::PrincipalId reader;
    std::uint64_t after_seq{};
    std::uint32_t limit{64};
    std::uint32_t max_bytes{64 * 1024};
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
};
using CellMemoryPutOutcome = std::variant<memory::MemoryRevisionResult,
                                          cell::NotCommitted, cell::UnknownCommit>;
using CellMemoryReviewOutcome = std::variant<memory::MemoryReviewResult,
                                             cell::NotCommitted, cell::UnknownCommit>;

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
    virtual Result<std::vector<world::RoleView>> list_world_roles(const CellWorldReadRequest&) {
        return unexpected(err("cell.unsupported", "world role listing is not supported"));
    }
    virtual Result<std::vector<world::GrantView>> list_world_grants(const CellWorldReadRequest&) {
        return unexpected(err("cell.unsupported", "world grant listing is not supported"));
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
    virtual Result<std::vector<scene::SceneView>> list_scenes(const CellSceneListRequest&) {
        return unexpected(err("cell.unsupported", "scene listing is not supported"));
    }
    virtual Result<std::vector<scene::SceneParticipantView>> list_scene_participants(
        const CellSceneReadRequest&) {
        return unexpected(err("cell.unsupported", "scene participant listing is not supported"));
    }
    virtual Result<std::vector<scene::ScenePresenceView>> list_scene_presence(
        const CellSceneReadRequest&) {
        return unexpected(err("cell.unsupported", "scene presence listing is not supported"));
    }
    virtual Result<std::vector<scene::SceneVisitorGrantView>> list_scene_visitors(
        const CellSceneReadRequest&) {
        return unexpected(err("cell.unsupported", "scene visitor listing is not supported"));
    }
    virtual Result<scene::SceneMessagePage> list_scene_messages(
        const CellSceneMessageReadRequest&) {
        return unexpected(err("cell.unsupported", "scene message listing is not supported"));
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
    virtual Result<memory::MemoryRecallResult> recall_memory(
        const memory::MemoryRecallRequest&) {
        return unexpected(err("cell.unsupported", "memory recall is not supported"));
    }
    virtual Result<memory::MemoryExplainResult> explain_memory(
        const memory::MemoryRecallRequest&) {
        return unexpected(err("cell.unsupported", "memory explain is not supported"));
    }
};

} // namespace oly::api
