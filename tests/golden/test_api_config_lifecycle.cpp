#include <oly/api/server.hpp>
#include <oly/api/external_login.hpp>
#include "support/external_jwt.hpp"
#include "support/http_test_server.hpp"
#include <oly/core/bytes.hpp>
#include <oly/core/hash.hpp>
#include <oly/core/ulid.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace net = boost::asio;
namespace http = boost::beast::http;
namespace json = boost::json;
using tcp = net::ip::tcp;
using oly::api::Server;

struct TempRoot {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
                                 ("oly-api-config-lifecycle-" + oly::UlidFactory{}.next().str());
    ~TempRoot() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    oly::api::ServerConfig config() const {
        oly::api::ServerConfig cfg;
        cfg.store_root = path / "seg";
        cfg.snapshot_root = path / "snap";
        cfg.memory_dump_path = path / "memory.bin";
        cfg.session_loops = 1;
        cfg.api_io_threads = 2;
        cfg.platform_owner = oly::PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
        cfg.bootstrap_token = "explicit-test-bootstrap";
        return cfg;
    }
};

http::response<http::string_body> request(uint16_t port, http::verb verb,
                                         std::string target, std::string body = {},
                                         std::string token = "owner") {
    net::io_context io;
    boost::beast::tcp_stream stream(io);
    stream.expires_after(std::chrono::seconds(5));
    stream.connect(tcp::endpoint(net::ip::address_v4::loopback(), port));
    http::request<http::string_body> req(verb, target, 11);
    req.set(http::field::host, "127.0.0.1");
    if (!token.empty()) req.set(http::field::authorization, "Bearer " + token);
    req.set(http::field::content_type, "application/json");
    req.body() = std::move(body);
    req.prepare_payload();
    http::write(stream, req);
    boost::beast::flat_buffer buffer;
    http::response<http::string_body> response;
    http::read(stream, buffer, response);
    return response;
}

json::value get(uint16_t port, const std::string& path) {
    auto response = request(port, http::verb::get, path);
    REQUIRE(response.result_int() == 200);
    return json::parse(response.body());
}

std::vector<std::byte> test_secret() {
    std::vector<std::byte> out(32);
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = std::byte{static_cast<std::uint8_t>(0x40 + i)};
    }
    return out;
}

std::string b64url(const std::string_view text) {
    return oly::to_base64url(std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(text.data()), text.size()));
}

std::string sign_external_assertion(const json::object& header, const json::object& payload,
                                    const std::vector<std::byte>& secret) {
    const std::string head = b64url(json::serialize(header));
    const std::string body = b64url(json::serialize(payload));
    const std::string signing = head + "." + body;
    const auto mac = oly::hmac_sha256(
        secret, std::span<const std::byte>(
                    reinterpret_cast<const std::byte*>(signing.data()), signing.size()));
    return signing + "." + oly::to_base64url(mac);
}

json::object external_claim_set(const std::string& subject, const std::uint64_t now_ms,
                                const std::string& jti, const std::uint64_t ttl_s = 300) {
    const auto now_s = now_ms / 1000;
    return json::object{{"iss", "https://idp.example.test"},
                        {"sub", subject},
                        {"aud", "oly-engine"},
                        {"iat", now_s},
                        {"exp", now_s + ttl_s},
                        {"jti", jti}};
}

json::object hs256_header() {
    return json::object{{"alg", "HS256"}, {"typ", "JWT"}};
}

} // namespace

TEST_CASE("API config mixed invalid patches publish nothing", "[golden][api][config][regression]") {
    TempRoot root;
    auto cfg = root.config();
    auto made = Server::create(cfg);
    REQUIRE(made.has_value());
    auto& server = **made;
    server.auth().register_token("owner", *cfg.platform_owner);
    std::atomic<unsigned> broadcasts{0};
    server.set_gateway_config_sink([&](auto) { ++broadcasts; });
    const auto port = server.start();
    REQUIRE(port.has_value());
    const auto baseline = server.config_snapshot();
    const auto before = get(*port, "/v1/config");
    const auto history = get(*port, "/v1/config/history");
    const auto initial_broadcasts = broadcasts.load();

    // Valid runtime fields must not escape an invalid gateway field, in either key order.
    for (const auto* body : {
             R"({"deadline_ms":3000,"max_tokens":64,"gw_max_inflight":0})",
             R"({"gw_max_inflight":0,"deadline_ms":3000})",
             R"({"tool_cache_capacity":1,"gw_lane_p2":0})",
             R"({"tool_cache_ttl_ms":10,"gw_breaker_window":4097})",
             R"({"max_tokens":64,"gw_breaker_fail_ratio":1.01})",
             R"({"deadline_ms":3000,"gw_breaker_cooldown_ms":600001})",
             R"({"deadline_ms":0,"gw_max_inflight":512})",
             R"({"deadline_ms":3000,"gw_max_switch":65})",
             R"({"deadline_ms":3000,"gw_lane_p0":1.5})",
             R"({"deadline_ms":3000,"gw_breaker_window":18446744073709551615})",
             R"({"deadline_ms":18446744073709551616,"gw_max_inflight":512})",
             R"({"deadline_ms":3000,"unknown_gateway_key":1})"}) {
        INFO(body);
        auto response = request(*port, http::verb::patch, "/v1/config", body);
        CHECK(response.result_int() == 400);
        CHECK(server.config_snapshot() == baseline);
        CHECK(get(*port, "/v1/config") == before);
        CHECK(get(*port, "/v1/config/history") == history);
        CHECK(broadcasts.load() == initial_broadcasts);
    }

    auto response = request(*port, http::verb::patch, "/v1/config",
                            R"({"deadline_ms":3000,"max_tokens":64,"gw_lane_p1":12,"gw_max_inflight":512})");
    REQUIRE(response.result_int() == 200);
    const auto published = json::parse(response.body());
    CHECK(json::value_to<uint64_t>(published.at("revision")) == baseline->revision + 1);
    CHECK(json::value_to<uint64_t>(published.at("runtime").at("deadline_ms")) == 3000);
    CHECK(json::value_to<uint64_t>(published.at("gateway").at("max_inflight")) == 512);
    CHECK(json::value_to<uint64_t>(
              published.at("gateway").at("lane_depth").as_array()[0]) == cfg.gw_lane_depth[0]);
    CHECK(json::value_to<uint64_t>(
              published.at("gateway").at("lane_depth").as_array()[1]) == 12);
    CHECK(json::value_to<std::string>(
              published.at("publication").at("atomic_scope")) == "api_config_snapshot");
    CHECK(broadcasts.load() == initial_broadcasts + 1);
    const auto history_doc = get(*port, "/v1/config/history");
    const auto& entries = history_doc.at("entries").as_array();
    REQUIRE(entries.size() == 2);
    CHECK(entries[0].at("revision") == entries[1].at("revision"));
    const auto revision = server.config_revision();
    CHECK(request(*port, http::verb::patch, "/v1/config", "{}").result_int() == 200);
    CHECK(server.config_revision() == revision);
    server.stop();
}

TEST_CASE("API config readers observe one revision across runtime and gateway", "[golden][api][config][regression]") {
    TempRoot root;
    auto cfg = root.config();
    cfg.gw_max_inflight = cfg.runtime.deadline_ms;
    auto made = Server::create(cfg);
    REQUIRE(made.has_value());
    auto& server = **made;
    std::atomic<bool> failed{false};
    std::atomic<unsigned> finished{0};
    auto writer = [&](std::size_t lane) {
        for (unsigned i = 1; i <= 100; ++i) {
            oly::config::RuntimePatch rt;
            rt.deadline_ms = 1000 + lane * 100 + i;
            Server::GatewayCapsPatch gw;
            gw.max_inflight = *rt.deadline_ms;
            gw.lanes[lane] = i;
            if (!server.apply_config_patch(rt, gw)) failed.store(true);
        }
        ++finished;
    };
    std::jthread a(writer, 0), b(writer, 1);
    while (finished.load() != 2) {
        const auto state = server.config_snapshot();
        if (state->runtime.deadline_ms != state->gateway->max_inflight) failed.store(true);
    }
    a.join();
    b.join();
    CHECK_FALSE(failed.load());
    const auto state = server.config_snapshot();
    CHECK(state->revision == 200);
    CHECK(state->gateway->lane_depth[0] == 100);
    CHECK(state->gateway->lane_depth[1] == 100);
    CHECK(state->gateway->lane_depth[2] == cfg.gw_lane_depth[2]);
}

TEST_CASE("API failed listener startup rolls back and retries", "[golden][api][lifecycle][regression]") {
    const auto failed_endpoint = GENERATE(0, 1, 2); // HTTP, replica RPC, handoff RPC
    CAPTURE(failed_endpoint);
    TempRoot root;
    net::io_context io;
    tcp::acceptor api_slot(io, {net::ip::address_v4::loopback(), 0});
    tcp::acceptor replica_slot(io, {net::ip::address_v4::loopback(), 0});
    tcp::acceptor handoff_slot(io, {net::ip::address_v4::loopback(), 0});
    auto cfg = root.config();
    cfg.port = api_slot.local_endpoint().port();
    cfg.replica_listen = true;
    cfg.replica_listen_port = replica_slot.local_endpoint().port();
    cfg.handoff_listen = true;
    cfg.handoff_listen_port = handoff_slot.local_endpoint().port();
    if (failed_endpoint != 0) api_slot.close();
    if (failed_endpoint != 1) replica_slot.close();
    if (failed_endpoint != 2) handoff_slot.close();
    auto made = Server::create(cfg);
    REQUIRE(made.has_value());
    auto& server = **made;
    server.auth().register_token("owner", *cfg.platform_owner);
    CHECK(server.live());
    CHECK_FALSE(server.ready());
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        CHECK_FALSE(server.start().has_value());
        CHECK_FALSE(server.ready());
        CHECK(server.live());
        CHECK(server.replica_port() == 0);
        CHECK(server.handoff_port() == 0);
        // A later failed endpoint must release the earlier listeners as well.
        if (failed_endpoint != 0) {
            tcp::acceptor probe(io, {net::ip::address_v4::loopback(), cfg.port});
            CHECK(probe.is_open());
        }
        if (failed_endpoint == 2) {
            tcp::acceptor probe(io, {net::ip::address_v4::loopback(), cfg.replica_listen_port});
            CHECK(probe.is_open());
        }
    }
    if (api_slot.is_open()) api_slot.close();
    if (replica_slot.is_open()) replica_slot.close();
    if (handoff_slot.is_open()) handoff_slot.close();
    const auto started = server.start();
    REQUIRE(started.has_value());
    CHECK(*started == cfg.port);
    CHECK(server.ready());
    REQUIRE(server.start().has_value());
    CHECK(*server.start() == *started);
    CHECK(server.replica_port() == cfg.replica_listen_port);
    CHECK(server.handoff_port() == cfg.handoff_listen_port);
    CHECK(request(*started, http::verb::get, "/v1/health/live").result_int() == 200);
    CHECK(request(*started, http::verb::get, "/v1/health/ready").result_int() == 200);
    CHECK(request(*started, http::verb::get, "/v1/health/live", {}, "").result_int() == 401);
    const auto outsider = oly::PrincipalId::from_bytes(oly::UlidFactory{}.next().bytes());
    server.auth().register_token("outsider", outsider);
    server.auth().register_service_token("limited-owner", *cfg.platform_owner, oly::api::kScopeRead);
    CHECK(request(*started, http::verb::get, "/v1/health/ready", {}, "outsider").result_int() == 403);
    CHECK(request(*started, http::verb::get, "/v1/health/ready", {}, "limited-owner").result_int() == 403);
    server.stop();
    server.stop();
    CHECK_FALSE(server.ready());
    CHECK_FALSE(server.live());
    CHECK_FALSE(server.start().has_value());
    CHECK(server.replica_port() == 0);
    CHECK(server.handoff_port() == 0);
    tcp::acceptor released(io, {net::ip::address_v4::loopback(), cfg.port});
    CHECK(released.is_open());
}

TEST_CASE("API health readiness aggregates assembled probes", "[golden][api][lifecycle][health]") {
    TempRoot root;
    auto cfg = root.config();
    std::atomic<bool> probe_ok{true};
    std::atomic<bool> probe_throw{false};
    std::atomic<int> probe_calls{0};
    cfg.readiness_probes.push_back(oly::api::ReadinessProbe{
        "storage", [&]() -> oly::api::ReadinessProbeResult {
            ++probe_calls;
            if (probe_throw.load()) throw std::runtime_error("probe failure");
            if (!probe_ok.load()) return {false, "storage.unavailable"};
            return {};
        }});
    auto made = Server::create(cfg);
    REQUIRE(made.has_value());
    auto& server = **made;
    server.auth().register_token("owner", *cfg.platform_owner);

    // Before start the local component is not ready and no probe is consulted.
    const auto before = server.readiness();
    CHECK_FALSE(before.ready);
    CHECK(before.live);
    REQUIRE(before.components.size() == 3);
    CHECK(before.components[0].name == "local");
    CHECK_FALSE(before.components[0].ok);
    CHECK(before.components[0].reason == "api.not_started");
    CHECK(before.components[1].name == "write_lease");
    CHECK(before.components[1].ok);
    CHECK(before.components[2].name == "storage");
    CHECK(before.components[2].ok);
    // Diagnostics consult every assembled probe even before the local server starts.
    CHECK(probe_calls.load() == 1);

    const auto started = server.start();
    REQUIRE(started.has_value());
    auto response = request(*started, http::verb::get, "/v1/health/ready");
    REQUIRE(response.result_int() == 200);
    auto body = json::parse(response.body());
    CHECK(body.at("check").as_string() == "ready");
    CHECK(body.at("ok").as_bool());
    REQUIRE(body.at("components").as_array().size() == 3);
    CHECK(body.at("components").as_array()[0].at("name").as_string() == "local");
    CHECK(body.at("components").as_array()[1].at("name").as_string() == "write_lease");
    CHECK(body.at("components").as_array()[2].at("name").as_string() == "storage");
    CHECK(body.at("components").as_array()[2].at("ok").as_bool());

    probe_ok.store(false);
    response = request(*started, http::verb::get, "/v1/health/ready");
    CHECK(response.result_int() == 503);
    body = json::parse(response.body());
    CHECK_FALSE(body.at("ok").as_bool());
    CHECK_FALSE(body.at("components").as_array()[2].at("ok").as_bool());
    CHECK(body.at("components").as_array()[2].at("reason").as_string() ==
          "storage.unavailable");
    // Liveness stays independent from dependency readiness.
    CHECK(request(*started, http::verb::get, "/v1/health/live").result_int() == 200);

    probe_throw.store(true);
    response = request(*started, http::verb::get, "/v1/health/ready");
    CHECK(response.result_int() == 503);
    body = json::parse(response.body());
    CHECK(body.at("components").as_array()[2].at("reason").as_string() ==
          "api.readiness_probe_threw");
    probe_throw.store(false);
    probe_ok.store(true);
    CHECK(request(*started, http::verb::get, "/v1/health/ready").result_int() == 200);

    server.stop();
    const auto after = server.readiness();
    CHECK_FALSE(after.ready);
    CHECK_FALSE(after.live);
    CHECK(after.components[0].ok == false);
    CHECK(after.components[0].reason == "api.stopped");
}

TEST_CASE("API bootstraps an explicit platform owner only on empty identity state",
          "[golden][api][lifecycle][bootstrap]") {
    TempRoot root;
    auto cfg = root.config();
    cfg.bootstrap_platform_owner = true;
    auto made = Server::create(cfg);
    REQUIRE(made.has_value());
    auto& server = **made;
    CHECK(server.registry().principal(*cfg.platform_owner) == nullptr);
    const auto port = server.start();
    REQUIRE(port.has_value());
    REQUIRE(server.registry().principal(*cfg.platform_owner) != nullptr);

    // The pre-shared bootstrap token only mints the initial owner token; it is not a
    // general bearer credential.
    CHECK(request(*port, http::verb::get, "/v1/health/live", {}, cfg.bootstrap_token)
              .result_int() == 401);
    auto minted = request(*port, http::verb::post, "/v1/auth/tokens",
                          R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})",
                          cfg.bootstrap_token);
    REQUIRE(minted.result_int() == 200);
    const auto token = json::value_to<std::string>(json::parse(minted.body()).at("token"));
    CHECK(request(*port, http::verb::get, "/v1/health/live", {}, token).result_int() == 200);
    CHECK(request(*port, http::verb::get, "/v1/health/ready", {}, token).result_int() == 200);
    CHECK(request(*port, http::verb::get, "/v1/health/ready", {}, "dev-root").result_int() == 401);
    server.stop();

    // The same bootstrap path works with the shared session journal assembled.
    TempRoot journal_root;
    auto journal_cfg = journal_root.config();
    journal_cfg.shared_session_journal = true;
    journal_cfg.durable_message_receipts = true;
    journal_cfg.bootstrap_platform_owner = true;
    {
        auto journal_made = Server::create(journal_cfg);
        REQUIRE(journal_made.has_value());
        auto& journal_server = **journal_made;
        const auto journal_port = journal_server.start();
        REQUIRE(journal_port.has_value());
        auto journal_minted = request(*journal_port, http::verb::post, "/v1/auth/tokens",
                                      R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})",
                                      journal_cfg.bootstrap_token);
        CHECK(journal_minted.result_int() == 200);
        journal_server.stop();
    }
    auto journal_restart = Server::create(journal_cfg);
    REQUIRE(journal_restart.has_value());
    auto& journal_reopened = **journal_restart;
    const auto journal_port2 = journal_reopened.start();
    REQUIRE(journal_port2.has_value());
    CHECK(journal_reopened.registry().principal(*journal_cfg.platform_owner) != nullptr);
    journal_reopened.stop();

    // Existing identity state without the configured owner fails closed instead of
    // attaching prior work to a new owner.
    TempRoot foreign_root;
    auto foreign_cfg = foreign_root.config();
    foreign_cfg.bootstrap_platform_owner = true;
    auto foreign = Server::create(foreign_cfg);
    REQUIRE(foreign.has_value());
    auto& foreign_server = **foreign;
    oly::domain::Principal other;
    other.id = other.owner =
        oly::PrincipalId::from_bytes(oly::UlidFactory{}.next().bytes());
    REQUIRE(foreign_server.registry().add_principal(other).has_value());
    const auto failed = foreign_server.start();
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().code == "identity.platform_owner_missing");
}

TEST_CASE("API metrics export bounded prometheus text behind owner admin scope",
          "[golden][api][lifecycle][metrics]") {
    TempRoot root;
    auto cfg = root.config();
    auto made = Server::create(cfg);
    REQUIRE(made.has_value());
    auto& server = **made;
    server.auth().register_token("owner", *cfg.platform_owner);
    auto extra = server.metrics().add_counter("oly_test_external_total", "test counter");
    REQUIRE(extra.has_value());
    (*extra)->increment(3);

    const auto started = server.start();
    REQUIRE(started.has_value());

    auto response = request(*started, http::verb::get, "/v1/metrics");
    REQUIRE(response.result_int() == 200);
    CHECK(response[http::field::content_type].starts_with(
        "text/plain; version=0.0.4; charset=utf-8"));
    const std::string first = response.body();
    CHECK(first.find("# TYPE oly_http_requests_total counter\n") != std::string::npos);
    CHECK(first.find("oly_http_requests_total 1\n") != std::string::npos);
    CHECK(first.find("oly_http_responses_total{class=\"2xx\"}") != std::string::npos);
    CHECK(first.find("oly_server_live 1\n") != std::string::npos);
    CHECK(first.find("oly_server_ready 1\n") != std::string::npos);
    CHECK(first.find("oly_config_revision 0\n") != std::string::npos);
    CHECK(first.find("oly_receipt_committed 0\n") != std::string::npos);
    CHECK(first.find("oly_test_external_total 3\n") != std::string::npos);
    CHECK(first.find("# TYPE oly_http_request_duration_seconds histogram\n") !=
          std::string::npos);
    CHECK(first.find("oly_http_request_duration_seconds_bucket{le=\"+Inf\"} ") !=
          std::string::npos);
    CHECK(first.find("oly_http_request_duration_seconds_count 0\n") != std::string::npos);
    CHECK(first.find("explicit-test-bootstrap") == std::string::npos);

    // The metrics scrape itself is counted as a request; its response class is
    // observable on the next scrape.
    response = request(*started, http::verb::get, "/v1/metrics");
    REQUIRE(response.result_int() == 200);
    CHECK(response.body().find("oly_http_requests_total 2\n") != std::string::npos);
    CHECK(response.body().find("oly_http_responses_total{class=\"2xx\"} 1\n") !=
          std::string::npos);
    CHECK(response.body().find("oly_http_request_duration_seconds_count 1\n") !=
          std::string::npos);
    CHECK(response.body().find("oly_http_request_duration_seconds_sum ") !=
          std::string::npos);

    auto unknown = request(*started, http::verb::get, "/v1/does-not-exist");
    CHECK(unknown.result_int() == 404);
    response = request(*started, http::verb::get, "/v1/metrics");
    CHECK(response.body().find("oly_http_responses_total{class=\"4xx\"} 1\n") !=
          std::string::npos);

    // Owner-only + admin scope, matching the health diagnostics guard.
    CHECK(request(*started, http::verb::get, "/v1/metrics", {}, "").result_int() == 401);
    const auto outsider = oly::PrincipalId::from_bytes(oly::UlidFactory{}.next().bytes());
    server.auth().register_token("outsider", outsider);
    server.auth().register_service_token("limited-owner", *cfg.platform_owner,
                                         oly::api::kScopeRead);
    CHECK(request(*started, http::verb::get, "/v1/metrics", {}, "outsider").result_int() ==
          403);
    CHECK(request(*started, http::verb::get, "/v1/metrics", {}, "limited-owner").result_int() ==
          403);
    server.stop();
}

TEST_CASE("API credentials persist across restart with expiry and revocation",
          "[golden][api][lifecycle][auth]") {
    TempRoot root;
    auto cfg = root.config();
    cfg.credentials_file = root.path / "credentials" / "credentials.v1.json";
    cfg.bootstrap_token = "explicit-test-bootstrap";
    std::atomic<std::uint64_t> now_ms{1'700'000'000'000ull};
    cfg.wall_clock_ms = [&now_ms] { return now_ms.load(); };
    cfg.api_token_ttl_ms = 10'000;
    cfg.api_credential_capacity = 8;
    const auto owner = *cfg.platform_owner;
    const auto persona_id =
        oly::PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
    const std::string bootstrap = cfg.bootstrap_token;

    std::string owner_token;
    std::string short_token;
    std::string short_digest;
    std::string service_token;
    std::string service_digest;
    std::string persona_token;
    {
        auto made = Server::create(cfg);
        REQUIRE(made.has_value());
        auto& server = **made;
        oly::domain::Principal root_principal;
        root_principal.id = owner;
        root_principal.owner = owner;
        root_principal.kind = oly::domain::PrincipalKind::User;
        REQUIRE(server.registry().add_principal(root_principal).has_value());
        oly::domain::Principal persona;
        persona.id = persona_id;
        persona.owner = owner;
        persona.kind = oly::domain::PrincipalKind::Persona;
        REQUIRE(server.registry().add_principal(persona).has_value());
        server.identity_shard().publish_now();
        // A fresh durable store is pre-created so an unwritable path fails at startup.
        REQUIRE(std::filesystem::exists(cfg.credentials_file));
        const auto port = server.start();
        REQUIRE(port.has_value());

        // Short-lived owner token via the bootstrap credential.
        auto res = request(*port, http::verb::post, "/v1/auth/tokens",
                           R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","ttl_ms":1500})",
                           bootstrap);
        REQUIRE(res.result_int() == 200);
        auto body = json::parse(res.body());
        short_token = json::value_to<std::string>(body.at("token"));
        short_digest = json::value_to<std::string>(body.at("digest"));
        CHECK(short_token.starts_with("tok-"));
        CHECK(short_digest.size() == 64);
        CHECK(json::value_to<std::string>(body.at("kind")) == "user");
        CHECK(body.at("scopes").as_array().size() == 3);
        CHECK(body.at("created_at_ms").to_number<std::uint64_t>() == now_ms.load());
        CHECK(body.at("expires_at_ms").to_number<std::uint64_t>() == now_ms.load() + 1500);
        CHECK(json::value_to<std::string>(body.at("state")) == "active");
        CHECK(body.at("revoked_at_ms").is_null());

        // Default TTL from ServerConfig applies when ttl_ms is omitted.
        res = request(*port, http::verb::post, "/v1/auth/tokens",
                      R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})", bootstrap);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        owner_token = json::value_to<std::string>(body.at("token"));
        CHECK(body.at("expires_at_ms").to_number<std::uint64_t>() == now_ms.load() + 10'000);

        // Invalid ttl values are rejected before any record is stored.
        for (const auto* bad_body :
             {R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","ttl_ms":-1})",
              R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","ttl_ms":"soon"})",
              R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","ttl_ms":2592000001})"}) {
            auto bad = request(*port, http::verb::post, "/v1/auth/tokens", bad_body, bootstrap);
            CHECK(bad.result_int() == 400);
            CHECK(bad.body().find("validation_failed") != std::string::npos);
        }

        // Service token minted by the owner human token (read-only scope).
        res = request(*port, http::verb::post, "/v1/auth/service-tokens",
                      R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FBW","scopes":["read"],"ttl_ms":10000})",
                      owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        service_token = json::value_to<std::string>(body.at("token"));
        service_digest = json::value_to<std::string>(body.at("digest"));
        CHECK(service_token.starts_with("svc-"));
        CHECK(json::value_to<std::string>(body.at("kind")) == "service");
        REQUIRE(body.at("scopes").as_array().size() == 1);
        CHECK(json::value_to<std::string>(body.at("scopes").as_array()[0]) == "read");

        CHECK(request(*port, http::verb::get, "/v1/me", {}, short_token).result_int() == 200);
        CHECK(request(*port, http::verb::get, "/v1/me", {}, service_token).result_int() == 200);

        // Credential listing shows metadata only, sorted by digest, never plaintext.
        res = request(*port, http::verb::get, "/v1/auth/tokens", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 3);
        REQUIRE(body.at("tokens").as_array().size() == 3);
        CHECK(res.body().find(short_token) == std::string::npos);
        CHECK(res.body().find(owner_token) == std::string::npos);
        CHECK(res.body().find(service_token) == std::string::npos);
        for (const auto& row : body.at("tokens").as_array()) {
            CHECK_FALSE(row.as_object().contains("token"));
            CHECK(json::value_to<std::string>(row.at("state")) == "active");
        }
        CHECK(body.at("tokens").as_array()[0].at("digest").as_string() <
              body.at("tokens").as_array()[1].at("digest").as_string());
        CHECK_FALSE(body.at("truncated").as_bool());

        // Bounded keyset pagination by digest and lifecycle-state filtering.
        const std::string digest0 =
            json::value_to<std::string>(body.at("tokens").as_array()[0].at("digest"));
        const std::string digest1 =
            json::value_to<std::string>(body.at("tokens").as_array()[1].at("digest"));
        const std::string digest2 =
            json::value_to<std::string>(body.at("tokens").as_array()[2].at("digest"));
        auto page_res = request(*port, http::verb::get, "/v1/auth/tokens?limit=2", {},
                                owner_token);
        REQUIRE(page_res.result_int() == 200);
        auto page_body = json::parse(page_res.body());
        CHECK(page_body.at("count").to_number<std::uint64_t>() == 2);
        REQUIRE(page_body.at("tokens").as_array().size() == 2);
        CHECK(page_body.at("truncated").as_bool());
        CHECK(json::value_to<std::string>(page_body.at("tokens").as_array()[0].at("digest")) ==
              digest0);
        CHECK(json::value_to<std::string>(page_body.at("tokens").as_array()[1].at("digest")) ==
              digest1);
        page_res = request(*port, http::verb::get,
                           "/v1/auth/tokens?limit=2&after_digest=" + digest1, {}, owner_token);
        REQUIRE(page_res.result_int() == 200);
        page_body = json::parse(page_res.body());
        CHECK(page_body.at("count").to_number<std::uint64_t>() == 1);
        CHECK_FALSE(page_body.at("truncated").as_bool());
        CHECK(json::value_to<std::string>(page_body.at("tokens").as_array()[0].at("digest")) ==
              digest2);
        page_res = request(*port, http::verb::get,
                           "/v1/auth/tokens?limit=1&after_digest=" + digest2, {},
                           owner_token);
        REQUIRE(page_res.result_int() == 200);
        page_body = json::parse(page_res.body());
        CHECK(page_body.at("count").to_number<std::uint64_t>() == 0);
        CHECK_FALSE(page_body.at("truncated").as_bool());
        page_res = request(*port, http::verb::get, "/v1/auth/tokens?state=active", {},
                           owner_token);
        REQUIRE(page_res.result_int() == 200);
        page_body = json::parse(page_res.body());
        CHECK(page_body.at("count").to_number<std::uint64_t>() == 3);
        CHECK_FALSE(page_body.at("truncated").as_bool());
        for (const auto* bad_target :
             {"/v1/auth/tokens?limit=0",
              "/v1/auth/tokens?limit=257",
              "/v1/auth/tokens?limit=abc",
              "/v1/auth/tokens?state=unknown",
              "/v1/auth/tokens?state=",
              "/v1/auth/tokens?after_digest=xyz",
              "/v1/auth/tokens?after_digest=",
              "/v1/auth/tokens?after_digest=0000000000000000000000000000000000000000000000000000000000000000"}) {
            page_res = request(*port, http::verb::get, bad_target, {}, owner_token);
            CHECK(page_res.result_int() == 400);
            CHECK(page_res.body().find("validation_failed") != std::string::npos);
        }

        // The on-disk snapshot stores SHA-256 digests and metadata only.
        {
            std::ifstream in(cfg.credentials_file, std::ios::binary);
            const std::string file_text((std::istreambuf_iterator<char>(in)),
                                        std::istreambuf_iterator<char>());
            CHECK(file_text.find(short_token) == std::string::npos);
            CHECK(file_text.find(owner_token) == std::string::npos);
            CHECK(file_text.find(service_token) == std::string::npos);
            CHECK(file_text.find(bootstrap) == std::string::npos);
            CHECK(file_text.find(short_digest) != std::string::npos);
            CHECK(file_text.find(service_digest) != std::string::npos);
        }

        // Advance the wall clock past the short token's expiry.
        now_ms.fetch_add(1500);
        CHECK(request(*port, http::verb::get, "/v1/me", {}, short_token).result_int() == 401);
        CHECK(request(*port, http::verb::get, "/v1/me", {}, owner_token).result_int() == 200);

        res = request(*port, http::verb::get, "/v1/auth/tokens", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        bool saw_expired = false;
        bool saw_service_active = false;
        for (const auto& row : body.at("tokens").as_array()) {
            if (json::value_to<std::string>(row.at("digest")) == short_digest) {
                CHECK(json::value_to<std::string>(row.at("state")) == "expired");
                saw_expired = true;
            }
            if (json::value_to<std::string>(row.at("digest")) == service_digest) {
                CHECK(json::value_to<std::string>(row.at("state")) == "active");
                saw_service_active = true;
            }
        }
        CHECK(saw_expired);
        CHECK(saw_service_active);
        CHECK_FALSE(body.at("truncated").as_bool());
        res = request(*port, http::verb::get, "/v1/auth/tokens?state=expired", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 1);
        CHECK(json::value_to<std::string>(body.at("tokens").as_array()[0].at("digest")) ==
              short_digest);
        CHECK_FALSE(body.at("truncated").as_bool());
        res = request(*port, http::verb::get, "/v1/auth/tokens?state=active", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 2);
        res = request(*port, http::verb::get, "/v1/auth/tokens?state=revoked", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 0);
        res = request(*port, http::verb::get, "/v1/auth/tokens?state=all", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 3);

        // Metrics expose bounded credential lifecycle counts.
        res = request(*port, http::verb::get, "/v1/metrics", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        CHECK(res.body().find("oly_api_credentials 3\n") != std::string::npos);
        CHECK(res.body().find("oly_api_credentials_active 2\n") != std::string::npos);
        CHECK(res.body().find("oly_api_credentials_expired 1\n") != std::string::npos);
        CHECK(res.body().find("oly_api_credentials_revoked 0\n") != std::string::npos);

        // Owner revokes the service token by digest; the call is idempotent.
        res = request(*port, http::verb::post,
                      "/v1/auth/tokens/" + service_digest + "/revoke", "{}", owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK_FALSE(body.at("already_revoked").as_bool());
        CHECK(body.at("revoked_at_ms").to_number<std::uint64_t>() == now_ms.load());
        CHECK(request(*port, http::verb::get, "/v1/me", {}, service_token).result_int() == 401);
        res = request(*port, http::verb::post,
                      "/v1/auth/tokens/" + service_digest + "/revoke", "{}", owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("already_revoked").as_bool());
        CHECK(body.at("revoked_at_ms").to_number<std::uint64_t>() == now_ms.load());
        res = request(*port, http::verb::get, "/v1/auth/tokens?state=revoked", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 1);
        CHECK(json::value_to<std::string>(body.at("tokens").as_array()[0].at("digest")) ==
              service_digest);
        res = request(*port, http::verb::get, "/v1/auth/tokens?state=active", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 1);
        CHECK(json::value_to<std::string>(body.at("tokens").as_array()[0].at("digest")) !=
              service_digest);
        CHECK(request(*port, http::verb::post, "/v1/auth/tokens/not-a-digest/revoke", "{}",
                      owner_token)
                  .result_int() == 400);
        CHECK(request(*port, http::verb::post, "/v1/auth/tokens/" +
                      std::string(64, '0') + "/revoke", "{}", owner_token)
                  .result_int() == 404);

        // A non-owner human token cannot list or revoke credentials.
        res = request(*port, http::verb::post, "/v1/auth/tokens",
                      R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FBW","ttl_ms":10000})",
                      bootstrap);
        REQUIRE(res.result_int() == 200);
        persona_token = json::value_to<std::string>(json::parse(res.body()).at("token"));
        CHECK(request(*port, http::verb::get, "/v1/auth/tokens", {}, persona_token)
                  .result_int() == 403);
        CHECK(request(*port, http::verb::post, "/v1/auth/tokens/" + service_digest + "/revoke",
                      "{}", persona_token)
                  .result_int() == 403);
        CHECK(request(*port, http::verb::get, "/v1/me", {}, persona_token).result_int() == 200);

        // Self-revocation works for any active bearer and denies further requests.
        res = request(*port, http::verb::post, "/v1/auth/revoke", "{}", persona_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("revoked").as_bool());
        CHECK(request(*port, http::verb::get, "/v1/me", {}, persona_token).result_int() == 401);
        server.stop();
    }

    // Restart from the same storage: persisted active tokens keep working while
    // expired and revoked ones stay denied; the table reflects the saved snapshot.
    {
        auto made = Server::create(cfg);
        REQUIRE(made.has_value());
        auto& server = **made;
        const auto port = server.start();
        REQUIRE(port.has_value());
        CHECK(request(*port, http::verb::get, "/v1/me", {}, owner_token).result_int() == 200);
        CHECK(request(*port, http::verb::get, "/v1/me", {}, short_token).result_int() == 401);
        CHECK(request(*port, http::verb::get, "/v1/me", {}, service_token).result_int() == 401);
        CHECK(request(*port, http::verb::get, "/v1/me", {}, persona_token).result_int() == 401);

        auto res = request(*port, http::verb::get, "/v1/auth/tokens", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        const auto body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 4);
        std::size_t active = 0;
        std::size_t expired = 0;
        std::size_t revoked = 0;
        for (const auto& row : body.at("tokens").as_array()) {
            const auto state = json::value_to<std::string>(row.at("state"));
            if (state == "active") ++active;
            if (state == "expired") ++expired;
            if (state == "revoked") ++revoked;
        }
        CHECK(active == 1);
        CHECK(expired == 1);
        CHECK(revoked == 2);
        server.stop();
    }

    // A corrupt snapshot fails closed at startup instead of silently dropping
    // revocation/expiry records.
    {
        TempRoot broken_root;
        auto broken_cfg = broken_root.config();
        broken_cfg.credentials_file = broken_root.path / "credentials.v1.json";
        std::filesystem::create_directories(broken_root.path);
        std::ofstream out(broken_cfg.credentials_file, std::ios::binary | std::ios::trunc);
        out << "{not-json";
        out.close();
        auto made = Server::create(broken_cfg);
        REQUIRE_FALSE(made.has_value());
        CHECK(made.error().code == "api.credentials_corrupt");
    }

    // Capacity yields only expired/revoked rows; active rows always occupy a slot.
    {
        TempRoot cap_root;
        auto cap_cfg = cap_root.config();
        cap_cfg.credentials_file = cap_root.path / "credentials.v1.json";
        cap_cfg.api_credential_capacity = 2;
        std::atomic<std::uint64_t> cap_now{1'700'100'000'000ull};
        cap_cfg.wall_clock_ms = [&cap_now] { return cap_now.load(); };
        auto made = Server::create(cap_cfg);
        REQUIRE(made.has_value());
        auto& server = **made;
        oly::domain::Principal root_principal;
        root_principal.id = *cap_cfg.platform_owner;
        root_principal.owner = *cap_cfg.platform_owner;
        root_principal.kind = oly::domain::PrincipalKind::User;
        REQUIRE(server.registry().add_principal(root_principal).has_value());
        server.identity_shard().publish_now();
        const auto port = server.start();
        REQUIRE(port.has_value());
        auto res = request(*port, http::verb::post, "/v1/auth/tokens",
                           R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","ttl_ms":1000})",
                           cap_cfg.bootstrap_token);
        REQUIRE(res.result_int() == 200);
        res = request(*port, http::verb::post, "/v1/auth/tokens",
                      R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","ttl_ms":10000})",
                      cap_cfg.bootstrap_token);
        REQUIRE(res.result_int() == 200);
        res = request(*port, http::verb::post, "/v1/auth/tokens",
                      R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})",
                      cap_cfg.bootstrap_token);
        REQUIRE(res.result_int() == 429);
        CHECK(res.body().find("auth.credential_capacity") != std::string::npos);
        // Advancing past the first token's expiry lets inactive rows be pruned.
        cap_now.fetch_add(2000);
        res = request(*port, http::verb::post, "/v1/auth/tokens",
                      R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","ttl_ms":10000})",
                      cap_cfg.bootstrap_token);
        REQUIRE(res.result_int() == 200);
        server.stop();
    }
}

TEST_CASE("API external identities bind, exchange signed assertions and persist",
          "[golden][api][lifecycle][external_identity]") {
    TempRoot root;
    auto cfg = root.config();
    cfg.bootstrap_platform_owner = true;
    cfg.credentials_file = root.path / "credentials" / "credentials.v1.json";
    cfg.external_identities_file = root.path / "identities" / "external_identities.v1.json";
    cfg.external_issuers.push_back(
        oly::api::ExternalIssuer{"https://idp.example.test", "oly-engine", test_secret()});
    cfg.api_token_ttl_ms = 60'000;
    std::atomic<std::uint64_t> now_ms{1'700'000'000'000ull};
    cfg.wall_clock_ms = [&now_ms] { return now_ms.load(); };
    const auto owner = *cfg.platform_owner;
    const std::string bootstrap = cfg.bootstrap_token;

    std::string owner_token;
    std::string external_token;
    std::string auto_principal_text;
    {
        auto made = Server::create(cfg);
        REQUIRE(made.has_value());
        auto& server = **made;
        // A fresh durable store is pre-created before start.
        REQUIRE(std::filesystem::exists(cfg.external_identities_file));
        const auto port = server.start();
        REQUIRE(port.has_value());
        REQUIRE(server.registry().principal(owner) != nullptr);

        auto res = request(*port, http::verb::post, "/v1/auth/tokens",
                           R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","ttl_ms":0})",
                           bootstrap);
        REQUIRE(res.result_int() == 200);
        owner_token = json::value_to<std::string>(json::parse(res.body()).at("token"));

        // Management routes require a human platform-owner token.
        CHECK(request(*port, http::verb::get, "/v1/auth/external/identities", {}, "")
                  .result_int() == 401);
        res = request(*port, http::verb::get, "/v1/auth/external/identities", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        CHECK(json::parse(res.body()).at("count").to_number<std::uint64_t>() == 0);

        // Validation errors are stable and echo no inputs.
        for (const auto& entry :
             {std::pair<const char*, const char*>{
                  R"({"issuer":"bad issuer","subject":"a"})",
                  "external_identity.issuer_invalid"},
              std::pair<const char*, const char*>{
                  R"({"issuer":"https://idp.example.test","subject":""})",
                  "external_identity.subject_invalid"},
              std::pair<const char*, const char*>{
                  R"({"issuer":"https://idp.example.test","subject":"a","principal_id":"nope"})",
                  "validation_failed"},
              std::pair<const char*, const char*>{
                  R"({"issuer":"https://idp.example.test","subject":"a","principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FBW"})",
                  "not_found"}}) {
            res = request(*port, http::verb::post, "/v1/auth/external/identities",
                          entry.first, owner_token);
            INFO(entry.first);
            CHECK(res.result_int() / 100 == 4);
            CHECK(res.body().find(entry.second) != std::string::npos);
        }

        // Bind the platform owner as an existing human principal (idempotent).
        res = request(*port, http::verb::post, "/v1/auth/external/identities",
                      R"({"issuer":"https://idp.example.test","subject":"owner-ext","principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})",
                      owner_token);
        REQUIRE(res.result_int() == 200);
        auto body = json::parse(res.body());
        CHECK(body.at("created").as_bool());
        CHECK_FALSE(body.at("principal_created").as_bool());
        CHECK(json::value_to<std::string>(body.at("state")) == "bound");
        res = request(*port, http::verb::post, "/v1/auth/external/identities",
                      R"({"issuer":"https://idp.example.test","subject":"owner-ext"})",
                      owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK_FALSE(body.at("created").as_bool());
        CHECK(json::value_to<std::string>(body.at("principal_id")) == owner.str());
        // Conflict: same pair bound to another principal (checked before existence).
        res = request(*port, http::verb::post, "/v1/auth/external/identities",
                      R"({"issuer":"https://idp.example.test","subject":"owner-ext","principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FBW"})",
                      owner_token);
        CHECK(res.result_int() == 409);
        CHECK(res.body().find("external_identity.conflict") != std::string::npos);

        // Auto-provision a fresh human principal; provisioning is asynchronous
        // (202 provisioning) and the binding must not mint while it is pending.
        res = request(*port, http::verb::post, "/v1/auth/external/identities",
                      R"({"issuer":"https://idp.example.test","subject":"alice"})",
                      owner_token);
        REQUIRE(res.result_int() == 202);
        body = json::parse(res.body());
        CHECK(body.at("created").as_bool());
        CHECK(body.at("principal_created").as_bool());
        CHECK(json::value_to<std::string>(body.at("state")) == "provisioning");
        auto_principal_text = json::value_to<std::string>(body.at("principal_id"));
        const auto auto_principal =
            oly::PrincipalId::from_string(auto_principal_text).value();
        for (int i = 0; i < 400 && server.identity_shard().snapshot()->principal(auto_principal) == nullptr;
             ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(server.identity_shard().snapshot()->principal(auto_principal) != nullptr);
        CHECK(server.identity_shard().snapshot()->principal(auto_principal)->kind ==
              oly::domain::PrincipalKind::User);
        // Service tokens (even read-scoped, bound to a human principal) cannot manage mappings.
        res = request(*port, http::verb::post, "/v1/auth/service-tokens",
                      json::serialize(json::object{{"principal_id", auto_principal_text},
                                                   {"scopes", json::array{"read"}}}),
                      owner_token);
        REQUIRE(res.result_int() == 200);
        const auto read_service =
            json::value_to<std::string>(json::parse(res.body()).at("token"));
        CHECK(request(*port, http::verb::get, "/v1/auth/external/identities", {},
                      read_service)
                  .result_int() == 403);

        // Exchange requires verification before mapping: unknown/unmapped and bad
        // assertions are rejected with stable codes.
        const auto secret = test_secret();
        const auto assertion_for = [&](json::object claims, const std::vector<std::byte>& key) {
            return sign_external_assertion(hs256_header(), claims, key);
        };
        auto exchange = [&](const std::string& assertion) {
            return request(*port, http::verb::post, "/v1/auth/external/exchange",
                           json::serialize(json::object{{"assertion", assertion}}));
        };
        res = exchange(assertion_for(external_claim_set("nobody", now_ms.load(), "j0"), secret));
        CHECK(res.result_int() == 403);
        CHECK(res.body().find("auth.external_identity_unmapped") != std::string::npos);
        res = exchange(assertion_for(external_claim_set("alice", now_ms.load(), "j1"),
                                     std::vector<std::byte>(32, std::byte{0x7f})));
        CHECK(res.result_int() == 401);
        CHECK(res.body().find("external_assertion.signature_invalid") != std::string::npos);
        auto bad_claims = external_claim_set("alice", now_ms.load(), "j2");
        bad_claims["aud"] = "another-service";
        res = exchange(assertion_for(bad_claims, secret));
        CHECK(res.result_int() == 401);
        CHECK(res.body().find("external_assertion.audience_mismatch") != std::string::npos);
        res = exchange(assertion_for(external_claim_set("alice", now_ms.load(), "j3", 0), secret));
        CHECK(res.result_int() == 401);
        CHECK(res.body().find("external_assertion.expired") != std::string::npos);

        // Valid exchange minted for the auto-provisioned principal.
        res = exchange(assertion_for(external_claim_set("alice", now_ms.load(), "j4"), secret));
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        external_token = json::value_to<std::string>(body.at("token"));
        CHECK(external_token.starts_with("tok-"));
        CHECK(json::value_to<std::string>(body.at("principal_id")) == auto_principal_text);
        CHECK(json::value_to<std::string>(body.at("issuer")) == "https://idp.example.test");
        CHECK(json::value_to<std::string>(body.at("subject")) == "alice");
        CHECK(body.at("expires_at_ms").to_number<std::uint64_t>() == now_ms.load() + 60'000);
        CHECK(request(*port, http::verb::get, "/v1/me", {}, external_token).result_int() == 200);
        // Same jti replay is rejected even with a fresh valid signature.
        res = exchange(assertion_for(external_claim_set("alice", now_ms.load(), "j4"), secret));
        CHECK(res.result_int() == 401);
        CHECK(res.body().find("external_assertion.replay") != std::string::npos);
        // An explicit-token refusal: step the clock past the minted token TTL.
        now_ms.fetch_add(60'000);
        CHECK(request(*port, http::verb::get, "/v1/me", {}, external_token).result_int() == 401);
        res = exchange(assertion_for(external_claim_set("alice", now_ms.load(), "j5"), secret));
        REQUIRE(res.result_int() == 200);
        external_token = json::value_to<std::string>(json::parse(res.body()).at("token"));

        // Owner-bound identity also exchanges; ttl_ms in the body overrides default.
        const std::string owner_exchange = json::serialize(json::object{
            {"assertion", assertion_for(external_claim_set("owner-ext", now_ms.load(), "o1"),
                                        secret)},
            {"ttl_ms", 5'000}});
        res = request(*port, http::verb::post, "/v1/auth/external/exchange", owner_exchange);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(json::value_to<std::string>(body.at("principal_id")) == owner.str());
        CHECK(body.at("expires_at_ms").to_number<std::uint64_t>() == now_ms.load() + 5'000);

        // Listing is sorted and contains no secrets or assertion/token text.
        res = request(*port, http::verb::get, "/v1/auth/external/identities", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 2);
        REQUIRE(body.at("identities").as_array().size() == 2);
        CHECK(json::value_to<std::string>(body.at("identities").as_array()[0].at("subject")) ==
              "alice");
        CHECK(json::value_to<std::string>(body.at("identities").as_array()[1].at("subject")) ==
              "owner-ext");
        CHECK_FALSE(body.at("truncated").as_bool());
        CHECK(res.body().find(oly::to_hex(secret)) == std::string::npos);

        // Bounded keyset pagination over (issuer, subject) with exact issuer filter.
        const std::string issuer_text = "https://idp.example.test";
        res = request(*port, http::verb::get, "/v1/auth/external/identities?limit=1", {},
                      owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 1);
        CHECK(body.at("truncated").as_bool());
        CHECK(json::value_to<std::string>(body.at("identities").as_array()[0].at("subject")) ==
              "alice");
        res = request(*port, http::verb::get,
                      "/v1/auth/external/identities?limit=1&after_issuer=" + issuer_text +
                          "&after_subject=alice",
                      {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 1);
        CHECK_FALSE(body.at("truncated").as_bool());
        CHECK(json::value_to<std::string>(body.at("identities").as_array()[0].at("subject")) ==
              "owner-ext");
        res = request(*port, http::verb::get,
                      "/v1/auth/external/identities?after_issuer=" + issuer_text +
                          "&after_subject=owner-ext",
                      {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 0);
        CHECK_FALSE(body.at("truncated").as_bool());
        res = request(*port, http::verb::get,
                      "/v1/auth/external/identities?issuer=" + issuer_text, {}, owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 2);
        CHECK_FALSE(body.at("truncated").as_bool());
        res = request(*port, http::verb::get,
                      "/v1/auth/external/identities?issuer=https://other.example.test", {},
                      owner_token);
        REQUIRE(res.result_int() == 200);
        body = json::parse(res.body());
        CHECK(body.at("count").to_number<std::uint64_t>() == 0);
        CHECK_FALSE(body.at("truncated").as_bool());
        for (const auto* bad_target :
             {"/v1/auth/external/identities?limit=0",
              "/v1/auth/external/identities?limit=257",
              "/v1/auth/external/identities?limit=abc",
              "/v1/auth/external/identities?issuer=",
              "/v1/auth/external/identities?after_issuer=https://idp.example.test",
              "/v1/auth/external/identities?after_subject=alice",
              "/v1/auth/external/identities?after_issuer=&after_subject=alice",
              "/v1/auth/external/identities?after_issuer=https://idp.example.test&after_subject="}) {
            res = request(*port, http::verb::get, bad_target, {}, owner_token);
            CHECK(res.result_int() == 400);
            CHECK(res.body().find("validation_failed") != std::string::npos);
        }

        // On-disk binding snapshot holds metadata only.
        {
            std::ifstream in(cfg.external_identities_file, std::ios::binary);
            const std::string text((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            CHECK(text.find(auto_principal_text) != std::string::npos);
            CHECK(text.find("owner-ext") != std::string::npos);
            CHECK(text.find(oly::to_hex(secret)) == std::string::npos);
            CHECK(text.find(external_token) == std::string::npos);
        }
        // Metrics count bindings and exchange outcomes.
        res = request(*port, http::verb::get, "/v1/metrics", {}, owner_token);
        REQUIRE(res.result_int() == 200);
        CHECK(res.body().find("oly_api_external_identities 2\n") != std::string::npos);
        CHECK(res.body().find("oly_auth_external_exchange_succeeded_total 3\n") !=
              std::string::npos);
        CHECK(res.body().find("oly_auth_external_exchange_rejected_total ") !=
              std::string::npos);
        server.stop();
    }

    // Restart on the same storage: bindings, recovered auto-provisioned principal and
    // persisted credentials all keep working; exchange continues with fresh jti.
    {
        auto made = Server::create(cfg);
        REQUIRE(made.has_value());
        auto& server = **made;
        const auto port = server.start();
        REQUIRE(port.has_value());
        const auto auto_principal = oly::PrincipalId::from_string(auto_principal_text).value();
        // Identity recovery is synchronous before start returns.
        CHECK(server.identity_shard().snapshot()->principal(auto_principal) != nullptr);
        CHECK(request(*port, http::verb::get, "/v1/me", {}, external_token).result_int() == 200);
        const auto secret = test_secret();
        auto res = request(
            *port, http::verb::post, "/v1/auth/external/exchange",
            json::serialize(json::object{
                {"assertion", sign_external_assertion(
                                  hs256_header(),
                                  external_claim_set("alice", now_ms.load(), "j6"), secret)}}));
        REQUIRE(res.result_int() == 200);
        CHECK(json::value_to<std::string>(json::parse(res.body()).at("principal_id")) ==
              auto_principal_text);

        // Revoke removes the binding; future exchanges are unmapped.
        res = request(*port, http::verb::post, "/v1/auth/external/identities/revoke",
                      R"({"issuer":"https://idp.example.test","subject":"alice"})",
                      owner_token);
        REQUIRE(res.result_int() == 200);
        CHECK(json::value_to<std::string>(json::parse(res.body()).at("principal_id")) ==
              auto_principal_text);
        res = request(
            *port, http::verb::post, "/v1/auth/external/exchange",
            json::serialize(json::object{
                {"assertion", sign_external_assertion(
                                  hs256_header(),
                                  external_claim_set("alice", now_ms.load(), "j7"), secret)}}));
        CHECK(res.result_int() == 403);
        CHECK(res.body().find("auth.external_identity_unmapped") != std::string::npos);
        res = request(*port, http::verb::post, "/v1/auth/external/identities/revoke",
                      R"({"issuer":"https://idp.example.test","subject":"alice"})",
                      owner_token);
        CHECK(res.result_int() == 404);
        CHECK(res.body().find("external_identity.not_found") != std::string::npos);
        server.stop();
    }

    // Exchange is explicitly unavailable without trusted issuers; management still works.
    {
        TempRoot plain_root;
        auto plain_cfg = plain_root.config();
        plain_cfg.bootstrap_platform_owner = true;
        plain_cfg.external_identities_file = plain_root.path / "external_identities.v1.json";
        auto made = Server::create(plain_cfg);
        REQUIRE(made.has_value());
        auto& server = **made;
        const auto port = server.start();
        REQUIRE(port.has_value());
        auto res = request(*port, http::verb::post, "/v1/auth/external/exchange",
                           R"({"assertion":"a.b.c"})");
        CHECK(res.result_int() == 503);
        CHECK(res.body().find("auth.external_unconfigured") != std::string::npos);
        auto minted = request(*port, http::verb::post, "/v1/auth/tokens",
                              R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})",
                              plain_cfg.bootstrap_token);
        REQUIRE(minted.result_int() == 200);
        const auto token =
            json::value_to<std::string>(json::parse(minted.body()).at("token"));
        res = request(*port, http::verb::post, "/v1/auth/external/identities",
                      R"({"issuer":"https://idp.example.test","subject":"solo","principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})",
                      token);
        CHECK(res.result_int() == 200);
        server.stop();
    }

    // A corrupt binding snapshot fails closed at startup.
    {
        TempRoot broken_root;
        auto broken_cfg = broken_root.config();
        broken_cfg.external_identities_file = broken_root.path / "external_identities.v1.json";
        std::filesystem::create_directories(broken_root.path);
        std::ofstream out(broken_cfg.external_identities_file, std::ios::binary | std::ios::trunc);
        out << "{not-json";
        out.close();
        auto made = Server::create(broken_cfg);
        REQUIRE_FALSE(made.has_value());
        CHECK(made.error().code == "external_identity.corrupt");
    }

    // Invalid trusted issuer configuration is rejected at Server::create.
    {
        TempRoot issuer_root;
        auto issuer_cfg = issuer_root.config();
        issuer_cfg.external_issuers.push_back(
            oly::api::ExternalIssuer{"https://idp.example.test", "oly-engine", test_secret()});
        issuer_cfg.external_issuers.push_back(
            oly::api::ExternalIssuer{"https://idp.example.test", "other", test_secret()});
        auto made = Server::create(issuer_cfg);
        REQUIRE_FALSE(made.has_value());
        CHECK(made.error().code == "external_issuer.duplicate");
    }
}

#include "support/external_jwt.hpp"

TEST_CASE("API external exchange verifies RS256 assertions from a hot-reloaded JWKS ring",
          "[golden][api][lifecycle][external_identity]") {
    TempRoot root;
    std::filesystem::create_directories(root.path);
    auto cfg = root.config();
    cfg.bootstrap_platform_owner = true;
    cfg.credentials_file = root.path / "credentials" / "credentials.v1.json";
    cfg.external_identities_file = root.path / "identities" / "external_identities.v1.json";
    cfg.api_token_ttl_ms = 60'000;
    std::atomic<std::uint64_t> now_ms{1'700'000'000'000ull};
    cfg.wall_clock_ms = [&now_ms] { return now_ms.load(); };

    auto rsa = oly::test::generate_rsa_key();
    auto rsa_next = oly::test::generate_rsa_key();
    const auto jwks_file = root.path / "idp.jwks.json";
    const auto write_jwks = [&](EVP_PKEY* key, const std::string& kid) {
        std::ofstream out(jwks_file, std::ios::binary | std::ios::trunc);
        out << json::serialize(json::object{
            {"keys", json::array{oly::test::rsa_public_jwk(key, kid)}}});
        out.close();
    };
    write_jwks(rsa.get(), "rsa-1");
    const auto config_file = root.path / "issuers.v2.json";
    {
        std::ofstream out(config_file, std::ios::binary | std::ios::trunc);
        out << R"({"version":2,"issuers":[{"issuer":"https://idp.example.test","audience":"oly-engine","jwks_file":"idp.jwks.json"}]})";
        out.close();
    }
    auto opened = oly::api::ExternalIssuerRing::open(config_file, std::chrono::milliseconds{0});
    REQUIRE(opened.has_value());
    cfg.external_issuer_ring = *opened;
    const auto owner = *cfg.platform_owner;
    const std::string bootstrap = cfg.bootstrap_token;

    auto made = Server::create(cfg);
    REQUIRE(made.has_value());
    auto& server = **made;
    const auto port = server.start();
    REQUIRE(port.has_value());
    auto res = request(*port, http::verb::post, "/v1/auth/tokens",
                       R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","ttl_ms":0})", bootstrap);
    REQUIRE(res.result_int() == 200);
    const auto owner_token = json::value_to<std::string>(json::parse(res.body()).at("token"));

    // Bind the platform owner as a human principal for the asymmetric issuer.
    res = request(*port, http::verb::post, "/v1/auth/external/identities",
                  R"({"issuer":"https://idp.example.test","subject":"rsa-owner","principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})",
                  owner_token);
    REQUIRE(res.result_int() == 200);

    const auto rsa_header = [](const std::string& kid) {
        return json::object{{"alg", "RS256"}, {"typ", "JWT"}, {"kid", kid}};
    };
    const auto exchange_rsa = [&](EVP_PKEY* key, const std::string& kid, const std::string& jti) {
        const auto assertion = oly::test::make_jws(
            rsa_header(kid), external_claim_set("rsa-owner", now_ms.load(), jti),
            [&](std::string_view input) { return oly::test::rsa_sign(key, input); });
        return request(*port, http::verb::post, "/v1/auth/external/exchange",
                       json::serialize(json::object{{"assertion", assertion}}));
    };
    res = exchange_rsa(rsa.get(), "rsa-1", "r1");
    REQUIRE(res.result_int() == 200);
    auto body = json::parse(res.body());
    CHECK(json::value_to<std::string>(body.at("principal_id")) == owner.str());
    CHECK(json::value_to<std::string>(body.at("issuer")) == "https://idp.example.test");
    const std::string token = json::value_to<std::string>(body.at("token"));
    CHECK(request(*port, http::verb::get, "/v1/me", {}, token).result_int() == 200);

    // Unknown kid and HS256 against an asymmetric issuer fail closed.
    res = exchange_rsa(rsa.get(), "missing", "r2");
    CHECK(res.result_int() == 401);
    CHECK(res.body().find("external_assertion.key_unknown") != std::string::npos);
    {
        const auto hs_assertion = sign_external_assertion(
            hs256_header(), external_claim_set("rsa-owner", now_ms.load(), "r3"), test_secret());
        res = request(*port, http::verb::post, "/v1/auth/external/exchange",
                      json::serialize(json::object{{"assertion", hs_assertion}}));
        CHECK(res.result_int() == 401);
        CHECK(res.body().find("external_assertion.algorithm_mismatch") != std::string::npos);
    }

    // Rotate the JWKS file on the running server: the new key works without a
    // restart and the old key stops working.
    write_jwks(rsa_next.get(), "rsa-2-rotated");
    res = exchange_rsa(rsa_next.get(), "rsa-2-rotated", "r4");
    REQUIRE(res.result_int() == 200);
    res = exchange_rsa(rsa.get(), "rsa-1", "r5");
    CHECK(res.result_int() == 401);
    CHECK(res.body().find("external_assertion.key_unknown") != std::string::npos);

    // Metrics expose applied reloads and failures (no secrets/key material).
    res = request(*port, http::verb::get, "/v1/metrics", {}, owner_token);
    REQUIRE(res.result_int() == 200);
    CHECK(res.body().find("oly_auth_external_issuer_reloads_total 1") != std::string::npos);
    CHECK(res.body().find("oly_auth_external_issuer_reload_failures_total 0") !=
          std::string::npos);
    CHECK(server.external_issuer_reload_generation() == 1);
    CHECK(server.external_issuer_reload_failures() == 0);
}

TEST_CASE("API external exchange refreshes OIDC keys on rotation without restart",
          "[golden][api][lifecycle][external_identity]") {
    TempRoot root;
    std::filesystem::create_directories(root.path);
    auto rsa1 = oly::test::generate_rsa_key();
    auto rsa2 = oly::test::generate_rsa_key();
    std::mutex stub_mu;
    std::string stub_jwks = json::serialize(json::object{
        {"keys", json::array{oly::test::rsa_public_jwk(rsa1.get(), "rsa-1")}}});
    std::string stub_base;
    oly::test::HttpTestServer stub(
        [&](std::string_view method, std::string_view target) {
            oly::test::HttpTestReply reply;
            std::lock_guard lock(stub_mu);
            if (method != "GET") {
                reply.status = 405;
                reply.body = "{}";
                return reply;
            }
            if (target == "/.well-known/openid-configuration") {
                reply.body = json::serialize(json::object{
                    {"issuer", "https://idp.example.test"},
                    {"jwks_uri", stub_base + "/keys"},
                    {"authorization_endpoint", stub_base + "/authorize"},
                    {"token_endpoint", stub_base + "/token"},
                    {"response_types_supported", json::array{"code"}},
                    {"code_challenge_methods_supported", json::array{"S256"}},
                    {"id_token_signing_alg_values_supported", json::array{"RS256"}}});
                return reply;
            }
            if (target == "/keys") {
                reply.body = stub_jwks;
                return reply;
            }
            reply.status = 404;
            reply.body = "{}";
            return reply;
        });
    REQUIRE(stub.error().empty());
    stub_base = stub.base_url();
    REQUIRE(stub.start());

    const auto config_file = root.path / "issuers.v3.json";
    {
        std::ofstream out(config_file, std::ios::binary | std::ios::trunc);
        out << json::serialize(json::object{
            {"version", 3},
            {"issuers", json::array{json::object{
                            {"issuer", "https://idp.example.test"},
                            {"audience", "oly-engine"},
                            {"oidc_discovery_url",
                             stub_base + "/.well-known/openid-configuration"}}}}});
        out.close();
    }
    oly::api::ExternalIssuerRingOptions ring_options;
    ring_options.min_reload_interval = std::chrono::milliseconds{0};
    ring_options.oidc_refresh_interval = std::chrono::milliseconds{60000};
    ring_options.oidc_retry_interval = std::chrono::milliseconds{20};
    ring_options.oidc_http_timeout = std::chrono::milliseconds{1000};
    auto opened = oly::api::ExternalIssuerRing::open(config_file, ring_options);
    REQUIRE(opened.has_value());
    const auto ring = *opened;
    REQUIRE(ring->issuer_count() == 1);

    auto cfg = root.config();
    cfg.bootstrap_platform_owner = true;
    cfg.credentials_file = root.path / "credentials" / "credentials.v1.json";
    cfg.external_identities_file = root.path / "identities" / "external_identities.v1.json";
    cfg.api_token_ttl_ms = 60'000;
    cfg.external_issuer_ring = ring;
    std::atomic<std::uint64_t> now_ms{1'700'000'000'000ull};
    cfg.wall_clock_ms = [&now_ms] { return now_ms.load(); };
    const std::string bootstrap = cfg.bootstrap_token;

    auto made = Server::create(cfg);
    REQUIRE(made.has_value());
    auto& server = **made;
    const auto port = server.start();
    REQUIRE(port.has_value());
    auto res = request(*port, http::verb::post, "/v1/auth/tokens",
                       R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","ttl_ms":0})", bootstrap);
    REQUIRE(res.result_int() == 200);
    const auto owner_token = json::value_to<std::string>(json::parse(res.body()).at("token"));

    res = request(*port, http::verb::post, "/v1/auth/external/identities",
                  R"({"issuer":"https://idp.example.test","subject":"oidc-owner","principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})",
                  owner_token);
    REQUIRE(res.result_int() == 200);

    const auto exchange = [&](EVP_PKEY* key, const std::string& kid, const std::string& jti) {
        const auto assertion = oly::test::make_jws(
            json::object{{"alg", "RS256"}, {"typ", "JWT"}, {"kid", kid}},
            external_claim_set("oidc-owner", now_ms.load(), jti),
            [&](std::string_view input) { return oly::test::rsa_sign(key, input); });
        return request(*port, http::verb::post, "/v1/auth/external/exchange",
                       json::serialize(json::object{{"assertion", assertion}}));
    };

    res = exchange(rsa1.get(), "rsa-1", "od1");
    REQUIRE(res.result_int() == 200);
    CHECK(ring->oidc_refresh_successes() == 0);

    // Rotate keys on the IdP; the first request fails closed and nudges the ring, the
    // background refresh applies the new key without a restart, the next request succeeds.
    {
        std::lock_guard lock(stub_mu);
        stub_jwks = json::serialize(json::object{
            {"keys", json::array{oly::test::rsa_public_jwk(rsa2.get(), "rsa-2")}}});
    }
    res = exchange(rsa2.get(), "rsa-2", "od2");
    CHECK(res.result_int() == 401);
    CHECK(res.body().find("external_assertion.key_unknown") != std::string::npos);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (ring->oidc_refresh_successes() == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    REQUIRE(ring->oidc_refresh_successes() >= 1);
    res = exchange(rsa2.get(), "rsa-2", "od3");
    REQUIRE(res.result_int() == 200);
    res = exchange(rsa1.get(), "rsa-1", "od4");
    CHECK(res.result_int() == 401);
    CHECK(res.body().find("external_assertion.key_unknown") != std::string::npos);

    res = request(*port, http::verb::get, "/v1/metrics", {}, owner_token);
    REQUIRE(res.result_int() == 200);
    CHECK(res.body().find("oly_auth_external_oidc_refreshes_total") != std::string::npos);
    CHECK(res.body().find("oly_auth_external_oidc_refresh_failures_total 0") !=
          std::string::npos);
    CHECK(server.external_oidc_refresh_successes() >= 1);
    CHECK(server.external_oidc_refresh_failures() == 0);

}

namespace {

std::string login_standard_b64(const std::string_view text) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    std::size_t i = 0;
    while (i + 3 <= text.size()) {
        const auto n = (static_cast<std::uint32_t>(static_cast<unsigned char>(text[i])) << 16) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(text[i + 1])) << 8) |
                       static_cast<std::uint32_t>(static_cast<unsigned char>(text[i + 2]));
        out.push_back(kAlphabet[(n >> 18) & 0x3f]);
        out.push_back(kAlphabet[(n >> 12) & 0x3f]);
        out.push_back(kAlphabet[(n >> 6) & 0x3f]);
        out.push_back(kAlphabet[n & 0x3f]);
        i += 3;
    }
    if (i + 1 == text.size()) {
        const auto n = static_cast<std::uint32_t>(static_cast<unsigned char>(text[i])) << 16;
        out.push_back(kAlphabet[(n >> 18) & 0x3f]);
        out.push_back(kAlphabet[(n >> 12) & 0x3f]);
        out.push_back('=');
        out.push_back('=');
    } else if (i + 2 == text.size()) {
        const auto n = (static_cast<std::uint32_t>(static_cast<unsigned char>(text[i])) << 16) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(text[i + 1])) << 8);
        out.push_back(kAlphabet[(n >> 18) & 0x3f]);
        out.push_back(kAlphabet[(n >> 12) & 0x3f]);
        out.push_back(kAlphabet[(n >> 6) & 0x3f]);
        out.push_back('=');
    }
    return out;
}

std::string login_pct_encode(const std::string_view text) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                                c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0f]);
        }
    }
    return out;
}

std::string login_pct_decode(const std::string_view text) {
    std::string out;
    const auto hex = [](const char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            const int hi = hex(text[i + 1]);
            const int lo = hex(text[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(text[i]);
    }
    return out;
}

std::map<std::string, std::string> login_parse_pairs(const std::string_view text) {
    std::map<std::string, std::string> out;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const auto amp = text.find('&', pos);
        const auto part = text.substr(
            pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
        if (!part.empty()) {
            const auto eq = part.find('=');
            const auto key = login_pct_decode(part.substr(0, eq));
            const auto value = eq == std::string_view::npos
                                   ? std::string{}
                                   : login_pct_decode(part.substr(eq + 1));
            out[key] = value;
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    return out;
}

std::map<std::string, std::string> login_query_of(const std::string& url) {
    const auto q = url.find('?');
    if (q == std::string::npos) return {};
    const auto fragment = url.find('#', q);
    return login_parse_pairs(std::string_view{url}.substr(
        q + 1, fragment == std::string::npos ? std::string::npos : fragment - q - 1));
}

}  // namespace

TEST_CASE("API OIDC authorization-code login issues tokens, consumes state and refreshes rotated keys",
          "[golden][api][lifecycle][external_identity]") {
    TempRoot root;
    std::filesystem::create_directories(root.path);
    auto rsa1 = oly::test::generate_rsa_key();
    auto rsa2 = oly::test::generate_rsa_key();

    const std::string client_id = "oly-web";
    const std::string client_secret = "0123456789abcdef-client-secret";
    const std::string redirect_uri = "http://127.0.0.1:9/auth/callback";
    const std::string idp_issuer = "https://idp.example.test";
    std::atomic<std::uint64_t> now_ms{1'700'000'000'000ull};

    struct StubState {
        struct Pending {
            std::string nonce;
            std::string challenge;
            std::string subject;
        };
        std::mutex mu;
        std::string base;
        std::string jwks;
        std::string kid{"rsa-1"};
        EVP_PKEY* signing_key{nullptr};
        std::map<std::string, Pending> codes;
        int discovery_requests{0};
        int token_requests{0};
    } stub;
    stub.signing_key = rsa1.get();
    stub.jwks = json::serialize(json::object{
        {"keys", json::array{oly::test::rsa_public_jwk(rsa1.get(), "rsa-1")}}});

    oly::test::HttpTestServer idp(oly::test::HttpTestServer::FullHandler(
        [&](const oly::test::HttpTestRequest& req) {
            oly::test::HttpTestReply reply;
            std::lock_guard lock(stub.mu);
            if (req.method == "GET" && req.target == "/.well-known/openid-configuration") {
                ++stub.discovery_requests;
                reply.body = json::serialize(json::object{
                    {"issuer", idp_issuer},
                    {"jwks_uri", stub.base + "/keys"},
                    {"authorization_endpoint", stub.base + "/authorize"},
                    {"token_endpoint", stub.base + "/token"},
                    {"response_types_supported", json::array{"code"}},
                    {"grant_types_supported", json::array{"authorization_code"}},
                    {"code_challenge_methods_supported", json::array{"S256"}},
                    {"token_endpoint_auth_methods_supported",
                     json::array{"client_secret_basic"}},
                    {"id_token_signing_alg_values_supported", json::array{"RS256"}}});
                return reply;
            }
            if (req.method == "GET" && req.target == "/keys") {
                reply.body = stub.jwks;
                return reply;
            }
            if (req.method == "POST" && req.target == "/token") {
                ++stub.token_requests;
                const std::string expected_auth =
                    "Basic " + login_standard_b64(login_pct_encode(client_id) + ":" +
                                                  login_pct_encode(client_secret));
                if (req.header("authorization") != expected_auth ||
                    req.header("content-type") != "application/x-www-form-urlencoded") {
                    reply.status = 400;
                    reply.body = R"({"error":"invalid_client"})";
                    return reply;
                }
                const auto form = login_parse_pairs(req.body);
                const auto code_it = form.find("code");
                if (code_it == form.end() || !stub.codes.contains(code_it->second)) {
                    reply.status = 400;
                    reply.body = R"({"error":"invalid_grant"})";
                    return reply;
                }
                const auto entry = stub.codes.at(code_it->second);
                const auto verifier_it = form.find("code_verifier");
                const std::string verifier =
                    verifier_it == form.end() ? std::string{} : verifier_it->second;
                const auto digest = oly::sha256(std::span<const std::byte>(
                    reinterpret_cast<const std::byte*>(verifier.data()), verifier.size()));
                const auto grant_it = form.find("grant_type");
                const auto redirect_it = form.find("redirect_uri");
                const auto client_it = form.find("client_id");
                if (grant_it == form.end() || grant_it->second != "authorization_code" ||
                    redirect_it == form.end() || redirect_it->second != redirect_uri ||
                    client_it == form.end() || client_it->second != client_id ||
                    oly::to_base64url(digest.bytes) != entry.challenge) {
                    reply.status = 400;
                    reply.body = R"({"error":"invalid_request"})";
                    return reply;
                }
                const auto now_s = static_cast<std::int64_t>(now_ms.load() / 1000);
                const json::object claims{{"iss", idp_issuer},
                                          {"sub", entry.subject},
                                          {"aud", client_id},
                                          {"iat", now_s},
                                          {"exp", now_s + 300},
                                          {"nonce", entry.nonce}};
                const std::string id_token = oly::test::make_jws(
                    json::object{{"alg", "RS256"}, {"typ", "JWT"}, {"kid", stub.kid}}, claims,
                    [&](const std::string_view input) {
                        return oly::test::rsa_sign(stub.signing_key, input);
                    });
                reply.body = json::serialize(json::object{{"token_type", "Bearer"},
                                                          {"access_token", "at-1"},
                                                          {"expires_in", 300},
                                                          {"id_token", id_token}});
                return reply;
            }
            reply.status = 404;
            reply.body = "{}";
            return reply;
        }));
    REQUIRE(idp.error().empty());
    stub.base = idp.base_url();
    REQUIRE(idp.start());

    std::vector<std::byte> secret_bytes;
    secret_bytes.reserve(client_secret.size());
    for (const char ch : client_secret) {
        secret_bytes.push_back(std::byte{static_cast<unsigned char>(ch)});
    }
    const auto config_file = root.path / "issuers.v4.json";
    {
        std::ofstream out(config_file, std::ios::binary | std::ios::trunc);
        out << json::serialize(json::object{
            {"version", 4},
            {"issuers", json::array{json::object{
                            {"issuer", idp_issuer},
                            {"audience", "oly-engine"},
                            {"oidc_discovery_url",
                             stub.base + "/.well-known/openid-configuration"},
                            {"oidc_client",
                             json::object{{"client_id", client_id},
                                          {"auth_method", "client_secret_basic"},
                                          {"client_secret_hex", oly::to_hex(secret_bytes)},
                                          {"redirect_uri", redirect_uri}}}}}}});
        out.close();
    }
    oly::api::ExternalIssuerRingOptions ring_options;
    ring_options.min_reload_interval = std::chrono::milliseconds{0};
    ring_options.oidc_refresh_interval = std::chrono::milliseconds{60000};
    ring_options.oidc_retry_interval = std::chrono::milliseconds{20};
    ring_options.oidc_http_timeout = std::chrono::milliseconds{1000};
    auto opened = oly::api::ExternalIssuerRing::open(config_file, ring_options);
    REQUIRE(opened.has_value());
    const auto ring = *opened;
    REQUIRE(ring->issuer_count() == 1);

    auto cfg = root.config();
    cfg.bootstrap_platform_owner = true;
    cfg.credentials_file = root.path / "credentials" / "credentials.v1.json";
    cfg.external_identities_file = root.path / "identities" / "external_identities.v1.json";
    cfg.api_token_ttl_ms = 60'000;
    cfg.external_issuer_ring = ring;
    cfg.wall_clock_ms = [&now_ms] { return now_ms.load(); };
    const std::string bootstrap = cfg.bootstrap_token;

    auto made = Server::create(cfg);
    REQUIRE(made.has_value());
    auto& server = **made;
    const auto port = server.start();
    REQUIRE(port.has_value());
    auto res = request(*port, http::verb::post, "/v1/auth/tokens",
                       R"({"principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV","ttl_ms":0})", bootstrap);
    REQUIRE(res.result_int() == 200);
    const auto owner_token = json::value_to<std::string>(json::parse(res.body()).at("token"));
    res = request(*port, http::verb::post, "/v1/auth/external/identities",
                  R"({"issuer":"https://idp.example.test","subject":"alice","principal_id":"01ARZ3NDEKTSV4RRFFQ69G5FAV"})",
                  owner_token);
    REQUIRE(res.result_int() == 200);

    int code_seq = 0;
    const auto authorize = [&]() -> std::pair<std::string, std::string> {
        auto response = request(*port, http::verb::post, "/v1/auth/external/authorize", "", "");
        REQUIRE(response.result_int() == 200);
        const auto object = json::parse(response.body()).as_object();
        const std::string url{object.at("authorization_url").as_string()};
        const std::string state{object.at("state").as_string()};
        CHECK(object.at("issuer").as_string() == idp_issuer);
        CHECK(static_cast<std::uint64_t>(object.at("expires_at_ms").as_int64()) ==
              now_ms.load() + oly::api::kExternalLoginTtlMs);
        CHECK(url.starts_with(stub.base + "/authorize?"));
        const auto query = login_query_of(url);
        CHECK(query.at("response_type") == "code");
        CHECK(query.at("client_id") == client_id);
        CHECK(query.at("redirect_uri") == redirect_uri);
        CHECK(query.at("scope") == "openid");
        CHECK(query.at("state") == state);
        CHECK(query.at("code_challenge_method") == "S256");
        CHECK(query.at("nonce").size() == 43);
        CHECK(query.at("code_challenge").size() == 43);
        const std::string code = "code-" + std::to_string(++code_seq);
        {
            std::lock_guard lock(stub.mu);
            stub.codes[code] = StubState::Pending{query.at("nonce"), query.at("code_challenge"),
                                                  "alice"};
        }
        return {code, state};
    };
    const auto complete = [&](const std::string& code, const std::string& state) {
        return request(*port, http::verb::post, "/v1/auth/external/authorize/complete",
                       json::serialize(json::object{{"code", code}, {"state", state}}), "");
    };

    // Full login: authorize → IdP token exchange (PKCE + nonce + Basic auth) → user token.
    const auto [code1, state1] = authorize();
    res = complete(code1, state1);
    REQUIRE(res.result_int() == 200);
    {
        const auto object = json::parse(res.body()).as_object();
        CHECK(object.at("issuer").as_string() == idp_issuer);
        CHECK(object.at("subject").as_string() == "alice");
        CHECK(object.at("principal_id").as_string() == "01ARZ3NDEKTSV4RRFFQ69G5FAV");
        CHECK(object.at("kind").as_string() == "user");
        CHECK(object.at("state").as_string() == "active");
        CHECK(object.at("token").as_string().starts_with("tok-"));
        const std::string login_token{object.at("token").as_string()};
        // The issued token is a normal credential usable on authenticated endpoints.
        auto authenticated = request(*port, http::verb::get, "/v1/auth/external/identities", {},
                                     login_token);
        CHECK(authenticated.result_int() == 200);
    }
    {
        std::lock_guard lock(stub.mu);
        CHECK(stub.token_requests == 1);
    }

    // Single-use state: a replayed callback never reaches the IdP again.
    res = complete(code1, state1);
    CHECK(res.result_int() == 401);
    CHECK(res.body().find("external_oidc.state_invalid") != std::string::npos);
    {
        std::lock_guard lock(stub.mu);
        CHECK(stub.token_requests == 1);
    }

    // IdP rejection of an unknown/used code → 401 token_http_status; state stays consumed.
    const auto [code2, state2] = authorize();
    CHECK(code2 != code1);
    res = complete("code-not-issued", state2);
    CHECK(res.result_int() == 401);
    CHECK(res.body().find("external_oidc.token_http_status") != std::string::npos);
    res = complete(code2, state2);
    CHECK(res.result_int() == 401);
    CHECK(res.body().find("external_oidc.state_invalid") != std::string::npos);

    // ID Token nonce mismatch is rejected (and the state was already consumed).
    const auto [code3, state3] = authorize();
    {
        std::lock_guard lock(stub.mu);
        stub.codes.at(code3).nonce = "tampered-nonce";
    }
    res = complete(code3, state3);
    CHECK(res.result_int() == 401);
    CHECK(res.body().find("external_oidc.nonce_mismatch") != std::string::npos);

    // Explicit unknown issuer and malformed authorize bodies are rejected without
    // creating pending state.
    res = request(*port, http::verb::post, "/v1/auth/external/authorize",
                  R"({"issuer":"https://unknown.example.test"})", "");
    CHECK(res.result_int() == 400);
    CHECK(res.body().find("external_oidc.issuer_unknown") != std::string::npos);
    res = request(*port, http::verb::post, "/v1/auth/external/authorize", "{not json", "");
    CHECK(res.result_int() == 400);
    CHECK(res.body().find("validation_failed") != std::string::npos);

    // Rotate the IdP signing key: the first login gets key_unknown, nudges the ring, then
    // the next authorize/complete succeeds with the refreshed JWKS and a fresh role.
    const auto [code4, state4] = authorize();
    {
        std::lock_guard lock(stub.mu);
        stub.kid = "rsa-2";
        stub.signing_key = rsa2.get();
        stub.jwks = json::serialize(json::object{
            {"keys", json::array{oly::test::rsa_public_jwk(rsa2.get(), "rsa-2")}}});
    }
    res = complete(code4, state4);
    CHECK(res.result_int() == 401);
    CHECK(res.body().find("external_oidc.key_unknown") != std::string::npos);
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (ring->oidc_refresh_successes() == 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        REQUIRE(ring->oidc_refresh_successes() >= 1);
    }
    const auto [code5, state5] = authorize();
    res = complete(code5, state5);
    REQUIRE(res.result_int() == 200);
    CHECK(json::parse(res.body()).at("subject").as_string() == "alice");

    // Outcome counters are exported with bounded cardinality.
    res = request(*port, http::verb::get, "/v1/metrics", {}, owner_token);
    REQUIRE(res.result_int() == 200);
    CHECK(res.body().find("oly_auth_external_login_started_total 5\n") != std::string::npos);
    CHECK(res.body().find("oly_auth_external_login_succeeded_total 2\n") != std::string::npos);
    CHECK(res.body().find("oly_auth_external_login_rejected_total 5\n") != std::string::npos);
    CHECK(server.external_login_started() == 5);
    CHECK(server.external_login_succeeded() == 2);
    CHECK(server.external_login_rejected() == 5);
}

TEST_CASE("API OIDC login fails closed when no login client is configured",
          "[golden][api][lifecycle][external_identity]") {
    TempRoot root;
    std::filesystem::create_directories(root.path);
    auto cfg = root.config();
    auto made = Server::create(cfg);
    REQUIRE(made.has_value());
    auto& server = **made;
    const auto port = server.start();
    REQUIRE(port.has_value());
    auto res = request(*port, http::verb::post, "/v1/auth/external/authorize", "", "");
    CHECK(res.result_int() == 503);
    CHECK(res.body().find("auth.external_unconfigured") != std::string::npos);
    res = request(*port, http::verb::post, "/v1/auth/external/authorize/complete",
                  R"({"code":"c","state":"s"})", "");
    CHECK(res.result_int() == 503);
    CHECK(res.body().find("auth.external_unconfigured") != std::string::npos);
}
