// OLY · cell_svc: F2 scene control-plane and co-presence service operations.
#include "world_service_impl.hpp"

#include "oly/core/hash.hpp"
#include "oly/scene/store.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::cell_svc::detail {
namespace {

constexpr const char* scene_enter_action = "scene.enter";
constexpr const char* scene_leave_action = "scene.leave";
constexpr const char* scene_heartbeat_action = "scene.heartbeat";
constexpr const char* scene_message_send_action = "scene.message.send";
constexpr const char* scene_message_moderate_action = "scene.message.moderate";
constexpr const char* scene_retention_set_action = "scene.retention.set";

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.resize(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) bytes[i] = static_cast<std::byte>(text[i]);
    return bytes;
}

template <typename Id>
std::vector<std::byte> id_bytes(const Id& id) {
    const auto& bytes = id.bytes();
    return std::vector<std::byte>(bytes.begin(), bytes.end());
}

std::vector<std::byte> content_bytes(const ContentId& id) {
    return std::vector<std::byte>(id.bytes.begin(), id.bytes.end());
}

std::vector<std::byte> decimal_bytes(std::uint64_t value) {
    return bytes_of(std::to_string(value));
}

std::vector<std::byte> decimal_bytes(std::int64_t value) {
    return bytes_of(std::to_string(value));
}

bool valid_world_command(const world::WorldKey& world_key, PrincipalId actor,
                         const CommandId& command) noexcept {
    return !world_key.tenant.is_nil() && !world_key.world.is_nil() && !actor.is_nil() &&
           !command.is_nil();
}

bool valid_scene_key(const scene::SceneKey& key) noexcept {
    return !key.tenant.is_nil() && !key.world.is_nil() && !key.scene.is_nil();
}

bool valid_owner(const cell::CellId& owner_cell, const cell::OwnerEpoch& owner_epoch) noexcept {
    return !owner_cell.is_nil() && owner_epoch.value > 0;
}

bool valid_lifecycle(cell::Lifecycle lifecycle) noexcept {
    return lifecycle == cell::Lifecycle::active || lifecycle == cell::Lifecycle::frozen ||
           lifecycle == cell::Lifecycle::archived;
}

const char* lifecycle_text(cell::Lifecycle lifecycle) noexcept {
    switch (lifecycle) {
    case cell::Lifecycle::active: return "active";
    case cell::Lifecycle::frozen: return "frozen";
    case cell::Lifecycle::archived: return "archived";
    }
    return "";
}

cell::CommandKey scene_command_key(const scene::SceneKey& key, PrincipalId actor,
                                   const char* action, const CommandId& command) {
    const cell::StreamKey stream{key.tenant, world::world_stream_id(key.world)};
    return cell::CommandKey{stream, actor, action, command};
}

cell::CommandKey world_scene_command_key(const world::WorldKey& key, PrincipalId actor,
                                         const char* action, const CommandId& command) {
    const cell::StreamKey stream{key.tenant, world::world_stream_id(key.world)};
    return cell::CommandKey{stream, actor, action, command};
}

scene::SceneWriteGuard scene_guard(const scene::SceneKey& key, const cell::CellId& owner_cell,
                                   const cell::OwnerEpoch& owner_epoch) {
    const cell::StreamKey stream{key.tenant, world::world_stream_id(key.world)};
    return scene::SceneWriteGuard{cell::partition_for(stream), owner_cell, owner_epoch};
}

Result<cell::RequestDigest> scene_digest(const cell::CommandKey& key,
                                         const cell::CanonicalRequest& canonical) {
    return cell::digest_request(key, canonical);
}

} // namespace

WorldCommandOutcome execute_create_scene(const CellServiceOptions& options,
                                         cell::PostgresCellStore& store,
                                         UlidFactory& ids, std::mutex& id_mutex,
                                         const CreateSceneRequest& request) {
    if (!valid_world_command(request.world, request.actor, request.command)) {
        return cell::NotCommitted{err("scene.invalid_command",
                                      "invalid scene create request")};
    }
    if (request.scene.is_nil()) {
        return cell::NotCommitted{err("scene.invalid_scene", "scene id must be non-nil")};
    }
    if (!scene::valid_scene_title(request.title)) {
        return cell::NotCommitted{err("scene.invalid_title",
                                      "title must be 1..200 UTF-8 bytes without control characters")};
    }
    if (!scene::valid_scene_capacity(request.capacity)) {
        return cell::NotCommitted{err("scene.invalid_capacity", "capacity must be 1..1024")};
    }

    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("scene_create")});
    canonical.fields.push_back({"scene", id_bytes(request.scene)});
    canonical.fields.push_back({"title", bytes_of(request.title)});
    canonical.fields.push_back(
        {"capacity", decimal_bytes(static_cast<std::uint64_t>(request.capacity))});

    const cell::CommandKey key = world_scene_command_key(
        request.world, request.actor, world_scene_create_action, request.command);
    world::CreateSceneMutation mutation{request.scene, request.title, request.capacity};
    return execute_world_command(options, store, ids, id_mutex, key, std::move(canonical),
                                 std::move(mutation));
}

WorldCommandOutcome execute_update_scene(const CellServiceOptions& options,
                                         cell::PostgresCellStore& store,
                                         UlidFactory& ids, std::mutex& id_mutex,
                                         const UpdateSceneRequest& request) {
    if (!valid_world_command(request.world, request.actor, request.command)) {
        return cell::NotCommitted{err("scene.invalid_command",
                                      "invalid scene update request")};
    }
    if (request.scene.is_nil()) {
        return cell::NotCommitted{err("scene.invalid_scene", "scene id must be non-nil")};
    }
    if (!scene::valid_scene_title(request.title)) {
        return cell::NotCommitted{err("scene.invalid_title",
                                      "title must be 1..200 UTF-8 bytes without control characters")};
    }
    if (!scene::valid_scene_capacity(request.capacity)) {
        return cell::NotCommitted{err("scene.invalid_capacity", "capacity must be 1..1024")};
    }
    if (request.expected_revision == 0) {
        return cell::NotCommitted{err("scene.invalid_revision",
                                      "expected_revision must be positive")};
    }

    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("scene_update")});
    canonical.fields.push_back({"scene", id_bytes(request.scene)});
    canonical.fields.push_back({"title", bytes_of(request.title)});
    canonical.fields.push_back(
        {"capacity", decimal_bytes(static_cast<std::uint64_t>(request.capacity))});
    canonical.fields.push_back({"expected_revision", decimal_bytes(request.expected_revision)});

    const cell::CommandKey key = world_scene_command_key(
        request.world, request.actor, world_scene_update_action, request.command);
    world::UpdateSceneMutation mutation{request.scene, request.title, request.capacity,
                                        request.expected_revision};
    return execute_world_command(options, store, ids, id_mutex, key, std::move(canonical),
                                 std::move(mutation));
}

WorldCommandOutcome execute_set_scene_lifecycle(const CellServiceOptions& options,
                                                cell::PostgresCellStore& store,
                                                UlidFactory& ids, std::mutex& id_mutex,
                                                const SetSceneLifecycleRequest& request) {
    if (!valid_world_command(request.world, request.actor, request.command)) {
        return cell::NotCommitted{err("scene.invalid_command",
                                      "invalid scene lifecycle request")};
    }
    if (request.scene.is_nil()) {
        return cell::NotCommitted{err("scene.invalid_scene", "scene id must be non-nil")};
    }
    if (!valid_lifecycle(request.lifecycle)) {
        return cell::NotCommitted{err("scene.invalid_lifecycle",
                                      "lifecycle must be active, frozen or archived")};
    }

    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("scene_lifecycle")});
    canonical.fields.push_back({"scene", id_bytes(request.scene)});
    canonical.fields.push_back({"lifecycle", bytes_of(lifecycle_text(request.lifecycle))});

    const cell::CommandKey key = world_scene_command_key(
        request.world, request.actor, world_scene_lifecycle_action, request.command);
    world::SetSceneLifecycleMutation mutation{request.scene, request.lifecycle};
    return execute_world_command(options, store, ids, id_mutex, key, std::move(canonical),
                                 std::move(mutation));
}

WorldCommandOutcome execute_grant_scene_visitor(const CellServiceOptions& options,
                                                cell::PostgresCellStore& store,
                                                UlidFactory& ids, std::mutex& id_mutex,
                                                const GrantSceneVisitorRequest& request) {
    if (!valid_world_command(request.world, request.actor, request.command)) {
        return cell::NotCommitted{err("scene.invalid_command",
                                      "invalid scene visitor grant request")};
    }
    if (request.scene.is_nil()) {
        return cell::NotCommitted{err("scene.invalid_scene", "scene id must be non-nil")};
    }
    if (request.principal.is_nil()) {
        return cell::NotCommitted{err("scene.invalid_principal",
                                      "visitor principal must be non-nil")};
    }
    if (!scene::valid_scene_permission_mask(request.permissions)) {
        return cell::NotCommitted{err("scene.invalid_permissions",
                                      "permissions must be a non-zero scene permission mask")};
    }
    if (request.expires_at && request.expires_at->value < 0) {
        return cell::NotCommitted{err("scene.invalid_expiry",
                                      "expires_at_ms must be non-negative")};
    }

    const cell::CommandKey key = world_scene_command_key(
        request.world, request.actor, world_scene_visitor_grant_action, request.command);
    auto grant_id = scene::scene_visitor_grant_id_for(key);
    if (!grant_id) return cell::NotCommitted{grant_id.error()};
    if (grant_id->is_nil()) {
        return cell::NotCommitted{err("scene.invalid_grant",
                                      "derived visitor grant id is nil")};
    }

    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("scene_visitor_grant")});
    canonical.fields.push_back({"scene", id_bytes(request.scene)});
    canonical.fields.push_back({"grant_id", id_bytes(*grant_id)});
    canonical.fields.push_back({"principal", id_bytes(request.principal)});
    canonical.fields.push_back({"permissions", decimal_bytes(request.permissions)});
    canonical.fields.push_back(
        {"expires_at_ms",
         request.expires_at ? decimal_bytes(request.expires_at->value) : bytes_of("none")});

    world::IssueSceneVisitorMutation mutation{*grant_id, request.scene, request.principal,
                                              request.permissions, request.expires_at};
    return execute_world_command(options, store, ids, id_mutex, key, std::move(canonical),
                                 std::move(mutation));
}

WorldCommandOutcome execute_revoke_scene_visitor(const CellServiceOptions& options,
                                                 cell::PostgresCellStore& store,
                                                 UlidFactory& ids, std::mutex& id_mutex,
                                                 const RevokeSceneVisitorRequest& request) {
    if (!valid_world_command(request.world, request.actor, request.command)) {
        return cell::NotCommitted{err("scene.invalid_command",
                                      "invalid scene visitor revoke request")};
    }
    if (request.scene.is_nil()) {
        return cell::NotCommitted{err("scene.invalid_scene", "scene id must be non-nil")};
    }
    if (request.grant.is_nil()) {
        return cell::NotCommitted{err("scene.invalid_grant",
                                      "visitor grant id must be non-nil")};
    }

    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("scene_visitor_revoke")});
    canonical.fields.push_back({"scene", id_bytes(request.scene)});
    canonical.fields.push_back({"grant_id", id_bytes(request.grant)});

    const cell::CommandKey key = world_scene_command_key(
        request.world, request.actor, world_scene_visitor_revoke_action, request.command);
    world::RevokeSceneVisitorMutation mutation{request.grant, request.scene};
    return execute_world_command(options, store, ids, id_mutex, key, std::move(canonical),
                                 std::move(mutation));
}

scene::ScenePresenceOutcome execute_enter_scene(cell::PostgresCellStore& store,
                                                const EnterSceneRequest& request) {
    if (!valid_scene_key(request.key)) {
        return cell::NotCommitted{err("scene.invalid_scene", "invalid scene key")};
    }
    if (request.actor.is_nil() || request.command.is_nil()) {
        return cell::NotCommitted{err("cell.invalid_command",
                                      "scene actor and command must be non-nil")};
    }
    if (!valid_owner(request.owner_cell, request.owner_epoch)) {
        return cell::NotCommitted{err("scene.invalid_owner", "invalid scene partition owner")};
    }
    if (!scene::valid_scene_lease_ttl_ms(request.ttl_ms)) {
        return cell::NotCommitted{err("scene.invalid_ttl", "invalid scene lease ttl")};
    }

    const cell::CommandKey command_key =
        scene_command_key(request.key, request.actor, scene_enter_action, request.command);
    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("scene_enter")});
    canonical.fields.push_back({"scene", id_bytes(request.key.scene)});
    canonical.fields.push_back({"ttl_ms", decimal_bytes(request.ttl_ms)});
    auto digest = scene_digest(command_key, canonical);
    if (!digest) return cell::NotCommitted{digest.error()};

    scene::SceneEnterRequest store_request;
    store_request.key = request.key;
    store_request.principal = request.actor;
    store_request.command = command_key;
    store_request.digest = *digest;
    store_request.guard =
        scene_guard(request.key, request.owner_cell, request.owner_epoch);
    store_request.ttl_ms = request.ttl_ms;
    return store.enter_scene(store_request);
}

scene::SceneLeaveOutcome execute_leave_scene(cell::PostgresCellStore& store,
                                             const LeaveSceneRequest& request) {
    if (!valid_scene_key(request.key)) {
        return cell::NotCommitted{err("scene.invalid_scene", "invalid scene key")};
    }
    if (request.actor.is_nil() || request.command.is_nil()) {
        return cell::NotCommitted{err("cell.invalid_command",
                                      "scene actor and command must be non-nil")};
    }
    if (!valid_owner(request.owner_cell, request.owner_epoch)) {
        return cell::NotCommitted{err("scene.invalid_owner", "invalid scene partition owner")};
    }

    const cell::CommandKey command_key =
        scene_command_key(request.key, request.actor, scene_leave_action, request.command);
    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("scene_leave")});
    canonical.fields.push_back({"scene", id_bytes(request.key.scene)});
    auto digest = scene_digest(command_key, canonical);
    if (!digest) return cell::NotCommitted{digest.error()};

    scene::SceneLeaveRequest store_request;
    store_request.key = request.key;
    store_request.principal = request.actor;
    store_request.command = command_key;
    store_request.digest = *digest;
    store_request.guard =
        scene_guard(request.key, request.owner_cell, request.owner_epoch);
    return store.leave_scene(store_request);
}

scene::ScenePresenceOutcome execute_heartbeat_scene(cell::PostgresCellStore& store,
                                                    const HeartbeatSceneRequest& request) {
    if (!valid_scene_key(request.key)) {
        return cell::NotCommitted{err("scene.invalid_scene", "invalid scene key")};
    }
    if (request.actor.is_nil() || request.command.is_nil()) {
        return cell::NotCommitted{err("cell.invalid_command",
                                      "scene actor and command must be non-nil")};
    }
    if (!valid_owner(request.owner_cell, request.owner_epoch)) {
        return cell::NotCommitted{err("scene.invalid_owner", "invalid scene partition owner")};
    }
    if (request.expected_generation == 0) {
        return cell::NotCommitted{err("scene.invalid_generation",
                                      "expected generation must be positive")};
    }
    if (!scene::valid_scene_lease_ttl_ms(request.ttl_ms)) {
        return cell::NotCommitted{err("scene.invalid_ttl", "invalid scene lease ttl")};
    }

    const cell::CommandKey command_key =
        scene_command_key(request.key, request.actor, scene_heartbeat_action, request.command);
    // Heartbeats persist no receipt, but the canonical digest is stored with the presence
    // replay evidence so exact retries return the original presence without new work.
    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("scene_heartbeat")});
    canonical.fields.push_back({"scene", id_bytes(request.key.scene)});
    canonical.fields.push_back({"expected_generation", decimal_bytes(request.expected_generation)});
    canonical.fields.push_back({"ttl_ms", decimal_bytes(request.ttl_ms)});
    auto digest = scene_digest(command_key, canonical);
    if (!digest) return cell::NotCommitted{digest.error()};

    scene::SceneHeartbeatRequest store_request;
    store_request.key = request.key;
    store_request.principal = request.actor;
    store_request.command = command_key;
    store_request.digest = *digest;
    store_request.guard =
        scene_guard(request.key, request.owner_cell, request.owner_epoch);
    store_request.expected_generation = request.expected_generation;
    store_request.ttl_ms = request.ttl_ms;
    return store.heartbeat_scene(store_request);
}

scene::SceneMessageOutcome execute_send_scene_message(cell::PostgresCellStore& store,
                                                      const SendSceneMessageRequest& request) {
    if (!valid_scene_key(request.key)) {
        return cell::NotCommitted{err("scene.invalid_scene", "invalid scene key")};
    }
    if (request.sender.is_nil() || request.command.is_nil()) {
        return cell::NotCommitted{err("cell.invalid_command",
                                      "scene sender and command must be non-nil")};
    }
    if (!valid_owner(request.owner_cell, request.owner_epoch)) {
        return cell::NotCommitted{err("scene.invalid_owner", "invalid scene partition owner")};
    }
    if (!scene::valid_scene_message_body(
            std::span<const std::byte>(request.body.data(), request.body.size()))) {
        return cell::NotCommitted{err("scene.invalid_body",
                                      "scene message body exceeds 16 KiB")};
    }

    const cell::CommandKey command_key =
        scene_command_key(request.key, request.sender, scene_message_send_action,
                          request.command);
    const ContentId body_digest = sha256(request.body);
    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("scene_message_send")});
    canonical.fields.push_back({"scene", id_bytes(request.key.scene)});
    canonical.fields.push_back({"body_digest", content_bytes(body_digest)});
    auto digest = scene_digest(command_key, canonical);
    if (!digest) return cell::NotCommitted{digest.error()};

    scene::SceneMessageSendRequest store_request;
    store_request.key = request.key;
    store_request.sender = request.sender;
    store_request.command = command_key;
    store_request.digest = *digest;
    store_request.guard =
        scene_guard(request.key, request.owner_cell, request.owner_epoch);
    store_request.body = request.body;
    return store.send_scene_message(store_request);
}

scene::SceneModerationOutcome execute_moderate_scene_message(
    cell::PostgresCellStore& store, const ModerateSceneMessageRequest& request) {
    if (!valid_scene_key(request.key)) {
        return cell::NotCommitted{err("scene.invalid_scene", "invalid scene key")};
    }
    if (request.actor.is_nil() || request.command.is_nil()) {
        return cell::NotCommitted{err("cell.invalid_command",
                                      "scene moderation actor and command must be non-nil")};
    }
    if (!valid_owner(request.owner_cell, request.owner_epoch)) {
        return cell::NotCommitted{
            err("scene.invalid_owner", "invalid scene partition owner")};
    }
    if (request.seq == 0 ||
        request.seq > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return cell::NotCommitted{
            err("scene.invalid_seq", "scene message seq must be a positive integer")};
    }
    if (request.action != scene::SceneModerationAction::hide &&
        request.action != scene::SceneModerationAction::restore) {
        return cell::NotCommitted{err("scene.invalid_moderation_action",
                                      "action must be hide or restore")};
    }
    if (!scene::valid_scene_moderation_reason(request.reason)) {
        return cell::NotCommitted{
            err("scene.invalid_reason",
                "reason must be <= 200 UTF-8 bytes without control characters")};
    }

    const cell::CommandKey command_key = scene_command_key(
        request.key, request.actor, scene_message_moderate_action, request.command);
    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("scene_message_moderate")});
    canonical.fields.push_back({"scene", id_bytes(request.key.scene)});
    canonical.fields.push_back({"seq", decimal_bytes(request.seq)});
    canonical.fields.push_back(
        {"action", bytes_of(scene::scene_moderation_action_name(request.action))});
    canonical.fields.push_back({"reason", bytes_of(request.reason)});
    auto digest = scene_digest(command_key, canonical);
    if (!digest) return cell::NotCommitted{digest.error()};

    scene::SceneMessageModerationRequest store_request;
    store_request.key = request.key;
    store_request.actor = request.actor;
    store_request.command = command_key;
    store_request.digest = *digest;
    store_request.guard =
        scene_guard(request.key, request.owner_cell, request.owner_epoch);
    store_request.seq = request.seq;
    store_request.action = request.action;
    store_request.reason = request.reason;
    return store.moderate_scene_message(store_request);
}

scene::SceneRetentionOutcome execute_set_scene_retention(
    cell::PostgresCellStore& store, const SetSceneRetentionRequest& request) {
    if (!valid_scene_key(request.key)) {
        return cell::NotCommitted{err("scene.invalid_scene", "invalid scene key")};
    }
    if (request.actor.is_nil() || request.command.is_nil()) {
        return cell::NotCommitted{err("cell.invalid_command",
                                      "scene retention actor and command must be non-nil")};
    }
    if (!valid_owner(request.owner_cell, request.owner_epoch)) {
        return cell::NotCommitted{
            err("scene.invalid_owner", "invalid scene partition owner")};
    }
    if (!scene::valid_scene_message_retention_ms(request.retention_ms)) {
        return cell::NotCommitted{
            err("scene.invalid_retention",
                "retention_ms must be 0 or 100..315360000000")};
    }

    const cell::CommandKey command_key = scene_command_key(
        request.key, request.actor, scene_retention_set_action, request.command);
    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("scene_retention_set")});
    canonical.fields.push_back({"scene", id_bytes(request.key.scene)});
    canonical.fields.push_back({"retention_ms", decimal_bytes(request.retention_ms)});
    auto digest = scene_digest(command_key, canonical);
    if (!digest) return cell::NotCommitted{digest.error()};

    scene::SceneRetentionPolicyRequest store_request;
    store_request.key = request.key;
    store_request.actor = request.actor;
    store_request.command = command_key;
    store_request.digest = *digest;
    store_request.guard =
        scene_guard(request.key, request.owner_cell, request.owner_epoch);
    store_request.retention_ms = request.retention_ms;
    return store.set_scene_message_retention(store_request);
}

Result<scene::SceneView> read_scene(cell::PostgresCellStore& store,
                                    const SceneReadRequest& request) {
    if (!valid_scene_key(request.key) || request.reader.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid scene read scope"));
    }
    return store.get_scene(request.key, request.reader);
}

Result<scene::ScenePage> read_scenes(cell::PostgresCellStore& store,
                                     const SceneListRequest& request) {
    if (request.world.tenant.is_nil() || request.world.world.is_nil() ||
        request.reader.is_nil() || request.limit == 0 ||
        request.limit > scene::max_scene_list_limit ||
        (request.after_scene && request.after_scene->is_nil()) ||
        (request.lifecycle && !valid_lifecycle(*request.lifecycle)) ||
        (request.title_prefix && !scene::valid_scene_title(*request.title_prefix))) {
        return unexpected(err("cell.invalid_command", "invalid scene list request"));
    }
    scene::SceneListRequest store_request;
    store_request.world = request.world;
    store_request.reader = request.reader;
    store_request.limit = request.limit;
    store_request.after_scene = request.after_scene;
    store_request.lifecycle = request.lifecycle;
    store_request.title_prefix = request.title_prefix;
    return store.list_scenes(store_request);
}

Result<scene::SceneParticipantPage> read_scene_participants(
    cell::PostgresCellStore& store, const SceneParticipantListRequest& request) {
    if (!valid_scene_key(request.key) || request.reader.is_nil() ||
        request.limit == 0 || request.limit > scene::max_scene_member_list_limit ||
        (request.after_principal && request.after_principal->is_nil())) {
        return unexpected(
            err("cell.invalid_command", "invalid scene participant list request"));
    }
    scene::SceneParticipantListRequest store_request;
    store_request.key = request.key;
    store_request.reader = request.reader;
    store_request.limit = request.limit;
    store_request.after_principal = request.after_principal;
    return store.list_scene_participants(store_request);
}

Result<scene::ScenePresencePage> read_scene_presence(
    cell::PostgresCellStore& store, const ScenePresenceListRequest& request) {
    if (!valid_scene_key(request.key) || request.reader.is_nil() ||
        request.limit == 0 || request.limit > scene::max_scene_member_list_limit ||
        (request.after_principal && request.after_principal->is_nil())) {
        return unexpected(err("cell.invalid_command", "invalid scene presence list request"));
    }
    scene::ScenePresenceListRequest store_request;
    store_request.key = request.key;
    store_request.reader = request.reader;
    store_request.limit = request.limit;
    store_request.after_principal = request.after_principal;
    return store.list_scene_presence(store_request);
}

Result<scene::SceneVisitorPage> read_scene_visitors(
    cell::PostgresCellStore& store, const SceneVisitorListRequest& request) {
    if (!valid_scene_key(request.key) || request.reader.is_nil() ||
        request.limit == 0 || request.limit > scene::max_scene_member_list_limit ||
        !scene::valid_scene_visitor_state(request.state) ||
        (request.after_grant && request.after_grant->is_nil()) ||
        (request.principal && request.principal->is_nil())) {
        return unexpected(err("cell.invalid_command", "invalid scene visitor list request"));
    }
    scene::SceneVisitorListRequest store_request;
    store_request.key = request.key;
    store_request.reader = request.reader;
    store_request.limit = request.limit;
    store_request.after_grant = request.after_grant;
    store_request.state = request.state;
    store_request.principal = request.principal;
    return store.list_scene_visitors(store_request);
}

Result<scene::SceneMessagePage> read_scene_messages(cell::PostgresCellStore& store,
                                                    const SceneMessageReadRequest& request) {
    if (!valid_scene_key(request.key) || request.reader.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid scene read scope"));
    }
    if (request.after_seq >
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("scene.invalid_after", "after_seq is out of range"));
    }
    if (request.limit == 0 || request.limit > scene::max_scene_message_page_rows) {
        return unexpected(err("scene.page_bound_invalid", "message page limit is out of range"));
    }
    if (request.max_bytes == 0 || request.max_bytes > scene::max_scene_message_page_bytes) {
        return unexpected(
            err("scene.page_bound_invalid", "message page byte bound is out of range"));
    }
    return store.list_scene_messages(request.key, request.reader, request.after_seq,
                                     request.limit, request.max_bytes,
                                     request.include_hidden);
}

Result<scene::SceneRetentionPolicyView> read_scene_retention(
    cell::PostgresCellStore& store, const SceneRetentionQuery& request) {
    if (!valid_scene_key(request.key) || request.reader.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid scene governance read scope"));
    }
    return store.get_scene_message_retention(request.key, request.reader);
}

Result<scene::SceneModerationPage> read_scene_message_moderation(
    cell::PostgresCellStore& store, const SceneModerationQuery& request) {
    if (!valid_scene_key(request.key) || request.reader.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid scene governance read scope"));
    }
    if (request.seq == 0 ||
        request.seq > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(
            err("scene.invalid_seq", "scene message seq must be a positive integer"));
    }
    if (request.after_revision >
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(
            err("scene.invalid_after_revision", "after_revision is out of range"));
    }
    if (request.limit == 0 || request.limit > scene::max_scene_moderation_page_rows) {
        return unexpected(
            err("scene.page_bound_invalid", "moderation page limit is out of range"));
    }
    scene::SceneModerationReadRequest store_request;
    store_request.key = request.key;
    store_request.reader = request.reader;
    store_request.seq = request.seq;
    store_request.after_revision = request.after_revision;
    store_request.limit = request.limit;
    return store.list_scene_message_moderation(store_request);
}

} // namespace oly::cell_svc::detail
