// Persistent director HTTP e2e: real in-process server -> CellServiceGateway ->
// CellService -> PostgreSQL director authority over seeded F5 timeline sessions.
// OLY_PG_DSN is required for this suite (otherwise SKIP).
//
// Exercises pause/resume/step/rate/inject/recall over HTTP, idempotent replay and
// identity conflicts, bounded injection/recall keyset pages, world permission grants
// (director/read), revocation and frozen/archived lifecycle, sealed branches, restart
// read-back/replay, the admin/read/reply service-token scope gates and explicit
// fail-closed behaviour when no director store is assembled.
#include "support/world_pg_fixture.hpp"

#include <oly/api/server.hpp>
#include <oly/app/cell_service_gateway.hpp>
#include <oly/cell_svc/cell_service.hpp>
#include <oly/cell_svc/director_service.hpp>
#include <oly/director/director.hpp>
#include <oly/director_pg/postgres_director_store.hpp>
#include <oly/memory_pg/postgres_memory_store.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

using namespace oly;
using namespace oly::test;
namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;
namespace w = oly::world;
namespace dp = oly::director_pg;
namespace mp = oly::memory_pg;
using tcp = net::ip::tcp;
using PgFixture = oly::test::cell_pg::Fixture;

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

std::string jstr(const bj::value& value) {
    const auto& text = value.as_string();
    return {text.c_str(), text.size()};
}

std::int64_t number(const bj::value& value) { return value.to_number<std::int64_t>(); }
double real(const bj::value& value) { return value.to_number<double>(); }

bj::object body_at(const http::response<http::string_body>& response, unsigned expected) {
    INFO("HTTP " << response.result_int() << ": " << response.body());
    REQUIRE(response.result_int() == expected);
    return bj::parse(response.body()).as_object();
}

void require_error(const http::response<http::string_body>& response, unsigned status,
                   std::string_view needle) {
    INFO("HTTP " << response.result_int() << ": " << response.body());
    REQUIRE(response.result_int() == status);
    CHECK(std::string_view{response.body()}.find(needle) != std::string_view::npos);
}

const bj::object& effect_of(const bj::object& body) {
    return body.at("effect").as_object();
}

const bj::object& director_of(const bj::object& body, const char* key = "director") {
    return body.at(key).as_object();
}

struct DirectorApiFixture {
    DirectorApiFixture(PgFixture& fixture, bool with_director, bool with_memory = true)
        : pg(fixture), director_enabled(with_director), owner(pg.next_id<PrincipalId>()),
          other(pg.next_id<PrincipalId>()),
          dir(std::filesystem::temp_directory_path() /
              ("oly-director-api-pg-" + pg.next_id<CommandId>().str())),
          director(with_director ? open_store() : nullptr),
          memory(with_memory ? open_memory_store() : nullptr) {
        world = world_pg::next_unassigned_world_with_tenant(pg, tenant);
        world_pg::seed_world_owner(pg, w::WorldKey{tenant, world}, owner);
        start();
    }

    ~DirectorApiFixture() {
        stop();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::shared_ptr<dp::PostgresDirectorStore> open_store() {
        dp::PostgresDirectorStoreOptions options;
        options.connection_string = pg.dsn;
        options.pool_size = 4;
        options.connect_timeout_seconds = 10;
        options.statement_timeout_ms = 30000;
        options.lock_timeout_ms = 5000;
        auto opened = dp::PostgresDirectorStore::open(std::move(options));
        if (!opened) FAIL("director store open: " << opened.error().code);
        return std::shared_ptr<dp::PostgresDirectorStore>{std::move(*opened)};
    }

    std::shared_ptr<mp::PostgresMemoryStore> open_memory_store() {
        mp::PostgresMemoryStoreOptions options;
        options.connection_string = pg.dsn;
        options.pool_size = 2;
        auto opened = mp::PostgresMemoryStore::open(std::move(options));
        if (!opened) FAIL("memory store open: " << opened.error().code);
        return std::shared_ptr<mp::PostgresMemoryStore>{std::move(*opened)};
    }

    std::shared_ptr<cell_svc::CellService> make_service() {
        cell_svc::CellServiceOptions options;
        options.store.connection_string = pg.dsn;
        options.store.connect_timeout_seconds = 10;
        options.store.statement_timeout_ms = 30000;
        options.store.lock_timeout_ms = 5000;
        options.store.verify_schema = true;
        options.signing_key.generation = cell::Generation{1};
        options.signing_key.secret.fill(std::byte{0x57});
        options.signing_key.issue_from = cell::UnixMillis{pg.now - 86400000};
        options.signing_key.issue_until = cell::UnixMillis{pg.now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        options.director_store = director;
        options.memory_store = memory;
        auto opened = cell_svc::CellService::open(std::move(options));
        if (!opened) FAIL("cell service open: " << opened.error().code);
        return std::shared_ptr<cell_svc::CellService>{std::move(*opened)};
    }

    void start() {
        api::ServerConfig config;
        config.port = 0;
        config.store_root = dir / "seg";
        config.snapshot_root = dir / "snap";
        config.session_loops = 1;
        config.cell.tenant = tenant.str();
        config.cell.owner_cell = pg.next_id<cell::CellId>().str();
        config.cell.owner_epoch = 1;
        config.cell.io_threads = 1;
        config.cell.gateway = std::make_shared<app::CellServiceGateway>(make_service());
        auto opened = api::Server::create(std::move(config));
        if (!opened) FAIL("Server::create: " << opened.error().code);
        server = std::move(*opened);
        server->auth().register_service_token("da-admin", owner, api::kScopeAdmin);
        server->auth().register_service_token("da-read", owner, api::kScopeRead);
        server->auth().register_service_token("da-reply", owner, api::kScopeReply);
        server->auth().register_service_token("db-admin", other, api::kScopeAdmin);
        server->auth().register_service_token("db-read", other, api::kScopeRead);
        const auto listening = server->start();
        REQUIRE(listening.has_value());
        port = *listening;
    }

    void stop() {
        if (server) server->stop();
        server.reset();
    }

    void restart() {
        stop();
        director.reset();
        if (director_enabled) director = open_store();
        start();
    }

    // Seeds an F5 timeline session row directly. This suite exercises the director
    // control plane; the F5 timeline lifecycle itself is covered by its own PG/HTTP
    // suites. Root shape and canonical scope are still validated by migration triggers.
    SessionId seed_session(std::uint64_t committed_seq, bool sealed = false) {
        const SessionId session = pg.next_id<SessionId>();
        const SessionId canon = pg.next_id<SessionId>();
        cell_pg::Args args;
        args.id(tenant);
        args.id(world);
        args.id(session);
        args.id(canon);
        args.integer(static_cast<std::int64_t>(committed_seq));
        args.integer(sealed ? world_pg::wall_now(pg.conn) : -1);
        cell_pg::sql(pg.conn,
            "INSERT INTO oly_cell.lineage_sessions (tenant_id, world_id, session_id, "
            "parent_session_id, fork_offset, canon_session_id, committed_seq, depth, "
            "sandbox, sealed_at_ms, revision, created_at_ms, updated_at_ms) "
            "VALUES ($1, $2, $3, NULL, 0, $4, $5, 0, false, "
            "NULLIF($6::bigint, -1), 1, oly_cell.wall_ms(), oly_cell.wall_ms())", args);
        return session;
    }

    w::GrantId grant_role(PrincipalId grantee, std::string_view role_name,
                          w::PermissionMask permissions,
                          std::optional<std::int64_t> expires_at = std::nullopt) {
        const auto now = world_pg::wall_now(pg.conn);
        cell_pg::Args role;
        role.id(tenant);
        role.id(world);
        role.add(std::string{role_name});
        role.integer(static_cast<std::int64_t>(permissions));
        role.id(owner);
        cell_pg::sql(pg.conn,
            "INSERT INTO oly_cell.world_roles (tenant_id, world_id, role_name, revision, "
            "permissions, max_delegation_depth, created_at_ms, created_by) "
            "VALUES ($1, $2, $3, 1, $4, 0, oly_cell.wall_ms(), $5)", role);
        const auto grant_id = pg.next_id<w::GrantId>();
        cell_pg::Args grant;
        grant.id(tenant);
        grant.id(world);
        grant.id(grant_id);
        grant.id(grantee);
        grant.add(std::string{role_name});
        grant.id(owner);
        grant.integer(now - 1000);
        grant.integer(expires_at.value_or(-1));
        cell_pg::sql(pg.conn,
            "INSERT INTO oly_cell.world_grants (tenant_id, world_id, grant_id, "
            "principal_id, role_name, role_revision, extra_permissions, parent_grant_id, "
            "delegation_depth, remaining_delegation, granted_by, issued_at_ms, "
            "expires_at_ms) VALUES ($1, $2, $3, $4, $5, 1, 0, NULL, 0, 0, $6, $7, "
            "NULLIF($8::bigint, -1))", grant);
        return grant_id;
    }

    void revoke_grant(w::GrantId grant_id) {
        cell_pg::Args args;
        args.id(tenant);
        args.id(world);
        args.id(grant_id);
        cell_pg::sql(pg.conn,
            "UPDATE oly_cell.world_grants SET revoked_at_ms = oly_cell.wall_ms() "
            "WHERE tenant_id = $1 AND world_id = $2 AND grant_id = $3", args);
    }

    void set_lifecycle(const char* lifecycle) {
        cell_pg::Args args;
        args.id(tenant);
        args.id(world);
        args.add(std::string{lifecycle});
        cell_pg::sql(pg.conn,
            "UPDATE oly_cell.worlds SET lifecycle = $3::oly_cell.lifecycle "
            "WHERE tenant_id = $1 AND world_id = $2", args);
    }

    // ── paths & requests ───────────────────────────────────────────────────
    std::string director_path(const SessionId& session, std::string_view op = {}) const {
        std::string out = "/v1/cell/worlds/" + world.str() + "/timeline/sessions/" +
                          session.str() + "/director";
        if (!op.empty()) out += "/" + std::string{op};
        return out;
    }

    http::response<http::string_body> get(const std::string& target,
                                          const std::string& token) const {
        return http_call(port, http::verb::get, target, {}, token);
    }

    http::response<http::string_body> post(const std::string& target, const bj::object& body,
                                           const std::string& token) const {
        return http_call(port, http::verb::post, target, bj::serialize(body), token);
    }

    static bj::object pause_body(const char* mode, const CommandId& command) {
        return {{"mode", mode}, {"command", command.str()}};
    }

    static bj::object command_body(const CommandId& command) {
        return {{"command", command.str()}};
    }

    static bj::object step_body(std::int64_t n, const CommandId& command) {
        return {{"n", n}, {"command", command.str()}};
    }

    static bj::object rate_body(double rate, const CommandId& command) {
        return {{"rate", rate}, {"command", command.str()}};
    }

    static bj::object inject_body(const std::optional<const char*>& kind,
                                  const std::string& text, const CommandId& command) {
        bj::object body{{"text", text}, {"command", command.str()}};
        if (kind) body["kind"] = *kind;
        return body;
    }

    std::string memory_apply_path() const {
        return "/v1/cell/director/memory-translations/apply";
    }

    std::string recall_path(const SessionId& session, const std::string& q) const {
        return "/v1/cell/worlds/" + world.str() + "/memories/recall?persona=" + owner.str() +
               "&session=" + session.str() + "&q=" + q;
    }

    static bj::object recall_body(std::int64_t target_seq, const std::optional<const char*>& reason,
                                  const CommandId& command) {
        bj::object body{{"target_seq", target_seq}, {"command", command.str()}};
        if (reason) body["reason"] = *reason;
        return body;
    }

    PgFixture& pg;
    bool director_enabled{false};
    cell::TenantId tenant;
    PrincipalId owner;
    PrincipalId other;
    w::WorldId world;
    std::filesystem::path dir;
    std::shared_ptr<dp::PostgresDirectorStore> director;
    std::shared_ptr<mp::PostgresMemoryStore> memory;
    std::unique_ptr<api::Server> server;
    std::uint16_t port{};
};

} // namespace

TEST_CASE("Director HTTP control flow: pause, step, rate, resume, replay and errors",
          "[integration][api][cell][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director HTTP e2e skipped");
    DirectorApiFixture api{*pg, true};
    const SessionId session = api.seed_session(4);
    const SessionId other_session = api.seed_session(0);

    // GET uninitialized state (read token), canonical defaults, no materialized row.
    auto state_body = body_at(api.get(api.director_path(session), "da-read"), 200);
    CHECK(jstr(state_body.at("state")) == "ok");
    CHECK(jstr(state_body.at("tenant")) == api.tenant.str());
    CHECK(jstr(state_body.at("world")) == api.world.str());
    {
        const auto& director = director_of(state_body);
        CHECK(jstr(director.at("session")) == session.str());
        CHECK(jstr(director.at("mode")) == "paused_autonomy");
        CHECK(number(director.at("rate_q16")) == 65536);
        CHECK(real(director.at("rate")) == 1.0);
        CHECK(number(director.at("steps_issued")) == 0);
        CHECK(number(director.at("injections_total")) == 0);
        CHECK(number(director.at("recalls_total")) == 0);
        CHECK(number(director.at("revision")) == 0);
        CHECK_FALSE(director.at("initialized").as_bool());
        CHECK(director.at("created_at_ms").is_null());
        CHECK(director.at("updated_at_ms").is_null());
    }
    CHECK(world_pg::count_rows(
              pg->conn,
              "SELECT count(*) FROM oly_cell.director_states WHERE tenant_id = $1 "
              "AND world_id = $2",
              [&] {
                  cell_pg::Args args;
                  args.id(api.tenant);
                  args.id(api.world);
                  return args;
              }()) == 0);

    // Service-token scope gates and world permission denial.
    require_error(api.get(api.director_path(session), "da-reply"), 403, "insufficient_scope");
    require_error(api.post(api.director_path(session, "pause"),
                           DirectorApiFixture::pause_body("autonomy", pg->next_id<CommandId>()),
                           "da-read"),
                  403, "insufficient_scope");
    require_error(api.post(api.director_path(session, "pause"),
                           DirectorApiFixture::pause_body("autonomy", pg->next_id<CommandId>()),
                           "da-reply"),
                  403, "insufficient_scope");
    require_error(api.post(api.director_path(session, "pause"),
                           DirectorApiFixture::pause_body("autonomy", pg->next_id<CommandId>()),
                           "db-admin"),
                  403, "director.permission_denied");
    require_error(api.get(api.director_path(session), "db-read"), 403,
                  "director.permission_denied");

    // Explicitly resume before allowing autonomous execution; pause then disables it.
    const auto initial_resume_body =
        DirectorApiFixture::command_body(pg->next_id<CommandId>());
    auto initial_resume = body_at(api.post(api.director_path(session, "resume"),
                                           initial_resume_body, "da-admin"), 200);
    CHECK(jstr(effect_of(initial_resume).at("mode")) == "running");
    CHECK(number(effect_of(initial_resume).at("revision")) == 1);

    // pause(autonomy) creates revision 2; replay returns replayed=true and same effect.
    const CommandId pause_cmd = pg->next_id<CommandId>();
    const auto pause_body = DirectorApiFixture::pause_body("autonomy", pause_cmd);
    auto paused = body_at(api.post(api.director_path(session, "pause"), pause_body,
                                   "da-admin"),
                          200);
    CHECK(jstr(paused.at("state")) == "paused");
    CHECK_FALSE(paused.at("replayed").as_bool());
    CHECK(jstr(effect_of(paused).at("mode")) == "paused_autonomy");
    CHECK(number(effect_of(paused).at("revision")) == 2);
    CHECK(effect_of(paused).at("initialized").as_bool());
    CHECK(number(effect_of(paused).at("created_at_ms")) > 0);
    CHECK(number(effect_of(paused).at("updated_at_ms")) >=
          number(effect_of(paused).at("created_at_ms")));
    const auto paused_effect = effect_of(paused);
    auto replay_pause = body_at(api.post(api.director_path(session, "pause"), pause_body,
                                         "da-admin"),
                                200);
    CHECK(replay_pause.at("replayed").as_bool());
    CHECK(effect_of(replay_pause) == paused_effect);
    require_error(api.post(api.director_path(session, "pause"),
                           DirectorApiFixture::pause_body("autonomy",
                                                          pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.state_conflict");

    // step while paused advances steps and keeps mode; invalid counts are 400.
    const CommandId step_cmd = pg->next_id<CommandId>();
    const auto step_body = DirectorApiFixture::step_body(2, step_cmd);
    auto stepped = body_at(api.post(api.director_path(session, "step"), step_body,
                                    "da-admin"),
                           200);
    CHECK(jstr(stepped.at("state")) == "stepped");
    CHECK(jstr(effect_of(stepped).at("mode")) == "paused_autonomy");
    CHECK(number(effect_of(stepped).at("steps_issued")) == 2);
    CHECK(number(effect_of(stepped).at("revision")) == 3);
    require_error(api.post(api.director_path(session, "step"),
                           DirectorApiFixture::step_body(0, pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "director.invalid_step");
    require_error(api.post(api.director_path(session, "step"),
                           DirectorApiFixture::step_body(17, pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "director.invalid_step");
    require_error(api.post(api.director_path(session, "step"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "validation_failed");
    require_error(api.post(api.director_path(session, "step"),
                           DirectorApiFixture::step_body(-1, pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "validation_failed");

    // rate is a decimal JSON number in 0.25..16; integer conversion is exact.
    auto rated = body_at(api.post(api.director_path(session, "rate"),
                                  DirectorApiFixture::rate_body(0.5, pg->next_id<CommandId>()),
                                  "da-admin"),
                         200);
    CHECK(jstr(rated.at("state")) == "rate_set");
    CHECK(number(effect_of(rated).at("rate_q16")) == 32768);
    CHECK(real(effect_of(rated).at("rate")) == 0.5);
    CHECK(number(effect_of(rated).at("revision")) == 4);
    auto rated_int = body_at(api.post(api.director_path(session, "rate"),
                                      DirectorApiFixture::rate_body(2, pg->next_id<CommandId>()),
                                      "da-admin"),
                             200);
    CHECK(number(effect_of(rated_int).at("rate_q16")) == 131072);
    CHECK(real(effect_of(rated_int).at("rate")) == 2.0);
    require_error(api.post(api.director_path(session, "rate"),
                           DirectorApiFixture::rate_body(0.1, pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "validation_failed");
    require_error(api.post(api.director_path(session, "rate"),
                           DirectorApiFixture::rate_body(17, pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "validation_failed");
    require_error(api.post(api.director_path(session, "rate"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "validation_failed");

    // pause(full) escalates from paused_autonomy; replay of the old step returns the
    // current head without repeating the increment.
    auto frozen = body_at(api.post(api.director_path(session, "pause"),
                                   DirectorApiFixture::pause_body("full",
                                                                  pg->next_id<CommandId>()),
                                   "da-admin"),
                          200);
    CHECK(jstr(effect_of(frozen).at("mode")) == "paused_full");
    CHECK(number(effect_of(frozen).at("revision")) == 6);
    CHECK(number(effect_of(frozen).at("steps_issued")) == 2);
    auto late_step_replay =
        body_at(api.post(api.director_path(session, "step"), step_body, "da-admin"), 200);
    CHECK(late_step_replay.at("replayed").as_bool());
    CHECK(jstr(effect_of(late_step_replay).at("mode")) == "paused_full");
    CHECK(number(effect_of(late_step_replay).at("steps_issued")) == 2);
    CHECK(number(effect_of(late_step_replay).at("revision")) == 6);
    require_error(api.post(api.director_path(session, "pause"),
                           DirectorApiFixture::pause_body("full", pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.state_conflict");
    require_error(api.post(api.director_path(session, "pause"),
                           DirectorApiFixture::pause_body("autonomy",
                                                          pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.state_conflict");
    require_error(api.post(api.director_path(session, "pause"),
                           DirectorApiFixture::pause_body("running",
                                                          pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "validation_failed");

    const CommandId resume_cmd = pg->next_id<CommandId>();
    const auto resume_body = DirectorApiFixture::command_body(resume_cmd);
    auto resumed = body_at(api.post(api.director_path(session, "resume"), resume_body,
                                    "da-admin"),
                           200);
    CHECK(jstr(resumed.at("state")) == "resumed");
    CHECK(jstr(effect_of(resumed).at("mode")) == "running");
    CHECK(number(effect_of(resumed).at("revision")) == 7);
    require_error(api.post(api.director_path(session, "resume"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.state_conflict");
    require_error(api.post(api.director_path(session, "step"),
                           DirectorApiFixture::step_body(1, pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.not_paused");
    // Same command id on another session is an identity conflict (digest differs).
    require_error(api.post(api.director_path(other_session, "resume"), resume_body,
                           "da-admin"),
                  409, "director.identity_conflict");
    // Unknown sessions and worlds are 404.
    require_error(api.get(api.director_path(pg->next_id<SessionId>()), "da-read"), 404,
                  "director.session_not_found");
    require_error(api.post(api.director_path(pg->next_id<SessionId>(), "resume"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "da-admin"),
                  404, "director.session_not_found");
    const std::string missing_world_path =
        "/v1/cell/worlds/" + pg->next_id<w::WorldId>().str() +
        "/timeline/sessions/" + session.str() + "/director";
    require_error(api.get(missing_world_path, "da-read"), 404, "director.world_not_found");
}

TEST_CASE("Director HTTP injections and recalls: idempotent, bounded pages and permissions",
          "[integration][api][cell][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director HTTP e2e skipped");
    DirectorApiFixture api{*pg, true};
    const SessionId session = api.seed_session(5);

    const CommandId inject_one_cmd = pg->next_id<CommandId>();
    const auto inject_one_body =
        DirectorApiFixture::inject_body("narration", "初雪\n落在港口。", inject_one_cmd);
    auto first = body_at(api.post(api.director_path(session, "inject"), inject_one_body,
                                  "da-admin"),
                         201);
    CHECK(jstr(first.at("state")) == "injected");
    CHECK_FALSE(first.at("replayed").as_bool());
    CHECK(number(effect_of(first).at("director").as_object().at("injections_total")) == 1);
    CHECK(number(effect_of(first).at("director").as_object().at("revision")) == 1);
    const auto& first_inj = effect_of(first).at("injection").as_object();
    CHECK(number(first_inj.at("seq")) == 1);
    CHECK(jstr(first_inj.at("kind")) == "narration");
    CHECK(jstr(first_inj.at("text")) == "初雪\n落在港口。");
    CHECK(jstr(first_inj.at("actor")) == api.owner.str());
    CHECK(jstr(first_inj.at("command")) == inject_one_cmd.str());
    CHECK(number(first_inj.at("created_at_ms")) > 0);
    const std::string first_id = jstr(first_inj.at("injection_id"));
    const auto first_effect = effect_of(first);

    auto replay_inject = body_at(api.post(api.director_path(session, "inject"),
                                          inject_one_body, "da-admin"),
                                 200);
    CHECK(replay_inject.at("replayed").as_bool());
    CHECK(effect_of(replay_inject) == first_effect);

    // Different command with same text appends seq 2; explicit kind defaults to narration.
    const auto inject_two_body =
        DirectorApiFixture::inject_body(std::nullopt, "wind", pg->next_id<CommandId>());
    auto second = body_at(api.post(api.director_path(session, "inject"), inject_two_body,
                                   "da-admin"),
                          201);
    CHECK(number(effect_of(second).at("injection").as_object().at("seq")) == 2);
    CHECK(jstr(effect_of(second).at("injection").as_object().at("kind")) == "narration");
    const auto inject_three_body =
        DirectorApiFixture::inject_body("ambient", "rain", pg->next_id<CommandId>());
    auto third = body_at(api.post(api.director_path(session, "inject"), inject_three_body,
                                  "da-admin"),
                         201);
    CHECK(number(effect_of(third).at("injection").as_object().at("seq")) == 3);
    const auto inject_four_body =
        DirectorApiFixture::inject_body("ambient", "fog", pg->next_id<CommandId>());
    auto fourth = body_at(api.post(api.director_path(session, "inject"), inject_four_body,
                                   "da-admin"),
                          201);
    CHECK(number(effect_of(fourth).at("injection").as_object().at("seq")) == 4);

    // Invalid text/kind/body shapes.
    require_error(api.post(api.director_path(session, "inject"),
                           DirectorApiFixture::inject_body("narration", "",
                                                           pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "director.invalid_text");
    require_error(api.post(api.director_path(session, "inject"),
                           DirectorApiFixture::inject_body("narration", "bad\x01byte",
                                                           pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "director.invalid_text");
    require_error(api.post(api.director_path(session, "inject"),
                           DirectorApiFixture::inject_body("narration",
                                                           std::string(16 * 1024 + 1, 'a'),
                                                           pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "director.invalid_text");
    require_error(api.post(api.director_path(session, "inject"),
                           DirectorApiFixture::inject_body("scene_event", "x",
                                                           pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "validation_failed");
    require_error(api.post(api.director_path(session, "inject"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "validation_failed");
    require_error(api.post(api.director_path(session, "inject"),
                           DirectorApiFixture::inject_body("narration", "x",
                                                           pg->next_id<CommandId>()),
                           "da-read"),
                  403, "insufficient_scope");

    // Recalls: mark-only, committed target bound, uniqueness, replay and reasons.
    const CommandId recall_five_cmd = pg->next_id<CommandId>();
    const auto recall_five_body =
        DirectorApiFixture::recall_body(5, "out-of-character", recall_five_cmd);
    auto recalled = body_at(api.post(api.director_path(session, "recall"),
                                     recall_five_body, "da-admin"),
                            201);
    CHECK(jstr(recalled.at("state")) == "recalled");
    CHECK(number(effect_of(recalled).at("director").as_object().at("recalls_total")) == 1);
    const auto& recalled_row = effect_of(recalled).at("recall").as_object();
    CHECK(number(recalled_row.at("target_seq")) == 5);
    CHECK(jstr(recalled_row.at("reason")) == "out-of-character");
    CHECK(jstr(recalled_row.at("actor")) == api.owner.str());
    CHECK(number(recalled_row.at("created_at_ms")) > 0);
    const auto recalled_effect = effect_of(recalled);
    auto replay_recall = body_at(api.post(api.director_path(session, "recall"),
                                          recall_five_body, "da-admin"),
                                 200);
    CHECK(replay_recall.at("replayed").as_bool());
    CHECK(effect_of(replay_recall) == recalled_effect);
    require_error(api.post(api.director_path(session, "recall"),
                           DirectorApiFixture::recall_body(5, "again",
                                                           pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.already_recalled");
    require_error(api.post(api.director_path(session, "recall"),
                           DirectorApiFixture::recall_body(6, std::nullopt,
                                                           pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.target_not_committed");
    auto recalled_three = body_at(api.post(api.director_path(session, "recall"),
                                           DirectorApiFixture::recall_body(3, std::nullopt,
                                                                           pg->next_id<CommandId>()),
                                           "da-admin"),
                                  201);
    CHECK(number(effect_of(recalled_three).at("director").as_object().at("recalls_total")) == 2);
    CHECK(jstr(effect_of(recalled_three).at("recall").as_object().at("reason")) == "");
    require_error(api.post(api.director_path(session, "recall"),
                           DirectorApiFixture::recall_body(2, "非ASCII",
                                                           pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "director.invalid_reason");
    require_error(api.post(api.director_path(session, "recall"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "validation_failed");
    require_error(api.post(api.director_path(session, "recall"),
                           DirectorApiFixture::recall_body(1, "why", pg->next_id<CommandId>()),
                           "da-reply"),
                  403, "insufficient_scope");

    // Bounded keyset pages over HTTP.
    auto page_one = body_at(api.get(api.director_path(session, "injections") + "?limit=2",
                                    "da-read"),
                            200);
    CHECK(jstr(page_one.at("state")) == "ok");
    REQUIRE(page_one.at("injections").as_array().size() == 2);
    CHECK(number(page_one.at("injections").as_array()[0].as_object().at("seq")) == 1);
    CHECK(number(page_one.at("injections").as_array()[1].as_object().at("seq")) == 2);
    CHECK(jstr(page_one.at("injections").as_array()[0].as_object().at("injection_id")) ==
          first_id);
    CHECK(page_one.at("truncated").as_bool());
    auto page_two = body_at(api.get(api.director_path(session, "injections") +
                                        "?limit=2&after_seq=2",
                                    "da-read"),
                            200);
    REQUIRE(page_two.at("injections").as_array().size() == 2);
    CHECK(number(page_two.at("injections").as_array()[0].as_object().at("seq")) == 3);
    CHECK(number(page_two.at("injections").as_array()[1].as_object().at("seq")) == 4);
    CHECK_FALSE(page_two.at("truncated").as_bool());
    auto page_empty = body_at(api.get(api.director_path(session, "injections") +
                                          "?after_seq=99",
                                     "da-read"),
                              200);
    CHECK(page_empty.at("injections").as_array().empty());
    CHECK_FALSE(page_empty.at("truncated").as_bool());

    auto recalls_one = body_at(api.get(api.director_path(session, "recalls") + "?limit=1",
                                       "da-read"),
                               200);
    REQUIRE(recalls_one.at("recalls").as_array().size() == 1);
    CHECK(number(recalls_one.at("recalls").as_array()[0].as_object().at("target_seq")) == 3);
    CHECK(recalls_one.at("truncated").as_bool());
    auto recalls_two = body_at(api.get(api.director_path(session, "recalls") +
                                           "?limit=1&after_seq=3",
                                       "da-read"),
                               200);
    REQUIRE(recalls_two.at("recalls").as_array().size() == 1);
    CHECK(number(recalls_two.at("recalls").as_array()[0].as_object().at("target_seq")) == 5);
    CHECK_FALSE(recalls_two.at("truncated").as_bool());
    require_error(api.get(api.director_path(session, "injections") + "?limit=0", "da-read"),
                  400, "validation_failed");
    require_error(api.get(api.director_path(session, "injections") + "?limit=257",
                          "da-read"),
                  400, "validation_failed");
    require_error(api.get(api.director_path(session, "injections") + "?after_seq=0",
                          "da-read"),
                  400, "validation_failed");
    require_error(api.get(api.director_path(session, "recalls") + "?after_seq=abc",
                          "da-read"),
                  400, "validation_failed");
    require_error(api.get(api.director_path(session, "injections"), "da-reply"), 403,
                  "insufficient_scope");
    require_error(api.get(api.director_path(session, "injections"), "db-read"), 403,
                  "director.permission_denied");

    // A world grant with read+director lets the other principal write and read; revoking
    // the grant denies immediately in the next request transaction.
    const auto grant_id = api.grant_role(api.other, "http_director",
                                         w::perm_read_world | w::perm_director);
    auto other_inject = body_at(api.post(api.director_path(session, "inject"),
                                         DirectorApiFixture::inject_body("narration", "by other",
                                                                         pg->next_id<CommandId>()),
                                         "db-admin"),
                                201);
    CHECK(number(effect_of(other_inject).at("injection").as_object().at("seq")) == 5);
    CHECK(jstr(effect_of(other_inject).at("injection").as_object().at("actor")) ==
          api.other.str());
    REQUIRE(api.get(api.director_path(session), "db-read").result_int() == 200);
    api.revoke_grant(grant_id);
    require_error(api.get(api.director_path(session), "db-read"), 403,
                  "director.permission_denied");
    require_error(api.post(api.director_path(session, "pause"),
                           DirectorApiFixture::pause_body("autonomy", pg->next_id<CommandId>()),
                           "db-admin"),
                  403, "director.permission_denied");

    // Read-only world grant can read but never write.
    api.grant_role(api.other, "http_reader", w::perm_read_world);
    REQUIRE(api.get(api.director_path(session), "db-read").result_int() == 200);
    require_error(api.post(api.director_path(session, "pause"),
                           DirectorApiFixture::pause_body("autonomy", pg->next_id<CommandId>()),
                           "db-admin"),
                  403, "director.permission_denied");
}

TEST_CASE("Director HTTP sealed sessions, restart replay and lifecycle gating",
          "[integration][api][cell][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director HTTP e2e skipped");
    DirectorApiFixture api{*pg, true};
    const SessionId sealed = api.seed_session(2, true);
    const SessionId session = api.seed_session(4);

    // Sealed branch: auditable read, every mutation rejected.
    auto sealed_state = body_at(api.get(api.director_path(sealed), "da-read"), 200);
    CHECK_FALSE(director_of(sealed_state).at("initialized").as_bool());
    for (const auto& [op, body] : std::vector<std::pair<const char*, bj::object>>{
             {"pause", DirectorApiFixture::pause_body("autonomy", pg->next_id<CommandId>())},
             {"resume", DirectorApiFixture::command_body(pg->next_id<CommandId>())},
             {"step", DirectorApiFixture::step_body(1, pg->next_id<CommandId>())},
             {"rate", DirectorApiFixture::rate_body(2.0, pg->next_id<CommandId>())},
             {"inject", DirectorApiFixture::inject_body("narration", "late",
                                                        pg->next_id<CommandId>())},
             {"recall", DirectorApiFixture::recall_body(1, std::nullopt,
                                                        pg->next_id<CommandId>())},
         }) {
        require_error(api.post(api.director_path(sealed, op), body, "da-admin"), 409,
                      "director.session_sealed");
    }

    // Persist state/directives, then restart the server and both authorities.
    REQUIRE(api.post(api.director_path(session, "resume"),
                     DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                     "da-admin").result_int() == 200);
    const CommandId pause_cmd = pg->next_id<CommandId>();
    const auto pause_body = DirectorApiFixture::pause_body("autonomy", pause_cmd);
    REQUIRE(api.post(api.director_path(session, "pause"), pause_body, "da-admin")
                .result_int() == 200);
    const CommandId inject_cmd = pg->next_id<CommandId>();
    const auto inject_body =
        DirectorApiFixture::inject_body("narration", "keep across restart", inject_cmd);
    auto injected = body_at(api.post(api.director_path(session, "inject"), inject_body,
                                     "da-admin"),
                            201);
    const std::string injection_id =
        jstr(effect_of(injected).at("injection").as_object().at("injection_id"));
    const CommandId recall_cmd = pg->next_id<CommandId>();
    const auto recall_body = DirectorApiFixture::recall_body(3, "note", recall_cmd);
    REQUIRE(api.post(api.director_path(session, "recall"), recall_body, "da-admin")
                .result_int() == 201);

    api.restart();
    auto state = body_at(api.get(api.director_path(session), "da-read"), 200);
    const auto& director = director_of(state);
    CHECK(director.at("initialized").as_bool());
    CHECK(jstr(director.at("mode")) == "paused_autonomy");
    CHECK(number(director.at("injections_total")) == 1);
    CHECK(number(director.at("recalls_total")) == 1);
    CHECK(number(director.at("revision")) == 4);
    auto injections = body_at(api.get(api.director_path(session, "injections"), "da-read"),
                              200);
    REQUIRE(injections.at("injections").as_array().size() == 1);
    const auto& inj_row = injections.at("injections").as_array()[0].as_object();
    CHECK(jstr(inj_row.at("injection_id")) == injection_id);
    CHECK(jstr(inj_row.at("text")) == "keep across restart");
    auto recalls = body_at(api.get(api.director_path(session, "recalls"), "da-read"), 200);
    REQUIRE(recalls.at("recalls").as_array().size() == 1);
    CHECK(number(recalls.at("recalls").as_array()[0].as_object().at("target_seq")) == 3);

    auto replay_inject = body_at(api.post(api.director_path(session, "inject"), inject_body,
                                          "da-admin"),
                                 200);
    CHECK(replay_inject.at("replayed").as_bool());
    CHECK(jstr(effect_of(replay_inject).at("injection").as_object().at("injection_id")) ==
          injection_id);
    auto replay_pause = body_at(api.post(api.director_path(session, "pause"), pause_body,
                                         "da-admin"),
                                200);
    CHECK(replay_pause.at("replayed").as_bool());
    CHECK(number(effect_of(replay_pause).at("revision")) == 4);
    auto replay_recall = body_at(api.post(api.director_path(session, "recall"), recall_body,
                                          "da-admin"),
                                 200);
    CHECK(replay_recall.at("replayed").as_bool());
    CHECK(number(effect_of(replay_recall).at("recall").as_object().at("target_seq")) == 3);

    // Frozen world rejects writes but stays readable; archived stays readable too.
    api.set_lifecycle("frozen");
    require_error(api.post(api.director_path(session, "pause"),
                           DirectorApiFixture::pause_body("full", pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.lifecycle_denied");
    require_error(api.post(api.director_path(session, "inject"),
                           DirectorApiFixture::inject_body("ambient", "held",
                                                           pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.lifecycle_denied");
    REQUIRE(api.get(api.director_path(session), "da-read").result_int() == 200);
    api.set_lifecycle("archived");
    require_error(api.post(api.director_path(session, "resume"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.lifecycle_denied");
    REQUIRE(api.get(api.director_path(session), "da-read").result_int() == 200);
}

TEST_CASE("Director HTTP without a store fails closed (director.unavailable)",
          "[integration][api][cell][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director HTTP e2e skipped");
    DirectorApiFixture api{*pg, false};
    const SessionId session = api.seed_session(1);

    require_error(api.get(api.director_path(session), "da-read"), 503,
                  "director.unavailable");
    require_error(api.get(api.director_path(session, "injections"), "da-read"), 503,
                  "director.unavailable");
    require_error(api.get(api.director_path(session, "recalls"), "da-read"), 503,
                  "director.unavailable");
    require_error(api.post(api.director_path(session, "pause"),
                           DirectorApiFixture::pause_body("autonomy", pg->next_id<CommandId>()),
                           "da-admin"),
                  503, "director.unavailable");
    require_error(api.post(api.director_path(session, "inject"),
                           DirectorApiFixture::inject_body("narration", "x",
                                                           pg->next_id<CommandId>()),
                           "da-admin"),
                  503, "director.unavailable");
    require_error(api.post(api.director_path(session, "recall"),
                           DirectorApiFixture::recall_body(1, std::nullopt,
                                                           pg->next_id<CommandId>()),
                           "da-admin"),
                  503, "director.unavailable");
    // Scope gates stay ahead of store availability.
    require_error(api.get(api.director_path(session), "da-reply"), 403, "insufficient_scope");
    const std::string batch_path = "/v1/cell/worlds/" + api.world.str() +
                                   "/timeline/director/batches";
    bj::object batch_body{{"command", pg->next_id<CommandId>().str()}, {"action", "resume"}};
    bj::array batch_sessions;
    batch_sessions.push_back(bj::value{session.str()});
    batch_body["sessions"] = std::move(batch_sessions);
    require_error(api.post(batch_path, batch_body, "da-admin"), 503,
                  "director.unavailable");
    require_error(api.get(batch_path, "da-read"), 503, "director.unavailable");
    require_error(api.get(batch_path + "/" +
                              pg->next_id<director::DirectorBatchId>().str(),
                          "da-read"),
                  503, "director.unavailable");
}

TEST_CASE("Director HTTP runtime turns: tick, replay, paging and scope gates",
          "[integration][api][cell][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director HTTP e2e skipped");
    DirectorApiFixture api{*pg, true};
    const SessionId session = api.seed_session(4);
    const auto tick_body = [](std::int64_t ticks, const CommandId& command) {
        return bj::object{{"ticks", ticks}, {"command", command.str()}};
    };

    // Uninitialized ledger reads empty; no director state row is materialized by reads.
    {
        auto empty = body_at(api.get(api.director_path(session, "turns"), "da-read"), 200);
        CHECK(empty.at("turns").as_array().empty());
        CHECK_FALSE(empty.at("truncated").as_bool());
        require_error(api.get(api.director_path(session, "turn"), "da-read"), 404,
                      "director.turn_not_found");
    }

    // Scope gates precede store availability.
    require_error(api.get(api.director_path(session, "turns"), "da-reply"), 403,
                  "insufficient_scope");
    require_error(api.post(api.director_path(session, "tick"),
                           tick_body(1, pg->next_id<CommandId>()), "da-read"),
                  403, "insufficient_scope");

    // Explicit resume at default 1.0 rate: one beat grants one autonomous turn.
    auto started = body_at(api.post(api.director_path(session, "resume"),
                                    DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                                    "da-admin"), 200);
    CHECK(jstr(effect_of(started).at("mode")) == "running");
    const auto command = pg->next_id<CommandId>();
    auto ticked = body_at(api.post(api.director_path(session, "tick"),
                                   tick_body(1, command), "da-admin"), 201);
    CHECK(jstr(ticked.at("state")) == "ticked");
    CHECK_FALSE(ticked.at("replayed").as_bool());
    const auto& effect = ticked.at("effect").as_object();
    const auto& turn = effect.at("turn").as_object();
    CHECK(jstr(turn.at("session")) == session.str());
    CHECK(number(turn.at("seq")) == 1);
    CHECK(jstr(turn.at("mode")) == "running");
    CHECK(real(turn.at("rate")) == 1.0);
    CHECK(number(turn.at("ticks")) == 1);
    CHECK(number(turn.at("turns")) == 1);
    CHECK(number(turn.at("accumulator")) == 0);
    CHECK(jstr(turn.at("command")) == command.str());
    CHECK(jstr(turn.at("actor")) == api.owner.str());

    // Same command replays the identical turn with 200 and no new row.
    auto replay = body_at(api.post(api.director_path(session, "tick"),
                                   tick_body(1, command), "da-admin"), 200);
    CHECK(replay.at("replayed").as_bool());
    CHECK(replay.at("effect").at("turn") == ticked.at("effect").at("turn"));

    // Out-of-range ticks are rejected before storage.
    require_error(api.post(api.director_path(session, "tick"),
                           tick_body(0, pg->next_id<CommandId>()), "da-admin"),
                  400, "validation_failed");
    require_error(api.post(api.director_path(session, "tick"),
                           tick_body(17, pg->next_id<CommandId>()), "da-admin"),
                  400, "validation_failed");

    // Paused director grants no autonomous turns.
    auto paused = body_at(api.post(api.director_path(session, "pause"),
                                   DirectorApiFixture::pause_body("autonomy",
                                                                  pg->next_id<CommandId>()),
                                   "da-admin"), 200);
    CHECK(jstr(effect_of(paused).at("mode")) == "paused_autonomy");
    auto paused_tick = body_at(api.post(api.director_path(session, "tick"),
                                        tick_body(4, pg->next_id<CommandId>()), "da-admin"),
                               201);
    const auto& paused_turn = paused_tick.at("effect").at("turn").as_object();
    CHECK(jstr(paused_turn.at("mode")) == "paused_autonomy");
    CHECK(number(paused_turn.at("turns")) == 0);

    // Latest turn and keyset page read faces.
    auto latest = body_at(api.get(api.director_path(session, "turn"), "da-read"), 200);
    CHECK(latest.at("turn") == paused_turn);
    auto page = body_at(api.get(api.director_path(session, "turns") + "?limit=1", "da-read"),
                        200);
    REQUIRE(page.at("turns").as_array().size() == 1);
    CHECK(page.at("truncated").as_bool());
    const auto cursor = jstr(page.at("turns").as_array()[0].as_object().at("turn_id"));
    auto next = body_at(api.get(api.director_path(session, "turns") +
                                    "?limit=1&after_seq=" +
                                    std::to_string(number(
                                        page.at("turns").as_array()[0].as_object().at("seq"))),
                                "da-read"),
                        200);
    CHECK_FALSE(next.at("turns").as_array().empty());
    CHECK(next.at("turns").as_array()[0].as_object().at("turn_id").as_string() != cursor);
    require_error(api.get(api.director_path(session, "turns") + "?limit=0", "da-read"),
                  400, "validation_failed");
    require_error(api.get(api.director_path(session, "turns") + "?after_seq=0", "da-read"),
                  400, "validation_failed");
}

TEST_CASE("Director HTTP consumption cursor: ack, pending, injection recalls and gates",
          "[integration][api][cell][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director HTTP e2e skipped");
    DirectorApiFixture api{*pg, true};
    const SessionId session = api.seed_session(4);
    const SessionId sealed = api.seed_session(2, true);

    const auto tick_body = [](std::int64_t ticks, const CommandId& command) {
        return bj::object{{"ticks", ticks}, {"command", command.str()}};
    };
    const auto ack_body = [](std::optional<std::int64_t> turn_seq,
                             std::optional<std::int64_t> injection_seq,
                             const CommandId& command) {
        bj::object body{{"command", command.str()}};
        if (turn_seq) body["turn_seq"] = *turn_seq;
        if (injection_seq) body["injection_seq"] = *injection_seq;
        return body;
    };

    // A session without a cursor row reads the canonical default and never materializes.
    auto cursor_view =
        body_at(api.get(api.director_path(session, "cursor"), "da-read"), 200);
    CHECK(jstr(cursor_view.at("state")) == "ok");
    {
        const auto& cursor = cursor_view.at("cursor").as_object();
        CHECK(jstr(cursor.at("session")) == session.str());
        CHECK(number(cursor.at("turn_seq")) == 0);
        CHECK(number(cursor.at("injection_seq")) == 0);
        CHECK(number(cursor.at("revision")) == 0);
        CHECK_FALSE(cursor.at("initialized").as_bool());
        CHECK(cursor.at("created_at_ms").is_null());
        CHECK(cursor.at("updated_at_ms").is_null());
    }
    auto empty_pending =
        body_at(api.get(api.director_path(session, "pending"), "da-read"), 200);
    CHECK(jstr(empty_pending.at("state")) == "ok");
    CHECK(empty_pending.at("turns").as_array().empty());
    CHECK(empty_pending.at("injections").as_array().empty());
    CHECK_FALSE(empty_pending.at("turns_truncated").as_bool());
    CHECK_FALSE(empty_pending.at("injections_truncated").as_bool());
    CHECK(world_pg::count_rows(
              pg->conn,
              "SELECT count(*) FROM oly_cell.director_cursors WHERE tenant_id = $1 "
              "AND world_id = $2",
              [&] {
                  cell_pg::Args args;
                  args.id(api.tenant);
                  args.id(api.world);
                  return args;
              }()) == 0);

    // Scope gates, world permission denial and unknown sessions.
    require_error(api.get(api.director_path(session, "cursor"), "da-reply"), 403,
                  "insufficient_scope");
    require_error(api.get(api.director_path(session, "pending"), "da-reply"), 403,
                  "insufficient_scope");
    require_error(api.post(api.director_path(session, "ack"),
                           ack_body(1, std::nullopt, pg->next_id<CommandId>()), "da-read"),
                  403, "insufficient_scope");
    require_error(api.post(api.director_path(session, "injections/1/recall"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "da-reply"),
                  403, "insufficient_scope");
    require_error(api.get(api.director_path(session, "cursor"), "db-read"), 403,
                  "director.permission_denied");
    require_error(api.get(api.director_path(session, "pending"), "db-read"), 403,
                  "director.permission_denied");
    require_error(api.post(api.director_path(session, "ack"),
                           ack_body(1, std::nullopt, pg->next_id<CommandId>()), "db-admin"),
                  403, "director.permission_denied");
    require_error(api.post(api.director_path(session, "injections/1/recall"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "db-admin"),
                  403, "director.permission_denied");
    require_error(api.get(api.director_path(pg->next_id<SessionId>(), "cursor"), "da-read"),
                  404, "director.session_not_found");
    require_error(api.get(api.director_path(pg->next_id<SessionId>(), "pending"), "da-read"),
                  404, "director.session_not_found");

    // Validation and ledger bounds before any turn or injection exists.
    require_error(api.post(api.director_path(session, "ack"),
                           ack_body(std::nullopt, std::nullopt, pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "director.invalid_ack");
    require_error(api.post(api.director_path(session, "ack"),
                           ack_body(-1, std::nullopt, pg->next_id<CommandId>()), "da-admin"),
                  400, "validation_failed");
    require_error(api.post(api.director_path(session, "ack"),
                           ack_body(1, std::nullopt, pg->next_id<CommandId>()), "da-admin"),
                  409, "director.cursor_beyond_ledger");
    require_error(api.get(api.director_path(session, "pending") + "?limit=0", "da-read"),
                  400, "validation_failed");
    require_error(api.get(api.director_path(session, "pending") + "?limit=257", "da-read"),
                  400, "validation_failed");
    require_error(api.get(api.director_path(session, "pending") + "?after_turn_seq=0",
                          "da-read"),
                  400, "validation_failed");

    // Build ledgers: two turns and two injections.
    REQUIRE(api.post(api.director_path(session, "tick"),
                     tick_body(1, pg->next_id<CommandId>()), "da-admin")
                .result_int() == 201);
    REQUIRE(api.post(api.director_path(session, "tick"),
                     tick_body(1, pg->next_id<CommandId>()), "da-admin")
                .result_int() == 201);
    for (const char* text : {"first", "second"}) {
        REQUIRE(api
                    .post(api.director_path(session, "inject"),
                          DirectorApiFixture::inject_body("narration", text,
                                                          pg->next_id<CommandId>()),
                          "da-admin")
                    .result_int() == 201);
    }

    // Pending shows both ledgers strictly after the cursor, bounded by limit; reads do
    // not move the cursor or materialize it.
    auto pending = body_at(api.get(api.director_path(session, "pending"), "da-read"), 200);
    REQUIRE(pending.at("turns").as_array().size() == 2);
    REQUIRE(pending.at("injections").as_array().size() == 2);
    CHECK(number(pending.at("turns").as_array()[0].as_object().at("seq")) == 1);
    CHECK(number(pending.at("turns").as_array()[1].as_object().at("seq")) == 2);
    CHECK(jstr(pending.at("injections").as_array()[0].as_object().at("text")) == "first");
    CHECK(jstr(pending.at("injections").as_array()[1].as_object().at("text")) == "second");
    CHECK_FALSE(pending.at("turns_truncated").as_bool());
    CHECK_FALSE(pending.at("injections_truncated").as_bool());
    CHECK(number(pending.at("cursor").at("revision")) == 0);
    CHECK_FALSE(pending.at("cursor").at("initialized").as_bool());

    auto first_page =
        body_at(api.get(api.director_path(session, "pending") + "?limit=1", "da-read"), 200);
    REQUIRE(first_page.at("turns").as_array().size() == 1);
    REQUIRE(first_page.at("injections").as_array().size() == 1);
    CHECK(first_page.at("turns_truncated").as_bool());
    CHECK(first_page.at("injections_truncated").as_bool());
    CHECK(number(first_page.at("turns").as_array()[0].as_object().at("seq")) == 1);
    CHECK(number(first_page.at("injections").as_array()[0].as_object().at("seq")) == 1);

    auto next_page =
        body_at(api.get(api.director_path(session, "pending") +
                            "?limit=1&after_turn_seq=1&after_injection_seq=1",
                        "da-read"),
                200);
    REQUIRE(next_page.at("turns").as_array().size() == 1);
    REQUIRE(next_page.at("injections").as_array().size() == 1);
    CHECK(number(next_page.at("turns").as_array()[0].as_object().at("seq")) == 2);
    CHECK(number(next_page.at("injections").as_array()[0].as_object().at("seq")) == 2);
    CHECK_FALSE(next_page.at("turns_truncated").as_bool());
    CHECK_FALSE(next_page.at("injections_truncated").as_bool());

    // Injection recall binds to the exact injection; a replay returns the same recall,
    // a different command on the same injection conflicts, and pending drops it at once.
    const CommandId recall_cmd = pg->next_id<CommandId>();
    const auto recall_body = bj::object{{"reason", "obsolete"}, {"command", recall_cmd.str()}};
    auto recalled = body_at(api.post(api.director_path(session, "injections/1/recall"),
                                     recall_body, "da-admin"),
                            201);
    CHECK(jstr(recalled.at("state")) == "recalled");
    CHECK_FALSE(recalled.at("replayed").as_bool());
    const auto& recall = effect_of(recalled).at("recall").as_object();
    CHECK(number(recall.at("injection_seq")) == 1);
    CHECK(jstr(recall.at("reason")) == "obsolete");
    CHECK(jstr(recall.at("actor")) == api.owner.str());
    CHECK(jstr(recall.at("command")) == recall_cmd.str());
    CHECK_FALSE(jstr(recall.at("recall_id")).empty());
    auto recall_replay = body_at(api.post(api.director_path(session, "injections/1/recall"),
                                          recall_body, "da-admin"),
                                 200);
    CHECK(recall_replay.at("replayed").as_bool());
    CHECK(recall_replay.at("effect") == recalled.at("effect"));
    require_error(api.post(api.director_path(session, "injections/1/recall"),
                           bj::object{{"command", pg->next_id<CommandId>().str()}}, "da-admin"),
                  409, "director.injection_already_recalled");
    require_error(api.post(api.director_path(session, "injections/7/recall"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "da-admin"),
                  404, "director.injection_not_found");
    require_error(api.post(api.director_path(session, "injections/0/recall"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "da-admin"),
                  400, "validation_failed");
    auto pending_after_recall =
        body_at(api.get(api.director_path(session, "pending"), "da-read"), 200);
    REQUIRE(pending_after_recall.at("injections").as_array().size() == 1);
    CHECK(number(pending_after_recall.at("injections")
                     .as_array()[0]
                     .as_object()
                     .at("seq")) == 2);

    // Ack turn/injection watermarks: creates revision 1 and an immutable receipt.
    const CommandId ack_cmd = pg->next_id<CommandId>();
    const auto ack_payload = ack_body(1, 2, ack_cmd);
    auto acked = body_at(api.post(api.director_path(session, "ack"), ack_payload,
                                  "da-admin"),
                         201);
    CHECK(jstr(acked.at("state")) == "acked");
    CHECK_FALSE(acked.at("replayed").as_bool());
    const auto& ack_effect = acked.at("effect").as_object();
    CHECK(jstr(ack_effect.at("cursor").at("session")) == session.str());
    CHECK(number(ack_effect.at("cursor").at("turn_seq")) == 1);
    CHECK(number(ack_effect.at("cursor").at("injection_seq")) == 2);
    CHECK(number(ack_effect.at("cursor").at("revision")) == 1);
    CHECK(ack_effect.at("cursor").at("initialized").as_bool());
    CHECK(number(ack_effect.at("cursor").at("created_at_ms")) > 0);
    CHECK(jstr(ack_effect.at("ack").at("session")) == session.str());
    CHECK(number(ack_effect.at("ack").at("turn_seq")) == 1);
    CHECK(number(ack_effect.at("ack").at("injection_seq")) == 2);
    CHECK(number(ack_effect.at("ack").at("cursor_revision")) == 1);
    CHECK(jstr(ack_effect.at("ack").at("actor")) == api.owner.str());
    CHECK(jstr(ack_effect.at("ack").at("command")) == ack_cmd.str());
    CHECK(world_pg::count_rows(
              pg->conn,
              "SELECT count(*) FROM oly_cell.director_cursors WHERE tenant_id = $1 "
              "AND world_id = $2",
              [&] {
                  cell_pg::Args args;
                  args.id(api.tenant);
                  args.id(api.world);
                  return args;
              }()) == 1);

    auto ack_replay = body_at(api.post(api.director_path(session, "ack"), ack_payload,
                                       "da-admin"),
                              200);
    CHECK(ack_replay.at("replayed").as_bool());
    CHECK(ack_replay.at("effect") == acked.at("effect"));
    // Same command with a different body is an identity conflict.
    require_error(api.post(api.director_path(session, "ack"),
                           ack_body(1, 1, ack_cmd), "da-admin"),
                  409, "director.identity_conflict");
    // A new command that moves nothing or rewinds the cursor is rejected.
    require_error(api.post(api.director_path(session, "ack"),
                           ack_body(1, 2, pg->next_id<CommandId>()), "da-admin"),
                  409, "director.cursor_not_advanced");
    require_error(api.post(api.director_path(session, "ack"),
                           ack_body(1, 1, pg->next_id<CommandId>()), "da-admin"),
                  409, "director.cursor_behind");
    require_error(api.post(api.director_path(session, "ack"),
                           ack_body(3, std::nullopt, pg->next_id<CommandId>()), "da-admin"),
                  409, "director.cursor_beyond_ledger");

    // The cursor head moved; pending resumes strictly after it and never goes back below.
    auto moved = body_at(api.get(api.director_path(session, "cursor"), "da-read"), 200);
    CHECK(number(moved.at("cursor").at("turn_seq")) == 1);
    CHECK(number(moved.at("cursor").at("injection_seq")) == 2);
    CHECK(number(moved.at("cursor").at("revision")) == 1);
    auto after_ack = body_at(api.get(api.director_path(session, "pending"), "da-read"), 200);
    REQUIRE(after_ack.at("turns").as_array().size() == 1);
    CHECK(number(after_ack.at("turns").as_array()[0].as_object().at("seq")) == 2);
    CHECK(after_ack.at("injections").as_array().empty());
    require_error(api.get(api.director_path(session, "pending") + "?after_turn_seq=0",
                          "da-read"),
                  400, "validation_failed");
    require_error(
        api.get(api.director_path(session, "pending") + "?after_injection_seq=1", "da-read"),
        400, "director.invalid_cursor");

    // Advancing the remaining turn alone leaves the injection watermark untouched.
    const CommandId turn_only_cmd = pg->next_id<CommandId>();
    auto turn_only = body_at(api.post(api.director_path(session, "ack"),
                                      ack_body(2, std::nullopt, turn_only_cmd), "da-admin"),
                             201);
    CHECK(number(turn_only.at("effect").at("cursor").at("turn_seq")) == 2);
    CHECK(number(turn_only.at("effect").at("cursor").at("injection_seq")) == 2);
    CHECK(number(turn_only.at("effect").at("cursor").at("revision")) == 2);
    CHECK(number(turn_only.at("effect").at("ack").at("turn_seq")) == 2);
    CHECK(number(turn_only.at("effect").at("ack").at("injection_seq")) == 2);

    // Sealed sessions stay readable but reject ack and injection recall.
    auto sealed_cursor =
        body_at(api.get(api.director_path(sealed, "cursor"), "da-read"), 200);
    CHECK_FALSE(sealed_cursor.at("cursor").at("initialized").as_bool());
    require_error(api.post(api.director_path(sealed, "ack"),
                           ack_body(1, std::nullopt, pg->next_id<CommandId>()), "da-admin"),
                  409, "director.session_sealed");
    require_error(api.post(api.director_path(sealed, "injections/1/recall"),
                           DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.session_sealed");

    // A frozen world rejects cursor writes while reads keep working.
    api.set_lifecycle("frozen");
    require_error(api.post(api.director_path(session, "ack"),
                           ack_body(2, 2, pg->next_id<CommandId>()), "da-admin"),
                  409, "director.lifecycle_denied");
    REQUIRE(api.get(api.director_path(session, "cursor"), "da-read").result_int() == 200);
    REQUIRE(api.get(api.director_path(session, "pending"), "da-read").result_int() == 200);
}

TEST_CASE("Director HTTP injection memory translations reconcile into F3 memory",
          "[integration][api][cell][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director HTTP e2e skipped");
    DirectorApiFixture api{*pg, true};
    const SessionId session = api.seed_session(5);

    const auto list_path = [&](const std::string& suffix = {}) {
        return api.director_path(session, "memory-translations") + suffix;
    };
    const auto memory_path = [&](const std::string& memory) {
        return "/v1/cell/worlds/" + api.world.str() + "/memories/" + memory +
               "?persona=" + api.owner.str() + "&session=" + session.str();
    };
    const bj::object apply_default{{"limit", 8}};

    // Scope and permission gates stay ahead of any translation work. The actor without
    // perm_director sees an empty reconciliation rather than another world's rows.
    require_error(api.get(list_path(), "da-reply"), 403, "insufficient_scope");
    require_error(api.get(list_path(), "db-read"), 403, "director.permission_denied");
    require_error(api.post(api.memory_apply_path(), apply_default, "da-read"), 403,
                  "insufficient_scope");
    require_error(api.post(api.memory_apply_path(), apply_default, "da-reply"), 403,
                  "insufficient_scope");
    auto foreign_apply =
        body_at(api.post(api.memory_apply_path(), apply_default, "db-admin"), 200);
    CHECK(jstr(foreign_apply.at("state")) == "reconciled");
    CHECK(number(foreign_apply.at("applied")) == 0);
    CHECK(number(foreign_apply.at("blocked")) == 0);
    CHECK(number(foreign_apply.at("unknown")) == 0);
    CHECK_FALSE(foreign_apply.at("truncated").as_bool());
    CHECK(foreign_apply.at("items").as_array().empty());
    auto empty_list = body_at(api.get(list_path(), "da-read"), 200);
    CHECK(jstr(empty_list.at("tenant")) == api.tenant.str());
    CHECK(jstr(empty_list.at("world")) == api.world.str());
    CHECK(empty_list.at("translations").as_array().empty());
    CHECK_FALSE(empty_list.at("truncated").as_bool());

    // Request validation for both routes.
    require_error(api.post(api.memory_apply_path(), bj::object{{"limit", 0}}, "da-admin"),
                  400, "validation_failed");
    require_error(
        api.post(api.memory_apply_path(),
                 bj::object{{"limit",
                             static_cast<std::int64_t>(
                                 director::max_director_memory_translation_batch) +
                                 1}},
                 "da-admin"),
        400, "validation_failed");
    require_error(
        api.post(api.memory_apply_path(), bj::object{{"retry_blocked", "yes"}},
                 "da-admin"),
        400, "validation_failed");
    require_error(api.get(list_path("?limit=0"), "da-read"), 400, "validation_failed");
    require_error(api.get(list_path("?status=bogus"), "da-read"), 400,
                  "validation_failed");
    require_error(api.get(list_path("?after_translation=bogus"), "da-read"), 400,
                  "validation_failed");

    // One committed injection appends one pending translation in the same transaction.
    const CommandId inject_cmd = pg->next_id<CommandId>();
    const std::string inject_text =
        "A quiet lighthouse beam crosses the harbor at dusk.";
    auto injected = body_at(
        api.post(api.director_path(session, "inject"),
                 DirectorApiFixture::inject_body("narration", inject_text, inject_cmd),
                 "da-admin"),
        201);
    const auto& injection = effect_of(injected).at("injection").as_object();
    const std::string injection_id = jstr(injection.at("injection_id"));
    const auto parsed_injection =
        director::DirectorInjectionId::from_string(injection_id);
    REQUIRE(parsed_injection.has_value());
    const auto expected_translation =
        director::director_memory_translation_id_for(*parsed_injection);
    const auto expected_memory = director::director_memory_id_for(expected_translation);
    const auto expected_memory_command =
        director::director_memory_command_id_for(expected_translation, inject_cmd);

    auto pending_list = body_at(api.get(list_path(), "da-read"), 200);
    REQUIRE(pending_list.at("translations").as_array().size() == 1);
    CHECK_FALSE(pending_list.at("truncated").as_bool());
    const auto& pending = pending_list.at("translations").as_array()[0].as_object();
    CHECK(jstr(pending.at("translation_id")) == expected_translation.str());
    CHECK(jstr(pending.at("injection_id")) == injection_id);
    CHECK(jstr(pending.at("tenant")) == api.tenant.str());
    CHECK(jstr(pending.at("world")) == api.world.str());
    CHECK(jstr(pending.at("session")) == session.str());
    CHECK(number(pending.at("injection_seq")) == 1);
    CHECK(jstr(pending.at("kind")) == "narration");
    CHECK(jstr(pending.at("owner")) == api.owner.str());
    CHECK(jstr(pending.at("memory_id")) == expected_memory.str());
    CHECK(jstr(pending.at("command")) == inject_cmd.str());
    CHECK(jstr(pending.at("memory_command")) == expected_memory_command.str());
    CHECK(jstr(pending.at("status")) == "pending");
    CHECK(pending.at("candidate_revision").is_null());
    CHECK(jstr(pending.at("error_code")).empty());
    CHECK(number(pending.at("created_at_ms")) > 0);
    CHECK(pending.at("applied_at_ms").is_null());
    CHECK(number(pending.at("updated_at_ms")) == number(pending.at("created_at_ms")));
    auto pending_filtered = body_at(api.get(list_path("?status=pending"), "da-read"), 200);
    CHECK(pending_filtered.at("translations").as_array().size() == 1);
    auto applied_filtered = body_at(api.get(list_path("?status=applied"), "da-read"), 200);
    CHECK(applied_filtered.at("translations").as_array().empty());

    // Reconciliation materializes the episode memory through the F3 authority.
    auto reconciled =
        body_at(api.post(api.memory_apply_path(), apply_default, "da-admin"), 200);
    CHECK(jstr(reconciled.at("state")) == "reconciled");
    CHECK(jstr(reconciled.at("tenant")) == api.tenant.str());
    CHECK(number(reconciled.at("applied")) == 1);
    CHECK(number(reconciled.at("blocked")) == 0);
    CHECK(number(reconciled.at("unknown")) == 0);
    CHECK_FALSE(reconciled.at("truncated").as_bool());
    REQUIRE(reconciled.at("items").as_array().size() == 1);
    const auto& applied_item = reconciled.at("items").as_array()[0].as_object();
    CHECK(jstr(applied_item.at("translation")) == expected_translation.str());
    CHECK(jstr(applied_item.at("injection")) == injection_id);
    CHECK(jstr(applied_item.at("tenant")) == api.tenant.str());
    CHECK(jstr(applied_item.at("world")) == api.world.str());
    CHECK(jstr(applied_item.at("session")) == session.str());
    CHECK(number(applied_item.at("injection_seq")) == 1);
    CHECK(jstr(applied_item.at("memory_id")) == expected_memory.str());
    CHECK(jstr(applied_item.at("status")) == "applied");
    CHECK(number(applied_item.at("candidate_revision")) == 1);
    CHECK(jstr(applied_item.at("error_code")).empty());
    CHECK_FALSE(applied_item.at("memory_replayed").as_bool());
    CHECK_FALSE(applied_item.at("unknown").as_bool());

    auto applied_list =
        body_at(api.get(list_path("?status=applied"), "da-read"), 200);
    REQUIRE(applied_list.at("translations").as_array().size() == 1);
    const auto& applied_row = applied_list.at("translations").as_array()[0].as_object();
    CHECK(jstr(applied_row.at("status")) == "applied");
    CHECK(number(applied_row.at("candidate_revision")) == 1);
    CHECK(jstr(applied_row.at("error_code")).empty());
    CHECK(number(applied_row.at("applied_at_ms")) >=
          number(applied_row.at("created_at_ms")));
    CHECK(number(applied_row.at("updated_at_ms")) ==
          number(applied_row.at("applied_at_ms")));

    // Applied translations are terminal for reconciliation: replaying the apply does
    // not rewrite the memory or pick the row up again, even with retry_blocked.
    auto replay_apply =
        body_at(api.post(api.memory_apply_path(), apply_default, "da-admin"), 200);
    CHECK(number(replay_apply.at("applied")) == 0);
    CHECK(number(replay_apply.at("blocked")) == 0);
    CHECK(number(replay_apply.at("unknown")) == 0);
    CHECK(replay_apply.at("items").as_array().empty());
    auto retry_apply = body_at(
        api.post(api.memory_apply_path(),
                 bj::object{{"limit", 8}, {"retry_blocked", true}}, "da-admin"),
        200);
    CHECK(number(retry_apply.at("applied")) == 0);
    CHECK(retry_apply.at("items").as_array().empty());

    // The memory is owned by the injecting principal in its session (owner=persona=actor).
    auto stored = body_at(api.get(memory_path(expected_memory.str()), "da-read"), 200);
    CHECK(jstr(stored.at("state")) == "ok");
    CHECK(jstr(stored.at("tenant")) == api.tenant.str());
    CHECK(jstr(stored.at("world")) == api.world.str());
    CHECK(jstr(stored.at("owner")) == api.owner.str());
    CHECK(jstr(stored.at("persona")) == api.owner.str());
    CHECK(jstr(stored.at("session")) == session.str());
    CHECK(jstr(stored.at("memory")) == expected_memory.str());
    CHECK(number(stored.at("candidate_revision")) == 1);
    CHECK(number(stored.at("overlay_revision")) == 0);
    CHECK(jstr(stored.at("effective_state")) == "active");
    CHECK(jstr(stored.at("effective_content")) == inject_text);
    const auto& stored_revision = stored.at("revision").as_object();
    CHECK(number(stored_revision.at("kind")) == 3);
    CHECK(jstr(stored_revision.at("content")) == inject_text);
    CHECK(number(stored_revision.at("source_seq")) == 1);
    CHECK(jstr(stored_revision.at("inducer_version")) == "director.inject.v1");
    CHECK(real(stored_revision.at("confidence")) == 1.0);
    CHECK(real(stored_revision.at("importance")) == 0.5);
    CHECK(number(stored_revision.at("decay_half_life_ms")) == 0);
    CHECK(number(stored_revision.at("valid_from_ms")) ==
          number(pending.at("created_at_ms")));
    CHECK(number(stored_revision.at("observed_at_ms")) ==
          number(pending.at("created_at_ms")));

    auto recalled = body_at(api.get(api.recall_path(session, "harbor"), "da-read"), 200);
    REQUIRE(recalled.at("hits").as_array().size() == 1);
    const auto& hit = recalled.at("hits").as_array()[0].as_object();
    CHECK(jstr(hit.at("memory")) == expected_memory.str());
    CHECK(jstr(hit.at("content")) == inject_text);
    CHECK(jstr(hit.at("session")) == session.str());
    CHECK(number(hit.at("candidate_revision")) == 1);
    // Another owner's scope never exposes this memory.
    require_error(api.get(memory_path(expected_memory.str()), "db-read"), 404,
                  "memory.not_found");

    // A second injection appends a second pending translation; bounded pages resume
    // strictly after the cursor and reconciliation picks it up independently.
    const CommandId second_cmd = pg->next_id<CommandId>();
    const std::string second_text = "Mist drifts over the empty docks.";
    auto second_injected = body_at(
        api.post(api.director_path(session, "inject"),
                 DirectorApiFixture::inject_body("ambient", second_text, second_cmd),
                 "da-admin"),
        201);
    const auto& second_injection = effect_of(second_injected).at("injection").as_object();
    CHECK(number(second_injection.at("seq")) == 2);
    const auto parsed_second = director::DirectorInjectionId::from_string(
        jstr(second_injection.at("injection_id")));
    REQUIRE(parsed_second.has_value());
    const auto second_translation =
        director::director_memory_translation_id_for(*parsed_second);
    const auto second_memory = director::director_memory_id_for(second_translation);

    // Evidence pages order by translation_id (a domain-separated hash), not by
    // injection sequence, so identify rows by their deterministic ids.
    auto page_one = body_at(api.get(list_path("?limit=1"), "da-read"), 200);
    REQUIRE(page_one.at("translations").as_array().size() == 1);
    CHECK(page_one.at("truncated").as_bool());
    const auto& first_page_row =
        page_one.at("translations").as_array()[0].as_object();
    const std::string first_page_id = jstr(first_page_row.at("translation_id"));
    REQUIRE((first_page_id == expected_translation.str() ||
             first_page_id == second_translation.str()));
    auto page_two = body_at(
        api.get(list_path("?limit=1&after_translation=" + first_page_id), "da-read"),
        200);
    REQUIRE(page_two.at("translations").as_array().size() == 1);
    CHECK_FALSE(page_two.at("truncated").as_bool());
    const auto& second_row = page_two.at("translations").as_array()[0].as_object();
    const bool second_is_later_injection =
        jstr(second_row.at("translation_id")) == second_translation.str();
    CHECK(jstr(second_row.at("translation_id")) ==
          (first_page_id == expected_translation.str() ? second_translation.str()
                                                       : expected_translation.str()));
    CHECK(number(second_row.at("injection_seq")) ==
          (second_is_later_injection ? 2 : 1));
    CHECK(jstr(second_row.at("kind")) ==
          (second_is_later_injection ? "ambient" : "narration"));
    CHECK(jstr(second_row.at("memory_id")) ==
          (second_is_later_injection ? second_memory.str() : expected_memory.str()));
    CHECK(jstr(second_row.at("status")) ==
          (second_is_later_injection ? "pending" : "applied"));
    if (second_is_later_injection) {
        CHECK(second_row.at("candidate_revision").is_null());
        CHECK(jstr(second_row.at("error_code")).empty());
    } else {
        CHECK(number(second_row.at("candidate_revision")) == 1);
    }

    auto second_apply =
        body_at(api.post(api.memory_apply_path(), bj::object{{"limit", 1}}, "da-admin"),
                200);
    CHECK(number(second_apply.at("applied")) == 1);
    REQUIRE(second_apply.at("items").as_array().size() == 1);
    const auto& second_item = second_apply.at("items").as_array()[0].as_object();
    CHECK(jstr(second_item.at("translation")) == second_translation.str());
    CHECK(jstr(second_item.at("memory_id")) == second_memory.str());
    CHECK(jstr(second_item.at("status")) == "applied");
    CHECK(number(second_item.at("candidate_revision")) == 1);
    CHECK(number(second_item.at("injection_seq")) == 2);
    auto second_stored = body_at(api.get(memory_path(second_memory.str()), "da-read"), 200);
    CHECK(jstr(second_stored.at("effective_content")) == second_text);
    const auto& second_revision = second_stored.at("revision").as_object();
    CHECK(number(second_revision.at("kind")) == 3);
    CHECK(number(second_revision.at("source_seq")) == 2);

    // Frozen worlds stay readable for evidence but refuse reconciliation and injection.
    api.set_lifecycle("frozen");
    auto frozen_list = body_at(api.get(list_path(), "da-read"), 200);
    CHECK(frozen_list.at("translations").as_array().size() == 2);
    auto frozen_apply =
        body_at(api.post(api.memory_apply_path(), apply_default, "da-admin"), 200);
    CHECK(number(frozen_apply.at("applied")) == 0);
    CHECK(frozen_apply.at("items").as_array().empty());
    require_error(api.post(api.director_path(session, "inject"),
                           DirectorApiFixture::inject_body("narration", "frozen",
                                                           pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.lifecycle_denied");
}

TEST_CASE("Director HTTP memory translations fail closed without a memory store",
          "[integration][api][cell][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director HTTP e2e skipped");
    DirectorApiFixture api{*pg, true, false};
    const SessionId session = api.seed_session(1);

    auto injected = body_at(
        api.post(api.director_path(session, "inject"),
                 DirectorApiFixture::inject_body(
                     "narration", "No memory authority is assembled.",
                     pg->next_id<CommandId>()),
                 "da-admin"),
        201);
    CHECK(jstr(injected.at("state")) == "injected");
    // The pending translation is still recorded and readable through the director store.
    auto pending = body_at(
        api.get(api.director_path(session, "memory-translations"), "da-read"), 200);
    REQUIRE(pending.at("translations").as_array().size() == 1);
    CHECK(jstr(pending.at("translations").as_array()[0].as_object().at("status")) ==
          "pending");
    require_error(api.post(api.memory_apply_path(), bj::object{{"limit", 8}}, "da-admin"),
                  503, "memory.unavailable");
}

TEST_CASE("Director HTTP world batch control: atomic actions, replay and audit pages",
          "[integration][api][cell][director]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL director HTTP e2e skipped");
    DirectorApiFixture api{*pg, true};
    const SessionId session_a = api.seed_session(3);
    const SessionId session_b = api.seed_session(3);
    const SessionId session_c = api.seed_session(3);
    const std::string batches_path = "/v1/cell/worlds/" + api.world.str() +
                                     "/timeline/director/batches";
    auto batch_body = [&](const char* action, const std::vector<SessionId>& sessions,
                          const CommandId& command, const char* mode = nullptr,
                          std::optional<std::int64_t> n = std::nullopt) {
        bj::object body{{"action", action}, {"command", command.str()}};
        bj::array list;
        for (const auto& session : sessions)
            list.push_back(bj::value{session.str()});
        body["sessions"] = std::move(list);
        if (mode != nullptr) body["mode"] = mode;
        if (n.has_value()) body["n"] = *n;
        return body;
    };

    // New sessions are paused until the administrator explicitly opts them in.
    for (const auto session : {session_a, session_b, session_c}) {
        REQUIRE(api.post(api.director_path(session, "resume"),
                         DirectorApiFixture::command_body(pg->next_id<CommandId>()),
                         "da-admin").result_int() == 200);
    }

    // Scope/permission gates and request shape validation.
    require_error(api.post(batches_path,
                           batch_body("resume", {session_a}, pg->next_id<CommandId>()),
                           "da-read"),
                  403, "insufficient_scope");
    require_error(api.post(batches_path,
                           batch_body("resume", {session_a}, pg->next_id<CommandId>()),
                           "da-reply"),
                  403, "insufficient_scope");
    require_error(api.post(batches_path,
                           batch_body("resume", {session_a}, pg->next_id<CommandId>()),
                           "db-admin"),
                  403, "director.permission_denied");
    require_error(api.get(batches_path, "da-reply"), 403, "insufficient_scope");
    require_error(api.get(batches_path, "db-read"), 403, "director.permission_denied");
    {
        auto body = batch_body("resume", {session_a}, pg->next_id<CommandId>());
        body.erase("action");
        require_error(api.post(batches_path, body, "da-admin"), 400, "validation_failed");
        body = batch_body("pause", {session_a}, pg->next_id<CommandId>());
        body["action"] = "rate";
        require_error(api.post(batches_path, body, "da-admin"), 400, "validation_failed");
        body = batch_body("resume", {}, pg->next_id<CommandId>());
        require_error(api.post(batches_path, body, "da-admin"), 400, "validation_failed");
        body = batch_body("resume", {session_a, session_a}, pg->next_id<CommandId>());
        require_error(api.post(batches_path, body, "da-admin"), 400, "validation_failed");
        body = batch_body("resume", {}, pg->next_id<CommandId>());
        bj::array too_many;
        for (int i = 0; i < 33; ++i)
            too_many.push_back(bj::value{session_a.str()});
        body["sessions"] = std::move(too_many);
        require_error(api.post(batches_path, body, "da-admin"), 400, "validation_failed");
        body = batch_body("resume", {session_a}, pg->next_id<CommandId>());
        body["sessions"] = bj::array{bj::value{1}};
        require_error(api.post(batches_path, body, "da-admin"), 400, "validation_failed");
        body = batch_body("resume", {}, pg->next_id<CommandId>());
        body["sessions"] = bj::array{bj::value{std::string{"not-a-ulid"}}};
        require_error(api.post(batches_path, body, "da-admin"), 400, "validation_failed");
        body = batch_body("pause", {session_a}, pg->next_id<CommandId>());
        require_error(api.post(batches_path, body, "da-admin"), 400, "validation_failed");
        body = batch_body("pause", {session_a}, pg->next_id<CommandId>(), "running");
        require_error(api.post(batches_path, body, "da-admin"), 400, "validation_failed");
        body = batch_body("step", {session_a}, pg->next_id<CommandId>());
        require_error(api.post(batches_path, body, "da-admin"), 400, "validation_failed");
        body = batch_body("step", {session_a}, pg->next_id<CommandId>(), nullptr, 0);
        require_error(api.post(batches_path, body, "da-admin"), 400,
                      "director.invalid_step");
        body = batch_body("step", {session_a}, pg->next_id<CommandId>(), nullptr, 17);
        require_error(api.post(batches_path, body, "da-admin"), 400,
                      "director.invalid_step");
        body = batch_body("resume", {session_a}, pg->next_id<CommandId>());
        body.erase("command");
        require_error(api.post(batches_path, body, "da-admin"), 400, "validation_failed");
    }
    require_error(api.get(batches_path + "?limit=0", "da-read"), 400,
                  "validation_failed");
    require_error(api.get(batches_path + "?limit=65", "da-read"), 400,
                  "validation_failed");
    require_error(api.get(batches_path + "?after_batch=bogus", "da-read"), 400,
                  "validation_failed");
    require_error(api.get(batches_path + "/bogus", "da-read"), 400, "validation_failed");

    // One batch pauses two sessions atomically in canonical order and records snapshots.
    const CommandId pause_cmd = pg->next_id<CommandId>();
    const auto pause_body = batch_body("pause", {session_b, session_a}, pause_cmd,
                                       "autonomy");
    auto first = body_at(api.post(batches_path, pause_body, "da-admin"), 201);
    CHECK(jstr(first.at("state")) == "batched");
    CHECK_FALSE(first.at("replayed").as_bool());
    CHECK(jstr(first.at("tenant")) == api.tenant.str());
    CHECK(jstr(first.at("world")) == api.world.str());
    const auto& first_effect = first.at("effect").as_object();
    const auto& first_batch = first_effect.at("batch").as_object();
    const std::string first_batch_id = jstr(first_batch.at("batch_id"));
    CHECK(jstr(first_batch.at("action")) == "pause");
    CHECK(jstr(first_batch.at("mode")) == "paused_autonomy");
    CHECK(first_batch.at("step_count").is_null());
    CHECK(number(first_batch.at("session_count")) == 2);
    CHECK(jstr(first_batch.at("actor")) == api.owner.str());
    CHECK(jstr(first_batch.at("command")) == pause_cmd.str());
    CHECK(number(first_batch.at("created_at_ms")) > 0);
    const auto& first_items = first_effect.at("items").as_array();
    REQUIRE(first_items.size() == 2);
    for (std::size_t i = 0; i < first_items.size(); ++i) {
        const auto& item = first_items[i].as_object();
        CHECK(jstr(item.at("batch_id")) == first_batch_id);
        CHECK(number(item.at("ordinal")) == static_cast<std::int64_t>(i));
        CHECK(!jstr(item.at("command")).empty());
        const auto& state = item.at("state").as_object();
        CHECK(jstr(state.at("mode")) == "paused_autonomy");
        CHECK(number(state.at("revision")) == 2);
        CHECK(state.at("initialized").as_bool());
        CHECK(number(state.at("steps_issued")) == 0);
    }
    CHECK((jstr(first_items[0].as_object().at("session")) == session_a.str() ||
           jstr(first_items[0].as_object().at("session")) == session_b.str()));
    CHECK(jstr(first_items[0].as_object().at("session")) !=
          jstr(first_items[1].as_object().at("session")));

    // Exact replay returns 200 and the original evidence; a different body under the
    // same command id is an identity conflict.
    auto replay = body_at(api.post(batches_path, pause_body, "da-admin"), 200);
    CHECK(replay.at("replayed").as_bool());
    CHECK(replay.at("effect") == first_effect);
    auto conflict_body = batch_body("pause", {session_b, session_a}, pause_cmd, "full");
    require_error(api.post(batches_path, conflict_body, "da-admin"), 409,
                  "director.identity_conflict");

    // A running target fails the whole step batch without partial state changes.
    const CommandId bad_step_cmd = pg->next_id<CommandId>();
    require_error(api.post(batches_path,
                           batch_body("step", {session_a, session_b, session_c},
                                      bad_step_cmd, nullptr, 1),
                           "da-admin"),
                  409, "director.not_paused");
    auto state_a_after_fail = body_at(api.get(api.director_path(session_a), "da-read"),
                                      200);
    CHECK(number(director_of(state_a_after_fail).at("revision")) == 2);
    CHECK(jstr(director_of(state_a_after_fail).at("mode")) == "paused_autonomy");
    auto state_c = body_at(api.get(api.director_path(session_c), "da-read"), 200);
    CHECK(director_of(state_c).at("initialized").as_bool());
    CHECK(jstr(director_of(state_c).at("mode")) == "running");

    auto step = body_at(api.post(batches_path,
                                 batch_body("step", {session_a, session_b},
                                            pg->next_id<CommandId>(), nullptr, 2),
                                 "da-admin"),
                        201);
    const auto& step_batch = effect_of(step).at("batch").as_object();
    CHECK(jstr(step_batch.at("action")) == "step");
    CHECK(step_batch.at("mode").is_null());
    CHECK(number(step_batch.at("step_count")) == 2);
    for (const auto& entry : effect_of(step).at("items").as_array()) {
        const auto& state = entry.as_object().at("state").as_object();
        CHECK(jstr(state.at("mode")) == "paused_autonomy");
        CHECK(number(state.at("steps_issued")) == 2);
        CHECK(number(state.at("revision")) == 3);
    }

    auto pause_full = body_at(api.post(batches_path,
                                       batch_body("pause", {session_a},
                                                  pg->next_id<CommandId>(), "full"),
                                       "da-admin"),
                              201);
    CHECK(jstr(effect_of(pause_full).at("batch").as_object().at("mode")) == "paused_full");
    auto resumed = body_at(api.post(batches_path,
                                    batch_body("resume", {session_a},
                                               pg->next_id<CommandId>()),
                                    "da-admin"),
                           201);
    CHECK(jstr(effect_of(resumed).at("batch").as_object().at("action")) == "resume");
    CHECK(effect_of(resumed).at("batch").as_object().at("mode").is_null());
    CHECK(jstr(effect_of(resumed).at("items").as_array()[0].as_object().at("state")
                   .as_object().at("mode")) == "running");
    CHECK(number(effect_of(resumed).at("items").as_array()[0].as_object().at("state")
                      .as_object().at("revision")) == 5);

    // Running target in a mixed step batch rejects atomically; b stays paused_autonomy.
    require_error(api.post(batches_path,
                           batch_body("step", {session_a, session_b},
                                      pg->next_id<CommandId>(), nullptr, 1),
                           "da-admin"),
                  409, "director.not_paused");
    auto state_b = body_at(api.get(api.director_path(session_b), "da-read"), 200);
    CHECK(jstr(director_of(state_b).at("mode")) == "paused_autonomy");
    CHECK(number(director_of(state_b).at("steps_issued")) == 2);
    CHECK(number(director_of(state_b).at("revision")) == 3);

    const SessionId unknown_session = pg->next_id<SessionId>();
    require_error(api.post(batches_path,
                           batch_body("resume", {unknown_session},
                                      pg->next_id<CommandId>()),
                           "da-admin"),
                  404, "director.session_not_found");
    const SessionId sealed_session = api.seed_session(0, true);
    require_error(api.post(batches_path,
                           batch_body("resume", {sealed_session},
                                      pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.session_sealed");

    // Audit detail is immutable evidence and list pages by batch_id.
    auto detail = body_at(api.get(batches_path + "/" + first_batch_id, "da-read"), 200);
    CHECK(jstr(detail.at("state")) == "ok");
    CHECK(detail.at("batch") == first_batch);
    CHECK(detail.at("items") == first_effect.at("items"));
    require_error(api.get(batches_path + "/" +
                              pg->next_id<director::DirectorBatchId>().str(),
                          "da-read"),
                  404, "director.batch_not_found");

    auto all = body_at(api.get(batches_path, "da-read"), 200);
    CHECK(all.at("state").is_null() == false);
    CHECK(jstr(all.at("state")) == "ok");
    REQUIRE(all.at("batches").as_array().size() == 4);
    CHECK_FALSE(all.at("truncated").as_bool());
    std::vector<std::string> listed;
    std::string after_batch;
    for (int page_index = 0; page_index < 10; ++page_index) {
        std::string target = batches_path + "?limit=1";
        if (!after_batch.empty()) target += "&after_batch=" + after_batch;
        auto page = body_at(api.get(target, "da-read"), 200);
        REQUIRE(page.at("batches").as_array().size() == 1);
        const auto id = jstr(page.at("batches").as_array()[0].as_object().at("batch_id"));
        CHECK(std::find(listed.begin(), listed.end(), id) == listed.end());
        listed.push_back(id);
        after_batch = id;
        if (!page.at("truncated").as_bool()) break;
    }
    CHECK(listed.size() == 4);

    // Frozen world rejects new batches while read faces stay auditable.
    api.set_lifecycle("frozen");
    require_error(api.post(batches_path,
                           batch_body("resume", {session_a}, pg->next_id<CommandId>()),
                           "da-admin"),
                  409, "director.lifecycle_denied");
    REQUIRE(api.get(batches_path, "da-read").result_int() == 200);
    REQUIRE(api.get(batches_path + "/" + first_batch_id, "da-read").result_int() == 200);
}

TEST_CASE("Director autonomy checkpoint HTTP read is permission-checked and non-materializing",
          "[integration][api][cell][director][autonomy]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; autonomy HTTP integration skipped");
    DirectorApiFixture api(*pg, true);
    const auto session = api.seed_session(4);
    const director::DirectorScope scope{api.tenant, api.world};
    const std::string path = api.director_path(session, "autonomy");

    // Canonical default read: revision 0, idle, and zero materialized rows.
    auto idle = body_at(api.get(path, "da-read"), 200);
    CHECK(jstr(idle.at("state")) == "ok");
    CHECK(jstr(idle.at("world")) == api.world.str());
    const auto& idle_run = idle.at("autonomy").as_object();
    CHECK(idle_run.at("revision").to_number<std::int64_t>() == 0);
    CHECK(idle_run.at("initialized").as_bool() == false);
    CHECK(idle_run.at("active").as_bool() == false);
    CHECK(jstr(idle_run.at("step_state")) == "none");
    CHECK(idle_run.at("step_command").is_null());
    cell_pg::Args scope_args;
    scope_args.id(api.tenant);
    scope_args.id(api.world);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.director_autonomy_runs "
        "WHERE tenant_id = $1 AND world_id = $2", scope_args) == 0);

    // Persist a failed checkpoint directly in the store for read/retry coverage.
    director::DirectorAutonomyRun next;
    next.ledger_scope = {scope, session};
    next.active_turn = pg->next_id<director::DirectorTurnId>();
    next.active_turn_seq = 2;
    next.active_turn_created_at_ms = world_pg::wall_now(pg->conn) - 1000;
    next.active_turn_turns = 3;
    next.active_turn_injection_watermark = 4;
    next.active_step = 1;
    next.step_attempts = 3;
    next.step_state = director::AutonomyStepState::failed;
    next.step_command = pg->next_id<CommandId>();
    next.step_error = "cancelled";
    director::SaveAutonomyRunRequest save;
    save.ledger_scope = {scope, session};
    save.expected_revision = 0;
    save.next = next;
    save.actor = api.owner;
    auto stored = api.director->save_autonomy_run(save);
    REQUIRE(stored);

    auto read = body_at(api.get(path, "da-read"), 200).at("autonomy").as_object();
    CHECK(read.at("revision").to_number<std::int64_t>() == 1);
    CHECK(read.at("active").as_bool() == true);
    CHECK(jstr(read.at("active_turn_id")) == next.active_turn->str());
    CHECK(read.at("active_turn_seq").to_number<std::int64_t>() == 2);
    CHECK(read.at("active_step").to_number<std::int64_t>() == 1);
    CHECK(read.at("step_attempts").to_number<std::int64_t>() == 3);
    CHECK(jstr(read.at("step_state")) == "failed");
    CHECK(jstr(read.at("step_error")) == "cancelled");
    CHECK(jstr(read.at("step_command")) == next.step_command.str());

    require_error(api.get(path, "da-reply"), 403, "insufficient_scope");
    require_error(api.get(path, "db-read"), 403, "director.permission_denied");
    const auto absent_session = pg->next_id<SessionId>();
    require_error(api.get(api.director_path(absent_session, "autonomy"), "da-read"),
                  404, "director.session_not_found");

    // Without a configured director store the read fails closed with 503.
    DirectorApiFixture no_store(*pg, false, false);
    const auto ns = no_store.seed_session(0);
    require_error(no_store.get(no_store.director_path(ns, "autonomy"), "da-read"),
                  503, "director.unavailable");
}

TEST_CASE("Director autonomy retry HTTP resets parked steps under CAS, scope and perm_director",
          "[integration][api][cell][director][autonomy]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; autonomy retry HTTP integration skipped");
    DirectorApiFixture api(*pg, true);
    const auto session = api.seed_session(5);
    const director::DirectorScope scope{api.tenant, api.world};

    director::DirectorAutonomyRun next;
    next.ledger_scope = {scope, session};
    next.active_turn = pg->next_id<director::DirectorTurnId>();
    next.active_turn_seq = 1;
    next.active_turn_created_at_ms = world_pg::wall_now(pg->conn) - 1000;
    next.active_turn_turns = 2;
    next.active_turn_injection_watermark = 3;
    next.active_step = 0;
    next.step_state = director::AutonomyStepState::none;
    director::SaveAutonomyRunRequest save;
    save.ledger_scope = {scope, session};
    save.expected_revision = 0;
    save.next = next;
    save.actor = api.owner;
    auto rev1 = api.director->save_autonomy_run(save);
    REQUIRE(rev1);

    // Non-failed step cannot be retried (409).
    const std::string retry_path = api.director_path(session, "autonomy/retry");
    require_error(api.post(retry_path, bj::object{{"expected_revision", 1}}, "da-admin"),
                  409, "director.autonomy_not_failed");

    // Park into 'failed' at revision 2.
    next.step_state = director::AutonomyStepState::failed;
    next.step_attempts = 3;
    next.step_command = pg->next_id<CommandId>();
    next.step_error = "text_task.upstream_failed";
    save.expected_revision = 1;
    save.next = next;
    auto rev2 = api.director->save_autonomy_run(save);
    REQUIRE(rev2);
    const auto expected_rev = static_cast<std::int64_t>(rev2->revision);

    require_error(api.post(retry_path, bj::object{{"expected_revision", expected_rev}}, "da-read"),
                  403, "insufficient_scope");
    require_error(api.post(retry_path, bj::object{{"expected_revision", expected_rev}}, "db-admin"),
                  403, "director.permission_denied");
    require_error(api.post(retry_path, bj::object{}, "da-admin"),
                  400, "validation_failed");
    require_error(api.post(retry_path, bj::object{{"expected_revision", 0}}, "da-admin"),
                  400, "validation_failed");
    require_error(api.post(retry_path, bj::object{{"expected_revision", -1}}, "da-admin"),
                  400, "validation_failed");
    require_error(api.post(retry_path, bj::object{{"expected_revision", expected_rev + 5}}, "da-admin"),
                  409, "director.autonomy_conflict");

    auto ok = body_at(api.post(retry_path, bj::object{{"expected_revision", expected_rev}},
                               "da-admin"), 200);
    CHECK(jstr(ok.at("state")) == "ok");
    const auto& recovered = ok.at("autonomy").as_object();
    CHECK(recovered.at("revision").to_number<std::int64_t>() == expected_rev + 1);
    CHECK(jstr(recovered.at("step_state")) == "none");
    CHECK(recovered.at("step_attempts").to_number<std::int64_t>() == 0);
    CHECK(recovered.at("step_command").is_null());
    CHECK(jstr(recovered.at("step_error")).empty());
    CHECK(jstr(recovered.at("active_turn_id")) == next.active_turn->str());
    CHECK(recovered.at("active_step").to_number<std::int64_t>() == 0);

    // Immediate retry on a non-failed step with the new revision is a 409; retry never acks.
    require_error(api.post(retry_path, bj::object{{"expected_revision", expected_rev + 1}}, "da-admin"),
                  409, "director.autonomy_not_failed");
    cell_pg::Args cursor_args;
    cursor_args.id(api.tenant);
    cursor_args.id(api.world);
    CHECK(world_pg::count_rows(pg->conn,
        "SELECT count(*) FROM oly_cell.director_cursors "
        "WHERE tenant_id = $1 AND world_id = $2", cursor_args) == 0);

    // Survives an HTTP server + service restart.
    api.restart();
    auto reread = body_at(api.get(api.director_path(session, "autonomy"), "da-read"), 200)
                      .at("autonomy").as_object();
    CHECK(reread.at("revision").to_number<std::int64_t>() == expected_rev + 1);
    CHECK(jstr(reread.at("step_state")) == "none");

    // Sealed sessions reject retry even with a matching failed revision (409 session_sealed).
    const auto sealed_session = api.seed_session(6, false);
    director::DirectorAutonomyRun failed_next = next;
    failed_next.ledger_scope = {scope, sealed_session};
    failed_next.step_state = director::AutonomyStepState::failed;
    failed_next.step_attempts = 3;
    failed_next.step_command = pg->next_id<CommandId>();
    failed_next.step_error = "cancelled";
    director::SaveAutonomyRunRequest sealed_save;
    sealed_save.ledger_scope = {scope, sealed_session};
    sealed_save.expected_revision = 0;
    sealed_save.next = failed_next;
    sealed_save.actor = api.owner;
    REQUIRE(api.director->save_autonomy_run(sealed_save));
    cell_pg::Args seal_args;
    seal_args.id(api.tenant);
    seal_args.id(api.world);
    seal_args.id(sealed_session);
    cell_pg::sql(pg->conn,
        "UPDATE oly_cell.lineage_sessions SET sealed_at_ms = oly_cell.wall_ms(), "
        "updated_at_ms = oly_cell.wall_ms(), revision = revision + 1 "
        "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3", seal_args);
    require_error(api.post(api.director_path(sealed_session, "autonomy/retry"),
                           bj::object{{"expected_revision", 1}}, "da-admin"),
                  409, "director.session_sealed");
}
