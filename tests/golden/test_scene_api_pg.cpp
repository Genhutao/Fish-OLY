// Real HTTP -> CellServiceGateway -> CellService -> PostgreSQL e2e for the F2
// scene / co-presence / presence slice. OLY_PG_DSN must name an explicitly
// provisioned test database; without it every case SKIPs. The shared database
// is never cleared and every case allocates a fresh tenant/world/partition.
#include "support/world_pg_fixture.hpp"

#include <oly/api/server.hpp>
#include <oly/app/cell_service_gateway.hpp>
#include <oly/scene/id.hpp>
#include <oly/scene/scene.hpp>
#include <oly/world/world.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

using namespace oly;
using namespace oly::test;
namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;
using tcp = net::ip::tcp;
using PgFixture = oly::test::cell_pg::Fixture;
namespace w = oly::world;
namespace sc = oly::scene;

namespace {

http::response<http::string_body> http_call(std::uint16_t port, http::verb method,
                                           const std::string& target,
                                           const std::string& body,
                                           const std::string& token) {
    net::io_context ioc;
    tcp::socket socket{ioc};
    socket.connect({net::ip::make_address("127.0.0.1"), port});
    http::request<http::string_body> request{method, target, 11};
    request.set(http::field::host, "127.0.0.1");
    request.set(http::field::authorization, "Bearer " + token);
    if (!body.empty()) {
        request.set(http::field::content_type, "application/json");
        request.body() = body;
        request.prepare_payload();
    }
    http::write(socket, request);
    beast::flat_buffer buffer;
    http::response<http::string_body> response;
    http::read(socket, buffer, response);
    boost::system::error_code ec;
    socket.close(ec);
    return response;
}

bj::object body_at(const http::response<http::string_body>& response, unsigned expected) {
    INFO("HTTP " << response.result_int() << ": " << response.body());
    REQUIRE(response.result_int() == expected);
    return bj::parse(response.body()).as_object();
}

std::string jstr(const bj::value& value) {
    const auto& text = value.as_string();
    return {text.c_str(), text.size()};
}

std::int64_t number(const bj::value& value) { return value.to_number<std::int64_t>(); }

std::string text_hex(std::string_view text) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(text.size() * 2);
    for (const char c : text) {
        const auto value = static_cast<unsigned char>(c);
        out.push_back(digits[value >> 4]);
        out.push_back(digits[value & 0x0f]);
    }
    return out;
}

void require_evidence(const bj::object& value) {
    CHECK(jstr(value.at("level")) == "local_flush");
    CHECK_FALSE(jstr(value.at("database_instance")).empty());
    CHECK_FALSE(jstr(value.at("commit_position")).empty());
    CHECK(number(value.at("role_generation")) > 0);
}

void require_receipt(const bj::object& receipt, const std::string& tenant,
                     const std::string& world, const PrincipalId& principal,
                     const CommandId& command) {
    CHECK(jstr(receipt.at("state")) == "committed");
    CHECK(jstr(receipt.at("tenant")) == tenant);
    CHECK(jstr(receipt.at("stream")) == world);
    CHECK(jstr(receipt.at("principal")) == principal.str());
    CHECK(jstr(receipt.at("command")) == command.str());
    CHECK_FALSE(jstr(receipt.at("action")).empty());
    CHECK(jstr(receipt.at("authentication_hex")).size() == 64);
}

void require_committed_envelope(const bj::object& body, const std::string& tenant,
                                const std::string& world, std::int64_t head,
                                bool expected_replayed) {
    CHECK(jstr(body.at("state")) == "committed");
    CHECK(body.at("replayed").as_bool() == expected_replayed);
    CHECK(jstr(body.at("tenant")) == tenant);
    CHECK(jstr(body.at("world")) == world);
    if (const auto* stream = body.if_contains("stream")) CHECK(jstr(*stream) == world);
    CHECK(number(body.at("version").as_object().at("head")) == head);
    require_evidence(body.at("evidence").as_object());
}

void require_error_contains(const http::response<http::string_body>& response, unsigned status,
                            std::initializer_list<std::string_view> needles) {
    INFO("HTTP " << response.result_int() << ": " << response.body());
    REQUIRE(response.result_int() == status);
    const std::string_view body{response.body()};
    bool found = false;
    for (const auto needle : needles) {
        if (body.find(needle) != std::string_view::npos) found = true;
    }
    CHECK(found);
}

void require_scope_rejected(const http::response<http::string_body>& response) {
    require_error_contains(response, 403, {"insufficient_scope"});
}

void require_permission_denied(const http::response<http::string_body>& response) {
    require_error_contains(response, 403,
                           {"scene.permission_denied", "world.permission_denied",
                            "cell.permission_denied"});
}

void require_lifecycle_denied(const http::response<http::string_body>& response) {
    require_error_contains(response, 409,
                           {"scene.lifecycle_denied", "scene.invalid_lifecycle",
                            "cell.lifecycle_denied"});
}

const bj::value* any_field(const bj::object& object,
                           std::initializer_list<const char*> keys) {
    for (const auto* key : keys) {
        if (const auto* value = object.if_contains(key)) return value;
    }
    return nullptr;
}

std::string effect_string(const bj::object& effect,
                          std::initializer_list<const char*> keys) {
    const auto* value = any_field(effect, keys);
    INFO("effect: " << bj::serialize(effect));
    REQUIRE(value != nullptr);
    REQUIRE(value->is_string());
    return jstr(*value);
}

std::int64_t effect_number(const bj::object& effect,
                           std::initializer_list<const char*> keys) {
    const auto* value = any_field(effect, keys);
    INFO("effect: " << bj::serialize(effect));
    REQUIRE(value != nullptr);
    REQUIRE(value->is_number());
    return number(*value);
}

const bj::object& effect_at(const bj::object& body, std::string_view expected_kind) {
    REQUIRE(body.contains("effect"));
    const auto& effect = body.at("effect").as_object();
    CHECK(effect_string(effect, {"kind"}) == std::string{expected_kind});
    return effect;
}

bool null_or_absent(const bj::object& object, const char* key) {
    const auto* value = object.if_contains(key);
    return value == nullptr || value->is_null();
}

const bj::object* find_json_object(const bj::array& items, const char* key,
                                   std::string_view expected) {
    for (const auto& item : items) {
        if (!item.is_object()) continue;
        const auto& object = item.as_object();
        const auto* value = object.if_contains(key);
        if (value != nullptr && value->is_string() && jstr(*value) == expected) {
            return &object;
        }
    }
    return nullptr;
}

void require_scene_object(const bj::object& item, const std::string& tenant,
                          const std::string& world, const std::string& scene,
                          const std::string& title, std::int64_t capacity,
                          const std::string& lifecycle, std::int64_t revision,
                          const std::string& creator) {
    CHECK(jstr(item.at("scene")) == scene);
    CHECK(jstr(item.at("world")) == world);
    CHECK(jstr(item.at("tenant")) == tenant);
    CHECK(jstr(item.at("title")) == title);
    CHECK(number(item.at("capacity")) == capacity);
    CHECK(jstr(item.at("lifecycle")) == lifecycle);
    CHECK(number(item.at("revision")) == revision);
    CHECK(number(item.at("next_message_seq")) >= 0);
    CHECK(number(item.at("created_at_ms")) > 0);
    CHECK(jstr(item.at("created_by")) == creator);
    CHECK(number(item.at("updated_at_ms")) > 0);
    CHECK(jstr(item.at("updated_by")) == creator);
}

void require_message_object(const bj::object& message, const std::string& sender,
                            std::int64_t seq, const std::string& body_hex) {
    CHECK(jstr(message.at("id")).size() == 26);
    CHECK(number(message.at("seq")) == seq);
    CHECK(jstr(message.at("sender")) == sender);
    CHECK(jstr(message.at("body_hex")) == body_hex);
    CHECK(number(message.at("created_at_ms")) > 0);
}

void require_present_body(const bj::object& body, const std::string& tenant,
                          const std::string& world, const std::string& scene,
                          const std::string& principal, std::int64_t generation,
                          bool expected_replayed) {
    CHECK(jstr(body.at("state")) == "present");
    CHECK(body.at("replayed").as_bool() == expected_replayed);
    CHECK(jstr(body.at("scene")) == scene);
    CHECK(jstr(body.at("world")) == world);
    CHECK(jstr(body.at("tenant")) == tenant);
    CHECK(jstr(body.at("principal")) == principal);
    CHECK(number(body.at("generation")) == generation);
    CHECK(number(body.at("last_heartbeat_ms")) > 0);
    CHECK(number(body.at("expires_at_ms")) > number(body.at("last_heartbeat_ms")));
}

struct SceneApiFixture {
    explicit SceneApiFixture(PgFixture& fixture)
        : pg(fixture), control(pg.next_unassigned_stream()),
          world_id(w::WorldId::from_bytes(control.stream.bytes())),
          tenant(control.tenant), owner(pg.next_id<PrincipalId>()),
          visitor(pg.next_id<PrincipalId>()), guest(pg.next_id<PrincipalId>()),
          outsider(pg.next_id<PrincipalId>()), authority(pg.seed(control)),
          dir(std::filesystem::temp_directory_path() /
              ("oly-scene-api-pg-" + pg.next_id<CommandId>().str())) {
        start();
    }

    ~SceneApiFixture() {
        stop();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    void start() {
        api::ServerConfig config;
        config.port = 0;
        config.store_root = dir / "seg";
        config.snapshot_root = dir / "snap";
        config.session_loops = 1;
        config.cell.tenant = tenant.str();
        config.cell.owner_cell = authority.owner.str();
        config.cell.owner_epoch = authority.epoch.value;
        config.cell.io_threads = 1;
        config.cell.gateway = std::make_shared<app::CellServiceGateway>(pg.make_service());
        auto opened = api::Server::create(std::move(config));
        if (!opened) {
            FAIL("Server::create: " << opened.error().code << " / "
                                    << opened.error().message);
        }
        server = std::move(*opened);
        server->auth().register_service_token("scene-owner-admin", owner, api::kScopeAdmin);
        server->auth().register_service_token("scene-owner-read", owner, api::kScopeRead);
        server->auth().register_service_token("scene-owner-reply", owner, api::kScopeReply);
        server->auth().register_service_token("scene-visitor-read", visitor, api::kScopeRead);
        server->auth().register_service_token("scene-visitor-reply", visitor, api::kScopeReply);
        server->auth().register_service_token("scene-guest-read", guest, api::kScopeRead);
        server->auth().register_service_token("scene-guest-reply", guest, api::kScopeReply);
        server->auth().register_service_token("scene-outsider-read", outsider, api::kScopeRead);
        const auto listening = server->start();
        REQUIRE(listening.has_value());
        port = *listening;
    }

    void stop() {
        if (server) server->stop();
        server.reset(); // Also destroys gateway and CellService state.
    }

    std::string world_path(std::string_view suffix = {}) const {
        return "/v1/cell/worlds/" + world_id.str() + std::string{suffix};
    }

    std::string scene_path(sc::SceneId scene, std::string_view suffix = {}) const {
        return world_path("/scenes/" + scene.str() + std::string{suffix});
    }

    http::response<http::string_body> call(http::verb method, const std::string& target,
                                           const bj::object& body,
                                           const std::string& token) const {
        return http_call(port, method, target,
                         method == http::verb::get ? std::string{} : bj::serialize(body),
                         token);
    }

    http::response<http::string_body> get(const std::string& target,
                                          const std::string& token = "scene-owner-read") const {
        return call(http::verb::get, target, {}, token);
    }

    http::response<http::string_body> post(const std::string& target, const bj::object& body,
                                           const std::string& token = "scene-owner-admin") const {
        return call(http::verb::post, target, body, token);
    }

    bj::object create_world_body(CommandId command) const {
        return {{"world", world_id.str()},
                {"command", command.str()},
                {"canon_hex", text_hex("scene-api-canon-v1")},
                {"canon_schema", 1},
                {"lifecycle", "active"}};
    }

    bj::object scene_create_body(sc::SceneId scene, std::string title, std::int64_t capacity,
                                 CommandId command) const {
        return {{"scene", scene.str()},
                {"title", std::move(title)},
                {"capacity", capacity},
                {"command", command.str()}};
    }

    bj::object scene_update_body(std::string title, std::int64_t capacity,
                                 std::int64_t expected_revision, CommandId command) const {
        return {{"title", std::move(title)},
                {"capacity", capacity},
                {"expected_revision", expected_revision},
                {"command", command.str()}};
    }

    bj::object lifecycle_body(std::string lifecycle, CommandId command) const {
        return {{"lifecycle", std::move(lifecycle)}, {"command", command.str()}};
    }

    bj::object command_body(CommandId command) const {
        return {{"command", command.str()}};
    }

    bj::object visitor_grant_body(PrincipalId principal, std::int64_t permissions,
                                  CommandId command,
                                  std::optional<std::int64_t> expires_at_ms = std::nullopt) const {
        bj::object body{{"principal", principal.str()},
                        {"permissions", permissions},
                        {"command", command.str()}};
        if (expires_at_ms) body["expires_at_ms"] = *expires_at_ms;
        return body;
    }

    bj::object enter_body(CommandId command, std::int64_t ttl_ms) const {
        return {{"command", command.str()}, {"ttl_ms", ttl_ms}};
    }

    bj::object heartbeat_body(CommandId command, std::int64_t generation,
                              std::int64_t ttl_ms) const {
        return {{"command", command.str()},
                {"generation", generation},
                {"ttl_ms", ttl_ms}};
    }

    bj::object message_body(CommandId command, std::string_view text) const {
        return {{"command", command.str()}, {"body_hex", text_hex(text)}};
    }

    PgFixture& pg;
    cell::StreamKey control;
    w::WorldId world_id;
    cell::TenantId tenant;
    PrincipalId owner;
    PrincipalId visitor;
    PrincipalId guest;
    PrincipalId outsider;
    oly::test::cell_pg::Authority authority;
    std::filesystem::path dir;
    std::unique_ptr<api::Server> server;
    std::uint16_t port{};
};

} // namespace

TEST_CASE("Scene PG HTTP enforces scopes and runs control data-plane and message flow",
          "[integration][api][cell][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene HTTP e2e skipped");
    SceneApiFixture api{*pg};
    const auto tenant_str = api.tenant.str();
    const auto world_str = api.world_id.str();

    const auto world_cmd = pg->next_id<CommandId>();
    const auto world_created =
        body_at(api.post("/v1/cell/worlds", api.create_world_body(world_cmd)), 201);
    require_committed_envelope(world_created, tenant_str, world_str, 1, false);

    const auto scene_a = pg->next_id<sc::SceneId>();
    const auto create_cmd = pg->next_id<CommandId>();
    const auto create_body = api.scene_create_body(scene_a, "Main Hall", 2, create_cmd);

    require_scope_rejected(api.post(api.world_path("/scenes"), create_body, "scene-owner-read"));
    require_scope_rejected(api.post(api.world_path("/scenes"), create_body, "scene-owner-reply"));
    require_scope_rejected(api.get(api.world_path("/scenes"), "scene-owner-reply"));

    const auto created = body_at(api.post(api.world_path("/scenes"), create_body), 201);
    require_committed_envelope(created, tenant_str, world_str, 2, false);
    require_receipt(created.at("receipt").as_object(), tenant_str, world_str, api.owner,
                    create_cmd);
    const auto& create_effect = effect_at(created, "scene_created");
    CHECK(effect_string(create_effect, {"scene", "scene_id"}) == scene_a.str());
    CHECK(effect_string(create_effect, {"title", "scene_title"}) == "Main Hall");
    CHECK(effect_number(create_effect, {"capacity", "scene_capacity"}) == 2);
    CHECK(effect_number(create_effect, {"revision", "scene_revision"}) == 1);
    CHECK(effect_string(create_effect, {"lifecycle"}) == "active");

    const auto replayed = body_at(api.post(api.world_path("/scenes"), create_body), 200);
    require_committed_envelope(replayed, tenant_str, world_str, 2, true);
    CHECK(replayed.at("receipt") == created.at("receipt"));
    CHECK(effect_string(replayed.at("effect").as_object(), {"scene", "scene_id"}) ==
          scene_a.str());

    auto conflict_create = create_body;
    conflict_create["command"] = pg->next_id<CommandId>().str();
    require_error_contains(api.post(api.world_path("/scenes"), conflict_create), 409,
                           {"exists", "identity_conflict", "version_conflict"});
    auto conflict_title = create_body;
    conflict_title["title"] = "Other Hall";
    require_error_contains(api.post(api.world_path("/scenes"), conflict_title), 409,
                           {"identity_conflict"});

    const auto list_body = body_at(api.get(api.world_path("/scenes")), 200);
    CHECK(jstr(list_body.at("world")) == world_str);
    const auto& scene_list = list_body.at("scenes").as_array();
    REQUIRE(scene_list.size() == 1);
    require_scene_object(scene_list[0].as_object(), tenant_str, world_str, scene_a.str(),
                         "Main Hall", 2, "active", 1, api.owner.str());

    const auto fetched = body_at(api.get(api.scene_path(scene_a)), 200);
    require_scene_object(fetched, tenant_str, world_str, scene_a.str(), "Main Hall", 2,
                         "active", 1, api.owner.str());

    const auto update_cmd = pg->next_id<CommandId>();
    const auto update_body = api.scene_update_body("Renamed Hall", 4, 1, update_cmd);
    const auto updated = body_at(api.post(api.scene_path(scene_a, "/update"), update_body), 200);
    require_committed_envelope(updated, tenant_str, world_str, 3, false);
    require_receipt(updated.at("receipt").as_object(), tenant_str, world_str, api.owner,
                    update_cmd);
    const auto& update_effect = effect_at(updated, "scene_updated");
    CHECK(effect_string(update_effect, {"scene", "scene_id"}) == scene_a.str());
    CHECK(effect_string(update_effect, {"title", "scene_title"}) == "Renamed Hall");
    CHECK(effect_number(update_effect, {"capacity", "scene_capacity"}) == 4);
    CHECK(effect_number(update_effect, {"revision", "scene_revision"}) == 2);

    require_error_contains(
        api.post(api.scene_path(scene_a, "/update"),
                 api.scene_update_body("Stale", 8, 1, pg->next_id<CommandId>())),
        409, {"version_conflict"});
    const auto updated_scene = body_at(api.get(api.scene_path(scene_a)), 200);
    require_scene_object(updated_scene, tenant_str, world_str, scene_a.str(), "Renamed Hall", 4,
                         "active", 2, api.owner.str());

    const auto freeze_cmd = pg->next_id<CommandId>();
    const auto frozen = body_at(
        api.post(api.scene_path(scene_a, "/lifecycle"), api.lifecycle_body("frozen", freeze_cmd)),
        200);
    require_committed_envelope(frozen, tenant_str, world_str, 4, false);
    const auto& freeze_effect = effect_at(frozen, "scene_lifecycle_changed");
    CHECK(effect_string(freeze_effect, {"lifecycle", "scene_lifecycle"}) == "frozen");
    CHECK(effect_string(freeze_effect, {"scene", "scene_id"}) == scene_a.str());
    CHECK(jstr(body_at(api.get(api.scene_path(scene_a)), 200).at("lifecycle")) == "frozen");
    require_error_contains(
        api.post(api.scene_path(scene_a, "/update"),
                 api.scene_update_body("Frozen Edit", 4, 2, pg->next_id<CommandId>())),
        409, {"lifecycle_denied"});

    const auto unfreeze_cmd = pg->next_id<CommandId>();
    const auto unfrozen = body_at(
        api.post(api.scene_path(scene_a, "/lifecycle"),
                 api.lifecycle_body("active", unfreeze_cmd)),
        200);
    require_committed_envelope(unfrozen, tenant_str, world_str, 5, false);
    CHECK(effect_string(effect_at(unfrozen, "scene_lifecycle_changed"),
                        {"lifecycle", "scene_lifecycle"}) == "active");

    const auto enter_cmd = pg->next_id<CommandId>();
    const auto enter_request = api.enter_body(enter_cmd, 20000);
    require_scope_rejected(
        api.post(api.scene_path(scene_a, "/enter"), enter_request, "scene-owner-read"));
    const auto entered =
        body_at(api.post(api.scene_path(scene_a, "/enter"), enter_request, "scene-owner-reply"),
                200);
    require_present_body(entered, tenant_str, world_str, scene_a.str(), api.owner.str(), 1,
                         false);
    const auto entered_replay = body_at(
        api.post(api.scene_path(scene_a, "/enter"), enter_request, "scene-owner-reply"), 200);
    require_present_body(entered_replay, tenant_str, world_str, scene_a.str(), api.owner.str(),
                         1, true);
    CHECK(entered_replay.at("expires_at_ms") == entered.at("expires_at_ms"));

    const auto participants_body = body_at(api.get(api.scene_path(scene_a, "/participants")), 200);
    CHECK(jstr(participants_body.at("scene")) == scene_a.str());
    const auto& participants = participants_body.at("participants").as_array();
    const auto* owner_participant =
        find_json_object(participants, "principal", api.owner.str());
    REQUIRE(owner_participant != nullptr);
    CHECK(owner_participant->at("present").as_bool());
    CHECK(number(owner_participant->at("joined_at_ms")) > 0);
    const auto& owner_presence = owner_participant->at("presence").as_object();
    CHECK(number(owner_presence.at("generation")) == 1);
    CHECK(number(owner_presence.at("expires_at_ms")) >
          number(owner_presence.at("last_heartbeat_ms")));

    const auto presence_body = body_at(api.get(api.scene_path(scene_a, "/presence")), 200);
    CHECK(jstr(presence_body.at("scene")) == scene_a.str());
    const auto& presences = presence_body.at("presence").as_array();
    REQUIRE(presences.size() == 1);
    CHECK(jstr(presences[0].as_object().at("principal")) == api.owner.str());
    CHECK(number(presences[0].as_object().at("generation")) == 1);

    const auto heartbeat_cmd = pg->next_id<CommandId>();
    const auto heartbeat_request = api.heartbeat_body(heartbeat_cmd, 1, 20000);
    require_scope_rejected(
        api.post(api.scene_path(scene_a, "/heartbeat"), heartbeat_request, "scene-owner-read"));
    const auto heartbeat = body_at(
        api.post(api.scene_path(scene_a, "/heartbeat"), heartbeat_request, "scene-owner-reply"),
        200);
    require_present_body(heartbeat, tenant_str, world_str, scene_a.str(), api.owner.str(), 2,
                         false);
    const auto heartbeat_replay = body_at(
        api.post(api.scene_path(scene_a, "/heartbeat"), heartbeat_request, "scene-owner-reply"),
        200);
    require_present_body(heartbeat_replay, tenant_str, world_str, scene_a.str(), api.owner.str(),
                         2, true);
    require_error_contains(
        api.post(api.scene_path(scene_a, "/heartbeat"),
                 api.heartbeat_body(pg->next_id<CommandId>(), 1, 20000), "scene-owner-reply"),
        409, {"stale_lease"});

    const auto message_cmd = pg->next_id<CommandId>();
    const auto message_request = api.message_body(message_cmd, "hello");
    require_scope_rejected(
        api.post(api.scene_path(scene_a, "/messages"), message_request, "scene-owner-read"));
    const auto recorded = body_at(
        api.post(api.scene_path(scene_a, "/messages"), message_request, "scene-owner-reply"),
        200);
    CHECK(jstr(recorded.at("state")) == "recorded");
    CHECK_FALSE(recorded.at("replayed").as_bool());
    CHECK(jstr(recorded.at("scene")) == scene_a.str());
    CHECK(jstr(recorded.at("world")) == world_str);
    CHECK(jstr(recorded.at("tenant")) == tenant_str);
    require_message_object(recorded.at("message").as_object(), api.owner.str(), 1,
                           text_hex("hello"));

    const auto message_replay = body_at(
        api.post(api.scene_path(scene_a, "/messages"), message_request, "scene-owner-reply"),
        200);
    CHECK(jstr(message_replay.at("state")) == "recorded");
    CHECK(message_replay.at("replayed").as_bool());
    CHECK(message_replay.at("message") == recorded.at("message"));
    const auto message_conflict = api.message_body(message_cmd, "changed");
    require_error_contains(
        api.post(api.scene_path(scene_a, "/messages"), message_conflict, "scene-owner-reply"),
        409, {"identity_conflict"});

    const auto second_message =
        body_at(api.post(api.scene_path(scene_a, "/messages"),
                         api.message_body(pg->next_id<CommandId>(), "world"),
                         "scene-owner-reply"),
                200);
    CHECK(jstr(second_message.at("state")) == "recorded");
    require_message_object(second_message.at("message").as_object(), api.owner.str(), 2,
                           text_hex("world"));

    require_scope_rejected(
        api.get(api.scene_path(scene_a, "/messages?after=0&limit=1&max_bytes=65536"),
                "scene-owner-reply"));
    const auto page1 = body_at(
        api.get(api.scene_path(scene_a, "/messages?after=0&limit=1&max_bytes=65536")), 200);
    CHECK(jstr(page1.at("scene")) == scene_a.str());
    const auto& page1_messages = page1.at("messages").as_array();
    REQUIRE(page1_messages.size() == 1);
    require_message_object(page1_messages[0].as_object(), api.owner.str(), 1,
                           text_hex("hello"));
    CHECK(page1.at("more").as_bool());
    CHECK(number(page1.at("upper_seq")) >= 1);

    const auto page2 = body_at(
        api.get(api.scene_path(scene_a, "/messages?after=1&limit=1&max_bytes=65536")), 200);
    const auto& page2_messages = page2.at("messages").as_array();
    REQUIRE(page2_messages.size() == 1);
    require_message_object(page2_messages[0].as_object(), api.owner.str(), 2,
                           text_hex("world"));
    CHECK_FALSE(page2.at("more").as_bool());
    CHECK(number(page2.at("upper_seq")) >= 2);

    const auto leave_cmd = pg->next_id<CommandId>();
    const auto leave_request = api.command_body(leave_cmd);
    const auto left = body_at(
        api.post(api.scene_path(scene_a, "/leave"), leave_request, "scene-owner-reply"), 200);
    CHECK(jstr(left.at("state")) == "left");
    CHECK_FALSE(left.at("replayed").as_bool());
    CHECK(jstr(left.at("scene")) == scene_a.str());
    CHECK(jstr(left.at("world")) == world_str);
    CHECK(jstr(left.at("tenant")) == tenant_str);
    CHECK(jstr(left.at("principal")) == api.owner.str());
    const auto left_replay = body_at(
        api.post(api.scene_path(scene_a, "/leave"), leave_request, "scene-owner-reply"), 200);
    CHECK(jstr(left_replay.at("state")) == "left");
    CHECK(left_replay.at("replayed").as_bool());

    const auto presence_after_leave = body_at(api.get(api.scene_path(scene_a, "/presence")), 200);
    CHECK(presence_after_leave.at("presence").as_array().empty());
    const auto participants_after_leave =
        body_at(api.get(api.scene_path(scene_a, "/participants")), 200);
    const auto* left_participant = find_json_object(
        participants_after_leave.at("participants").as_array(), "principal", api.owner.str());
    REQUIRE(left_participant != nullptr);
    CHECK_FALSE(left_participant->at("present").as_bool());
    CHECK(number(left_participant->at("left_at_ms")) > 0);
    if (const auto* presence = left_participant->if_contains("presence")) {
        CHECK(presence->is_null());
    }

    const auto archive_cmd = pg->next_id<CommandId>();
    const auto archived = body_at(
        api.post(api.scene_path(scene_a, "/lifecycle"), api.lifecycle_body("archived", archive_cmd)),
        200);
    require_committed_envelope(archived, tenant_str, world_str, 6, false);
    CHECK(effect_string(effect_at(archived, "scene_lifecycle_changed"),
                        {"lifecycle", "scene_lifecycle"}) == "archived");
    require_scene_object(body_at(api.get(api.scene_path(scene_a)), 200), tenant_str, world_str,
                         scene_a.str(), "Renamed Hall", 4, "archived", 2, api.owner.str());
    require_lifecycle_denied(
        api.post(api.scene_path(scene_a, "/update"),
                 api.scene_update_body("Archived Edit", 4, 2, pg->next_id<CommandId>())));
    require_lifecycle_denied(
        api.post(api.scene_path(scene_a, "/lifecycle"),
                 api.lifecycle_body("active", pg->next_id<CommandId>())));
    require_lifecycle_denied(
        api.post(api.scene_path(scene_a, "/enter"),
                 api.enter_body(pg->next_id<CommandId>(), 10000), "scene-owner-reply"));
}

TEST_CASE("Scene PG HTTP isolates visitors enforces permissions expiry and revocation",
          "[integration][api][cell][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene HTTP e2e skipped");
    SceneApiFixture api{*pg};
    const auto tenant_str = api.tenant.str();
    const auto world_str = api.world_id.str();
    body_at(api.post("/v1/cell/worlds", api.create_world_body(pg->next_id<CommandId>())), 201);

    const auto scene_a = pg->next_id<sc::SceneId>();
    const auto scene_b = pg->next_id<sc::SceneId>();
    const auto created_a = body_at(
        api.post(api.world_path("/scenes"),
                 api.scene_create_body(scene_a, "Scene A", 8, pg->next_id<CommandId>())),
        201);
    require_committed_envelope(created_a, tenant_str, world_str, 2, false);
    const auto created_b = body_at(
        api.post(api.world_path("/scenes"),
                 api.scene_create_body(scene_b, "Scene B", 8, pg->next_id<CommandId>())),
        201);
    require_committed_envelope(created_b, tenant_str, world_str, 3, false);

    require_permission_denied(api.get(api.scene_path(scene_a), "scene-visitor-read"));
    require_permission_denied(api.get(api.world_path("/scenes"), "scene-visitor-read"));

    const auto grant_view_cmd = pg->next_id<CommandId>();
    const auto view_grant_body = api.visitor_grant_body(api.visitor, 1, grant_view_cmd);
    const auto granted_view = body_at(
        api.post(api.scene_path(scene_a, "/visitors"), view_grant_body), 200);
    require_committed_envelope(granted_view, tenant_str, world_str, 4, false);
    require_receipt(granted_view.at("receipt").as_object(), tenant_str, world_str, api.owner,
                    grant_view_cmd);
    const auto& view_effect = effect_at(granted_view, "scene_visitor_granted");
    const auto view_grant_id =
        effect_string(view_effect, {"grant", "grant_id", "scene_grant"});
    CHECK(effect_string(view_effect, {"scene", "scene_id"}) == scene_a.str());
    CHECK(effect_string(view_effect, {"principal", "scene_principal"}) == api.visitor.str());
    CHECK(effect_number(view_effect, {"permissions", "scene_permissions"}) == 1);
    const auto* view_expires = any_field(view_effect, {"expires_at_ms", "expires_at"});
    CHECK((view_expires == nullptr || view_expires->is_null()));

    const auto visitors_body = body_at(api.get(api.scene_path(scene_a, "/visitors")), 200);
    CHECK(jstr(visitors_body.at("scene")) == scene_a.str());
    const auto& visitors = visitors_body.at("visitors").as_array();
    REQUIRE(visitors.size() == 1);
    const auto& view_item = visitors[0].as_object();
    CHECK(jstr(view_item.at("grant")) == view_grant_id);
    CHECK(jstr(view_item.at("principal")) == api.visitor.str());
    CHECK(number(view_item.at("permissions")) == 1);
    CHECK(jstr(view_item.at("issued_by")) == api.owner.str());
    CHECK(number(view_item.at("issued_at_ms")) > 0);
    CHECK(null_or_absent(view_item, "expires_at_ms"));
    CHECK(null_or_absent(view_item, "revoked_at_ms"));

    const auto visitor_scene = body_at(api.get(api.scene_path(scene_a), "scene-visitor-read"), 200);
    require_scene_object(visitor_scene, tenant_str, world_str, scene_a.str(), "Scene A", 8,
                         "active", 1, api.owner.str());
    require_permission_denied(api.get(api.scene_path(scene_b), "scene-visitor-read"));
    require_permission_denied(api.get(api.world_path("/scenes"), "scene-visitor-read"));
    require_permission_denied(api.get(api.scene_path(scene_a, "/visitors"), "scene-visitor-read"));
    const auto visitor_messages =
        body_at(api.get(api.scene_path(scene_a, "/messages"), "scene-visitor-read"), 200);
    CHECK(visitor_messages.at("messages").as_array().empty());
    require_permission_denied(
        api.post(api.scene_path(scene_a, "/enter"),
                 api.enter_body(pg->next_id<CommandId>(), 10000), "scene-visitor-reply"));
    require_permission_denied(
        api.post(api.scene_path(scene_a, "/messages"),
                 api.message_body(pg->next_id<CommandId>(), "view only"), "scene-visitor-reply"));

    const auto now_ms = world_pg::wall_now(pg->conn);
    const auto guest_expires_ms = now_ms + 500;
    const auto grant_guest_cmd = pg->next_id<CommandId>();
    const auto guest_grant_body =
        api.visitor_grant_body(api.guest, 7, grant_guest_cmd, guest_expires_ms);
    const auto granted_guest = body_at(
        api.post(api.scene_path(scene_a, "/visitors"), guest_grant_body), 200);
    require_committed_envelope(granted_guest, tenant_str, world_str, 5, false);
    require_receipt(granted_guest.at("receipt").as_object(), tenant_str, world_str, api.owner,
                    grant_guest_cmd);
    const auto& guest_effect = effect_at(granted_guest, "scene_visitor_granted");
    const auto guest_grant_id =
        effect_string(guest_effect, {"grant", "grant_id", "scene_grant"});
    CHECK(effect_string(guest_effect, {"scene", "scene_id"}) == scene_a.str());
    CHECK(effect_string(guest_effect, {"principal", "scene_principal"}) == api.guest.str());
    CHECK(effect_number(guest_effect, {"permissions", "scene_permissions"}) == 7);
    const auto* guest_expires = any_field(guest_effect, {"expires_at_ms", "expires_at"});
    REQUIRE(guest_expires != nullptr);
    REQUIRE(guest_expires->is_number());
    CHECK(number(*guest_expires) == guest_expires_ms);

    const auto guest_enter =
        body_at(api.post(api.scene_path(scene_a, "/enter"),
                         api.enter_body(pg->next_id<CommandId>(), 10000), "scene-guest-reply"),
                200);
    require_present_body(guest_enter, tenant_str, world_str, scene_a.str(), api.guest.str(), 1,
                         false);
    const auto guest_message =
        body_at(api.post(api.scene_path(scene_a, "/messages"),
                         api.message_body(pg->next_id<CommandId>(), "guest says hi"),
                         "scene-guest-reply"),
                200);
    CHECK(jstr(guest_message.at("state")) == "recorded");
    require_message_object(guest_message.at("message").as_object(), api.guest.str(), 1,
                           text_hex("guest says hi"));
    const auto guest_left =
        body_at(api.post(api.scene_path(scene_a, "/leave"),
                         api.command_body(pg->next_id<CommandId>()), "scene-guest-reply"),
                200);
    CHECK(jstr(guest_left.at("state")) == "left");
    CHECK_FALSE(guest_left.at("replayed").as_bool());

    cell_pg::sql(pg->conn, "SELECT pg_sleep(0.65)");
    require_permission_denied(api.get(api.scene_path(scene_a), "scene-guest-read"));
    require_permission_denied(
        api.post(api.scene_path(scene_a, "/enter"),
                 api.enter_body(pg->next_id<CommandId>(), 10000), "scene-guest-reply"));

    const auto revoke_cmd = pg->next_id<CommandId>();
    const auto revoke_body = api.command_body(revoke_cmd);
    const auto revoke_target =
        api.scene_path(scene_a, "/visitors/" + view_grant_id + "/revoke");
    const auto revoked = body_at(api.post(revoke_target, revoke_body), 200);
    require_committed_envelope(revoked, tenant_str, world_str, 6, false);
    require_receipt(revoked.at("receipt").as_object(), tenant_str, world_str, api.owner,
                    revoke_cmd);
    const auto& revoke_effect = effect_at(revoked, "scene_visitor_revoked");
    CHECK(effect_string(revoke_effect, {"grant", "grant_id", "scene_grant"}) == view_grant_id);
    const auto revoked_replay = body_at(api.post(revoke_target, revoke_body), 200);
    CHECK(revoked_replay.at("replayed").as_bool());
    CHECK(revoked_replay.at("receipt") == revoked.at("receipt"));
    require_permission_denied(api.get(api.scene_path(scene_a), "scene-visitor-read"));
    require_permission_denied(
        api.post(api.scene_path(scene_a, "/enter"),
                 api.enter_body(pg->next_id<CommandId>(), 10000), "scene-visitor-reply"));

    const auto parsed_view_grant = sc::SceneVisitorGrantId::from_string(view_grant_id);
    REQUIRE(parsed_view_grant.has_value());
    cell_pg::Args grant_args;
    grant_args.id(api.tenant);
    grant_args.id(api.world_id);
    grant_args.id(*parsed_view_grant);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.scene_visitor_grants "
        "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3 "
        "AND revoked_at_ms IS NOT NULL", grant_args) == 1);
    (void)guest_grant_id;
}

TEST_CASE("Scene PG HTTP hides expired presence and rejects heartbeat until re-enter",
          "[integration][api][cell][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene HTTP e2e skipped");
    SceneApiFixture api{*pg};
    const auto tenant_str = api.tenant.str();
    const auto world_str = api.world_id.str();
    body_at(api.post("/v1/cell/worlds", api.create_world_body(pg->next_id<CommandId>())), 201);
    const auto scene_a = pg->next_id<sc::SceneId>();
    const auto created = body_at(
        api.post(api.world_path("/scenes"),
                 api.scene_create_body(scene_a, "Short Lease", 4, pg->next_id<CommandId>())),
        201);
    require_committed_envelope(created, tenant_str, world_str, 2, false);

    const auto entered =
        body_at(api.post(api.scene_path(scene_a, "/enter"),
                         api.enter_body(pg->next_id<CommandId>(), 150), "scene-owner-reply"),
                200);
    require_present_body(entered, tenant_str, world_str, scene_a.str(), api.owner.str(), 1,
                         false);
    const auto presence_before = body_at(api.get(api.scene_path(scene_a, "/presence")), 200);
    REQUIRE(presence_before.at("presence").as_array().size() == 1);

    cell_pg::sql(pg->conn, "SELECT pg_sleep(0.25)");

    const auto presence_after = body_at(api.get(api.scene_path(scene_a, "/presence")), 200);
    CHECK(jstr(presence_after.at("scene")) == scene_a.str());
    CHECK(presence_after.at("presence").as_array().empty());
    const auto participants_after =
        body_at(api.get(api.scene_path(scene_a, "/participants")), 200);
    const auto* expired_participant = find_json_object(
        participants_after.at("participants").as_array(), "principal", api.owner.str());
    REQUIRE(expired_participant != nullptr);
    CHECK_FALSE(expired_participant->at("present").as_bool());
    if (const auto* presence = expired_participant->if_contains("presence")) {
        CHECK(presence->is_null());
    }

    require_error_contains(
        api.post(api.scene_path(scene_a, "/heartbeat"),
                 api.heartbeat_body(pg->next_id<CommandId>(), 1, 10000), "scene-owner-reply"),
        409, {"lease_expired"});

    const auto reentered =
        body_at(api.post(api.scene_path(scene_a, "/enter"),
                         api.enter_body(pg->next_id<CommandId>(), 10000), "scene-owner-reply"),
                200);
    CHECK(jstr(reentered.at("state")) == "present");
    CHECK_FALSE(reentered.at("replayed").as_bool());
    CHECK(jstr(reentered.at("scene")) == scene_a.str());
    CHECK(jstr(reentered.at("world")) == world_str);
    CHECK(jstr(reentered.at("tenant")) == tenant_str);
    CHECK(jstr(reentered.at("principal")) == api.owner.str());
    CHECK(number(reentered.at("generation")) >= 1);
    CHECK(number(reentered.at("expires_at_ms")) > number(reentered.at("last_heartbeat_ms")));
    const auto presence_again = body_at(api.get(api.scene_path(scene_a, "/presence")), 200);
    REQUIRE(presence_again.at("presence").as_array().size() == 1);
    CHECK(jstr(presence_again.at("presence").as_array()[0].as_object().at("principal")) ==
          api.owner.str());
}
