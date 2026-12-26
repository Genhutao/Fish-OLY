// OLY · cell_svc: world / role / permission service operations.
#include "world_service_impl.hpp"

#include "oly/core/hash.hpp"
#include "oly/core/ulid.hpp"
#include "oly/world/store.hpp"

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

using cell::CommandKey;

namespace {

constexpr std::size_t max_canonical_input = 1024 * 1024;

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

std::vector<std::byte> decimal_bytes(std::int64_t value) {
    return bytes_of(std::to_string(value));
}

std::vector<std::byte> decimal_bytes(std::uint64_t value) {
    return bytes_of(std::to_string(value));
}

Result<std::int64_t> add_ms(std::int64_t base, std::int64_t delta) {
    if (base < 0 || delta <= 0 || base > std::numeric_limits<std::int64_t>::max() - delta) {
        return unexpected(err("cell.invalid_options", "time window overflow"));
    }
    return base + delta;
}

std::int64_t command_issued_at(const CommandId& command) {
    return static_cast<std::int64_t>(Ulid::from_bytes(command.bytes()).timestamp_ms());
}

struct IssuedIdentity {
    cell::CommandIdentity identity;
    cell::UnixMillis admission_until;
};

Result<IssuedIdentity> issue_for(const CellServiceOptions& options, const CommandKey& key,
                                 std::int64_t issued_at) {
    auto admission_until = add_ms(issued_at, options.identity_window_ms);
    if (!admission_until) return unexpected(admission_until.error());
    auto identity = cell::issue_identity(key, cell::UnixMillis{issued_at},
                                         cell::UnixMillis{*admission_until},
                                         options.signing_key);
    if (!identity) return unexpected(identity.error());
    return IssuedIdentity{std::move(identity.value()), cell::UnixMillis{*admission_until}};
}

template <typename Id>
Id next_id(UlidFactory& ids, std::mutex& id_mutex) {
    std::lock_guard<std::mutex> lock(id_mutex);
    return Id::from_bytes(ids.next().bytes());
}

bool valid_common(const world::WorldKey& world_key, PrincipalId actor,
                  const CommandId& command) noexcept {
    return !world_key.tenant.is_nil() && !world_key.world.is_nil() && !actor.is_nil() &&
           !command.is_nil();
}

bool valid_world_key(const world::WorldKey& world_key) noexcept {
    return !world_key.tenant.is_nil() && !world_key.world.is_nil();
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

CommandKey world_command_key(const world::WorldKey& world_key, PrincipalId actor,
                             const char* action, const CommandId& command) {
    const cell::StreamKey stream{world_key.tenant, world::world_stream_id(world_key.world)};
    return CommandKey{stream, actor, action, command};
}

bool retryable_conflict(std::string_view code) noexcept {
    return code == "cell.version_conflict" || code == "world.version_conflict";
}

// Compact, bounded inbox descriptor for world_create. The complete canon is bound by the
// canonical request digest, the world.created fact and the worlds row; the inbox only
// records a deterministic descriptor so a 4 MiB canon never approaches inbox limits.
std::vector<std::byte> world_create_canonical_input(const ContentId& canon_digest) {
    auto descriptor = bytes_of("oly.world.create.v1");
    descriptor.insert(descriptor.end(), canon_digest.bytes.begin(), canon_digest.bytes.end());
    return descriptor;
}

std::optional<world::WorldEffectKind> expected_effect_kind_for_action(std::string_view action) {
    if (action == world_role_publish_action) return world::WorldEffectKind::role_published;
    if (action == world_grant_issue_action) return world::WorldEffectKind::grant_issued;
    if (action == world_grant_revoke_action) return world::WorldEffectKind::grant_revoked;
    if (action == world_owner_add_action) return world::WorldEffectKind::owner_added;
    if (action == world_owner_remove_action) return world::WorldEffectKind::owner_removed;
    if (action == world_lifecycle_action) return world::WorldEffectKind::lifecycle_changed;
    if (action == world_scene_create_action) return world::WorldEffectKind::scene_created;
    if (action == world_scene_update_action) return world::WorldEffectKind::scene_updated;
    if (action == world_scene_lifecycle_action) {
        return world::WorldEffectKind::scene_lifecycle_changed;
    }
    if (action == world_scene_visitor_grant_action) {
        return world::WorldEffectKind::scene_visitor_granted;
    }
    if (action == world_scene_visitor_revoke_action) {
        return world::WorldEffectKind::scene_visitor_revoked;
    }
    return std::nullopt;
}

Result<WorldCommandResult> world_command_result_from(cell::Receipt receipt,
                                                     cell::CommitEvidence evidence,
                                                     bool replayed) {
    if (receipt.state != cell::CommandState::committed) {
        return unexpected(err("cell.command_not_committed",
                              "terminal world command is not committed"));
    }
    if (!receipt.result_version ||
        receipt.result_version->head.value < 0 ||
        receipt.result_version->state.value < 0 ||
        receipt.result_version->policy.value < 0 ||
        receipt.result_version->acl.value < 0) {
        return unexpected(err("cell.storage_corrupt",
                              "committed world receipt lacks valid result version"));
    }
    if (receipt.result_code != "world.committed") {
        return unexpected(err("cell.storage_corrupt",
                              "committed world receipt has an unexpected result code"));
    }
    if (receipt.result.empty()) {
        return unexpected(err("cell.storage_corrupt",
                              "committed world receipt lacks encoded effect"));
    }
    auto effect = world::decode_world_command_effect(
        std::span<const std::byte>(receipt.result.data(), receipt.result.size()));
    if (!effect) {
        return unexpected(err("cell.storage_corrupt", "world receipt effect is invalid"));
    }
    const auto expected_kind =
        expected_effect_kind_for_action(receipt.identity.key.action);
    if (!expected_kind || effect->kind != *expected_kind) {
        return unexpected(err("cell.storage_corrupt",
                              "world receipt effect kind mismatches command action"));
    }
    WorldCommandResult result;
    result.version = *receipt.result_version;
    result.receipt = std::move(receipt);
    result.evidence = std::move(evidence);
    result.replayed = replayed;
    result.effect = std::move(*effect);
    return result;
}

} // namespace

CommandId next_command_id(UlidFactory& ids, std::mutex& id_mutex) {
    return next_id<CommandId>(ids, id_mutex);
}

WorldCommandOutcome execute_world_command(const CellServiceOptions& options,
                                          cell::PostgresCellStore& store,
                                          UlidFactory& ids, std::mutex& id_mutex,
                                          const CommandKey& key,
                                          cell::CanonicalRequest canonical,
                                          world::WorldMutation mutation) {
    const std::int64_t issued_at = command_issued_at(key.command);
    auto issued = issue_for(options, key, issued_at);
    if (!issued) return cell::NotCommitted{issued.error()};

    auto digest = cell::digest_request(key, canonical);
    if (!digest) return cell::NotCommitted{digest.error()};

    auto retain_until = add_ms(issued_at, options.receipt_retention_ms);
    if (!retain_until) return cell::NotCommitted{retain_until.error()};

    const world::PermissionMask required = world::required_world_permission(mutation);
    // Identity/digest/event stay fixed across version retries; only the authority guard is
    // refreshed. A fresh EventId is allocated once per invocation; no row is written on a
    // retried version conflict or an unknown commit (which returns immediately).
    const EventId fact_event = next_id<EventId>(ids, id_mutex);
    const auto canonical_input = content_bytes(digest->hash);
    Error last_conflict;

    for (std::uint32_t attempt = 1; attempt <= options.max_append_attempts; ++attempt) {
        (void)attempt;
        auto authority = store.authority(key.resource, key.principal, required);
        if (!authority) return cell::NotCommitted{authority.error()};

        const cell::CommitGuard guard{authority->snapshot.owner.partition,
                                      authority->snapshot.owner.epoch,
                                      authority->snapshot.version, required};

        cell::AdmissionRequest admission;
        admission.identity = issued->identity;
        admission.digest = *digest;
        admission.guard = guard;
        admission.now = cell::UnixMillis{issued_at};
        admission.execution_deadline = issued->admission_until;
        admission.canonical_input = canonical_input;

        auto admitted = store.admit(admission);
        if (std::holds_alternative<cell::UnknownCommit>(admitted)) {
            return std::get<cell::UnknownCommit>(std::move(admitted));
        }
        if (std::holds_alternative<cell::NotCommitted>(admitted)) {
            auto rejected = std::get<cell::NotCommitted>(std::move(admitted));
            if (retryable_conflict(rejected.reason.code)) {
                last_conflict = std::move(rejected.reason);
                continue;
            }
            return rejected;
        }

        auto admitted_receipt = std::get<cell::ConfirmedReceipt>(std::move(admitted));
        if (cell::is_terminal(admitted_receipt.receipt.state)) {
            // A duplicate command key replays the original terminal receipt without
            // repeating the mutation. The stored result is the encoded effect.
            auto result = world_command_result_from(std::move(admitted_receipt.receipt),
                                                    std::move(admitted_receipt.evidence),
                                                    admitted_receipt.replayed);
            if (!result) return cell::NotCommitted{result.error()};
            return *result;
        }

        world::WorldCommitRequest commit;
        commit.identity = issued->identity;
        commit.digest = *digest;
        commit.guard = guard;
        commit.retain_until = cell::UnixMillis{*retain_until};
        commit.fact_event = fact_event;
        commit.mutation = mutation;

        auto committed = store.world_commit(commit);
        if (std::holds_alternative<cell::UnknownCommit>(committed)) {
            return std::get<cell::UnknownCommit>(std::move(committed));
        }
        if (std::holds_alternative<cell::NotCommitted>(committed)) {
            auto rejected = std::get<cell::NotCommitted>(std::move(committed));
            if (retryable_conflict(rejected.reason.code)) {
                last_conflict = std::move(rejected.reason);
                continue;
            }
            return rejected;
        }

        auto confirmed = std::get<world::WorldCommandConfirmed>(std::move(committed));
        WorldCommandResult result;
        result.version = confirmed.version;
        result.receipt = std::move(confirmed.receipt);
        result.evidence = std::move(confirmed.evidence);
        result.replayed = admitted_receipt.replayed || confirmed.replayed;
        result.effect = std::move(confirmed.effect);
        return result;
    }

    if (last_conflict.code.empty()) {
        return cell::NotCommitted{err("cell.retry_budget_exhausted",
                                      "world command version retry budget exhausted")};
    }
    last_conflict.code = "cell.retry_budget_exhausted";
    last_conflict.message = "world command retry budget exhausted after " +
                            std::to_string(options.max_append_attempts) + " attempts";
    return cell::NotCommitted{std::move(last_conflict)};
}

WorldCreateOutcome execute_create_world(const CellServiceOptions& options,
                                        cell::PostgresCellStore& store,
                                        UlidFactory& ids, std::mutex& id_mutex,
                                        const CreateWorldRequest& request) {
    if (request.key.tenant.is_nil() || request.key.world.is_nil()) {
        return cell::NotCommitted{err("world.invalid_world", "invalid world key")};
    }
    if (request.creator.is_nil() || request.command.is_nil()) {
        return cell::NotCommitted{err("world.invalid_command",
                                      "world creator and command must be non-nil")};
    }
    if (request.owner_cell.is_nil() || request.owner_epoch.value <= 0) {
        return cell::NotCommitted{err("cell.invalid_genesis",
                                      "invalid world partition owner")};
    }
    if (request.canon.size() > world::max_world_canon_bytes) {
        return cell::NotCommitted{err("world.invalid_create", "world canon exceeds 4 MiB")};
    }
    if (request.canon_schema == 0 ||
        request.canon_schema >
            static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
        return cell::NotCommitted{err("world.invalid_canon_schema",
                                      "invalid world canon schema")};
    }
    if (request.lifecycle != cell::Lifecycle::active) {
        return cell::NotCommitted{err("world.invalid_lifecycle",
                                      "world must be created active")};
    }

    const CommandKey key = world_command_key(request.key, request.creator,
                                             world_create_action, request.command);
    const std::int64_t issued_at = command_issued_at(request.command);
    auto issued = issue_for(options, key, issued_at);
    if (!issued) return cell::NotCommitted{issued.error()};

    // Bind every creation input. Canon is bound by its SHA-256 digest so the canonical
    // request remains below digest_request's 1 MiB ceiling even for a 4 MiB canon.
    const ContentId canon_digest = sha256(request.canon);
    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"canon_digest", content_bytes(canon_digest)});
    canonical.fields.push_back({"canon_schema", decimal_bytes(
        static_cast<std::uint64_t>(request.canon_schema))});
    canonical.fields.push_back({"cell", id_bytes(request.owner_cell)});
    canonical.fields.push_back({"epoch", decimal_bytes(request.owner_epoch.value)});
    canonical.fields.push_back({"lifecycle", bytes_of(lifecycle_text(request.lifecycle))});
    canonical.fields.push_back({"world", id_bytes(request.key.world)});
    auto digest = cell::digest_request(key, canonical);
    if (!digest) return cell::NotCommitted{digest.error()};

    auto retain_until = add_ms(issued_at, options.receipt_retention_ms);
    if (!retain_until) return cell::NotCommitted{retain_until.error()};

    world::WorldCreateRequest store_request;
    store_request.identity = std::move(issued->identity);
    store_request.digest = *digest;
    store_request.key = request.key;
    store_request.creator = request.creator;
    store_request.owner_cell = request.owner_cell;
    store_request.owner_epoch = request.owner_epoch;
    store_request.canon = request.canon;
    store_request.canon_schema = request.canon_schema;
    store_request.lifecycle = request.lifecycle;
    store_request.fact_event = next_id<EventId>(ids, id_mutex);
    store_request.retain_until = cell::UnixMillis{*retain_until};
    store_request.canonical_input = world_create_canonical_input(canon_digest);
    if (store_request.canonical_input.size() > max_canonical_input) {
        return cell::NotCommitted{err("cell.request_too_large",
                                      "world canonical input exceeds bound")};
    }

    auto outcome = store.world_create(store_request);
    // Two identical creations can both observe absence before either commits; the unique
    // stream-head conflict is retried once so the loser replays the winner's receipt.
    if (const auto* rejected = std::get_if<cell::NotCommitted>(&outcome);
        rejected != nullptr && rejected->reason.code == "cell.stream_exists") {
        outcome = store.world_create(store_request);
    }
    if (auto* created = std::get_if<world::WorldCreated>(&outcome)) {
        WorldCreateResult result;
        result.key = created->key;
        result.version = created->version;
        result.receipt = std::move(created->receipt);
        result.evidence = std::move(created->evidence);
        result.replayed = created->replayed;
        return result;
    }
    if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) return *rejected;
    return std::get<cell::UnknownCommit>(std::move(outcome));
}

WorldCommandOutcome execute_publish_world_role(const CellServiceOptions& options,
                                               cell::PostgresCellStore& store,
                                               UlidFactory& ids, std::mutex& id_mutex,
                                               const PublishWorldRoleRequest& request) {
    if (!valid_common(request.world, request.actor, request.command)) {
        return cell::NotCommitted{err("world.invalid_command",
                                      "invalid world role publish request")};
    }
    world::RolePolicy policy;
    policy.name = request.role_name;
    policy.revision = 1; // validate fields; mutation below sets revision 0 (store assigns)
    policy.permissions = request.permissions;
    policy.max_delegation_depth = request.max_delegation_depth;
    if (auto valid = world::validate_role_policy(policy); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    policy.revision = 0;

    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("role")});
    canonical.fields.push_back({"role", bytes_of(request.role_name)});
    canonical.fields.push_back({"permissions", decimal_bytes(request.permissions)});
    canonical.fields.push_back({"max_delegation_depth",
                                decimal_bytes(static_cast<std::uint64_t>(
                                    request.max_delegation_depth))});

    const CommandKey key = world_command_key(request.world, request.actor,
                                             world_role_publish_action, request.command);
    world::PublishRoleMutation mutation{std::move(policy)};
    return execute_world_command(options, store, ids, id_mutex, key, std::move(canonical),
                                 std::move(mutation));
}

WorldCommandOutcome execute_issue_world_grant(const CellServiceOptions& options,
                                              cell::PostgresCellStore& store,
                                              UlidFactory& ids, std::mutex& id_mutex,
                                              const IssueWorldGrantRequest& request) {
    if (!valid_common(request.world, request.actor, request.command)) {
        return cell::NotCommitted{err("world.invalid_command",
                                      "invalid world grant issue request")};
    }
    if (request.principal.is_nil()) {
        return cell::NotCommitted{err("world.invalid_grant",
                                      "grant principal must be non-nil")};
    }
    if (!world::valid_role_name(request.role_name)) {
        return cell::NotCommitted{err("world.invalid_role_name")};
    }
    if (!world::is_known_world_permission_mask(request.extra_permissions)) {
        return cell::NotCommitted{err("world.invalid_grant_permissions",
                                      "unknown extra permission bits")};
    }
    if (request.role_revision >
        static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
        return cell::NotCommitted{err("world.invalid_role_revision")};
    }
    if (request.expires_at && request.expires_at->value < 0) {
        return cell::NotCommitted{err("world.invalid_grant_expiry",
                                      "expires_at must be non-negative")};
    }

    const CommandKey key = world_command_key(request.world, request.actor,
                                             world_grant_issue_action, request.command);
    world::GrantId grant_id{};
    if (!request.grant_id.is_nil()) {
        grant_id = request.grant_id;
    } else {
        auto derived = world::grant_id_for(key);
        if (!derived) return cell::NotCommitted{derived.error()};
        if (derived->is_nil()) {
            return cell::NotCommitted{err("world.grant_id_nil")};
        }
        grant_id = *derived;
    }

    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("grant")});
    canonical.fields.push_back({"grant_id", id_bytes(grant_id)});
    canonical.fields.push_back({"principal", id_bytes(request.principal)});
    canonical.fields.push_back({"role", bytes_of(request.role_name)});
    canonical.fields.push_back({"role_revision",
                                decimal_bytes(static_cast<std::uint64_t>(
                                    request.role_revision))});
    canonical.fields.push_back({"extra_permissions",
                                decimal_bytes(request.extra_permissions)});
    canonical.fields.push_back(
        {"expires_at_ms",
         request.expires_at ? decimal_bytes(request.expires_at->value) : bytes_of("none")});

    world::IssueGrantMutation mutation{grant_id, request.principal, request.role_name,
                                       request.role_revision, request.extra_permissions,
                                       request.expires_at};
    return execute_world_command(options, store, ids, id_mutex, key, std::move(canonical),
                                 std::move(mutation));
}

WorldCommandOutcome execute_revoke_world_grant(const CellServiceOptions& options,
                                               cell::PostgresCellStore& store,
                                               UlidFactory& ids, std::mutex& id_mutex,
                                               const RevokeWorldGrantRequest& request) {
    if (!valid_common(request.world, request.actor, request.command)) {
        return cell::NotCommitted{err("world.invalid_command",
                                      "invalid world grant revoke request")};
    }
    if (request.grant.is_nil()) {
        return cell::NotCommitted{err("world.invalid_grant",
                                      "grant must be a non-nil ULID")};
    }

    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("revoke")});
    canonical.fields.push_back({"grant_id", id_bytes(request.grant)});

    const CommandKey key = world_command_key(request.world, request.actor,
                                             world_grant_revoke_action, request.command);
    world::RevokeGrantMutation mutation{request.grant};
    return execute_world_command(options, store, ids, id_mutex, key, std::move(canonical),
                                 std::move(mutation));
}

WorldCommandOutcome execute_add_world_owner(const CellServiceOptions& options,
                                            cell::PostgresCellStore& store,
                                            UlidFactory& ids, std::mutex& id_mutex,
                                            const AddWorldOwnerRequest& request) {
    if (!valid_common(request.world, request.actor, request.command)) {
        return cell::NotCommitted{err("world.invalid_command",
                                      "invalid world owner add request")};
    }
    if (request.principal.is_nil()) {
        return cell::NotCommitted{err("world.invalid_principal",
                                      "owner principal must be non-nil")};
    }

    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("owner_add")});
    canonical.fields.push_back({"principal", id_bytes(request.principal)});

    const CommandKey key = world_command_key(request.world, request.actor,
                                             world_owner_add_action, request.command);
    world::AddOwnerMutation mutation{request.principal};
    return execute_world_command(options, store, ids, id_mutex, key, std::move(canonical),
                                 std::move(mutation));
}

WorldCommandOutcome execute_remove_world_owner(const CellServiceOptions& options,
                                               cell::PostgresCellStore& store,
                                               UlidFactory& ids, std::mutex& id_mutex,
                                               const RemoveWorldOwnerRequest& request) {
    if (!valid_common(request.world, request.actor, request.command)) {
        return cell::NotCommitted{err("world.invalid_command",
                                      "invalid world owner remove request")};
    }
    if (request.principal.is_nil()) {
        return cell::NotCommitted{err("world.invalid_principal",
                                      "owner principal must be non-nil")};
    }

    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("owner_remove")});
    canonical.fields.push_back({"principal", id_bytes(request.principal)});

    const CommandKey key = world_command_key(request.world, request.actor,
                                             world_owner_remove_action, request.command);
    world::RemoveOwnerMutation mutation{request.principal};
    return execute_world_command(options, store, ids, id_mutex, key, std::move(canonical),
                                 std::move(mutation));
}

WorldCommandOutcome execute_set_world_lifecycle(const CellServiceOptions& options,
                                                cell::PostgresCellStore& store,
                                                UlidFactory& ids, std::mutex& id_mutex,
                                                const SetWorldLifecycleRequest& request) {
    if (!valid_common(request.world, request.actor, request.command)) {
        return cell::NotCommitted{err("world.invalid_command",
                                      "invalid world lifecycle request")};
    }
    if (!valid_lifecycle(request.lifecycle)) {
        return cell::NotCommitted{err("world.invalid_lifecycle",
                                      "lifecycle must be active, frozen or archived")};
    }

    cell::CanonicalRequest canonical{1, {}};
    canonical.fields.push_back({"operation", bytes_of("lifecycle")});
    canonical.fields.push_back({"lifecycle", bytes_of(lifecycle_text(request.lifecycle))});

    const CommandKey key = world_command_key(request.world, request.actor,
                                             world_lifecycle_action, request.command);
    world::SetLifecycleMutation mutation{request.lifecycle};
    return execute_world_command(options, store, ids, id_mutex, key, std::move(canonical),
                                 std::move(mutation));
}

Result<world::WorldView> read_world(cell::PostgresCellStore& store,
                                    const WorldReadRequest& request) {
    if (!valid_world_key(request.world) || request.reader.is_nil()) {
        return unexpected(err("cell.invalid_command", "invalid world read scope"));
    }
    return store.read_world(request.world, request.reader);
}

Result<world::WorldPage> list_worlds(cell::PostgresCellStore& store,
                                     const ListWorldsRequest& request) {
    if (request.tenant.is_nil() || request.reader.is_nil() || request.limit == 0 ||
        request.limit > world::max_world_list_limit ||
        (request.after_world && request.after_world->is_nil()) ||
        (request.created_by && request.created_by->is_nil())) {
        return unexpected(err("world.invalid_command", "invalid world list request"));
    }
    world::WorldListRequest store_request;
    store_request.tenant = request.tenant;
    store_request.reader = request.reader;
    store_request.limit = request.limit;
    store_request.after_world = request.after_world;
    store_request.lifecycle = request.lifecycle;
    store_request.created_by = request.created_by;
    return store.list_worlds(store_request);
}

Result<world::RolePage> read_world_roles(cell::PostgresCellStore& store,
                                         const ListWorldRolesRequest& request) {
    if (!valid_world_key(request.world) || request.reader.is_nil() ||
        request.limit == 0 || request.limit > world::max_world_role_list_limit ||
        (request.after_role && !world::valid_role_name(*request.after_role)) ||
        (request.name_prefix && !world::valid_role_name_prefix(*request.name_prefix))) {
        return unexpected(err("world.invalid_command", "invalid world role list request"));
    }
    world::RoleListRequest store_request;
    store_request.key = request.world;
    store_request.reader = request.reader;
    store_request.limit = request.limit;
    store_request.after_role = request.after_role;
    store_request.name_prefix = request.name_prefix;
    return store.list_world_roles(store_request);
}

Result<world::GrantPage> read_world_grants(cell::PostgresCellStore& store,
                                           const ListWorldGrantsRequest& request) {
    if (!valid_world_key(request.world) || request.reader.is_nil() ||
        request.limit == 0 || request.limit > world::max_world_grant_list_limit ||
        (request.after_grant && request.after_grant->is_nil()) ||
        !world::valid_grant_state(request.state) ||
        (request.principal && request.principal->is_nil()) ||
        (request.role_name && !world::valid_role_name(*request.role_name))) {
        return unexpected(err("world.invalid_command", "invalid world grant list request"));
    }
    world::GrantListRequest store_request;
    store_request.key = request.world;
    store_request.reader = request.reader;
    store_request.limit = request.limit;
    store_request.after_grant = request.after_grant;
    store_request.state = request.state;
    store_request.principal = request.principal;
    store_request.role_name = request.role_name;
    return store.list_world_grants(store_request);
}

Result<world::OwnerPage> read_world_owners(cell::PostgresCellStore& store,
                                           const ListWorldOwnersRequest& request) {
    if (!valid_world_key(request.world) || request.reader.is_nil() ||
        request.limit == 0 || request.limit > world::max_world_owner_list_limit ||
        (request.after_principal && request.after_principal->is_nil())) {
        return unexpected(err("world.invalid_command", "invalid world owner list request"));
    }
    world::OwnerListRequest store_request;
    store_request.key = request.world;
    store_request.reader = request.reader;
    store_request.limit = request.limit;
    store_request.after_principal = request.after_principal;
    return store.list_world_owners(store_request);
}

} // namespace oly::cell_svc::detail
