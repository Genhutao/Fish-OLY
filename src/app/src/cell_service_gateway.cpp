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

Result<world::WorldPage> CellServiceGateway::list_worlds(
    const api::CellWorldListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListWorldsRequest converted;
    converted.tenant = request.tenant;
    converted.reader = request.reader;
    converted.limit = request.limit;
    converted.after_world = request.after_world;
    converted.lifecycle = request.lifecycle;
    converted.created_by = request.created_by;
    return service_->list_worlds(converted);
}

Result<world::RolePage> CellServiceGateway::list_world_roles(
    const api::CellWorldRoleListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListWorldRolesRequest converted;
    converted.world = request.world;
    converted.reader = request.reader;
    converted.limit = request.limit;
    converted.after_role = request.after_role;
    converted.name_prefix = request.name_prefix;
    return service_->list_world_roles(converted);
}

Result<world::GrantPage> CellServiceGateway::list_world_grants(
    const api::CellWorldGrantListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListWorldGrantsRequest converted;
    converted.world = request.world;
    converted.reader = request.reader;
    converted.limit = request.limit;
    converted.after_grant = request.after_grant;
    converted.state = request.state;
    converted.principal = request.principal;
    converted.role_name = request.role_name;
    return service_->list_world_grants(converted);
}

Result<world::OwnerPage> CellServiceGateway::list_world_owners(
    const api::CellWorldOwnerListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListWorldOwnersRequest converted;
    converted.world = request.world;
    converted.reader = request.reader;
    converted.limit = request.limit;
    converted.after_principal = request.after_principal;
    return service_->list_world_owners(converted);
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

Result<scene::ScenePage> CellServiceGateway::list_scenes(
    const api::CellSceneListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::SceneListRequest converted;
    converted.world = request.world;
    converted.reader = request.reader;
    converted.limit = request.limit;
    converted.after_scene = request.after_scene;
    converted.lifecycle = request.lifecycle;
    converted.title_prefix = request.title_prefix;
    return service_->list_scenes(converted);
}

Result<scene::SceneParticipantPage> CellServiceGateway::list_scene_participants(
    const api::CellSceneParticipantListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::SceneParticipantListRequest converted;
    converted.key = request.key;
    converted.reader = request.reader;
    converted.limit = request.limit;
    converted.after_principal = request.after_principal;
    return service_->list_scene_participants(converted);
}

Result<scene::ScenePresencePage> CellServiceGateway::list_scene_presence(
    const api::CellScenePresenceListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ScenePresenceListRequest converted;
    converted.key = request.key;
    converted.reader = request.reader;
    converted.limit = request.limit;
    converted.after_principal = request.after_principal;
    return service_->list_scene_presence(converted);
}

Result<scene::SceneVisitorPage> CellServiceGateway::list_scene_visitors(
    const api::CellSceneVisitorListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::SceneVisitorListRequest converted;
    converted.key = request.key;
    converted.reader = request.reader;
    converted.limit = request.limit;
    converted.after_grant = request.after_grant;
    converted.state = request.state;
    converted.principal = request.principal;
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
    converted.include_hidden = request.include_hidden;
    return service_->list_scene_messages(converted);
}

scene::SceneModerationOutcome CellServiceGateway::moderate_scene_message(
    const api::CellModerateSceneMessageRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::ModerateSceneMessageRequest converted;
    converted.key = request.key;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.owner_cell = request.owner_cell;
    converted.owner_epoch = request.owner_epoch;
    converted.seq = request.seq;
    converted.action = request.action;
    converted.reason = request.reason;
    return service_->moderate_scene_message(converted);
}

scene::SceneRetentionOutcome CellServiceGateway::set_scene_retention(
    const api::CellSetSceneRetentionRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::SetSceneRetentionRequest converted;
    converted.key = request.key;
    converted.actor = request.actor;
    converted.command = request.command;
    converted.owner_cell = request.owner_cell;
    converted.owner_epoch = request.owner_epoch;
    converted.retention_ms = request.retention_ms;
    return service_->set_scene_retention(converted);
}

Result<scene::SceneRetentionPolicyView> CellServiceGateway::get_scene_retention(
    const api::CellSceneReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::SceneRetentionQuery converted;
    converted.key = request.key;
    converted.reader = request.reader;
    return service_->get_scene_retention(converted);
}

Result<scene::SceneModerationPage> CellServiceGateway::list_scene_message_moderation(
    const api::CellSceneModerationReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::SceneModerationQuery converted;
    converted.key = request.key;
    converted.reader = request.reader;
    converted.seq = request.seq;
    converted.after_revision = request.after_revision;
    converted.limit = request.limit;
    return service_->list_scene_message_moderation(converted);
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
    converted.requester = request.requester;
    converted.share_grant = request.share_grant;
    return service_->get_memory(converted);
}

Result<memory::MemoryListPage> CellServiceGateway::list_memories(
    const memory::MemoryListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    return service_->list_memories(request);
}

Result<memory::MemoryRecallResult> CellServiceGateway::recall_memory(
    const memory::MemoryRecallRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    return service_->recall_memory(request);
}

Result<memory::MemoryContextView> CellServiceGateway::pin_memory_context(
    const memory::MemoryContextPinRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    return service_->pin_memory_context(request);
}

Result<memory::MemoryContextView> CellServiceGateway::get_memory_context(
    const memory::GetMemoryContextRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    return service_->get_memory_context(request);
}

api::CellMemoryShareOutcome CellServiceGateway::issue_memory_share(
    const api::CellIssueMemoryShareRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::IssueMemoryShareRequest converted;
    converted.tenant = request.tenant;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.grantee = request.grantee;
    converted.persona = request.persona;
    converted.session = request.session;
    converted.permissions = request.permissions;
    converted.expires_at_ms = request.expires_at_ms;
    converted.command = request.command;
    return service_->issue_memory_share(converted);
}

api::CellMemoryShareOutcome CellServiceGateway::revoke_memory_share(
    const api::CellRevokeMemoryShareRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::RevokeMemoryShareRequest converted;
    converted.tenant = request.tenant;
    converted.world = request.world;
    converted.actor = request.actor;
    converted.grant = request.grant;
    converted.command = request.command;
    return service_->revoke_memory_share(converted);
}

Result<memory::MemoryShareGrant> CellServiceGateway::get_memory_share(
    const memory::MemoryShareGetRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    return service_->get_memory_share(request);
}

Result<memory::MemorySharePage> CellServiceGateway::list_memory_shares(
    const memory::MemoryShareListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    return service_->list_memory_shares(request);
}

Result<memory::MemoryExplainResult> CellServiceGateway::explain_memory(
    const memory::MemoryRecallRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    return service_->explain_memory(request);
}

api::CellMemoryRetentionOutcome CellServiceGateway::set_memory_retention(
    const api::CellMemoryRetentionRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::SetMemoryRetentionRequest converted;
    converted.scope = request.scope;
    converted.retention_ms = request.retention_ms;
    converted.command = request.command;
    return service_->set_memory_retention(converted);
}

Result<memory::MemoryRetentionPolicyView> CellServiceGateway::get_memory_retention(
    const memory::MemoryScope& scope) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::GetMemoryRetentionRequest converted;
    converted.scope = scope;
    return service_->get_memory_retention(converted);
}

api::CellMemoryForgetOutcome CellServiceGateway::forget_memory(
    const api::CellMemoryForgetRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::ForgetMemoryRequest converted;
    converted.scope = request.scope;
    converted.memory = request.memory;
    converted.reason = request.reason;
    converted.command = request.command;
    return service_->forget_memory(converted);
}

Result<memory::MemoryForgetView> CellServiceGateway::get_memory_forget(
    const memory::MemoryScope& scope, oly::MemoryId memory) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::GetMemoryForgetRequest converted;
    converted.scope = scope;
    converted.memory = memory;
    return service_->get_memory_forget(converted);
}

// ── F4 tenant budget ───────────────────────────────────────────────────────

api::CellBudgetPeriodOpenOutcome CellServiceGateway::open_budget_period(
    const api::CellBudgetOpenPeriodRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::OpenBudgetPeriodRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.starts_at_ms = request.starts_at_ms;
    converted.ends_at_ms = request.ends_at_ms;
    converted.carryover_policy = request.carryover_policy;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->open_budget_period(converted);
    if (auto* opened = std::get_if<budget::BudgetPeriodOpenResult>(&outcome)) return *opened;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetPeriodStateOutcome CellServiceGateway::begin_close_budget_period(
    const api::CellBudgetBeginClosePeriodRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::BeginCloseBudgetPeriodRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->begin_close_budget_period(converted);
    if (auto* changed = std::get_if<budget::BudgetPeriodStateResult>(&outcome)) return *changed;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetPeriodStateOutcome CellServiceGateway::close_budget_period(
    const api::CellBudgetClosePeriodRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::CloseBudgetPeriodRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->close_budget_period(converted);
    if (auto* changed = std::get_if<budget::BudgetPeriodStateResult>(&outcome)) return *changed;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetGrantOutcome CellServiceGateway::grant_budget(
    const api::CellBudgetGrantRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::GrantBudgetRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.amount = request.amount;
    converted.source_ref = request.source_ref;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->grant_budget(converted);
    if (auto* granted = std::get_if<budget::BudgetGrantResult>(&outcome)) return *granted;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetGrantOutcome CellServiceGateway::downgrade_budget(
    const api::CellBudgetDowngradeRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::DowngradeBudgetRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.amount = request.amount;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->downgrade_budget(converted);
    if (auto* downgraded = std::get_if<budget::BudgetGrantResult>(&outcome)) return *downgraded;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetAllocationOutcome CellServiceGateway::allocate_budget(
    const api::CellBudgetAllocateRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::AllocateBudgetRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.parent_node = request.parent_node;
    converted.child = request.child;
    converted.amount = request.amount;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->allocate_budget(converted);
    if (auto* allocated = std::get_if<budget::BudgetAllocationResult>(&outcome)) {
        return *allocated;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetAllocationOutcome CellServiceGateway::reclaim_budget(
    const api::CellBudgetReclaimRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::ReclaimBudgetRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.node = request.node;
    converted.amount = request.amount;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->reclaim_budget(converted);
    if (auto* reclaimed = std::get_if<budget::BudgetAllocationResult>(&outcome)) {
        return *reclaimed;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetTransferOutcome CellServiceGateway::transfer_budget(
    const api::CellBudgetTransferRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::TransferBudgetRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.source_node = request.source_node;
    converted.target_node = request.target_node;
    converted.amount = request.amount;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->transfer_budget(converted);
    if (auto* transferred = std::get_if<budget::BudgetTransferResult>(&outcome)) {
        return *transferred;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetReservationOutcome CellServiceGateway::reserve_budget(
    const api::CellBudgetReserveRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::ReserveBudgetRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.node = request.node;
    converted.amount = request.amount;
    converted.expires_at_ms = request.expires_at_ms;
    converted.expiry_policy = request.expiry_policy;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->reserve_budget(converted);
    if (auto* reserved = std::get_if<budget::BudgetReservationResult>(&outcome)) {
        return *reserved;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetReservationOutcome CellServiceGateway::settle_budget(
    const api::CellBudgetSettleRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::SettleBudgetRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.reservation = request.reservation;
    converted.actual_amount = request.actual_amount;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->settle_budget(converted);
    if (auto* settled = std::get_if<budget::BudgetReservationResult>(&outcome)) {
        return *settled;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetReservationOutcome CellServiceGateway::release_budget(
    const api::CellBudgetReleaseRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::ReleaseBudgetRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.reservation = request.reservation;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->release_budget(converted);
    if (auto* released = std::get_if<budget::BudgetReservationResult>(&outcome)) {
        return *released;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetReservationOutcome CellServiceGateway::expire_budget_reservation(
    const api::CellBudgetExpireRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::ExpireBudgetReservationRequest converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.period_no = request.period_no;
    converted.reservation = request.reservation;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->expire_budget_reservation(converted);
    if (auto* expired = std::get_if<budget::BudgetReservationResult>(&outcome)) {
        return *expired;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetRoleOutcome CellServiceGateway::publish_budget_role(
    const api::CellBudgetPublishRoleRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::PublishBudgetRoleRequest converted;
    converted.tenant = request.tenant;
    converted.role_name = request.role_name;
    converted.permissions = request.permissions;
    converted.max_delegation_depth = request.max_delegation_depth;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->publish_budget_role(converted);
    if (auto* published = std::get_if<budget::BudgetRoleResult>(&outcome)) return *published;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetGrantIssueOutcome CellServiceGateway::issue_budget_grant(
    const api::CellBudgetIssueGrantRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::IssueBudgetGrantRequest converted;
    converted.tenant = request.tenant;
    converted.principal = request.principal;
    converted.role_name = request.role_name;
    converted.role_revision = request.role_revision;
    converted.extra_permissions = request.extra_permissions;
    converted.parent_grant = request.parent_grant;
    converted.expires_at_ms = request.expires_at_ms;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->issue_budget_grant(converted);
    if (auto* issued = std::get_if<budget::BudgetGrantIssueResult>(&outcome)) return *issued;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetGrantRevokeOutcome CellServiceGateway::revoke_budget_grant(
    const api::CellBudgetRevokeGrantRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::RevokeBudgetGrantRequest converted;
    converted.tenant = request.tenant;
    converted.grant = request.grant;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->revoke_budget_grant(converted);
    if (auto* revoked = std::get_if<budget::BudgetGrantRevokeResult>(&outcome)) return *revoked;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetOwnerOutcome CellServiceGateway::add_budget_owner(
    const api::CellBudgetAddOwnerRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::AddBudgetOwnerRequest converted;
    converted.tenant = request.tenant;
    converted.principal = request.principal;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->add_budget_owner(converted);
    if (auto* added = std::get_if<budget::BudgetOwnerResult>(&outcome)) return *added;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellBudgetOwnerOutcome CellServiceGateway::remove_budget_owner(
    const api::CellBudgetRemoveOwnerRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::RemoveBudgetOwnerRequest converted;
    converted.tenant = request.tenant;
    converted.principal = request.principal;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->remove_budget_owner(converted);
    if (auto* removed = std::get_if<budget::BudgetOwnerResult>(&outcome)) return *removed;
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

Result<budget::BudgetPeriodView> CellServiceGateway::get_budget_period(
    const api::CellBudgetGetPeriodRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::GetBudgetPeriodQuery query;
    query.tenant = request.tenant;
    query.unit = request.unit;
    query.period_no = request.period_no;
    query.reader = request.reader;
    return service_->get_budget_period(query);
}

Result<budget::BudgetPeriodPage> CellServiceGateway::list_budget_periods(
    const api::CellBudgetListPeriodsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListBudgetPeriodsQuery query;
    query.tenant = request.tenant;
    query.unit = request.unit;
    query.limit = request.limit;
    query.after_period_no = request.after_period_no;
    query.reader = request.reader;
    return service_->list_budget_periods(query);
}

Result<budget::BudgetNodeView> CellServiceGateway::get_budget_node(
    const api::CellBudgetGetNodeRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::GetBudgetNodeQuery query;
    query.tenant = request.tenant;
    query.unit = request.unit;
    query.period_no = request.period_no;
    query.node = request.node;
    query.reader = request.reader;
    return service_->get_budget_node(query);
}

Result<budget::BudgetNodePage> CellServiceGateway::list_budget_nodes(
    const api::CellBudgetListNodesRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListBudgetNodesQuery query;
    query.tenant = request.tenant;
    query.unit = request.unit;
    query.period_no = request.period_no;
    query.kind = request.kind;
    query.parent_node = request.parent_node;
    query.limit = request.limit;
    query.after_node = request.after_node;
    query.reader = request.reader;
    return service_->list_budget_nodes(query);
}

Result<budget::BudgetEntryPage> CellServiceGateway::list_budget_entries(
    const api::CellBudgetListEntriesRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListBudgetEntriesQuery query;
    query.tenant = request.tenant;
    query.unit = request.unit;
    query.period_no = request.period_no;
    query.node = request.node;
    query.limit = request.limit;
    query.after_at_ms = request.after_at_ms;
    query.after_entry = request.after_entry;
    query.reader = request.reader;
    return service_->list_budget_entries(query);
}

Result<budget::BudgetReservationPage> CellServiceGateway::list_budget_reservations(
    const api::CellBudgetListReservationsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListBudgetReservationsQuery query;
    query.tenant = request.tenant;
    query.unit = request.unit;
    query.period_no = request.period_no;
    query.state = request.state;
    query.node = request.node;
    query.limit = request.limit;
    query.after_reservation = request.after_reservation;
    query.reader = request.reader;
    return service_->list_budget_reservations(query);
}

Result<budget::BudgetReservationPage> CellServiceGateway::list_due_budget_reservations(
    const api::CellBudgetListDueReservationsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListDueBudgetReservationsQuery query;
    query.tenant = request.tenant;
    query.unit = request.unit;
    query.limit = request.limit;
    query.reader = request.reader;
    return service_->list_due_budget_reservations(query);
}

Result<budget::BudgetUsageView> CellServiceGateway::budget_usage(
    const api::CellBudgetUsageRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::BudgetUsageQuery query;
    query.tenant = request.tenant;
    query.unit = request.unit;
    query.period_no = request.period_no;
    query.node = request.node;
    query.kind = request.kind;
    query.reader = request.reader;
    return service_->budget_usage(query);
}

Result<budget::BudgetPeriodReport> CellServiceGateway::budget_period_report(
    const api::CellBudgetPeriodReportRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::BudgetPeriodReportQuery query;
    query.tenant = request.tenant;
    query.unit = request.unit;
    query.period_no = request.period_no;
    query.reader = request.reader;
    return service_->budget_period_report(query);
}

Result<budget::BudgetRolePage> CellServiceGateway::list_budget_roles(
    const api::CellBudgetListRolesRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListBudgetRolesQuery query;
    query.tenant = request.tenant;
    query.limit = request.limit;
    query.after_role_name = request.after_role_name;
    query.after_revision = request.after_revision;
    query.reader = request.reader;
    return service_->list_budget_roles(query);
}

Result<budget::BudgetGrantPage> CellServiceGateway::list_budget_grants(
    const api::CellBudgetListGrantsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListBudgetGrantsQuery query;
    query.tenant = request.tenant;
    query.principal = request.principal;
    query.limit = request.limit;
    query.after_grant = request.after_grant;
    query.reader = request.reader;
    return service_->list_budget_grants(query);
}

Result<budget::BudgetOwnerPage> CellServiceGateway::list_budget_owners(
    const api::CellBudgetListOwnersRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ListBudgetOwnersQuery query;
    query.tenant = request.tenant;
    query.limit = request.limit;
    query.after_principal = request.after_principal;
    query.reader = request.reader;
    return service_->list_budget_owners(query);
}

Result<budget::BudgetEffectivePermissions> CellServiceGateway::budget_effective_permissions(
    const api::CellBudgetPermissionsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::BudgetEffectivePermissionsQuery query;
    query.tenant = request.tenant;
    query.principal = request.principal;
    query.at_ms = request.at_ms;
    query.reader = request.reader;
    return service_->budget_effective_permissions(query);
}

// ── F5 persistent timeline / lineage ───────────────────────────────────────

api::CellTimelineNodeOutcome CellServiceGateway::register_timeline_root(
    const api::CellTimelineRegisterRootRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::RegisterTimelineRootCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.canon = request.canon;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->register_timeline_root(converted);
}

api::CellTimelineNodeOutcome CellServiceGateway::advance_timeline(
    const api::CellTimelineAdvanceRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::AdvanceTimelineCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.committed_seq = request.committed_seq;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->advance_timeline(converted);
}

api::CellTimelineNodeOutcome CellServiceGateway::fork_timeline(
    const api::CellTimelineForkRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::ForkTimelineCommand converted;
    converted.scope = request.scope;
    converted.parent = request.parent;
    converted.fork_offset = request.fork_offset;
    converted.new_session = request.new_session;
    converted.canon = request.canon;
    converted.sandbox = request.sandbox;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->fork_timeline(converted);
}

api::CellTimelineDiscardOutcome CellServiceGateway::discard_timeline(
    const api::CellTimelineDiscardRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::DiscardTimelineCommand converted;
    converted.scope = request.scope;
    converted.branch = request.branch;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->discard_timeline(converted);
}

api::CellTimelineNodeOutcome CellServiceGateway::rollback_timeline(
    const api::CellTimelineRollbackRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::RollbackTimelineCommand converted;
    converted.scope = request.scope;
    converted.source = request.source;
    converted.to_seq = request.to_seq;
    converted.new_session = request.new_session;
    converted.canon = request.canon;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->rollback_timeline(converted);
}

api::CellTimelineCutpointOutcome CellServiceGateway::create_timeline_cutpoint(
    const api::CellTimelineCutpointCreateRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::CreateTimelineCutpointCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.cut_seq = request.cut_seq;
    converted.canon = request.canon;
    converted.schema_version = request.schema_version;
    converted.reason = request.reason;
    converted.retention_ms = request.retention_ms;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->create_timeline_cutpoint(converted);
    if (auto* result = std::get_if<timeline::TimelineCutpointResult>(&outcome)) {
        api::CellTimelineCutpointCommandResult out;
        out.result = *result;
        // Creating a cutpoint also appends its first retention pin under the same command.
        out.pin = cell_svc::timeline_pin_id(converted.scope, converted.actor,
                                            timeline::timeline_action_checkpoint,
                                            converted.command);
        return out;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellTimelineCutpointOutcome CellServiceGateway::pin_timeline_cutpoint(
    const api::CellTimelineCutpointPinRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::PinTimelineCutpointCommand converted;
    converted.scope = request.scope;
    converted.cut = request.cut;
    converted.reason = request.reason;
    converted.retention_ms = request.retention_ms;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->pin_timeline_cutpoint(converted);
    if (auto* result = std::get_if<timeline::TimelineCutpointResult>(&outcome)) {
        api::CellTimelineCutpointCommandResult out;
        out.result = *result;
        out.pin = cell_svc::timeline_pin_id(converted.scope, converted.actor,
                                            timeline::timeline_action_pin,
                                            converted.command);
        return out;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellTimelineCutpointOutcome CellServiceGateway::release_timeline_cutpoint(
    const api::CellTimelineCutpointReleaseRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::ReleaseTimelineCutpointCommand converted;
    converted.scope = request.scope;
    converted.cut = request.cut;
    converted.pin = request.pin;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->release_timeline_cutpoint(converted);
    if (auto* result = std::get_if<timeline::TimelineCutpointResult>(&outcome)) {
        api::CellTimelineCutpointCommandResult out;
        out.result = *result;
        out.pin = converted.pin;
        return out;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

api::CellTimelineReapOutcome CellServiceGateway::reap_timeline_cutpoints(
    const api::CellTimelineCutpointReapRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::ReapTimelineCutpointsCommand converted;
    converted.scope = request.scope;
    converted.limit = request.limit;
    converted.actor = request.actor;
    converted.command = request.command;
    auto outcome = service_->reap_timeline_cutpoints(converted);
    if (auto* result = std::get_if<timeline::ReapTimelineCutpointsResult>(&outcome)) {
        return *result;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

Result<timeline::TimelineNode> CellServiceGateway::get_timeline_node(
    const api::CellTimelineNodeReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::TimelineGetNodeQuery query;
    query.scope = request.scope;
    query.session = request.session;
    query.reader = request.reader;
    return service_->get_timeline_node(query);
}

Result<timeline::TimelineNodePage> CellServiceGateway::list_timeline_nodes(
    const api::CellTimelineNodeListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::TimelineListNodesQuery query;
    query.scope = request.scope;
    query.parent = request.parent;
    query.state = request.state;
    query.limit = request.limit;
    query.after_session = request.after_session;
    query.reader = request.reader;
    return service_->list_timeline_nodes(query);
}

Result<timeline::TimelineChain> CellServiceGateway::get_timeline_chain(
    const api::CellTimelineChainReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::TimelineChainQuery query;
    query.scope = request.scope;
    query.viewer = request.viewer;
    query.reader = request.reader;
    return service_->get_timeline_chain(query);
}

Result<timeline::TimelineCutpoint> CellServiceGateway::get_timeline_cutpoint(
    const api::CellTimelineCutpointReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::TimelineGetCutpointQuery query;
    query.scope = request.scope;
    query.cut = request.cut;
    query.reader = request.reader;
    return service_->get_timeline_cutpoint(query);
}

Result<timeline::TimelineCutpointPage> CellServiceGateway::list_timeline_cutpoints(
    const api::CellTimelineCutpointListRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::TimelineListCutpointsQuery query;
    query.scope = request.scope;
    query.session = request.session;
    query.include_expired = request.include_expired;
    query.limit = request.limit;
    query.after_cut = request.after_cut;
    query.reader = request.reader;
    return service_->list_timeline_cutpoints(query);
}

// ── Persistent director control plane ──────────────────────────────────────

api::CellDirectorStateOutcome CellServiceGateway::pause_director(
    const api::CellDirectorPauseRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::PauseDirectorCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.mode = request.mode;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->pause_director(converted);
}

api::CellDirectorStateOutcome CellServiceGateway::resume_director(
    const api::CellDirectorResumeRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::ResumeDirectorCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->resume_director(converted);
}

api::CellDirectorStateOutcome CellServiceGateway::step_director(
    const api::CellDirectorStepRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::StepDirectorCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.count = request.count;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->step_director(converted);
}

api::CellDirectorStateOutcome CellServiceGateway::set_director_rate(
    const api::CellDirectorRateRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::SetDirectorRateCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.rate_q16 = request.rate_q16;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->set_director_rate(converted);
}

api::CellDirectorInjectionOutcome CellServiceGateway::inject_director(
    const api::CellDirectorInjectRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::InjectDirectorCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.kind = request.kind;
    converted.text = request.text;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->inject_director(converted);
}

api::CellDirectorRecallOutcome CellServiceGateway::recall_director(
    const api::CellDirectorRecallRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::RecallDirectorCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.target_seq = request.target_seq;
    converted.reason = request.reason;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->recall_director(converted);
}

Result<director::DirectorState> CellServiceGateway::get_director_state(
    const api::CellDirectorStateReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::DirectorStateQuery query;
    query.scope = request.scope;
    query.session = request.session;
    query.reader = request.reader;
    return service_->get_director_state(query);
}

Result<director::DirectorInjectionPage> CellServiceGateway::list_director_injections(
    const api::CellDirectorInjectionsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::DirectorListInjectionsQuery query;
    query.scope = request.scope;
    query.session = request.session;
    query.limit = request.limit;
    query.after_seq = request.after_seq;
    query.reader = request.reader;
    return service_->list_director_injections(query);
}

Result<director::DirectorRecallPage> CellServiceGateway::list_director_recalls(
    const api::CellDirectorRecallsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::DirectorListRecallsQuery query;
    query.scope = request.scope;
    query.session = request.session;
    query.limit = request.limit;
    query.after_seq = request.after_seq;
    query.reader = request.reader;
    return service_->list_director_recalls(query);
}

api::CellDirectorTurnOutcome CellServiceGateway::tick_director(
    const api::CellDirectorTickRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::TickDirectorCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.ticks = request.ticks;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->tick_director(converted);
}

Result<director::DirectorTurn> CellServiceGateway::get_director_turn(
    const api::CellDirectorTurnReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::DirectorGetTurnQuery query;
    query.scope = request.scope;
    query.session = request.session;
    query.reader = request.reader;
    return service_->get_director_turn(query);
}

Result<director::DirectorTurnPage> CellServiceGateway::list_director_turns(
    const api::CellDirectorTurnsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::DirectorListTurnsQuery query;
    query.scope = request.scope;
    query.session = request.session;
    query.limit = request.limit;
    query.after_seq = request.after_seq;
    query.reader = request.reader;
    return service_->list_director_turns(query);
}

// ── Consumption cursor (F5+++) ─────────────────────────────────────────────

api::CellDirectorAckOutcome CellServiceGateway::ack_director_cursor(
    const api::CellDirectorAckRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::AckDirectorCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.turn_seq = request.turn_seq;
    converted.injection_seq = request.injection_seq;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->ack_director_cursor(converted);
}

Result<director::DirectorCursor> CellServiceGateway::get_director_cursor(
    const api::CellDirectorCursorReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::DirectorCursorQuery query;
    query.scope = request.scope;
    query.session = request.session;
    query.reader = request.reader;
    return service_->get_director_cursor(query);
}

Result<director::DirectorPending> CellServiceGateway::list_director_pending(
    const api::CellDirectorPendingRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::DirectorPendingQuery query;
    query.scope = request.scope;
    query.session = request.session;
    query.limit = request.limit;
    query.after_turn_seq = request.after_turn_seq;
    query.after_injection_seq = request.after_injection_seq;
    query.reader = request.reader;
    return service_->list_director_pending(query);
}

Result<director::DirectorAutonomyRun> CellServiceGateway::get_director_autonomy_run(
    const api::CellDirectorAutonomyReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::DirectorAutonomyRunQuery query;
    query.scope = request.scope;
    query.session = request.session;
    query.reader = request.reader;
    return service_->get_director_autonomy_run(query);
}

Result<director::DirectorAutonomyRun> CellServiceGateway::retry_director_autonomy_run(
    const api::CellDirectorAutonomyRetryRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::RetryDirectorAutonomyRunCommand command;
    command.scope = request.scope;
    command.session = request.session;
    command.expected_revision = request.expected_revision;
    command.actor = request.actor;
    return service_->retry_director_autonomy_run(command);
}

api::CellDirectorInjectionRecallOutcome CellServiceGateway::recall_director_injection(
    const api::CellDirectorRecallInjectionRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::RecallDirectorInjectionCommand converted;
    converted.scope = request.scope;
    converted.session = request.session;
    converted.injection_seq = request.injection_seq;
    converted.reason = request.reason;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->recall_director_injection(converted);
}

// ── Injection -> memory translation (F5++++) ────────────────────────────────

Result<api::CellDirectorMemoryApplyResult>
CellServiceGateway::apply_director_memory_translations(
    const api::CellDirectorMemoryApplyRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ApplyDirectorMemoryTranslationsCommand converted;
    converted.tenant = request.tenant;
    converted.limit = request.limit;
    converted.retry_blocked = request.retry_blocked;
    converted.actor = request.actor;
    auto applied = service_->apply_director_memory_translations(converted);
    if (!applied) return unexpected(applied.error());
    api::CellDirectorMemoryApplyResult out;
    out.applied = applied->applied;
    out.blocked = applied->blocked;
    out.unknown = applied->unknown;
    out.truncated = applied->truncated;
    out.items.reserve(applied->items.size());
    for (const auto& item : applied->items) {
        api::CellDirectorMemoryApplyItem converted_item;
        converted_item.translation = item.translation;
        converted_item.injection = item.injection;
        converted_item.scope = item.scope;
        converted_item.session = item.session;
        converted_item.injection_seq = item.injection_seq;
        converted_item.memory = item.memory;
        converted_item.status = item.status;
        converted_item.candidate_revision = item.candidate_revision;
        converted_item.error_code = item.error_code;
        converted_item.memory_replayed = item.memory_replayed;
        converted_item.unknown = item.unknown;
        out.items.push_back(std::move(converted_item));
    }
    return out;
}

Result<director::DirectorMemoryTranslationPage>
CellServiceGateway::list_director_memory_translations(
    const api::CellDirectorMemoryTranslationsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::DirectorMemoryTranslationsQuery query;
    query.scope = request.scope;
    query.session = request.session;
    query.status = request.status;
    query.limit = request.limit;
    query.after_translation = request.after_translation;
    query.reader = request.reader;
    return service_->list_director_memory_translations(query);
}

// ── World-level batch director control (F5+++++) ─────────────────────────────

api::CellDirectorBatchOutcome CellServiceGateway::batch_director(
    const api::CellDirectorBatchRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::BatchDirectorCommand converted;
    converted.scope = request.scope;
    converted.action = request.action;
    converted.mode = request.mode;
    converted.step_count = request.step_count;
    converted.sessions = request.sessions;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->batch_director(converted);
}

Result<director::DirectorBatchView> CellServiceGateway::get_director_batch(
    const api::CellDirectorBatchReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::DirectorBatchQuery query;
    query.scope = request.scope;
    query.batch = request.batch;
    query.reader = request.reader;
    return service_->get_director_batch(query);
}

Result<director::DirectorBatchPage> CellServiceGateway::list_director_batches(
    const api::CellDirectorBatchesRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::DirectorListBatchesQuery query;
    query.scope = request.scope;
    query.limit = request.limit;
    query.after_batch = request.after_batch;
    query.reader = request.reader;
    return service_->list_director_batches(query);
}

// ── Subscription / entitlement ledger ──────────────────────────────────────

api::CellEntitlementSubscriptionOutcome CellServiceGateway::subscribe_entitlement(
    const api::CellEntitlementSubscribeRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::SubscribeEntitlementCommand converted;
    converted.tenant = request.tenant;
    converted.unit = request.unit;
    converted.subscriber = request.subscriber;
    converted.plan_id = request.plan_id;
    converted.grant_amount = request.grant_amount;
    converted.period_no = request.period_no;
    converted.role_binding = request.role_binding;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->subscribe_entitlement(converted);
}

api::CellEntitlementSubscriptionOutcome CellServiceGateway::upgrade_entitlement(
    const api::CellEntitlementUpgradeRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::UpgradeEntitlementCommand converted;
    converted.tenant = request.tenant;
    converted.subscription = request.subscription;
    converted.plan_id = request.plan_id;
    converted.new_grant_amount = request.new_grant_amount;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->upgrade_entitlement(converted);
}

api::CellEntitlementSubscriptionOutcome CellServiceGateway::downgrade_entitlement(
    const api::CellEntitlementDowngradeRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::DowngradeEntitlementCommand converted;
    converted.tenant = request.tenant;
    converted.subscription = request.subscription;
    converted.plan_id = request.plan_id;
    converted.new_grant_amount = request.new_grant_amount;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->downgrade_entitlement(converted);
}

api::CellEntitlementSubscriptionOutcome CellServiceGateway::cancel_entitlement(
    const api::CellEntitlementCancelRequest& request) {
    if (request.command.is_nil()) return cell::NotCommitted{missing_command()};
    if (!service_) {
        return cell::NotCommitted{err("cell.unavailable", "cell service is not configured")};
    }
    cell_svc::CancelEntitlementCommand converted;
    converted.tenant = request.tenant;
    converted.subscription = request.subscription;
    converted.actor = request.actor;
    converted.command = request.command;
    return service_->cancel_entitlement(converted);
}

Result<api::CellEntitlementApplyResult> CellServiceGateway::apply_entitlement_translations(
    const api::CellEntitlementApplyRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::ApplyEntitlementTranslationsCommand converted;
    converted.tenant = request.tenant;
    converted.limit = request.limit;
    converted.retry_blocked = request.retry_blocked;
    converted.actor = request.actor;
    auto applied = service_->apply_entitlement_translations(converted);
    if (!applied) return unexpected(applied.error());
    api::CellEntitlementApplyResult out;
    out.applied = applied->applied;
    out.blocked = applied->blocked;
    out.unknown = applied->unknown;
    out.truncated = applied->truncated;
    out.items.reserve(applied->items.size());
    for (const auto& item : applied->items) {
        api::CellEntitlementApplyItem converted_item;
        converted_item.translation = item.translation;
        converted_item.subscription = item.subscription;
        converted_item.revision = item.revision;
        converted_item.action = item.action;
        converted_item.amount = item.amount;
        converted_item.unit = item.unit;
        converted_item.period_no = item.period_no;
        converted_item.status = item.status;
        converted_item.budget_entry = item.budget_entry;
        converted_item.error_code = item.error_code;
        converted_item.budget_replayed = item.budget_replayed;
        converted_item.unknown = item.unknown;
        out.items.push_back(std::move(converted_item));
    }
    out.role_items.reserve(applied->role_items.size());
    for (const auto& item : applied->role_items) {
        api::CellEntitlementRoleApplyItem converted_item;
        converted_item.role_translation = item.role_translation;
        converted_item.subscription = item.subscription;
        converted_item.revision = item.revision;
        converted_item.action = item.action;
        converted_item.world = item.world;
        converted_item.role_name = item.role_name;
        converted_item.principal = item.principal;
        converted_item.grant_id = item.grant_id;
        converted_item.status = item.status;
        converted_item.error_code = item.error_code;
        converted_item.unknown = item.unknown;
        out.role_items.push_back(std::move(converted_item));
    }
    return out;
}

Result<entitlement::EntitlementSubscription>
CellServiceGateway::get_entitlement_subscription(
    const api::CellEntitlementSubscriptionReadRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::EntitlementSubscriptionQuery query;
    query.tenant = request.tenant;
    query.subscription = request.subscription;
    query.reader = request.reader;
    return service_->get_entitlement_subscription(query);
}

Result<entitlement::EntitlementSubscriptionPage>
CellServiceGateway::list_entitlement_subscriptions(
    const api::CellEntitlementSubscriptionsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::EntitlementListSubscriptionsQuery query;
    query.tenant = request.tenant;
    query.unit = request.unit;
    query.limit = request.limit;
    query.after_subscription = request.after_subscription;
    query.reader = request.reader;
    return service_->list_entitlement_subscriptions(query);
}

Result<entitlement::EntitlementTranslationPage>
CellServiceGateway::list_entitlement_subscription_translations(
    const api::CellEntitlementSubscriptionTranslationsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::EntitlementSubscriptionTranslationsQuery query;
    query.tenant = request.tenant;
    query.subscription = request.subscription;
    query.limit = request.limit;
    query.after_revision = request.after_revision;
    query.reader = request.reader;
    return service_->list_entitlement_subscription_translations(query);
}

Result<entitlement::EntitlementTranslationPage>
CellServiceGateway::list_entitlement_translations(
    const api::CellEntitlementTranslationsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::EntitlementListTranslationsQuery query;
    query.tenant = request.tenant;
    query.status = request.status;
    query.limit = request.limit;
    query.after_translation = request.after_translation;
    query.reader = request.reader;
    return service_->list_entitlement_translations(query);
}

Result<entitlement::EntitlementRoleTranslationPage>
CellServiceGateway::list_entitlement_subscription_role_translations(
    const api::CellEntitlementSubscriptionRoleTranslationsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::EntitlementSubscriptionRoleTranslationsQuery query;
    query.tenant = request.tenant;
    query.subscription = request.subscription;
    query.limit = request.limit;
    query.after_revision = request.after_revision;
    query.reader = request.reader;
    return service_->list_entitlement_subscription_role_translations(query);
}

Result<entitlement::EntitlementRoleTranslationPage>
CellServiceGateway::list_entitlement_role_translations(
    const api::CellEntitlementRoleTranslationsRequest& request) {
    if (!service_) return unexpected(err("cell.unavailable", "cell service is not configured"));
    cell_svc::EntitlementListRoleTranslationsQuery query;
    query.tenant = request.tenant;
    query.status = request.status;
    query.limit = request.limit;
    query.after_translation = request.after_translation;
    query.reader = request.reader;
    return service_->list_entitlement_role_translations(query);
}

} // namespace oly::app
