// OLY · cell_svc: F5 persistent timeline/lineage command issuance and read surface.
//
// The service owns only what the port cannot: the signed command identity over the
// deterministic per-(tenant, world) timeline control resource, the canonical request
// digest and the mapping from the store's ambiguous-COMMIT code to cell::UnknownCommit.
// Permission, sealed/branch/depth and watermark decisions stay inside the store
// transaction; the domain validators here are shape checks only.
#include "timeline_service_impl.hpp"

#include "oly/core/hash.hpp"
#include "oly/core/ulid.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::cell_svc::detail {
namespace {

constexpr const char* timeline_commit_unknown_code = "timeline.commit_unknown";

std::int64_t command_issued_at(const CommandId& command) {
    return static_cast<std::int64_t>(Ulid::from_bytes(command.bytes()).timestamp_ms());
}

Error timeline_unavailable_error() {
    return err("timeline.unavailable", "timeline service is not configured");
}

Error timeline_lineage_unavailable_error() {
    return err("timeline.lineage_unavailable",
               "timeline store is required for ancestor memory visibility");
}

Error timeline_invalid_scope_error() {
    return err("timeline.invalid_scope", "tenant and world are required");
}

Error timeline_invalid_actor_error() {
    return err("timeline.invalid_actor", "authenticated actor is required");
}

Error timeline_invalid_command_error() {
    return err("timeline.invalid_command",
               "command must be an explicit non-nil ULID; reuse the same request on retry");
}

// Length-framed canonical byte helpers for the control resource derivation. Framing keeps
// the fixed domain tag, tenant and world unambiguous, mirroring the world/budget rule.
void append_framed(std::vector<std::byte>& out, std::span<const std::byte> bytes) {
    const auto size = static_cast<std::uint64_t>(bytes.size());
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((size >> shift) & 0xffu));
    }
    out.insert(out.end(), bytes.begin(), bytes.end());
}

void append_framed_text(std::vector<std::byte>& out, std::string_view text) {
    append_framed(out, std::as_bytes(std::span{text.data(), text.size()}));
}

// The timeline control resource is not a Cell stream: it only gives each signed timeline
// command a stable (tenant, world)-scoped resource bit. No clock and no other identity
// participates, so one world's timeline commands share one deterministic resource value.
cell::StreamId control_resource(const timeline::TimelineScope& timeline_scope) {
    std::vector<std::byte> bytes;
    append_framed_text(bytes, "oly.timeline.control-stream.v1");
    append_framed(bytes, timeline_scope.tenant.bytes());
    append_framed(bytes, timeline_scope.world.bytes());
    const auto hash = sha256(bytes);
    std::array<std::byte, 16> identifier{};
    std::copy_n(hash.bytes.begin(), identifier.size(), identifier.begin());
    return cell::StreamId::from_bytes(identifier);
}

timeline::TimelinePinId derived_pin_id(const timeline::TimelineScope& timeline_scope,
                                       PrincipalId actor, std::string_view action,
                                       const CommandId& command) {
    const cell::StreamKey stream{timeline_scope.tenant, control_resource(timeline_scope)};
    const cell::CommandKey key{stream, actor, std::string{action}, command};
    return timeline::timeline_pin_id_for(key);
}

// Issued time is the command ULID timestamp, never wall time. The command identity binds
// the complete CommandKey (tenant, control resource, actor, action, command nonce).
Result<cell::CommandIdentity> issue_timeline_identity(
    const CellServiceOptions& options, const timeline::TimelineScope& timeline_scope,
    PrincipalId actor, const char* action, const CommandId& command) {
    const cell::StreamKey stream{timeline_scope.tenant,
                                 control_resource(timeline_scope)};
    const cell::CommandKey key{stream, actor, action, command};
    const auto issued_at = command_issued_at(command);
    if (issued_at < 0 ||
        issued_at > std::numeric_limits<std::int64_t>::max() - options.identity_window_ms) {
        return unexpected(err("timeline.invalid_command", "command timestamp out of range"));
    }
    const cell::UnixMillis admission_until{issued_at + options.identity_window_ms};
    return cell::issue_identity(key, cell::UnixMillis{issued_at}, admission_until,
                                options.signing_key);
}

bool mutation_rejected(const std::shared_ptr<timeline::TimelineStore>& store,
                       const timeline::TimelineScope& timeline_scope, PrincipalId actor,
                       const CommandId& command, Error& rejected) {
    if (!store) {
        rejected = timeline_unavailable_error();
        return true;
    }
    if (timeline_scope.tenant.is_nil() || timeline_scope.world.is_nil()) {
        rejected = timeline_invalid_scope_error();
        return true;
    }
    if (actor.is_nil()) {
        rejected = timeline_invalid_actor_error();
        return true;
    }
    if (command.is_nil()) {
        rejected = timeline_invalid_command_error();
        return true;
    }
    return false;
}

bool read_rejected(const std::shared_ptr<timeline::TimelineStore>& store,
                   const timeline::TimelineScope& timeline_scope, PrincipalId reader,
                   Error& rejected) {
    if (!store) {
        rejected = timeline_unavailable_error();
        return true;
    }
    if (timeline_scope.tenant.is_nil() || timeline_scope.world.is_nil()) {
        rejected = timeline_invalid_scope_error();
        return true;
    }
    if (reader.is_nil()) {
        rejected = timeline_invalid_actor_error();
        return true;
    }
    return false;
}

Error store_error_for(const cell::CommandIdentity& identity, const Error& error,
                      std::optional<cell::UnknownCommit>& unknown) {
    if (error.code == timeline_commit_unknown_code) {
        unknown = cell::UnknownCommit{identity.key, error};
    }
    return error;
}

} // namespace

// ── Session graph mutations ─────────────────────────────────────────────────

TimelineNodeOutcome execute_register_timeline_root(
    const CellServiceOptions& options, const RegisterTimelineRootCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.timeline_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_timeline_identity(options, command.scope, command.actor,
                                            timeline::timeline_action_register_root,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    timeline::RegisterTimelineRootRequest store_request;
    store_request.scope = command.scope;
    store_request.session = command.session;
    store_request.canon = command.canon;
    store_request.identity = std::move(*identity);
    auto digest = timeline::digest_register_timeline_root(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = timeline::validate_register_timeline_root_request(store_request);
        !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.timeline_store->register_root(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

TimelineNodeOutcome execute_advance_timeline(const CellServiceOptions& options,
                                             const AdvanceTimelineCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.timeline_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_timeline_identity(options, command.scope, command.actor,
                                            timeline::timeline_action_advance,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    timeline::AdvanceTimelineRequest store_request;
    store_request.scope = command.scope;
    store_request.session = command.session;
    store_request.committed_seq = command.committed_seq;
    store_request.identity = std::move(*identity);
    auto digest = timeline::digest_advance_timeline(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = timeline::validate_advance_timeline_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.timeline_store->advance(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

TimelineNodeOutcome execute_fork_timeline(const CellServiceOptions& options,
                                          const ForkTimelineCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.timeline_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_timeline_identity(options, command.scope, command.actor,
                                            timeline::timeline_action_fork, command.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    timeline::ForkTimelineRequest store_request;
    store_request.scope = command.scope;
    store_request.parent = command.parent;
    store_request.fork_offset = command.fork_offset;
    store_request.new_session = command.new_session;
    store_request.canon = command.canon;
    store_request.sandbox = command.sandbox;
    store_request.identity = std::move(*identity);
    auto digest = timeline::digest_fork_timeline(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = timeline::validate_fork_timeline_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.timeline_store->fork(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

TimelineDiscardOutcome execute_discard_timeline(const CellServiceOptions& options,
                                                const DiscardTimelineCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.timeline_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_timeline_identity(options, command.scope, command.actor,
                                            timeline::timeline_action_discard,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    timeline::DiscardTimelineRequest store_request;
    store_request.scope = command.scope;
    store_request.branch = command.branch;
    store_request.identity = std::move(*identity);
    auto digest = timeline::digest_discard_timeline(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = timeline::validate_discard_timeline_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.timeline_store->discard(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

TimelineNodeOutcome execute_rollback_timeline(const CellServiceOptions& options,
                                              const RollbackTimelineCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.timeline_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_timeline_identity(options, command.scope, command.actor,
                                            timeline::timeline_action_rollback,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    timeline::RollbackTimelineRequest store_request;
    store_request.scope = command.scope;
    store_request.source = command.source;
    store_request.to_seq = command.to_seq;
    store_request.new_session = command.new_session;
    store_request.canon = command.canon;
    store_request.identity = std::move(*identity);
    auto digest = timeline::digest_rollback_timeline(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = timeline::validate_rollback_timeline_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.timeline_store->rollback(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

// ── Immutable cutpoints and retention pins ─────────────────────────────────

TimelineCutpointOutcome execute_create_timeline_cutpoint(
    const CellServiceOptions& options, const CreateTimelineCutpointCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.timeline_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_timeline_identity(options, command.scope, command.actor,
                                            timeline::timeline_action_checkpoint,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    timeline::CreateTimelineCutpointRequest store_request;
    store_request.scope = command.scope;
    store_request.session = command.session;
    store_request.cut_seq = command.cut_seq;
    store_request.canon = command.canon;
    store_request.schema_version = command.schema_version;
    store_request.reason = command.reason;
    store_request.retention_ms = command.retention_ms;
    store_request.identity = std::move(*identity);
    auto digest = timeline::digest_create_timeline_cutpoint(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = timeline::validate_create_timeline_cutpoint_request(store_request);
        !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.timeline_store->create_cutpoint(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

TimelineCutpointOutcome execute_pin_timeline_cutpoint(
    const CellServiceOptions& options, const PinTimelineCutpointCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.timeline_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_timeline_identity(options, command.scope, command.actor,
                                            timeline::timeline_action_pin, command.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    timeline::PinTimelineCutpointRequest store_request;
    store_request.scope = command.scope;
    store_request.cut = command.cut;
    store_request.reason = command.reason;
    store_request.retention_ms = command.retention_ms;
    store_request.identity = std::move(*identity);
    auto digest = timeline::digest_pin_timeline_cutpoint(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = timeline::validate_pin_timeline_cutpoint_request(store_request);
        !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.timeline_store->pin_cutpoint(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

TimelineCutpointOutcome execute_release_timeline_cutpoint(
    const CellServiceOptions& options, const ReleaseTimelineCutpointCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.timeline_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_timeline_identity(options, command.scope, command.actor,
                                            timeline::timeline_action_release,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    timeline::ReleaseTimelineCutpointRequest store_request;
    store_request.scope = command.scope;
    store_request.cut = command.cut;
    store_request.pin = command.pin;
    store_request.identity = std::move(*identity);
    auto digest = timeline::digest_release_timeline_cutpoint(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = timeline::validate_release_timeline_cutpoint_request(store_request);
        !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.timeline_store->release_cutpoint(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

TimelineReapOutcome execute_reap_timeline_cutpoints(
    const CellServiceOptions& options, const ReapTimelineCutpointsCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.timeline_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_timeline_identity(options, command.scope, command.actor,
                                            timeline::timeline_action_reap,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};

    timeline::ReapTimelineCutpointsRequest store_request;
    store_request.scope = command.scope;
    store_request.limit = command.limit;
    store_request.identity = std::move(*identity);
    auto digest = timeline::digest_reap_timeline_cutpoints(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = timeline::validate_reap_timeline_cutpoints_request(store_request);
        !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.timeline_store->reap_cutpoints(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

// ── Read faces ─────────────────────────────────────────────────────────────

Result<timeline::TimelineNode> read_timeline_node(const CellServiceOptions& options,
                                                  const TimelineGetNodeQuery& query) {
    Error rejected{};
    if (read_rejected(options.timeline_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (auto valid = timeline::validate_timeline_scope(query.scope); !valid) {
        return unexpected(valid.error());
    }
    if (auto valid = timeline::validate_timeline_session(query.session); !valid) {
        return unexpected(valid.error());
    }
    timeline::GetTimelineNodeRequest request;
    request.scope = query.scope;
    request.session = query.session;
    request.reader = query.reader;
    return options.timeline_store->get_node(request);
}

Result<timeline::TimelineNodePage> list_timeline_nodes(const CellServiceOptions& options,
                                                       const TimelineListNodesQuery& query) {
    Error rejected{};
    if (read_rejected(options.timeline_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    timeline::ListTimelineNodesRequest request;
    request.scope = query.scope;
    request.parent = query.parent;
    request.state = query.state;
    request.limit = query.limit;
    request.after_session = query.after_session;
    request.reader = query.reader;
    if (auto valid = timeline::validate_list_timeline_nodes_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.timeline_store->list_nodes(request);
}

Result<timeline::TimelineChain> read_timeline_chain(const CellServiceOptions& options,
                                                    const TimelineChainQuery& query) {
    Error rejected{};
    if (read_rejected(options.timeline_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (auto valid = timeline::validate_timeline_scope(query.scope); !valid) {
        return unexpected(valid.error());
    }
    if (auto valid = timeline::validate_timeline_session(query.viewer); !valid) {
        return unexpected(valid.error());
    }
    timeline::TimelineChainRequest request;
    request.scope = query.scope;
    request.viewer = query.viewer;
    request.reader = query.reader;
    return options.timeline_store->chain(request);
}

Result<timeline::TimelineCutpoint> read_timeline_cutpoint(
    const CellServiceOptions& options, const TimelineGetCutpointQuery& query) {
    Error rejected{};
    if (read_rejected(options.timeline_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (auto valid = timeline::validate_timeline_scope(query.scope); !valid) {
        return unexpected(valid.error());
    }
    if (query.cut.is_nil()) {
        return unexpected(err("timeline.invalid_cutpoint", "cutpoint must be a non-nil ULID"));
    }
    timeline::GetTimelineCutpointRequest request;
    request.scope = query.scope;
    request.cut = query.cut;
    request.reader = query.reader;
    return options.timeline_store->get_cutpoint(request);
}

Result<timeline::TimelineCutpointPage> list_timeline_cutpoints(
    const CellServiceOptions& options, const TimelineListCutpointsQuery& query) {
    Error rejected{};
    if (read_rejected(options.timeline_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    timeline::ListTimelineCutpointsRequest request;
    request.scope = query.scope;
    request.session = query.session;
    request.include_expired = query.include_expired;
    request.limit = query.limit;
    request.after_cut = query.after_cut;
    request.reader = query.reader;
    if (auto valid = timeline::validate_list_timeline_cutpoints_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.timeline_store->list_cutpoints(request);
}

Result<lineage::Lineage> timeline_lineage(const CellServiceOptions& options,
                                          const timeline::TimelineScope& timeline_scope,
                                          SessionId viewer, PrincipalId reader) {
    if (!options.timeline_store) {
        return unexpected(timeline_lineage_unavailable_error());
    }
    if (auto valid = timeline::validate_timeline_scope(timeline_scope); !valid) {
        return unexpected(valid.error());
    }
    if (auto valid = timeline::validate_timeline_session(viewer); !valid) {
        return unexpected(valid.error());
    }
    if (reader.is_nil()) {
        return unexpected(timeline_invalid_actor_error());
    }
    timeline::TimelineChainRequest request;
    request.scope = timeline_scope;
    request.viewer = viewer;
    request.reader = reader;
    auto chain = options.timeline_store->chain(request);
    if (!chain) return unexpected(chain.error());
    // The same conversion F5 persists is what F3 replay_chain/memory_visible consume, so
    // ancestor visibility after a restart matches the in-process lineage semantics.
    return timeline::build_lineage_from_chain(*chain);
}

} // namespace oly::cell_svc::detail

namespace oly::cell_svc {

cell::StreamId timeline_control_resource(const timeline::TimelineScope& timeline_scope) {
    return detail::control_resource(timeline_scope);
}

timeline::TimelinePinId timeline_pin_id(const timeline::TimelineScope& timeline_scope,
                                        PrincipalId actor, std::string_view action,
                                        const CommandId& command) {
    return detail::derived_pin_id(timeline_scope, actor, action, command);
}

} // namespace oly::cell_svc
