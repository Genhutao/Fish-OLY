// F3 scoped-memory HTTP e2e: real server -> CellServiceGateway -> CellService ->
// PostgreSQL memory authority/projection. OLY_PG_DSN is required for this suite.
#include "support/world_pg_fixture.hpp"

#include <oly/api/server.hpp>
#include <oly/app/cell_service_gateway.hpp>
#include <oly/cell_svc/cell_service.hpp>
#include <oly/memory_pg/postgres_memory_store.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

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

struct MemoryApiFixture {
    explicit MemoryApiFixture(PgFixture& fixture)
        : pg(fixture), tenant(pg.next_id<cell::TenantId>()),
          world(pg.next_id<w::WorldId>()), owner_a(pg.next_id<PrincipalId>()),
          owner_b(pg.next_id<PrincipalId>()), persona_a(pg.next_id<PrincipalId>()),
          session_a(pg.next_id<SessionId>()), session_b(pg.next_id<SessionId>()),
          memory(pg.next_id<MemoryId>()),
          dir(std::filesystem::temp_directory_path() /
              ("oly-memory-api-pg-" + pg.next_id<CommandId>().str())),
          store(open_store()) {
        start();
    }

    ~MemoryApiFixture() {
        stop();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::shared_ptr<mp::PostgresMemoryStore> open_store() {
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
        options.signing_key.secret.fill(std::byte{0x71});
        options.signing_key.issue_from = cell::UnixMillis{pg.now - 86400000};
        options.signing_key.issue_until = cell::UnixMillis{pg.now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        options.memory_store = store;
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
        server->auth().register_service_token("mem-a-admin", owner_a, api::kScopeAdmin);
        server->auth().register_service_token("mem-a-read", owner_a, api::kScopeRead);
        server->auth().register_service_token("mem-a-reply", owner_a, api::kScopeReply);
        server->auth().register_service_token("mem-b-read", owner_b, api::kScopeRead);
        server->auth().register_service_token("mem-b-reply", owner_b, api::kScopeReply);
        const auto listening = server->start();
        REQUIRE(listening.has_value());
        port = *listening;
    }

    void stop() {
        if (server) server->stop();
        server.reset();
    }

    std::string memories_path(std::string_view suffix = {}) const {
        return "/v1/cell/worlds/" + world.str() + "/memories" + std::string{suffix};
    }

    std::string scoped_query(std::string persona, std::string session,
                             std::string extra = {}) const {
        std::string out = "?persona=" + std::move(persona) + "&session=" + std::move(session);
        if (!extra.empty()) {
            out.push_back('&');
            out += extra;
        }
        return out;
    }

    http::response<http::string_body> call(http::verb method, const std::string& target,
                                           const bj::object& body,
                                           const std::string& token) const {
        return http_call(port, method, target,
                         method == http::verb::get ? std::string{} : bj::serialize(body),
                         token);
    }

    http::response<http::string_body> get(const std::string& target,
                                          const std::string& token) const {
        return call(http::verb::get, target, {}, token);
    }

    http::response<http::string_body> post(const std::string& target,
                                           const bj::object& body,
                                           const std::string& token) const {
        return call(http::verb::post, target, body, token);
    }

    bj::object put_body(MemoryId memory_id, CommandId command, std::string content,
                        std::int64_t expected = 0,
                        std::string session = {}) const {
        bj::object body{{"memory", memory_id.str()},
                        {"command", command.str()},
                        {"expected_revision", expected},
                        {"content", std::move(content)},
                        {"kind", "fact"},
                        {"persona", persona_a.str()},
                        {"session", session.empty() ? session_a.str() : std::move(session)},
                        {"source_seq", 1},
                        {"observed_at_ms", 1000}};
        return body;
    }

    bj::object review_body(MemoryId memory_id, CommandId command, std::string op,
                           std::int64_t candidate, std::int64_t overlay,
                           std::string content = {}, double importance = 0.0,
                           std::optional<MemoryId> merge_target = std::nullopt) const {
        bj::object body{{"memory", memory_id.str()},
                        {"command", command.str()},
                        {"op", std::move(op)},
                        {"expected_candidate_revision", candidate},
                        {"expected_overlay_revision", overlay},
                        {"persona", persona_a.str()},
                        {"session", session_a.str()}};
        if (!content.empty()) body["content"] = std::move(content);
        if (importance != 0.0) body["importance"] = importance;
        if (merge_target) body["merge_target"] = merge_target->str();
        return body;
    }

    PgFixture& pg;
    cell::TenantId tenant;
    w::WorldId world;
    PrincipalId owner_a;
    PrincipalId owner_b;
    PrincipalId persona_a;
    SessionId session_a;
    SessionId session_b;
    MemoryId memory;
    std::filesystem::path dir;
    std::shared_ptr<mp::PostgresMemoryStore> store;
    std::unique_ptr<api::Server> server;
    std::uint16_t port{};
};

} // namespace

TEST_CASE("F3 memory HTTP scopes, revisions, overlays and explain share authority",
          "[integration][api][cell][memory]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL memory HTTP e2e skipped");
    MemoryApiFixture api{*pg};
    const auto persona = api.persona_a.str();
    const auto session = api.session_a.str();
    const auto memory = api.memory.str();
    const auto get_path = api.memories_path("/" + memory) + api.scoped_query(persona, session);

    const auto first_cmd = pg->next_id<CommandId>();
    const auto first_body = api.put_body(api.memory, first_cmd, "copper lock secret");
    require_error(api.post(api.memories_path(), first_body, "mem-a-read"), 403,
                  "insufficient_scope");
    require_error(api.get(api.memories_path("/" + memory) +
                              api.scoped_query(persona, session), "mem-a-reply"),
                  403, "insufficient_scope");

    const auto created = body_at(api.post(api.memories_path(), first_body, "mem-a-reply"), 201);
    CHECK(jstr(created.at("state")) == "recorded");
    CHECK_FALSE(created.at("replayed").as_bool());
    CHECK(jstr(created.at("owner")) == api.owner_a.str());
    CHECK(jstr(created.at("persona")) == persona);
    CHECK(jstr(created.at("session")) == session);
    CHECK(number(created.at("revision")) == 1);
    CHECK(number(created.at("overlay_revision")) == 0);
    CHECK(jstr(created.at("effective_state")) == "active");

    const auto replayed = body_at(api.post(api.memories_path(), first_body, "mem-a-reply"), 200);
    CHECK(replayed.at("replayed").as_bool());
    CHECK(number(replayed.at("revision")) == 1);
    CHECK(replayed.at("overlay") == created.at("overlay"));

    auto changed = first_body;
    changed["content"] = "changed content";
    require_error(api.post(api.memories_path(), changed, "mem-a-reply"), 409,
                  "memory.identity_conflict");
    auto stale_body = api.put_body(api.memory, pg->next_id<CommandId>(), "stale", 0);
    require_error(api.post(api.memories_path(), stale_body, "mem-a-reply"), 409,
                  "memory.revision_conflict");

    const auto fetched = body_at(api.get(get_path, "mem-a-read"), 200);
    CHECK(jstr(fetched.at("state")) == "ok");
    CHECK(jstr(fetched.at("memory")) == memory);
    CHECK(number(fetched.at("candidate_revision")) == 1);
    CHECK(jstr(fetched.at("effective_content")) == "copper lock secret");
    require_error(api.get(get_path, "mem-b-read"), 404, "memory.not_found");

    // Same persona/session/memory under another owner is a different privacy scope.
    const auto other_body = api.put_body(api.memory, pg->next_id<CommandId>(),
                                         "other owner secret");
    const auto other_created =
        body_at(api.post(api.memories_path(), other_body, "mem-b-reply"), 201);
    CHECK(number(other_created.at("revision")) == 1);
    const auto other_fetched = body_at(api.get(get_path, "mem-b-read"), 200);
    CHECK(jstr(other_fetched.at("effective_content")) == "other owner secret");

    const auto recall_path = api.memories_path("/recall") +
                             api.scoped_query(persona, session, "q=secret");
    const auto recall_a = body_at(api.get(recall_path, "mem-a-read"), 200);
    REQUIRE(recall_a.at("hits").as_array().size() == 1);
    CHECK(jstr(recall_a.at("hits").as_array()[0].as_object().at("content")) ==
          "copper lock secret");
    const auto recall_b = body_at(api.get(recall_path, "mem-b-read"), 200);
    REQUIRE(recall_b.at("hits").as_array().size() == 1);
    CHECK(jstr(recall_b.at("hits").as_array()[0].as_object().at("content")) ==
          "other owner secret");

    const auto edit_path = api.memories_path("/" + memory + "/reviews");
    const auto edit_cmd = pg->next_id<CommandId>();
    const auto edit_body = api.review_body(api.memory, edit_cmd, "edit", 1, 0,
                                           "delta replacement", 0.0);
    const auto edited = body_at(api.post(edit_path, edit_body, "mem-a-reply"), 200);
    CHECK(jstr(edited.at("state")) == "recorded");
    CHECK(number(edited.at("candidate_revision")) == 1);
    CHECK(number(edited.at("overlay_revision")) == 1);
    CHECK(number(edited.at("overlay_base_revision")) == 1);
    CHECK(jstr(edited.at("effective_state")) == "active");
    const auto edited_view = body_at(api.get(get_path, "mem-a-read"), 200);
    CHECK(jstr(edited_view.at("effective_content")) == "delta replacement");
    CHECK(edited_view.at("reviewed").as_bool());

    const auto old_term = body_at(
        api.get(api.memories_path("/recall") + api.scoped_query(persona, session, "q=copper"),
                "mem-a-read"), 200);
    CHECK(old_term.at("hits").as_array().empty());
    const auto new_term = body_at(
        api.get(api.memories_path("/recall") + api.scoped_query(persona, session, "q=delta"),
                "mem-a-read"), 200);
    REQUIRE(new_term.at("hits").as_array().size() == 1);

    const auto explain = body_at(
        api.get(api.memories_path("/explain") + api.scoped_query(persona, session, "q=delta"),
                "mem-a-read"), 200);
    CHECK(jstr(explain.at("state")) == "ok");
    CHECK(explain.at("recall").as_object().at("hits") ==
          new_term.at("hits"));
    CHECK(explain.at("recall").as_object().at("stats") ==
          new_term.at("stats"));
    REQUIRE(explain.at("query_terms").as_array().size() == 1);
    CHECK(jstr(explain.at("query_terms").as_array()[0]) == "delta");
    REQUIRE(explain.at("visibility").as_array().size() == 1);
    CHECK(jstr(explain.at("visibility").as_array()[0].as_object().at("session")) == session);

    const auto delete_cmd = pg->next_id<CommandId>();
    const auto deleted = body_at(
        api.post(edit_path, api.review_body(api.memory, delete_cmd, "delete", 1, 1),
                 "mem-a-reply"), 200);
    CHECK(jstr(deleted.at("effective_state")) == "deleted");
    const auto hidden = body_at(
        api.get(api.memories_path("/recall") + api.scoped_query(persona, session, "q=delta"),
                "mem-a-read"), 200);
    CHECK(hidden.at("hits").as_array().empty());

    const auto restore_cmd = pg->next_id<CommandId>();
    const auto restored = body_at(
        api.post(edit_path, api.review_body(api.memory, restore_cmd, "restore", 1, 2),
                 "mem-a-reply"), 200);
    CHECK(jstr(restored.at("effective_state")) == "active");
    CHECK(body_at(api.get(api.memories_path("/recall") +
                              api.scoped_query(persona, session, "q=delta"), "mem-a-read"),
                  200)
              .at("hits")
              .as_array()
              .size() == 1);

    const auto pin_cmd = pg->next_id<CommandId>();
    const auto pinned = body_at(
        api.post(edit_path, api.review_body(api.memory, pin_cmd, "pin_importance", 1, 3,
                                            {}, 0.75), "mem-a-reply"), 200);
    CHECK(pinned.at("overlay").as_object().at("importance").as_double() == 0.75);
    const auto pinned_view = body_at(api.get(get_path, "mem-a-read"), 200);
    CHECK(pinned_view.at("effective_importance").as_double() == 0.75);

    // Session isolation within one owner/persona scope.
    const auto other_session = api.memories_path("/" + memory) +
                               api.scoped_query(persona, api.session_b.str());
    require_error(api.get(other_session, "mem-a-read"), 404, "memory.not_found");
}
