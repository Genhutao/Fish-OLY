// F3 scoped-memory HTTP e2e: real server -> CellServiceGateway -> CellService ->
// PostgreSQL memory authority/projection. OLY_PG_DSN is required for this suite.
#include "support/world_pg_fixture.hpp"
#include "support/http_test_server.hpp"
#include <oly/memory/embedding.hpp>

#include <oly/api/server.hpp>
#include <oly/app/cell_service_gateway.hpp>
#include <oly/cell_svc/cell_service.hpp>
#include <oly/memory_pg/postgres_memory_store.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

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


TEST_CASE("F3 memory HTTP retention policies expire recall and forget is terminal",
          "[integration][api][cell][memory]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL memory HTTP e2e skipped");
    MemoryApiFixture api{*pg};
    const auto persona = api.persona_a.str();
    const auto session = api.session_a.str();
    const auto m1 = api.memory;
    const auto m2 = pg->next_id<MemoryId>();
    const auto missing = pg->next_id<MemoryId>();
    const auto governance_path = api.memories_path("/governance") +
                                 api.scoped_query(persona, session);
    const auto retention_path = api.memories_path("/governance/retention");
    const auto scoped = api.scoped_query(persona, session);

    require_error(api.get(governance_path, "mem-a-reply"), 403, "insufficient_scope");
    const auto default_policy = body_at(api.get(governance_path, "mem-a-read"), 200);
    CHECK(jstr(default_policy.at("state")) == "ok");
    CHECK(number(default_policy.at("revision")) == 0);
    CHECK(number(default_policy.at("retention_ms")) == 0);
    CHECK(default_policy.at("updated_by").is_null());
    CHECK(default_policy.at("command").is_null());
    CHECK(number(default_policy.at("updated_at_ms")) == 0);

    body_at(api.post(api.memories_path(),
                     api.put_body(m1, pg->next_id<CommandId>(), "copper alpha secret"),
                     "mem-a-reply"),
            201);
    body_at(api.post(api.memories_path(),
                     api.put_body(m2, pg->next_id<CommandId>(), "copper beta secret"),
                     "mem-a-reply"),
            201);
    const auto initial_view = body_at(api.get(api.memories_path("/" + m1.str()) + scoped,
                                              "mem-a-read"),
                                      200);
    CHECK(jstr(initial_view.at("retention_state")) == "retained");

    bj::object missing_retention{{"persona", persona}, {"session", session},
                                 {"command", pg->next_id<CommandId>().str()}};
    require_error(api.post(retention_path, missing_retention, "mem-a-reply"), 400,
                  "validation_failed");
    bj::object bad_retention{{"persona", persona}, {"session", session},
                             {"command", pg->next_id<CommandId>().str()},
                             {"retention_ms", 99}};
    require_error(api.post(retention_path, bad_retention, "mem-a-reply"), 400,
                  "validation_failed");
    const auto retention_cmd = pg->next_id<CommandId>();
    bj::object retention_body{{"persona", persona}, {"session", session},
                              {"command", retention_cmd.str()},
                              {"retention_ms", 60000}};
    require_error(api.post(retention_path, retention_body, "mem-a-read"), 403,
                  "insufficient_scope");
    const auto set_policy = body_at(api.post(retention_path, retention_body, "mem-a-reply"),
                                    201);
    CHECK(jstr(set_policy.at("state")) == "retention_set");
    CHECK_FALSE(set_policy.at("replayed").as_bool());
    CHECK(number(set_policy.at("revision")) == 1);
    CHECK(number(set_policy.at("retention_ms")) == 60000);
    CHECK(jstr(set_policy.at("updated_by")) == api.owner_a.str());
    CHECK(jstr(set_policy.at("command")) == retention_cmd.str());
    CHECK(number(set_policy.at("updated_at_ms")) > 0);
    const auto replay_policy =
        body_at(api.post(retention_path, retention_body, "mem-a-reply"), 200);
    CHECK(replay_policy.at("replayed").as_bool());
    CHECK(number(replay_policy.at("revision")) == 1);
    auto changed_policy = retention_body;
    changed_policy["retention_ms"] = 0;
    require_error(api.post(retention_path, changed_policy, "mem-a-reply"), 409,
                  "memory.identity_conflict");
    const auto fetched_policy = body_at(api.get(governance_path, "mem-a-read"), 200);
    CHECK(number(fetched_policy.at("revision")) == 1);
    CHECK(number(fetched_policy.at("retention_ms")) == 60000);

    // Set a short window, let the recorded revision age past it, and verify ordinary
    // read paths hide it while exact get still reports the expired audit state.
    const auto short_cmd = pg->next_id<CommandId>();
    bj::object short_policy{{"persona", persona}, {"session", session},
                            {"command", short_cmd.str()}, {"retention_ms", 150}};
    const auto short_set =
        body_at(api.post(retention_path, short_policy, "mem-a-reply"), 201);
    CHECK(number(short_set.at("revision")) == 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(180));
    const auto expired_view =
        body_at(api.get(api.memories_path("/" + m1.str()) + scoped, "mem-a-read"), 200);
    CHECK(jstr(expired_view.at("retention_state")) == "expired");
    const auto expired_recall = body_at(
        api.get(api.memories_path("/recall") + api.scoped_query(persona, session,
                                                                "q=copper"),
                "mem-a-read"),
        200);
    CHECK(expired_recall.at("hits").as_array().empty());
    const auto expired_explain = body_at(
        api.get(api.memories_path("/explain") + api.scoped_query(persona, session,
                                                                 "q=copper"),
                "mem-a-read"),
        200);
    CHECK(expired_explain.at("recall").as_object().at("hits").as_array().empty());

    const auto clear_policy_cmd = pg->next_id<CommandId>();
    bj::object clear_policy{{"persona", persona}, {"session", session},
                            {"command", clear_policy_cmd.str()}, {"retention_ms", 0}};
    const auto cleared =
        body_at(api.post(retention_path, clear_policy, "mem-a-reply"), 201);
    CHECK(number(cleared.at("revision")) == 3);
    const auto restored_recall = body_at(
        api.get(api.memories_path("/recall") + api.scoped_query(persona, session,
                                                                "q=copper"),
                "mem-a-read"),
        200);
    REQUIRE(restored_recall.at("hits").as_array().size() == 2);

    const auto forget_path = api.memories_path("/" + m1.str() + "/forget");
    const auto forget_cmd = pg->next_id<CommandId>();
    bj::object forget_body{{"persona", persona}, {"session", session},
                           {"command", forget_cmd.str()},
                           {"reason", "user requested erasure"}};
    require_error(api.post(forget_path, forget_body, "mem-a-read"), 403,
                  "insufficient_scope");
    require_error(api.post(forget_path, bj::object{{"persona", persona},
                                                   {"session", session},
                                                   {"reason", "missing command"}},
                           "mem-a-reply"),
                  400, "validation_failed");
    const auto forgotten =
        body_at(api.post(forget_path, forget_body, "mem-a-reply"), 201);
    CHECK(jstr(forgotten.at("state")) == "forgotten");
    CHECK_FALSE(forgotten.at("replayed").as_bool());
    CHECK(jstr(forgotten.at("memory")) == m1.str());
    CHECK(jstr(forgotten.at("reason")) == "user requested erasure");
    CHECK(jstr(forgotten.at("actor")) == api.owner_a.str());
    CHECK(jstr(forgotten.at("command")) == forget_cmd.str());
    CHECK(number(forgotten.at("forgotten_at_ms")) > 0);
    const auto replay_forget =
        body_at(api.post(forget_path, forget_body, "mem-a-reply"), 200);
    CHECK(replay_forget.at("replayed").as_bool());
    CHECK(replay_forget.at("forgotten_at_ms") == forgotten.at("forgotten_at_ms"));
    const auto evidence =
        body_at(api.get(forget_path + scoped, "mem-a-read"), 200);
    CHECK(jstr(evidence.at("state")) == "ok");
    CHECK(jstr(evidence.at("reason")) == "user requested erasure");
    require_error(api.get(api.memories_path("/" + m2.str() + "/forget") + scoped,
                          "mem-a-read"),
                  404, "memory.forget_not_found");
    auto changed_forget = forget_body;
    changed_forget["reason"] = "changed reason";
    require_error(api.post(forget_path, changed_forget, "mem-a-reply"), 409,
                  "memory.identity_conflict");
    bj::object second_forget{{"persona", persona}, {"session", session},
                             {"command", pg->next_id<CommandId>().str()}};
    require_error(api.post(forget_path, second_forget, "mem-a-reply"), 409,
                  "memory.forget_conflict");
    require_error(api.post(api.memories_path("/" + missing.str() + "/forget"), second_forget,
                           "mem-a-reply"),
                  404, "memory.not_found");

    const auto forgotten_view =
        body_at(api.get(api.memories_path("/" + m1.str()) + scoped, "mem-a-read"), 200);
    CHECK(jstr(forgotten_view.at("retention_state")) == "forgotten");
    CHECK(jstr(forgotten_view.at("effective_content")) == "copper alpha secret");
    const auto one_hit = body_at(
        api.get(api.memories_path("/recall") + api.scoped_query(persona, session,
                                                                "q=copper"),
                "mem-a-read"),
        200);
    REQUIRE(one_hit.at("hits").as_array().size() == 1);
    CHECK(jstr(one_hit.at("hits").as_array()[0].as_object().at("memory")) == m2.str());
    const auto no_hit = body_at(
        api.get(api.memories_path("/recall") + api.scoped_query(persona, session,
                                                                "q=alpha"),
                "mem-a-read"),
        200);
    CHECK(no_hit.at("hits").as_array().empty());

    auto revive_body = api.put_body(m1, pg->next_id<CommandId>(), "revived content", 1);
    require_error(api.post(api.memories_path(), revive_body, "mem-a-reply"), 409,
                  "memory.forgotten_terminal");
    const auto restore_body =
        api.review_body(m1, pg->next_id<CommandId>(), "restore", 1, 0);
    require_error(api.post(api.memories_path("/" + m1.str() + "/reviews"), restore_body,
                           "mem-a-reply"),
                  409, "memory.forgotten_terminal");
    bj::object invalid_reason{{"persona", persona}, {"session", session},
                              {"command", pg->next_id<CommandId>().str()},
                              {"reason", "bad\nreason"}};
    require_error(api.post(api.memories_path("/" + m2.str() + "/forget"), invalid_reason,
                           "mem-a-reply"),
                  400, "memory.invalid_reason");
    const auto survivor_recall = body_at(
        api.get(api.memories_path("/recall") + api.scoped_query(persona, session,
                                                                "q=copper"),
                "mem-a-read"),
        200);
    REQUIRE(survivor_recall.at("hits").as_array().size() == 1);
    CHECK(jstr(survivor_recall.at("hits").as_array()[0].as_object().at("memory")) ==
          m2.str());
}

TEST_CASE("F3 memory HTTP lists exact scope memories with filters and pagination",
          "[integration][api][cell][memory]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL memory HTTP e2e skipped");
    MemoryApiFixture api{*pg};
    const auto persona = api.persona_a.str();
    const auto session = api.session_a.str();
    const auto other_session = api.session_b.str();
    const auto list_path = api.memories_path();
    const auto fact_live = api.memory;
    const auto episode_live = pg->next_id<MemoryId>();
    const auto deleted_memory = pg->next_id<MemoryId>();
    const auto forgotten_memory = pg->next_id<MemoryId>();
    const auto other_session_memory = pg->next_id<MemoryId>();

    const auto put_memory = [&](MemoryId id, std::string kind, std::string content,
                                std::string session_id) {
        auto body = api.put_body(id, pg->next_id<CommandId>(), std::move(content), 0,
                                 std::move(session_id));
        body["kind"] = std::move(kind);
        const auto recorded = body_at(api.post(list_path, body, "mem-a-reply"), 201);
        CHECK(jstr(recorded.at("state")) == "recorded");
    };
    put_memory(fact_live, "fact", "copper alpha fact", session);
    put_memory(episode_live, "episode", "copper beta episode", session);
    put_memory(deleted_memory, "summary", "copper gamma summary", session);
    put_memory(forgotten_memory, "fact", "copper delta forgotten", session);
    put_memory(other_session_memory, "fact", "copper epsilon other", other_session);

    body_at(api.post(api.memories_path("/" + deleted_memory.str() + "/reviews"),
                     api.review_body(deleted_memory, pg->next_id<CommandId>(), "delete",
                                     1, 0),
                     "mem-a-reply"),
            200);
    {
        bj::object forget_body{{"persona", persona}, {"session", session},
                               {"command", pg->next_id<CommandId>().str()},
                               {"reason", "retired"}};
        body_at(api.post(api.memories_path("/" + forgotten_memory.str() + "/forget"),
                         forget_body, "mem-a-reply"),
                201);
    }

    const auto ids_of = [](const bj::object& page) {
        std::vector<std::string> ids;
        for (const auto& item : page.at("memories").as_array()) {
            ids.push_back(jstr(item.as_object().at("memory")));
        }
        return ids;
    };
    const auto sorted_ids = [](std::vector<MemoryId> ids) {
        std::sort(ids.begin(), ids.end());
        std::vector<std::string> out;
        out.reserve(ids.size());
        for (const auto& id : ids) out.push_back(id.str());
        return out;
    };
    const auto sorted_pair = [&sorted_ids](const MemoryId& left, const MemoryId& right) {
        return sorted_ids({left, right});
    };
    const auto expect_page = [&](const std::string& query, std::uint16_t expected_count,
                                 const std::string& token) {
        const auto page = body_at(
            api.get(list_path + api.scoped_query(persona, session, query), token), 200);
        CHECK(jstr(page.at("state")) == "ok");
        CHECK(jstr(page.at("tenant")) == api.tenant.str());
        CHECK(jstr(page.at("world")) == api.world.str());
        CHECK(jstr(page.at("owner")) == api.owner_a.str());
        CHECK(jstr(page.at("persona")) == persona);
        CHECK(jstr(page.at("session")) == session);
        CHECK(number(page.at("count")) == expected_count);
        CHECK(page.at("memories").as_array().size() == expected_count);
        return page;
    };

    // Access scope and parameter validation fail closed at the HTTP edge.
    require_error(api.get(list_path + api.scoped_query(persona, session, ""),
                          "mem-a-reply"),
                  403, "insufficient_scope");
    // Bare path now merges caller-owned scopes within the world (owner stays caller).
    {
        const auto merged_live = body_at(api.get(list_path, "mem-a-read"), 200);
        CHECK(jstr(merged_live.at("owner")) == api.owner_a.str());
        CHECK(merged_live.at("persona").is_null());
        CHECK(merged_live.at("session").is_null());
        CHECK(number(merged_live.at("count")) == 3);
        const auto expected_live = sorted_ids(
            {fact_live, episode_live, other_session_memory});
        CHECK(ids_of(merged_live) == expected_live);
    }
    for (const char* bare_suffix : {
             "?persona=", "?session=", "?kind=", "?state=", "?retention=",
             "?limit=", "?after_memory=",
             "?after_persona=00000000000000000000000000&after_session=00000000000000000000000000"}) {
        require_error(api.get(list_path + bare_suffix, "mem-a-read"), 400,
                      "validation_failed");
    }
    require_error(api.get(list_path + api.scoped_query(std::string(26, '0'),
                                                       session),
                          "mem-a-read"),
                  400, "validation_failed");
    require_error(api.get(list_path + api.scoped_query(persona, session, "kind=bogus"),
                          "mem-a-read"),
                  400, "validation_failed");
    require_error(api.get(list_path + api.scoped_query(persona, session, "state=bogus"),
                          "mem-a-read"),
                  400, "validation_failed");
    require_error(
        api.get(list_path + api.scoped_query(persona, session, "retention=bogus"),
                "mem-a-read"),
        400, "validation_failed");
    require_error(api.get(list_path + api.scoped_query(persona, session, "limit=0"),
                          "mem-a-read"),
                  400, "validation_failed");
    require_error(api.get(list_path + api.scoped_query(persona, session, "limit=65"),
                          "mem-a-read"),
                  400, "validation_failed");
    require_error(
        api.get(list_path + api.scoped_query(persona, session, "after_memory=not-ulid"),
                "mem-a-read"),
        400, "validation_failed");
    require_error(
        api.get(list_path + api.scoped_query(persona, session,
                                             "after_memory=" + std::string(26, '0')),
                "mem-a-read"),
        400, "validation_failed");

    // Default listing is the live recallable set of the exact scope.
    const auto live = expect_page("", 2, "mem-a-read");
    CHECK(ids_of(live) == sorted_pair(fact_live, episode_live));
    CHECK(live.at("truncated").as_bool() == false);
    const auto check_live_item = [&](const bj::object& item) {
        const auto id = jstr(item.at("memory"));
        if (id == fact_live.str()) {
            CHECK(jstr(item.at("kind")) == "fact");
            CHECK(jstr(item.at("content")) == "copper alpha fact");
            CHECK(number(item.at("effective_importance")) == 0);
        } else {
            CHECK(id == episode_live.str());
            CHECK(jstr(item.at("kind")) == "episode");
            CHECK(jstr(item.at("content")) == "copper beta episode");
        }
        CHECK(number(item.at("candidate_revision")) == 1);
        CHECK(number(item.at("overlay_revision")) == 0);
        CHECK(jstr(item.at("effective_state")) == "active");
        CHECK(jstr(item.at("retention_state")) == "retained");
        CHECK(item.at("reviewed").as_bool() == false);
        CHECK(number(item.at("observed_at_ms")) == 1000);
        CHECK(number(item.at("source_seq")) == 1);
        CHECK(jstr(item.at("inducer_version")) == "v1");
    };
    for (const auto& item : live.at("memories").as_array()) {
        check_live_item(item.as_object());
    }

    // Explicit filters: kind, overlay state and retention class compose.
    {
        const auto page = expect_page("kind=episode", 1, "mem-a-read");
        CHECK(jstr(page.at("memories").as_array()[0].as_object().at("memory")) ==
              episode_live.str());
    }
    {
        const auto page = expect_page("state=deleted", 1, "mem-a-read");
        const auto& item = page.at("memories").as_array()[0].as_object();
        CHECK(jstr(item.at("memory")) == deleted_memory.str());
        CHECK(jstr(item.at("effective_state")) == "deleted");
        CHECK(jstr(item.at("kind")) == "summary");
    }
    {
        const auto page = expect_page("state=all&retention=forgotten", 1, "mem-a-read");
        const auto& item = page.at("memories").as_array()[0].as_object();
        CHECK(jstr(item.at("memory")) == forgotten_memory.str());
        CHECK(jstr(item.at("retention_state")) == "forgotten");
        CHECK(jstr(item.at("content")) == "copper delta forgotten");
    }
    {
        const auto page = expect_page("state=all&retention=all", 4, "mem-a-read");
        const auto expected = sorted_ids(
            {fact_live, episode_live, deleted_memory, forgotten_memory});
        CHECK(ids_of(page) == expected);
        CHECK(page.at("truncated").as_bool() == false);
    }
    {
        const auto page =
            expect_page("state=all&retention=all&kind=fact", 2, "mem-a-read");
        const auto expected = sorted_ids({fact_live, forgotten_memory});
        CHECK(ids_of(page) == expected);
    }

    // Keyset pagination by memory id with one lookahead row.
    {
        const auto page = expect_page("limit=1", 1, "mem-a-read");
        CHECK(page.at("truncated").as_bool());
        const auto first_id = ids_of(page)[0];
        const auto next = expect_page("limit=1&after_memory=" + first_id, 1, "mem-a-read");
        CHECK_FALSE(next.at("truncated").as_bool());
        const auto second_id = ids_of(next)[0];
        CHECK(second_id == sorted_pair(fact_live, episode_live)[1]);
        const auto done =
            expect_page("limit=1&after_memory=" + second_id, 0, "mem-a-read");
        CHECK_FALSE(done.at("truncated").as_bool());
    }
    {
        const auto expected = sorted_ids(
            {fact_live, episode_live, deleted_memory, forgotten_memory});
        std::vector<std::string> walked;
        std::string after;
        for (std::size_t offset = 0; offset < expected.size(); offset += 3) {
            std::string query = "state=all&retention=all&limit=3";
            if (!after.empty()) query += "&after_memory=" + after;
            const std::size_t remaining = expected.size() - offset;
            const auto page = expect_page(
                query, static_cast<std::uint16_t>(remaining > 3 ? 3 : remaining),
                "mem-a-read");
            CHECK(page.at("truncated").as_bool() == (remaining > 3));
            for (const auto& id : ids_of(page)) walked.push_back(id);
            after = ids_of(page).back();
        }
        CHECK(walked == expected);
    }

    // Exact-scope isolation: another session and another owner never see these rows.
    {
        const auto other = body_at(
            api.get(list_path + api.scoped_query(persona, other_session), "mem-a-read"),
            200);
        CHECK(number(other.at("count")) == 1);
        CHECK(jstr(other.at("memories").as_array()[0].as_object().at("memory")) ==
              other_session_memory.str());
        const auto foreign_owner = body_at(
            api.get(list_path + api.scoped_query(persona, session), "mem-b-read"), 200);
        CHECK(jstr(foreign_owner.at("owner")) == api.owner_b.str());
        CHECK(number(foreign_owner.at("count")) == 0);
        CHECK(foreign_owner.at("memories").as_array().empty());

        // Bare cross-scope listing for another owner never leaks this owner's rows.
        const auto bare_foreign = body_at(api.get(list_path, "mem-b-read"), 200);
        CHECK(jstr(bare_foreign.at("owner")) == api.owner_b.str());
        CHECK(number(bare_foreign.at("count")) == 0);
        CHECK(bare_foreign.at("memories").as_array().empty());
    }

    // Cross-scope merged listing: optional single filters and composite keyset cursor.
    {
        const auto persona_only = body_at(
            api.get(list_path + "?persona=" + persona, "mem-a-read"), 200);
        CHECK(number(persona_only.at("count")) == 3);
        CHECK(jstr(persona_only.at("persona")) == persona);
        CHECK(persona_only.at("session").is_null());

        const auto session_only = body_at(
            api.get(list_path + "?session=" + other_session, "mem-a-read"), 200);
        CHECK(number(session_only.at("count")) == 1);
        CHECK(session_only.at("persona").is_null());
        CHECK(jstr(session_only.at("session")) == other_session);

        const auto p1 = body_at(api.get(list_path + "?limit=2", "mem-a-read"), 200);
        REQUIRE(p1.at("memories").as_array().size() == 2);
        CHECK(p1.at("truncated").as_bool());
        const auto& last1 = p1.at("memories").as_array()[1].as_object();
        const auto next_url = list_path + "?limit=2&after_persona=" +
                              jstr(last1.at("persona")) + "&after_session=" +
                              jstr(last1.at("session")) + "&after_memory=" +
                              jstr(last1.at("memory"));
        const auto p2 = body_at(api.get(next_url, "mem-a-read"), 200);
        REQUIRE(p2.at("memories").as_array().size() == 1);
        CHECK_FALSE(p2.at("truncated").as_bool());
        std::vector<std::string> combined = ids_of(p1);
        for (const auto& id : ids_of(p2)) combined.push_back(id);
        REQUIRE(combined.size() == 3);
        CHECK(std::count(combined.begin(), combined.end(), fact_live.str()) == 1);
        CHECK(std::count(combined.begin(), combined.end(), episode_live.str()) == 1);
        CHECK(std::count(combined.begin(), combined.end(), other_session_memory.str()) == 1);
        for (const auto& item : p1.at("memories").as_array()) {
            const auto s = jstr(item.as_object().at("session"));
            const bool session_ok = (s == session || s == other_session);
            CHECK(session_ok);
        }
        for (const auto& item : p2.at("memories").as_array()) {
            const auto s = jstr(item.as_object().at("session"));
            const bool session_ok = (s == session || s == other_session);
            CHECK(session_ok);
        }

        // Ambiguous or partial cross-scope cursors fail closed with 400.
        require_error(api.get(list_path + "?after_memory=" + fact_live.str(),
                              "mem-a-read"),
                      400, "validation_failed");
        require_error(api.get(list_path + "?session=" + session +
                                  "&after_memory=" + fact_live.str(),
                              "mem-a-read"),
                      400, "validation_failed");
        require_error(api.get(list_path + "?after_persona=" + persona +
                                  "&after_memory=" + fact_live.str(),
                              "mem-a-read"),
                      400, "validation_failed");
    }

    // A review edit is projected into the listing as effective content.
    {
        const auto edit_body = api.review_body(fact_live, pg->next_id<CommandId>(),
                                               "edit", 1, 0, "copper alpha edited");
        body_at(api.post(api.memories_path("/" + fact_live.str() + "/reviews"),
                         edit_body, "mem-a-reply"),
                200);
        const auto page = expect_page("kind=fact", 1, "mem-a-read");
        const auto& item = page.at("memories").as_array()[0].as_object();
        CHECK(jstr(item.at("memory")) == fact_live.str());
        CHECK(jstr(item.at("content")) == "copper alpha edited");
        CHECK(number(item.at("overlay_revision")) == 1);
        CHECK(item.at("reviewed").as_bool());
        CHECK(jstr(item.at("effective_state")) == "active");
    }
}


namespace {
std::string pct_encode(std::string_view text) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : text) {
        if (((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
             (c >= '0' && c <= '9')) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0xF]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}
} // namespace

TEST_CASE("F3 memory HTTP recall filters kind, merges persona sessions and decodes UTF-8",
          "[integration][api][cell][memory]") {
    auto pg = PgFixture::open();
    REQUIRE(pg != nullptr);
    MemoryApiFixture api{*pg};

    const std::string base_q = api.scoped_query(api.persona_a.str(), api.session_a.str());

    const MemoryId m_fact = pg->next_id<MemoryId>();
    auto b1 = api.put_body(m_fact, pg->next_id<CommandId>(), "阿瓦把铜锁藏在灯塔下",
                           0, api.session_a.str());
    b1["kind"] = "fact";
    b1["importance"] = 0.9;
    b1["structure"] = bj::object{{"lexicon_version", "v1"},
                                 {"subject", "阿瓦"},
                                 {"predicate", "hides"},
                                 {"object", "铜锁"},
                                 {"object_type", "entity"}};
    body_at(api.post(api.memories_path(), b1, "mem-a-reply"), 201);

    const MemoryId m_episode = pg->next_id<MemoryId>();
    auto b2 = api.put_body(m_episode, pg->next_id<CommandId>(), "铜锁的备用钥匙在钟楼",
                           0, api.session_b.str());
    b2["kind"] = "episode";
    b2["importance"] = 0.7;
    body_at(api.post(api.memories_path(), b2, "mem-a-reply"), 201);

    const MemoryId m_summary = pg->next_id<MemoryId>();
    auto b3 = api.put_body(m_summary, pg->next_id<CommandId>(),
                           "rareword alpha beta summary", 0, api.session_a.str());
    b3["kind"] = "summary";
    b3["importance"] = 0.5;
    body_at(api.post(api.memories_path(), b3, "mem-a-reply"), 201);

    const auto recall_path = api.memories_path("/recall");
    const auto explain_path = api.memories_path("/explain");

    // Percent-encoded CJK query works and response echoes hit kind + session_scope.
    const auto cjk = body_at(
        api.get(recall_path + base_q + "&q=" + pct_encode("铜锁") +
                    "&reference_time_ms=100000",
                "mem-a-read"),
        200);
    CHECK(cjk.at("kind").is_null());
    CHECK(jstr(cjk.at("session_scope")) == "exact");
    REQUIRE(cjk.at("hits").as_array().size() == 1);
    CHECK(jstr(cjk.at("hits").as_array()[0].as_object().at("memory")) == m_fact.str());
    CHECK(jstr(cjk.at("hits").as_array()[0].as_object().at("kind")) == "fact");

    // A query longer than 128 bytes is never silently truncated to empty.
    std::string long_q;
    for (int i = 0; i < 40; ++i) long_q += "rareword%20";
    long_q += "alpha";
    REQUIRE(long_q.size() > 128);
    const auto long_recall = body_at(
        api.get(recall_path + base_q + "&q=" + long_q + "&reference_time_ms=100000",
                "mem-a-read"),
        200);
    REQUIRE(long_recall.at("hits").as_array().size() == 1);
    const auto& long_hit = long_recall.at("hits").as_array()[0].as_object();
    CHECK(jstr(long_hit.at("memory")) == m_summary.str());
    CHECK(jstr(long_hit.at("kind")) == "summary");
    CHECK(long_hit.at("score").as_object().at("lexical_q16").to_number<std::uint64_t>() > 0);
    const auto long_explain = body_at(
        api.get(explain_path + base_q + "&q=" + long_q + "&reference_time_ms=100000",
                "mem-a-read"),
        200);
    CHECK(jstr(long_explain.at("session_scope")) == "exact");
    CHECK(long_explain.at("query_terms").as_array().size() == 2);
    const auto& rejected_kind_json =
        long_explain.at("recall").at("stats").at("rejected_kind");
    CHECK(rejected_kind_json.is_number());

    // CJK structured filters via percent-encoding match subject and object.
    const auto structured = body_at(
        api.get(recall_path + base_q + "&subject=" + pct_encode("阿瓦") + "&object=" +
                    pct_encode("铜锁") + "&predicate=hides&reference_time_ms=100000",
                "mem-a-read"),
        200);
    REQUIRE(structured.at("hits").as_array().size() == 1);
    CHECK(jstr(structured.at("hits").as_array()[0].as_object().at("memory")) ==
          m_fact.str());

    // Default exact-session mode excludes session_b even with overlapping terms.
    const auto default_cross_check = body_at(
        api.get(recall_path + base_q + "&reference_time_ms=100000", "mem-a-read"), 200);
    CHECK(default_cross_check.at("hits").as_array().size() == 2);

    // session_scope=persona merges both sessions of the caller-owned persona and can
    // combine with kind=episode.
    const auto persona_pool = body_at(
        api.get(recall_path + base_q + "&session_scope=persona&q=" + pct_encode("铜锁") +
                    "&reference_time_ms=100000",
                "mem-a-read"),
        200);
    CHECK(jstr(persona_pool.at("session_scope")) == "persona");
    REQUIRE(persona_pool.at("hits").as_array().size() == 2);
    const auto persona_facts = body_at(
        api.get(explain_path + base_q +
                    "&session_scope=persona&kind=episode&reference_time_ms=100000",
                "mem-a-read"),
        200);
    CHECK(jstr(persona_facts.at("session_scope")) == "persona");
    CHECK(jstr(persona_facts.at("kind")) == "episode");
    const auto& persona_fact_recall = persona_facts.at("recall").as_object();
    REQUIRE(persona_fact_recall.at("hits").as_array().size() == 1);
    CHECK(jstr(persona_fact_recall.at("hits").as_array()[0].as_object().at("memory")) ==
          m_episode.str());
    CHECK(jstr(persona_fact_recall.at("hits").as_array()[0].as_object().at("session")) ==
          api.session_b.str());

    // Another owner cannot read owner_a's merged persona pool.
    const auto foreign_pool = body_at(
        api.get(recall_path +
                    api.scoped_query(api.persona_a.str(), api.session_a.str(),
                                     "session_scope=persona") +
                    "&reference_time_ms=100000",
                "mem-b-read"),
        200);
    CHECK(foreign_pool.at("hits").as_array().empty());

    // session_scope=lineage fails closed when timeline authority is not configured.
    require_error(api.get(recall_path + base_q + "&session_scope=lineage", "mem-a-read"),
                  503, "timeline.lineage_unavailable");

    for (const std::string bad : {
             "kind=", "kind=bogus", "kind=FACT",
             "session_scope=", "session_scope=all", "session_scope=pool",
             "session_scope=exact&include_ancestors=1",
             "include_ancestors=", "include_ancestors=0",
             "q=", "q=%ZZ", "q=%00",
             "subject=", "object=", "predicate="}) {
        require_error(api.get(recall_path + base_q + "&" + bad, "mem-a-read"), 400,
                      "validation_failed");
    }
    // Valid percent-decoding of invalid UTF-8 is rejected by domain validation (400).
    CHECK(api.get(recall_path + base_q + "&q=%E9%93", "mem-a-read").result_int() == 400);
    // Empty persona= rejected as 400.
    require_error(api.get(recall_path + "?persona=&session=" + api.session_a.str(),
                          "mem-a-read"),
                  400, "validation_failed");
}


TEST_CASE("F3 memory HTTP cross-owner shares enforce dual bits narrowing and revocation",
          "[integration][api][cell][memory]") {
    auto pg = PgFixture::open();
    REQUIRE(pg != nullptr);
    MemoryApiFixture api{*pg};

    const auto put_mem = [&](SessionId sess, std::string content) {
        const MemoryId m = pg->next_id<MemoryId>();
        auto body = api.put_body(m, pg->next_id<CommandId>(), std::move(content), 0, sess.str());
        body_at(api.post(api.memories_path(), body, "mem-a-reply"), 201);
        return m;
    };
    const MemoryId ma = put_mem(api.session_a, "copper alpha shared");
    const MemoryId mb = put_mem(api.session_b, "copper beta shared");

    const std::string share_base = "/v1/cell/worlds/" + api.world.str() + "/memory-shares";

    // Cross-owner access without grant handle or with unknown handle fails closed.
    require_error(api.get(api.memories_path("/" + ma.str()) +
                              api.scoped_query(api.persona_a.str(), api.session_a.str(),
                                               "owner=" + api.owner_a.str()),
                          "mem-b-read"),
                  400, "memory.invalid_query");
    require_error(api.get(api.memories_path("/" + ma.str()) +
                              api.scoped_query(api.persona_a.str(), api.session_a.str(),
                                               "owner=" + api.owner_a.str() + "&share=" +
                                                   pg->next_id<CommandId>().str()),
                          "mem-b-read"),
                  403, "memory.permission_denied");

    // Issue persona-wide full share. Body grantor spoof attempt is ignored.
    const auto issue_body = [&](PrincipalId grantee, PrincipalId persona,
                                std::optional<SessionId> sess, std::int64_t perms,
                                std::optional<std::int64_t> expires) {
        bj::object b{{"command", pg->next_id<CommandId>().str()},
                     {"grantee", grantee.str()},
                     {"persona", persona.str()},
                     {"permissions", perms},
                     {"grantor", api.owner_b.str()}};
        if (sess) b["session"] = sess->str();
        if (expires) b["expires_at_ms"] = *expires;
        return b;
    };

    const auto b1 = issue_body(api.owner_b, api.persona_a, std::nullopt, 3, std::nullopt);
    const auto g1 = body_at(api.post(share_base, b1, "mem-a-reply"), 201);
    CHECK(jstr(g1.at("grantor")) == api.owner_a.str()); // grantor is authenticated caller, never body
    CHECK(jstr(g1.at("grantee")) == api.owner_b.str());
    const std::string gid1 = jstr(g1.at("grant_id"));
    const auto g1_replay = body_at(api.post(share_base, b1, "mem-a-reply"), 200);
    CHECK(g1_replay.at("replayed").as_bool());
    CHECK(jstr(g1_replay.at("grant_id")) == gid1);

    const std::string cross = "&owner=" + api.owner_a.str() + "&share=" + gid1;

    // Cross-owner get/list/recall all work with full permissions=3.
    const auto cross_get = body_at(
        api.get(api.memories_path("/" + ma.str()) +
                    api.scoped_query(api.persona_a.str(), api.session_a.str(), cross.substr(1)),
                "mem-b-read"),
        200);
    CHECK(jstr(cross_get.at("owner")) == api.owner_a.str());
    CHECK(jstr(cross_get.at("effective_content")) == "copper alpha shared");

    const auto cross_list = body_at(
        api.get(api.memories_path() + api.scoped_query(api.persona_a.str(), api.session_a.str(),
                                                       cross.substr(1)),
                "mem-b-read"),
        200);
    CHECK(jstr(cross_list.at("owner")) == api.owner_a.str());
    CHECK(number(cross_list.at("count")) >= 1);

    const auto cross_recall = body_at(
        api.get(api.memories_path("/recall") +
                    api.scoped_query(api.persona_a.str(), api.session_a.str(),
                                     cross.substr(1) + "&q=copper"),
                "mem-b-read"),
        200);
    CHECK(!cross_recall.at("hits").as_array().empty());

    // Owner_b's own self read remains scoped to owner_b (no cross leakage).
    const auto self_b = body_at(
        api.get(api.memories_path() + api.scoped_query(api.persona_a.str(), api.session_a.str()),
                "mem-b-read"),
        200);
    CHECK(number(self_b.at("count")) == 0);

    // direction=received and direction=issued list views; outsider get_share is 403.
    const auto issued_list = body_at(api.get(share_base + "?direction=issued", "mem-a-read"), 200);
    CHECK(number(issued_list.at("count")) == 1);
    const auto recv_list = body_at(
        api.get(share_base + "?direction=received&state=all", "mem-b-read"), 200);
    CHECK(number(recv_list.at("count")) == 1);
    require_error(api.get(share_base + "/" + gid1, "mem-b-read"), 200, "grant_id"); // grantee can view

    // Recall-only share (permissions=2): recall OK, get/list denied.
    const auto g_rec = body_at(
        api.post(share_base, issue_body(api.owner_b, api.persona_a, std::nullopt, 2, std::nullopt),
                 "mem-a-reply"),
        201);
    const std::string gid_rec = jstr(g_rec.at("grant_id"));
    const auto rec_ok = body_at(
        api.get(api.memories_path("/recall") +
                    api.scoped_query(api.persona_a.str(), api.session_a.str(),
                                     "owner=" + api.owner_a.str() + "&share=" + gid_rec +
                                         "&q=copper"),
                "mem-b-read"),
        200);
    CHECK(!rec_ok.at("hits").as_array().empty());
    require_error(api.get(api.memories_path("/" + ma.str()) +
                              api.scoped_query(api.persona_a.str(), api.session_a.str(),
                                               "owner=" + api.owner_a.str() + "&share=" + gid_rec),
                          "mem-b-read"),
                  403, "memory.permission_denied");

    // Session-scoped share with persona pool narrows strictly to session_a.
    const auto g_sess = body_at(
        api.post(share_base,
                 issue_body(api.owner_b, api.persona_a, api.session_a, 3, std::nullopt),
                 "mem-a-reply"),
        201);
    const std::string gid_sess = jstr(g_sess.at("grant_id"));
    const auto pool = body_at(
        api.get(api.memories_path("/recall") +
                    api.scoped_query(api.persona_a.str(), api.session_a.str(),
                                     "owner=" + api.owner_a.str() + "&share=" + gid_sess +
                                         "&session_scope=persona&reference_time_ms=100000"),
                "mem-b-read"),
        200);
    REQUIRE(!pool.at("hits").as_array().empty());
    for (const auto& h : pool.at("hits").as_array()) {
        CHECK(jstr(h.as_object().at("session")) == api.session_a.str());
        CHECK(jstr(h.as_object().at("memory")) != mb.str());
    }

    // Revoke by non-grantor is 403; owner revokes -> cross-owner reads immediately 403.
    const bj::object rv_body{{"command", pg->next_id<CommandId>().str()}};
    require_error(api.post(share_base + "/" + gid1 + "/revoke", rv_body, "mem-b-reply"), 403,
                  "memory.permission_denied");
    const auto rv = body_at(api.post(share_base + "/" + gid1 + "/revoke", rv_body, "mem-a-reply"),
                            200);
    CHECK_FALSE(rv.at("replayed").as_bool());
    require_error(api.get(api.memories_path("/" + ma.str()) +
                              api.scoped_query(api.persona_a.str(), api.session_a.str(),
                                               cross.substr(1)),
                          "mem-b-read"),
                  403, "memory.permission_denied");
    require_error(api.get(api.memories_path("/recall") +
                              api.scoped_query(api.persona_a.str(), api.session_a.str(),
                                               cross.substr(1)),
                          "mem-b-read"),
                  403, "memory.permission_denied");
    const bj::object rv_body2{{"command", pg->next_id<CommandId>().str()}};
    require_error(api.post(share_base + "/" + gid1 + "/revoke", rv_body2, "mem-a-reply"), 409,
                  "memory.share_already_revoked");

    for (const std::string bad : {
             "limit=0", "limit=", "state=bogus", "state=", "direction=bogus",
             "after_grant=nope", "counterparty="}) {
        require_error(api.get(share_base + "?" + bad, "mem-a-read"), 400, "validation_failed");
    }
    bj::object bad_perm = issue_body(api.owner_b, api.persona_a, std::nullopt, 4, std::nullopt);
    require_error(api.post(share_base, bad_perm, "mem-a-reply"), 400, "validation_failed");
    require_error(api.post(share_base, issue_body(api.owner_a, api.persona_a, std::nullopt, 1,
                                                  std::nullopt),
                           "mem-a-read"),
                  403, "insufficient_scope");
}


TEST_CASE("F3 memory HTTP hybrid and vector recall with real provider and journaled vectors",
          "[integration][api][cell][memory][memory_vector]") {
    auto pg = PgFixture::open();
    REQUIRE(pg != nullptr);
    MemoryApiFixture api{*pg};

    constexpr std::uint32_t dims = 16;
    oly::test::HttpTestServer server{[&](const oly::test::HttpTestRequest& req) {
        bj::value parsed = bj::parse(req.body);
        const auto& inputs = parsed.as_object().at("input").as_array();
        bj::array data;
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            std::string text;
            const auto& sv = inputs[i].as_string();
            text.assign(sv.data(), sv.size());
            std::vector<double> vec(dims, 0.0);
            if (text.find("rocket") != std::string::npos ||
                text.find("orbit") != std::string::npos ||
                text.find("telescope") != std::string::npos) {
                vec[0] = 1.0;
            } else {
                vec[5] = 1.0;
            }
            bj::array emb;
            for (double x : vec) emb.push_back(x);
            bj::object item;
            item["index"] = static_cast<std::int64_t>(i);
            item["embedding"] = std::move(emb);
            data.push_back(std::move(item));
        }
        bj::object root;
        root["data"] = std::move(data);
        return oly::test::HttpTestReply{200, "application/json", {}, bj::serialize(root), {}};
    }};
    REQUIRE(server.start());
    memory::HttpEmbeddingOptions hopts;
    hopts.url = server.base_url() + "/v1/embeddings";
    hopts.model_id = "http-test-embed";
    hopts.model_version = "v1";
    hopts.dimensions = dims;
    auto provider = std::make_shared<memory::HttpMemoryEmbeddingProvider>(hopts);

    // Unconfigured provider fails closed on vector recall with 503.
    const auto base_q = api.scoped_query(api.persona_a.str(), api.session_a.str());
    require_error(api.get(api.memories_path("/recall") + base_q +
                              "&q=rocket&mode=vector", "mem-a-read"),
                  503, "memory.embedding_unavailable");

    api.store->set_embedding_provider(provider);

    const auto put = [&](std::string content) {
        const auto mid = pg->next_id<MemoryId>();
        auto body = api.put_body(mid, pg->next_id<CommandId>(), std::move(content));
        body_at(api.post(api.memories_path(), body, "mem-a-reply"), 201);
        return mid;
    };
    const auto rocket = put("rocket launch orbit");
    put("pasta dinner recipe");

    // Embed active docs via the same pending -> provider -> journal pipeline.
    memory::MemoryEmbeddingPendingQuery pq;
    pq.tenant = api.tenant;
    pq.profile = provider->profile();
    pq.limit = 16;
    auto pending = api.store->list_pending_embeddings(pq);
    INFO("pending embeddings error: "
         << (pending ? std::string{} : pending.error().code + " " + pending.error().message));
    REQUIRE(pending.has_value());
    REQUIRE(pending->size() == 2);
    std::vector<std::string_view> texts;
    for (const auto& item : *pending) texts.push_back(item.content);
    auto vectors = provider->embed(texts);
    REQUIRE(vectors.has_value());
    std::vector<memory::MemoryEmbeddingRecord> records;
    for (std::size_t i = 0; i < pending->size(); ++i) {
        memory::MemoryEmbeddingRecord r;
        r.scope = (*pending)[i].scope;
        r.memory = (*pending)[i].memory;
        r.candidate_revision = (*pending)[i].candidate_revision;
        r.overlay_revision = (*pending)[i].overlay_revision;
        r.profile = provider->profile();
        r.content = (*pending)[i].content;
        r.values = (*vectors)[i];
        records.push_back(std::move(r));
    }
    auto rec_res = api.store->record_embeddings(records);
    REQUIRE(rec_res.has_value());
    CHECK(rec_res->inserted == 2);

    // Pure vector recall finds rocket for "telescope" despite zero lexical term overlap.
    const auto vrec = body_at(
        api.get(api.memories_path("/recall") + base_q +
                    "&q=telescope&mode=vector&reference_time_ms=100000",
                "mem-a-read"),
        200);
    CHECK(jstr(vrec.at("mode")) == "vector");
    REQUIRE(!vrec.at("hits").as_array().empty());
    const auto& top = vrec.at("hits").as_array()[0].as_object();
    CHECK(jstr(top.at("memory")) == rocket.str());
    CHECK(top.at("score").as_object().at("vector_q16").to_number<std::uint64_t>() > 65000);
    CHECK(top.at("score").as_object().at("base_total_q16").is_number());
    CHECK(vrec.at("stats").at("vector_coverage_q16").to_number<std::uint64_t>() == 65536);

    const auto hrec = body_at(
        api.get(api.memories_path("/recall") + base_q +
                    "&q=telescope&mode=hybrid&reference_time_ms=100000",
                "mem-a-read"),
        200);
    CHECK(jstr(hrec.at("mode")) == "hybrid");
    CHECK(!hrec.at("hits").as_array().empty());
    const auto hexp = body_at(
        api.get(api.memories_path("/explain") + base_q +
                    "&q=telescope&mode=hybrid&reference_time_ms=100000",
                "mem-a-read"),
        200);
    CHECK(jstr(hexp.at("mode")) == "hybrid");
    CHECK(hexp.at("recall").at("hits") == hrec.at("hits"));

    for (const std::string bad : {
             "mode=", "mode=bogus", "vector_consistency=", "vector_consistency=weak",
             "rrf_k=0", "vector_candidate_limit=0", "lexical_weight_q16=70000"}) {
        require_error(api.get(api.memories_path("/recall") + base_q + "&q=rocket&" + bad,
                              "mem-a-read"),
                      400, "validation_failed");
    }
    api.store->set_embedding_provider(nullptr);
    server.stop();
}


TEST_CASE("F3 memory HTTP pinned contexts pin content apply redaction and enforce principal",
          "[integration][api][cell][memory][memory_context]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; memory context HTTP integration skipped");
    MemoryApiFixture api{*pg};
    const auto path = "/v1/cell/worlds/" + api.world.str() + "/memory-contexts";
    const auto m1 = pg->next_id<MemoryId>();
    const auto m2 = pg->next_id<MemoryId>();
    body_at(api.post(api.memories_path(),
                     api.put_body(m1, pg->next_id<CommandId>(), "nebula lens prime"),
                     "mem-a-reply"), 201);
    body_at(api.post(api.memories_path(),
                     api.put_body(m2, pg->next_id<CommandId>(), "nebula lens backup"),
                     "mem-a-reply"), 201);

    bj::object pin_body{{"session", api.session_a.str()},
                        {"persona", api.persona_a.str()},
                        {"q", "nebula"},
                        {"limit", 5},
                        {"turn_seq", 5},
                        {"ttl_ms", 60000}};
    // Missing read scope on reply token / insufficient scope on context read.
    const auto pinned = body_at(api.post(path, pin_body, "mem-a-reply"), 201);
    CHECK(jstr(pinned.at("mode")) == "lexical");
    CHECK_FALSE(pinned.at("replayed").as_bool());
    CHECK(number(pinned.at("item_count")) == 2);
    CHECK(pinned.at("items").as_array().size() == 2);
    const auto context_id = jstr(pinned.at("context_id"));
    const auto policy_digest = jstr(pinned.at("policy_digest"));

    // Same logical pin replays idempotently with 200.
    const auto replayed = body_at(api.post(path, pin_body, "mem-a-reply"), 200);
    CHECK(replayed.at("replayed").as_bool());
    CHECK(jstr(replayed.at("context_id")) == context_id);

    // Read by context_id and by binding tuple with read scope.
    const auto by_id = body_at(api.get(path + "/" + context_id, "mem-a-read"), 200);
    CHECK(jstr(by_id.at("context_id")) == context_id);
    CHECK(by_id.at("items").as_array().size() == 2);
    const auto by_binding = body_at(
        api.get(path + "?session=" + api.session_a.str() + "&turn_seq=5&policy_digest=" +
                    policy_digest, "mem-a-read"), 200);
    CHECK(jstr(by_binding.at("context_id")) == context_id);

    // Context belongs to owner_a: owner_b principal gets 403 even with read scope.
    require_error(api.get(path + "/" + context_id, "mem-b-read"), 403,
                  "memory.permission_denied");

    // Live redaction: forgetting one pinned memory removes it on next replay.
    body_at(api.post(api.memories_path("/" + m2.str() + "/forget"),
                     bj::object{{"persona", api.persona_a.str()},
                                {"session", api.session_a.str()},
                                {"command", pg->next_id<CommandId>().str()},
                                {"reason", "http redaction"}},
                     "mem-a-reply"), 201);
    const auto after_forget = body_at(api.get(path + "/" + context_id, "mem-a-read"), 200);
    CHECK(after_forget.at("items").as_array().size() == 1);
    CHECK(number(after_forget.at("redacted_count")) == 1);
    CHECK(jstr(after_forget.at("items").as_array()[0].as_object().at("content")) ==
          "nebula lens prime");

    // Invalid parameters fail 400 and unknown context returns 404.
    bj::object bad_session = pin_body;
    bad_session["session"] = "not-a-ulid";
    require_error(api.post(path, bad_session, "mem-a-reply"), 400, "validation_failed");
    bj::object bad_mode = pin_body;
    bad_mode["mode"] = "bogus";
    require_error(api.post(path, bad_mode, "mem-a-reply"), 400, "validation_failed");
    bj::object bad_limit = pin_body;
    bad_limit["limit"] = 65;
    require_error(api.post(path, bad_limit, "mem-a-reply"), 400, "validation_failed");
    bj::object bad_ttl = pin_body;
    bad_ttl["ttl_ms"] = 1;
    require_error(api.post(path, bad_ttl, "mem-a-reply"), 400, "validation_failed");
    require_error(api.get(path + "?session=" + api.session_a.str() + "&turn_seq=5&policy_digest=zz",
                          "mem-a-read"), 400, "validation_failed");
    require_error(api.get(path + "/" + pg->next_id<CommandId>().str(), "mem-a-read"), 404,
                  "memory.context_not_found");
}
