// Real HTTP -> CellServiceGateway -> CellService -> PostgreSQL e2e for the
// World/Role/Permission slice. OLY_PG_DSN must name an explicitly provisioned test
// database; without it every case SKIPs. The shared database is never cleared.
#include "support/cell_pg_fixture.hpp"
#include "support/world_pg_fixture.hpp"

#include <oly/api/server.hpp>
#include <oly/app/cell_service_gateway.hpp>
#include <oly/core/hash.hpp>
#include <oly/world/world.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <algorithm>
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

std::string hex_of(std::string_view text) {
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
                     const CommandId& command, const std::optional<std::string>& action = {}) {
    CHECK(jstr(receipt.at("state")) == "committed");
    CHECK(jstr(receipt.at("tenant")) == tenant);
    CHECK(jstr(receipt.at("stream")) == world);
    CHECK(jstr(receipt.at("principal")) == principal.str());
    CHECK(jstr(receipt.at("command")) == command.str());
    if (action) CHECK(jstr(receipt.at("action")) == *action);
    CHECK_FALSE(jstr(receipt.at("action")).empty());
    CHECK(jstr(receipt.at("authentication_hex")).size() == 64);
}

void require_committed_body(const bj::object& body, const std::string& tenant,
                            const std::string& world, std::int64_t head) {
    CHECK(jstr(body.at("state")) == "committed");
    CHECK_FALSE(body.at("replayed").as_bool());
    CHECK(jstr(body.at("tenant")) == tenant);
    CHECK(jstr(body.at("world")) == world);
    if (const auto* stream = body.if_contains("stream")) CHECK(jstr(*stream) == world);
    CHECK(number(body.at("version").as_object().at("head")) == head);
    require_evidence(body.at("evidence").as_object());
}

std::optional<std::string> find_error_code(const bj::value& value) {
    if (!value.is_object()) return std::nullopt;
    const auto& object = value.as_object();
    if (const auto* code = object.if_contains("code"); code && code->is_string()) {
        return jstr(*code);
    }
    if (const auto* error = object.if_contains("error"); error && error->is_object()) {
        const auto& nested = error->as_object();
        if (const auto* code = nested.if_contains("code"); code && code->is_string()) {
            return jstr(*code);
        }
    }
    if (const auto* reason = object.if_contains("reason"); reason && reason->is_object()) {
        const auto& nested = reason->as_object();
        if (const auto* code = nested.if_contains("code"); code && code->is_string()) {
            return jstr(*code);
        }
    }
    return std::nullopt;
}

void require_error(const http::response<http::string_body>& response, unsigned status,
                   std::string_view code) {
    INFO("HTTP " << response.result_int() << ": " << response.body());
    REQUIRE(response.result_int() == status);
    CHECK(std::string_view{response.body()}.find(code) != std::string_view::npos);
    if (const auto body = bj::parse(response.body()); body.is_object()) {
        if (const auto found = find_error_code(body)) CHECK(*found == std::string{code});
    }
}

void require_error_contains(const http::response<http::string_body>& response, unsigned status,
                            std::initializer_list<std::string_view> codes) {
    INFO("HTTP " << response.result_int() << ": " << response.body());
    REQUIRE(response.result_int() == status);
    const std::string_view body{response.body()};
    bool found = false;
    for (const auto code : codes) {
        if (body.find(code) != std::string_view::npos) found = true;
    }
    CHECK(found);
}

void require_permission_denied(const http::response<http::string_body>& response) {
    require_error_contains(response, 403,
                           {"world.permission_denied", "cell.permission_denied"});
}

void require_lifecycle_denied(const http::response<http::string_body>& response) {
    require_error_contains(response, 409,
                           {"world.lifecycle_denied", "cell.lifecycle_denied"});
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
    CHECK(effect_string(effect, {"kind"}) == expected_kind);
    return effect;
}

bool null_or_absent(const bj::object& object, const char* key) {
    const auto* value = object.if_contains(key);
    return value == nullptr || value->is_null();
}

struct WorldApiFixture {
    explicit WorldApiFixture(PgFixture& fixture)
        : pg(fixture), control(pg.next_unassigned_stream()),
          world_id(w::WorldId::from_bytes(control.stream.bytes())),
          tenant(control.tenant), owner(pg.next_id<PrincipalId>()),
          writer(pg.next_id<PrincipalId>()), member(pg.next_id<PrincipalId>()),
          outsider(pg.next_id<PrincipalId>()), authority(pg.seed(control)),
          dir(std::filesystem::temp_directory_path() /
              ("oly-world-api-pg-" + pg.next_id<CommandId>().str())) {
        start();
    }

    ~WorldApiFixture() {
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
        server->auth().register_service_token("world-owner-admin", owner, api::kScopeAdmin);
        server->auth().register_service_token("world-readonly", owner, api::kScopeRead);
        server->auth().register_service_token("world-writer-admin", writer, api::kScopeAdmin);
        server->auth().register_service_token("world-writer-read", writer, api::kScopeRead);
        server->auth().register_service_token("world-member-read", member, api::kScopeRead);
        server->auth().register_service_token("world-outsider-read", outsider, api::kScopeRead);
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

    http::response<http::string_body> call(http::verb method, const std::string& target,
                                           const bj::object& body,
                                           const std::string& token) const {
        return http_call(port, method, target,
                         method == http::verb::get ? std::string{} : bj::serialize(body), token);
    }

    http::response<http::string_body> get(const std::string& target,
                                          const std::string& token = "world-readonly") const {
        return call(http::verb::get, target, {}, token);
    }

    http::response<http::string_body> post(const std::string& target, const bj::object& body,
                                           const std::string& token = "world-owner-admin") const {
        return call(http::verb::post, target, body, token);
    }

    bj::object create_world_body(CommandId command, std::string_view canon = "canon-v1") const {
        return {{"world", world_id.str()}, {"command", command.str()},
                {"canon_hex", hex_of(canon)}, {"canon_schema", 1}, {"lifecycle", "active"}};
    }

    bj::object role_body(std::string role, std::uint64_t permissions,
                         std::uint8_t max_depth, CommandId command) const {
        return {{"role", std::move(role)}, {"permissions", permissions},
                {"max_delegation_depth", static_cast<std::int64_t>(max_depth)},
                {"command", command.str()}};
    }

    bj::object grant_body(PrincipalId principal, std::string role, CommandId command,
                          std::uint64_t extra = 0) const {
        return {{"principal", principal.str()}, {"role", std::move(role)},
                {"extra_permissions", static_cast<std::int64_t>(extra)},
                {"command", command.str()}};
    }

    PgFixture& pg;
    cell::StreamKey control;
    w::WorldId world_id;
    cell::TenantId tenant;
    PrincipalId owner;
    PrincipalId writer;
    PrincipalId member;
    PrincipalId outsider;
    oly::test::cell_pg::Authority authority;
    std::filesystem::path dir;
    std::unique_ptr<api::Server> server;
    std::uint16_t port{};
};

} // namespace

TEST_CASE("World PG HTTP creates replays lists and enforces scopes and membership",
          "[integration][api][cell][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world HTTP e2e skipped");
    WorldApiFixture api{*pg};
    const auto canon = std::string_view{"canon-v1"};

    const auto create_command = pg->next_id<CommandId>();
    auto create_body = api.create_world_body(create_command, canon);
    require_error(api.post("/v1/cell/worlds", create_body, "world-readonly"), 403,
                  "insufficient_scope");
    const auto invalid = api.post(
        "/v1/cell/worlds", bj::object{{"command", create_command.str()}}, "world-owner-admin");
    INFO("invalid create HTTP " << invalid.result_int() << ": " << invalid.body());
    CHECK(invalid.result_int() == 400);

    const auto created = body_at(api.post("/v1/cell/worlds", create_body), 201);
    require_committed_body(created, api.tenant.str(), api.world_id.str(), 1);
    require_receipt(created.at("receipt").as_object(), api.tenant.str(), api.world_id.str(),
                    api.owner, create_command);

    const auto replayed = body_at(api.post("/v1/cell/worlds", create_body), 200);
    CHECK(replayed.at("replayed").as_bool());
    CHECK(replayed.at("version") == created.at("version"));
    CHECK(replayed.at("receipt") == created.at("receipt"));

    auto conflicting = create_body;
    conflicting["command"] = pg->next_id<CommandId>().str();
    require_error_contains(api.post("/v1/cell/worlds", conflicting), 409,
                           {"world.identity_conflict", "cell.identity_conflict",
                            "cell.stream_exists", "world.world_exists"});

    const auto world = body_at(api.get(api.world_path()), 200);
    CHECK(jstr(world.at("world")) == api.world_id.str());
    CHECK(jstr(world.at("tenant")) == api.tenant.str());
    CHECK(jstr(world.at("canon_hex")) == hex_of(canon));
    CHECK(number(world.at("canon_schema")) == 1);
    const auto expected_digest = sha256(std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(canon.data()), canon.size()});
    CHECK(jstr(world.at("canon_digest")) == expected_digest.str());
    CHECK(jstr(world.at("lifecycle")) == "active");
    CHECK(number(world.at("created_at_ms")) > 0);
    CHECK(jstr(world.at("created_by")) == api.owner.str());
    CHECK(number(world.at("version").as_object().at("head")) == 1);
    CHECK(number(world.at("permissions")) ==
          static_cast<std::int64_t>(w::all_world_permissions));
    const auto owners = world.at("owners").as_array();
    REQUIRE(owners.size() == 1);
    CHECK(jstr(owners[0].as_object().at("principal")) == api.owner.str());
    CHECK(jstr(owners[0].as_object().at("granted_by")) == api.owner.str());
    CHECK(number(owners[0].as_object().at("created_at_ms")) > 0);

    require_error(api.get(api.world_path(), "world-outsider-read"), 403,
                  "world.permission_denied");
    require_error(api.get(api.world_path(), "world-writer-read"), 403,
                  "world.permission_denied");
    require_error(api.get(api.world_path("/roles"), "world-outsider-read"), 403,
                  "world.permission_denied");
    require_error(api.get(api.world_path("/grants"), "world-outsider-read"), 403,
                  "world.permission_denied");
}

TEST_CASE("World PG HTTP runs role grant delegation revoke and lifecycle flow",
          "[integration][api][cell][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world HTTP e2e skipped");
    WorldApiFixture api{*pg};
    const auto tenant_str = api.tenant.str();
    const auto world_str = api.world_id.str();

    const auto create_command = pg->next_id<CommandId>();
    const auto create_body = api.create_world_body(create_command);
    const auto created = body_at(api.post("/v1/cell/worlds", create_body), 201);

    const auto editor_perms =
        static_cast<std::uint64_t>(w::perm_read_world | w::perm_manage_members);
    const auto role_command = pg->next_id<CommandId>();
    auto role_request = api.role_body("editor", editor_perms, 1, role_command);
    const auto published_role = body_at(
        api.post(api.world_path("/roles"), role_request), 200);
    require_committed_body(published_role, tenant_str, world_str, 2);
    require_receipt(published_role.at("receipt").as_object(), tenant_str, world_str,
                    api.owner, role_command);
    const auto& role_effect = effect_at(published_role, "role_published");
    CHECK(effect_string(role_effect, {"role", "role_name"}) == "editor");
    CHECK(effect_number(role_effect, {"role_revision", "revision"}) == 1);

    const auto roles = body_at(api.get(api.world_path("/roles")), 200);
    CHECK(jstr(roles.at("world")) == world_str);
    const auto role_list = roles.at("roles").as_array();
    REQUIRE(role_list.size() == 1);
    const auto& role_item = role_list[0].as_object();
    CHECK(jstr(role_item.at("role")) == "editor");
    CHECK(number(role_item.at("revision")) == 1);
    CHECK(number(role_item.at("permissions")) == static_cast<std::int64_t>(editor_perms));
    CHECK(number(role_item.at("max_delegation_depth")) == 1);
    CHECK(number(role_item.at("created_at_ms")) > 0);
    CHECK(jstr(role_item.at("created_by")) == api.owner.str());

    const auto grant_writer_command = pg->next_id<CommandId>();
    const auto grant_writer_request =
        api.grant_body(api.writer, "editor", grant_writer_command);
    const auto granted_writer = body_at(
        api.post(api.world_path("/grants"), grant_writer_request), 200);
    require_committed_body(granted_writer, tenant_str, world_str, 3);
    require_receipt(granted_writer.at("receipt").as_object(), tenant_str, world_str,
                    api.owner, grant_writer_command);
    const auto& writer_effect = effect_at(granted_writer, "grant_issued");
    const auto writer_grant_id =
        effect_string(writer_effect, {"grant", "grant_id"});
    CHECK(effect_string(writer_effect, {"role", "role_name"}) == "editor");
    CHECK(effect_number(writer_effect, {"role_revision", "revision"}) == 1);
    CHECK(effect_number(writer_effect,
                        {"delegation_depth", "depth"}) == 0);
    CHECK(effect_number(writer_effect,
                        {"remaining_delegation", "remaining"}) == 1);
    const auto* writer_parent = any_field(writer_effect, {"parent_grant", "parent_grant_id"});
    CHECK((writer_parent == nullptr || writer_parent->is_null()));

    const auto grants = body_at(api.get(api.world_path("/grants")), 200);
    CHECK(jstr(grants.at("world")) == world_str);
    const auto grant_list = grants.at("grants").as_array();
    REQUIRE(grant_list.size() == 1);
    const auto& grant_item = grant_list[0].as_object();
    CHECK(jstr(grant_item.at("grant")) == writer_grant_id);
    CHECK(jstr(grant_item.at("principal")) == api.writer.str());
    CHECK(jstr(grant_item.at("role")) == "editor");
    CHECK(number(grant_item.at("role_revision")) == 1);
    CHECK(number(grant_item.at("extra_permissions")) == 0);
    CHECK(number(grant_item.at("effective_permissions")) ==
          static_cast<std::int64_t>(editor_perms));
    CHECK(jstr(grant_item.at("granted_by")) == api.owner.str());
    CHECK(null_or_absent(grant_item, "parent_grant"));
    CHECK(number(grant_item.at("delegation_depth")) == 0);
    CHECK(number(grant_item.at("remaining_delegation")) == 1);
    CHECK(number(grant_item.at("issued_at_ms")) > 0);
    CHECK(null_or_absent(grant_item, "expires_at_ms"));

    // Writer has manage_members but not manage_roles.
    const auto writer_publish_command = pg->next_id<CommandId>();
    require_permission_denied(api.post(
        api.world_path("/roles"),
        api.role_body("denied", editor_perms, 0, writer_publish_command),
        "world-writer-admin"));

    const auto grant_member_command = pg->next_id<CommandId>();
    const auto grant_member_request =
        api.grant_body(api.member, "editor", grant_member_command);
    const auto granted_member = body_at(
        api.post(api.world_path("/grants"), grant_member_request, "world-writer-admin"), 200);
    require_committed_body(granted_member, tenant_str, world_str, 4);
    require_receipt(granted_member.at("receipt").as_object(), tenant_str, world_str,
                    api.writer, grant_member_command);
    const auto& member_effect = effect_at(granted_member, "grant_issued");
    const auto member_grant_id = effect_string(member_effect, {"grant", "grant_id"});
    CHECK(effect_string(member_effect, {"parent_grant", "parent_grant_id"}) ==
          writer_grant_id);
    CHECK(effect_number(member_effect,
                        {"delegation_depth", "depth"}) == 1);
    CHECK(effect_number(member_effect,
                        {"remaining_delegation", "remaining"}) == 0);
    const auto grants_two = body_at(api.get(api.world_path("/grants"), "world-member-read"), 200);
    CHECK(grants_two.at("grants").as_array().size() == 2);
    {
        CHECK_FALSE(grants_two.at("truncated").as_bool());
        const auto by_principal = body_at(
            api.get(api.world_path("/grants?principal=") + api.member.str() +
                    "&role=editor&state=active"),
            200);
        REQUIRE(by_principal.at("grants").as_array().size() == 1);
        CHECK(jstr(by_principal.at("grants").as_array()[0].as_object().at("grant")) ==
              member_grant_id);
        CHECK_FALSE(by_principal.at("truncated").as_bool());
        const auto by_role = body_at(api.get(api.world_path("/grants?role=editor")), 200);
        CHECK(by_role.at("grants").as_array().size() == 2);
        const auto no_match = body_at(
            api.get(api.world_path("/grants?principal=") + api.member.str() +
                    "&role=reader"),
            200);
        CHECK(no_match.at("grants").as_array().empty());
        const auto first_page = body_at(api.get(api.world_path("/grants?limit=1")), 200);
        REQUIRE(first_page.at("grants").as_array().size() == 1);
        CHECK(first_page.at("truncated").as_bool());
        const auto first_grant =
            jstr(first_page.at("grants").as_array()[0].as_object().at("grant"));
        const auto second_page = body_at(
            api.get(api.world_path("/grants?limit=1&after_grant=") + first_grant), 200);
        REQUIRE(second_page.at("grants").as_array().size() == 1);
        CHECK_FALSE(second_page.at("truncated").as_bool());
        const auto after_end = body_at(
            api.get(api.world_path("/grants?after_grant=") +
                    jstr(second_page.at("grants").as_array()[0].as_object().at("grant"))),
            200);
        CHECK(after_end.at("grants").as_array().empty());
        CHECK_FALSE(after_end.at("truncated").as_bool());
        require_error(api.get(api.world_path("/grants?limit=0")), 400, "validation_failed");
        require_error(api.get(api.world_path("/grants?limit=257")), 400, "validation_failed");
        require_error(api.get(api.world_path("/grants?after_grant=not-a-ulid")), 400,
                      "validation_failed");
        require_error(api.get(api.world_path(
                          "/grants?after_grant=00000000000000000000000000")),
                      400, "validation_failed");
        require_error(api.get(api.world_path("/grants?state=paused")), 400,
                      "validation_failed");
        require_error(api.get(api.world_path("/grants?state=")), 400, "validation_failed");
        require_error(api.get(api.world_path("/grants?principal=nope")), 400,
                      "validation_failed");
        require_error(api.get(api.world_path(
                          "/grants?principal=00000000000000000000000000")),
                      400, "validation_failed");
        require_error(api.get(api.world_path("/grants?role=Bad")), 400,
                      "validation_failed");
        require_error(api.get(api.world_path("/grants?role=owner")), 400,
                      "validation_failed");
    }
    const auto member_world = body_at(api.get(api.world_path(), "world-member-read"), 200);
    CHECK(number(member_world.at("permissions")) ==
          static_cast<std::int64_t>(editor_perms));
    CHECK(jstr(member_world.at("world")) == world_str);

    const auto freeze_command = pg->next_id<CommandId>();
    const auto frozen = body_at(
        api.post(api.world_path("/lifecycle"),
                 bj::object{{"lifecycle", "frozen"}, {"command", freeze_command.str()}}),
        200);
    require_committed_body(frozen, tenant_str, world_str, 5);
    const auto& freeze_effect = effect_at(frozen, "lifecycle_changed");
    CHECK(effect_string(freeze_effect, {"lifecycle"}) == "frozen");
    CHECK(jstr(body_at(api.get(api.world_path()), 200).at("lifecycle")) == "frozen");

    const auto frozen_grant_command = pg->next_id<CommandId>();
    require_error(api.post(api.world_path("/grants"),
                           api.grant_body(api.outsider, "editor", frozen_grant_command),
                           "world-writer-admin"),
                  409, "world.lifecycle_denied");

    const auto unfreeze_command = pg->next_id<CommandId>();
    const auto unfrozen = body_at(
        api.post(api.world_path("/lifecycle"),
                 bj::object{{"lifecycle", "active"}, {"command", unfreeze_command.str()}}),
        200);
    require_committed_body(unfrozen, tenant_str, world_str, 6);
    CHECK(effect_string(effect_at(unfrozen, "lifecycle_changed"), {"lifecycle"}) == "active");

    const auto reader_command = pg->next_id<CommandId>();
    auto reader_request = api.role_body("reader", w::perm_read_world, 0, reader_command);
    const auto published_reader = body_at(
        api.post(api.world_path("/roles"), reader_request), 200);
    require_committed_body(published_reader, tenant_str, world_str, 7);
    CHECK(effect_number(effect_at(published_reader, "role_published"),
                        {"role_revision", "revision"}) == 1);

    // Restart with a fresh Server/gateway/service over the same DB and config dir.
    {
        const auto editor_page = body_at(
            api.get(api.world_path("/roles?limit=1")), 200);
        REQUIRE(editor_page.at("roles").as_array().size() == 1);
        CHECK(jstr(editor_page.at("roles").as_array()[0].as_object().at("role")) == "editor");
        CHECK(editor_page.at("truncated").as_bool());
        const auto reader_page = body_at(
            api.get(api.world_path("/roles?limit=1&after_role=editor")), 200);
        REQUIRE(reader_page.at("roles").as_array().size() == 1);
        CHECK(jstr(reader_page.at("roles").as_array()[0].as_object().at("role")) == "reader");
        CHECK_FALSE(reader_page.at("truncated").as_bool());
        const auto end_page = body_at(
            api.get(api.world_path("/roles?after_role=reader")), 200);
        CHECK(end_page.at("roles").as_array().empty());
        CHECK_FALSE(end_page.at("truncated").as_bool());
        const auto all_roles = body_at(api.get(api.world_path("/roles")), 200);
        CHECK(all_roles.at("roles").as_array().size() == 2);
        CHECK_FALSE(all_roles.at("truncated").as_bool());
        require_error(api.get(api.world_path("/roles?limit=0")), 400, "validation_failed");
        require_error(api.get(api.world_path("/roles?limit=257")), 400, "validation_failed");
        require_error(api.get(api.world_path("/roles?after_role=Bad")), 400,
                      "validation_failed");
        require_error(api.get(api.world_path("/roles?after_role=owner")), 400,
                      "validation_failed");
        require_error(api.get(api.world_path("/roles?after_role=")), 400,
                      "validation_failed");
        const auto editor_only = body_at(
            api.get(api.world_path("/roles?name_prefix=ed")), 200);
        REQUIRE(editor_only.at("roles").as_array().size() == 1);
        CHECK(jstr(editor_only.at("roles").as_array()[0].as_object().at("role")) ==
              "editor");
        const auto reader_only = body_at(
            api.get(api.world_path("/roles?name_prefix=re")), 200);
        REQUIRE(reader_only.at("roles").as_array().size() == 1);
        CHECK(jstr(reader_only.at("roles").as_array()[0].as_object().at("role")) ==
              "reader");
        require_error(api.get(api.world_path("/roles?name_prefix=")), 400,
                      "validation_failed");
        require_error(api.get(api.world_path("/roles?name_prefix=Bad")), 400,
                      "validation_failed");
        require_error(api.get(api.world_path("/roles?name_prefix=1ed")), 400,
                      "validation_failed");
    }
    const auto roles_before_restart = body_at(api.get(api.world_path("/roles")), 200);
    const auto grants_before_restart = body_at(api.get(api.world_path("/grants")), 200);
    api.stop();
    api.start();
    const auto world_after_restart = body_at(api.get(api.world_path()), 200);
    CHECK(jstr(world_after_restart.at("lifecycle")) == "active");
    CHECK(number(world_after_restart.at("version").as_object().at("head")) == 7);
    CHECK(body_at(api.get(api.world_path("/roles")), 200) == roles_before_restart);
    CHECK(body_at(api.get(api.world_path("/grants")), 200) == grants_before_restart);
    const auto replayed_create = body_at(api.post("/v1/cell/worlds", create_body), 200);
    CHECK(replayed_create.at("replayed").as_bool());
    CHECK(replayed_create.at("receipt") == created.at("receipt"));
    const auto replayed_role = body_at(
        api.post(api.world_path("/roles"), role_request), 200);
    CHECK(replayed_role.at("replayed").as_bool());
    CHECK(replayed_role.at("receipt") == published_role.at("receipt"));
    const auto replayed_grant = body_at(
        api.post(api.world_path("/grants"), grant_writer_request), 200);
    CHECK(replayed_grant.at("replayed").as_bool());
    CHECK(replayed_grant.at("receipt") == granted_writer.at("receipt"));
    CHECK(effect_string(replayed_grant.at("effect").as_object(), {"grant", "grant_id"}) ==
          writer_grant_id);

    const auto revoke_command = pg->next_id<CommandId>();
    const auto revoke_request = bj::object{{"command", revoke_command.str()}};
    const auto revoked = body_at(
        api.post(api.world_path("/grants/" + writer_grant_id + "/revoke"), revoke_request),
        200);
    require_committed_body(revoked, tenant_str, world_str, 8);
    require_receipt(revoked.at("receipt").as_object(), tenant_str, world_str,
                    api.owner, revoke_command);
    const auto& revoke_effect = effect_at(revoked, "grant_revoked");
    CHECK(effect_string(revoke_effect, {"grant", "grant_id"}) == writer_grant_id);
    CHECK(effect_number(revoke_effect, {"cascaded_revocations"}) == 1);
    require_error(api.get(api.world_path(), "world-member-read"), 403,
                  "world.permission_denied");
    require_error(api.get(api.world_path(), "world-writer-read"), 403,
                  "world.permission_denied");
    const auto revoked_grants = body_at(api.get(api.world_path("/grants")), 200);
    CHECK_FALSE(revoked_grants.at("truncated").as_bool());
    const auto revoked_rows = revoked_grants.at("grants").as_array();
    REQUIRE(revoked_rows.size() == 2);
    for (const auto& row : revoked_rows) {
        const auto& object = row.as_object();
        CHECK(number(object.at("revoked_at_ms")) > 0);
        CHECK(number(object.at("effective_permissions")) == 0);
    }
    CHECK(body_at(api.get(api.world_path("/grants?state=active")), 200)
              .at("grants")
              .as_array()
              .empty());
    const auto revoked_only =
        body_at(api.get(api.world_path("/grants?state=revoked")), 200);
    CHECK(revoked_only.at("grants").as_array().size() == 2);
    const auto expired_only =
        body_at(api.get(api.world_path("/grants?state=expired")), 200);
    CHECK(expired_only.at("grants").as_array().empty());
    const auto replayed_revoke = body_at(
        api.post(api.world_path("/grants/" + writer_grant_id + "/revoke"), revoke_request),
        200);
    CHECK(replayed_revoke.at("replayed").as_bool());
    CHECK(replayed_revoke.at("receipt") == revoked.at("receipt"));
    CHECK(replayed_revoke.at("version") == revoked.at("version"));
    (void)member_grant_id;

    const auto remove_owner_command = pg->next_id<CommandId>();
    require_error(api.post(api.world_path("/owners/" + api.owner.str() + "/remove"),
                           bj::object{{"command", remove_owner_command.str()}}),
                  409, "world.last_owner");

    const auto archive_command = pg->next_id<CommandId>();
    const auto archived = body_at(
        api.post(api.world_path("/lifecycle"),
                 bj::object{{"lifecycle", "archived"}, {"command", archive_command.str()}}),
        200);
    require_committed_body(archived, tenant_str, world_str, 9);
    CHECK(effect_string(effect_at(archived, "lifecycle_changed"), {"lifecycle"}) == "archived");
    require_lifecycle_denied(api.post(
        api.world_path("/roles"),
        api.role_body("third", w::perm_read_world, 0, pg->next_id<CommandId>())));
    require_lifecycle_denied(api.post(
        api.world_path("/lifecycle"),
        bj::object{{"lifecycle", "active"},
                   {"command", pg->next_id<CommandId>().str()}}));
    const auto archived_read = body_at(api.get(api.world_path()), 200);
    CHECK(jstr(archived_read.at("lifecycle")) == "archived");
}

TEST_CASE("World PG HTTP lists readable worlds with bounded pages and permission filters",
          "[integration][api][cell][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world HTTP e2e skipped");
    WorldApiFixture api{*pg};

    require_error(api.get("/v1/cell/worlds", "world-owner-admin"), 403,
                  "insufficient_scope");
    require_error(api.get("/v1/cell/worlds?limit=0"), 400, "validation_failed");
    require_error(api.get("/v1/cell/worlds?limit=257"), 400, "validation_failed");
    require_error(api.get("/v1/cell/worlds?limit=abc"), 400, "validation_failed");
    require_error(api.get("/v1/cell/worlds?after_world=not-a-ulid"), 400,
                  "validation_failed");
    require_error(api.get("/v1/cell/worlds?after_world=00000000000000000000000000"),
                  400, "validation_failed");
    require_error(api.get("/v1/cell/worlds?lifecycle=unknown"), 400,
                  "validation_failed");
    require_error(api.get("/v1/cell/worlds?lifecycle="), 400, "validation_failed");
    require_error(api.get("/v1/cell/worlds?created_by=not-a-ulid"), 400,
                  "validation_failed");
    require_error(api.get("/v1/cell/worlds?created_by=00000000000000000000000000"),
                  400, "validation_failed");

    const auto created = body_at(
        api.post("/v1/cell/worlds", api.create_world_body(pg->next_id<CommandId>(),
                                                          "canon-list-v1")),
        201);
    const auto detail = body_at(api.get(api.world_path()), 200);

    auto listed = body_at(api.get("/v1/cell/worlds"), 200);
    CHECK(jstr(listed.at("tenant")) == api.tenant.str());
    CHECK_FALSE(listed.at("truncated").as_bool());
    auto worlds = listed.at("worlds").as_array();
    REQUIRE(worlds.size() == 1);
    const auto& item = worlds[0].as_object();
    CHECK(jstr(item.at("world")) == api.world_id.str());
    CHECK(number(item.at("canon_schema")) == 1);
    CHECK(jstr(item.at("canon_digest")) == jstr(detail.at("canon_digest")));
    CHECK(jstr(item.at("lifecycle")) == "active");
    CHECK(number(item.at("created_at_ms")) == number(detail.at("created_at_ms")));
    CHECK(jstr(item.at("created_by")) == jstr(detail.at("created_by")));
    CHECK(item.at("version") == detail.at("version"));
    CHECK(number(item.at("permissions")) ==
          static_cast<std::int64_t>(w::all_world_permissions));
    CHECK_FALSE(item.contains("canon_hex"));
    CHECK_FALSE(item.contains("owners"));

    // Valid cursor at/after the only world yields an empty, non-truncated page.
    listed = body_at(api.get("/v1/cell/worlds?after_world=" + api.world_id.str()), 200);
    CHECK(listed.at("worlds").as_array().empty());
    CHECK_FALSE(listed.at("truncated").as_bool());

    // Server-side filters narrow by lifecycle and creator without changing permission rules.
    listed = body_at(api.get("/v1/cell/worlds?lifecycle=active"), 200);
    worlds = listed.at("worlds").as_array();
    REQUIRE(worlds.size() == 1);
    CHECK(jstr(worlds[0].as_object().at("world")) == api.world_id.str());
    CHECK_FALSE(listed.at("truncated").as_bool());
    listed = body_at(api.get("/v1/cell/worlds?lifecycle=frozen"), 200);
    CHECK(listed.at("worlds").as_array().empty());
    listed = body_at(api.get("/v1/cell/worlds?lifecycle=archived"), 200);
    CHECK(listed.at("worlds").as_array().empty());
    listed = body_at(api.get("/v1/cell/worlds?created_by=" + api.owner.str()), 200);
    worlds = listed.at("worlds").as_array();
    REQUIRE(worlds.size() == 1);
    CHECK(jstr(worlds[0].as_object().at("created_by")) == api.owner.str());
    listed = body_at(api.get("/v1/cell/worlds?created_by=" + api.member.str()), 200);
    CHECK(listed.at("worlds").as_array().empty());
    listed = body_at(api.get("/v1/cell/worlds?lifecycle=active&created_by=" +
                                 api.owner.str() + "&limit=1"),
                     200);
    worlds = listed.at("worlds").as_array();
    REQUIRE(worlds.size() == 1);
    CHECK_FALSE(listed.at("truncated").as_bool());

    // Outsiders and members without a read grant see an empty list, not an error.
    for (const char* token : {"world-member-read", "world-outsider-read"}) {
        listed = body_at(api.get("/v1/cell/worlds", token), 200);
        CHECK(listed.at("worlds").as_array().empty());
        CHECK_FALSE(listed.at("truncated").as_bool());
    }

    // Granting member a read-only world role exposes only that world with its
    // effective permissions; revoking hides it again.
    const auto role_command = pg->next_id<CommandId>();
    const auto published = body_at(
        api.post(api.world_path("/roles"),
                 api.role_body("viewer", w::perm_read_world, 0, role_command)),
        200);
    require_committed_body(published, api.tenant.str(), api.world_id.str(), 2);
    const auto grant_command = pg->next_id<CommandId>();
    const auto granted = body_at(
        api.post(api.world_path("/grants"),
                 api.grant_body(api.member, "viewer", grant_command)),
        200);
    const auto grant_id = effect_string(effect_at(granted, "grant_issued"),
                                        {"grant", "grant_id"});
    listed = body_at(api.get("/v1/cell/worlds", "world-member-read"), 200);
    worlds = listed.at("worlds").as_array();
    REQUIRE(worlds.size() == 1);
    CHECK(jstr(worlds[0].as_object().at("world")) == api.world_id.str());
    CHECK(number(worlds[0].as_object().at("permissions")) ==
          static_cast<std::int64_t>(w::perm_read_world));
    require_error(api.get("/v1/cell/worlds?limit=257", "world-member-read"), 400,
                  "validation_failed");

    const auto revoke = body_at(
        api.post(api.world_path("/grants/" + grant_id + "/revoke"),
                 bj::object{{"command", pg->next_id<CommandId>().str()}}),
        200);
    require_committed_body(revoke, api.tenant.str(), api.world_id.str(), 4);
    listed = body_at(api.get("/v1/cell/worlds", "world-member-read"), 200);
    CHECK(listed.at("worlds").as_array().empty());
    CHECK_FALSE(listed.at("truncated").as_bool());
}

TEST_CASE("World PG HTTP pages world owners with keyset cursors",
          "[integration][api][cell][world]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL world HTTP e2e skipped");
    WorldApiFixture api{*pg};
    body_at(api.post("/v1/cell/worlds",
                     api.create_world_body(pg->next_id<CommandId>(), "canon-owners"),
                     "world-owner-admin"),
            201);

    // Listing owners requires read scope and world read permission.
    require_error(api.get(api.world_path("/owners"), "world-owner-admin"), 403,
                  "insufficient_scope");
    const auto initial = body_at(api.get(api.world_path("/owners")), 200);
    CHECK(jstr(initial.at("world")) == api.world_id.str());
    CHECK(jstr(initial.at("tenant")) == api.tenant.str());
    REQUIRE(initial.at("owners").as_array().size() == 1);
    CHECK(jstr(initial.at("owners").as_array()[0].as_object().at("principal")) ==
          api.owner.str());
    CHECK_FALSE(initial.at("truncated").as_bool());

    std::vector<std::string> expected{api.owner.str()};
    for (const PrincipalId& principal : {api.writer, api.member,
                                         pg->next_id<PrincipalId>(),
                                         pg->next_id<PrincipalId>()}) {
        body_at(api.post(api.world_path("/owners"),
                         bj::object{{"principal", principal.str()},
                                    {"command", pg->next_id<CommandId>().str()}},
                         "world-owner-admin"),
                200);
        expected.push_back(principal.str());
    }

    // Keyset walk with limit=2 visits all 5 owners across three non-overlapping pages.
    std::vector<std::string> walked;
    std::string after;
    while (true) {
        const std::string suffix =
            "/owners?limit=2" + (after.empty() ? "" : "&after_principal=" + after);
        const auto page = body_at(api.get(api.world_path(suffix)), 200);
        for (const auto& item : page.at("owners").as_array()) {
            const auto& obj = item.as_object();
            const auto principal = jstr(obj.at("principal"));
            CHECK(principal != PrincipalId{}.str());
            CHECK(obj.at("created_at_ms").is_int64());
            walked.push_back(principal);
        }
        if (!page.at("truncated").as_bool()) {
            CHECK(page.at("owners").as_array().size() == 1);
            break;
        }
        REQUIRE(page.at("owners").as_array().size() == 2);
        after = jstr(page.at("owners").as_array()[1].as_object().at("principal"));
    }
    REQUIRE(walked.size() == 5);
    for (const auto& principal : expected) {
        CHECK(std::count(walked.begin(), walked.end(), principal) == 1);
    }
    std::sort(walked.begin(), walked.end());
    auto sorted_expected = expected;
    std::sort(sorted_expected.begin(), sorted_expected.end());
    CHECK(walked == sorted_expected);

    // Outsider has no world read permission; malformed query values are strict 400.
    require_error(api.get(api.world_path("/owners"), "world-outsider-read"), 403,
                  "world.permission_denied");
    for (const char* suffix : {
             "/owners?limit=", "/owners?limit=0", "/owners?limit=257", "/owners?limit=abc",
             "/owners?after_principal=", "/owners?after_principal=not-a-ulid",
             "/owners?after_principal=00000000000000000000000000"}) {
        require_error(api.get(api.world_path(suffix)), 400, "validation_failed");
    }
}
