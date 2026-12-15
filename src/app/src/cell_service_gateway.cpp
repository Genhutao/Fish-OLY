#include "oly/app/cell_service_gateway.hpp"

#include <utility>

namespace oly::app {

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

} // namespace oly::app
