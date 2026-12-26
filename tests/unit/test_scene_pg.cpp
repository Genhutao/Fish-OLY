// Real PostgreSQL integration tests for the F2 scene / co-presence / presence slice.
// OLY_PG_DSN is an explicit opt-in to a dedicated test database; without it every
// case SKIPs. Existing rows/partitions are never cleared or overwritten: each case
// allocates a fresh tenant/world whose partition is unassigned before seeding an
// ACTIVE owner, mirroring the F1 world integration harness.
#include "support/world_pg_fixture.hpp"

#include <oly/cell_svc/scene_service.hpp>
#include <oly/scene/id.hpp>
#include <oly/scene/scene.hpp>
#include <oly/world/codec.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::test;
namespace cell = oly::cell;
namespace cs = oly::cell_svc;
namespace w = oly::world;
namespace sc = oly::scene;

namespace {

struct SceneHarness {
    explicit SceneHarness(cell_pg::Fixture& fixture)
        : pg(fixture),
          control(fixture.next_unassigned_stream()),
          key{control.tenant, w::WorldId::from_bytes(control.stream.bytes())},
          owner(fixture.next_id<PrincipalId>()),
          authority(fixture.seed(control)),
          service(fixture.make_service()) {}

    PrincipalId new_principal() { return pg.next_id<PrincipalId>(); }
    CommandId new_command() { return pg.next_id<CommandId>(); }
    sc::SceneId new_scene() { return pg.next_id<sc::SceneId>(); }

    cell_pg::Fixture& pg;
    cell::StreamKey control;
    w::WorldKey key;
    PrincipalId owner;
    cell_pg::Authority authority;
    std::shared_ptr<cs::CellService> service;
};

cs::CreateWorldRequest create_world_request(SceneHarness& h, CommandId command) {
    cs::CreateWorldRequest request;
    request.key = h.key;
    request.creator = h.owner;
    request.owner_cell = h.authority.owner;
    request.owner_epoch = h.authority.epoch;
    request.canon = world_pg::bytes_of("scene-world-canon-v1");
    request.canon_schema = 1;
    request.lifecycle = cell::Lifecycle::active;
    request.command = command;
    return request;
}

cs::WorldCreateResult create_world(SceneHarness& h) {
    const auto outcome = h.service->create_world(create_world_request(h, h.new_command()));
    if (const auto* created = std::get_if<cs::WorldCreateResult>(&outcome)) return *created;
    if (const auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        FAIL("create_world rejected: " << rejected->reason.code << " / "
                                       << rejected->reason.message);
    }
    if (const auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
        FAIL("create_world unknown: " << unknown->observation_error.code << " / "
                                      << unknown->observation_error.message);
    }
    FAIL("unexpected create_world outcome");
    std::abort();
}

sc::SceneKey scene_key(const SceneHarness& h, sc::SceneId scene) {
    sc::SceneKey key;
    key.tenant = h.control.tenant;
    key.world = h.key.world;
    key.scene = scene;
    return key;
}

cs::CreateSceneRequest create_scene_request(SceneHarness& h, PrincipalId actor,
                                            CommandId command, sc::SceneId scene,
                                            std::string title, std::uint32_t capacity) {
    cs::CreateSceneRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.scene = scene;
    request.title = std::move(title);
    request.capacity = capacity;
    return request;
}

cs::UpdateSceneRequest update_scene_request(SceneHarness& h, PrincipalId actor,
                                            CommandId command, sc::SceneId scene,
                                            std::string title, std::uint32_t capacity,
                                            std::uint64_t expected_revision) {
    cs::UpdateSceneRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.scene = scene;
    request.title = std::move(title);
    request.capacity = capacity;
    request.expected_revision = expected_revision;
    return request;
}

cs::SetSceneLifecycleRequest scene_lifecycle_request(SceneHarness& h, PrincipalId actor,
                                                     CommandId command, sc::SceneId scene,
                                                     cell::Lifecycle lifecycle) {
    cs::SetSceneLifecycleRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.scene = scene;
    request.lifecycle = lifecycle;
    return request;
}

cs::GrantSceneVisitorRequest grant_scene_visitor_request(
    SceneHarness& h, PrincipalId actor, CommandId command, sc::SceneId scene,
    PrincipalId principal, sc::ScenePermissionMask permissions,
    std::optional<cell::UnixMillis> expires_at = std::nullopt) {
    cs::GrantSceneVisitorRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.scene = scene;
    request.principal = principal;
    request.permissions = permissions;
    request.expires_at = expires_at;
    return request;
}

cs::RevokeSceneVisitorRequest revoke_scene_visitor_request(SceneHarness& h, PrincipalId actor,
                                                           CommandId command, sc::SceneId scene,
                                                           sc::SceneVisitorGrantId grant) {
    cs::RevokeSceneVisitorRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.scene = scene;
    request.grant = grant;
    return request;
}

cs::EnterSceneRequest enter_scene_request(const SceneHarness& h, PrincipalId actor,
                                          CommandId command, sc::SceneId scene,
                                          std::int64_t ttl_ms) {
    cs::EnterSceneRequest request;
    request.key = scene_key(h, scene);
    request.actor = actor;
    request.command = command;
    request.owner_cell = h.authority.owner;
    request.owner_epoch = h.authority.epoch;
    request.ttl_ms = ttl_ms;
    return request;
}

cs::LeaveSceneRequest leave_scene_request(const SceneHarness& h, PrincipalId actor,
                                          CommandId command, sc::SceneId scene) {
    cs::LeaveSceneRequest request;
    request.key = scene_key(h, scene);
    request.actor = actor;
    request.command = command;
    request.owner_cell = h.authority.owner;
    request.owner_epoch = h.authority.epoch;
    return request;
}

cs::HeartbeatSceneRequest heartbeat_scene_request(const SceneHarness& h, PrincipalId actor,
                                                  CommandId command, sc::SceneId scene,
                                                  std::uint64_t expected_generation,
                                                  std::int64_t ttl_ms) {
    cs::HeartbeatSceneRequest request;
    request.key = scene_key(h, scene);
    request.actor = actor;
    request.command = command;
    request.owner_cell = h.authority.owner;
    request.owner_epoch = h.authority.epoch;
    request.expected_generation = expected_generation;
    request.ttl_ms = ttl_ms;
    return request;
}

cs::SendSceneMessageRequest send_scene_message_request(const SceneHarness& h, PrincipalId sender,
                                                       CommandId command, sc::SceneId scene,
                                                       std::string_view body) {
    cs::SendSceneMessageRequest request;
    request.key = scene_key(h, scene);
    request.sender = sender;
    request.command = command;
    request.owner_cell = h.authority.owner;
    request.owner_epoch = h.authority.epoch;
    request.body = world_pg::bytes_of(body);
    return request;
}

cs::ModerateSceneMessageRequest moderate_scene_message_request(
    const SceneHarness& h, PrincipalId actor, CommandId command, sc::SceneId scene,
    std::uint64_t seq, sc::SceneModerationAction action, std::string reason = {}) {
    cs::ModerateSceneMessageRequest request;
    request.key = scene_key(h, scene);
    request.actor = actor;
    request.command = command;
    request.owner_cell = h.authority.owner;
    request.owner_epoch = h.authority.epoch;
    request.seq = seq;
    request.action = action;
    request.reason = std::move(reason);
    return request;
}

cs::SetSceneRetentionRequest set_scene_retention_request(
    const SceneHarness& h, PrincipalId actor, CommandId command, sc::SceneId scene,
    std::int64_t retention_ms) {
    cs::SetSceneRetentionRequest request;
    request.key = scene_key(h, scene);
    request.actor = actor;
    request.command = command;
    request.owner_cell = h.authority.owner;
    request.owner_epoch = h.authority.epoch;
    request.retention_ms = retention_ms;
    return request;
}

cs::SceneRetentionQuery scene_retention_query(const SceneHarness& h, PrincipalId reader,
                                              sc::SceneId scene) {
    cs::SceneRetentionQuery query;
    query.key = scene_key(h, scene);
    query.reader = reader;
    return query;
}

cs::SceneModerationQuery scene_moderation_query(const SceneHarness& h, PrincipalId reader,
                                                sc::SceneId scene, std::uint64_t seq,
                                                std::uint64_t after_revision,
                                                std::uint32_t limit) {
    cs::SceneModerationQuery query;
    query.key = scene_key(h, scene);
    query.reader = reader;
    query.seq = seq;
    query.after_revision = after_revision;
    query.limit = limit;
    return query;
}

cs::SceneReadRequest scene_read_request(const SceneHarness& h, PrincipalId reader,
                                        sc::SceneId scene) {
    cs::SceneReadRequest request;
    request.key = scene_key(h, scene);
    request.reader = reader;
    return request;
}

cs::SceneParticipantListRequest scene_participant_list_request(
    const SceneHarness& h, PrincipalId reader, sc::SceneId scene) {
    cs::SceneParticipantListRequest request;
    request.key = scene_key(h, scene);
    request.reader = reader;
    return request;
}

cs::ScenePresenceListRequest scene_presence_list_request(
    const SceneHarness& h, PrincipalId reader, sc::SceneId scene) {
    cs::ScenePresenceListRequest request;
    request.key = scene_key(h, scene);
    request.reader = reader;
    return request;
}

cs::SceneVisitorListRequest scene_visitor_list_request(
    const SceneHarness& h, PrincipalId reader, sc::SceneId scene) {
    cs::SceneVisitorListRequest request;
    request.key = scene_key(h, scene);
    request.reader = reader;
    return request;
}

cs::SceneMessageReadRequest scene_message_read_request(const SceneHarness& h, PrincipalId reader,
                                                       sc::SceneId scene,
                                                       std::uint64_t after_seq,
                                                       std::uint32_t limit,
                                                       std::uint32_t max_bytes) {
    cs::SceneMessageReadRequest request;
    request.key = scene_key(h, scene);
    request.reader = reader;
    request.after_seq = after_seq;
    request.limit = limit;
    request.max_bytes = max_bytes;
    return request;
}

cs::PublishWorldRoleRequest publish_world_role_request(SceneHarness& h, PrincipalId actor,
                                                       CommandId command, std::string role_name,
                                                       w::PermissionMask permissions,
                                                       std::uint8_t max_delegation_depth) {
    cs::PublishWorldRoleRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.role_name = std::move(role_name);
    request.permissions = permissions;
    request.max_delegation_depth = max_delegation_depth;
    return request;
}

cs::IssueWorldGrantRequest issue_world_grant_request(SceneHarness& h, PrincipalId actor,
                                                     CommandId command, PrincipalId principal,
                                                     std::string role_name) {
    cs::IssueWorldGrantRequest request;
    request.world = h.key;
    request.actor = actor;
    request.command = command;
    request.principal = principal;
    request.role_name = std::move(role_name);
    return request;
}

cs::WorldCommandResult require_committed(const cs::WorldCommandOutcome& outcome,
                                         const char* what) {
    if (const auto* committed = std::get_if<cs::WorldCommandResult>(&outcome)) return *committed;
    if (const auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        FAIL(what << " rejected: " << rejected->reason.code << " / "
                  << rejected->reason.message);
    }
    if (const auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
        FAIL(what << " unknown: " << unknown->observation_error.code << " / "
                  << unknown->observation_error.message);
    }
    FAIL("unexpected world command outcome");
    std::abort();
}

std::string require_rejected(const cs::WorldCommandOutcome& outcome, const char* what) {
    if (const auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        return rejected->reason.code;
    }
    if (const auto* committed = std::get_if<cs::WorldCommandResult>(&outcome)) {
        FAIL(what << " unexpectedly committed at head=" << committed->version.head.value);
    }
    if (const auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
        FAIL(what << " unknown: " << unknown->observation_error.code);
    }
    FAIL("unexpected world command outcome");
    std::abort();
}

template <class ResultT, class Outcome>
ResultT require_variant_ok(const Outcome& outcome, const char* what, const char* kind) {
    if (const auto* value = std::get_if<ResultT>(&outcome)) return *value;
    if (const auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        FAIL(what << " " << kind << " rejected: " << rejected->reason.code << " / "
                  << rejected->reason.message);
    }
    if (const auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
        FAIL(what << " " << kind << " unknown: " << unknown->observation_error.code << " / "
                  << unknown->observation_error.message);
    }
    FAIL("unexpected " << kind << " outcome");
    std::abort();
}

template <class ResultT, class Outcome>
std::string require_variant_rejected(const Outcome& outcome, const char* what,
                                     const char* kind) {
    if (const auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        return rejected->reason.code;
    }
    if (std::get_if<ResultT>(&outcome) != nullptr) {
        FAIL(what << " " << kind << " unexpectedly committed");
    }
    if (const auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
        FAIL(what << " " << kind << " unknown: " << unknown->observation_error.code);
    }
    FAIL("unexpected " << kind << " outcome");
    std::abort();
}

template <class T>
const T& require_ok(const Result<T>& result, const char* what) {
    if (!result) FAIL(what << " failed: " << result.error().code << " / " << result.error().message);
    return *result;
}

template <class T>
std::string require_read_rejected(const Result<T>& result, const char* what) {
    if (result) FAIL(what << " unexpectedly succeeded");
    return result.error().code;
}

void expect_code_contains(std::string_view code, std::string_view needle, const char* what) {
    INFO(what << " error code: " << code);
    CHECK(code.find(needle) != std::string_view::npos);
}

void expect_lifecycle_rejected(std::string_view code, const char* what) {
    INFO(what << " error code: " << code);
    CHECK((code.find("lifecycle_denied") != std::string_view::npos ||
           code.find("invalid_lifecycle") != std::string_view::npos));
}

void expect_duplicate_scene_code(std::string_view code, const char* what) {
    INFO(what << " error code: " << code);
    CHECK((code.find("exists") != std::string_view::npos ||
           code.find("identity_conflict") != std::string_view::npos ||
           code.find("version_conflict") != std::string_view::npos));
}

const sc::SceneVisitorGrantView* find_visitor(const sc::SceneVisitorPage& page,
                                               sc::SceneVisitorGrantId id) {
    for (const auto& view : page.visitors) {
        if (view.id == id) return &view;
    }
    return nullptr;
}

const sc::SceneParticipantView* find_participant(const sc::SceneParticipantPage& page,
                                                 PrincipalId principal) {
    for (const auto& view : page.participants) {
        if (view.principal == principal) return &view;
    }
    return nullptr;
}

const sc::ScenePresenceView* find_presence(const sc::ScenePresencePage& page,
                                           PrincipalId principal) {
    for (const auto& view : page.presence) {
        if (view.principal == principal) return &view;
    }
    return nullptr;
}

struct HeartbeatObservation {
    bool present{};
    std::string code;
    std::uint64_t generation{};
    bool replayed{};
};

HeartbeatObservation observe_heartbeat(
    const std::variant<sc::ScenePresenceResult, cell::NotCommitted, cell::UnknownCommit>& outcome) {
    HeartbeatObservation observation;
    if (const auto* present = std::get_if<sc::ScenePresenceResult>(&outcome)) {
        observation.present = true;
        observation.replayed = present->replayed;
        observation.generation = present->presence.generation;
        return observation;
    }
    if (const auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
        observation.code = rejected->reason.code;
        return observation;
    }
    if (const auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
        observation.code = unknown->observation_error.code;
        return observation;
    }
    observation.code = "unexpected_variant";
    return observation;
}

} // namespace

TEST_CASE("Scene PG control plane creates replays updates and enforces lifecycle",
          "[integration][cell_pg][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene integration skipped");
    SceneHarness h{*pg};
    const auto world_created = create_world(h);
    CHECK(world_created.version.head.value == 1);

    const auto scene_a = h.new_scene();
    const auto create_cmd = h.new_command();
    const auto create_req =
        create_scene_request(h, h.owner, create_cmd, scene_a, "Main Hall", 8);
    const auto created = require_committed(h.service->create_scene(create_req),
                                           "create scene");
    CHECK_FALSE(created.replayed);
    CHECK(created.version.head.value == 2);
    CHECK(created.receipt.state == cell::CommandState::committed);
    CHECK(created.effect.kind == w::WorldEffectKind::scene_created);
    CHECK(created.effect.scene_id == scene_a);
    CHECK(created.effect.scene_title == "Main Hall");
    CHECK(created.effect.scene_capacity == 8);
    CHECK(created.effect.scene_revision == 1);
    world_pg::require_evidence(created.evidence);
    CHECK(world_pg::terminal_receipt_count(pg->conn, h.control, create_cmd) == 1);

    const auto replayed = require_committed(h.service->create_scene(create_req),
                                            "replay create scene");
    CHECK(replayed.replayed);
    CHECK(replayed.version == created.version);
    CHECK(replayed.effect == created.effect);
    CHECK(world_pg::same_receipt(replayed.receipt, created.receipt));

    auto other_command = create_req;
    other_command.command = h.new_command();
    expect_duplicate_scene_code(
        require_rejected(h.service->create_scene(other_command), "create other command"),
        "duplicate scene with different command");

    auto other_title = create_req;
    other_title.title = "Other Hall";
    expect_code_contains(
        require_rejected(h.service->create_scene(other_title), "create same command new title"),
        "identity_conflict", "create same command different title");

    const auto view = require_ok(h.service->get_scene(scene_read_request(h, h.owner, scene_a)),
                                 "get scene");
    CHECK(view.key == scene_key(h, scene_a));
    CHECK(view.title == "Main Hall");
    CHECK(view.capacity == 8);
    CHECK(view.lifecycle == cell::Lifecycle::active);
    CHECK(view.revision == 1);
    CHECK(view.next_message_seq == 0);
    CHECK(view.created_by == h.owner);
    CHECK(view.updated_by == h.owner);
    CHECK(view.created_at.value > 0);
    CHECK(view.updated_at.value >= view.created_at.value);

    const auto listed = require_ok(
        h.service->list_scenes(cs::SceneListRequest{h.key, h.owner}), "list scenes");
    REQUIRE(listed.scenes.size() == 1);
    CHECK(listed.scenes[0] == view);
    CHECK_FALSE(listed.truncated);

    const auto outsider = h.new_principal();
    expect_code_contains(
        require_read_rejected(h.service->get_scene(scene_read_request(h, outsider, scene_a)),
                              "outsider get scene"),
        "permission_denied", "outsider get scene");
    expect_code_contains(
        require_read_rejected(
            h.service->list_scenes(cs::SceneListRequest{h.key, outsider}), "outsider list"),
        "permission_denied", "outsider list scenes");
    expect_code_contains(
        require_read_rejected(
            h.service->list_scene_visitors(scene_visitor_list_request(h, outsider, scene_a)),
            "outsider list visitors"),
        "permission_denied", "outsider list visitors");

    const auto missing_scene = h.new_scene();
    expect_code_contains(
        require_read_rejected(
            h.service->get_scene(scene_read_request(h, h.owner, missing_scene)),
            "missing scene get"),
        "not_found", "get missing scene");
    expect_code_contains(
        require_rejected(
            h.service->update_scene(update_scene_request(
                h, h.owner, h.new_command(), missing_scene, "Missing", 4, 1)),
            "update missing scene"),
        "not_found", "update missing scene");

    const auto update_cmd = h.new_command();
    const auto update_req =
        update_scene_request(h, h.owner, update_cmd, scene_a, "Renamed Hall", 16, 1);
    const auto updated = require_committed(h.service->update_scene(update_req),
                                           "update scene");
    CHECK_FALSE(updated.replayed);
    CHECK(updated.version.head.value == 3);
    CHECK(updated.effect.kind == w::WorldEffectKind::scene_updated);
    CHECK(updated.effect.scene_id == scene_a);
    CHECK(updated.effect.scene_title == "Renamed Hall");
    CHECK(updated.effect.scene_capacity == 16);
    CHECK(updated.effect.scene_revision == 2);
    CHECK(world_pg::terminal_receipt_count(pg->conn, h.control, update_cmd) == 1);

    const auto replayed_update = require_committed(h.service->update_scene(update_req),
                                                   "replay update scene");
    CHECK(replayed_update.replayed);
    CHECK(replayed_update.version == updated.version);
    CHECK(replayed_update.effect == updated.effect);
    CHECK(world_pg::same_receipt(replayed_update.receipt, updated.receipt));

    const auto stale_update =
        update_scene_request(h, h.owner, h.new_command(), scene_a, "Stale Hall", 4, 1);
    expect_code_contains(
        require_rejected(h.service->update_scene(stale_update), "stale expected revision"),
        "version_conflict", "update with stale expected_revision");

    auto update_conflict = update_req;
    update_conflict.title = "Different title";
    expect_code_contains(
        require_rejected(h.service->update_scene(update_conflict), "update digest conflict"),
        "identity_conflict", "update same command different title");

    const auto view_updated = require_ok(
        h.service->get_scene(scene_read_request(h, h.owner, scene_a)), "get updated scene");
    CHECK(view_updated.title == "Renamed Hall");
    CHECK(view_updated.capacity == 16);
    CHECK(view_updated.revision == 2);
    CHECK(view_updated.updated_by == h.owner);
    CHECK(view_updated.updated_at.value >= view_updated.created_at.value);

    const auto freeze_cmd = h.new_command();
    const auto frozen = require_committed(
        h.service->set_scene_lifecycle(scene_lifecycle_request(
            h, h.owner, freeze_cmd, scene_a, cell::Lifecycle::frozen)),
        "freeze scene");
    CHECK(frozen.version.head.value == 4);
    CHECK(frozen.effect.kind == w::WorldEffectKind::scene_lifecycle_changed);
    CHECK(frozen.effect.scene_id == scene_a);
    CHECK(frozen.effect.lifecycle == cell::Lifecycle::frozen);
    CHECK(require_ok(h.service->get_scene(scene_read_request(h, h.owner, scene_a)),
                     "get frozen scene").lifecycle == cell::Lifecycle::frozen);

    expect_code_contains(
        require_rejected(
            h.service->update_scene(update_scene_request(
                h, h.owner, h.new_command(), scene_a, "Frozen Edit", 8, 2)),
            "update frozen scene"),
        "lifecycle_denied", "update frozen scene");

    const auto unfreeze_cmd = h.new_command();
    const auto active = require_committed(
        h.service->set_scene_lifecycle(scene_lifecycle_request(
            h, h.owner, unfreeze_cmd, scene_a, cell::Lifecycle::active)),
        "unfreeze scene");
    CHECK(active.version.head.value == 5);
    CHECK(active.effect.kind == w::WorldEffectKind::scene_lifecycle_changed);
    CHECK(active.effect.lifecycle == cell::Lifecycle::active);

    const auto update2_cmd = h.new_command();
    const auto updated2 = require_committed(
        h.service->update_scene(update_scene_request(
            h, h.owner, update2_cmd, scene_a, "Active Hall", 32, 2)),
        "update after unfreeze");
    CHECK(updated2.version.head.value == 6);
    CHECK(updated2.effect.kind == w::WorldEffectKind::scene_updated);
    CHECK(updated2.effect.scene_id == scene_a);
    CHECK(updated2.effect.scene_title == "Active Hall");
    CHECK(updated2.effect.scene_capacity == 32);
    CHECK(updated2.effect.scene_revision == 3);

    const auto archive_cmd = h.new_command();
    const auto archived = require_committed(
        h.service->set_scene_lifecycle(scene_lifecycle_request(
            h, h.owner, archive_cmd, scene_a, cell::Lifecycle::archived)),
        "archive scene");
    CHECK(archived.version.head.value == 7);
    CHECK(archived.effect.kind == w::WorldEffectKind::scene_lifecycle_changed);
    CHECK(archived.effect.scene_id == scene_a);
    CHECK(archived.effect.lifecycle == cell::Lifecycle::archived);
    const auto archived_view = require_ok(
        h.service->get_scene(scene_read_request(h, h.owner, scene_a)), "get archived scene");
    CHECK(archived_view.lifecycle == cell::Lifecycle::archived);
    CHECK(archived_view.title == "Active Hall");
    CHECK(archived_view.capacity == 32);
    CHECK(archived_view.revision == 3);

    expect_code_contains(
        require_rejected(
            h.service->update_scene(update_scene_request(
                h, h.owner, h.new_command(), scene_a, "Archived Edit", 8, 3)),
            "update archived scene"),
        "lifecycle_denied", "update archived scene");
    expect_lifecycle_rejected(
        require_rejected(
            h.service->set_scene_lifecycle(scene_lifecycle_request(
                h, h.owner, h.new_command(), scene_a, cell::Lifecycle::active)),
            "archived to active"),
        "resurrect archived scene");
    const auto enter_archived = h.service->enter_scene(
        enter_scene_request(h, h.owner, h.new_command(), scene_a, 1000));
    expect_code_contains(
        require_variant_rejected<sc::ScenePresenceResult>(
            enter_archived, "enter archived scene", "presence"),
        "lifecycle_denied", "enter archived scene");

    CHECK(world_pg::fact_count(pg->conn, h.control) == 7);
    const auto world_final = require_ok(
        h.service->get_world(cs::WorldReadRequest{h.key, h.owner}), "get world final");
    CHECK(world_final.version.head.value == 7);

    auto restarted = pg->make_service();
    const auto restarted_scene = require_ok(
        restarted->get_scene(scene_read_request(h, h.owner, scene_a)),
        "restarted get archived scene");
    CHECK(restarted_scene == archived_view);
    const auto restarted_scenes = require_ok(
        restarted->list_scenes(cs::SceneListRequest{h.key, h.owner}),
        "restarted list scenes");
    REQUIRE(restarted_scenes.scenes.size() == 1);
    CHECK(restarted_scenes.scenes[0] == archived_view);
    CHECK_FALSE(restarted_scenes.truncated);
}

TEST_CASE("Scene PG presence leases enforce capacity heartbeat generations and concurrency",
          "[integration][cell_pg][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene integration skipped");
    SceneHarness h{*pg};
    create_world(h);

    require_committed(
        h.service->publish_world_role(publish_world_role_request(
            h, h.owner, h.new_command(), "player",
            w::perm_read_world | w::perm_enter_scene, 0)),
        "publish player role");
    const auto member = h.new_principal();
    require_committed(
        h.service->issue_world_grant(issue_world_grant_request(
            h, h.owner, h.new_command(), member, "player")),
        "grant player role to member");

    const auto scene_a = h.new_scene();
    require_committed(
        h.service->create_scene(create_scene_request(
            h, h.owner, h.new_command(), scene_a, "Solo Room", 1)),
        "create capacity-1 scene");

    const auto facts_after_control = world_pg::fact_count(pg->conn, h.control);
    REQUIRE(facts_after_control == 4);
    const auto world_head_before = require_ok(
        h.service->get_world(cs::WorldReadRequest{h.key, h.owner}), "world before presence").version;

    const auto owner_enter_req =
        enter_scene_request(h, h.owner, h.new_command(), scene_a, 30000);
    const auto owner_entered = require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(owner_enter_req), "owner enter", "presence");
    CHECK_FALSE(owner_entered.replayed);
    CHECK(owner_entered.presence.key == scene_key(h, scene_a));
    CHECK(owner_entered.presence.principal == h.owner);
    CHECK(owner_entered.presence.generation == 1);
    CHECK(owner_entered.presence.last_heartbeat_at.value > 0);
    CHECK(owner_entered.presence.expires_at.value >
          owner_entered.presence.last_heartbeat_at.value);
    const auto owner_ttl =
        owner_entered.presence.expires_at.value - owner_entered.presence.last_heartbeat_at.value;
    CHECK(owner_ttl >= 30000);
    CHECK(owner_ttl <= 32000);

    const auto owner_entered_replay = require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(owner_enter_req), "owner enter replay", "presence");
    CHECK(owner_entered_replay.replayed);
    CHECK(owner_entered_replay.presence == owner_entered.presence);

    expect_code_contains(
        require_variant_rejected<sc::ScenePresenceResult>(
            h.service->enter_scene(enter_scene_request(
                h, h.owner, h.new_command(), scene_a, 30000)),
            "re-enter while present", "presence"),
        "already_present", "re-enter while present");

    expect_code_contains(
        require_variant_rejected<sc::ScenePresenceResult>(
            h.service->enter_scene(enter_scene_request(
                h, member, h.new_command(), scene_a, 30000)),
            "member enter full scene", "presence"),
        "capacity_exceeded", "member enter at capacity");

    const auto owner_leave_req =
        leave_scene_request(h, h.owner, h.new_command(), scene_a);
    const auto owner_left = require_variant_ok<sc::SceneLeaveResult>(
        h.service->leave_scene(owner_leave_req), "owner leave", "leave");
    CHECK_FALSE(owner_left.replayed);
    const auto owner_left_replay = require_variant_ok<sc::SceneLeaveResult>(
        h.service->leave_scene(owner_leave_req), "owner leave replay", "leave");
    CHECK(owner_left_replay.replayed);
    expect_code_contains(
        require_variant_rejected<sc::SceneLeaveResult>(
            h.service->leave_scene(leave_scene_request(
                h, h.owner, h.new_command(), scene_a)),
            "leave after left", "leave"),
        "not_present", "leave when not present");

    const auto participants_after_leave = require_ok(
        h.service->list_scene_participants(scene_participant_list_request(h, h.owner, scene_a)),
        "participants after leave");
    const auto* owner_participant = find_participant(participants_after_leave, h.owner);
    REQUIRE(owner_participant != nullptr);
    CHECK_FALSE(owner_participant->present);
    CHECK(owner_participant->left_at.has_value());
    CHECK_FALSE(owner_participant->presence.has_value());
    CHECK(require_ok(h.service->list_scene_presence(
                         scene_presence_list_request(h, h.owner, scene_a)),
                     "presence after leave")
              .presence.empty());

    const auto member_enter_req =
        enter_scene_request(h, member, h.new_command(), scene_a, 30000);
    const auto member_entered = require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(member_enter_req), "member enter", "presence");
    CHECK_FALSE(member_entered.replayed);
    CHECK(member_entered.presence.principal == member);
    CHECK(member_entered.presence.generation == 1);

    const auto presences = require_ok(
        h.service->list_scene_presence(scene_presence_list_request(h, h.owner, scene_a)),
        "list presence member");
    REQUIRE(presences.presence.size() == 1);
    CHECK(presences.presence[0].principal == member);
    CHECK(presences.presence[0].generation == 1);
    const auto* member_presence = find_presence(presences, member);
    REQUIRE(member_presence != nullptr);
    CHECK(member_presence->expires_at.value > member_presence->last_heartbeat_at.value);

    const auto heartbeat_req =
        heartbeat_scene_request(h, member, h.new_command(), scene_a, 1, 30000);
    const auto heartbeat = require_variant_ok<sc::ScenePresenceResult>(
        h.service->heartbeat_scene(heartbeat_req), "heartbeat", "presence");
    CHECK_FALSE(heartbeat.replayed);
    CHECK(heartbeat.presence.principal == member);
    CHECK(heartbeat.presence.generation == 2);
    CHECK(heartbeat.presence.last_heartbeat_at.value >=
          member_entered.presence.last_heartbeat_at.value);
    CHECK(heartbeat.presence.expires_at.value > heartbeat.presence.last_heartbeat_at.value);

    const auto heartbeat_replay = require_variant_ok<sc::ScenePresenceResult>(
        h.service->heartbeat_scene(heartbeat_req), "heartbeat replay", "presence");
    CHECK(heartbeat_replay.replayed);
    CHECK(heartbeat_replay.presence == heartbeat.presence);

    expect_code_contains(
        require_variant_rejected<sc::ScenePresenceResult>(
            h.service->heartbeat_scene(heartbeat_scene_request(
                h, member, h.new_command(), scene_a, 1, 30000)),
            "stale heartbeat", "presence"),
        "stale_lease", "stale heartbeat generation");

    auto second_service = h.pg.make_service();
    const auto concurrent_one =
        heartbeat_scene_request(h, member, h.new_command(), scene_a, 2, 30000);
    const auto concurrent_two =
        heartbeat_scene_request(h, member, h.new_command(), scene_a, 2, 30000);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    HeartbeatObservation observation_one;
    HeartbeatObservation observation_two;
    std::thread first([&]() {
        ready.fetch_add(1);
        while (!go.load()) std::this_thread::yield();
        observation_one = observe_heartbeat(h.service->heartbeat_scene(concurrent_one));
    });
    std::thread second([&]() {
        ready.fetch_add(1);
        while (!go.load()) std::this_thread::yield();
        observation_two = observe_heartbeat(second_service->heartbeat_scene(concurrent_two));
    });
    while (ready.load() < 2) std::this_thread::yield();
    go.store(true);
    first.join();
    second.join();

    CHECK(observation_one.present != observation_two.present);
    const auto& winner_presence = observation_one.present ? observation_one : observation_two;
    const auto& loser_presence = observation_one.present ? observation_two : observation_one;
    CHECK(winner_presence.generation == 3);
    CHECK_FALSE(winner_presence.replayed);
    expect_code_contains(loser_presence.code, "stale_lease",
                         "concurrent heartbeat loser");

    CHECK(world_pg::fact_count(pg->conn, h.control) == facts_after_control);
    const auto world_head_after = require_ok(
        h.service->get_world(cs::WorldReadRequest{h.key, h.owner}), "world after presence").version;
    CHECK(world_head_after == world_head_before);
}

TEST_CASE("Scene PG presence TTL expiry hides presence rejects heartbeat and allows re-enter",
          "[integration][cell_pg][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene integration skipped");
    SceneHarness h{*pg};
    create_world(h);
    const auto scene_a = h.new_scene();
    require_committed(
        h.service->create_scene(create_scene_request(
            h, h.owner, h.new_command(), scene_a, "Short Lease", 4)),
        "create short-lease scene");
    const auto facts_after_control = world_pg::fact_count(pg->conn, h.control);
    REQUIRE(facts_after_control == 2);

    const auto entered = require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(enter_scene_request(
            h, h.owner, h.new_command(), scene_a, 150)),
        "enter with short ttl", "presence");
    CHECK(entered.presence.generation == 1);
    const auto immediate = require_ok(
        h.service->list_scene_presence(scene_presence_list_request(h, h.owner, scene_a)),
        "presence immediately after enter");
    REQUIRE(immediate.presence.size() == 1);
    CHECK(immediate.presence[0].principal == h.owner);

    const auto participants_before = require_ok(
        h.service->list_scene_participants(scene_participant_list_request(h, h.owner, scene_a)),
        "participants before expiry");
    const auto* before_participant = find_participant(participants_before, h.owner);
    REQUIRE(before_participant != nullptr);
    CHECK(before_participant->present);
    REQUIRE(before_participant->presence.has_value());
    CHECK(before_participant->presence->generation == 1);

    cell_pg::sql(pg->conn, "SELECT pg_sleep(0.25)");

    const auto hidden = require_ok(
        h.service->list_scene_presence(scene_presence_list_request(h, h.owner, scene_a)),
        "presence after expiry");
    CHECK(hidden.presence.empty());
    const auto participants_after = require_ok(
        h.service->list_scene_participants(scene_participant_list_request(h, h.owner, scene_a)),
        "participants after expiry");
    const auto* after_participant = find_participant(participants_after, h.owner);
    REQUIRE(after_participant != nullptr);
    CHECK_FALSE(after_participant->present);
    CHECK_FALSE(after_participant->presence.has_value());

    expect_code_contains(
        require_variant_rejected<sc::ScenePresenceResult>(
            h.service->heartbeat_scene(heartbeat_scene_request(
                h, h.owner, h.new_command(), scene_a, 1, 10000)),
            "heartbeat after expiry", "presence"),
        "lease_expired", "heartbeat after lease expiry");

    const auto reentered = require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(enter_scene_request(
            h, h.owner, h.new_command(), scene_a, 10000)),
        "re-enter after expiry", "presence");
    CHECK_FALSE(reentered.replayed);
    CHECK(reentered.presence.principal == h.owner);
    CHECK(reentered.presence.generation >= 1);
    CHECK(reentered.presence.last_heartbeat_at.value >=
          entered.presence.last_heartbeat_at.value);

    const auto visible_again = require_ok(
        h.service->list_scene_presence(scene_presence_list_request(h, h.owner, scene_a)),
        "presence after re-enter");
    REQUIRE(visible_again.presence.size() == 1);
    CHECK(visible_again.presence[0].principal == h.owner);
    const auto heartbeat_again = require_variant_ok<sc::ScenePresenceResult>(
        h.service->heartbeat_scene(heartbeat_scene_request(
            h, h.owner, h.new_command(), scene_a,
            reentered.presence.generation, 10000)),
        "heartbeat after re-enter", "presence");
    CHECK(heartbeat_again.presence.generation == reentered.presence.generation + 1);
    CHECK(world_pg::fact_count(pg->conn, h.control) == facts_after_control);
}

TEST_CASE("Scene PG visitor grants isolate scenes enforce permissions expiry and revocation",
          "[integration][cell_pg][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene integration skipped");
    SceneHarness h{*pg};
    create_world(h);
    const auto scene_a = h.new_scene();
    const auto scene_b = h.new_scene();
    require_committed(
        h.service->create_scene(create_scene_request(
            h, h.owner, h.new_command(), scene_a, "Scene A", 8)),
        "create scene A");
    require_committed(
        h.service->create_scene(create_scene_request(
            h, h.owner, h.new_command(), scene_b, "Scene B", 8)),
        "create scene B");

    const auto visitor = h.new_principal();
    const auto guest = h.new_principal();

    expect_code_contains(
        require_read_rejected(
            h.service->get_scene(scene_read_request(h, visitor, scene_a)),
            "visitor get before grant"),
        "permission_denied", "visitor get scene before grant");
    expect_code_contains(
        require_read_rejected(
            h.service->list_scenes(cs::SceneListRequest{h.key, visitor}),
            "visitor list before grant"),
        "permission_denied", "visitor list scenes before grant");
    expect_code_contains(
        require_read_rejected(
            h.service->list_scene_messages(scene_message_read_request(
                h, visitor, scene_a, 0, 64, 64 * 1024)),
            "visitor messages before grant"),
        "permission_denied", "visitor list messages before grant");
    expect_code_contains(
        require_variant_rejected<sc::ScenePresenceResult>(
            h.service->enter_scene(enter_scene_request(
                h, visitor, h.new_command(), scene_a, 1000)),
            "visitor enter before grant", "presence"),
        "permission_denied", "visitor enter before grant");

    const auto grant_view_req = grant_scene_visitor_request(
        h, h.owner, h.new_command(), scene_a, visitor, sc::scene_perm_view);
    const auto granted_view = require_committed(
        h.service->grant_scene_visitor(grant_view_req), "grant view-only visitor");
    CHECK(granted_view.effect.kind == w::WorldEffectKind::scene_visitor_granted);
    CHECK(granted_view.effect.scene_id == scene_a);
    CHECK_FALSE(granted_view.effect.scene_grant_id.is_nil());
    CHECK(granted_view.effect.scene_permissions == sc::scene_perm_view);
    CHECK_FALSE(granted_view.effect.scene_expires_at.has_value());
    const auto view_grant_id = granted_view.effect.scene_grant_id;
    const auto granted_view_replay = require_committed(
        h.service->grant_scene_visitor(grant_view_req), "replay view-only grant");
    CHECK(granted_view_replay.replayed);
    CHECK(granted_view_replay.effect == granted_view.effect);
    CHECK(world_pg::same_receipt(granted_view_replay.receipt, granted_view.receipt));

    const auto visitors_one = require_ok(
        h.service->list_scene_visitors(scene_visitor_list_request(h, h.owner, scene_a)),
        "list visitors one");
    REQUIRE(visitors_one.visitors.size() == 1);
    const auto& view_grant = visitors_one.visitors[0];
    CHECK(view_grant.id == view_grant_id);
    CHECK(view_grant.key == scene_key(h, scene_a));
    CHECK(view_grant.principal == visitor);
    CHECK(view_grant.permissions == sc::scene_perm_view);
    CHECK(view_grant.issued_by == h.owner);
    CHECK(view_grant.issued_at.value > 0);
    CHECK_FALSE(view_grant.expires_at.has_value());
    CHECK_FALSE(view_grant.revoked_at.has_value());

    const auto visitor_scene = require_ok(
        h.service->get_scene(scene_read_request(h, visitor, scene_a)),
        "view-only get A");
    CHECK(visitor_scene.key == scene_key(h, scene_a));
    const auto visitor_messages = require_ok(
        h.service->list_scene_messages(scene_message_read_request(
            h, visitor, scene_a, 0, 64, 64 * 1024)),
        "view-only list messages A");
    CHECK(visitor_messages.messages.empty());
    expect_code_contains(
        require_read_rejected(
            h.service->get_scene(scene_read_request(h, visitor, scene_b)),
            "view-only get B"),
        "permission_denied", "visitor denied other scene");
    expect_code_contains(
        require_read_rejected(
            h.service->list_scenes(cs::SceneListRequest{h.key, visitor}),
            "view-only list scenes"),
        "permission_denied", "visitor denied scene listing");
    expect_code_contains(
        require_read_rejected(
            h.service->list_scene_visitors(scene_visitor_list_request(h, visitor, scene_a)),
            "view-only list visitors"),
        "permission_denied", "visitor denied admin visitor listing");
    expect_code_contains(
        require_variant_rejected<sc::ScenePresenceResult>(
            h.service->enter_scene(enter_scene_request(
                h, visitor, h.new_command(), scene_a, 1000)),
            "view-only enter", "presence"),
        "permission_denied", "view-only cannot enter");
    expect_code_contains(
        require_variant_rejected<sc::SceneMessageResult>(
            h.service->send_scene_message(send_scene_message_request(
                h, visitor, h.new_command(), scene_a, "view only")),
            "view-only speak", "message"),
        "permission_denied", "view-only cannot speak");

    const auto now_ms = world_pg::wall_now(pg->conn);
    const auto guest_expires = cell::UnixMillis{now_ms + 500};
    const auto grant_guest_req = grant_scene_visitor_request(
        h, h.owner, h.new_command(), scene_a, guest, sc::scene_all_permissions,
        guest_expires);
    const auto granted_guest = require_committed(
        h.service->grant_scene_visitor(grant_guest_req), "grant full visitor");
    CHECK(granted_guest.effect.kind == w::WorldEffectKind::scene_visitor_granted);
    CHECK(granted_guest.effect.scene_id == scene_a);
    CHECK_FALSE(granted_guest.effect.scene_grant_id.is_nil());
    CHECK(granted_guest.effect.scene_permissions == sc::scene_all_permissions);
    REQUIRE(granted_guest.effect.scene_expires_at.has_value());
    CHECK(granted_guest.effect.scene_expires_at->value == guest_expires.value);
    const auto guest_grant_id = granted_guest.effect.scene_grant_id;

    const auto visitors_two = require_ok(
        h.service->list_scene_visitors(scene_visitor_list_request(h, h.owner, scene_a)),
        "list visitors two");
    REQUIRE(visitors_two.visitors.size() == 2);
    const auto* guest_grant = find_visitor(visitors_two, guest_grant_id);
    REQUIRE(guest_grant != nullptr);
    CHECK(guest_grant->principal == guest);
    CHECK(guest_grant->permissions == sc::scene_all_permissions);
    REQUIRE(guest_grant->expires_at.has_value());
    CHECK(guest_grant->expires_at->value == guest_expires.value);
    CHECK_FALSE(guest_grant->revoked_at.has_value());

    const auto facts_before_data = world_pg::fact_count(pg->conn, h.control);
    REQUIRE(facts_before_data == 5);

    const auto guest_entered = require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(enter_scene_request(
            h, guest, h.new_command(), scene_a, 10000)),
        "guest enter", "presence");
    CHECK_FALSE(guest_entered.replayed);
    CHECK(guest_entered.presence.principal == guest);
    CHECK(guest_entered.presence.generation == 1);

    const auto guest_message = require_variant_ok<sc::SceneMessageResult>(
        h.service->send_scene_message(send_scene_message_request(
            h, guest, h.new_command(), scene_a, "hello from guest")),
        "guest speak", "message");
    CHECK_FALSE(guest_message.replayed);
    CHECK(guest_message.message.seq == 1);
    CHECK(guest_message.message.sender == guest);
    CHECK(guest_message.message.body == world_pg::bytes_of("hello from guest"));

    const auto guest_left = require_variant_ok<sc::SceneLeaveResult>(
        h.service->leave_scene(leave_scene_request(
            h, guest, h.new_command(), scene_a)),
        "guest leave", "leave");
    CHECK_FALSE(guest_left.replayed);

    const auto guest_page = require_ok(
        h.service->list_scene_messages(scene_message_read_request(
            h, guest, scene_a, 0, 64, 64 * 1024)),
        "guest list messages");
    REQUIRE(guest_page.messages.size() == 1);
    CHECK(guest_page.messages[0] == guest_message.message);
    CHECK(world_pg::fact_count(pg->conn, h.control) == facts_before_data);

    cell_pg::sql(pg->conn, "SELECT pg_sleep(0.65)");

    expect_code_contains(
        require_read_rejected(
            h.service->get_scene(scene_read_request(h, guest, scene_a)),
            "expired guest get A"),
        "permission_denied", "expired visitor get scene");
    expect_code_contains(
        require_read_rejected(
            h.service->list_scene_messages(scene_message_read_request(
                h, guest, scene_a, 0, 64, 64 * 1024)),
            "expired guest messages"),
        "permission_denied", "expired visitor list messages");
    expect_code_contains(
        require_variant_rejected<sc::ScenePresenceResult>(
            h.service->enter_scene(enter_scene_request(
                h, guest, h.new_command(), scene_a, 1000)),
            "expired guest enter", "presence"),
        "permission_denied", "expired visitor enter");

    CHECK(require_ok(
              h.service->get_scene(scene_read_request(h, visitor, scene_a)),
              "view-only still active")
              .key == scene_key(h, scene_a));

    const auto revoke_req = revoke_scene_visitor_request(
        h, h.owner, h.new_command(), scene_a, view_grant_id);
    const auto revoked = require_committed(
        h.service->revoke_scene_visitor(revoke_req), "revoke view-only grant");
    CHECK(revoked.effect.kind == w::WorldEffectKind::scene_visitor_revoked);
    CHECK(revoked.effect.scene_id == scene_a);
    CHECK(revoked.effect.scene_grant_id == view_grant_id);
    const auto revoked_replay = require_committed(
        h.service->revoke_scene_visitor(revoke_req), "replay revoke");
    CHECK(revoked_replay.replayed);
    CHECK(revoked_replay.effect == revoked.effect);
    CHECK(world_pg::same_receipt(revoked_replay.receipt, revoked.receipt));

    expect_code_contains(
        require_read_rejected(
            h.service->get_scene(scene_read_request(h, visitor, scene_a)),
            "revoked visitor get"),
        "permission_denied", "revoked visitor get scene");
    expect_code_contains(
        require_variant_rejected<sc::ScenePresenceResult>(
            h.service->enter_scene(enter_scene_request(
                h, visitor, h.new_command(), scene_a, 1000)),
            "revoked visitor enter", "presence"),
        "permission_denied", "revoked visitor enter");

    cell_pg::Args grant_args;
    grant_args.id(h.control.tenant);
    grant_args.id(h.key.world);
    grant_args.id(view_grant_id);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.scene_visitor_grants "
        "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3 "
        "AND revoked_at_ms IS NOT NULL", grant_args) == 1);
    const auto visitors_after = require_ok(
        h.service->list_scene_visitors(scene_visitor_list_request(h, h.owner, scene_a)),
        "list visitors after revoke");
    const auto* revoked_view = find_visitor(visitors_after, view_grant_id);
    REQUIRE(revoked_view != nullptr);
    CHECK(revoked_view->revoked_at.has_value());
    CHECK(revoked_view->revoked_at->value > 0);
    CHECK(world_pg::fact_count(pg->conn, h.control) == 6);
}

TEST_CASE("Scene PG messages sequence replay conflicts bounded paging and restart read-back",
          "[integration][cell_pg][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene integration skipped");
    SceneHarness h{*pg};
    create_world(h);
    const auto scene_a = h.new_scene();
    const auto scene_b = h.new_scene();
    const auto create_a_req = create_scene_request(
        h, h.owner, h.new_command(), scene_a, "Chat A", 8);
    require_committed(h.service->create_scene(create_a_req), "create chat scene A");
    require_committed(
        h.service->create_scene(create_scene_request(
            h, h.owner, h.new_command(), scene_b, "Chat B", 8)),
        "create chat scene B");

    const auto facts_after_control = world_pg::fact_count(pg->conn, h.control);
    REQUIRE(facts_after_control == 3);
    const auto world_before_data = require_ok(
        h.service->get_world(cs::WorldReadRequest{h.key, h.owner}), "world before messages");
    CHECK(world_before_data.version.head.value == 3);

    expect_code_contains(
        require_variant_rejected<sc::SceneMessageResult>(
            h.service->send_scene_message(send_scene_message_request(
                h, h.owner, h.new_command(), scene_a, "too early")),
            "speak without presence", "message"),
        "presence_required", "message before entering scene");

    require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(enter_scene_request(
            h, h.owner, h.new_command(), scene_a, 30000)),
        "enter A", "presence");

    const auto msg1_cmd = h.new_command();
    const auto msg1_req = send_scene_message_request(
        h, h.owner, msg1_cmd, scene_a, "first");
    const auto msg1 = require_variant_ok<sc::SceneMessageResult>(
        h.service->send_scene_message(msg1_req), "message 1", "message");
    CHECK_FALSE(msg1.replayed);
    CHECK(msg1.message.seq == 1);
    CHECK_FALSE(msg1.message.id.is_nil());
    CHECK(msg1.message.key == scene_key(h, scene_a));
    CHECK(msg1.message.sender == h.owner);
    CHECK(msg1.message.body == world_pg::bytes_of("first"));
    CHECK(msg1.message.created_at.value > 0);

    const auto msg1_replay = require_variant_ok<sc::SceneMessageResult>(
        h.service->send_scene_message(msg1_req), "message 1 replay", "message");
    CHECK(msg1_replay.replayed);
    CHECK(msg1_replay.message == msg1.message);

    expect_code_contains(
        require_variant_rejected<sc::SceneMessageResult>(
            h.service->send_scene_message(send_scene_message_request(
                h, h.owner, msg1_cmd, scene_a, "changed body")),
            "message digest conflict", "message"),
        "identity_conflict", "message same command different body");

    const std::vector<std::string_view> bodies{"second", "third", "fourth", "fifth"};
    std::uint64_t expected_seq = 2;
    for (const auto body : bodies) {
        const auto sent = require_variant_ok<sc::SceneMessageResult>(
            h.service->send_scene_message(send_scene_message_request(
                h, h.owner, h.new_command(), scene_a, body)),
            "message send", "message");
        CHECK_FALSE(sent.replayed);
        CHECK(sent.message.seq == expected_seq);
        CHECK(sent.message.body == world_pg::bytes_of(body));
        ++expected_seq;
    }

    require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(enter_scene_request(
            h, h.owner, h.new_command(), scene_b, 30000)),
        "enter B", "presence");
    const auto msg_b = require_variant_ok<sc::SceneMessageResult>(
        h.service->send_scene_message(send_scene_message_request(
            h, h.owner, h.new_command(), scene_b, "b first")),
        "message B", "message");
    CHECK(msg_b.message.seq == 1);
    CHECK(msg_b.message.key == scene_key(h, scene_b));

    const auto view_a = require_ok(
        h.service->get_scene(scene_read_request(h, h.owner, scene_a)),
        "get scene A after messages");
    CHECK(view_a.next_message_seq >= 5);
    const auto view_b = require_ok(
        h.service->get_scene(scene_read_request(h, h.owner, scene_b)),
        "get scene B after messages");
    CHECK(view_b.next_message_seq >= 1);

    const auto page1 = require_ok(
        h.service->list_scene_messages(scene_message_read_request(
            h, h.owner, scene_a, 0, 2, 64 * 1024)),
        "messages page 1");
    REQUIRE(page1.messages.size() == 2);
    CHECK(page1.messages[0].seq == 1);
    CHECK(page1.messages[1].seq == 2);
    CHECK(page1.messages[0].body == world_pg::bytes_of("first"));
    CHECK(page1.messages[1].body == world_pg::bytes_of("second"));
    CHECK(page1.more);
    CHECK(page1.upper_seq >= page1.messages.back().seq);

    const auto page2 = require_ok(
        h.service->list_scene_messages(scene_message_read_request(
            h, h.owner, scene_a, 2, 2, 64 * 1024)),
        "messages page 2");
    REQUIRE(page2.messages.size() == 2);
    CHECK(page2.messages[0].seq == 3);
    CHECK(page2.messages[1].seq == 4);
    CHECK(page2.messages[0].body == world_pg::bytes_of("third"));
    CHECK(page2.messages[1].body == world_pg::bytes_of("fourth"));
    CHECK(page2.more);
    CHECK(page2.upper_seq >= page2.messages.back().seq);

    const auto page3 = require_ok(
        h.service->list_scene_messages(scene_message_read_request(
            h, h.owner, scene_a, 4, 2, 64 * 1024)),
        "messages page 3");
    REQUIRE(page3.messages.size() == 1);
    CHECK(page3.messages[0].seq == 5);
    CHECK(page3.messages[0].body == world_pg::bytes_of("fifth"));
    CHECK_FALSE(page3.more);
    CHECK(page3.upper_seq >= 5);

    const auto page4 = require_ok(
        h.service->list_scene_messages(scene_message_read_request(
            h, h.owner, scene_a, 5, 2, 64 * 1024)),
        "messages page 4");
    CHECK(page4.messages.empty());
    CHECK_FALSE(page4.more);

    CHECK(world_pg::fact_count(pg->conn, h.control) == facts_after_control);
    const auto world_after_data = require_ok(
        h.service->get_world(cs::WorldReadRequest{h.key, h.owner}), "world after messages");
    CHECK(world_after_data.version == world_before_data.version);

    auto restarted = pg->make_service();
    const auto restart_scene = require_ok(
        restarted->get_scene(scene_read_request(h, h.owner, scene_a)),
        "restart get scene");
    CHECK(restart_scene.title == view_a.title);
    CHECK(restart_scene.capacity == view_a.capacity);
    CHECK(restart_scene.revision == view_a.revision);
    CHECK(restart_scene.next_message_seq == view_a.next_message_seq);
    const auto restart_messages = require_ok(
        restarted->list_scene_messages(scene_message_read_request(
            h, h.owner, scene_a, 0, 10, 64 * 1024)),
        "restart list messages");
    REQUIRE(restart_messages.messages.size() == 5);
    CHECK(restart_messages.messages[0] == msg1.message);
    CHECK(restart_messages.messages[4].seq == 5);
    CHECK_FALSE(restart_messages.more);
    const auto restart_replay = require_variant_ok<sc::SceneMessageResult>(
        restarted->send_scene_message(msg1_req), "restart replay message", "message");
    CHECK(restart_replay.replayed);
    CHECK(restart_replay.message == msg1.message);
    const auto restart_presence = require_ok(
        restarted->list_scene_presence(scene_presence_list_request(h, h.owner, scene_a)),
        "restart presence");
    const auto* restart_owner_presence = find_presence(restart_presence, h.owner);
    REQUIRE(restart_owner_presence != nullptr);
    CHECK(restart_owner_presence->generation == 1);
    const auto restart_scene_replay = require_committed(
        restarted->create_scene(create_a_req), "restart replay scene create");
    CHECK(restart_scene_replay.replayed);
    CHECK(restart_scene_replay.effect.scene_id == scene_a);
    CHECK(world_pg::fact_count(pg->conn, h.control) == facts_after_control);
}


TEST_CASE("Scene PG message governance hides filters and expires by retention without deleting facts",
          "[integration][cell_pg][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene integration skipped");
    SceneHarness h{*pg};
    create_world(h);
    const auto scene_a = h.new_scene();
    require_committed(
        h.service->create_scene(
            create_scene_request(h, h.owner, h.new_command(), scene_a, "Gov Hall", 8)),
        "create governance scene");
    require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(
            enter_scene_request(h, h.owner, h.new_command(), scene_a, 300000)),
        "enter governance scene", "presence");
    for (const std::string_view body : {"m1", "m2", "m3"}) {
        const auto sent = require_variant_ok<sc::SceneMessageResult>(
            h.service->send_scene_message(send_scene_message_request(
                h, h.owner, h.new_command(), scene_a, body)),
            "seed governance message", "message");
        CHECK_FALSE(sent.replayed);
    }
    const auto visitor = h.new_principal();
    const auto moderator = h.new_principal();
    const auto outsider = h.new_principal();
    require_committed(
        h.service->grant_scene_visitor(grant_scene_visitor_request(
            h, h.owner, h.new_command(), scene_a, visitor, sc::scene_perm_view)),
        "grant governance visitor view");
    require_committed(
        h.service->publish_world_role(publish_world_role_request(
            h, h.owner, h.new_command(), "moderator",
            w::perm_read_world | w::perm_moderate_scenes, 0)),
        "publish moderator role");
    require_committed(
        h.service->issue_world_grant(issue_world_grant_request(
            h, h.owner, h.new_command(), moderator, "moderator")),
        "grant moderator role");
    const auto facts_before_governance = world_pg::fact_count(pg->conn, h.control);

    auto read_request = [&](PrincipalId reader, bool include_hidden) {
        auto request =
            scene_message_read_request(h, reader, scene_a, 0, 64, 64 * 1024);
        request.include_hidden = include_hidden;
        return request;
    };

    const auto default_policy = require_ok(
        h.service->get_scene_retention(scene_retention_query(h, h.owner, scene_a)),
        "default retention policy");
    CHECK(default_policy.key == scene_key(h, scene_a));
    CHECK(default_policy.retention_ms == 0);
    CHECK(default_policy.revision == 0);
    CHECK_FALSE(default_policy.updated_by.has_value());
    CHECK_FALSE(default_policy.command.has_value());
    CHECK_FALSE(default_policy.updated_at.has_value());
    expect_code_contains(
        require_read_rejected(
            h.service->get_scene_retention(scene_retention_query(h, outsider, scene_a)),
            "outsider default retention read"),
        "permission_denied", "outsider reads retention");

    // Non-moderators cannot hide messages or change retention.
    expect_code_contains(
        require_variant_rejected<sc::SceneMessageModerationResult>(
            h.service->moderate_scene_message(moderate_scene_message_request(
                h, visitor, h.new_command(), scene_a, 2,
                sc::SceneModerationAction::hide, "spam")),
            "visitor moderate", "moderation"),
        "permission_denied", "visitor cannot moderate");
    expect_code_contains(
        require_variant_rejected<sc::SceneRetentionResult>(
            h.service->set_scene_retention(set_scene_retention_request(
                h, visitor, h.new_command(), scene_a, 100)),
            "visitor retention", "retention"),
        "permission_denied", "visitor cannot set retention");
    expect_code_contains(
        require_variant_rejected<sc::SceneMessageModerationResult>(
            h.service->moderate_scene_message(moderate_scene_message_request(
                h, outsider, h.new_command(), scene_a, 2,
                sc::SceneModerationAction::hide, "spam")),
            "outsider moderate", "moderation"),
        "permission_denied", "outsider cannot moderate");

    // Input validation happens before storage.
    {
        auto bad = moderate_scene_message_request(
            h, moderator, h.new_command(), scene_a, 0, sc::SceneModerationAction::hide);
        expect_code_contains(
            require_variant_rejected<sc::SceneMessageModerationResult>(
                h.service->moderate_scene_message(bad), "zero seq moderation", "moderation"),
            "invalid_seq", "zero seq moderation");
        bad = moderate_scene_message_request(
            h, moderator, h.new_command(), scene_a, 2, sc::SceneModerationAction::hide,
            "bad\nreason");
        expect_code_contains(
            require_variant_rejected<sc::SceneMessageModerationResult>(
                h.service->moderate_scene_message(bad), "control reason", "moderation"),
            "invalid_reason", "control reason");
        auto bad_retention = set_scene_retention_request(
            h, moderator, h.new_command(), scene_a, 99);
        expect_code_contains(
            require_variant_rejected<sc::SceneRetentionResult>(
                h.service->set_scene_retention(bad_retention), "short retention", "retention"),
            "invalid_retention", "short retention");
        bad_retention.retention_ms = sc::max_scene_message_retention_ms + 1;
        expect_code_contains(
            require_variant_rejected<sc::SceneRetentionResult>(
                h.service->set_scene_retention(bad_retention), "long retention", "retention"),
            "invalid_retention", "long retention");
    }

    // A moderator hides seq 2 with immutable audit evidence and replay/conflict semantics.
    const auto hide_command = h.new_command();
    const auto hide_request = moderate_scene_message_request(
        h, moderator, hide_command, scene_a, 2, sc::SceneModerationAction::hide, "spam");
    const auto hidden = require_variant_ok<sc::SceneMessageModerationResult>(
        h.service->moderate_scene_message(hide_request), "moderator hide", "moderation");
    CHECK_FALSE(hidden.replayed);
    CHECK(hidden.event.key == scene_key(h, scene_a));
    CHECK(hidden.event.seq == 2);
    CHECK(hidden.event.revision == 1);
    CHECK(hidden.event.action == sc::SceneModerationAction::hide);
    CHECK(hidden.event.state == sc::SceneMessageState::hidden);
    CHECK(hidden.event.reason == "spam");
    CHECK(hidden.event.actor == moderator);
    CHECK(hidden.event.command == hide_command);
    CHECK(hidden.event.created_at.value > 0);

    const auto hidden_replay = require_variant_ok<sc::SceneMessageModerationResult>(
        h.service->moderate_scene_message(hide_request), "moderator hide replay",
        "moderation");
    CHECK(hidden_replay.replayed);
    CHECK(hidden_replay.event == hidden.event);

    auto conflicting = hide_request;
    conflicting.reason = "different";
    expect_code_contains(
        require_variant_rejected<sc::SceneMessageModerationResult>(
            h.service->moderate_scene_message(conflicting), "hide conflict", "moderation"),
        "identity_conflict", "hide same command different reason");

    expect_code_contains(
        require_variant_rejected<sc::SceneMessageModerationResult>(
            h.service->moderate_scene_message(moderate_scene_message_request(
                h, moderator, h.new_command(), scene_a, 2,
                sc::SceneModerationAction::hide, "again")),
            "double hide", "moderation"),
        "moderation_conflict", "hide already hidden message");
    expect_code_contains(
        require_variant_rejected<sc::SceneMessageModerationResult>(
            h.service->moderate_scene_message(moderate_scene_message_request(
                h, moderator, h.new_command(), scene_a, 1,
                sc::SceneModerationAction::restore, "not hidden")),
            "restore visible", "moderation"),
        "moderation_conflict", "restore already visible message");

    const auto restored = require_variant_ok<sc::SceneMessageModerationResult>(
        h.service->moderate_scene_message(moderate_scene_message_request(
            h, moderator, h.new_command(), scene_a, 2,
            sc::SceneModerationAction::restore, "reviewed")),
        "moderator restore", "moderation");
    CHECK_FALSE(restored.replayed);
    CHECK(restored.event.revision == 2);
    CHECK(restored.event.action == sc::SceneModerationAction::restore);
    CHECK(restored.event.state == sc::SceneMessageState::visible);
    CHECK(restored.event.reason == "reviewed");
    const auto rehidden = require_variant_ok<sc::SceneMessageModerationResult>(
        h.service->moderate_scene_message(moderate_scene_message_request(
            h, moderator, h.new_command(), scene_a, 2,
            sc::SceneModerationAction::hide, "again")),
        "moderator hide again", "moderation");
    CHECK(rehidden.event.revision == 3);
    CHECK(rehidden.event.state == sc::SceneMessageState::hidden);

    expect_code_contains(
        require_variant_rejected<sc::SceneMessageModerationResult>(
            h.service->moderate_scene_message(moderate_scene_message_request(
                h, moderator, h.new_command(), scene_a, 99,
                sc::SceneModerationAction::hide, "missing")),
            "moderate missing message", "moderation"),
        "message_not_found", "moderate missing message");
    expect_code_contains(
        require_read_rejected(
            h.service->list_scene_message_moderation(
                scene_moderation_query(h, moderator, scene_a, 99, 0, 10)),
            "history missing message"),
        "message_not_found", "history missing message");
    CHECK(world_pg::fact_count(pg->conn, h.control) == facts_before_governance);

    // Ordinary reads hide seq 2; authorized include_hidden reads return effective state.
    const auto owner_visible = require_ok(
        h.service->list_scene_messages(read_request(h.owner, false)),
        "owner visible messages");
    REQUIRE(owner_visible.messages.size() == 2);
    CHECK(owner_visible.messages[0].seq == 1);
    CHECK(owner_visible.messages[1].seq == 3);
    CHECK(owner_visible.messages[0].state == sc::SceneMessageState::visible);
    CHECK(owner_visible.messages[1].state == sc::SceneMessageState::visible);
    CHECK_FALSE(owner_visible.more);

    const auto owner_all = require_ok(
        h.service->list_scene_messages(read_request(h.owner, true)), "owner all messages");
    REQUIRE(owner_all.messages.size() == 3);
    CHECK(owner_all.messages[0].seq == 1);
    CHECK(owner_all.messages[0].state == sc::SceneMessageState::visible);
    CHECK(owner_all.messages[1].seq == 2);
    CHECK(owner_all.messages[1].state == sc::SceneMessageState::hidden);
    CHECK(owner_all.messages[1].body == world_pg::bytes_of("m2"));
    CHECK(owner_all.messages[2].seq == 3);
    CHECK(owner_all.messages[2].state == sc::SceneMessageState::visible);

    const auto visitor_visible = require_ok(
        h.service->list_scene_messages(read_request(visitor, false)),
        "visitor visible messages");
    REQUIRE(visitor_visible.messages.size() == 2);
    CHECK(visitor_visible.messages[0].seq == 1);
    CHECK(visitor_visible.messages[1].seq == 3);
    expect_code_contains(
        require_read_rejected(
            h.service->list_scene_messages(read_request(visitor, true)),
            "visitor include hidden"),
        "permission_denied", "visitor include hidden");
    const auto moderator_all = require_ok(
        h.service->list_scene_messages(read_request(moderator, true)),
        "moderator all messages");
    REQUIRE(moderator_all.messages.size() == 3);
    CHECK(moderator_all.messages[1].state == sc::SceneMessageState::hidden);

    // Moderation audit history is ordered by revision, bounded and moderator-only.
    const auto history = require_ok(
        h.service->list_scene_message_moderation(
            scene_moderation_query(h, moderator, scene_a, 2, 0, 10)),
        "moderation history");
    REQUIRE(history.events.size() == 3);
    CHECK(history.events[0].revision == 1);
    CHECK(history.events[0].action == sc::SceneModerationAction::hide);
    CHECK(history.events[0].state == sc::SceneMessageState::hidden);
    CHECK(history.events[1].revision == 2);
    CHECK(history.events[1].action == sc::SceneModerationAction::restore);
    CHECK(history.events[1].state == sc::SceneMessageState::visible);
    CHECK(history.events[2].revision == 3);
    CHECK(history.events[2].action == sc::SceneModerationAction::hide);
    CHECK_FALSE(history.truncated);
    const auto history_first = require_ok(
        h.service->list_scene_message_moderation(
            scene_moderation_query(h, moderator, scene_a, 2, 0, 2)),
        "moderation history first page");
    REQUIRE(history_first.events.size() == 2);
    CHECK(history_first.events[0].revision == 1);
    CHECK(history_first.events[1].revision == 2);
    CHECK(history_first.truncated);
    const auto history_next = require_ok(
        h.service->list_scene_message_moderation(
            scene_moderation_query(h, moderator, scene_a, 2, 2, 2)),
        "moderation history next page");
    REQUIRE(history_next.events.size() == 1);
    CHECK(history_next.events[0].revision == 3);
    CHECK_FALSE(history_next.truncated);
    expect_code_contains(
        require_read_rejected(
            h.service->list_scene_message_moderation(
                scene_moderation_query(h, visitor, scene_a, 2, 0, 10)),
            "visitor moderation history"),
        "permission_denied", "visitor reads moderation history");
    expect_code_contains(
        require_read_rejected(
            h.service->list_scene_message_moderation(
                scene_moderation_query(h, moderator, scene_a, 2, 0, 0)),
            "zero moderation page"),
        "page_bound_invalid", "zero moderation page");

    // Retention TTL hides aged messages without touching the message rows.
    const auto retention_command = h.new_command();
    const auto retention_request = set_scene_retention_request(
        h, moderator, retention_command, scene_a, 100);
    const auto retention_set = require_variant_ok<sc::SceneRetentionResult>(
        h.service->set_scene_retention(retention_request), "set retention", "retention");
    CHECK_FALSE(retention_set.replayed);
    CHECK(retention_set.policy.key == scene_key(h, scene_a));
    CHECK(retention_set.policy.retention_ms == 100);
    CHECK(retention_set.policy.revision == 1);
    REQUIRE(retention_set.policy.updated_by.has_value());
    CHECK(*retention_set.policy.updated_by == moderator);
    REQUIRE(retention_set.policy.command.has_value());
    CHECK(*retention_set.policy.command == retention_command);
    REQUIRE(retention_set.policy.updated_at.has_value());
    CHECK(retention_set.policy.updated_at->value > 0);

    const auto retention_replay = require_variant_ok<sc::SceneRetentionResult>(
        h.service->set_scene_retention(retention_request), "replay retention", "retention");
    CHECK(retention_replay.replayed);
    CHECK(retention_replay.policy == retention_set.policy);
    auto retention_conflict = retention_request;
    retention_conflict.retention_ms = 0;
    expect_code_contains(
        require_variant_rejected<sc::SceneRetentionResult>(
            h.service->set_scene_retention(retention_conflict), "retention conflict",
            "retention"),
        "identity_conflict", "retention same command different value");

    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    const auto expired_visible = require_ok(
        h.service->list_scene_messages(read_request(h.owner, false)),
        "expired hidden from ordinary read");
    CHECK(expired_visible.messages.empty());
    CHECK_FALSE(expired_visible.more);
    const auto expired_all = require_ok(
        h.service->list_scene_messages(read_request(moderator, true)),
        "expired visible to moderator read");
    REQUIRE(expired_all.messages.size() == 3);
    CHECK(expired_all.messages[0].seq == 1);
    CHECK(expired_all.messages[0].state == sc::SceneMessageState::expired);
    CHECK(expired_all.messages[1].seq == 2);
    CHECK(expired_all.messages[1].state == sc::SceneMessageState::hidden);
    CHECK(expired_all.messages[2].seq == 3);
    CHECK(expired_all.messages[2].state == sc::SceneMessageState::expired);

    world_pg::Args scene_args;
    scene_args.id(h.key.tenant);
    scene_args.id(h.key.world);
    scene_args.id(scene_a);
    CHECK(world_pg::count_rows(
              pg->conn,
              "SELECT count(*) FROM oly_cell.scene_messages WHERE tenant_id = $1 "
              "AND world_id = $2 AND scene_id = $3",
              scene_args) == 3);
    CHECK(world_pg::count_rows(
              pg->conn,
              "SELECT count(*) FROM oly_cell.scene_message_moderation_events "
              "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3",
              scene_args) == 3);
    CHECK(world_pg::count_rows(
              pg->conn,
              "SELECT count(*) FROM oly_cell.scene_message_retention_policies "
              "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3",
              scene_args) == 1);

    // Disabling retention restores visibility for retained rows; replay of the older
    // policy command still returns its original revision.
    const auto disabled = require_variant_ok<sc::SceneRetentionResult>(
        h.service->set_scene_retention(set_scene_retention_request(
            h, h.owner, h.new_command(), scene_a, 0)),
        "disable retention", "retention");
    CHECK_FALSE(disabled.replayed);
    CHECK(disabled.policy.retention_ms == 0);
    CHECK(disabled.policy.revision == 2);
    const auto older_replay = require_variant_ok<sc::SceneRetentionResult>(
        h.service->set_scene_retention(retention_request), "replay older retention",
        "retention");
    CHECK(older_replay.replayed);
    CHECK(older_replay.policy.revision == 1);
    CHECK(older_replay.policy.retention_ms == 100);
    const auto current_policy = require_ok(
        h.service->get_scene_retention(scene_retention_query(h, h.owner, scene_a)),
        "current retention policy");
    CHECK(current_policy.retention_ms == 0);
    CHECK(current_policy.revision == 2);
    REQUIRE(current_policy.updated_by.has_value());
    CHECK(*current_policy.updated_by == h.owner);

    const auto visible_again = require_ok(
        h.service->list_scene_messages(read_request(h.owner, false)),
        "visible after retention disabled");
    REQUIRE(visible_again.messages.size() == 2);
    CHECK(visible_again.messages[0].seq == 1);
    CHECK(visible_again.messages[1].seq == 3);
    CHECK(visible_again.messages[0].state == sc::SceneMessageState::visible);
    const auto moderator_after_disable = require_ok(
        h.service->list_scene_messages(read_request(moderator, true)),
        "moderator after retention disabled");
    REQUIRE(moderator_after_disable.messages.size() == 3);
    CHECK(moderator_after_disable.messages[0].state == sc::SceneMessageState::visible);
    CHECK(moderator_after_disable.messages[1].state == sc::SceneMessageState::hidden);
    CHECK(moderator_after_disable.messages[2].state == sc::SceneMessageState::visible);

    // Frozen scenes reject governance writes but keep audit reads available.
    require_committed(
        h.service->set_scene_lifecycle(scene_lifecycle_request(
            h, h.owner, h.new_command(), scene_a, cell::Lifecycle::frozen)),
        "freeze governance scene");
    expect_lifecycle_rejected(
        require_variant_rejected<sc::SceneMessageModerationResult>(
            h.service->moderate_scene_message(moderate_scene_message_request(
                h, moderator, h.new_command(), scene_a, 2,
                sc::SceneModerationAction::restore, "frozen")),
            "moderate frozen scene", "moderation"),
        "moderate frozen scene");
    expect_lifecycle_rejected(
        require_variant_rejected<sc::SceneRetentionResult>(
            h.service->set_scene_retention(set_scene_retention_request(
                h, moderator, h.new_command(), scene_a, 500)),
            "retention frozen scene", "retention"),
        "retention frozen scene");
    CHECK(require_ok(h.service->list_scene_messages(read_request(h.owner, false)),
                     "read frozen scene messages")
              .messages.size() == 2);
    CHECK(require_ok(h.service->get_scene_retention(
                         scene_retention_query(h, h.owner, scene_a)),
                     "read frozen scene retention")
              .revision == 2);
    CHECK(require_ok(h.service->list_scene_message_moderation(
                         scene_moderation_query(h, moderator, scene_a, 2, 0, 10)),
                     "read frozen scene moderation history")
              .events.size() == 3);

    // Direct SQL cannot rewrite or delete governance evidence.
    world_pg::expect_sql_error(
        pg->conn,
        "UPDATE oly_cell.scene_message_moderation_events SET action = 'restore' "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3",
        scene_args, "scene.governance_immutable");
    world_pg::expect_sql_error(
        pg->conn,
        "DELETE FROM oly_cell.scene_message_moderation_events "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3",
        scene_args, "scene.governance_immutable");
    world_pg::expect_sql_error(
        pg->conn,
        "UPDATE oly_cell.scene_message_retention_policies SET retention_ms = 0 "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3",
        scene_args, "scene.governance_immutable");
    world_pg::expect_sql_error(
        pg->conn,
        "DELETE FROM oly_cell.scene_message_retention_policies "
        "WHERE tenant_id = $1 AND world_id = $2 AND scene_id = $3",
        scene_args, "scene.governance_immutable");
    world_pg::expect_sql_error(pg->conn,
                               "TRUNCATE oly_cell.scene_message_moderation_events",
                               "scene.truncate_denied");
    world_pg::expect_sql_error(pg->conn,
                               "TRUNCATE oly_cell.scene_message_retention_policies",
                               "scene.truncate_denied");
}

TEST_CASE("Scene PG lists scenes with bounded keyset pages and lifecycle filters",
          "[integration][cell_pg][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene integration skipped");
    SceneHarness h{*pg};
    (void)create_world(h);

    // Create scenes in ascending id order so pagination expectations are deterministic.
    std::vector<sc::SceneId> ids{h.new_scene(), h.new_scene(), h.new_scene(), h.new_scene()};
    std::sort(ids.begin(), ids.end());
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto req = create_scene_request(h, h.owner, h.new_command(), ids[i],
                                              "Page Hall " + std::to_string(i), 8);
        require_committed(h.service->create_scene(req), "create scene for listing");
    }
    require_committed(
        h.service->set_scene_lifecycle(scene_lifecycle_request(
            h, h.owner, h.new_command(), ids[1], cell::Lifecycle::frozen)),
        "freeze second scene");
    require_committed(
        h.service->set_scene_lifecycle(scene_lifecycle_request(
            h, h.owner, h.new_command(), ids[3], cell::Lifecycle::archived)),
        "archive fourth scene");

    const auto ids_of = [](const auto& page) {
        std::vector<sc::SceneId> out;
        for (const auto& view : page.scenes) out.push_back(view.key.scene);
        return out;
    };

    cs::SceneListRequest base;
    base.world = h.key;
    base.reader = h.owner;

    const auto page_of = [&](cs::SceneListRequest request) {
        return require_ok(h.service->list_scenes(request), "list scenes page");
    };
    const auto ids_in_page = [](const sc::ScenePage& page) {
        std::vector<sc::SceneId> out;
        for (const auto& view : page.scenes) out.push_back(view.key.scene);
        return out;
    };

    // Default listing returns all readable scenes sorted by scene id.
    const auto all = page_of(base);
    CHECK(ids_in_page(all) == ids);
    CHECK_FALSE(all.truncated);
    CHECK(all.scenes[0].key == scene_key(h, ids[0]));
    CHECK(all.scenes[0].title == "Page Hall 0");
    CHECK(all.scenes[1].lifecycle == cell::Lifecycle::frozen);
    CHECK(all.scenes[3].lifecycle == cell::Lifecycle::archived);

    // Keyset pagination: one lookahead row marks truncation; cursor is a scene id.
    {
        cs::SceneListRequest request = base;
        request.limit = 1;
        auto page = page_of(request);
        CHECK(ids_in_page(page) == std::vector<sc::SceneId>{ids[0]});
        CHECK(page.truncated);
        request.after_scene = ids[0];
        page = page_of(request);
        CHECK(ids_in_page(page) == std::vector<sc::SceneId>{ids[1]});
        CHECK(page.truncated);
        request.after_scene = ids[1];
        page = page_of(request);
        CHECK(ids_in_page(page) == std::vector<sc::SceneId>{ids[2]});
        CHECK(page.truncated);
        request.after_scene = ids[2];
        page = page_of(request);
        CHECK(ids_in_page(page) == std::vector<sc::SceneId>{ids[3]});
        CHECK_FALSE(page.truncated);
        request.after_scene = ids[3];
        page = page_of(request);
        CHECK(page.scenes.empty());
        CHECK_FALSE(page.truncated);
    }
    {
        cs::SceneListRequest request = base;
        request.limit = 2;
        auto page = page_of(request);
        CHECK(ids_in_page(page) == std::vector<sc::SceneId>{ids[0], ids[1]});
        CHECK(page.truncated);
        request.after_scene = ids[1];
        page = page_of(request);
        CHECK(ids_in_page(page) == std::vector<sc::SceneId>{ids[2], ids[3]});
        CHECK_FALSE(page.truncated);
    }

    // Lifecycle filter composes before pagination.
    {
        cs::SceneListRequest active = base;
        active.lifecycle = cell::Lifecycle::active;
        auto page = page_of(active);
        CHECK(ids_in_page(page) == std::vector<sc::SceneId>{ids[0], ids[2]});
        CHECK_FALSE(page.truncated);
        active.limit = 1;
        page = page_of(active);
        CHECK(ids_in_page(page) == std::vector<sc::SceneId>{ids[0]});
        CHECK(page.truncated);
        active.after_scene = ids[0];
        page = page_of(active);
        CHECK(ids_in_page(page) == std::vector<sc::SceneId>{ids[2]});
        CHECK_FALSE(page.truncated);

        cs::SceneListRequest frozen = base;
        frozen.lifecycle = cell::Lifecycle::frozen;
        page = page_of(frozen);
        CHECK(ids_in_page(page) == std::vector<sc::SceneId>{ids[1]});

        cs::SceneListRequest archived = base;
        archived.lifecycle = cell::Lifecycle::archived;
        page = page_of(archived);
        CHECK(ids_in_page(page) == std::vector<sc::SceneId>{ids[3]});
    }

    // Literal title prefix filter composes with lifecycle and keyset pagination.
    {
        cs::SceneListRequest titled = base;
        titled.title_prefix = "Page Hall 2";
        const auto exact = page_of(titled);
        CHECK(ids_in_page(exact) == std::vector<sc::SceneId>{ids[2]});
        titled.title_prefix = "Page Hall";
        titled.limit = 2;
        const auto first = page_of(titled);
        CHECK(ids_in_page(first) == std::vector<sc::SceneId>{ids[0], ids[1]});
        CHECK(first.truncated);
        titled.after_scene = ids[1];
        const auto second = page_of(titled);
        CHECK(ids_in_page(second) == std::vector<sc::SceneId>{ids[2], ids[3]});
        CHECK_FALSE(second.truncated);
        titled.lifecycle = cell::Lifecycle::active;
        titled.after_scene.reset();
        titled.limit = 64;
        CHECK(ids_in_page(page_of(titled)) == std::vector<sc::SceneId>{ids[0], ids[2]});
    }

    // Permissions still gate listing before store pagination runs.
    const auto outsider = h.new_principal();
    cs::SceneListRequest outsider_request = base;
    outsider_request.reader = outsider;
    expect_code_contains(
        require_read_rejected(h.service->list_scenes(outsider_request), "outsider list"),
        "permission_denied", "outsider list scenes");

    // Request validation fails closed in the service before reaching the store.
    auto rejected = [&](cs::SceneListRequest request, const char* label) {
        return require_read_rejected(h.service->list_scenes(request), label);
    };
    {
        cs::SceneListRequest invalid = base;
        invalid.limit = 0;
        CHECK(rejected(invalid, "list limit zero") == "cell.invalid_command");
        invalid.limit = sc::max_scene_list_limit + 1;
        CHECK(rejected(invalid, "list limit too large") == "cell.invalid_command");
        invalid.limit = sc::default_scene_list_limit;
        invalid.after_scene = sc::SceneId{};
        CHECK(rejected(invalid, "list nil after") == "cell.invalid_command");
        invalid.after_scene.reset();
        invalid.reader = PrincipalId{};
        CHECK(rejected(invalid, "list nil reader") == "cell.invalid_command");
        invalid.reader = h.owner;
        invalid.world.tenant = cell::TenantId{};
        CHECK(rejected(invalid, "list nil tenant") == "cell.invalid_command");
        invalid = base;
        invalid.title_prefix = "";
        CHECK(rejected(invalid, "list empty title prefix") == "cell.invalid_command");
        invalid.title_prefix = std::string(sc::max_scene_title_bytes + 1, 'a');
        CHECK(rejected(invalid, "list long title prefix") == "cell.invalid_command");
        invalid = base;
        invalid.lifecycle = static_cast<cell::Lifecycle>(99);
        CHECK(rejected(invalid, "list invalid lifecycle enum") == "cell.invalid_command");
    }
}

TEST_CASE("Scene PG pages participants presence and visitors with keyset cursors and filters",
          "[integration][cell_pg][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene integration skipped");
    SceneHarness h{*pg};
    create_world(h);
    require_committed(
        h.service->publish_world_role(publish_world_role_request(
            h, h.owner, h.new_command(), "player",
            w::perm_read_world | w::perm_enter_scene, 0)),
        "publish player role");
    const auto p1 = h.new_principal();
    const auto p2 = h.new_principal();
    require_committed(
        h.service->issue_world_grant(issue_world_grant_request(
            h, h.owner, h.new_command(), p1, "player")),
        "grant player to p1");
    require_committed(
        h.service->issue_world_grant(issue_world_grant_request(
            h, h.owner, h.new_command(), p2, "player")),
        "grant player to p2");
    const auto scene_a = h.new_scene();
    require_committed(
        h.service->create_scene(create_scene_request(
            h, h.owner, h.new_command(), scene_a, "Paged Room", 16)),
        "create paged scene");

    require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(enter_scene_request(
            h, h.owner, h.new_command(), scene_a, 30000)),
        "owner enter", "presence");
    require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(enter_scene_request(
            h, p1, h.new_command(), scene_a, 30000)),
        "p1 enter", "presence");
    require_variant_ok<sc::ScenePresenceResult>(
        h.service->enter_scene(enter_scene_request(
            h, p2, h.new_command(), scene_a, 30000)),
        "p2 enter", "presence");
    require_variant_ok<sc::SceneLeaveResult>(
        h.service->leave_scene(leave_scene_request(
            h, p2, h.new_command(), scene_a)),
        "p2 leave", "leave");

    const auto sorted_principals = [](std::vector<PrincipalId> ids) {
        std::sort(ids.begin(), ids.end());
        return ids;
    };
    const auto participant_ids = [](const sc::SceneParticipantPage& page) {
        std::vector<PrincipalId> ids;
        for (const auto& view : page.participants) ids.push_back(view.principal);
        return ids;
    };
    const auto presence_ids = [](const sc::ScenePresencePage& page) {
        std::vector<PrincipalId> ids;
        for (const auto& view : page.presence) ids.push_back(view.principal);
        return ids;
    };
    const auto visitor_ids = [](const sc::SceneVisitorPage& page) {
        std::vector<sc::SceneVisitorGrantId> ids;
        for (const auto& view : page.visitors) ids.push_back(view.id);
        return ids;
    };

    const auto all_principals = sorted_principals({h.owner, p1, p2});
    auto participants_request = scene_participant_list_request(h, h.owner, scene_a);
    auto participants_page = require_ok(
        h.service->list_scene_participants(participants_request), "list participants");
    REQUIRE(participants_page.participants.size() == 3);
    CHECK(participant_ids(participants_page) == all_principals);
    CHECK_FALSE(participants_page.truncated);
    const auto* p1_view = find_participant(participants_page, p1);
    REQUIRE(p1_view != nullptr);
    CHECK(p1_view->present);
    CHECK_FALSE(p1_view->left_at.has_value());
    REQUIRE(p1_view->presence.has_value());
    const auto* p2_view = find_participant(participants_page, p2);
    REQUIRE(p2_view != nullptr);
    CHECK_FALSE(p2_view->present);
    CHECK(p2_view->left_at.has_value());
    CHECK_FALSE(p2_view->presence.has_value());

    participants_request.limit = 2;
    participants_page = require_ok(
        h.service->list_scene_participants(participants_request), "participants page one");
    REQUIRE(participants_page.participants.size() == 2);
    CHECK(participant_ids(participants_page) ==
          std::vector<PrincipalId>{all_principals[0], all_principals[1]});
    CHECK(participants_page.truncated);
    participants_request.after_principal = all_principals[1];
    participants_page = require_ok(
        h.service->list_scene_participants(participants_request), "participants page two");
    REQUIRE(participants_page.participants.size() == 1);
    CHECK(participants_page.participants[0].principal == all_principals[2]);
    CHECK_FALSE(participants_page.truncated);
    participants_request.after_principal = all_principals[2];
    participants_page = require_ok(
        h.service->list_scene_participants(participants_request), "participants after end");
    CHECK(participants_page.participants.empty());
    CHECK_FALSE(participants_page.truncated);

    const auto live_presence = sorted_principals({h.owner, p1});
    auto presence_request = scene_presence_list_request(h, h.owner, scene_a);
    auto presence_page = require_ok(
        h.service->list_scene_presence(presence_request), "list presence");
    REQUIRE(presence_page.presence.size() == 2);
    CHECK(presence_ids(presence_page) == live_presence);
    CHECK_FALSE(presence_page.truncated);
    presence_request.limit = 1;
    presence_page = require_ok(
        h.service->list_scene_presence(presence_request), "presence page one");
    REQUIRE(presence_page.presence.size() == 1);
    CHECK(presence_page.presence[0].principal == live_presence[0]);
    CHECK(presence_page.truncated);
    presence_request.after_principal = live_presence[0];
    presence_page = require_ok(
        h.service->list_scene_presence(presence_request), "presence page two");
    REQUIRE(presence_page.presence.size() == 1);
    CHECK(presence_page.presence[0].principal == live_presence[1]);
    CHECK_FALSE(presence_page.truncated);

    const auto visitor_a = h.new_principal();
    const auto visitor_b = h.new_principal();
    const auto grant_a = require_committed(
        h.service->grant_scene_visitor(grant_scene_visitor_request(
            h, h.owner, h.new_command(), scene_a, visitor_a, sc::scene_perm_view)),
        "grant visitor A").effect.scene_grant_id;
    const auto expiry = world_pg::wall_now(pg->conn) + 1'500;
    const auto grant_b = require_committed(
        h.service->grant_scene_visitor(grant_scene_visitor_request(
            h, h.owner, h.new_command(), scene_a, visitor_b,
            sc::scene_perm_view | sc::scene_perm_speak,
            cell::UnixMillis{expiry})),
        "grant visitor B").effect.scene_grant_id;
    const auto grant_c = require_committed(
        h.service->grant_scene_visitor(grant_scene_visitor_request(
            h, h.owner, h.new_command(), scene_a, visitor_a, sc::scene_all_permissions)),
        "grant visitor C").effect.scene_grant_id;

    cell_pg::sql(pg->conn, "SELECT pg_sleep(1.7)");
    require_committed(
        h.service->revoke_scene_visitor(revoke_scene_visitor_request(
            h, h.owner, h.new_command(), scene_a, grant_a)),
        "revoke visitor A");

    const auto sorted_grants = [](std::vector<sc::SceneVisitorGrantId> ids) {
        std::sort(ids.begin(), ids.end());
        return ids;
    };
    auto visitors_request = scene_visitor_list_request(h, h.owner, scene_a);
    auto visitors_page = require_ok(
        h.service->list_scene_visitors(visitors_request), "list visitors");
    CHECK(visitor_ids(visitors_page) == sorted_grants({grant_a, grant_b, grant_c}));
    CHECK_FALSE(visitors_page.truncated);

    visitors_request.state = sc::SceneVisitorState::active;
    visitors_page = require_ok(
        h.service->list_scene_visitors(visitors_request), "active visitors");
    CHECK(visitor_ids(visitors_page) == std::vector<sc::SceneVisitorGrantId>{grant_c});
    visitors_request.state = sc::SceneVisitorState::expired;
    visitors_page = require_ok(
        h.service->list_scene_visitors(visitors_request), "expired visitors");
    CHECK(visitor_ids(visitors_page) == std::vector<sc::SceneVisitorGrantId>{grant_b});
    visitors_request.state = sc::SceneVisitorState::revoked;
    visitors_page = require_ok(
        h.service->list_scene_visitors(visitors_request), "revoked visitors");
    REQUIRE(visitors_page.visitors.size() == 1);
    CHECK(visitors_page.visitors[0].id == grant_a);
    CHECK(visitors_page.visitors[0].revoked_at.has_value());

    visitors_request.state = sc::SceneVisitorState::all;
    visitors_request.principal = visitor_a;
    visitors_page = require_ok(
        h.service->list_scene_visitors(visitors_request), "visitor principal filter");
    CHECK(visitor_ids(visitors_page) == sorted_grants({grant_a, grant_c}));
    visitors_request.state = sc::SceneVisitorState::active;
    visitors_page = require_ok(
        h.service->list_scene_visitors(visitors_request), "visitor principal+state");
    CHECK(visitor_ids(visitors_page) == std::vector<sc::SceneVisitorGrantId>{grant_c});

    visitors_request.state = sc::SceneVisitorState::all;
    visitors_request.principal.reset();
    const auto all_grants = sorted_grants({grant_a, grant_b, grant_c});
    visitors_request.limit = 1;
    visitors_page = require_ok(
        h.service->list_scene_visitors(visitors_request), "visitors page one");
    REQUIRE(visitors_page.visitors.size() == 1);
    CHECK(visitors_page.visitors[0].id == all_grants[0]);
    CHECK(visitors_page.truncated);
    visitors_request.after_grant = all_grants[0];
    visitors_page = require_ok(
        h.service->list_scene_visitors(visitors_request), "visitors page two");
    REQUIRE(visitors_page.visitors.size() == 1);
    CHECK(visitors_page.visitors[0].id == all_grants[1]);
    CHECK(visitors_page.truncated);
    visitors_request.after_grant = all_grants[1];
    visitors_page = require_ok(
        h.service->list_scene_visitors(visitors_request), "visitors page three");
    REQUIRE(visitors_page.visitors.size() == 1);
    CHECK(visitors_page.visitors[0].id == all_grants[2]);
    CHECK_FALSE(visitors_page.truncated);
    visitors_request.after_grant = all_grants[2];
    visitors_page = require_ok(
        h.service->list_scene_visitors(visitors_request), "visitors after end");
    CHECK(visitors_page.visitors.empty());
    CHECK_FALSE(visitors_page.truncated);

    const auto outsider = h.new_principal();
    CHECK(require_read_rejected(
              h.service->list_scene_participants(
                  scene_participant_list_request(h, outsider, scene_a)),
              "outsider participants") == "scene.permission_denied");
    CHECK(require_read_rejected(
              h.service->list_scene_presence(
                  scene_presence_list_request(h, outsider, scene_a)),
              "outsider presence") == "scene.permission_denied");
    CHECK(require_read_rejected(
              h.service->list_scene_visitors(
                  scene_visitor_list_request(h, outsider, scene_a)),
              "outsider visitors") == "scene.permission_denied");

    auto bad_participants = scene_participant_list_request(h, h.owner, scene_a);
    bad_participants.limit = 0;
    CHECK(require_read_rejected(h.service->list_scene_participants(bad_participants),
                                "participants limit zero") == "cell.invalid_command");
    bad_participants.limit = sc::max_scene_member_list_limit + 1;
    CHECK(require_read_rejected(h.service->list_scene_participants(bad_participants),
                                "participants limit big") == "cell.invalid_command");
    bad_participants.limit = sc::default_scene_member_list_limit;
    bad_participants.after_principal = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_scene_participants(bad_participants),
                                "participants nil after") == "cell.invalid_command");
    bad_participants.after_principal.reset();
    bad_participants.reader = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_scene_participants(bad_participants),
                                "participants nil reader") == "cell.invalid_command");

    auto bad_presence = scene_presence_list_request(h, h.owner, scene_a);
    bad_presence.limit = 0;
    CHECK(require_read_rejected(h.service->list_scene_presence(bad_presence),
                                "presence limit zero") == "cell.invalid_command");
    bad_presence.limit = sc::max_scene_member_list_limit + 1;
    CHECK(require_read_rejected(h.service->list_scene_presence(bad_presence),
                                "presence limit big") == "cell.invalid_command");
    bad_presence.limit = sc::default_scene_member_list_limit;
    bad_presence.after_principal = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_scene_presence(bad_presence),
                                "presence nil after") == "cell.invalid_command");
    bad_presence.after_principal.reset();
    bad_presence.reader = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_scene_presence(bad_presence),
                                "presence nil reader") == "cell.invalid_command");

    auto bad_visitors = scene_visitor_list_request(h, h.owner, scene_a);
    bad_visitors.limit = 0;
    CHECK(require_read_rejected(h.service->list_scene_visitors(bad_visitors),
                                "visitors limit zero") == "cell.invalid_command");
    bad_visitors.limit = sc::max_scene_member_list_limit + 1;
    CHECK(require_read_rejected(h.service->list_scene_visitors(bad_visitors),
                                "visitors limit big") == "cell.invalid_command");
    bad_visitors.limit = sc::default_scene_member_list_limit;
    bad_visitors.after_grant = sc::SceneVisitorGrantId{};
    CHECK(require_read_rejected(h.service->list_scene_visitors(bad_visitors),
                                "visitors nil after") == "cell.invalid_command");
    bad_visitors.after_grant.reset();
    bad_visitors.state = static_cast<sc::SceneVisitorState>(0);
    CHECK(require_read_rejected(h.service->list_scene_visitors(bad_visitors),
                                "visitors bad state") == "cell.invalid_command");
    bad_visitors.state = sc::SceneVisitorState::all;
    bad_visitors.principal = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_scene_visitors(bad_visitors),
                                "visitors nil principal") == "cell.invalid_command");
    bad_visitors.principal.reset();
    bad_visitors.reader = PrincipalId{};
    CHECK(require_read_rejected(h.service->list_scene_visitors(bad_visitors),
                                "visitors nil reader") == "cell.invalid_command");
}
