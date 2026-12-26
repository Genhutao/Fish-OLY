// OLY · cell_svc: scoped-memory command issuance and read surface.
#include "memory_service_impl.hpp"

#include "timeline_service_impl.hpp"

#include "oly/core/ulid.hpp"

#include <cstdint>
#include <limits>

namespace oly::cell_svc::detail {
namespace {

std::int64_t command_issued_at(const CommandId& command) {
    return static_cast<std::int64_t>(Ulid::from_bytes(command.bytes()).timestamp_ms());
}

Result<cell::CommandIdentity> issue_memory_identity(const CellServiceOptions& options,
                                                     const memory::MemoryScope& scope,
                                                     const char* action,
                                                     const CommandId& command) {
    const cell::StreamKey stream{scope.tenant,
                                 cell::StreamId::from_bytes(scope.session.bytes())};
    const cell::CommandKey key{stream, scope.owner, action, command};
    const auto issued_at = command_issued_at(command);
    if (issued_at < 0 ||
        issued_at > std::numeric_limits<std::int64_t>::max() - options.identity_window_ms) {
        return unexpected(err("memory.invalid_command", "command timestamp out of range"));
    }
    const cell::UnixMillis admission_until{issued_at + options.identity_window_ms};
    auto identity = cell::issue_identity(key, cell::UnixMillis{issued_at}, admission_until,
                                         options.signing_key);
    if (!identity) return unexpected(identity.error());
    return identity.value();
}

MemoryPutOutcome memory_unavailable_put() {
    return cell::NotCommitted{err("memory.unavailable", "memory service is not configured")};
}

MemoryReviewOutcome memory_unavailable_review() {
    return cell::NotCommitted{err("memory.unavailable", "memory service is not configured")};
}

MemoryRetentionOutcome memory_unavailable_retention() {
    return cell::NotCommitted{err("memory.unavailable", "memory service is not configured")};
}

MemoryForgetOutcome memory_unavailable_forget() {
    return cell::NotCommitted{err("memory.unavailable", "memory service is not configured")};
}

} // namespace

MemoryPutOutcome execute_put_memory(const CellServiceOptions& options,
                                    const PutMemoryRevisionRequest& request) {
    if (!options.memory_store) return memory_unavailable_put();
    if (!memory::validate_memory_scope(request.scope) || request.memory.is_nil() ||
        request.command.is_nil()) {
        return cell::NotCommitted{err("memory.invalid_command",
                                      "invalid scope, memory or command identity")};
    }
    auto identity = issue_memory_identity(options, request.scope,
                                          memory::memory_revision_put_action, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    memory::MemoryPutRevisionRequest store_request;
    store_request.scope = request.scope;
    store_request.memory = request.memory;
    store_request.expected_revision = request.expected_revision;
    store_request.input = request.input;
    store_request.identity = *identity;
    auto digest = memory::digest_memory_put_revision(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    auto result = options.memory_store->put_revision(store_request);
    if (result) return std::move(*result);
    if (result.error().code == "memory.commit_unknown") {
        return cell::UnknownCommit{store_request.identity.key, result.error()};
    }
    return cell::NotCommitted{result.error()};
}

MemoryReviewOutcome execute_review_memory(const CellServiceOptions& options,
                                          const ReviewMemoryRequest& request) {
    if (!options.memory_store) return memory_unavailable_review();
    if (!memory::validate_memory_scope(request.scope) || request.memory.is_nil() ||
        request.command.is_nil()) {
        return cell::NotCommitted{err("memory.invalid_command",
                                      "invalid scope, memory or command identity")};
    }
    auto identity = issue_memory_identity(options, request.scope,
                                          memory::memory_review_action, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    memory::MemoryReviewRequest store_request;
    store_request.scope = request.scope;
    store_request.memory = request.memory;
    store_request.expected_candidate_revision = request.expected_candidate_revision;
    store_request.expected_overlay_revision = request.expected_overlay_revision;
    store_request.op = request.op;
    store_request.content = request.content;
    store_request.importance = request.importance;
    store_request.merge_target = request.merge_target;
    store_request.identity = *identity;
    auto digest = memory::digest_memory_review(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    auto result = options.memory_store->review(store_request);
    if (result) return std::move(*result);
    if (result.error().code == "memory.commit_unknown") {
        return cell::UnknownCommit{store_request.identity.key, result.error()};
    }
    return cell::NotCommitted{result.error()};
}

MemoryRetentionOutcome execute_set_memory_retention(
    const CellServiceOptions& options, const SetMemoryRetentionRequest& request) {
    if (!options.memory_store) return memory_unavailable_retention();
    if (!memory::validate_memory_scope(request.scope) || request.command.is_nil()) {
        return cell::NotCommitted{err("memory.invalid_command",
                                      "invalid scope or command identity")};
    }
    auto identity = issue_memory_identity(options, request.scope,
                                          memory::memory_retention_set_action,
                                          request.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    memory::MemorySetRetentionRequest store_request;
    store_request.scope = request.scope;
    store_request.retention_ms = request.retention_ms;
    store_request.identity = *identity;
    auto digest = memory::digest_memory_set_retention(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    auto result = options.memory_store->set_retention(store_request);
    if (result) return std::move(*result);
    if (result.error().code == "memory.commit_unknown") {
        return cell::UnknownCommit{store_request.identity.key, result.error()};
    }
    return cell::NotCommitted{result.error()};
}

MemoryForgetOutcome execute_forget_memory(const CellServiceOptions& options,
                                          const ForgetMemoryRequest& request) {
    if (!options.memory_store) return memory_unavailable_forget();
    if (!memory::validate_memory_scope(request.scope) || request.memory.is_nil() ||
        request.command.is_nil()) {
        return cell::NotCommitted{err("memory.invalid_command",
                                      "invalid scope, memory or command identity")};
    }
    auto identity = issue_memory_identity(options, request.scope,
                                          memory::memory_forget_action, request.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    memory::MemoryForgetRequest store_request;
    store_request.scope = request.scope;
    store_request.memory = request.memory;
    store_request.reason = request.reason;
    store_request.identity = *identity;
    auto digest = memory::digest_memory_forget(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    auto result = options.memory_store->forget(store_request);
    if (result) return std::move(*result);
    if (result.error().code == "memory.commit_unknown") {
        return cell::UnknownCommit{store_request.identity.key, result.error()};
    }
    return cell::NotCommitted{result.error()};
}

Result<memory::MemoryRetentionPolicyView> read_memory_retention(
    const CellServiceOptions& options, const memory::MemoryScope& scope) {
    if (!options.memory_store) {
        return unexpected(err("memory.unavailable", "memory service is not configured"));
    }
    return options.memory_store->get_retention(scope);
}

Result<memory::MemoryForgetView> read_memory_forget(
    const CellServiceOptions& options, const memory::MemoryScope& scope,
    memory::MemoryId memory) {
    if (!options.memory_store) {
        return unexpected(err("memory.unavailable", "memory service is not configured"));
    }
    if (!memory::validate_memory_scope(scope) || memory.is_nil()) {
        return unexpected(err("memory.invalid_memory", "invalid scope or memory identity"));
    }
    return options.memory_store->get_forget(scope, memory);
}

Result<memory::MemoryRecordView> read_memory(const CellServiceOptions& options,
                                             const GetMemoryRequest& request) {
    if (!options.memory_store) {
        return unexpected(err("memory.unavailable", "memory service is not configured"));
    }
    if (!memory::validate_memory_scope(request.scope) || request.memory.is_nil()) {
        return unexpected(err("memory.invalid_memory", "invalid scope or memory identity"));
    }
    return options.memory_store->get(
        memory::MemoryGetRequest{request.scope, request.memory});
}

Result<memory::MemoryListPage> list_memories(const CellServiceOptions& options,
                                             const memory::MemoryListRequest& request) {
    if (!options.memory_store) {
        return unexpected(err("memory.unavailable", "memory service is not configured"));
    }
    auto valid = memory::validate_memory_list_request(request);
    if (!valid) return unexpected(valid.error());
    return options.memory_store->list(request);
}

Result<memory::MemoryRecallResult> recall_memory(
    const CellServiceOptions& options, const memory::MemoryRecallRequest& request) {
    if (!options.memory_store) {
        return unexpected(err("memory.unavailable", "memory service is not configured"));
    }
    // Validate before resolving lineage so an illegal visibility combination
    // (include_ancestors + include_persona_sessions) fails with memory.invalid_query
    // rather than depending on timeline configuration.
    auto valid = memory::validate_memory_recall_request(request);
    if (!valid) return unexpected(valid.error());
    // include_ancestors is an explicit server-resolved switch: the client never supplies a
    // visible-session list. Without a timeline authority this fails closed instead of
    // silently falling back to exact-session isolation.
    if (!request.include_ancestors) return options.memory_store->recall(request);
    auto graph = timeline_lineage(
        options, timeline::TimelineScope{request.scope.tenant, request.scope.world},
        request.scope.session, request.scope.owner);
    if (!graph) return unexpected(graph.error());
    // The persisted root -> viewer chain becomes the same pure lineage graph F3 used, so
    // fork cutoffs and sibling isolation apply identically after a restart.
    memory::MemoryRecallRequest resolved = request;
    resolved.lineage = &*graph;
    return options.memory_store->recall(resolved);
}

Result<memory::MemoryExplainResult> explain_memory(
    const CellServiceOptions& options, const memory::MemoryRecallRequest& request) {
    if (!options.memory_store) {
        return unexpected(err("memory.unavailable", "memory service is not configured"));
    }
    auto valid = memory::validate_memory_recall_request(request);
    if (!valid) return unexpected(valid.error());
    if (!request.include_ancestors) return options.memory_store->explain(request);
    auto graph = timeline_lineage(
        options, timeline::TimelineScope{request.scope.tenant, request.scope.world},
        request.scope.session, request.scope.owner);
    if (!graph) return unexpected(graph.error());
    memory::MemoryRecallRequest resolved = request;
    resolved.lineage = &*graph;
    return options.memory_store->explain(resolved);
}

} // namespace oly::cell_svc::detail
