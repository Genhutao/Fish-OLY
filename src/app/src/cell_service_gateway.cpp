#include "oly/app/cell_service_gateway.hpp"

#include <utility>

namespace oly::app {
namespace {

api::CellWorldCommandOutcome map_world_command(cell_svc::WorldCommandOutcome outcome) {
    if (auto* confirmed = std::get_if<cell_svc::WorldCommandResult>(&outcome)) {
        api::CellWorldCommandResult out;
        out.version = confirmed->version;
        out.receipt = confirmed->receipt;
        out.evidence = confirmed->evidence;
        out.replayed = confirmed->replayed;
        out.effect = confirmed->effect;
        return out;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

Error missing_command() {
    return err("cell.invalid_command",
               "command must be an explicit non-nil ULID; reuse the same request on retry");
}

} // namespace

CellServiceGateway::CellServiceGateway(std::shared_ptr<cell_svc::CellService> service)
    : service_(std::move(service)) {}

api::CellCreateOutcome CellServiceGateway::create_stream(const api::CellCreateRequest& request) {
    // Both parts must survive a lost response and a process restart. Allocating either
    // here changes the signed command key on retry and can create another stream.
    if (!request.stream || request.stream->is_nil()) {
        return cell::NotCommitted{err(
            "cell.invalid_genesis",
            "stream must be an explicit non-nil ULID; reuse the same stream and command on retry")};
    }
    if (request.command.is_nil()) {
        return cell::NotCommitted{err(
            "cell.invalid_genesis",
            "command must be an explicit non-nil ULID; reuse the same stream and command on retry")};
    }
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::CreateStreamRequest converted;
    converted.stream = cell::StreamKey{request.tenant, *request.stream};
    converted.creator = request.creator;
    converted.owner_cell = request.owner_cell;
    converted.owner_epoch = request.owner_epoch;
    converted.initial_acl = request.acl;
    converted.command = request.command;
    converted.current_state = request.current_state;
    converted.state_schema = request.state_schema;
    converted.genesis_kind = request.genesis_kind.empty() ? "world.created" : request.genesis_kind;
    converted.genesis_payload = request.genesis_payload;
    converted.canonical_input = request.genesis_payload;

    auto outcome = service_->create_stream(converted);
    if (auto* genesis = std::get_if<cell::StreamGenesis>(&outcome)) {
        api::CellCreated created;
        created.stream = genesis->stream;
        created.version = genesis->version;
        created.receipt = genesis->receipt;
        created.evidence = genesis->evidence;
        created.replayed = genesis->replayed;
        return created;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        return *rejected;
    }
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellAppendOutcome CellServiceGateway::append_message(const api::CellAppendRequest& request) {
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::AppendMessageRequest converted;
    converted.stream = request.stream;
    converted.sender = request.sender;
    converted.command = request.command;
    converted.required_permissions = request.required_permissions;
    converted.action = request.action.empty() ? cell_svc::message_send_action : request.action;
    converted.kind = request.kind.empty() ? cell_svc::default_message_kind : request.kind;
    converted.payload = request.payload;
    converted.canonical_input = request.canonical_input.empty() ? request.payload
                                                                : request.canonical_input;

    auto outcome = service_->append_message(converted);
    if (auto* appended = std::get_if<cell_svc::AppendResult>(&outcome)) {
        api::CellAppended out;
        out.receipt = appended->receipt;
        out.version = appended->version;
        out.evidence = appended->evidence;
        out.replayed = appended->replayed;
        out.attempts = appended->attempts;
        return out;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellAppendOutcome CellServiceGateway::change_member(const api::CellChangeMemberRequest& request) {
    if (request.command.is_nil()) {
        return cell::NotCommitted{err(
            "cell.invalid_command",
            "command must be an explicit non-nil ULID; reuse the same request on retry")};
    }
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::ChangeMemberRequest converted;
    converted.stream = request.stream;
    converted.actor = request.actor;
    converted.member = request.member;
    converted.permissions = request.permissions;
    converted.command = request.command;

    auto outcome = service_->change_member(converted);
    if (auto* appended = std::get_if<cell_svc::AppendResult>(&outcome)) {
        api::CellAppended out;
        out.receipt = appended->receipt;
        out.version = appended->version;
        out.evidence = appended->evidence;
        out.replayed = appended->replayed;
        out.attempts = appended->attempts;
        return out;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellModelTaskOutcome CellServiceGateway::submit_model_task(
    const api::CellModelTaskRequest& request) {
    if (request.command.is_nil()) {
        return cell::NotCommitted{err(
            "cell.invalid_command",
            "command must be an explicit non-nil ULID; reuse the same request on retry")};
    }
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::SubmitTextTaskRequest converted;
    converted.stream = request.stream;
    converted.principal = request.principal;
    converted.command = request.command;
    converted.prompt = request.prompt;
    converted.max_output_bytes = request.max_output_bytes;

    auto outcome = service_->submit_text_task(converted);
    if (auto* accepted = std::get_if<cell_svc::SubmitTaskResult>(&outcome)) {
        api::CellModelTaskAccepted out;
        out.receipt = accepted->receipt;
        out.evidence = accepted->evidence;
        out.replayed = accepted->replayed;
        out.task = accepted->task;
        return out;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellModelTaskCancelOutcome CellServiceGateway::cancel_model_task(
    const api::CellModelTaskCancelRequest& request) {
    if (request.command.is_nil()) {
        return cell::NotCommitted{err(
            "cell.invalid_cancel",
            "command must be an explicit non-nil ULID; reuse the same request on retry")};
    }
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::CancelTextTaskRequest converted;
    converted.stream = request.stream;
    converted.principal = request.principal;
    converted.command = request.command;

    auto outcome = service_->cancel_text_task(converted);
    if (auto* cancelled = std::get_if<cell_svc::CancelTextTaskResult>(&outcome)) {
        api::CellModelTaskCancelled out;
        out.receipt = cancelled->receipt;
        out.evidence = cancelled->evidence;
        out.replayed = cancelled->replayed;
        return out;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellCommandCancelOutcome CellServiceGateway::cancel_command(
    const api::CellCommandCancelRequest& request) {
    if (request.command.is_nil()) {
        return cell::NotCommitted{err(
            "cell.invalid_cancel",
            "command must be an explicit non-nil ULID; reuse the same request on retry")};
    }
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::CancelSubmittedCommandRequest converted;
    converted.stream = request.stream;
    converted.principal = request.principal;
    converted.action = request.action;
    converted.command = request.command;
    converted.actor = request.actor;

    auto outcome = service_->cancel_submitted_command(converted);
    if (auto* cancelled = std::get_if<cell_svc::CancelTextTaskResult>(&outcome)) {
        api::CellModelTaskCancelled out;
        out.receipt = cancelled->receipt;
        out.evidence = cancelled->evidence;
        out.replayed = cancelled->replayed;
        return out;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

Result<api::CellAuthority> CellServiceGateway::authority(const cell::StreamKey& stream,
                                                         oly::PrincipalId reader,
                                                         std::uint64_t required_permissions) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    auto read = service_->authority(stream, reader, required_permissions);
    if (!read) return unexpected(read.error());
    return api::CellAuthority{read->snapshot, read->evidence};
}

Result<cell::HistoryPage> CellServiceGateway::history(const cell::HistoryPageRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    return service_->get_history(request);
}

Result<cell::ReceiptLookup> CellServiceGateway::lookup(const cell::CommandIdentity& identity,
                                                       oly::PrincipalId reader) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    return service_->get_receipt(identity, reader);
}

api::CellCreateWorldOutcome CellServiceGateway::create_world(
    const api::CellCreateWorldRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::CreateWorldRequest converted;
    converted.key = request.key;
    converted.creator = request.creator;
    converted.owner_cell = request.owner_cell;
    converted.owner_epoch = request.owner_epoch;
    converted.canon = request.canon;
    converted.canon_schema = request.canon_schema;
    converted.lifecycle = request.lifecycle;
    converted.command = request.command;

    auto outcome = service_->create_world(converted);
    if (auto* created = std::get_if<cell_svc::WorldCreateResult>(&outcome)) {
        api::CellWorldCreated out;
        out.key = created->key;
        out.version = created->version;
        out.receipt = created->receipt;
        out.evidence = created->evidence;
        out.replayed = created->replayed;
        return out;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellWorldCommandOutcome CellServiceGateway::publish_world_role(
    const api::CellPublishWorldRoleRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::PublishWorldRoleRequest converted;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.role_name = request.role_name;
    converted.permissions = request.permissions;
    converted.max_delegation_depth = request.max_delegation_depth;
    return map_world_command(service_->publish_world_role(converted));
}

api::CellWorldCommandOutcome CellServiceGateway::issue_world_grant(
    const api::CellIssueWorldGrantRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::IssueWorldGrantRequest converted;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.principal = request.principal;
    converted.role_name = request.role_name;
    converted.role_revision = request.role_revision;
    converted.extra_permissions = request.extra_permissions;
    converted.expires_at = request.expires_at;
    return map_world_command(service_->issue_world_grant(converted));
}

api::CellWorldCommandOutcome CellServiceGateway::revoke_world_grant(
    const api::CellRevokeWorldGrantRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::RevokeWorldGrantRequest converted;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.grant = request.grant;
    return map_world_command(service_->revoke_world_grant(converted));
}

api::CellWorldCommandOutcome CellServiceGateway::add_world_owner(
    const api::CellAddWorldOwnerRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::AddWorldOwnerRequest converted;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.principal = request.principal;
    return map_world_command(service_->add_world_owner(converted));
}

api::CellWorldCommandOutcome CellServiceGateway::remove_world_owner(
    const api::CellRemoveWorldOwnerRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::RemoveWorldOwnerRequest converted;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.principal = request.principal;
    return map_world_command(service_->remove_world_owner(converted));
}

api::CellWorldCommandOutcome CellServiceGateway::set_world_lifecycle(
    const api::CellSetWorldLifecycleRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::SetWorldLifecycleRequest converted;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.lifecycle = request.lifecycle;
    return map_world_command(service_->set_world_lifecycle(converted));
}

Result<world::WorldView> CellServiceGateway::get_world(const api::CellWorldReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::WorldReadRequest converted;
    converted.world = request.world;
    converted.reader = request.reader;
    return service_->get_world(converted);
}

Result<std::vector<world::RoleView>> CellServiceGateway::list_world_roles(
    const api::CellWorldReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::WorldReadRequest converted;
    converted.world = request.world;
    converted.reader = request.reader;
    return service_->list_world_roles(converted);
}

Result<std::vector<world::GrantView>> CellServiceGateway::list_world_grants(
    const api::CellWorldReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::WorldReadRequest converted;
    converted.world = request.world;
    converted.reader = request.reader;
    return service_->list_world_grants(converted);
}

api::CellWorldCommandOutcome CellServiceGateway::create_scene(
    const api::CellCreateSceneRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::CreateSceneRequest converted;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.scene = request.scene;
    converted.title = request.title;
    converted.capacity = request.capacity;
    return map_world_command(service_->create_scene(converted));
}

api::CellWorldCommandOutcome CellServiceGateway::update_scene(
    const api::CellUpdateSceneRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::UpdateSceneRequest converted;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.scene = request.scene;
    converted.title = request.title;
    converted.capacity = request.capacity;
    converted.expected_revision = request.expected_revision;
    return map_world_command(service_->update_scene(converted));
}

api::CellWorldCommandOutcome CellServiceGateway::set_scene_lifecycle(
    const api::CellSetSceneLifecycleRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::SetSceneLifecycleRequest converted;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.scene = request.scene;
    converted.lifecycle = request.lifecycle;
    return map_world_command(service_->set_scene_lifecycle(converted));
}

api::CellWorldCommandOutcome CellServiceGateway::grant_scene_visitor(
    const api::CellGrantSceneVisitorRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::GrantSceneVisitorRequest converted;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.scene = request.scene;
    converted.principal = request.principal;
    converted.permissions = request.permissions;
    converted.expires_at = request.expires_at;
    return map_world_command(service_->grant_scene_visitor(converted));
}

api::CellWorldCommandOutcome CellServiceGateway::revoke_scene_visitor(
    const api::CellRevokeSceneVisitorRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::RevokeSceneVisitorRequest converted;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.scene = request.scene;
    converted.grant = request.grant;
    return map_world_command(service_->revoke_scene_visitor(converted));
}

scene::ScenePresenceOutcome CellServiceGateway::enter_scene(
    const api::CellEnterSceneRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::EnterSceneRequest converted;
    converted.key = request.key;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.owner_cell = request.owner_cell;
    converted.owner_epoch = request.owner_epoch;
    converted.ttl_ms = request.ttl_ms;
    return service_->enter_scene(converted);
}

scene::SceneLeaveOutcome CellServiceGateway::leave_scene(
    const api::CellLeaveSceneRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::LeaveSceneRequest converted;
    converted.key = request.key;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.owner_cell = request.owner_cell;
    converted.owner_epoch = request.owner_epoch;
    return service_->leave_scene(converted);
}

scene::ScenePresenceOutcome CellServiceGateway::heartbeat_scene(
    const api::CellHeartbeatSceneRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::HeartbeatSceneRequest converted;
    converted.key = request.key;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.owner_cell = request.owner_cell;
    converted.owner_epoch = request.owner_epoch;
    converted.expected_generation = request.expected_generation;
    converted.ttl_ms = request.ttl_ms;
    return service_->heartbeat_scene(converted);
}

scene::SceneMessageOutcome CellServiceGateway::send_scene_message(
    const api::CellSendSceneMessageRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};

    cell_svc::SendSceneMessageRequest converted;
    converted.key = request.key;
    converted.sender = request.sender;
    converted.command = request.command;
    converted.owner_cell = request.owner_cell;
    converted.owner_epoch = request.owner_epoch;
    converted.body = request.body;
    return service_->send_scene_message(converted);
}

Result<scene::SceneView> CellServiceGateway::get_scene(const api::CellSceneReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::SceneReadRequest converted;
    converted.key = request.key;
    converted.reader = request.reader;
    return service_->get_scene(converted);
}

Result<std::vector<scene::SceneView>> CellServiceGateway::list_scenes(
    const api::CellSceneListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::SceneListRequest converted;
    converted.world = request.world;
    converted.reader = request.reader;
    return service_->list_scenes(converted);
}

Result<std::vector<scene::SceneParticipantView>> CellServiceGateway::list_scene_participants(
    const api::CellSceneReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::SceneReadRequest converted;
    converted.key = request.key;
    converted.reader = request.reader;
    return service_->list_scene_participants(converted);
}

Result<std::vector<scene::ScenePresenceView>> CellServiceGateway::list_scene_presence(
    const api::CellSceneReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::SceneReadRequest converted;
    converted.key = request.key;
    converted.reader = request.reader;
    return service_->list_scene_presence(converted);
}

Result<std::vector<scene::SceneVisitorGrantView>> CellServiceGateway::list_scene_visitors(
    const api::CellSceneReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::SceneReadRequest converted;
    converted.key = request.key;
    converted.reader = request.reader;
    return service_->list_scene_visitors(converted);
}

Result<scene::SceneMessagePage> CellServiceGateway::list_scene_messages(
    const api::CellSceneMessageReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::SceneMessageReadRequest converted;
    converted.key = request.key;
    converted.reader = request.reader;
    converted.after_seq = request.after_seq;
    converted.limit = request.limit;
    converted.max_bytes = request.max_bytes;
    return service_->list_scene_messages(converted);
}

api::CellMemoryPutOutcome CellServiceGateway::put_memory_revision(
    const api::CellMemoryPutRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::PutMemoryRevisionRequest converted;
    converted.scope = request.scope;
    converted.memory = request.memory;
    converted.expected_revision = request.expected_revision;
    converted.input = request.input;
    converted.command = request.command;
    return service_->put_memory_revision(converted);
}

api::CellMemoryReviewOutcome CellServiceGateway::review_memory(
    const api::CellMemoryReviewRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::ReviewMemoryRequest converted;
    converted.scope = request.scope;
    converted.memory = request.memory;
    converted.expected_candidate_revision = request.expected_candidate_revision;
    converted.expected_overlay_revision = request.expected_overlay_revision;
    converted.op = request.op;
    converted.content = request.content;
    converted.importance = request.importance;
    converted.merge_target = request.merge_target;
    converted.command = request.command;
    return service_->review_memory(converted);
}

Result<memory::MemoryRecordView> CellServiceGateway::get_memory(
    const api::CellMemoryGetRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::GetMemoryRequest converted;
    converted.scope = request.scope;
    converted.memory = request.memory;
    return service_->get_memory(converted);
}

Result<memory::MemoryRecallResult> CellServiceGateway::recall_memory(
    const memory::MemoryRecallRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    return service_->recall_memory(request);
}

Result<memory::MemoryExplainResult> CellServiceGateway::explain_memory(
    const memory::MemoryRecallRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    return service_->explain_memory(request);
}

} // namespace oly::app
