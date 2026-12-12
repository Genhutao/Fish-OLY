// Real HTTP/WS -> CellServiceGateway -> CellService -> PostgreSQL.
// OLY_PG_DSN must name an explicitly provisioned test database; no DSN means SKIP.
#include "support/cell_pg_fixture.hpp"

#include <oly/api/server.hpp>
#include <oly/app/cell_service_gateway.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

using namespace oly;

namespace {
namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;
using tcp = net::ip::tcp;
using PgFixture = oly::test::cell_pg::Fixture;

// The same loopback Beast client pattern as the fake-gateway API golden test.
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

std::int64_t number(const bj::value& value) { return value.to_number<std::int64_t>(); }

void require_evidence(const bj::object& value) {
    CHECK(value.at("level").as_string() == "local_flush");
    CHECK_FALSE(value.at("database_instance").as_string().empty());
    CHECK_FALSE(value.at("commit_position").as_string().empty());
    CHECK(number(value.at("role_generation")) > 0);
}

bj::object receipt_identity(const bj::object& receipt) {
    // No inferred, fabricated or hardcoded signed fields: reuse precisely what HTTP issued.
    bj::object identity;
    for (const char* key : {"format", "tenant", "stream", "principal", "action", "command",
                            "issuer_generation", "issued_at_ms", "admission_until_ms",
                            "authentication_hex"}) {
        REQUIRE(receipt.contains(key));
        identity[key] = receipt.at(key);
    }
    CHECK(number(identity.at("format")) == cell::command_identity_version);
    CHECK(identity.at("authentication_hex").as_string().size() == 64);
    CHECK(number(identity.at("admission_until_ms")) > number(identity.at("issued_at_ms")));
    return identity;
}

struct ApiFixture {
    explicit ApiFixture(PgFixture& fixture)
        : pg(fixture), stream{pg.next_id<cell::TenantId>(), pg.next_id<cell::StreamId>()},
          creator(pg.next_id<PrincipalId>()), reader(pg.next_id<PrincipalId>()),
          denied(pg.next_id<PrincipalId>()), authority(pg.seed(stream)),
          dir(std::filesystem::temp_directory_path() /
              ("oly-cell-api-pg-" + pg.next_id<CommandId>().str())) {
        start();
    }

    ~ApiFixture() {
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
        config.cell.tenant = stream.tenant.str();
        config.cell.owner_cell = authority.owner.str();
        config.cell.owner_epoch = authority.epoch.value;
        config.cell.io_threads = 1;
        config.cell.gateway = std::make_shared<app::CellServiceGateway>(pg.make_service());
        auto opened = api::Server::create(std::move(config));
        if (!opened) FAIL("Server::create: " << opened.error().code << " / "
                                            << opened.error().message);
        server = std::move(*opened);
        server->auth().register_service_token("pg-admin", creator, api::kScopeAdmin);
        server->auth().register_service_token("pg-writer", creator, api::kScopeReply);
        server->auth().register_service_token("pg-reader", reader, api::kScopeRead);
        // This principal has HTTP reply scope but only read permission in the stream ACL.
        server->auth().register_service_token("pg-readonly-writer", reader, api::kScopeReply);
        server->auth().register_service_token("pg-denied-reader", denied, api::kScopeRead);
        server->auth().register_service_token("pg-denied-writer", denied, api::kScopeReply);
        const auto listening = server->start();
        REQUIRE(listening.has_value());
        port = *listening;
    }

    void stop() {
        if (server) server->stop();
        server.reset(); // Also destroys gateway and CellService, including identity caches.
    }

    std::string path(std::string_view suffix) const {
        return "/v1/cell/streams/" + stream.stream.str() + std::string{suffix};
    }

    http::response<http::string_body> call(http::verb method, const std::string& target,
                                           const bj::object& body = {},
                                           const std::string& token = "pg-reader") const {
        return http_call(port, method, target,
                         method == http::verb::get ? std::string{} : bj::serialize(body), token);
    }

    bj::object create_request(CommandId command,
                              std::uint64_t reader_permissions = 1) const {
        return {{"stream", stream.stream.str()}, {"command", command.str()},
                {"state", "initial-state"}, {"kind", "world.created"},
                {"payload_hex", "0001ff"},
                {"acl", bj::array{
                    bj::object{{"principal", creator.str()}, {"permissions", 255}},
                    bj::object{{"principal", reader.str()},
                               {"permissions", reader_permissions}},
                    bj::object{{"principal", denied.str()}, {"permissions", 0}}}}};
    }

    bj::object create(const bj::object& request, unsigned status = 201) const {
        return body_at(call(http::verb::post, "/v1/cell/streams", request, "pg-admin"), status);
    }

    bj::object append_request(CommandId command, std::string_view payload) const {
        return {{"command", command.str()}, {"payload_hex", std::string{payload}}};
    }

    bj::object append(const bj::object& request) const {
        return body_at(call(http::verb::post, path("/messages"), request, "pg-writer"), 200);
    }

    PgFixture& pg;
    cell::StreamKey stream;
    PrincipalId creator;
    PrincipalId reader;
    PrincipalId denied;
    oly::test::cell_pg::Authority authority;
    std::filesystem::path dir;
    std::unique_ptr<api::Server> server;
    std::uint16_t port{};
};

struct WsClient {
    net::io_context ioc;
    beast::websocket::stream<tcp::socket> ws{ioc};
    ~WsClient() { disconnect(); }

    void connect(std::uint16_t port) {
        ws.next_layer().connect({net::ip::make_address("127.0.0.1"), port});
        ws.set_option(beast::websocket::stream_base::decorator(
            [](http::request<http::empty_body>& request) {
                request.set(http::field::authorization, "Bearer pg-reader");
            }));
        ws.handshake("127.0.0.1", "/v1/stream");
    }

    void subscribe(const cell::StreamKey& stream, std::int64_t since) {
        const auto frame = bj::serialize(bj::object{{"op", "subscribe_cell"},
            {"tenant", stream.tenant.str()}, {"stream", stream.stream.str()}, {"since", since}});
        ws.write(net::buffer(frame));
    }

    bj::object read() {
        std::optional<std::string> frame;
        auto buffer = std::make_shared<beast::flat_buffer>();
        net::steady_timer timer{ioc};
        timer.expires_after(std::chrono::seconds(5));
        ws.async_read(*buffer, [&](boost::system::error_code ec, std::size_t) {
            if (!ec) frame = beast::buffers_to_string(buffer->data());
            timer.cancel();
        });
        timer.async_wait([&](boost::system::error_code ec) {
            if (!ec) {
                boost::system::error_code ignored;
                ws.next_layer().cancel(ignored);
            }
        });
        ioc.run();
        ioc.restart();
        REQUIRE(frame.has_value());
        INFO("WS frame: " << *frame);
        return bj::parse(*frame).as_object();
    }

    void disconnect() {
        boost::system::error_code ec;
        ws.next_layer().close(ec);
    }
};
} // namespace

TEST_CASE("Cell PG HTTP persists create append history and signed receipts across reopen",
          "[integration][api][cell]") {
    auto pg = PgFixture::open();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL HTTP e2e skipped");
    ApiFixture api{*pg};
    const auto create_command = pg->next_id<CommandId>();
    const auto create_request = api.create_request(create_command);
    const auto created = api.create(create_request);
    CHECK(created.at("state").as_string() == "committed");
    CHECK_FALSE(created.at("replayed").as_bool());
    CHECK(created.at("tenant").as_string() == api.stream.tenant.str());
    CHECK(created.at("stream").as_string() == api.stream.stream.str());
    CHECK(number(created.at("version").at("head")) == 1);
    require_evidence(created.at("evidence").as_object());
    const auto genesis_receipt = created.at("receipt").as_object();
    const auto genesis_identity = receipt_identity(genesis_receipt);
    CHECK(genesis_identity.at("command").as_string() == create_command.str());
    CHECK(genesis_identity.at("action").as_string() == "stream.genesis");

    const auto replayed_create = api.create(create_request, 200);
    CHECK(replayed_create.at("replayed").as_bool());
    CHECK(replayed_create.at("receipt") == created.at("receipt"));
    const auto other_create = api.create_request(pg->next_id<CommandId>());
    body_at(api.call(http::verb::post, "/v1/cell/streams", other_create, "pg-admin"), 409);

    const auto append_command = pg->next_id<CommandId>();
    const auto append_request = api.append_request(append_command, "0068ff6900");
    const auto appended = api.append(append_request);
    CHECK(appended.at("state").as_string() == "committed");
    CHECK_FALSE(appended.at("replayed").as_bool());
    CHECK(number(appended.at("version").at("head")) == 2);
    require_evidence(appended.at("evidence").as_object());
    const auto append_receipt = appended.at("receipt").as_object();
    const auto append_identity = receipt_identity(append_receipt);
    CHECK(append_identity.at("tenant").as_string() == api.stream.tenant.str());
    CHECK(append_identity.at("stream").as_string() == api.stream.stream.str());
    CHECK(append_identity.at("principal").as_string() == api.creator.str());
    CHECK(append_identity.at("action").as_string() == "message.send");
    CHECK(append_identity.at("command").as_string() == append_command.str());
    const auto append_replay = api.append(append_request);
    CHECK(append_replay.at("replayed").as_bool());
    CHECK(append_replay.at("receipt") == appended.at("receipt"));
    body_at(api.call(http::verb::post, api.path("/messages"),
                    api.append_request(append_command, "646966666572656e74"), "pg-writer"), 409);
    api.append(api.append_request(pg->next_id<CommandId>(), "7468697264"));

    const auto first = body_at(api.call(http::verb::get,
        api.path("/history?after=0&max_events=2&max_bytes=4096")), 200);
    REQUIRE(first.at("facts").as_array().size() == 2);
    CHECK(first.at("more").as_bool());
    CHECK(number(first.at("upper_bound")) == 3);
    CHECK(number(first.at("scanned_through")) == 2);
    CHECK(number(first.at("facts").as_array()[0].at("seq")) == 1);
    CHECK(first.at("facts").as_array()[0].at("kind").as_string() == "world.created");
    CHECK(first.at("facts").as_array()[0].at("payload_hex").as_string() == "0001ff");
    CHECK(number(first.at("facts").as_array()[1].at("seq")) == 2);
    CHECK(first.at("facts").as_array()[1].at("payload_hex").as_string() == "0068ff6900");
    require_evidence(first.at("evidence").as_object());
    // A later append cannot move a reader's fixed upper bound.
    api.append(api.append_request(pg->next_id<CommandId>(), "666f75727468"));
    const auto next = body_at(api.call(http::verb::get,
        api.path("/history?after=2&through=3&max_events=2&max_bytes=4096")), 200);
    REQUIRE(next.at("facts").as_array().size() == 1);
    CHECK(number(next.at("facts").as_array()[0].at("seq")) == 3);
    CHECK(next.at("facts").as_array()[0].at("payload_hex").as_string() == "7468697264");
    CHECK(number(next.at("upper_bound")) == 3);
    CHECK_FALSE(next.at("more").as_bool());

    // The complete response receipt, unchanged, is a valid lookup request.
    for (const auto& receipt : {genesis_receipt, append_receipt}) {
        const auto found = body_at(api.call(http::verb::post, "/v1/cell/receipts", receipt), 200);
        CHECK(found.at("state").as_string() == "found");
        CHECK(found.at("receipt").as_object() == receipt);
        require_evidence(found.at("evidence").as_object());
    }

    api.stop();
    api.start(); // Fresh Server, gateway, CellService and signing/identity state.
    const auto recovered_create = api.create(create_request, 200);
    CHECK(recovered_create.at("replayed").as_bool());
    CHECK(recovered_create.at("receipt") == created.at("receipt"));
    const auto recovered_append = api.append(append_request);
    CHECK(recovered_append.at("replayed").as_bool());
    CHECK(recovered_append.at("receipt") == appended.at("receipt"));
    const auto recovered_receipt = body_at(api.call(http::verb::post,
        "/v1/cell/receipts", append_receipt), 200);
    CHECK(recovered_receipt.at("state").as_string() == "found");
    CHECK(recovered_receipt.at("receipt").as_object() == append_receipt);
    const auto recovered_history = body_at(api.call(http::verb::get,
        api.path("/history?after=0&max_events=8")), 200);
    REQUIRE(recovered_history.at("facts").as_array().size() == 4);
    CHECK(number(recovered_history.at("upper_bound")) == 4);
    CHECK(recovered_history.at("facts").as_array()[1] == first.at("facts").as_array()[1]);
    CHECK_FALSE(recovered_history.at("more").as_bool());
}

TEST_CASE("Cell PG HTTP enforces current ACL and cannot lower message permission",
          "[integration][api][cell]") {
    auto pg = PgFixture::open();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL HTTP ACL e2e skipped");
    ApiFixture api{*pg};
    api.create(api.create_request(pg->next_id<CommandId>()));
    const auto appended = api.append(api.append_request(pg->next_id<CommandId>(), "61636c"));
    const auto receipt = appended.at("receipt").as_object();
    body_at(api.call(http::verb::get, api.path("/history"), {}, "pg-denied-reader"), 403);
    body_at(api.call(http::verb::get, api.path("/authority?permissions=1"), {},
                    "pg-denied-reader"), 403);
    body_at(api.call(http::verb::post, "/v1/cell/receipts", receipt, "pg-denied-reader"), 403);
    body_at(api.call(http::verb::post, api.path("/messages"),
                    api.append_request(pg->next_id<CommandId>(), "64656e696564"),
                    "pg-denied-writer"), 403);
    auto attempt = api.append_request(pg->next_id<CommandId>(), "726561646f6e6c79");
    body_at(api.call(http::verb::post, api.path("/messages"), attempt,
                    "pg-readonly-writer"), 403);
    attempt["command"] = pg->next_id<CommandId>().str();
    attempt["required_permissions"] = 1;
    const auto lowered = api.call(http::verb::post, api.path("/messages"), attempt,
                                 "pg-readonly-writer");
    INFO("lowered permission response: " << lowered.body());
    CHECK((lowered.result_int() == 400 || lowered.result_int() == 403));
    attempt["command"] = pg->next_id<CommandId>().str();
    attempt["required_permissions"] = 0;
    const auto zero = api.call(http::verb::post, api.path("/messages"), attempt,
                              "pg-readonly-writer");
    INFO("zero permission response: " << zero.body());
    CHECK((zero.result_int() == 400 || zero.result_int() == 403));
    const auto history = body_at(api.call(http::verb::get, api.path("/history")), 200);
    CHECK(number(history.at("upper_bound")) == 2);
    REQUIRE(history.at("facts").as_array().size() == 2);

    pg->set_acl(api.stream, api.reader, 0, 2);
    body_at(api.call(http::verb::get, api.path("/history")), 403);
    body_at(api.call(http::verb::post, "/v1/cell/receipts", receipt), 403);
    pg->set_acl(api.stream, api.creator, 0, 3);
    body_at(api.call(http::verb::post, api.path("/messages"),
                    api.append_request(pg->next_id<CommandId>(), "7265766f6b6564"),
                    "pg-writer"), 403);
}

TEST_CASE("Cell PG WS resumes durable history delivers live events and rejects revoked readers",
          "[integration][api][cell][ws]") {
    auto pg = PgFixture::open();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL WS e2e skipped");
    ApiFixture api{*pg};
    api.create(api.create_request(pg->next_id<CommandId>()));
    api.append(api.append_request(pg->next_id<CommandId>(), "6265666f7265"));
    WsClient ws; // Destroy/disconnect before the owning server stops, including on REQUIRE failure.
    ws.connect(api.port);
    ws.subscribe(api.stream, 0);
    const auto genesis = ws.read();
    CHECK(genesis.at("op").as_string() == "event");
    CHECK(number(genesis.at("seq")) == 1);
    CHECK(genesis.at("payload_hex").as_string() == "0001ff");
    const auto replay = ws.read();
    CHECK(replay.at("op").as_string() == "event");
    CHECK(number(replay.at("seq")) == 2);
    CHECK(replay.at("payload_hex").as_string() == "6265666f7265");
    const auto sync = ws.read();
    CHECK(sync.at("op").as_string() == "sync");
    CHECK(number(sync.at("to_seq")) == 2);
    const auto live_request = api.append_request(pg->next_id<CommandId>(), "6c697665");
    api.append(live_request);
    const auto live = ws.read();
    CHECK(live.at("op").as_string() == "event");
    CHECK(number(live.at("seq")) == 3);
    CHECK(live.at("payload_hex").as_string() == "6c697665");
    ws.disconnect();
    // Reconnect from the last durable cursor: only seq 3 is replayed, then sync.
    WsClient resumed;
    resumed.connect(api.port);
    resumed.subscribe(api.stream, 2);
    const auto resumed_event = resumed.read();
    CHECK(resumed_event.at("op").as_string() == "event");
    CHECK(number(resumed_event.at("seq")) == 3);
    CHECK(resumed_event.at("event") == live.at("event"));
    const auto resumed_sync = resumed.read();
    CHECK(resumed_sync.at("op").as_string() == "sync");
    CHECK(number(resumed_sync.at("to_seq")) == 3);
    const auto duplicate = api.append(live_request);
    CHECK(duplicate.at("replayed").as_bool());
    // A duplicate append emits no extra event; the next frame must be the revoke error.
    pg->set_acl(api.stream, api.reader, 0, 2);
    api.append(api.append_request(pg->next_id<CommandId>(), "70726976617465"));
    const auto revoked = resumed.read();
    CHECK(revoked.at("op").as_string() == "error");
    CHECK(revoked.at("code").as_string() == "cell.permission_denied");
    resumed.disconnect();
    WsClient denied;
    denied.connect(api.port);
    denied.subscribe(api.stream, 0);
    const auto refused = denied.read();
    CHECK(refused.at("op").as_string() == "error");
    CHECK(refused.at("code").as_string() == "cell.permission_denied");
}

TEST_CASE("Cell PG members HTTP grants read write enforces manage and revokes HTTP WS access",
          "[integration][api][cell][members][ws]") {
    auto pg = PgFixture::open();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL member HTTP e2e skipped");
    ApiFixture api{*pg};
    // Separate platform scope from stream authority: admin scope alone cannot manage ACLs.
    api.server->auth().register_service_token("pg-member-admin", api.reader, api::kScopeAdmin);
    api.server->auth().register_service_token("pg-denied-admin", api.denied, api::kScopeAdmin);
    api.server->auth().register_service_token("pg-owner-reader", api.creator, api::kScopeRead);
    auto create_request = api.create_request(pg->next_id<CommandId>(), 0);
    api.create(create_request);
    const auto member_request = [](PrincipalId member, std::uint64_t permissions,
                                   CommandId command) {
        return bj::object{{"member", member.str()}, {"permissions", permissions},
                          {"command", command.str()}};
    };
    const auto change_member = [&](const bj::object& request,
                                    const std::string& token = "pg-admin") {
        return api.call(http::verb::post, api.path("/members"), request, token);
    };
    const auto owner_history = [&] {
        return body_at(api.call(http::verb::get, api.path("/history?max_events=16"), {},
                                "pg-owner-reader"), 200);
    };

    body_at(api.call(http::verb::get, api.path("/history")), 403);
    body_at(api.call(http::verb::post, api.path("/messages"),
                    api.append_request(pg->next_id<CommandId>(), "6265666f7265"),
                    "pg-readonly-writer"), 403);
    // Creator has manage=4 in the Cell ACL, but the HTTP route also requires admin scope.
    body_at(change_member(member_request(api.reader, 3, pg->next_id<CommandId>()),
                          "pg-writer"), 403);
    // Conversely, a platform admin without the current Cell manage bit cannot grant others.
    body_at(change_member(member_request(api.denied, 3, pg->next_id<CommandId>()),
                          "pg-denied-admin"), 403);
    // Admin scope cannot bootstrap authority by naming oneself; manage is still required.
    body_at(change_member(member_request(api.reader, 255, pg->next_id<CommandId>()),
                          "pg-member-admin"), 403);
    const auto before_grant = owner_history();
    CHECK(number(before_grant.at("upper_bound")) == 1);
    REQUIRE(before_grant.at("facts").as_array().size() == 1);

    const auto grant_command = pg->next_id<CommandId>();
    const auto grant_request = member_request(api.reader, 7, grant_command);
    const auto granted = body_at(change_member(grant_request), 200);
    CHECK(granted.at("state").as_string() == "committed");
    CHECK_FALSE(granted.at("replayed").as_bool());
    CHECK(granted.at("tenant").as_string() == api.stream.tenant.str());
    CHECK(granted.at("stream").as_string() == api.stream.stream.str());
    CHECK(number(granted.at("version").at("head")) == 2);
    CHECK(number(granted.at("version").at("acl")) == 2);
    require_evidence(granted.at("evidence").as_object());
    const auto grant_receipt = granted.at("receipt").as_object();
    const auto grant_identity = receipt_identity(grant_receipt);
    CHECK(grant_identity.at("principal").as_string() == api.creator.str());
    CHECK(grant_identity.at("action").as_string() == "member.change");
    CHECK(grant_identity.at("command").as_string() == grant_command.str());
    const auto replayed = body_at(change_member(grant_request), 200);
    CHECK(replayed.at("replayed").as_bool());
    CHECK(replayed.at("version") == granted.at("version"));
    CHECK(replayed.at("receipt") == granted.at("receipt"));
    // Both the replacement permission mask and the target member belong to command identity.
    body_at(change_member(member_request(api.reader, 1, grant_command)), 409);
    body_at(change_member(member_request(api.denied, 3, grant_command)), 409);

    const auto authority = body_at(api.call(http::verb::get,
        api.path("/authority?permissions=7")), 200);
    CHECK((number(authority.at("permissions")) & 7) == 7);
    const auto readable = body_at(api.call(http::verb::get, api.path("/history")), 200);
    REQUIRE(readable.at("facts").as_array().size() == 2);
    CHECK(number(readable.at("upper_bound")) == 2);
    CHECK(readable.at("facts").as_array()[1].at("kind").as_string() == "member.changed");
    CHECK(readable.at("facts").as_array()[1].at("event").as_string() == grant_command.str());
    const auto grant_lookup = body_at(api.call(http::verb::post,
        "/v1/cell/receipts", grant_receipt), 200);
    CHECK(grant_lookup.at("state").as_string() == "found");
    CHECK(grant_lookup.at("receipt").as_object() == grant_receipt);

    // manage is this stream's ACL write authority: a manager may grant any bits to itself.
    const auto self_grant_command = pg->next_id<CommandId>();
    const auto self_grant_request = member_request(api.reader, 15, self_grant_command);
    const auto self_granted = body_at(change_member(self_grant_request, "pg-member-admin"), 200);
    CHECK(self_granted.at("state").as_string() == "committed");
    CHECK_FALSE(self_granted.at("replayed").as_bool());
    CHECK(number(self_granted.at("version").at("head")) == 3);
    CHECK(number(self_granted.at("version").at("acl")) == 3);
    require_evidence(self_granted.at("evidence").as_object());
    const auto self_grant_receipt = self_granted.at("receipt").as_object();
    const auto self_grant_identity = receipt_identity(self_grant_receipt);
    CHECK(self_grant_identity.at("principal").as_string() == api.reader.str());
    CHECK(self_grant_identity.at("action").as_string() == "member.change");
    CHECK(self_grant_identity.at("command").as_string() == self_grant_command.str());
    const auto self_lookup = body_at(api.call(http::verb::post,
        "/v1/cell/receipts", self_grant_receipt), 200);
    CHECK(self_lookup.at("receipt").as_object() == self_grant_receipt);
    const auto expanded = body_at(api.call(http::verb::get,
        api.path("/authority?permissions=15")), 200);
    CHECK((number(expanded.at("permissions")) & 15) == 15);
    const auto self_history = body_at(api.call(http::verb::get, api.path("/history")), 200);
    REQUIRE(self_history.at("facts").as_array().size() == 3);
    CHECK(number(self_history.at("upper_bound")) == 3);
    CHECK(self_history.at("facts").as_array()[2].at("kind").as_string() == "member.changed");
    CHECK(self_history.at("facts").as_array()[2].at("event").as_string() ==
          self_grant_command.str());

    WsClient member_ws;
    member_ws.connect(api.port);
    member_ws.subscribe(api.stream, 3);
    const auto sync = member_ws.read();
    CHECK(sync.at("op").as_string() == "sync");
    CHECK(number(sync.at("to_seq")) == 3);
    const auto member_append_command = pg->next_id<CommandId>();
    const auto member_appended = body_at(api.call(http::verb::post, api.path("/messages"),
        api.append_request(member_append_command, "6d656d6265722d7772697465"),
        "pg-readonly-writer"), 200);
    CHECK(member_appended.at("state").as_string() == "committed");
    CHECK(number(member_appended.at("version").at("head")) == 4);
    const auto member_receipt = member_appended.at("receipt").as_object();
    CHECK(member_receipt.at("principal").as_string() == api.reader.str());
    const auto live = member_ws.read();
    CHECK(live.at("op").as_string() == "event");
    CHECK(number(live.at("seq")) == 4);
    CHECK(live.at("payload_hex").as_string() == "6d656d6265722d7772697465");
    const auto member_lookup = body_at(api.call(http::verb::post,
        "/v1/cell/receipts", member_receipt), 200);
    CHECK(member_lookup.at("receipt").as_object() == member_receipt);
    // An admin token for a member without manage still cannot change any ACL.
    body_at(change_member(member_request(api.denied, 3, pg->next_id<CommandId>()),
                          "pg-denied-admin"), 403);

    const auto revoke_command = pg->next_id<CommandId>();
    const auto revoke_request = member_request(api.reader, 0, revoke_command);
    const auto revoked = body_at(change_member(revoke_request), 200);
    CHECK(revoked.at("state").as_string() == "committed");
    CHECK_FALSE(revoked.at("replayed").as_bool());
    CHECK(number(revoked.at("version").at("head")) == 5);
    CHECK(number(revoked.at("version").at("acl")) == 4);
    require_evidence(revoked.at("evidence").as_object());
    const auto revoke_receipt = revoked.at("receipt").as_object();
    receipt_identity(revoke_receipt);
    const auto revoke_replay = body_at(change_member(revoke_request), 200);
    CHECK(revoke_replay.at("replayed").as_bool());
    CHECK(revoke_replay.at("receipt") == revoked.at("receipt"));
    body_at(api.call(http::verb::get, api.path("/history")), 403);
    body_at(api.call(http::verb::get, api.path("/authority?permissions=1")), 403);
    for (const auto& receipt : {grant_receipt, self_grant_receipt, member_receipt, revoke_receipt}) {
        body_at(api.call(http::verb::post, "/v1/cell/receipts", receipt), 403);
    }
    body_at(api.call(http::verb::post, api.path("/messages"),
        api.append_request(pg->next_id<CommandId>(), "7265766f6b6564"),
        "pg-readonly-writer"), 403);
    body_at(change_member(member_request(api.reader, 255, pg->next_id<CommandId>()),
                          "pg-member-admin"), 403);
    const auto owner_revoke_lookup = body_at(api.call(http::verb::post,
        "/v1/cell/receipts", revoke_receipt, "pg-owner-reader"), 200);
    CHECK(owner_revoke_lookup.at("receipt").as_object() == revoke_receipt);

    // Trigger live catch-up after revocation too, independent of member-change publication.
    api.append(api.append_request(pg->next_id<CommandId>(), "70726976617465"));
    const auto ws_revoked = member_ws.read();
    CHECK(ws_revoked.at("op").as_string() == "error");
    CHECK(ws_revoked.at("code").as_string() == "cell.permission_denied");
    member_ws.disconnect();
    WsClient refused_ws;
    refused_ws.connect(api.port);
    refused_ws.subscribe(api.stream, 0);
    const auto refused = refused_ws.read();
    CHECK(refused.at("op").as_string() == "error");
    CHECK(refused.at("code").as_string() == "cell.permission_denied");

    // Replays, conflicts and denied changes must not add ACL facts or message effects.
    const auto final_history = owner_history();
    REQUIRE(final_history.at("facts").as_array().size() == 6);
    CHECK(number(final_history.at("upper_bound")) == 6);
    CHECK(final_history.at("facts").as_array()[1] == readable.at("facts").as_array()[1]);
    CHECK(final_history.at("facts").as_array()[2].at("event").as_string() ==
          self_grant_command.str());
    CHECK(final_history.at("facts").as_array()[4].at("kind").as_string() == "member.changed");
    CHECK(final_history.at("facts").as_array()[4].at("event").as_string() == revoke_command.str());
}
