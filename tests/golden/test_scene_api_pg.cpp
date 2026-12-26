// Real HTTP -> CellServiceGateway -> CellService -> PostgreSQL e2e for the F2
// scene / co-presence / presence slice. OLY_PG_DSN must name an explicitly
// provisioned test database; without it every case SKIPs. The shared database
// is never cleared and every case allocates a fresh tenant/world/partition.
#include "support/world_pg_fixture.hpp"

#include <oly/api/server.hpp>
#include <oly/app/cell_service_gateway.hpp>
#include <oly/scene/id.hpp>
#include <oly/scene/scene.hpp>
#include <oly/scene/subscription.hpp>
#include <oly/world/world.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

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

// ── F2+ WS 客户端（与 test_cell_api_pg.cpp 同一回环 Beast 形态）──────────────────
// read() 断言在超时内收到一帧；quiet() 等满一段静默窗口并交回期间到达的帧，用于
// “恰好 N 次 / 零次”断言。quiet() 只探测内核接收缓冲、不取消在途读，连接保持可用；
// 只有 read() 超时（用例已失败）才会取消在途读。
constexpr auto kWsTimeout = std::chrono::seconds(5);
constexpr auto kWsQuiet = std::chrono::milliseconds(300);

struct WsClient {
    net::io_context ioc;
    std::optional<beast::websocket::stream<tcp::socket>> ws;
    bj::object last;
    ~WsClient() { disconnect(); }

    // receive_buffer: 把内核接收缓冲钉小，慢消费者用例才能确定性地让服务端写泵停滞。
    void connect(std::uint16_t port, const std::string& token,
                 std::optional<int> receive_buffer = std::nullopt) {
        tcp::socket socket{ioc};
        if (receive_buffer) {
            socket.open(tcp::v4());
            socket.set_option(net::socket_base::receive_buffer_size(*receive_buffer));
        }
        socket.connect({net::ip::make_address("127.0.0.1"), port});
        ws.emplace(std::move(socket));
        ws->set_option(beast::websocket::stream_base::decorator(
            [&token](http::request<http::empty_body>& request) {
                request.set(http::field::authorization, "Bearer " + token);
            }));
        ws->handshake("127.0.0.1", "/v1/stream");
    }

    void disconnect() {
        if (!ws) return;
        boost::system::error_code ec;
        ws->next_layer().close(ec);
        ws.reset();
    }

    void send(const bj::object& frame) { ws->write(net::buffer(bj::serialize(frame))); }

    static bj::object scene_frame(const char* op, const sc::SceneKey& key) {
        bj::object frame;
        frame["op"] = op;
        frame["tenant"] = key.tenant.str();
        frame["world"] = key.world.str();
        frame["scene"] = key.scene.str();
        return frame;
    }

    void subscribe(const sc::SceneKey& key, std::int64_t since_seq) {
        auto frame = scene_frame("subscribe_scene", key);
        frame["since_seq"] = since_seq;
        send(frame);
    }

    void unsubscribe(const sc::SceneKey& key) { send(scene_frame("unsubscribe_scene", key)); }

    void ping() {
        bj::object frame;
        frame["op"] = "ping";
        send(frame);
    }

    bool read_frame(std::chrono::milliseconds timeout) {
        std::optional<std::string> frame;
        auto buffer = std::make_shared<beast::flat_buffer>();
        net::steady_timer timer{ioc};
        timer.expires_after(timeout);
        ws->async_read(*buffer, [&](boost::system::error_code ec, std::size_t) {
            if (!ec) frame = beast::buffers_to_string(buffer->data());
            timer.cancel();
        });
        timer.async_wait([&](boost::system::error_code ec) {
            if (!ec) {
                boost::system::error_code ignored;
                ws->next_layer().cancel(ignored);
            }
        });
        ioc.run();
        ioc.restart();
        if (!frame) return false;
        INFO("WS frame: " << *frame);
        last = bj::parse(*frame).as_object();
        return true;
    }

    bj::object read() {
        REQUIRE(read_frame(kWsTimeout));
        return last;
    }

    std::size_t pending_bytes() const {
        boost::system::error_code ec;
        const auto available = ws->next_layer().available(ec);
        return ec ? 0 : available;
    }

    // 静默窗口内到达的帧照常读出并返回；窗口内一帧未到才算静默。
    std::vector<bj::object> quiet(std::chrono::milliseconds window) {
        std::vector<bj::object> frames;
        const auto deadline = std::chrono::steady_clock::now() + window;
        for (;;) {
            if (pending_bytes() > 0) {
                frames.push_back(read());
                continue;
            }
            if (std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return frames;
    }
};

std::string scene_stream(const sc::SceneKey& key) {
    return "scene:" + key.tenant.str() + ":" + key.world.str() + ":" + key.scene.str();
}

std::int64_t scene_message_count(const std::vector<bj::object>& frames) {
    std::int64_t count = 0;
    for (const auto& frame : frames) {
        if (jstr(frame.at("op")) == "scene.message") ++count;
    }
    return count;
}

void require_scene_message(const bj::object& frame, const std::string& stream,
                           std::int64_t seq, const std::string& sender,
                           const std::string& body_hex) {
    CHECK(jstr(frame.at("op")) == "scene.message");
    CHECK(jstr(frame.at("stream")) == stream);
    CHECK(number(frame.at("seq")) == seq);
    CHECK(jstr(frame.at("sender")) == sender);
    CHECK(jstr(frame.at("body_hex")) == body_hex);
    CHECK(jstr(frame.at("id")).size() == 26);
    CHECK(number(frame.at("created_at_ms")) > 0);
}

void require_scene_sync(const bj::object& frame, const std::string& stream,
                        std::int64_t from_seq, std::int64_t to_seq) {
    CHECK(jstr(frame.at("op")) == "sync");
    CHECK(jstr(frame.at("stream")) == stream);
    CHECK(number(frame.at("from_seq")) == from_seq);
    CHECK(number(frame.at("to_seq")) == to_seq);
}

void require_scene_error(const bj::object& frame, const std::optional<std::string>& stream,
                         const std::string& code) {
    INFO("WS frame: " << bj::serialize(frame));
    CHECK(jstr(frame.at("op")) == "error");
    CHECK(jstr(frame.at("code")) == code);
    if (stream) {
        CHECK(frame.contains("stream"));
        if (frame.contains("stream")) CHECK(jstr(frame.at("stream")) == *stream);
    }
}

// 先建世界 + 场景，并让 owner 进入（发言需要有效在场租约）。
struct SceneWsRig {
    explicit SceneWsRig(SceneApiFixture& api, PgFixture& pg, std::string title = "WS Hall")
        : fixture(api), database(pg) {
        body_at(fixture.post("/v1/cell/worlds", fixture.create_world_body(database.next_id<CommandId>())), 201);
        scene = database.next_id<sc::SceneId>();
        key = sc::SceneKey{fixture.tenant, fixture.world_id, scene};
        stream = scene_stream(key);
        messages_path = fixture.scene_path(scene, "/messages");
        body_at(fixture.post(fixture.world_path("/scenes"),
                             fixture.scene_create_body(scene, std::move(title), 16,
                                                       database.next_id<CommandId>())),
                201);
        body_at(fixture.post(fixture.scene_path(scene, "/enter"),
                             fixture.enter_body(database.next_id<CommandId>(), 300000),
                             "scene-owner-reply"),
                200);
    }

    // owner 以 reply scope 发一条场景消息，返回响应体。
    bj::object post(std::string_view text, const std::string& token = "scene-owner-reply",
                    const std::optional<CommandId>& command = std::nullopt) const {
        return body_at(fixture.post(messages_path,
                                    fixture.message_body(command ? *command : database.next_id<CommandId>(),
                                                          text),
                                    token),
                       200);
    }

    SceneApiFixture& fixture;
    PgFixture& database;
    sc::SceneId scene;
    sc::SceneKey key;
    std::string stream;
    std::string messages_path;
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
    CHECK_FALSE(participants_body.at("truncated").as_bool());
    const auto participants_page =
        body_at(api.get(api.scene_path(scene_a, "/participants?limit=1")), 200);
    REQUIRE(participants_page.at("participants").as_array().size() == 1);
    CHECK_FALSE(participants_page.at("truncated").as_bool());
    const auto participants_after_owner = body_at(
        api.get(api.scene_path(scene_a, "/participants?after_principal=") +
                api.owner.str()),
        200);
    CHECK(participants_after_owner.at("participants").as_array().empty());
    CHECK_FALSE(participants_after_owner.at("truncated").as_bool());
    require_error_contains(
        api.get(api.scene_path(scene_a, "/participants?limit=0")), 400,
        {"validation_failed"});
    require_error_contains(
        api.get(api.scene_path(scene_a, "/participants?limit=1025")), 400,
        {"validation_failed"});
    require_error_contains(
        api.get(api.scene_path(scene_a, "/participants?after_principal=bad")), 400,
        {"validation_failed"});
    require_error_contains(
        api.get(api.scene_path(
            scene_a, "/participants?after_principal=00000000000000000000000000")),
        400, {"validation_failed"});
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
    CHECK_FALSE(presence_body.at("truncated").as_bool());
    const auto presence_page =
        body_at(api.get(api.scene_path(scene_a, "/presence?limit=1")), 200);
    REQUIRE(presence_page.at("presence").as_array().size() == 1);
    CHECK_FALSE(presence_page.at("truncated").as_bool());
    const auto presence_after_owner = body_at(
        api.get(api.scene_path(scene_a, "/presence?after_principal=") + api.owner.str()),
        200);
    CHECK(presence_after_owner.at("presence").as_array().empty());
    require_error_contains(
        api.get(api.scene_path(scene_a, "/presence?limit=0")), 400,
        {"validation_failed"});
    require_error_contains(
        api.get(api.scene_path(scene_a, "/presence?limit=1025")), 400,
        {"validation_failed"});
    require_error_contains(
        api.get(api.scene_path(scene_a, "/presence?after_principal=bad")), 400,
        {"validation_failed"});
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
    CHECK_FALSE(visitors_body.at("truncated").as_bool());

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
    {
        const auto active_visitors =
            body_at(api.get(api.scene_path(scene_a, "/visitors?state=active")), 200);
        REQUIRE(active_visitors.at("visitors").as_array().size() == 1);
        CHECK(jstr(active_visitors.at("visitors").as_array()[0].as_object().at("grant")) ==
              view_grant_id);
        const auto expired_visitors =
            body_at(api.get(api.scene_path(scene_a, "/visitors?state=expired")), 200);
        REQUIRE(expired_visitors.at("visitors").as_array().size() == 1);
        CHECK(jstr(expired_visitors.at("visitors").as_array()[0].as_object().at("grant")) ==
              guest_grant_id);
        const auto by_principal = body_at(
            api.get(api.scene_path(scene_a, "/visitors?principal=") + api.guest.str()), 200);
        REQUIRE(by_principal.at("visitors").as_array().size() == 1);
        CHECK(jstr(by_principal.at("visitors").as_array()[0].as_object().at("grant")) ==
              guest_grant_id);
        CHECK_FALSE(by_principal.at("truncated").as_bool());
        const auto first_page =
            body_at(api.get(api.scene_path(scene_a, "/visitors?limit=1")), 200);
        REQUIRE(first_page.at("visitors").as_array().size() == 1);
        CHECK(first_page.at("truncated").as_bool());
        const auto first_grant =
            jstr(first_page.at("visitors").as_array()[0].as_object().at("grant"));
        const auto second_page = body_at(
            api.get(api.scene_path(scene_a, "/visitors?limit=1&after_grant=") + first_grant),
            200);
        REQUIRE(second_page.at("visitors").as_array().size() == 1);
        CHECK_FALSE(second_page.at("truncated").as_bool());
        require_error_contains(
            api.get(api.scene_path(scene_a, "/visitors?limit=0")), 400,
            {"validation_failed"});
        require_error_contains(
            api.get(api.scene_path(scene_a, "/visitors?limit=1025")), 400,
            {"validation_failed"});
        require_error_contains(
            api.get(api.scene_path(scene_a, "/visitors?after_grant=bad")), 400,
            {"validation_failed"});
        require_error_contains(
            api.get(api.scene_path(scene_a, "/visitors?state=paused")), 400,
            {"validation_failed"});
        require_error_contains(
            api.get(api.scene_path(scene_a, "/visitors?principal=bad")), 400,
            {"validation_failed"});
    }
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
    {
        const auto revoked_only =
            body_at(api.get(api.scene_path(scene_a, "/visitors?state=revoked")), 200);
        REQUIRE(revoked_only.at("visitors").as_array().size() == 1);
        const auto& object = revoked_only.at("visitors").as_array()[0].as_object();
        CHECK(jstr(object.at("grant")) == view_grant_id);
        CHECK(number(object.at("revoked_at_ms")) > 0);
        const auto all_after =
            body_at(api.get(api.scene_path(scene_a, "/visitors")), 200);
        CHECK(all_after.at("visitors").as_array().size() == 2);
    }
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

// ── F2+ 场景消息实时订阅（WS 扇出）────────────────────────────────────────────

TEST_CASE("Scene PG WS subscribes catches up then delivers live messages in order",
          "[integration][api][cell][scene][ws]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene WS e2e skipped");
    SceneApiFixture api{*pg};
    SceneWsRig rig{api, *pg, "Live Hall"};

    // Messages that already exist are caught up in seq order with the REST page fields.
    std::vector<std::string> sent_ids;
    for (const std::string_view text : {"one", "two"}) {
        const auto recorded = rig.post(text);
        sent_ids.push_back(jstr(recorded.at("message").as_object().at("id")));
    }
    WsClient subscriber;   // Destroyed before the owning server stops, including on REQUIRE failure.
    subscriber.connect(api.port, "scene-owner-read");
    subscriber.subscribe(rig.key, 0);
    const auto rest_page = body_at(
        api.get(rig.messages_path + "?after=0&limit=256&max_bytes=262144"), 200);
    REQUIRE(rest_page.at("messages").as_array().size() == 2);
    for (std::size_t index = 0; index < 2; ++index) {
        const auto frame = subscriber.read();
        CHECK(jstr(frame.at("op")) == "scene.message");
        CHECK(jstr(frame.at("stream")) == rig.stream);
        const auto& rest_message = rest_page.at("messages").as_array()[index].as_object();
        for (const char* field : {"id", "seq", "sender", "body_hex", "created_at_ms"}) {
            INFO("field: " << field);
            CHECK(frame.at(field) == rest_message.at(field));
        }
        CHECK(jstr(frame.at("id")) == sent_ids[index]);
        CHECK(number(frame.at("seq")) == static_cast<std::int64_t>(index + 1));
    }
    require_scene_sync(subscriber.read(), rig.stream, 1, 2);
    CHECK(subscriber.quiet(kWsQuiet).empty());

    // A message posted through REST reaches the subscriber next, exactly once.
    const CommandId live_command = pg->next_id<CommandId>();
    const auto live = rig.post("live", "scene-owner-reply", live_command);
    require_scene_message(subscriber.read(), rig.stream, 3, api.owner.str(), text_hex("live"));
    CHECK(subscriber.last.at("id") == live.at("message").as_object().at("id"));
    CHECK(subscriber.quiet(kWsQuiet).empty());
    // An idempotent replay notifies too; the cursor deduplicates it, so no second frame.
    const auto replayed = rig.post("live", "scene-owner-reply", live_command);
    CHECK(replayed.at("replayed").as_bool() == true);
    CHECK(subscriber.quiet(kWsQuiet).empty());

    // Resume from the last received seq: only newer messages are replayed, then sync.
    WsClient resumed;
    resumed.connect(api.port, "scene-owner-read");
    resumed.subscribe(rig.key, 2);
    require_scene_message(resumed.read(), rig.stream, 3, api.owner.str(), text_hex("live"));
    require_scene_sync(resumed.read(), rig.stream, 3, 3);
    CHECK(resumed.quiet(kWsQuiet).empty());

    // A cursor at the head yields sync only (from_seq may exceed to_seq: nothing replayed).
    WsClient at_head;
    at_head.connect(api.port, "scene-owner-read");
    at_head.subscribe(rig.key, 3);
    require_scene_sync(at_head.read(), rig.stream, 4, 3);
    CHECK(at_head.quiet(kWsQuiet).empty());

    // Fan-out: every subscriber receives the next message exactly once.
    rig.post("four");
    for (WsClient* client : {&subscriber, &resumed, &at_head}) {
        require_scene_message(client->read(), rig.stream, 4, api.owner.str(), text_hex("four"));
        CHECK(client->quiet(kWsQuiet).empty());
    }

    // A visitor holding the view bit reads the same log through its own authorized cursor.
    body_at(api.post(api.scene_path(rig.scene, "/visitors"),
                     api.visitor_grant_body(api.visitor, 1, pg->next_id<CommandId>())),
            200);
    WsClient visitor;
    visitor.connect(api.port, "scene-visitor-read");
    visitor.subscribe(rig.key, 0);
    for (std::int64_t seq = 1; seq <= 4; ++seq) {
        const auto frame = visitor.read();
        CHECK(jstr(frame.at("op")) == "scene.message");
        CHECK(jstr(frame.at("stream")) == rig.stream);
        CHECK(number(frame.at("seq")) == seq);
    }
    require_scene_sync(visitor.read(), rig.stream, 1, 4);
    rig.post("five");
    require_scene_message(visitor.read(), rig.stream, 5, api.owner.str(), text_hex("five"));
    CHECK(visitor.quiet(kWsQuiet).empty());
}

TEST_CASE("Scene PG WS rechecks scene read access on every delivery",
          "[integration][api][cell][scene][ws]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene WS e2e skipped");
    SceneApiFixture api{*pg};
    SceneWsRig rig{api, *pg, "Guarded Hall"};
    rig.post("before");

    // Request conventions follow subscribe_cell: credential scope, key and cursor first.
    {
        WsClient scoped;   // reply scope only: the read face needs the read scope
        scoped.connect(api.port, "scene-owner-reply");
        scoped.subscribe(rig.key, 0);
        require_scene_error(scoped.read(), std::nullopt, "insufficient_scope");
    }
    {
        WsClient anonymous;
        anonymous.connect(api.port, "not-a-registered-token");
        anonymous.subscribe(rig.key, 0);
        require_scene_error(anonymous.read(), std::nullopt, "insufficient_scope");
    }
    {
        WsClient bad;
        bad.connect(api.port, "scene-owner-read");
        auto nil_scene = WsClient::scene_frame("subscribe_scene", rig.key);
        nil_scene["scene"] = sc::SceneId{}.str();
        bad.send(nil_scene);
        require_scene_error(bad.read(), std::nullopt, "bad_stream");

        auto text_cursor = WsClient::scene_frame("subscribe_scene", rig.key);
        text_cursor["since_seq"] = "3";
        bad.send(text_cursor);
        require_scene_error(bad.read(), rig.stream, "bad_cursor");

        bad.subscribe(rig.key, -1);
        require_scene_error(bad.read(), rig.stream, "bad_cursor");

        auto beyond = WsClient::scene_frame("subscribe_scene", rig.key);
        beyond["since_seq"] = std::uint64_t{1} << 63;
        bad.send(beyond);
        require_scene_error(bad.read(), rig.stream, "bad_cursor");

        const auto other_tenant = pg->next_id<cell::TenantId>();
        auto wrong_tenant = WsClient::scene_frame("subscribe_scene", rig.key);
        wrong_tenant["tenant"] = other_tenant.str();
        bad.send(wrong_tenant);
        require_scene_error(bad.read(),
                            scene_stream(sc::SceneKey{other_tenant, rig.key.world, rig.key.scene}),
                            "cell_unavailable");

        const auto missing_scene = pg->next_id<sc::SceneId>();
        const sc::SceneKey missing_key{api.tenant, api.world_id, missing_scene};
        bad.subscribe(missing_key, 0);
        require_scene_error(bad.read(), scene_stream(missing_key), "scene.not_found");

        const auto missing_world =
            w::WorldId::from_bytes(pg->next_id<CommandId>().bytes());
        const sc::SceneKey orphan_key{api.tenant, missing_world, rig.key.scene};
        bad.subscribe(orphan_key, 0);
        require_scene_error(bad.read(), scene_stream(orphan_key), "world.not_found");
    }
    // No world permission and no visitor capability: refused exactly like the REST page.
    {
        WsClient outsider;
        outsider.connect(api.port, "scene-outsider-read");
        outsider.subscribe(rig.key, 0);
        require_scene_error(outsider.read(), rig.stream, "scene.permission_denied");
        CHECK(outsider.quiet(kWsQuiet).empty());   // terminal: no catch-up and no sync
    }

    // A revoked visitor capability ends the subscription without waiting for a message.
    const auto granted = body_at(
        api.post(api.scene_path(rig.scene, "/visitors"),
                 api.visitor_grant_body(api.visitor, 1, pg->next_id<CommandId>())),
        200);
    const auto grant_id = effect_string(effect_at(granted, "scene_visitor_granted"),
                                        {"grant", "grant_id", "scene_grant"});
    WsClient visitor;
    visitor.connect(api.port, "scene-visitor-read");
    visitor.subscribe(rig.key, 0);
    require_scene_message(visitor.read(), rig.stream, 1, api.owner.str(), text_hex("before"));
    require_scene_sync(visitor.read(), rig.stream, 1, 1);
    rig.post("visible");
    require_scene_message(visitor.read(), rig.stream, 2, api.owner.str(), text_hex("visible"));
    CHECK(visitor.quiet(kWsQuiet).empty());
    body_at(api.post(api.scene_path(rig.scene, "/visitors/" + grant_id + "/revoke"),
                     api.command_body(pg->next_id<CommandId>())),
            200);
    require_scene_error(visitor.read(), rig.stream, "scene.permission_denied");
    rig.post("hidden");
    CHECK(visitor.quiet(kWsQuiet).empty());

    // World-level access rides the same rule: a revoked world grant ends the subscription.
    const auto enterer_command = pg->next_id<CommandId>();
    body_at(api.post(api.world_path("/roles"),
                     {{"role", "enterer"},
                      {"permissions", static_cast<std::int64_t>(w::perm_enter_scene)},
                      {"command", enterer_command.str()}}),
            200);
    const auto member_command = pg->next_id<CommandId>();
    const auto member_grant = body_at(
        api.post(api.world_path("/grants"),
                 {{"principal", api.guest.str()},
                  {"role", "enterer"},
                  {"extra_permissions", std::int64_t{0}},
                  {"command", member_command.str()}}),
        200);
    const auto member_grant_id =
        effect_string(effect_at(member_grant, "grant_issued"), {"grant", "grant_id"});
    WsClient member;
    member.connect(api.port, "scene-guest-read");
    member.subscribe(rig.key, 0);
    for (std::int64_t seq = 1; seq <= 3; ++seq) {
        const auto frame = member.read();
        CHECK(jstr(frame.at("op")) == "scene.message");
        CHECK(number(frame.at("seq")) == seq);
    }
    require_scene_sync(member.read(), rig.stream, 1, 3);
    rig.post("member-visible");
    require_scene_message(member.read(), rig.stream, 4, api.owner.str(),
                          text_hex("member-visible"));
    CHECK(member.quiet(kWsQuiet).empty());
    body_at(api.post(api.world_path("/grants/" + member_grant_id + "/revoke"),
                     api.command_body(pg->next_id<CommandId>())),
            200);
    require_scene_error(member.read(), rig.stream, "scene.permission_denied");
    rig.post("member-hidden");
    CHECK(member.quiet(kWsQuiet).empty());

    // Time-based expiry has no notification: the next delivery re-authorizes and ends the
    // subscription instead of leaking the new message.
    body_at(api.post(api.scene_path(rig.scene, "/visitors"),
                     api.visitor_grant_body(api.outsider, 3, pg->next_id<CommandId>(),
                                            world_pg::wall_now(pg->conn) + 400)),
            200);
    WsClient expiring;
    expiring.connect(api.port, "scene-outsider-read");
    expiring.subscribe(rig.key, 0);
    for (std::int64_t seq = 1; seq <= 5; ++seq) {
        const auto frame = expiring.read();
        CHECK(jstr(frame.at("op")) == "scene.message");
        CHECK(number(frame.at("seq")) == seq);
    }
    require_scene_sync(expiring.read(), rig.stream, 1, 5);
    CHECK(expiring.quiet(kWsQuiet).empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    rig.post("after-expiry");
    require_scene_error(expiring.read(), rig.stream, "scene.permission_denied");
    CHECK(expiring.quiet(kWsQuiet).empty());
}

TEST_CASE("Scene PG WS fan-out is per scene bounded per connection and replaced on resubscribe",
          "[integration][api][cell][scene][ws]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene WS e2e skipped");
    SceneApiFixture api{*pg};
    SceneWsRig rig{api, *pg, "Fan Hall"};
    const auto other = pg->next_id<sc::SceneId>();
    body_at(api.post(api.world_path("/scenes"),
                     api.scene_create_body(other, "Other Hall", 4, pg->next_id<CommandId>())),
            201);
    const sc::SceneKey other_key{api.tenant, api.world_id, other};
    const auto other_stream = scene_stream(other_key);
    body_at(api.post(api.scene_path(other, "/enter"),
                     api.enter_body(pg->next_id<CommandId>(), 300000), "scene-owner-reply"),
            200);

    // Two subscribers of one scene; the second also follows a second scene on the same link.
    WsClient one;
    one.connect(api.port, "scene-owner-read");
    one.subscribe(rig.key, 0);
    require_scene_sync(one.read(), rig.stream, 1, 0);
    WsClient two;
    two.connect(api.port, "scene-owner-read");
    two.subscribe(rig.key, 0);
    two.subscribe(other_key, 0);
    const auto first = two.read();
    const auto second = two.read();
    const auto first_stream = jstr(first.at("stream"));
    const auto second_stream = jstr(second.at("stream"));
    CHECK(((first_stream == rig.stream && second_stream == other_stream) ||
           (first_stream == other_stream && second_stream == rig.stream)));
    for (const auto* frame : {&first, &second}) {
        CHECK(jstr(frame->at("op")) == "sync");
        CHECK(number(frame->at("from_seq")) == 1);
        CHECK(number(frame->at("to_seq")) == 0);
    }

    rig.post("to-rig");
    require_scene_message(one.read(), rig.stream, 1, api.owner.str(), text_hex("to-rig"));
    require_scene_message(two.read(), rig.stream, 1, api.owner.str(), text_hex("to-rig"));
    CHECK(scene_message_count(one.quiet(kWsQuiet)) == 0);
    CHECK(scene_message_count(two.quiet(kWsQuiet)) == 0);
    body_at(api.post(api.scene_path(other, "/messages"),
                     api.message_body(pg->next_id<CommandId>(), "to-other"), "scene-owner-reply"),
            200);
    require_scene_message(two.read(), other_stream, 1, api.owner.str(), text_hex("to-other"));
    CHECK(scene_message_count(two.quiet(kWsQuiet)) == 0);
    CHECK(scene_message_count(one.quiet(kWsQuiet)) == 0);   // per scene: `one` never sees it

    // Re-subscribing a scene on a connection replaces its previous subscription.
    one.subscribe(rig.key, 1);
    require_scene_sync(one.read(), rig.stream, 2, 1);
    rig.post("once");
    require_scene_message(one.read(), rig.stream, 2, api.owner.str(), text_hex("once"));
    CHECK(scene_message_count(one.quiet(kWsQuiet)) == 0);   // exactly one copy, not two

    // Per-connection bound: at most max_scene_subscriptions_per_connection scenes, then refused.
    std::vector<sc::SceneKey> many;
    for (std::size_t index = 0; index <= sc::max_scene_subscriptions_per_connection; ++index) {
        const auto id = pg->next_id<sc::SceneId>();
        body_at(api.post(api.world_path("/scenes"),
                         api.scene_create_body(id, "Crowded " + std::to_string(index), 1,
                                               pg->next_id<CommandId>())),
                201);
        many.push_back(sc::SceneKey{api.tenant, api.world_id, id});
    }
    const auto refused_key = many.back();
    WsClient crowded;
    crowded.connect(api.port, "scene-owner-read");
    for (std::size_t index = 0; index < sc::max_scene_subscriptions_per_connection; ++index) {
        crowded.subscribe(many[index], 0);
    }
    crowded.subscribe(refused_key, 0);
    std::size_t syncs = 0;
    bool refused = false;
    while (!refused) {
        const auto frame = crowded.read();
        if (jstr(frame.at("op")) == "sync") {
            CHECK(number(frame.at("from_seq")) == 1);
            CHECK(number(frame.at("to_seq")) == 0);
            ++syncs;
        } else {
            require_scene_error(frame, scene_stream(refused_key), "scene.subscription_limit");
            refused = true;
        }
    }
    while (syncs < sc::max_scene_subscriptions_per_connection) {
        const auto frame = crowded.read();
        CHECK(jstr(frame.at("op")) == "sync");
        ++syncs;
    }
    CHECK(scene_message_count(crowded.quiet(kWsQuiet)) == 0);
}

TEST_CASE("Scene PG WS lagging subscriber receives resync and resumes from its last seq",
          "[integration][api][cell][scene][ws]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene WS e2e skipped");
    SceneApiFixture api{*pg};
    SceneWsRig rig{api, *pg, "Slow Hall"};
    // Maximal messages: one REST page is sixteen of them, each a 32 KiB hex frame.
    const std::string big(sc::max_scene_message_body_bytes, 'x');
    constexpr std::int64_t posted = 96;
    WsClient slow;   // Small kernel receive buffer and it never reads while the log grows.
    slow.connect(api.port, "scene-owner-read", 8192);
    slow.subscribe(rig.key, 0);
    require_scene_sync(slow.read(), rig.stream, 1, 0);
    for (std::int64_t index = 0; index < posted; ++index) rig.post(big);
    // Stay unread past the stall budget so the server deterministically observes a
    // slow consumer before we start draining the socket; otherwise the posts finish
    // inside the budget and the client is no longer slow when it begins reading.
    std::this_thread::sleep_for(std::chrono::milliseconds(800));

    // The stalled writer is reported as a terminal resync after the frames already queued.
    std::int64_t last_seq = 0;
    bool resynced = false;
    for (std::size_t guard = 0; guard < static_cast<std::size_t>(posted) + 8; ++guard) {
        const auto frame = slow.read();
        const auto op = jstr(frame.at("op"));
        if (op == "resync") {
            CHECK(jstr(frame.at("stream")) == rig.stream);
            CHECK(jstr(frame.at("reason")) == "slow_consumer");
            CHECK(number(frame.at("to_seq")) == last_seq);
            resynced = true;
            break;
        }
        REQUIRE(op == "scene.message");
        CHECK(number(frame.at("seq")) == last_seq + 1);
        CHECK(jstr(frame.at("body_hex")).size() == 2 * sc::max_scene_message_body_bytes);
        last_seq = number(frame.at("seq"));
    }
    REQUIRE(resynced);
    CHECK(last_seq >= 1);
    CHECK(last_seq < posted);

    // Terminal: the released subscription delivers nothing although the log keeps growing.
    rig.post(big);
    slow.ping();
    for (bj::object frame = slow.read(); jstr(frame.at("op")) != "pong"; frame = slow.read()) {
        FAIL("frame after terminal resync: " << bj::serialize(frame));
    }

    // Re-subscribe with the last received seq: the remainder arrives in order, then sync.
    slow.subscribe(rig.key, last_seq);
    for (std::int64_t seq = last_seq + 1; seq <= posted + 1; ++seq) {
        const auto frame = slow.read();
        CHECK(jstr(frame.at("op")) == "scene.message");
        CHECK(number(frame.at("seq")) == seq);
    }
    require_scene_sync(slow.read(), rig.stream, last_seq + 1, posted + 1);
    CHECK(scene_message_count(slow.quiet(kWsQuiet)) == 0);
    const auto rest_page = body_at(
        api.get(rig.messages_path + "?after=0&limit=1&max_bytes=65536"), 200);
    CHECK(number(rest_page.at("upper_seq")) >= 1);
}

TEST_CASE("Scene PG WS unsubscribe and connection close release scene subscriptions",
          "[integration][api][cell][scene][ws]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene WS e2e skipped");
    SceneApiFixture api{*pg};
    SceneWsRig rig{api, *pg, "Release Hall"};
    WsClient client;
    client.connect(api.port, "scene-owner-read");
    client.subscribe(rig.key, 0);
    require_scene_sync(client.read(), rig.stream, 1, 0);

    // unsubscribe_scene releases the subscription; the connection itself stays usable.
    client.unsubscribe(rig.key);
    client.ping();
    CHECK(jstr(client.read().at("op")) == "pong");
    rig.post("after-unsubscribe");
    client.ping();
    CHECK(jstr(client.read().at("op")) == "pong");
    CHECK(scene_message_count(client.quiet(kWsQuiet)) == 0);

    // Connection close releases it too: nothing is queued for the dead socket, and a fresh
    // subscription sees every message exactly once.
    client.disconnect();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    rig.post("after-close");
    WsClient fresh;
    fresh.connect(api.port, "scene-owner-read");
    fresh.subscribe(rig.key, 0);
    require_scene_message(fresh.read(), rig.stream, 1, api.owner.str(),
                          text_hex("after-unsubscribe"));
    require_scene_message(fresh.read(), rig.stream, 2, api.owner.str(), text_hex("after-close"));
    require_scene_sync(fresh.read(), rig.stream, 1, 2);
    CHECK(scene_message_count(fresh.quiet(kWsQuiet)) == 0);
}

TEST_CASE("Scene PG WS subscription does not depend on the subscriber's presence lease",
          "[integration][api][cell][scene][ws]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene WS e2e skipped");
    SceneApiFixture api{*pg};
    body_at(api.post("/v1/cell/worlds", api.create_world_body(pg->next_id<CommandId>())), 201);
    const auto scene = pg->next_id<sc::SceneId>();
    body_at(api.post(api.world_path("/scenes"),
                     api.scene_create_body(scene, "Lease Hall", 4, pg->next_id<CommandId>())),
            201);
    const sc::SceneKey key{api.tenant, api.world_id, scene};
    const auto stream = scene_stream(key);
    const auto messages_path = api.scene_path(scene, "/messages");
    body_at(api.post(api.scene_path(scene, "/enter"),
                     api.enter_body(pg->next_id<CommandId>(), 150), "scene-owner-reply"),
            200);
    body_at(api.post(messages_path, api.message_body(pg->next_id<CommandId>(), "one"),
                     "scene-owner-reply"),
            200);
    WsClient subscriber;
    subscriber.connect(api.port, "scene-owner-read");
    subscriber.subscribe(key, 0);
    require_scene_message(subscriber.read(), stream, 1, api.owner.str(), text_hex("one"));
    require_scene_sync(subscriber.read(), stream, 1, 1);

    // The lease expires; read access (REST parity) never depended on it. The owner re-enters
    // to speak again and the same subscription keeps delivering.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto expired = body_at(api.get(api.scene_path(scene, "/presence")), 200);
    CHECK(expired.at("presence").as_array().empty());
    body_at(api.post(api.scene_path(scene, "/enter"),
                     api.enter_body(pg->next_id<CommandId>(), 300000), "scene-owner-reply"),
            200);
    body_at(api.post(messages_path, api.message_body(pg->next_id<CommandId>(), "two"),
                     "scene-owner-reply"),
            200);
    require_scene_message(subscriber.read(), stream, 2, api.owner.str(), text_hex("two"));
    CHECK(subscriber.quiet(kWsQuiet).empty());
}


TEST_CASE("Scene PG HTTP message governance hides filters and expires by retention",
          "[integration][api][cell][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene HTTP e2e skipped");
    SceneApiFixture api{*pg};
    SceneWsRig rig{api, *pg, "Governance Hall"};
    rig.post("m1");
    rig.post("m2");
    rig.post("m3");

    const auto moderator = pg->next_id<PrincipalId>();
    api.server->auth().register_service_token("scene-mod-admin", moderator, api::kScopeAdmin);
    api.server->auth().register_service_token("scene-mod-read", moderator, api::kScopeRead);
    api.server->auth().register_service_token("scene-visitor-admin", api.visitor,
                                              api::kScopeAdmin);
    body_at(api.post(api.world_path("/roles"),
                     bj::object{{"role", "moderator"},
                                {"permissions", static_cast<std::int64_t>(
                                                    w::perm_read_world |
                                                    w::perm_moderate_scenes)},
                                {"max_delegation_depth", std::int64_t{0}},
                                {"command", pg->next_id<CommandId>().str()}}),
            200);
    body_at(api.post(api.world_path("/grants"),
                     bj::object{{"principal", moderator.str()},
                                {"role", "moderator"},
                                {"extra_permissions", std::int64_t{0}},
                                {"command", pg->next_id<CommandId>().str()}}),
            200);
    body_at(api.post(api.scene_path(rig.scene, "/visitors"),
                     api.visitor_grant_body(api.visitor, 1, pg->next_id<CommandId>())),
            200);

    const std::string moderation_path = api.scene_path(rig.scene, "/messages/2/moderation");
    const std::string retention_path = api.scene_path(rig.scene, "/retention");
    const std::string governance_path = api.scene_path(rig.scene, "/governance");

    // Scope, permission and input gates.
    require_scope_rejected(api.post(
        moderation_path,
        bj::object{{"command", pg->next_id<CommandId>().str()}, {"action", "hide"}},
        "scene-owner-read"));
    require_scope_rejected(api.post(
        retention_path,
        bj::object{{"command", pg->next_id<CommandId>().str()}, {"retention_ms", 100}},
        "scene-owner-read"));
    require_permission_denied(api.post(
        moderation_path,
        bj::object{{"command", pg->next_id<CommandId>().str()}, {"action", "hide"}},
        "scene-visitor-admin"));
    require_permission_denied(api.post(
        retention_path,
        bj::object{{"command", pg->next_id<CommandId>().str()}, {"retention_ms", 100}},
        "scene-visitor-admin"));
    require_error_contains(
        api.post(moderation_path,
                 bj::object{{"command", pg->next_id<CommandId>().str()},
                            {"action", "delete"}}),
        400, {"validation_failed"});
    require_error_contains(
        api.post(moderation_path,
                 bj::object{{"command", pg->next_id<CommandId>().str()},
                            {"action", "hide"},
                            {"reason", "bad\nreason"}}),
        400, {"validation_failed"});
    require_error_contains(
        api.post(retention_path,
                 bj::object{{"command", pg->next_id<CommandId>().str()},
                            {"retention_ms", 99}}),
        400, {"validation_failed"});
    require_error_contains(
        api.post(retention_path,
                 bj::object{{"command", pg->next_id<CommandId>().str()},
                            {"retention_ms", sc::max_scene_message_retention_ms + 1}}),
        400, {"validation_failed"});

    // Default retention is visible without materializing a policy row.
    {
        const auto governance = body_at(api.get(governance_path), 200);
        CHECK(number(governance.at("retention_ms")) == 0);
        CHECK(number(governance.at("revision")) == 0);
        CHECK(jstr(governance.at("scene")) == rig.scene.str());
    }

    // Moderator hides seq 2, exact replay returns the original evidence, conflicts reject.
    const auto hide_cmd = pg->next_id<CommandId>();
    const auto hide_body = bj::object{{"command", hide_cmd.str()},
                                      {"action", "hide"},
                                      {"reason", "spam"}};
    const auto hidden =
        body_at(api.post(moderation_path, hide_body, "scene-mod-admin"), 201);
    CHECK(jstr(hidden.at("state")) == "moderated");
    CHECK_FALSE(hidden.at("replayed").as_bool());
    CHECK(number(hidden.at("seq")) == 2);
    const auto& hidden_event = hidden.at("moderation").as_object();
    CHECK(number(hidden_event.at("seq")) == 2);
    CHECK(number(hidden_event.at("revision")) == 1);
    CHECK(jstr(hidden_event.at("action")) == "hide");
    CHECK(jstr(hidden_event.at("state")) == "hidden");
    CHECK(jstr(hidden_event.at("reason")) == "spam");
    CHECK(jstr(hidden_event.at("actor")) == moderator.str());
    CHECK(jstr(hidden_event.at("command")) == hide_cmd.str());
    CHECK(number(hidden_event.at("created_at_ms")) > 0);
    {
        const auto replay =
            body_at(api.post(moderation_path, hide_body, "scene-mod-admin"), 200);
        CHECK(replay.at("replayed").as_bool());
        CHECK(replay.at("moderation") == hidden.at("moderation"));
    }
    {
        auto conflict = hide_body;
        conflict["reason"] = "other";
        require_error_contains(api.post(moderation_path, conflict, "scene-mod-admin"), 409,
                               {"identity_conflict"});
    }
    require_error_contains(
        api.post(moderation_path,
                 bj::object{{"command", pg->next_id<CommandId>().str()},
                            {"action", "hide"}},
                 "scene-mod-admin"),
        409, {"moderation_conflict"});

    const auto restore =
        body_at(api.post(moderation_path,
                         bj::object{{"command", pg->next_id<CommandId>().str()},
                                    {"action", "restore"},
                                    {"reason", "reviewed"}},
                         "scene-mod-admin"),
                201);
    CHECK(number(restore.at("moderation").as_object().at("revision")) == 2);
    CHECK(jstr(restore.at("moderation").as_object().at("action")) == "restore");
    CHECK(jstr(restore.at("moderation").as_object().at("state")) == "visible");
    const auto rehidden =
        body_at(api.post(moderation_path,
                         bj::object{{"command", pg->next_id<CommandId>().str()},
                                    {"action", "hide"},
                                    {"reason", "again"}},
                         "scene-mod-admin"),
                201);
    CHECK(number(rehidden.at("moderation").as_object().at("revision")) == 3);
    CHECK(jstr(rehidden.at("moderation").as_object().at("state")) == "hidden");

    require_error_contains(
        api.post(api.scene_path(rig.scene, "/messages/99/moderation"),
                 bj::object{{"command", pg->next_id<CommandId>().str()},
                            {"action", "hide"}},
                 "scene-mod-admin"),
        404, {"scene.message_not_found"});

    // Read faces: ordinary reads hide seq 2; authorized include_hidden reveals states.
    {
        const auto page = body_at(api.get(rig.messages_path), 200);
        const auto& messages = page.at("messages").as_array();
        REQUIRE(messages.size() == 2);
        CHECK(number(messages[0].as_object().at("seq")) == 1);
        CHECK(jstr(messages[0].as_object().at("state")) == "visible");
        CHECK(number(messages[1].as_object().at("seq")) == 3);
        CHECK(jstr(messages[1].as_object().at("state")) == "visible");
    }
    {
        const auto page =
            body_at(api.get(rig.messages_path + "?include_hidden=1"), 200);
        const auto& messages = page.at("messages").as_array();
        REQUIRE(messages.size() == 3);
        CHECK(number(messages[0].as_object().at("seq")) == 1);
        CHECK(jstr(messages[0].as_object().at("state")) == "visible");
        CHECK(number(messages[1].as_object().at("seq")) == 2);
        CHECK(jstr(messages[1].as_object().at("state")) == "hidden");
        CHECK(number(messages[2].as_object().at("seq")) == 3);
        CHECK(jstr(messages[2].as_object().at("state")) == "visible");
    }
    {
        const auto page =
            body_at(api.get(rig.messages_path, "scene-visitor-read"), 200);
        REQUIRE(page.at("messages").as_array().size() == 2);
        require_permission_denied(api.get(
            rig.messages_path + "?include_hidden=1", "scene-visitor-read"));
        require_error_contains(
            api.get(rig.messages_path + "?include_hidden=2", "scene-owner-read"), 400,
            {"validation_failed"});
    }
    {
        const auto page = body_at(
            api.get(rig.messages_path + "?include_hidden=1", "scene-mod-read"), 200);
        REQUIRE(page.at("messages").as_array().size() == 3);
        CHECK(jstr(page.at("messages").as_array()[1].as_object().at("state")) == "hidden");
    }

    // Moderation history read: ordered revisions, keyset paging and permission gate.
    {
        const auto history = body_at(api.get(moderation_path, "scene-mod-read"), 200);
        const auto& events = history.at("moderation").as_array();
        REQUIRE(events.size() == 3);
        CHECK(number(events[0].as_object().at("revision")) == 1);
        CHECK(jstr(events[0].as_object().at("action")) == "hide");
        CHECK(number(events[1].as_object().at("revision")) == 2);
        CHECK(jstr(events[1].as_object().at("action")) == "restore");
        CHECK(number(events[2].as_object().at("revision")) == 3);
        CHECK(jstr(events[2].as_object().at("action")) == "hide");
        CHECK_FALSE(history.at("truncated").as_bool());
        const auto first =
            body_at(api.get(moderation_path + "?limit=2", "scene-mod-read"), 200);
        CHECK(first.at("moderation").as_array().size() == 2);
        CHECK(first.at("truncated").as_bool());
        const auto next = body_at(
            api.get(moderation_path + "?after_revision=2&limit=2", "scene-mod-read"), 200);
        REQUIRE(next.at("moderation").as_array().size() == 1);
        CHECK(number(next.at("moderation").as_array()[0].as_object().at("revision")) == 3);
        CHECK_FALSE(next.at("truncated").as_bool());
        require_permission_denied(api.get(moderation_path, "scene-visitor-read"));
        require_error_contains(api.get(moderation_path + "?limit=0", "scene-mod-read"),
                               413, {"scene.page_bound_invalid"});
        require_error_contains(api.get(moderation_path + "?limit=65", "scene-mod-read"),
                               413, {"scene.page_bound_invalid"});
        require_error_contains(
            api.get(api.scene_path(rig.scene, "/messages/99/moderation"),
                    "scene-mod-read"),
            404, {"scene.message_not_found"});
    }

    // Retention policy write, replay/conflict and read-back.
    const auto retention_cmd = pg->next_id<CommandId>();
    const auto retention_body = bj::object{{"command", retention_cmd.str()},
                                           {"retention_ms", std::int64_t{100}}};
    const auto retained =
        body_at(api.post(retention_path, retention_body, "scene-mod-admin"), 201);
    CHECK(jstr(retained.at("state")) == "retention_set");
    CHECK_FALSE(retained.at("replayed").as_bool());
    CHECK(number(retained.at("retention_ms")) == 100);
    CHECK(number(retained.at("revision")) == 1);
    CHECK(jstr(retained.at("updated_by")) == moderator.str());
    CHECK(jstr(retained.at("command")) == retention_cmd.str());
    CHECK(number(retained.at("updated_at_ms")) > 0);
    {
        const auto replay =
            body_at(api.post(retention_path, retention_body, "scene-mod-admin"), 200);
        CHECK(replay.at("replayed").as_bool());
        CHECK(number(replay.at("revision")) == 1);
        CHECK(number(replay.at("retention_ms")) == 100);
        auto conflict = retention_body;
        conflict["retention_ms"] = std::int64_t{0};
        require_error_contains(api.post(retention_path, conflict, "scene-mod-admin"),
                               409, {"identity_conflict"});
        const auto governance = body_at(api.get(governance_path), 200);
        CHECK(number(governance.at("retention_ms")) == 100);
        CHECK(number(governance.at("revision")) == 1);
        CHECK(jstr(governance.at("updated_by")) == moderator.str());
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    {
        const auto page = body_at(api.get(rig.messages_path), 200);
        CHECK(page.at("messages").as_array().empty());
        const auto all = body_at(
            api.get(rig.messages_path + "?include_hidden=1", "scene-mod-read"), 200);
        const auto& messages = all.at("messages").as_array();
        REQUIRE(messages.size() == 3);
        CHECK(jstr(messages[0].as_object().at("state")) == "expired");
        CHECK(jstr(messages[1].as_object().at("state")) == "hidden");
        CHECK(jstr(messages[2].as_object().at("state")) == "expired");
    }

    // Disabling retention restores visibility of retained rows without touching facts.
    const auto disable_body = bj::object{{"command", pg->next_id<CommandId>().str()},
                                         {"retention_ms", std::int64_t{0}}};
    const auto disabled =
        body_at(api.post(retention_path, disable_body, "scene-owner-admin"), 201);
    CHECK(number(disabled.at("revision")) == 2);
    CHECK(number(disabled.at("retention_ms")) == 0);
    {
        const auto page = body_at(api.get(rig.messages_path), 200);
        REQUIRE(page.at("messages").as_array().size() == 2);
        CHECK(number(page.at("messages").as_array()[0].as_object().at("seq")) == 1);
        CHECK(number(page.at("messages").as_array()[1].as_object().at("seq")) == 3);
        const auto all = body_at(
            api.get(rig.messages_path + "?include_hidden=1", "scene-mod-read"), 200);
        REQUIRE(all.at("messages").as_array().size() == 3);
        CHECK(jstr(all.at("messages").as_array()[0].as_object().at("state")) == "visible");
        CHECK(jstr(all.at("messages").as_array()[1].as_object().at("state")) == "hidden");
        CHECK(jstr(all.at("messages").as_array()[2].as_object().at("state")) == "visible");
        const auto governance = body_at(api.get(governance_path), 200);
        CHECK(number(governance.at("revision")) == 2);
        CHECK(number(governance.at("retention_ms")) == 0);
        CHECK(jstr(governance.at("updated_by")) == api.owner.str());
    }

    // Frozen scenes reject governance writes but keep governance reads.
    body_at(api.post(api.scene_path(rig.scene, "/lifecycle"),
                     api.lifecycle_body("frozen", pg->next_id<CommandId>())),
            200);
    require_error_contains(
        api.post(moderation_path,
                 bj::object{{"command", pg->next_id<CommandId>().str()},
                            {"action", "restore"}},
                 "scene-mod-admin"),
        409, {"lifecycle_denied"});
    require_error_contains(
        api.post(retention_path,
                 bj::object{{"command", pg->next_id<CommandId>().str()},
                            {"retention_ms", std::int64_t{500}}},
                 "scene-mod-admin"),
        409, {"lifecycle_denied"});
    CHECK(body_at(api.get(rig.messages_path), 200).at("messages").as_array().size() == 2);
    CHECK(number(body_at(api.get(governance_path), 200).at("revision")) == 2);
    CHECK(body_at(api.get(moderation_path, "scene-mod-read"), 200)
              .at("moderation")
              .as_array()
              .size() == 3);
}

TEST_CASE("Scene PG HTTP lists scenes with bounded keyset pages and lifecycle filters",
          "[integration][api][cell][scene]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL scene HTTP e2e skipped");
    SceneApiFixture api{*pg};
    body_at(api.post("/v1/cell/worlds", api.create_world_body(pg->next_id<CommandId>())), 201);

    const std::string scenes_path = api.world_path("/scenes");
    require_error_contains(api.get(scenes_path + "?limit=0"), 400, {"validation_failed"});
    require_error_contains(api.get(scenes_path + "?limit=1025"), 400, {"validation_failed"});
    require_error_contains(api.get(scenes_path + "?limit=abc"), 400, {"validation_failed"});
    require_error_contains(api.get(scenes_path + "?after_scene=not-a-ulid"), 400, {"validation_failed"});
    require_error_contains(api.get(scenes_path + "?after_scene=00000000000000000000000000"), 400, {"validation_failed"});
    require_error_contains(api.get(scenes_path + "?lifecycle=unknown"), 400, {"validation_failed"});
    require_error_contains(api.get(scenes_path + "?lifecycle="), 400, {"validation_failed"});

    std::vector<sc::SceneId> ids{pg->next_id<sc::SceneId>(), pg->next_id<sc::SceneId>(),
                                 pg->next_id<sc::SceneId>(), pg->next_id<sc::SceneId>()};
    std::sort(ids.begin(), ids.end());
    for (std::size_t i = 0; i < ids.size(); ++i) {
        body_at(api.post(scenes_path,
                         api.scene_create_body(ids[i], "Listed Hall " + std::to_string(i), 4,
                                               pg->next_id<CommandId>())),
                201);
    }
    body_at(api.post(api.scene_path(ids[1], "/lifecycle"),
                     api.lifecycle_body("frozen", pg->next_id<CommandId>())),
            200);
    body_at(api.post(api.scene_path(ids[3], "/lifecycle"),
                     api.lifecycle_body("archived", pg->next_id<CommandId>())),
            200);

    const auto ids_of = [](const bj::object& body) {
        std::vector<std::string> out;
        for (const auto& item : body.at("scenes").as_array()) {
            out.push_back(jstr(item.as_object().at("scene")));
        }
        return out;
    };
    const auto expected = [&](std::initializer_list<std::size_t> indexes) {
        std::vector<std::string> out;
        for (const auto index : indexes) out.push_back(ids[index].str());
        return out;
    };

    auto listed = body_at(api.get(scenes_path), 200);
    CHECK(jstr(listed.at("world")) == api.world_id.str());
    CHECK(ids_of(listed) == expected({0, 1, 2, 3}));
    CHECK_FALSE(listed.at("truncated").as_bool());

    listed = body_at(api.get(scenes_path + "?limit=2"), 200);
    CHECK(ids_of(listed) == expected({0, 1}));
    CHECK(listed.at("truncated").as_bool());
    listed = body_at(api.get(scenes_path + "?limit=2&after_scene=" + ids[1].str()), 200);
    CHECK(ids_of(listed) == expected({2, 3}));
    CHECK_FALSE(listed.at("truncated").as_bool());
    listed = body_at(api.get(scenes_path + "?after_scene=" + ids[3].str()), 200);
    CHECK(listed.at("scenes").as_array().empty());
    CHECK_FALSE(listed.at("truncated").as_bool());

    listed = body_at(api.get(scenes_path + "?lifecycle=active"), 200);
    CHECK(ids_of(listed) == expected({0, 2}));
    CHECK_FALSE(listed.at("truncated").as_bool());
    listed = body_at(api.get(scenes_path + "?lifecycle=frozen"), 200);
    CHECK(ids_of(listed) == expected({1}));
    listed = body_at(api.get(scenes_path + "?lifecycle=archived"), 200);
    CHECK(ids_of(listed) == expected({3}));
    listed = body_at(api.get(scenes_path + "?lifecycle=active&limit=1"), 200);
    CHECK(ids_of(listed) == expected({0}));
    CHECK(listed.at("truncated").as_bool());
    listed = body_at(api.get(scenes_path + "?lifecycle=active&limit=1&after_scene=" +
                             ids[0].str()),
                     200);
    CHECK(ids_of(listed) == expected({2}));
    CHECK_FALSE(listed.at("truncated").as_bool());

    // Title prefix filter: literal ASCII/percent-decoded UTF-8 and strict validation.
    listed = body_at(api.get(scenes_path + "?title_prefix=Listed%20Hall%201"), 200);
    CHECK(ids_of(listed) == expected({1}));
    listed = body_at(api.get(scenes_path + "?title_prefix=Listed&lifecycle=active"), 200);
    CHECK(ids_of(listed) == expected({0, 2}));
    listed = body_at(api.get(scenes_path + "?title_prefix=Listed&limit=3"), 200);
    CHECK(ids_of(listed) == expected({0, 1, 2}));
    CHECK(listed.at("truncated").as_bool());

    const auto star_scene = pg->next_id<sc::SceneId>();
    body_at(api.post(scenes_path,
                     api.scene_create_body(star_scene, "星海前哨", 4,
                                           pg->next_id<CommandId>())),
            201);
    listed = body_at(api.get(scenes_path + "?title_prefix=%E6%98%9F%E6%B5%B7"), 200);
    REQUIRE(listed.at("scenes").as_array().size() == 1);
    CHECK(ids_of(listed) == std::vector<std::string>{star_scene.str()});
    listed = body_at(
        api.get(scenes_path + "?title_prefix=%E6%98%9F%E6%B5%B7%E5%89%8D"), 200);
    REQUIRE(listed.at("scenes").as_array().size() == 1);
    listed = body_at(api.get(scenes_path + "?title_prefix=Missing"), 200);
    CHECK(listed.at("scenes").as_array().empty());
    for (const char* bad_title : {
             "title_prefix=", "title_prefix=%ZZ", "title_prefix=%E6", "title_prefix=%00"}) {
        require_error_contains(api.get(scenes_path + "?" + bad_title), 400,
                               {"validation_failed"});
    }
    // Decoded literal space is a valid title prefix (0 matches here).
    listed = body_at(api.get(scenes_path + "?title_prefix=%20"), 200);
    CHECK(listed.at("scenes").as_array().empty());

    // Non-read scope still cannot list scenes and outsiders receive no page.
    require_scope_rejected(api.get(scenes_path, "scene-owner-reply"));
    require_permission_denied(api.get(scenes_path, "scene-visitor-read"));
}
