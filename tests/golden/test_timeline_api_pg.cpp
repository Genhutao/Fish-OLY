// F5 persistent timeline HTTP e2e: real in-process server -> CellServiceGateway ->
// CellService -> PostgreSQL timeline authority (+ F3 memory authority for the ancestor
// visibility case). OLY_PG_DSN is required for this suite (otherwise SKIP).
//
// The suite exercises the complete persisted session graph (root/advance/fork/sandbox/
// discard/rollback/chain), immutable cutpoints and append-only retention pins, the
// service-token scope gates, restart read-back and the F3 `include_ancestors` bridge
// (ancestor-visible, future/sibling/other-owner isolated, exact-session default), plus the
// explicit fail-closed behaviour when no timeline store is assembled.
#include "support/world_pg_fixture.hpp"

#include <oly/api/server.hpp>
#include <oly/app/cell_service_gateway.hpp>
#include <oly/cell_svc/cell_service.hpp>
#include <oly/memory_pg/postgres_memory_store.hpp>
#include <oly/timeline_pg/postgres_timeline_store.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

using namespace oly;
using namespace oly::test;
namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;
namespace w = oly::world;
namespace tp = oly::timeline_pg;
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

const bj::object& effect_of(const bj::object& body) {
    return body.at("effect").as_object();
}

bool effect_bool(const bj::object& body, const char* key) {
    const auto& effect = effect_of(body);
    return effect.at(key).as_bool();
}

// One persisted timeline world plus the real CellService/memory composition, assembled
// exactly like the production HTTP server. `with_timeline=false` covers the explicit
// opt-in fail-closed contract; `with_memory=true` assembles the F3 authority so the
// include_ancestors bridge (and its absence) can be exercised.
struct TimelineApiFixture {
    TimelineApiFixture(PgFixture& fixture, bool with_timeline, bool with_memory)
        : pg(fixture), timeline_enabled(with_timeline), memory_enabled(with_memory),
          tenant(pg.next_id<cell::TenantId>()), owner(pg.next_id<PrincipalId>()),
          other(pg.next_id<PrincipalId>()), persona(pg.next_id<PrincipalId>()),
          world(pg.next_id<w::WorldId>()), canon(pg.next_id<SessionId>()),
          dir(std::filesystem::temp_directory_path() /
              ("oly-timeline-api-pg-" + pg.next_id<CommandId>().str())),
          timeline(with_timeline ? open_timeline_store() : nullptr),
          memory(with_memory ? open_memory_store() : nullptr) {
        start();
    }

    ~TimelineApiFixture() {
        stop();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::shared_ptr<tp::PostgresTimelineStore> open_timeline_store() {
        tp::PostgresTimelineStoreOptions options;
        options.connection_string = pg.dsn;
        options.pool_size = 4;
        options.connect_timeout_seconds = 10;
        options.statement_timeout_ms = 30000;
        options.lock_timeout_ms = 5000;
        auto opened = tp::PostgresTimelineStore::open(std::move(options));
        if (!opened) FAIL("timeline store open: " << opened.error().code);
        return std::shared_ptr<tp::PostgresTimelineStore>{std::move(*opened)};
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
        options.signing_key.secret.fill(std::byte{0x54});
        options.signing_key.issue_from = cell::UnixMillis{pg.now - 86400000};
        options.signing_key.issue_until = cell::UnixMillis{pg.now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        options.timeline_store = timeline;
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
        server->auth().register_service_token("tl-admin", owner, api::kScopeAdmin);
        server->auth().register_service_token("tl-read", owner, api::kScopeRead);
        server->auth().register_service_token("tl-reply", owner, api::kScopeReply);
        server->auth().register_service_token("tl-b-admin", other, api::kScopeAdmin);
        server->auth().register_service_token("tl-b-read", other, api::kScopeRead);
        server->auth().register_service_token("tl-b-reply", other, api::kScopeReply);
        const auto listening = server->start();
        REQUIRE(listening.has_value());
        port = *listening;
    }

    void stop() {
        if (server) server->stop();
        server.reset();
    }

    // Reopens every authority and a fresh HTTP server over the same (tenant, world): the
    // persisted timeline graph must survive without in-process state.
    void restart() {
        stop();
        timeline.reset();
        memory.reset();
        if (timeline_enabled) timeline = open_timeline_store();
        if (memory_enabled) memory = open_memory_store();
        start();
    }

    // ── paths ───────────────────────────────────────────────────────────────
    std::string timeline_path(std::string_view suffix = {}) const {
        return "/v1/cell/worlds/" + world.str() + "/timeline" + std::string{suffix};
    }

    std::string sessions_path() const { return timeline_path("/sessions"); }

    std::string session_path(const SessionId& session) const {
        return sessions_path() + "/" + session.str();
    }

    std::string session_sub(const SessionId& session, std::string_view tail) const {
        return session_path(session) + "/" + std::string{tail};
    }

    std::string cutpoints_path() const { return timeline_path("/cutpoints"); }

    std::string cutpoint_path(const timeline::TimelineCutId& cut) const {
        return cutpoints_path() + "/" + cut.str();
    }

    std::string cutpoint_pins_path(const timeline::TimelineCutId& cut) const {
        return cutpoint_path(cut) + "/pins";
    }

    std::string cutpoint_release_path(const timeline::TimelineCutId& cut,
                                      const timeline::TimelinePinId& pin) const {
        return cutpoint_pins_path(cut) + "/" + pin.str() + "/release";
    }

    std::string memories_path(std::string_view suffix = {}) const {
        return "/v1/cell/worlds/" + world.str() + "/memories" + std::string{suffix};
    }

    std::string scoped_query(const SessionId& session, std::string extra = {}) const {
        std::string out = "?persona=" + persona.str() + "&session=" + session.str();
        if (!extra.empty()) {
            out.push_back('&');
            out += extra;
        }
        return out;
    }

    // ── HTTP ────────────────────────────────────────────────────────────────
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

    // ── request bodies ──────────────────────────────────────────────────────
    bj::object register_body(const SessionId& session, const SessionId& canon_id,
                             const CommandId& command) const {
        return {{"session", session.str()},
                {"canon", canon_id.str()},
                {"command", command.str()}};
    }

    static bj::object advance_body(std::uint64_t committed_seq, const CommandId& command) {
        return {{"committed_seq", committed_seq}, {"command", command.str()}};
    }

    static bj::object fork_body(std::uint64_t fork_offset, const SessionId& new_session,
                                const std::optional<SessionId>& canon_id,
                                const std::optional<bool>& sandbox,
                                const CommandId& command) {
        bj::object body{{"fork_offset", fork_offset},
                        {"new_session", new_session.str()},
                        {"command", command.str()}};
        if (canon_id) body["canon"] = canon_id->str();
        if (sandbox) body["sandbox"] = *sandbox;
        return body;
    }

    static bj::object rollback_body(std::uint64_t to_seq, const SessionId& new_session,
                                    const std::optional<SessionId>& canon_id,
                                    const CommandId& command) {
        bj::object body{{"to_seq", to_seq},
                        {"new_session", new_session.str()},
                        {"command", command.str()}};
        if (canon_id) body["canon"] = canon_id->str();
        return body;
    }

    static bj::object command_body(const CommandId& command) {
        return {{"command", command.str()}};
    }

    bj::object cutpoint_body(const SessionId& session, std::uint64_t cut_seq,
                             const SessionId& canon_id, const CommandId& command,
                             std::optional<std::uint32_t> schema_version = std::nullopt,
                             std::string reason = {}) const {
        bj::object body{{"session", session.str()},
                        {"cut_seq", cut_seq},
                        {"canon", canon_id.str()},
                        {"command", command.str()}};
        if (schema_version) body["schema_version"] = *schema_version;
        if (!reason.empty()) body["reason"] = std::move(reason);
        return body;
    }

    static bj::object pin_body(const CommandId& command, std::string reason = {}) {
        bj::object body{{"command", command.str()}};
        if (!reason.empty()) body["reason"] = std::move(reason);
        return body;
    }

    bj::object put_body(const MemoryId memory_id, const CommandId& command,
                        std::string content, const SessionId& session,
                        std::uint64_t source_seq) const {
        return {{"memory", memory_id.str()},
                {"command", command.str()},
                {"expected_revision", 0},
                {"content", std::move(content)},
                {"kind", "fact"},
                {"persona", persona.str()},
                {"session", session.str()},
                {"source_seq", source_seq},
                {"observed_at_ms", 1000}};
    }

    static std::vector<std::string> hit_contents(const bj::object& body) {
        std::vector<std::string> contents;
        for (const auto& item : body.at("hits").as_array()) {
            contents.push_back(jstr(item.as_object().at("content")));
        }
        std::sort(contents.begin(), contents.end());
        return contents;
    }

    static std::vector<std::string> node_sessions(const bj::object& body, const char* key) {
        std::vector<std::string> sessions;
        for (const auto& item : body.at(key).as_array()) {
            sessions.push_back(jstr(item.as_object().at("session")));
        }
        return sessions;
    }

    PgFixture& pg;
    bool timeline_enabled{false};
    bool memory_enabled{false};
    cell::TenantId tenant;
    PrincipalId owner;
    PrincipalId other;
    PrincipalId persona;
    w::WorldId world;
    SessionId canon;
    std::filesystem::path dir;
    std::shared_ptr<tp::PostgresTimelineStore> timeline;
    std::shared_ptr<mp::PostgresMemoryStore> memory;
    std::unique_ptr<api::Server> server;
    std::uint16_t port{};
};

} // namespace

TEST_CASE("F5 timeline HTTP graph: root, advance, forks, sandbox, discard, rollback, restart",
          "[integration][api][cell][timeline]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL timeline HTTP e2e skipped");
    TimelineApiFixture api{*pg, true, false};

    const SessionId root = pg->next_id<SessionId>();
    const SessionId branch = pg->next_id<SessionId>();
    const SessionId sandbox = pg->next_id<SessionId>();
    const SessionId rollback_branch = pg->next_id<SessionId>();
    const CommandId register_command = pg->next_id<CommandId>();

    // ── register root (admin) ───────────────────────────────────────────────
    const auto register_body = api.register_body(root, api.canon, register_command);
    const auto created = body_at(api.post(api.sessions_path(), register_body, "tl-admin"), 201);
    CHECK(jstr(created.at("state")) == "committed");
    CHECK_FALSE(created.at("replayed").as_bool());
    CHECK(jstr(created.at("tenant")) == api.tenant.str());
    CHECK(jstr(created.at("world")) == api.world.str());
    const auto& root_node = effect_of(created);
    CHECK(jstr(root_node.at("session")) == root.str());
    CHECK(root_node.at("parent").is_null());
    CHECK(number(root_node.at("fork_offset")) == 0);
    CHECK(jstr(root_node.at("canon")) == api.canon.str());
    CHECK(number(root_node.at("committed_seq")) == 0);
    CHECK(number(root_node.at("depth")) == 0);
    CHECK_FALSE(root_node.at("sandbox").as_bool());
    CHECK_FALSE(root_node.at("sealed").as_bool());
    CHECK(jstr(root_node.at("state")) == "active");
    CHECK(number(root_node.at("revision")) == 1);
    CHECK(number(root_node.at("created_at_ms")) > 0);
    CHECK(number(root_node.at("updated_at_ms")) == number(root_node.at("created_at_ms")));

    // Same command + same canonical request replays; the root is never duplicated.
    const auto replayed_root =
        body_at(api.post(api.sessions_path(), register_body, "tl-admin"), 200);
    CHECK(replayed_root.at("replayed").as_bool());
    CHECK(effect_of(replayed_root) == root_node);
    require_error(api.post(api.sessions_path(), register_body, "tl-reply"), 403,
                  "insufficient_scope");
    require_error(api.post(api.sessions_path(), register_body, "tl-read"), 403,
                  "insufficient_scope");

    // A second root with the same session id is a conflict, not a silent no-op.
    require_error(api.post(api.sessions_path(),
                           api.register_body(root, api.canon, pg->next_id<CommandId>()),
                           "tl-admin"),
                  409, "timeline.session_exists");
    // Same command with a different canonical request is an identity conflict.
    require_error(api.post(api.sessions_path(),
                           api.register_body(root, pg->next_id<SessionId>(), register_command),
                           "tl-admin"),
                  409, "timeline.identity_conflict");

    // ── advance the committed watermark (reply) ─────────────────────────────
    const CommandId advance_command = pg->next_id<CommandId>();
    const auto advanced = body_at(
        api.post(api.session_sub(root, "advance"), TimelineApiFixture::advance_body(3,
                                                                                    advance_command),
                 "tl-reply"),
        200);
    CHECK(number(effect_of(advanced).at("committed_seq")) == 3);
    CHECK(number(effect_of(advanced).at("revision")) == 2);
    const auto replayed_advance = body_at(
        api.post(api.session_sub(root, "advance"),
                 TimelineApiFixture::advance_body(3, advance_command), "tl-reply"),
        200);
    CHECK(replayed_advance.at("replayed").as_bool());
    // A fresh command only advances the watermark; repeating the current value is a
    // conflict (same-command replay above is the idempotent path).
    require_error(api.post(api.session_sub(root, "advance"),
                           TimelineApiFixture::advance_body(3, pg->next_id<CommandId>()),
                           "tl-reply"),
                  409, "timeline.watermark_invalid");
    require_error(api.post(api.session_sub(root, "advance"),
                           TimelineApiFixture::advance_body(2, pg->next_id<CommandId>()),
                           "tl-reply"),
                  409, "timeline.watermark_invalid");

    // ── fork a branch at a committed offset (reply) ─────────────────────────
    const CommandId fork_command = pg->next_id<CommandId>();
    const auto fork_body =
        TimelineApiFixture::fork_body(2, branch, std::nullopt, std::nullopt, fork_command);
    const auto forked =
        body_at(api.post(api.session_sub(root, "forks"), fork_body, "tl-reply"), 201);
    CHECK(jstr(effect_of(forked).at("state")) == "active");
    CHECK(jstr(effect_of(forked).at("session")) == branch.str());
    CHECK(jstr(effect_of(forked).at("parent")) == root.str());
    CHECK(number(effect_of(forked).at("fork_offset")) == 2);
    CHECK(number(effect_of(forked).at("depth")) == 1);
    CHECK(jstr(effect_of(forked).at("canon")) == api.canon.str());
    CHECK(number(effect_of(forked).at("committed_seq")) == 0);
    const auto replayed_fork =
        body_at(api.post(api.session_sub(root, "forks"), fork_body, "tl-reply"), 200);
    CHECK(replayed_fork.at("replayed").as_bool());
    CHECK(effect_of(replayed_fork) == effect_of(forked));
    // Same command, different canonical request: identity conflict (never a second fork).
    const auto conflicting_fork =
        TimelineApiFixture::fork_body(1, branch, std::nullopt, std::nullopt, fork_command);
    require_error(api.post(api.session_sub(root, "forks"), conflicting_fork, "tl-reply"),
                  409, "timeline.identity_conflict");
    // Forking into the parent's future is refused.
    const auto future_fork = TimelineApiFixture::fork_body(
        9, pg->next_id<SessionId>(), std::nullopt, std::nullopt, pg->next_id<CommandId>());
    require_error(api.post(api.session_sub(root, "forks"), future_fork, "tl-reply"), 409,
                  "timeline.fork_offset_invalid");
    // A fork that re-applies an existing branch id is refused.
    const auto duplicate_fork = TimelineApiFixture::fork_body(
        1, branch, std::nullopt, std::nullopt, pg->next_id<CommandId>());
    require_error(api.post(api.session_sub(root, "forks"), duplicate_fork, "tl-reply"), 409,
                  "timeline.session_exists");

    // Chain reads are root -> viewer and include every ancestor exactly once.
    const auto chain = body_at(api.get(api.session_sub(branch, "chain"), "tl-read"), 200);
    CHECK(jstr(chain.at("state")) == "ok");
    CHECK(jstr(chain.at("viewer")) == branch.str());
    CHECK(api.node_sessions(chain, "nodes") ==
          (std::vector<std::string>{root.str(), branch.str()}));
    const auto& chain_nodes = chain.at("nodes").as_array();
    REQUIRE(chain_nodes.size() == 2);
    CHECK(number(chain_nodes[0].as_object().at("depth")) == 0);
    CHECK(number(chain_nodes[0].as_object().at("committed_seq")) == 3);
    CHECK(number(chain_nodes[1].as_object().at("depth")) == 1);
    CHECK(number(chain_nodes[1].as_object().at("fork_offset")) == 2);
    const auto root_chain = body_at(api.get(api.session_sub(root, "chain"), "tl-read"), 200);
    CHECK(api.node_sessions(root_chain, "nodes") == std::vector<std::string>{root.str()});
    require_error(api.get(api.session_sub(pg->next_id<SessionId>(), "chain"), "tl-read"), 404,
                  "timeline.session_not_found");

    // Node read + bounded listing by parent and state.
    const auto node = body_at(api.get(api.session_path(branch), "tl-read"), 200);
    CHECK(jstr(node.at("node").as_object().at("session")) == branch.str());
    CHECK(jstr(node.at("node").as_object().at("parent")) == root.str());
    require_error(api.get(api.session_path(pg->next_id<SessionId>()), "tl-read"), 404,
                  "timeline.session_not_found");
    const auto by_parent =
        body_at(api.get(api.sessions_path() + "?parent=" + root.str(), "tl-read"), 200);
    CHECK(api.node_sessions(by_parent, "nodes") == std::vector<std::string>{branch.str()});
    CHECK_FALSE(by_parent.at("truncated").as_bool());
    require_error(api.get(api.sessions_path() + "?state=unknown-state", "tl-read"), 400,
                  "validation_failed");
    require_error(api.get(api.sessions_path() + "?limit=0", "tl-read"), 400,
                  "validation_failed");
    require_error(api.get(api.sessions_path() + "?limit=257", "tl-read"), 400,
                  "validation_failed");
    const auto limited = body_at(api.get(api.sessions_path() + "?limit=1", "tl-read"), 200);
    CHECK(limited.at("nodes").as_array().size() == 1);
    CHECK(limited.at("truncated").as_bool());

    // ── sandbox fork + discard seals the whole subtree (admin) ──────────────
    const auto sandboxed = body_at(
        api.post(api.session_sub(root, "sandbox"),
                 TimelineApiFixture::fork_body(1, sandbox, std::nullopt, std::nullopt,
                                               pg->next_id<CommandId>()),
                 "tl-reply"),
        201);
    CHECK(jstr(sandboxed.at("state")) == "sandboxed");
    CHECK(effect_bool(sandboxed, "sandbox"));
    CHECK(jstr(effect_of(sandboxed).at("state")) == "sandbox");
    CHECK(number(effect_of(sandboxed).at("fork_offset")) == 1);
    // The dedicated sandbox route refuses an explicit sandbox=false.
    require_error(api.post(api.session_sub(root, "sandbox"),
                           TimelineApiFixture::fork_body(1, pg->next_id<SessionId>(),
                                                         std::nullopt, false,
                                                         pg->next_id<CommandId>()),
                           "tl-reply"),
                  400, "validation_failed");
    const auto sandbox_listing =
        body_at(api.get(api.sessions_path() + "?state=sandbox", "tl-read"), 200);
    CHECK(api.node_sessions(sandbox_listing, "nodes") ==
          std::vector<std::string>{sandbox.str()});

    // A child of the sandbox branch is part of the discarded subtree: discard seals every
    // descendant, and the sealed child accepts neither watermarks nor new forks.
    const SessionId sandbox_child = pg->next_id<SessionId>();
    const auto sandbox_child_forked = body_at(
        api.post(api.session_sub(sandbox, "forks"),
                 TimelineApiFixture::fork_body(0, sandbox_child, std::nullopt, std::nullopt,
                                               pg->next_id<CommandId>()),
                 "tl-reply"),
        201);
    CHECK(number(effect_of(sandbox_child_forked).at("depth")) == 2);
    CHECK(jstr(effect_of(sandbox_child_forked).at("parent")) == sandbox.str());
    CHECK_FALSE(effect_of(sandbox_child_forked).at("sandbox").as_bool());

    const auto discarded = body_at(
        api.post(api.session_sub(sandbox, "discard"),
                 TimelineApiFixture::command_body(pg->next_id<CommandId>()), "tl-admin"),
        200);
    CHECK(jstr(discarded.at("state")) == "discarded");
    CHECK(number(effect_of(discarded).at("sealed_nodes")) == 2);
    // Discarding is one-way: a repeated discard is a conflict, and a sealed branch accepts
    // neither watermarks nor new forks.
    require_error(api.post(api.session_sub(sandbox, "discard"),
                           TimelineApiFixture::command_body(pg->next_id<CommandId>()),
                           "tl-admin"),
                  409, "timeline.session_sealed");
    require_error(api.post(api.session_sub(sandbox, "advance"),
                           TimelineApiFixture::advance_body(1, pg->next_id<CommandId>()),
                           "tl-reply"),
                  409, "timeline.session_sealed");
    require_error(api.post(api.session_sub(sandbox, "forks"),
                           TimelineApiFixture::fork_body(0, pg->next_id<SessionId>(),
                                                         std::nullopt, std::nullopt,
                                                         pg->next_id<CommandId>()),
                           "tl-reply"),
                  409, "timeline.session_sealed");
    const auto sealed_listing =
        body_at(api.get(api.sessions_path() + "?state=sealed", "tl-read"), 200);
    const auto sealed_sessions = api.node_sessions(sealed_listing, "nodes");
    REQUIRE(sealed_sessions.size() == 2);
    CHECK(std::find(sealed_sessions.begin(), sealed_sessions.end(), sandbox.str()) !=
          sealed_sessions.end());
    CHECK(std::find(sealed_sessions.begin(), sealed_sessions.end(), sandbox_child.str()) !=
          sealed_sessions.end());
    // Sealed branches stay auditable.
    CHECK(jstr(body_at(api.get(api.session_path(sandbox), "tl-read"), 200)
                   .at("node").as_object().at("state")) == "sealed");
    CHECK(jstr(body_at(api.get(api.session_path(sandbox_child), "tl-read"), 200)
                   .at("node").as_object().at("state")) == "sealed");
    const auto sealed_chain =
        body_at(api.get(api.session_sub(sandbox_child, "chain"), "tl-read"), 200);
    CHECK(sealed_chain.at("nodes").as_array().size() == 3); // root, sandbox, sealed child
    CHECK(jstr(sealed_chain.at("nodes").as_array().back().as_object().at("state")) ==
          "sealed");
    require_error(api.post(api.session_sub(sandbox_child, "advance"),
                           TimelineApiFixture::advance_body(1, pg->next_id<CommandId>()),
                           "tl-reply"),
                  409, "timeline.session_sealed");
    require_error(api.post(api.session_sub(sandbox_child, "forks"),
                           TimelineApiFixture::fork_body(0, pg->next_id<SessionId>(),
                                                         std::nullopt, std::nullopt,
                                                         pg->next_id<CommandId>()),
                           "tl-reply"),
                  409, "timeline.session_sealed");
    // A root can never be discarded.
    require_error(api.post(api.session_sub(root, "discard"),
                           TimelineApiFixture::command_body(pg->next_id<CommandId>()),
                           "tl-admin"),
                  409, "timeline.root_immutable");

    // ── rollback appends a corrective branch; the source line stays intact ──
    const auto rolled_back = body_at(
        api.post(api.session_sub(root, "rollback"),
                 TimelineApiFixture::rollback_body(1, rollback_branch, std::nullopt,
                                                   pg->next_id<CommandId>()),
                 "tl-reply"),
        201);
    CHECK(jstr(effect_of(rolled_back).at("session")) == rollback_branch.str());
    CHECK(jstr(effect_of(rolled_back).at("parent")) == root.str());
    CHECK(number(effect_of(rolled_back).at("fork_offset")) == 1);
    CHECK(number(effect_of(rolled_back).at("depth")) == 1);
    CHECK(jstr(effect_of(rolled_back).at("state")) == "active");
    require_error(api.post(api.session_sub(root, "rollback"),
                           TimelineApiFixture::rollback_body(
                               9, pg->next_id<SessionId>(), std::nullopt,
                               pg->next_id<CommandId>()),
                           "tl-reply"),
                  409, "timeline.fork_offset_invalid");
    require_error(api.post(api.session_sub(root, "rollback"),
                           TimelineApiFixture::rollback_body(
                               1, rollback_branch, std::nullopt, pg->next_id<CommandId>()),
                           "tl-reply"),
                  409, "timeline.session_exists");
    // The original line still reports its own watermark; rollback never rewrites history.
    const auto root_after_rollback = body_at(api.get(api.session_path(root), "tl-read"), 200);
    CHECK(number(root_after_rollback.at("node").as_object().at("committed_seq")) == 3);
    CHECK(number(root_after_rollback.at("node").as_object().at("revision")) == 2);
    const auto rollback_chain =
        body_at(api.get(api.session_sub(rollback_branch, "chain"), "tl-read"), 200);
    CHECK(api.node_sessions(rollback_chain, "nodes") ==
          (std::vector<std::string>{root.str(), rollback_branch.str()}));

    // ── branch can advance independently of its parent ──────────────────────
    const auto branch_advanced = body_at(
        api.post(api.session_sub(branch, "advance"),
                 TimelineApiFixture::advance_body(2, pg->next_id<CommandId>()), "tl-reply"),
        200);
    CHECK(number(effect_of(branch_advanced).at("committed_seq")) == 2);
    const auto root_still = body_at(api.get(api.session_path(root), "tl-read"), 200);
    CHECK(number(root_still.at("node").as_object().at("committed_seq")) == 3);
    // Fork the already-advanced branch at its new watermark.
    const SessionId grandchild = pg->next_id<SessionId>();
    const auto grandchild_forked = body_at(
        api.post(api.session_sub(branch, "forks"),
                 TimelineApiFixture::fork_body(2, grandchild, std::nullopt, std::nullopt,
                                               pg->next_id<CommandId>()),
                 "tl-reply"),
        201);
    CHECK(number(effect_of(grandchild_forked).at("depth")) == 2);
    CHECK(jstr(effect_of(grandchild_forked).at("parent")) == branch.str());
    const auto grandchild_chain =
        body_at(api.get(api.session_sub(grandchild, "chain"), "tl-read"), 200);
    CHECK(api.node_sessions(grandchild_chain, "nodes") ==
          (std::vector<std::string>{root.str(), branch.str(), grandchild.str()}));

    // ── restart: reopened authority + fresh server reads the same graph ─────
    const auto cutpoint_created = body_at(
        api.post(api.cutpoints_path(),
                 api.cutpoint_body(root, 2, api.canon, pg->next_id<CommandId>()),
                 "tl-admin"),
        201);
    const auto cut_id_text = jstr(effect_of(cutpoint_created).at("cut_id"));
    const auto chain_before = body_at(api.get(api.session_sub(grandchild, "chain"), "tl-read"),
                                      200);
    const auto node_before = body_at(api.get(api.session_path(root), "tl-read"), 200);
    const auto cutpoint_before = body_at(api.get(api.cutpoint_path(
                                                  timeline::TimelineCutId::from_string(
                                                      cut_id_text)
                                                      .value()),
                                          "tl-read"),
                                         200);
    api.restart();
    const auto chain_after = body_at(api.get(api.session_sub(grandchild, "chain"), "tl-read"),
                                     200);
    CHECK(chain_after.at("nodes") == chain_before.at("nodes"));
    const auto node_after = body_at(api.get(api.session_path(root), "tl-read"), 200);
    CHECK(node_after.at("node") == node_before.at("node"));
    const auto cutpoint_after = body_at(api.get(api.cutpoint_path(
                                                 timeline::TimelineCutId::from_string(
                                                     cut_id_text)
                                                     .value()),
                                         "tl-read"),
                                        200);
    CHECK(cutpoint_after.at("cutpoint") == cutpoint_before.at("cutpoint"));
    // The default engine filter returns every persisted node for the scope.
    const auto all_nodes = body_at(api.get(api.sessions_path() + "?limit=256", "tl-read"), 200);
    CHECK(all_nodes.at("nodes").as_array().size() >= 6);
    CHECK_FALSE(all_nodes.at("truncated").as_bool());
}

TEST_CASE("F5 timeline HTTP cutpoints: immutable checkpoints and retention pins",
          "[integration][api][cell][timeline]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL timeline HTTP e2e skipped");
    TimelineApiFixture api{*pg, true, false};

    const SessionId root = pg->next_id<SessionId>();
    body_at(api.post(api.sessions_path(),
                     api.register_body(root, api.canon, pg->next_id<CommandId>()), "tl-admin"),
            201);
    body_at(api.post(api.session_sub(root, "advance"),
                     TimelineApiFixture::advance_body(2, pg->next_id<CommandId>()), "tl-reply"),
            200);

    const CommandId create_command = pg->next_id<CommandId>();
    const auto create_body =
        api.cutpoint_body(root, 1, api.canon, create_command, 1u, "retention-check");
    const auto created =
        body_at(api.post(api.cutpoints_path(), create_body, "tl-admin"), 201);
    CHECK(jstr(created.at("state")) == "checkpointed");
    CHECK_FALSE(created.at("replayed").as_bool());
    const auto& checkpoint = effect_of(created);
    CHECK(jstr(checkpoint.at("session")) == root.str());
    CHECK(number(checkpoint.at("cut_seq")) == 1);
    CHECK(jstr(checkpoint.at("canon")) == api.canon.str());
    CHECK(number(checkpoint.at("schema_version")) == 1);
    CHECK(jstr(checkpoint.at("digest")).size() == 64);
    CHECK(number(checkpoint.at("pin_count")) == 1); // create also appends its first pin
    CHECK(number(checkpoint.at("created_at_ms")) > 0);
    REQUIRE(effect_of(created).at("pin").is_string());
    const auto cut_id_text = jstr(checkpoint.at("cut_id"));
    const auto cut_id = timeline::TimelineCutId::from_string(cut_id_text);
    REQUIRE(cut_id.has_value());
    CHECK_FALSE(cut_id->is_nil());

    // Same command + same canonical request replays the immutable checkpoint.
    const auto replayed =
        body_at(api.post(api.cutpoints_path(), create_body, "tl-admin"), 200);
    CHECK(replayed.at("replayed").as_bool());
    CHECK(jstr(effect_of(replayed).at("cut_id")) == cut_id_text);
    CHECK(number(effect_of(replayed).at("pin_count")) == 1);
    // Same command, different prefix: identity conflict.
    require_error(api.post(api.cutpoints_path(),
                           api.cutpoint_body(root, 2, api.canon, create_command), "tl-admin"),
                  409, "timeline.identity_conflict");
    // A cutpoint may only name an already committed prefix.
    require_error(api.post(api.cutpoints_path(),
                           api.cutpoint_body(root, 3, api.canon,
                                             pg->next_id<CommandId>()),
                           "tl-admin"),
                  409, "timeline.cutpoint_not_committed");
    // The canonical pointer must match the committed session canon.
    require_error(api.post(api.cutpoints_path(),
                           api.cutpoint_body(root, 1, pg->next_id<SessionId>(),
                                             pg->next_id<CommandId>()),
                           "tl-admin"),
                  409, "timeline.cutpoint_canon_mismatch");
    require_error(api.post(api.cutpoints_path(),
                           api.cutpoint_body(root, 1, api.canon,
                                             pg->next_id<CommandId>(), 2u),
                           "tl-admin"),
                  400, "validation_failed");
    require_error(api.post(api.cutpoints_path(),
                           api.cutpoint_body(pg->next_id<SessionId>(), 1, api.canon,
                                             pg->next_id<CommandId>()),
                           "tl-admin"),
                  404, "timeline.session_not_found");

    // Bounded read faces.
    const auto listed = body_at(api.get(api.cutpoints_path(), "tl-read"), 200);
    CHECK(jstr(listed.at("state")) == "ok");
    REQUIRE(listed.at("cutpoints").as_array().size() == 1);
    CHECK(jstr(listed.at("cutpoints").as_array()[0].as_object().at("cut_id")) ==
          cut_id_text);
    CHECK_FALSE(listed.at("truncated").as_bool());
    const auto listed_by_session =
        body_at(api.get(api.cutpoints_path() + "?session=" + root.str(), "tl-read"), 200);
    CHECK(listed_by_session.at("cutpoints").as_array().size() == 1);
    const auto listed_other_session =
        body_at(api.get(api.cutpoints_path() + "?session=" +
                            pg->next_id<SessionId>().str(),
                        "tl-read"),
                200);
    CHECK(listed_other_session.at("cutpoints").as_array().empty());
    require_error(api.get(api.cutpoints_path() + "?limit=0", "tl-read"), 400,
                  "validation_failed");
    require_error(api.get(api.cutpoints_path() + "?limit=129", "tl-read"), 400,
                  "validation_failed");
    require_error(api.get(api.cutpoints_path() + "?after_cut=not-a-ulid", "tl-read"), 400,
                  "validation_failed");
    const auto via_cursor =
        body_at(api.get(api.cutpoints_path() + "?after_cut=" + cut_id_text, "tl-read"), 200);
    CHECK(via_cursor.at("cutpoints").as_array().empty());
    const auto get_path = api.cutpoint_path(*cut_id);
    const auto fetched = body_at(api.get(get_path, "tl-read"), 200);
    CHECK(jstr(fetched.at("cutpoint").as_object().at("cut_id")) == cut_id_text);
    CHECK(jstr(fetched.at("cutpoint").as_object().at("digest")) ==
          jstr(checkpoint.at("digest")));
    CHECK(number(fetched.at("cutpoint").as_object().at("pin_count")) == 1);
    require_error(api.get(api.cutpoint_path(pg->next_id<timeline::TimelineCutId>()),
                          "tl-read"),
                  404, "timeline.cutpoint_not_found");
    require_error(api.get(api.cutpoint_path(*cut_id), "tl-reply"), 403,
                  "insufficient_scope");

    // ── pin increases the count; release is one-way ────────────────────────
    const CommandId pin_command = pg->next_id<CommandId>();
    const auto pinned =
        body_at(api.post(api.cutpoint_pins_path(*cut_id),
                         TimelineApiFixture::pin_body(pin_command, "audit-hold"), "tl-admin"),
                200);
    CHECK(jstr(pinned.at("state")) == "pinned");
    CHECK_FALSE(pinned.at("replayed").as_bool());
    CHECK(number(effect_of(pinned).at("pin_count")) == 2);
    const auto pin_text = jstr(effect_of(pinned).at("pin"));
    const auto pin_id = timeline::TimelinePinId::from_string(pin_text);
    REQUIRE(pin_id.has_value());
    CHECK_FALSE(pin_id->is_nil());
    const auto replayed_pin =
        body_at(api.post(api.cutpoint_pins_path(*cut_id),
                         TimelineApiFixture::pin_body(pin_command, "audit-hold"), "tl-admin"),
                200);
    CHECK(replayed_pin.at("replayed").as_bool());
    CHECK(number(effect_of(replayed_pin).at("pin_count")) == 2);
    require_error(api.post(api.cutpoint_pins_path(*cut_id),
                           TimelineApiFixture::pin_body(pg->next_id<CommandId>(), "x"),
                           "tl-reply"),
                  403, "insufficient_scope");
    require_error(api.post(api.cutpoint_pins_path(pg->next_id<timeline::TimelineCutId>()),
                           TimelineApiFixture::pin_body(pg->next_id<CommandId>()), "tl-admin"),
                  404, "timeline.cutpoint_not_found");

    const auto before_release = body_at(api.get(get_path, "tl-read"), 200);
    CHECK(number(before_release.at("cutpoint").as_object().at("pin_count")) == 2);
    const auto released =
        body_at(api.post(api.cutpoint_release_path(*cut_id, *pin_id),
                         TimelineApiFixture::command_body(pg->next_id<CommandId>()),
                         "tl-admin"),
                200);
    CHECK(jstr(released.at("state")) == "released");
    CHECK(number(effect_of(released).at("pin_count")) == 1);
    // Releasing the same pin again is an explicit conflict, never an idempotent success.
    require_error(api.post(api.cutpoint_release_path(*cut_id, *pin_id),
                           TimelineApiFixture::command_body(pg->next_id<CommandId>()),
                           "tl-admin"),
                  409, "timeline.pin_released");
    require_error(api.post(api.cutpoint_release_path(*cut_id,
                                                     pg->next_id<timeline::TimelinePinId>()),
                           TimelineApiFixture::command_body(pg->next_id<CommandId>()),
                           "tl-admin"),
                  404, "timeline.pin_not_found");
    const auto after_release = body_at(api.get(get_path, "tl-read"), 200);
    CHECK(number(after_release.at("cutpoint").as_object().at("pin_count")) == 1);
    // Release does not delete the cutpoint or its other pins.
    CHECK(jstr(after_release.at("cutpoint").as_object().at("cut_id")) == cut_id_text);

    // ── cutpoints are immutable: no update/delete route exists ─────────────
    require_error(api.call(http::verb::put, get_path,
                           api.cutpoint_body(root, 2, api.canon,
                                             pg->next_id<CommandId>()),
                           "tl-admin"),
                  404, "not_found");
    require_error(api.call(http::verb::delete_, get_path, {}, "tl-admin"), 404,
                  "not_found");
    require_error(api.call(http::verb::post, get_path,
                           TimelineApiFixture::command_body(pg->next_id<CommandId>()),
                           "tl-admin"),
                  404, "not_found");
    // The persisted cutpoint still reports its original prefix after those attempts.
    const auto final_view = body_at(api.get(get_path, "tl-read"), 200);
    CHECK(number(final_view.at("cutpoint").as_object().at("cut_seq")) == 1);
    CHECK(number(final_view.at("cutpoint").as_object().at("schema_version")) == 1);
}

TEST_CASE("F5 timeline HTTP scope gates: read/reply cannot govern, admin can",
          "[integration][api][cell][timeline]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL timeline HTTP e2e skipped");
    TimelineApiFixture api{*pg, true, false};

    const SessionId root = pg->next_id<SessionId>();
    const auto register_body =
        api.register_body(root, api.canon, pg->next_id<CommandId>());

    // Governance writes require admin scope.
    require_error(api.post(api.sessions_path(), register_body, "tl-read"), 403,
                  "insufficient_scope");
    require_error(api.post(api.sessions_path(), register_body, "tl-reply"), 403,
                  "insufficient_scope");
    body_at(api.post(api.sessions_path(), register_body, "tl-admin"), 201);

    // Branch writes require reply scope; read/admin alone are refused.
    const auto advance = TimelineApiFixture::advance_body(1, pg->next_id<CommandId>());
    require_error(api.post(api.session_sub(root, "advance"), advance, "tl-read"), 403,
                  "insufficient_scope");
    require_error(api.post(api.session_sub(root, "advance"), advance, "tl-admin"), 403,
                  "insufficient_scope");
    body_at(api.post(api.session_sub(root, "advance"), advance, "tl-reply"), 200);
    // Read scope cannot write either fork or rollback.
    require_error(api.post(api.session_sub(root, "forks"),
                           TimelineApiFixture::fork_body(0, pg->next_id<SessionId>(),
                                                         std::nullopt, std::nullopt,
                                                         pg->next_id<CommandId>()),
                           "tl-read"),
                  403, "insufficient_scope");
    require_error(api.post(api.session_sub(root, "rollback"),
                           TimelineApiFixture::rollback_body(
                               0, pg->next_id<SessionId>(), std::nullopt,
                               pg->next_id<CommandId>()),
                           "tl-read"),
                  403, "insufficient_scope");
    // Governance writes are also refused to reply tokens.
    require_error(api.post(api.session_sub(root, "discard"),
                           TimelineApiFixture::command_body(pg->next_id<CommandId>()),
                           "tl-reply"),
                  403, "insufficient_scope");
    require_error(api.post(api.cutpoints_path(),
                           api.cutpoint_body(root, 1, api.canon,
                                             pg->next_id<CommandId>()),
                           "tl-reply"),
                  403, "insufficient_scope");
    // Reads require read scope.
    require_error(api.get(api.sessions_path(), "tl-reply"), 403, "insufficient_scope");
    require_error(api.get(api.sessions_path(), "tl-admin"), 403, "insufficient_scope");
    body_at(api.get(api.sessions_path(), "tl-read"), 200);
    body_at(api.get(api.session_sub(root, "chain"), "tl-read"), 200);
    body_at(api.get(api.cutpoints_path(), "tl-read"), 200);
}

TEST_CASE("F5 memory ancestor visibility over the persisted timeline graph",
          "[integration][api][cell][timeline]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL timeline HTTP e2e skipped");
    TimelineApiFixture api{*pg, true, true};

    const SessionId root = pg->next_id<SessionId>();
    const SessionId branch = pg->next_id<SessionId>();
    const SessionId sibling = pg->next_id<SessionId>();
    const MemoryId ancestor_memory = pg->next_id<MemoryId>();
    const MemoryId future_memory = pg->next_id<MemoryId>();
    const MemoryId branch_memory = pg->next_id<MemoryId>();
    const MemoryId sibling_memory = pg->next_id<MemoryId>();
    const MemoryId other_owner_memory = pg->next_id<MemoryId>();

    // Root timeline: prefix [1,1] is shared, [1,2] is only the parent's own future.
    body_at(api.post(api.sessions_path(),
                     api.register_body(root, api.canon, pg->next_id<CommandId>()), "tl-admin"),
            201);
    body_at(api.post(api.session_sub(root, "advance"),
                     TimelineApiFixture::advance_body(1, pg->next_id<CommandId>()), "tl-reply"),
            200);
    // Memory written before the fork point: shared ancestor history.
    body_at(api.post(api.memories_path(),
                     api.put_body(ancestor_memory, pg->next_id<CommandId>(),
                                  "ancestor secret copper", root, 1),
                     "tl-reply"),
            201);
    // Fork at the shared prefix, then the parent advances and writes past the cut.
    body_at(api.post(api.session_sub(root, "forks"),
                     TimelineApiFixture::fork_body(1, branch, std::nullopt, std::nullopt,
                                                   pg->next_id<CommandId>()),
                     "tl-reply"),
            201);
    body_at(api.post(api.session_sub(root, "advance"),
                     TimelineApiFixture::advance_body(2, pg->next_id<CommandId>()), "tl-reply"),
            200);
    body_at(api.post(api.memories_path(),
                     api.put_body(future_memory, pg->next_id<CommandId>(),
                                  "future secret silver", root, 2),
                     "tl-reply"),
            201);
    // Branch-local memory: never visible to the parent or to a sibling. A branch's own
    // sequence numbers continue after its fork offset, so it commits [offset+1, seq].
    body_at(api.post(api.memories_path(),
                     api.put_body(branch_memory, pg->next_id<CommandId>(),
                                  "branch secret bronze", branch, 2),
                     "tl-reply"),
            201);
    body_at(api.post(api.session_sub(branch, "advance"),
                     TimelineApiFixture::advance_body(2, pg->next_id<CommandId>()), "tl-reply"),
            200);
    // Sibling branch from the same fork point (mutually invisible).
    body_at(api.post(api.session_sub(root, "forks"),
                     TimelineApiFixture::fork_body(1, sibling, std::nullopt, std::nullopt,
                                                   pg->next_id<CommandId>()),
                     "tl-reply"),
            201);
    body_at(api.post(api.session_sub(sibling, "advance"),
                     TimelineApiFixture::advance_body(2, pg->next_id<CommandId>()), "tl-reply"),
            200);
    body_at(api.post(api.memories_path(),
                     api.put_body(sibling_memory, pg->next_id<CommandId>(),
                                  "sibling secret gold", sibling, 2),
                     "tl-reply"),
            201);
    // Another owner writes into the same branch session: the owner scope isolates it.
    body_at(api.post(api.memories_path(),
                     api.put_body(other_owner_memory, pg->next_id<CommandId>(),
                                  "other secret lead", branch, 2),
                     "tl-b-reply"),
            201);

    const auto recall_path = [&api](const SessionId& session, std::string extra) {
        return api.memories_path("/recall") + api.scoped_query(session, std::move(extra));
    };

    // Branch with ancestors: sees the shared prefix + its own memory, never the parent's
    // post-fork memory and never the sibling's memory.
    const auto branch_ancestors =
        body_at(api.get(recall_path(branch, "q=secret&include_ancestors=1"), "tl-read"), 200);
    CHECK(jstr(branch_ancestors.at("state")) == "ok");
    CHECK(TimelineApiFixture::hit_contents(branch_ancestors) ==
          (std::vector<std::string>{"ancestor secret copper", "branch secret bronze"}));
    // Without the explicit switch F3 keeps exact-session isolation.
    const auto branch_exact = body_at(api.get(recall_path(branch, "q=secret"), "tl-read"), 200);
    CHECK(TimelineApiFixture::hit_contents(branch_exact) ==
          std::vector<std::string>{"branch secret bronze"});
    // The parent sees its own two memories, not the branch/sibling ones.
    const auto root_ancestors =
        body_at(api.get(recall_path(root, "q=secret&include_ancestors=1"), "tl-read"), 200);
    CHECK(TimelineApiFixture::hit_contents(root_ancestors) ==
          (std::vector<std::string>{"ancestor secret copper", "future secret silver"}));
    // Sibling branch: shared prefix + sibling-local, never the other branch's memory.
    const auto sibling_ancestors = body_at(
        api.get(recall_path(sibling, "q=secret&include_ancestors=1"), "tl-read"), 200);
    CHECK(TimelineApiFixture::hit_contents(sibling_ancestors) ==
          (std::vector<std::string>{"ancestor secret copper", "sibling secret gold"}));
    // Cross-owner isolation: the other principal's branch memory stays invisible.
    const auto branch_exact_b =
        body_at(api.get(recall_path(branch, "q=secret"), "tl-b-read"), 200);
    CHECK(TimelineApiFixture::hit_contents(branch_exact_b) ==
          std::vector<std::string>{"other secret lead"});
    const auto branch_ancestors_b = body_at(
        api.get(recall_path(branch, "q=secret&include_ancestors=1"), "tl-b-read"), 200);
    CHECK(TimelineApiFixture::hit_contents(branch_ancestors_b) ==
          std::vector<std::string>{"other secret lead"});

    // explain is the same source as recall and exposes the resolved visibility segments.
    const auto explained = body_at(
        api.get(api.memories_path("/explain") +
                    api.scoped_query(branch, "q=secret&include_ancestors=1"),
                "tl-read"),
        200);
    CHECK(jstr(explained.at("state")) == "ok");
    CHECK(explained.at("recall").as_object().at("hits") ==
          branch_ancestors.at("hits"));
    CHECK(explained.at("recall").as_object().at("stats") ==
          branch_ancestors.at("stats"));
    REQUIRE(explained.at("visibility").as_array().size() == 2);
    CHECK(jstr(explained.at("visibility").as_array()[0].as_object().at("session")) ==
          root.str());
    CHECK(number(explained.at("visibility").as_array()[0].as_object().at("from_seq")) == 1);
    CHECK(number(explained.at("visibility").as_array()[0].as_object().at("to_seq")) == 1);
    CHECK(jstr(explained.at("visibility").as_array()[1].as_object().at("session")) ==
          branch.str());
    CHECK(number(explained.at("visibility").as_array()[1].as_object().at("from_seq")) == 2);
    CHECK(number(explained.at("visibility").as_array()[1].as_object().at("to_seq")) == 2);
    const auto explained_exact = body_at(
        api.get(api.memories_path("/explain") + api.scoped_query(branch, "q=secret"),
                "tl-read"),
        200);
    REQUIRE(explained_exact.at("visibility").as_array().size() == 1);
    CHECK(jstr(explained_exact.at("visibility").as_array()[0].as_object().at("session")) ==
          branch.str());
    CHECK(explained_exact.at("recall").as_object().at("hits") == branch_exact.at("hits"));

    // Invalid switch values are rejected instead of silently falling back.
    require_error(api.get(recall_path(branch, "q=secret&include_ancestors=yes"), "tl-read"),
                  400, "include_ancestors");
    require_error(api.get(recall_path(branch, "q=secret&include_ancestors=0"), "tl-read"),
                  400, "include_ancestors");
    // A viewer that was never registered in the timeline fails closed.
    require_error(api.get(recall_path(pg->next_id<SessionId>(), "q=secret&include_ancestors=1"),
                          "tl-read"),
                  404, "timeline.session_not_found");
}

TEST_CASE("F5 timeline HTTP retention: expired cutpoints hidden, pins reclaimed",
          "[integration][api][cell][timeline]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL timeline HTTP e2e skipped");
    TimelineApiFixture api{*pg, true, false};

    const SessionId root = pg->next_id<SessionId>();
    body_at(api.post(api.sessions_path(),
                     api.register_body(root, api.canon, pg->next_id<CommandId>()), "tl-admin"),
            201);
    body_at(api.post(api.session_sub(root, "advance"),
                     TimelineApiFixture::advance_body(5, pg->next_id<CommandId>()), "tl-reply"),
            200);

    auto cut_body = [&](std::uint64_t seq, const CommandId& command, std::uint64_t retention) {
        bj::object body = api.cutpoint_body(root, seq, api.canon, command, 1u, "retention");
        body["retention_ms"] = retention;
        return body;
    };
    auto pin_body = [&](const CommandId& command, std::uint64_t retention) {
        bj::object body = TimelineApiFixture::pin_body(command, "extend");
        body["retention_ms"] = retention;
        return body;
    };

    // Invalid retention windows are rejected at the HTTP edge.
    require_error(api.post(api.cutpoints_path(),
                           cut_body(1, pg->next_id<CommandId>(), 99), "tl-admin"),
                  400, "timeline.invalid_retention");
    require_error(api.post(api.cutpoints_path(),
                           cut_body(1, pg->next_id<CommandId>(),
                                    timeline::max_timeline_retention_ms + 1),
                           "tl-admin"),
                  400, "timeline.invalid_retention");

    // A: 200 ms retention. Its creation pin shares the window.
    const auto created_a =
        body_at(api.post(api.cutpoints_path(),
                         cut_body(1, pg->next_id<CommandId>(), 200), "tl-admin"),
                201);
    const auto& effect_a = effect_of(created_a);
    CHECK(jstr(effect_a.at("state")) == "pinned");
    CHECK(number(effect_a.at("retention_ms")) == 200);
    CHECK(number(effect_a.at("expires_at_ms")) ==
          number(effect_a.at("created_at_ms")) + 200);
    const auto cut_a = timeline::TimelineCutId::from_string(jstr(effect_a.at("cut_id")));
    REQUIRE(cut_a.has_value());

    // B: 200 ms retention plus an explicit 400 ms pin keeps it pinned after expiry.
    const auto created_b =
        body_at(api.post(api.cutpoints_path(),
                         cut_body(2, pg->next_id<CommandId>(), 200), "tl-admin"),
                201);
    const auto cut_b = timeline::TimelineCutId::from_string(
        jstr(effect_of(created_b).at("cut_id")));
    REQUIRE(cut_b.has_value());
    require_error(api.post(api.cutpoint_pins_path(*cut_b),
                           pin_body(pg->next_id<CommandId>(), 99), "tl-admin"),
                  400, "timeline.invalid_retention");
    const auto pinned_b =
        body_at(api.post(api.cutpoint_pins_path(*cut_b),
                         pin_body(pg->next_id<CommandId>(), 400), "tl-admin"),
                200);
    CHECK(number(effect_of(pinned_b).at("pin_count")) == 2);
    CHECK(jstr(effect_of(pinned_b).at("state")) == "pinned");

    require_error(api.get(api.cutpoints_path() + "?include_expired=2", "tl-read"), 400,
                  "validation_failed");
    const auto before = body_at(api.get(api.cutpoints_path(), "tl-read"), 200);
    REQUIRE(before.at("cutpoints").as_array().size() == 2);

    std::this_thread::sleep_for(std::chrono::milliseconds(320));

    const auto got_a = body_at(api.get(api.cutpoint_path(*cut_a), "tl-read"), 200);
    CHECK(jstr(got_a.at("cutpoint").as_object().at("state")) == "expired");
    CHECK(number(got_a.at("cutpoint").as_object().at("pin_count")) == 0);
    const auto got_b = body_at(api.get(api.cutpoint_path(*cut_b), "tl-read"), 200);
    CHECK(jstr(got_b.at("cutpoint").as_object().at("state")) == "pinned");
    CHECK(number(got_b.at("cutpoint").as_object().at("pin_count")) == 1);

    // Default listing hides expired A; explicit audit listing returns both with state.
    const auto visible = body_at(api.get(api.cutpoints_path(), "tl-read"), 200);
    REQUIRE(visible.at("cutpoints").as_array().size() == 1);
    CHECK(jstr(visible.at("cutpoints").as_array()[0].as_object().at("cut_id")) ==
          cut_b->str());
    const auto audit = body_at(api.get(api.cutpoints_path() + "?include_expired=1", "tl-read"),
                               200);
    REQUIRE(audit.at("cutpoints").as_array().size() == 2);
    CHECK(jstr(audit.at("cutpoints").as_array()[1].as_object().at("state")) == "expired");

    // Expired cutpoints cannot be revived by a new pin.
    require_error(api.post(api.cutpoint_pins_path(*cut_a),
                           pin_body(pg->next_id<CommandId>(), 500), "tl-admin"),
                  409, "timeline.cutpoint_expired");

    // Reap is admin-only, bounded and idempotent; it releases due pins, not cutpoints.
    require_error(api.post(api.cutpoints_path() + "/reap",
                           bj::object{{"command", pg->next_id<CommandId>().str()}},
                           "tl-reply"),
                  403, "insufficient_scope");
    require_error(api.post(api.cutpoints_path() + "/reap",
                           bj::object{{"command", pg->next_id<CommandId>().str()},
                                      {"limit", 0}},
                           "tl-admin"),
                  400, "validation_failed");
    require_error(api.post(api.cutpoints_path() + "/reap",
                           bj::object{{"command", pg->next_id<CommandId>().str()},
                                      {"limit", 257}},
                           "tl-admin"),
                  400, "validation_failed");
    const CommandId reap_command = pg->next_id<CommandId>();
    const auto reap_body =
        bj::object{{"command", reap_command.str()}, {"limit", 8}};
    const auto reaped =
        body_at(api.post(api.cutpoints_path() + "/reap", reap_body, "tl-admin"), 201);
    CHECK(jstr(reaped.at("state")) == "reaped");
    CHECK_FALSE(reaped.at("replayed").as_bool());
    CHECK(number(effect_of(reaped).at("released_pins")) == 2);
    CHECK(number(effect_of(reaped).at("expired_cutpoints")) == 1);
    const auto replayed =
        body_at(api.post(api.cutpoints_path() + "/reap", reap_body, "tl-admin"), 200);
    CHECK(replayed.at("replayed").as_bool());
    CHECK(number(effect_of(replayed).at("released_pins")) == 2);
    CHECK(number(effect_of(replayed).at("expired_cutpoints")) == 1);
    const auto second_reap =
        body_at(api.post(api.cutpoints_path() + "/reap",
                         bj::object{{"command", pg->next_id<CommandId>().str()}},
                         "tl-admin"),
                201);
    CHECK(number(effect_of(second_reap).at("released_pins")) == 0);
    CHECK(number(effect_of(second_reap).at("expired_cutpoints")) == 1);

    // After B's explicit pin window elapses, B expires too and the final pin is released;
    // both cutpoint rows remain stored.
    std::this_thread::sleep_for(std::chrono::milliseconds(420));
    const auto got_b_expired = body_at(api.get(api.cutpoint_path(*cut_b), "tl-read"), 200);
    CHECK(jstr(got_b_expired.at("cutpoint").as_object().at("state")) == "expired");
    const auto final_reap =
        body_at(api.post(api.cutpoints_path() + "/reap",
                         bj::object{{"command", pg->next_id<CommandId>().str()}},
                         "tl-admin"),
                201);
    CHECK(number(effect_of(final_reap).at("released_pins")) == 1);
    CHECK(number(effect_of(final_reap).at("expired_cutpoints")) == 2);
    world_pg::Args scope_args;
    scope_args.id(api.tenant);
    scope_args.id(api.world);
    CHECK(world_pg::count_rows(pg->conn,
                               "SELECT count(*) FROM oly_cell.lineage_cutpoints "
                               "WHERE tenant_id = $1 AND world_id = $2",
                               scope_args) == 2);
    CHECK(world_pg::count_rows(pg->conn,
                               "SELECT count(*) FROM oly_cell.lineage_cut_pins "
                               "WHERE tenant_id = $1 AND world_id = $2",
                               scope_args) == 3);
    CHECK(world_pg::count_rows(pg->conn,
                               "SELECT count(*) FROM oly_cell.lineage_cut_pins "
                               "WHERE tenant_id = $1 AND world_id = $2 "
                               "AND released_at_ms IS NOT NULL",
                               scope_args) == 3);
}

TEST_CASE("F5 timeline HTTP without a store fails closed (timeline.unavailable)",
          "[integration][api][cell][timeline]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL timeline HTTP e2e skipped");
    TimelineApiFixture api{*pg, false, true};

    const SessionId session = pg->next_id<SessionId>();
    const MemoryId memory = pg->next_id<MemoryId>();
    const auto register_body =
        api.register_body(session, api.canon, pg->next_id<CommandId>());

    // No timeline authority: every timeline endpoint is explicitly unavailable, never an
    // empty/pretend graph.
    require_error(api.get(api.sessions_path(), "tl-read"), 503, "timeline.unavailable");
    require_error(api.get(api.session_sub(session, "chain"), "tl-read"), 503,
                  "timeline.unavailable");
    require_error(api.get(api.cutpoints_path(), "tl-read"), 503, "timeline.unavailable");
    require_error(api.post(api.sessions_path(), register_body, "tl-admin"), 503,
                  "timeline.unavailable");
    require_error(api.post(api.session_sub(session, "advance"),
                           TimelineApiFixture::advance_body(1, pg->next_id<CommandId>()),
                           "tl-reply"),
                  503, "timeline.unavailable");
    require_error(api.post(api.session_sub(session, "discard"),
                           TimelineApiFixture::command_body(pg->next_id<CommandId>()),
                           "tl-admin"),
                  503, "timeline.unavailable");
    require_error(api.post(api.cutpoints_path(),
                           api.cutpoint_body(session, 1, api.canon,
                                             pg->next_id<CommandId>()),
                           "tl-admin"),
                  503, "timeline.unavailable");

    // The F3 memory engine still works, but ancestor recall fails closed rather than
    // silently falling back to exact-session visibility.
    body_at(api.post(api.memories_path(),
                     api.put_body(memory, pg->next_id<CommandId>(), "secret without timeline",
                                  session, 1),
                     "tl-reply"),
            201);
    require_error(api.get(api.memories_path("/recall") +
                              api.scoped_query(session, "q=secret&include_ancestors=1"),
                          "tl-read"),
                  503, "timeline.lineage_unavailable");
    require_error(api.get(api.memories_path("/explain") +
                              api.scoped_query(session, "q=secret&include_ancestors=1"),
                          "tl-read"),
                  503, "timeline.lineage_unavailable");
    // Exact-session recall (the F3 default) is unaffected by the missing timeline store.
    const auto exact = body_at(
        api.get(api.memories_path("/recall") + api.scoped_query(session, "q=secret"),
                "tl-read"),
        200);
    CHECK(TimelineApiFixture::hit_contents(exact) ==
          std::vector<std::string>{"secret without timeline"});
}
