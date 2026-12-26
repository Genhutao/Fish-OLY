// F4 tenant budget HTTP e2e: real in-process server -> CellServiceGateway -> CellService
// -> PostgreSQL budget authority. OLY_PG_DSN is required for this suite (otherwise SKIP).
//
// The suite exercises the full governance and hot path: period lifecycle with carryover,
// root grant/downgrade, tree allocation to world/partition nodes, reserve/settle replay,
// over-available rejection, immutable-entry usage reconciliation, role/grant permission
// escalation refusal and immediate revocation, close with outstanding reservations, and
// the fail-closed behaviour when no budget store is assembled.
#include "support/world_pg_fixture.hpp"

#include <oly/api/server.hpp>
#include <oly/app/cell_service_gateway.hpp>
#include <oly/budget_pg/postgres_budget_store.hpp>
#include <oly/cell_svc/cell_service.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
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
#include <vector>

using namespace oly;
using namespace oly::test;
namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;
namespace bp = oly::budget_pg;
namespace bg = oly::budget;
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

void require_error_one_of(const http::response<http::string_body>& response, unsigned status,
                          std::initializer_list<std::string_view> needles) {
    INFO("HTTP " << response.result_int() << ": " << response.body());
    REQUIRE(response.result_int() == status);
    const std::string_view body{response.body()};
    bool matched = false;
    for (const auto needle : needles) {
        if (body.find(needle) != std::string_view::npos) {
            matched = true;
            break;
        }
    }
    CHECK(matched);
}

const bj::object& effect_of(const bj::object& body) {
    return body.at("effect").as_object();
}

// One tenant budget ledger assembled exactly like the production HTTP server: real
// PostgreSQL CellService (command identity/signing) plus the real PostgreSQL budget
// authority. The first admin `open_period` bootstraps the caller as the tenant budget
// owner (D-BUD-5), so no fixture-side owner seeding is needed. `with_store=false`
// covers the explicit opt-in fail-closed contract.
struct BudgetApiFixture {
    BudgetApiFixture(PgFixture& fixture, bool with_store)
        : pg(fixture), tenant(pg.next_id<cell::TenantId>()),
          owner(pg.next_id<PrincipalId>()), restricted(pg.next_id<PrincipalId>()),
          world(pg.next_id<world::WorldId>()),
          dir(std::filesystem::temp_directory_path() /
              ("oly-budget-api-pg-" + pg.next_id<CommandId>().str())),
          store(with_store ? open_store() : nullptr) {
        start();
    }

    ~BudgetApiFixture() {
        stop();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::shared_ptr<bp::PostgresBudgetStore> open_store() {
        bp::PostgresBudgetStoreOptions options;
        options.connection_string = pg.dsn;
        options.pool_size = 4;
        auto opened = bp::PostgresBudgetStore::open(std::move(options));
        if (!opened) FAIL("budget store open: " << opened.error().code);
        return std::shared_ptr<bp::PostgresBudgetStore>{std::move(*opened)};
    }

    std::shared_ptr<cell_svc::CellService> make_service() {
        cell_svc::CellServiceOptions options;
        options.store.connection_string = pg.dsn;
        options.store.connect_timeout_seconds = 10;
        options.store.statement_timeout_ms = 30000;
        options.store.lock_timeout_ms = 5000;
        options.store.verify_schema = true;
        options.signing_key.generation = cell::Generation{1};
        options.signing_key.secret.fill(std::byte{0x62});
        options.signing_key.issue_from = cell::UnixMillis{pg.now - 86400000};
        options.signing_key.issue_until = cell::UnixMillis{pg.now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        options.budget_store = store;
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
        server->auth().register_service_token("budget-owner-admin", owner, api::kScopeAdmin);
        server->auth().register_service_token("budget-owner-read", owner, api::kScopeRead);
        server->auth().register_service_token("budget-owner-reply", owner, api::kScopeReply);
        server->auth().register_service_token("budget-limited-admin", restricted,
                                              api::kScopeAdmin);
        server->auth().register_service_token("budget-limited-read", restricted,
                                              api::kScopeRead);
        server->auth().register_service_token("budget-limited-reply", restricted,
                                              api::kScopeReply);
        const auto listening = server->start();
        REQUIRE(listening.has_value());
        port = *listening;
    }

    void stop() {
        if (server) server->stop();
        server.reset();
    }

    std::string period_path(std::string_view unit, std::uint64_t period_no) const {
        return "/v1/cell/budget/periods/" + std::string{unit} + "/" +
               std::to_string(period_no);
    }

    std::string period_sub(std::string_view unit, std::uint64_t period_no,
                           std::string_view suffix) const {
        return period_path(unit, period_no) + std::string{suffix};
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

    http::response<http::string_body> post(const std::string& target, const bj::object& body,
                                           const std::string& token) const {
        return call(http::verb::post, target, body, token);
    }

    // ── request bodies ──────────────────────────────────────────────────────
    static bj::object open_body(std::string unit, std::uint64_t period_no,
                                std::int64_t starts_at_ms, std::int64_t ends_at_ms,
                                std::string carryover, const CommandId& command) {
        return {{"unit", std::move(unit)},
                {"period_no", period_no},
                {"starts_at_ms", starts_at_ms},
                {"ends_at_ms", ends_at_ms},
                {"carryover_policy", std::move(carryover)},
                {"command", command.str()}};
    }

    static bj::object grant_body(std::int64_t amount, const CommandId& command,
                                 std::string source_ref = {}) {
        bj::object body{{"amount", amount}, {"command", command.str()}};
        if (!source_ref.empty()) body["source_ref"] = std::move(source_ref);
        return body;
    }

    static bj::object allocate_world_body(bg::BudgetNodeId parent, world::WorldId target,
                                          std::int64_t amount, const CommandId& command) {
        return {{"parent_node", parent.str()},
                {"child", bj::object{{"kind", "world"}, {"world", target.str()}}},
                {"amount", amount},
                {"command", command.str()}};
    }

    static bj::object allocate_partition_body(bg::BudgetNodeId parent, std::int32_t partition,
                                              std::int64_t amount, const CommandId& command) {
        return {{"parent_node", parent.str()},
                {"child", bj::object{{"kind", "partition"}, {"partition", partition}}},
                {"amount", amount},
                {"command", command.str()}};
    }

    static bj::object reserve_body(bg::BudgetNodeId node, std::int64_t amount,
                                   const CommandId& command) {
        return {{"node", node.str()}, {"amount", amount}, {"command", command.str()}};
    }

    static bj::object settle_body(std::int64_t actual_amount, const CommandId& command) {
        return {{"actual_amount", actual_amount}, {"command", command.str()}};
    }

    static bj::object command_body(const CommandId& command) {
        return {{"command", command.str()}};
    }

    static bj::object role_body(std::string role_name, std::uint64_t permissions,
                                std::uint32_t depth, const CommandId& command) {
        return {{"role_name", std::move(role_name)},
                {"permissions", permissions},
                {"max_delegation_depth", depth},
                {"command", command.str()}};
    }

    static bj::object issue_body(PrincipalId principal, std::string role_name,
                                 std::uint64_t role_revision,
                                 std::uint64_t extra_permissions, const CommandId& command) {
        return {{"principal", principal.str()},
                {"role_name", std::move(role_name)},
                {"role_revision", role_revision},
                {"extra_permissions", extra_permissions},
                {"command", command.str()}};
    }

    static bj::object downgrade_body(std::int64_t amount, const CommandId& command) {
        return {{"amount", amount}, {"command", command.str()}};
    }

    PgFixture& pg;
    cell::TenantId tenant;
    PrincipalId owner;
    PrincipalId restricted;
    world::WorldId world;
    std::filesystem::path dir;
    std::shared_ptr<bp::PostgresBudgetStore> store;
    std::unique_ptr<api::Server> server;
    std::uint16_t port{};
};

// Finds one node object by kind (and optional partition id) in a list response.
std::optional<bj::object> find_node(const bj::object& body, std::string_view kind,
                                    std::optional<std::int32_t> partition = std::nullopt) {
    for (const auto& item : body.at("nodes").as_array()) {
        const auto& node = item.as_object();
        if (jstr(node.at("kind")) != kind) continue;
        if (partition && number(node.at("partition")) != *partition) continue;
        return node;
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("F4 budget HTTP lifecycle, tree, reservations, governance and carry",
          "[integration][api][cell][budget]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL budget HTTP e2e skipped");
    BudgetApiFixture api{*pg, true};

    const std::int64_t p1_start = pg->now - 3600000;
    const std::int64_t p1_end = pg->now + 3600000;
    const std::int64_t p2_start = p1_end;
    const std::int64_t p2_end = p1_end + 3600000;
    const std::string credit = "credit";
    const auto p1 = api.period_path(credit, 1);
    const auto p2 = api.period_path(credit, 2);

    // ── Period open, replay and digest conflict ────────────────────────────
    const auto open_cmd = pg->next_id<CommandId>();
    const auto open_request = BudgetApiFixture::open_body(credit, 1, p1_start, p1_end,
                                                          "carry", open_cmd);
    const auto opened = body_at(api.post("/v1/cell/budget/periods", open_request,
                                         "budget-owner-admin"), 201);
    CHECK(jstr(opened.at("state")) == "opened");
    CHECK_FALSE(opened.at("replayed").as_bool());
    CHECK(jstr(opened.at("tenant")) == api.tenant.str());
    const auto& opened_period = effect_of(opened);
    CHECK(jstr(opened_period.at("unit")) == credit);
    CHECK(number(opened_period.at("period_no")) == 1);
    CHECK(jstr(opened_period.at("state")) == "open");
    CHECK(jstr(opened_period.at("carryover_policy")) == "carry");
    CHECK(number(opened_period.at("starts_at_ms")) == p1_start);
    CHECK(number(opened_period.at("ends_at_ms")) == p1_end);
    CHECK(number(opened_period.at("carry_in_amount")) == 0);
    CHECK(number(opened_period.at("revision")) >= 1);
    const auto root_node = bg::BudgetNodeId::from_string(jstr(opened_period.at("root").as_object().at("node_id")));
    REQUIRE(root_node.has_value());
    CHECK(jstr(opened_period.at("root").as_object().at("kind")) == "tenant");
    CHECK(number(opened_period.at("root").as_object().at("limit")) == 0);
    CHECK(number(opened_period.at("root").as_object().at("available")) == 0);

    const auto replayed_open =
        body_at(api.post("/v1/cell/budget/periods", open_request, "budget-owner-admin"), 200);
    CHECK(replayed_open.at("replayed").as_bool());
    CHECK(jstr(replayed_open.at("state")) == "opened");
    CHECK(jstr(effect_of(replayed_open).at("root").as_object().at("node_id")) ==
          jstr(opened_period.at("root").as_object().at("node_id")));
    CHECK(number(effect_of(replayed_open).at("revision")) ==
          number(opened_period.at("revision")));

    auto mutated_open = open_request;
    mutated_open["ends_at_ms"] = p1_end + 1;
    require_error(api.post("/v1/cell/budget/periods", mutated_open, "budget-owner-admin"),
                  409, "budget.identity_conflict");

    // Invalid structure is rejected before storage.
    auto invalid_open = BudgetApiFixture::open_body(credit, 1, p1_end, p1_start, "carry",
                                                    pg->next_id<CommandId>());
    require_error(api.post("/v1/cell/budget/periods", invalid_open, "budget-owner-admin"),
                  400, "budget.invalid_window");
    auto invalid_policy = BudgetApiFixture::open_body(credit, 3, p1_start, p1_end, "bogus",
                                                      pg->next_id<CommandId>());
    require_error(api.post("/v1/cell/budget/periods", invalid_policy, "budget-owner-admin"),
                  400, "validation_failed");

    // First open by a fresh tenant bootstraps the authenticated caller as budget owner.
    const auto boot_permissions =
        body_at(api.get("/v1/cell/budget/permissions", "budget-owner-read"), 200);
    CHECK(jstr(boot_permissions.at("principal")) == api.owner.str());
    CHECK(boot_permissions.at("owner").as_bool());
    CHECK(number(boot_permissions.at("permissions")) ==
          static_cast<std::int64_t>(bg::budget_all_permissions));
    // Once an owner exists, another principal cannot open a period without the
    // manage_periods permission.
    require_error(api.post("/v1/cell/budget/periods",
                           BudgetApiFixture::open_body(credit, 3, p1_end, p2_end, "none",
                                                       pg->next_id<CommandId>()),
                           "budget-limited-admin"),
                  403, "budget.permission_denied");

    // ── Root grant (inbound entitlement) ───────────────────────────────────
    const auto grant_cmd = pg->next_id<CommandId>();
    const auto grant_request = BudgetApiFixture::grant_body(100, grant_cmd, "entitlement-1");
    const auto granted = body_at(
        api.post(api.period_sub(credit, 1, "/grants"), grant_request, "budget-owner-admin"), 200);
    CHECK(jstr(granted.at("state")) == "granted");
    CHECK_FALSE(granted.at("replayed").as_bool());
    const auto& granted_root = effect_of(granted).at("root").as_object();
    CHECK(number(granted_root.at("limit")) == 100);
    CHECK(number(granted_root.at("allocated")) == 0);
    CHECK(number(granted_root.at("consumed")) == 0);
    CHECK(number(granted_root.at("reserved")) == 0);
    CHECK(number(granted_root.at("available")) == 100);
    CHECK(jstr(effect_of(granted).at("entry").as_object().at("kind")) == "grant");
    CHECK(number(effect_of(granted).at("entry").as_object().at("amount")) == 100);
    CHECK(number(effect_of(granted).at("entry").as_object().at("limit_after")) == 100);
    CHECK(jstr(effect_of(granted).at("entry").as_object().at("actor")) == api.owner.str());

    const auto replayed_grant = body_at(
        api.post(api.period_sub(credit, 1, "/grants"), grant_request, "budget-owner-admin"), 200);
    CHECK(replayed_grant.at("replayed").as_bool());
    CHECK(number(effect_of(replayed_grant).at("root").as_object().at("limit")) == 100);
    require_error(api.post(api.period_sub(credit, 1, "/grants"),
                           BudgetApiFixture::grant_body(101, grant_cmd),
                           "budget-owner-admin"),
                  409, "budget.identity_conflict");
    require_error(api.post(api.period_sub(credit, 1, "/grants"),
                           BudgetApiFixture::grant_body(0, pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  400, "budget.invalid_amount");

    // ── Tree allocation: world and partition children ──────────────────────
    const auto allocate_world_cmd = pg->next_id<CommandId>();
    const auto allocated_world = body_at(
        api.post(api.period_sub(credit, 1, "/allocations"),
                 BudgetApiFixture::allocate_world_body(*root_node, api.world, 50,
                                                       allocate_world_cmd),
                 "budget-owner-admin"),
        200);
    CHECK(jstr(allocated_world.at("state")) == "allocated");
    const auto& allocation_effect = effect_of(allocated_world);
    CHECK(number(allocation_effect.at("parent").as_object().at("allocated")) == 50);
    CHECK(number(allocation_effect.at("parent").as_object().at("available")) == 50);
    CHECK(jstr(allocation_effect.at("child").as_object().at("kind")) == "world");
    CHECK(number(allocation_effect.at("child").as_object().at("limit")) == 50);
    CHECK(jstr(allocation_effect.at("child").as_object().at("world")) == api.world.str());
    REQUIRE(allocation_effect.at("entries").as_array().size() == 2);
    const auto world_node =
        bg::BudgetNodeId::from_string(jstr(allocation_effect.at("child").as_object().at("node_id")));
    REQUIRE(world_node.has_value());

    const auto allocate_partition_cmd = pg->next_id<CommandId>();
    const auto allocated_partition = body_at(
        api.post(api.period_sub(credit, 1, "/allocations"),
                 BudgetApiFixture::allocate_partition_body(*root_node, 7, 30,
                                                           allocate_partition_cmd),
                 "budget-owner-admin"),
        200);
    CHECK(number(effect_of(allocated_partition).at("parent").as_object().at("allocated")) == 80);
    CHECK(number(effect_of(allocated_partition).at("parent").as_object().at("available")) == 20);
    CHECK(jstr(effect_of(allocated_partition).at("child").as_object().at("kind")) == "partition");
    CHECK(number(effect_of(allocated_partition).at("child").as_object().at("partition")) == 7);
    CHECK(number(effect_of(allocated_partition).at("child").as_object().at("limit")) == 30);

    // ── Bounded node reads ─────────────────────────────────────────────────
    const auto nodes = body_at(
        api.get(api.period_sub(credit, 1, "/nodes"), "budget-owner-read"), 200);
    CHECK(jstr(nodes.at("tenant")) == api.tenant.str());
    CHECK(jstr(nodes.at("unit")) == credit);
    REQUIRE(nodes.at("nodes").as_array().size() == 3);
    CHECK_FALSE(nodes.at("truncated").as_bool());
    const auto listed_world = find_node(nodes, "world");
    REQUIRE(listed_world.has_value());
    CHECK(number(listed_world->at("limit")) == 50);
    CHECK(number(listed_world->at("available")) == 50);
    const auto listed_partition = find_node(nodes, "partition", 7);
    REQUIRE(listed_partition.has_value());
    CHECK(number(listed_partition->at("limit")) == 30);

    const auto filtered_nodes = body_at(
        api.get(api.period_sub(credit, 1, "/nodes") + "?kind=world", "budget-owner-read"),
        200);
    REQUIRE(filtered_nodes.at("nodes").as_array().size() == 1);
    CHECK(jstr(filtered_nodes.at("nodes").as_array()[0].as_object().at("kind")) == "world");

    const auto world_node_view = body_at(
        api.get(api.period_sub(credit, 1, "/nodes/" + world_node->str()),
                "budget-owner-read"),
        200);
    CHECK(jstr(world_node_view.at("node").as_object().at("node_id")) == world_node->str());
    CHECK(number(world_node_view.at("node").as_object().at("limit")) == 50);
    CHECK(number(world_node_view.at("node").as_object().at("consumed")) == 0);
    CHECK(number(world_node_view.at("node").as_object().at("available")) == 50);
    CHECK(jstr(world_node_view.at("node").as_object().at("parent")) == root_node->str());

    // ── Reserve / settle replay and over-available rejection ───────────────
    const auto reserve_cmd = pg->next_id<CommandId>();
    const auto reserve_request = BudgetApiFixture::reserve_body(*world_node, 20, reserve_cmd);
    const auto reserved = body_at(
        api.post(api.period_sub(credit, 1, "/reserve"), reserve_request,
                 "budget-owner-reply"),
        200);
    CHECK(jstr(reserved.at("state")) == "reserved");
    CHECK_FALSE(reserved.at("replayed").as_bool());
    const auto& reservation = effect_of(reserved).at("reservation").as_object();
    CHECK(jstr(reservation.at("state")) == "reserved");
    CHECK(number(reservation.at("amount")) == 20);
    CHECK(number(effect_of(reserved).at("node").as_object().at("reserved")) == 20);
    CHECK(number(effect_of(reserved).at("node").as_object().at("available")) == 30);
    CHECK(jstr(effect_of(reserved).at("entry").as_object().at("kind")) == "reserve");
    const auto reservation_id = bg::BudgetReservationId::from_string(
        jstr(reservation.at("reservation_id")));
    REQUIRE(reservation_id.has_value());

    const auto replayed_reserve = body_at(
        api.post(api.period_sub(credit, 1, "/reserve"), reserve_request,
                 "budget-owner-reply"),
        200);
    CHECK(replayed_reserve.at("replayed").as_bool());
    CHECK(jstr(effect_of(replayed_reserve).at("reservation").as_object().at("reservation_id")) ==
          reservation_id->str());
    CHECK(number(effect_of(replayed_reserve).at("node").as_object().at("reserved")) == 20);

    require_error(api.post(api.period_sub(credit, 1, "/reserve"),
                           BudgetApiFixture::reserve_body(*world_node, 999,
                                                          pg->next_id<CommandId>()),
                           "budget-owner-reply"),
                  409, "budget.insufficient_available");

    const auto settle_cmd = pg->next_id<CommandId>();
    const auto settle_path =
        api.period_sub(credit, 1, "/reservations/" + reservation_id->str() + "/settle");
    const auto settle_request = BudgetApiFixture::settle_body(10, settle_cmd);
    const auto settled = body_at(
        api.post(settle_path, settle_request, "budget-owner-reply"), 200);
    CHECK(jstr(settled.at("state")) == "settled");
    CHECK(jstr(effect_of(settled).at("reservation").as_object().at("state")) == "settled");
    CHECK(number(effect_of(settled).at("reservation").as_object().at("settled_amount")) == 10);
    CHECK(number(effect_of(settled).at("node").as_object().at("reserved")) == 0);
    CHECK(number(effect_of(settled).at("node").as_object().at("consumed")) == 10);
    CHECK(number(effect_of(settled).at("node").as_object().at("available")) == 40);
    CHECK(jstr(effect_of(settled).at("entry").as_object().at("kind")) == "settle");
    CHECK(number(effect_of(settled).at("entry").as_object().at("consumed_delta")) == 10);

    const auto replayed_settle = body_at(
        api.post(settle_path, settle_request, "budget-owner-reply"), 200);
    CHECK(replayed_settle.at("replayed").as_bool());
    CHECK(number(effect_of(replayed_settle).at("node").as_object().at("consumed")) == 10);
    require_error(api.post(settle_path, BudgetApiFixture::settle_body(10,
                                                                      pg->next_id<CommandId>()),
                           "budget-owner-reply"),
                  409, "budget.reservation_conflict");

    const auto settled_node = body_at(
        api.get(api.period_sub(credit, 1, "/nodes/" + world_node->str()),
                "budget-owner-read"),
        200);
    CHECK(number(settled_node.at("node").as_object().at("consumed")) == 10);
    CHECK(number(settled_node.at("node").as_object().at("reserved")) == 0);
    CHECK(number(settled_node.at("node").as_object().at("available")) == 40);
    CHECK(number(settled_node.at("node").as_object().at("revision")) > 0);

    // ── Usage reconciliation over immutable entries ────────────────────────
    const auto usage = body_at(
        api.get(api.period_sub(credit, 1, "/usage") + "?node=" + world_node->str(),
                "budget-owner-read"),
        200);
    const auto& usage_body = usage.at("usage").as_object();
    CHECK(usage_body.at("reconciled").as_bool());
    CHECK(number(usage_body.at("entries_scanned")) >= 3);
    CHECK(number(usage_body.at("node").as_object().at("consumed")) == 10);
    CHECK(number(usage_body.at("node").as_object().at("reserved")) == 0);
    CHECK(number(usage_body.at("node").as_object().at("available")) == 40);
    REQUIRE_FALSE(usage_body.at("entry_totals").as_array().empty());
    bool saw_reserve = false;
    bool saw_settle = false;
    for (const auto& item : usage_body.at("entry_totals").as_array()) {
        const auto& total = item.as_object();
        if (jstr(total.at("kind")) == "reserve") {
            saw_reserve = true;
            CHECK(number(total.at("amount")) == 20);
            CHECK(number(total.at("count")) == 1);
        }
        if (jstr(total.at("kind")) == "settle") {
            saw_settle = true;
            CHECK(number(total.at("amount")) == 10);
        }
    }
    CHECK(saw_reserve);
    CHECK(saw_settle);

    const auto entries = body_at(
        api.get(api.period_sub(credit, 1, "/entries") + "?node=" + world_node->str(),
                "budget-owner-read"),
        200);
    CHECK_FALSE(entries.at("truncated").as_bool());
    REQUIRE(entries.at("entries").as_array().size() >= 3);
    for (const auto& item : entries.at("entries").as_array()) {
        const auto& entry = item.as_object();
        CHECK_FALSE(jstr(entry.at("entry_id")).empty());
        CHECK_FALSE(jstr(entry.at("kind")).empty());
        CHECK((jstr(entry.at("actor")) == api.owner.str() ||
               jstr(entry.at("actor")) == api.restricted.str()));
        CHECK(number(entry.at("at_ms")) > 0);
    }

    const auto root_usage = body_at(
        api.get(api.period_sub(credit, 1, "/usage") + "?node=" + root_node->str(),
                "budget-owner-read"),
        200);
    CHECK(root_usage.at("usage").as_object().at("reconciled").as_bool());
    CHECK(number(root_usage.at("usage").as_object().at("node").as_object().at("allocated")) == 80);

    // ── Role publication, grant issuance and privilege escalation refusal ──
    const auto role_cmd = pg->next_id<CommandId>();
    const auto role = body_at(
        api.post("/v1/cell/budget/roles",
                 BudgetApiFixture::role_body("reader", bg::budget_perm_read, 0, role_cmd),
                 "budget-owner-admin"),
        200);
    CHECK(jstr(role.at("state")) == "role_published");
    CHECK(jstr(effect_of(role).at("role").as_object().at("role_name")) == "reader");
    CHECK(number(effect_of(role).at("role").as_object().at("permissions")) ==
          static_cast<std::int64_t>(bg::budget_perm_read));
    CHECK(number(effect_of(role).at("role").as_object().at("revision")) == 1);
    CHECK(number(effect_of(role).at("role").as_object().at("max_delegation_depth")) == 0);

    const auto issue_cmd = pg->next_id<CommandId>();
    const auto issued = body_at(
        api.post("/v1/cell/budget/role-grants",
                 BudgetApiFixture::issue_body(api.restricted, "reader", 1, 0, issue_cmd),
                 "budget-owner-admin"),
        200);
    CHECK(jstr(issued.at("state")) == "grant_issued");
    const auto& issued_grant = effect_of(issued).at("grant").as_object();
    CHECK(jstr(issued_grant.at("principal")) == api.restricted.str());
    CHECK(jstr(issued_grant.at("role_name")) == "reader");
    CHECK(number(issued_grant.at("effective_permissions")) ==
          static_cast<std::int64_t>(bg::budget_perm_read));
    CHECK(number(issued_grant.at("depth")) == 0);
    CHECK(number(issued_grant.at("remaining_depth")) == 0);
    CHECK(issued_grant.at("revoked_at_ms").is_null());
    const auto grant_id = bg::BudgetGrantId::from_string(jstr(issued_grant.at("grant_id")));

    // Governance list keyset walks and strict query parameter validation.
    const auto publish_alpha = body_at(
        api.post("/v1/cell/budget/roles",
                 BudgetApiFixture::role_body("alpha", bg::budget_perm_read, 0,
                                             pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        200);
    CHECK(jstr(publish_alpha.at("state")) == "role_published");
    const auto all_roles = body_at(api.get("/v1/cell/budget/roles", "budget-owner-read"), 200);
    REQUIRE(all_roles.at("roles").as_array().size() >= 2);
    {
        std::vector<std::string> seen;
        std::string cursor_role;
        std::string cursor_rev;
        while (true) {
            std::string target = "/v1/cell/budget/roles?limit=1";
            if (!cursor_role.empty()) {
                target += "&after_role=" + cursor_role + "&after_revision=" + cursor_rev;
            }
            const auto page = body_at(api.get(target, "budget-owner-read"), 200);
            REQUIRE(page.at("roles").as_array().size() == 1);
            const auto& row = page.at("roles").as_array()[0].as_object();
            const auto name = jstr(row.at("role_name"));
            const auto key = name + ":" + std::to_string(number(row.at("revision")));
            CHECK(std::find(seen.begin(), seen.end(), key) == seen.end());
            seen.push_back(key);
            if (!page.at("truncated").as_bool()) break;
            cursor_role = name;
            cursor_rev = std::to_string(number(row.at("revision")));
        }
        CHECK(seen.size() == all_roles.at("roles").as_array().size());
    }
    for (const char* target : {
             "/v1/cell/budget/roles?limit=",
             "/v1/cell/budget/roles?limit=0",
             "/v1/cell/budget/roles?limit=129",
             "/v1/cell/budget/roles?after_role=alpha",
             "/v1/cell/budget/roles?after_revision=1",
             "/v1/cell/budget/roles?after_role=",
             "/v1/cell/budget/roles?after_role=BadName&after_revision=1",
             "/v1/cell/budget/roles?after_role=alpha&after_revision=",
             "/v1/cell/budget/roles?after_role=alpha&after_revision=0"}) {
        require_error(api.get(target, "budget-owner-read"), 400, "validation_failed");
    }

    const auto grants_page1 =
        body_at(api.get("/v1/cell/budget/role-grants?limit=1", "budget-owner-read"), 200);
    REQUIRE(grants_page1.at("grants").as_array().size() == 1);
    CHECK_FALSE(grants_page1.at("truncated").as_bool());
    const auto other_principal = pg->next_id<PrincipalId>();
    const auto filtered_grants = body_at(
        api.get("/v1/cell/budget/role-grants?principal=" + other_principal.str(),
                "budget-owner-read"),
        200);
    CHECK(filtered_grants.at("grants").as_array().empty());
    CHECK_FALSE(filtered_grants.at("truncated").as_bool());
    for (const std::string& target : {
             std::string{"/v1/cell/budget/role-grants?limit="},
             std::string{"/v1/cell/budget/role-grants?after_grant="},
             std::string{"/v1/cell/budget/role-grants?after_grant=00000000000000000000000000"},
             std::string{"/v1/cell/budget/role-grants?principal="},
             std::string{"/v1/cell/budget/role-grants?principal=00000000000000000000000000"}}) {
        require_error(api.get(target, "budget-owner-read"), 400, "validation_failed");
    }
    REQUIRE(grant_id.has_value());

    // The limited principal may read while its grant is live...
    const auto limited_nodes = body_at(
        api.get(api.period_sub(credit, 1, "/nodes"), "budget-limited-read"), 200);
    CHECK(limited_nodes.at("nodes").as_array().size() == 3);
    CHECK(body_at(api.get("/v1/cell/budget/permissions?principal=" + api.restricted.str(),
                          "budget-owner-read"),
                  200)
              .at("permissions")
              .to_number<std::int64_t>() ==
          static_cast<std::int64_t>(bg::budget_perm_read));
    // A reply-scoped token is not a permission grant: spending still needs budget.spend.
    require_error(api.post(api.period_sub(credit, 1, "/reserve"),
                           BudgetApiFixture::reserve_body(*world_node, 1,
                                                          pg->next_id<CommandId>()),
                           "budget-limited-reply"),
                  403, "budget.permission_denied");

    // ...but cannot allocate, publish roles, or escalate itself to allocate.
    require_error(api.post(api.period_sub(credit, 1, "/allocations"),
                           BudgetApiFixture::allocate_world_body(*root_node, api.world, 1,
                                                                 pg->next_id<CommandId>()),
                           "budget-limited-admin"),
                  403, "budget.permission_denied");
    require_error(api.post("/v1/cell/budget/roles",
                           BudgetApiFixture::role_body("allocator", bg::budget_perm_allocate,
                                                       0, pg->next_id<CommandId>()),
                           "budget-limited-admin"),
                  403, "budget.permission_denied");
    require_error(api.post("/v1/cell/budget/role-grants",
                           BudgetApiFixture::issue_body(api.restricted, "reader", 1,
                                                        bg::budget_perm_allocate,
                                                        pg->next_id<CommandId>()),
                           "budget-limited-admin"),
                  403, "budget.permission_denied");

    // Scope gates are independent of budget permissions.
    require_error(api.post(api.period_sub(credit, 1, "/allocations"),
                           BudgetApiFixture::allocate_world_body(*root_node, api.world, 1,
                                                                 pg->next_id<CommandId>()),
                           "budget-owner-read"),
                  403, "insufficient_scope");
    require_error(api.post("/v1/cell/budget/periods",
                           BudgetApiFixture::open_body(credit, 2, p1_end, p2_end, "none",
                                                       pg->next_id<CommandId>()),
                           "budget-owner-reply"),
                  403, "insufficient_scope");

    const auto limited_permissions = body_at(
        api.get("/v1/cell/budget/permissions?principal=" + api.restricted.str(),
                "budget-owner-read"),
        200);
    CHECK(jstr(limited_permissions.at("principal")) == api.restricted.str());
    CHECK_FALSE(limited_permissions.at("owner").as_bool());
    CHECK(number(limited_permissions.at("permissions")) ==
          static_cast<std::int64_t>(bg::budget_perm_read));
    REQUIRE(limited_permissions.at("grants").as_array().size() == 1);
    CHECK(jstr(limited_permissions.at("grants").as_array()[0].as_object().at("grant_id")) ==
          grant_id->str());

    const auto own_permissions =
        body_at(api.get("/v1/cell/budget/permissions", "budget-owner-read"), 200);
    CHECK(jstr(own_permissions.at("principal")) == api.owner.str());
    CHECK(own_permissions.at("owner").as_bool());
    CHECK((number(own_permissions.at("permissions")) &
           static_cast<std::int64_t>(bg::budget_perm_manage_periods)) != 0);
    CHECK(number(own_permissions.at("permissions")) ==
          static_cast<std::int64_t>(bg::budget_all_permissions));

    // ── Revocation is immediate ────────────────────────────────────────────
    const auto revoke = body_at(
        api.post("/v1/cell/budget/role-grants/" + grant_id->str() + "/revoke",
                 BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        200);
    CHECK(jstr(revoke.at("state")) == "grant_revoked");
    CHECK_FALSE(effect_of(revoke).at("grant").as_object().at("revoked_at_ms").is_null());
    CHECK(number(effect_of(revoke).at("revoked_descendants")) == 0);
    require_error(api.get(api.period_sub(credit, 1, "/nodes"), "budget-limited-read"),
                  403, "budget.permission_denied");

    // ── Close: outstanding reservation blocks, then carryover ──────────────
    const auto outstanding_reserve_cmd = pg->next_id<CommandId>();
    const auto outstanding_reserve = body_at(
        api.post(api.period_sub(credit, 1, "/reserve"),
                 BudgetApiFixture::reserve_body(*world_node, 5, outstanding_reserve_cmd),
                 "budget-owner-reply"),
        200);
    const auto outstanding_id = bg::BudgetReservationId::from_string(jstr(
        effect_of(outstanding_reserve).at("reservation").as_object().at("reservation_id")));
    REQUIRE(outstanding_id.has_value());
    CHECK(number(effect_of(outstanding_reserve).at("node").as_object().at("reserved")) == 5);

    const auto open_p2 = body_at(
        api.post("/v1/cell/budget/periods",
                 BudgetApiFixture::open_body(credit, 2, p2_start, p2_end, "none",
                                             pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        201);
    CHECK(jstr(effect_of(open_p2).at("state")) == "open");
    CHECK(jstr(effect_of(open_p2).at("carryover_policy")) == "none");

    const auto begin_close = body_at(
        api.post(api.period_sub(credit, 1, "/begin-close"),
                 BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        200);
    CHECK(jstr(begin_close.at("state")) == "closing");
    CHECK(jstr(effect_of(begin_close).at("state")) == "closing");

    require_error(api.post(api.period_sub(credit, 1, "/close"),
                           BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  409, "budget.reservations_outstanding");
    require_error_one_of(api.post(api.period_sub(credit, 1, "/reserve"),
                                  BudgetApiFixture::reserve_body(*world_node, 1,
                                                                 pg->next_id<CommandId>()),
                                  "budget-owner-reply"),
                         409,
                         {"budget.period_closed", "budget.period_state_invalid",
                          "budget.period_transition_denied", "budget.period_state_conflict"});

    const auto settle_outstanding = body_at(
        api.post(api.period_sub(credit, 1,
                                "/reservations/" + outstanding_id->str() + "/settle"),
                 BudgetApiFixture::settle_body(5, pg->next_id<CommandId>()),
                 "budget-owner-reply"),
        200);
    CHECK(jstr(effect_of(settle_outstanding).at("reservation").as_object().at("state")) ==
          "settled");
    CHECK(number(effect_of(settle_outstanding).at("node").as_object().at("consumed")) == 15);

    const auto closed = body_at(
        api.post(api.period_sub(credit, 1, "/close"),
                 BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        200);
    CHECK(jstr(closed.at("state")) == "closed");
    CHECK(jstr(effect_of(closed).at("state")) == "closed");
    CHECK(number(effect_of(closed).at("revision")) >= 3);

    const auto p2_period = body_at(api.get(p2, "budget-owner-read"), 200);
    CHECK(jstr(p2_period.at("period").as_object().at("state")) == "open");
    CHECK(number(p2_period.at("period").as_object().at("carry_in_amount")) == 20);

    const auto p2_nodes = body_at(
        api.get(api.period_sub(credit, 2, "/nodes") + "?kind=tenant", "budget-owner-read"),
        200);
    REQUIRE(p2_nodes.at("nodes").as_array().size() == 1);
    CHECK(number(p2_nodes.at("nodes").as_array()[0].as_object().at("limit")) == 20);
    CHECK(number(p2_nodes.at("nodes").as_array()[0].as_object().at("available")) == 20);

    require_error_one_of(api.post(api.period_sub(credit, 1, "/reserve"),
                                  BudgetApiFixture::reserve_body(*world_node, 1,
                                                                 pg->next_id<CommandId>()),
                                  "budget-owner-reply"),
                         409,
                         {"budget.period_closed", "budget.period_state_invalid",
                          "budget.period_transition_denied", "budget.period_state_conflict"});

    const auto closed_period = body_at(api.get(p1, "budget-owner-read"), 200);
    CHECK(jstr(closed_period.at("period").as_object().at("state")) == "closed");

    const auto period_list = body_at(
        api.get("/v1/cell/budget/periods?unit=" + credit, "budget-owner-read"), 200);
    REQUIRE(period_list.at("periods").as_array().size() == 2);
    CHECK_FALSE(period_list.at("truncated").as_bool());
    bool listed_closed = false;
    bool listed_open = false;
    for (const auto& item : period_list.at("periods").as_array()) {
        const auto& period = item.as_object();
        if (number(period.at("period_no")) == 1) {
            listed_closed = jstr(period.at("state")) == "closed";
        }
        if (number(period.at("period_no")) == 2) {
            listed_open = jstr(period.at("state")) == "open";
        }
    }
    CHECK(listed_closed);
    CHECK(listed_open);

    // ── Root downgrade preserves committed and in-flight usage ─────────────
    const std::string cpu = "cpu";
    const auto cpu_open = body_at(
        api.post("/v1/cell/budget/periods",
                 BudgetApiFixture::open_body(cpu, 1, p1_start, p1_end, "none",
                                             pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        201);
    const auto cpu_root = bg::BudgetNodeId::from_string(jstr(effect_of(cpu_open)
                                                                 .at("root")
                                                                 .as_object()
                                                                 .at("node_id")));
    REQUIRE(cpu_root.has_value());
    const auto cpu_grant = body_at(
        api.post(api.period_sub(cpu, 1, "/grants"),
                 BudgetApiFixture::grant_body(100, pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        200);
    CHECK(number(effect_of(cpu_grant).at("root").as_object().at("limit")) == 100);

    const auto cpu_allocated = body_at(
        api.post(api.period_sub(cpu, 1, "/allocations"),
                 BudgetApiFixture::allocate_world_body(*cpu_root, api.world, 50,
                                                       pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        200);
    CHECK(number(effect_of(cpu_allocated).at("parent").as_object().at("available")) == 50);
    const auto cpu_world =
        bg::BudgetNodeId::from_string(jstr(effect_of(cpu_allocated)
                                               .at("child")
                                               .as_object()
                                               .at("node_id")));
    REQUIRE(cpu_world.has_value());

    const auto cpu_reserved = body_at(
        api.post(api.period_sub(cpu, 1, "/reserve"),
                 BudgetApiFixture::reserve_body(*cpu_world, 10, pg->next_id<CommandId>()),
                 "budget-owner-reply"),
        200);
    const auto cpu_reservation_id = bg::BudgetReservationId::from_string(jstr(
        effect_of(cpu_reserved).at("reservation").as_object().at("reservation_id")));
    REQUIRE(cpu_reservation_id.has_value());
    const auto cpu_settled = body_at(
        api.post(api.period_sub(cpu, 1, "/reservations/" + cpu_reservation_id->str() +
                                   "/settle"),
                 BudgetApiFixture::settle_body(10, pg->next_id<CommandId>()),
                 "budget-owner-reply"),
        200);
    CHECK(number(effect_of(cpu_settled).at("node").as_object().at("consumed")) == 10);

    const auto downgraded = body_at(
        api.post(api.period_sub(cpu, 1, "/downgrade"),
                 BudgetApiFixture::downgrade_body(50, pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        200);
    CHECK(jstr(downgraded.at("state")) == "downgraded");
    const auto& downgraded_root = effect_of(downgraded).at("root").as_object();
    CHECK(number(downgraded_root.at("limit")) == 50);
    CHECK(number(downgraded_root.at("allocated")) == 50);
    CHECK(number(downgraded_root.at("consumed")) == 0);
    CHECK(number(downgraded_root.at("available")) == 0);
    CHECK(jstr(effect_of(downgraded).at("entry").as_object().at("kind")) == "downgrade");
    CHECK(number(effect_of(downgraded).at("entry").as_object().at("limit_delta")) == -50);

    const auto cpu_world_after = body_at(
        api.get(api.period_sub(cpu, 1, "/nodes/" + cpu_world->str()), "budget-owner-read"),
        200);
    CHECK(number(cpu_world_after.at("node").as_object().at("consumed")) == 10);
    CHECK(number(cpu_world_after.at("node").as_object().at("reserved")) == 0);
    CHECK(number(cpu_world_after.at("node").as_object().at("limit")) == 50);
    CHECK(number(cpu_world_after.at("node").as_object().at("available")) == 40);

    require_error(api.post(api.period_sub(cpu, 1, "/downgrade"),
                           BudgetApiFixture::downgrade_body(1, pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  409, "budget.insufficient_available");

    const auto cpu_root_view = body_at(
        api.get(api.period_sub(cpu, 1, "/nodes/" + cpu_root->str()), "budget-owner-read"),
        200);
    CHECK(number(cpu_root_view.at("node").as_object().at("limit")) == 50);
    CHECK(number(cpu_root_view.at("node").as_object().at("allocated")) == 50);
    CHECK(number(cpu_root_view.at("node").as_object().at("consumed")) == 0);
    CHECK(number(cpu_root_view.at("node").as_object().at("available")) == 0);

    const auto cpu_usage = body_at(
        api.get(api.period_sub(cpu, 1, "/usage") + "?node=" + cpu_world->str(),
                "budget-owner-read"),
        200);
    CHECK(cpu_usage.at("usage").as_object().at("reconciled").as_bool());
    CHECK(number(cpu_usage.at("usage").as_object().at("node").as_object().at("consumed")) == 10);

    // ── Owner governance ───────────────────────────────────────────────────
    const auto owners = body_at(api.get("/v1/cell/budget/owners", "budget-owner-read"), 200);
    REQUIRE(owners.at("owners").as_array().size() == 1);
    CHECK(jstr(owners.at("owners").as_array()[0].as_object().at("principal")) ==
          api.owner.str());
    require_error(api.post("/v1/cell/budget/owners",
                           bj::object{{"principal", api.restricted.str()},
                                      {"command", pg->next_id<CommandId>().str()}},
                           "budget-limited-admin"),
                  403, "budget.permission_denied");

    const auto added_owner = body_at(
        api.post("/v1/cell/budget/owners",
                 bj::object{{"principal", api.restricted.str()},
                            {"command", pg->next_id<CommandId>().str()}},
                 "budget-owner-admin"),
        200);
    CHECK(jstr(added_owner.at("state")) == "owner_added");
    CHECK(jstr(effect_of(added_owner).at("owner").as_object().at("principal")) ==
          api.restricted.str());
    CHECK(number(effect_of(added_owner).at("owners_remaining")) == 2);

    const auto owners_p1 =
        body_at(api.get("/v1/cell/budget/owners?limit=1", "budget-owner-read"), 200);
    REQUIRE(owners_p1.at("owners").as_array().size() == 1);
    CHECK(owners_p1.at("truncated").as_bool());
    const auto owner_cursor = jstr(owners_p1.at("owners").as_array()[0].as_object().at("principal"));
    const auto owners_p2 = body_at(
        api.get("/v1/cell/budget/owners?limit=1&after_principal=" + owner_cursor,
                "budget-owner-read"),
        200);
    REQUIRE(owners_p2.at("owners").as_array().size() == 1);
    CHECK(jstr(owners_p2.at("owners").as_array()[0].as_object().at("principal")) != owner_cursor);
    CHECK_FALSE(owners_p2.at("truncated").as_bool());
    for (const char* target : {
             "/v1/cell/budget/owners?limit=",
             "/v1/cell/budget/owners?limit=0",
             "/v1/cell/budget/owners?after_principal=",
             "/v1/cell/budget/owners?after_principal=00000000000000000000000000"}) {
        require_error(api.get(target, "budget-owner-read"), 400, "validation_failed");
    }

    const auto removed_owner = body_at(
        api.post("/v1/cell/budget/owners/" + api.restricted.str() + "/remove",
                 BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        200);
    CHECK(jstr(removed_owner.at("state")) == "owner_removed");
    CHECK(number(effect_of(removed_owner).at("owners_remaining")) == 1);
    require_error(api.post("/v1/cell/budget/owners/" + api.owner.str() + "/remove",
                           BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  409, "budget.last_owner");
}

TEST_CASE("F4 budget HTTP escrow transfer, reservation audit and period report",
          "[integration][api][cell][budget]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL budget HTTP e2e skipped");
    BudgetApiFixture api{*pg, true};
    const std::string credit = "credit";
    const std::int64_t p1_start = pg->now - 3600000;
    const std::int64_t p1_end = pg->now + 3600000;
    const auto p1 = api.period_path(credit, 1);
    const auto sub = [&](std::string_view suffix) { return api.period_sub(credit, 1, suffix); };

    auto opened = body_at(api.post("/v1/cell/budget/periods",
                                   BudgetApiFixture::open_body(credit, 1, p1_start, p1_end,
                                                               "none",
                                                               pg->next_id<CommandId>()),
                                   "budget-owner-admin"),
                          201);
    const auto root_node = bg::BudgetNodeId::from_string(
        jstr(effect_of(opened).at("root").as_object().at("node_id")));
    REQUIRE(root_node.has_value());
    body_at(api.post(sub("/grants"),
                     BudgetApiFixture::grant_body(100, pg->next_id<CommandId>()),
                     "budget-owner-admin"),
            200);
    auto allocated_world = body_at(
        api.post(sub("/allocations"),
                 BudgetApiFixture::allocate_world_body(*root_node, api.world, 50,
                                                       pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        200);
    const auto world_node = bg::BudgetNodeId::from_string(
        jstr(effect_of(allocated_world).at("child").as_object().at("node_id")));
    REQUIRE(world_node.has_value());
    auto allocated_p3 = body_at(
        api.post(sub("/allocations"),
                 BudgetApiFixture::allocate_partition_body(*world_node, 3, 30,
                                                           pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        200);
    const auto p3_node = bg::BudgetNodeId::from_string(
        jstr(effect_of(allocated_p3).at("child").as_object().at("node_id")));
    REQUIRE(p3_node.has_value());
    auto allocated_p7 = body_at(
        api.post(sub("/allocations"),
                 BudgetApiFixture::allocate_partition_body(*root_node, 7, 20,
                                                           pg->next_id<CommandId>()),
                 "budget-owner-admin"),
        200);
    const auto p7_node = bg::BudgetNodeId::from_string(
        jstr(effect_of(allocated_p7).at("child").as_object().at("node_id")));
    REQUIRE(p7_node.has_value());

    // Three reservations: world 10 reserved, p7 5 -> settle 4, world 6 -> release.
    const auto reserved_world = body_at(
        api.post(sub("/reserve"),
                 BudgetApiFixture::reserve_body(*world_node, 10, pg->next_id<CommandId>()),
                 "budget-owner-reply"),
        200);
    const auto world_reserved_id = bg::BudgetReservationId::from_string(jstr(
        effect_of(reserved_world).at("reservation").as_object().at("reservation_id")));
    REQUIRE(world_reserved_id.has_value());
    const auto reserved_p7 = body_at(
        api.post(sub("/reserve"),
                 BudgetApiFixture::reserve_body(*p7_node, 5, pg->next_id<CommandId>()),
                 "budget-owner-reply"),
        200);
    const auto p7_reserved_id = bg::BudgetReservationId::from_string(jstr(
        effect_of(reserved_p7).at("reservation").as_object().at("reservation_id")));
    REQUIRE(p7_reserved_id.has_value());
    const auto settled_p7 = body_at(
        api.post(sub("/reservations/" + p7_reserved_id->str() + "/settle"),
                 BudgetApiFixture::settle_body(4, pg->next_id<CommandId>()),
                 "budget-owner-reply"),
        200);
    CHECK(jstr(effect_of(settled_p7).at("reservation").as_object().at("state")) == "settled");
    CHECK(number(effect_of(settled_p7).at("node").as_object().at("consumed")) == 4);
    const auto released_world = body_at(
        api.post(sub("/reserve"),
                 BudgetApiFixture::reserve_body(*world_node, 6, pg->next_id<CommandId>()),
                 "budget-owner-reply"),
        200);
    const auto world_released_id = bg::BudgetReservationId::from_string(jstr(
        effect_of(released_world).at("reservation").as_object().at("reservation_id")));
    REQUIRE(world_released_id.has_value());
    body_at(api.post(sub("/reservations/" + world_released_id->str() + "/release"),
                     BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                     "budget-owner-reply"),
            200);

    // ── Escrow transfer: p7 (root child) -> p3 (world child), 5 unused units ──
    const auto transfer_body = [&](bg::BudgetNodeId source, bg::BudgetNodeId target,
                                   std::int64_t amount, const CommandId& command) {
        return bj::object{{"source_node", source.str()},
                          {"target_node", target.str()},
                          {"amount", amount},
                          {"command", command.str()}};
    };
    require_error(api.post(sub("/transfers"),
                           transfer_body(*p7_node, *p3_node, 5, pg->next_id<CommandId>()),
                           "budget-owner-read"),
                  403, "insufficient_scope");
    require_error(api.post(sub("/transfers"),
                           transfer_body(*p7_node, *p3_node, 5, pg->next_id<CommandId>()),
                           "budget-owner-reply"),
                  403, "insufficient_scope");
    const auto transfer_cmd = pg->next_id<CommandId>();
    const auto transfer_request = transfer_body(*p7_node, *p3_node, 5, transfer_cmd);
    const auto transferred = body_at(
        api.post(sub("/transfers"), transfer_request, "budget-owner-admin"), 200);
    CHECK(jstr(transferred.at("state")) == "transferred");
    CHECK_FALSE(transferred.at("replayed").as_bool());
    const auto& transfer_effect = effect_of(transferred);
    CHECK(jstr(transfer_effect.at("source").as_object().at("node_id")) == p7_node->str());
    CHECK(number(transfer_effect.at("source").as_object().at("limit")) == 15);
    CHECK(number(transfer_effect.at("source").as_object().at("consumed")) == 4);
    CHECK(jstr(transfer_effect.at("target").as_object().at("node_id")) == p3_node->str());
    CHECK(number(transfer_effect.at("target").as_object().at("limit")) == 35);
    REQUIRE(transfer_effect.at("entries").as_array().size() == 4);
    const auto& transfer_entries = transfer_effect.at("entries").as_array();
    CHECK(jstr(transfer_entries[0].as_object().at("node_id")) == p7_node->str());
    CHECK(jstr(transfer_entries[0].as_object().at("kind")) == "transfer_out");
    CHECK(number(transfer_entries[0].as_object().at("limit_delta")) == -5);
    CHECK(jstr(transfer_entries[1].as_object().at("node_id")) == p3_node->str());
    CHECK(jstr(transfer_entries[1].as_object().at("kind")) == "transfer_in");
    CHECK(number(transfer_entries[1].as_object().at("limit_delta")) == 5);
    CHECK(jstr(transfer_entries[2].as_object().at("node_id")) == root_node->str());
    CHECK(jstr(transfer_entries[2].as_object().at("kind")) == "transfer_out");
    CHECK(number(transfer_entries[2].as_object().at("allocated_delta")) == -5);
    CHECK(jstr(transfer_entries[3].as_object().at("node_id")) == world_node->str());
    CHECK(jstr(transfer_entries[3].as_object().at("kind")) == "transfer_in");
    CHECK(number(transfer_entries[3].as_object().at("allocated_delta")) == 5);

    const auto transfer_replay = body_at(
        api.post(sub("/transfers"), transfer_request, "budget-owner-admin"), 200);
    CHECK(transfer_replay.at("replayed").as_bool());
    CHECK(jstr(effect_of(transfer_replay).at("source").as_object().at("node_id")) ==
          p7_node->str());
    CHECK(number(effect_of(transfer_replay).at("source").as_object().at("limit")) == 15);
    REQUIRE(effect_of(transfer_replay).at("entries").as_array().size() == 4);
    require_error(api.post(sub("/transfers"),
                           transfer_body(*p7_node, *p3_node, 6, transfer_cmd),
                           "budget-owner-admin"),
                  409, "budget.identity_conflict");
    require_error(api.post(sub("/transfers"),
                           transfer_body(*root_node, *p3_node, 1, pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  400, "budget.invalid_transfer");
    require_error(api.post(sub("/transfers"),
                           transfer_body(*world_node, *p3_node, 1, pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  400, "budget.invalid_transfer");
    require_error(api.post(sub("/transfers"),
                           transfer_body(*p7_node, *p7_node, 1, pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  400, "budget.invalid_transfer");
    require_error(api.post(sub("/transfers"),
                           transfer_body(*p7_node, *p3_node, 0, pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  400, "budget.invalid_amount");
    // world available after the transfer is 50 - 35 - 10 reserved = 5; 6 would overfund
    // the target's parent even though the source still has 11 available.
    require_error(api.post(sub("/transfers"),
                           transfer_body(*p7_node, *p3_node, 6, pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  409, "budget.insufficient_available");

    // ── Reservation audit over HTTP ──────────────────────────────────────────
    require_error(api.get(sub("/reservations"), "budget-owner-reply"), 403,
                  "insufficient_scope");
    const auto reservations = body_at(
        api.get(sub("/reservations"), "budget-owner-read"), 200);
    CHECK(jstr(reservations.at("tenant")) == api.tenant.str());
    CHECK(jstr(reservations.at("unit")) == credit);
    REQUIRE(reservations.at("reservations").as_array().size() == 3);
    CHECK_FALSE(reservations.at("truncated").as_bool());
    bool saw_reserved = false;
    bool saw_settled = false;
    bool saw_released = false;
    for (const auto& item : reservations.at("reservations").as_array()) {
        const auto& row = item.as_object();
        const auto state = jstr(row.at("state"));
        if (state == "reserved") saw_reserved = true;
        if (state == "settled") {
            saw_settled = true;
            CHECK(number(row.at("settled_amount")) == 4);
        }
        if (state == "released") {
            saw_released = true;
            CHECK(row.at("settled_amount").is_null());
        }
    }
    CHECK(saw_reserved);
    CHECK(saw_settled);
    CHECK(saw_released);

    const auto filtered_settled = body_at(
        api.get(sub("/reservations") + "?state=settled&node=" + p7_node->str(),
                "budget-owner-read"),
        200);
    REQUIRE(filtered_settled.at("reservations").as_array().size() == 1);
    CHECK(jstr(filtered_settled.at("reservations").as_array()[0].as_object().at(
                   "reservation_id")) == p7_reserved_id->str());
    const auto filtered_node = body_at(
        api.get(sub("/reservations") + "?node=" + world_node->str(), "budget-owner-read"),
        200);
    REQUIRE(filtered_node.at("reservations").as_array().size() == 2);

    const auto first_page = body_at(
        api.get(sub("/reservations") + "?limit=1", "budget-owner-read"), 200);
    CHECK(first_page.at("truncated").as_bool());
    REQUIRE(first_page.at("reservations").as_array().size() == 1);
    const std::string first_id =
        jstr(first_page.at("reservations").as_array()[0].as_object().at("reservation_id"));
    const auto second_page = body_at(
        api.get(sub("/reservations") + "?limit=1&after_reservation=" + first_id,
                "budget-owner-read"),
        200);
    REQUIRE(second_page.at("reservations").as_array().size() == 1);
    CHECK(jstr(second_page.at("reservations").as_array()[0].as_object().at(
                   "reservation_id")) != first_id);

    require_error(api.get(sub("/reservations") + "?state=bogus", "budget-owner-read"),
                  400, "validation_failed");
    require_error(api.get(sub("/reservations") + "?limit=0", "budget-owner-read"), 400,
                  "validation_failed");
    require_error(api.get(sub("/reservations") + "?limit=257", "budget-owner-read"), 400,
                  "validation_failed");
    require_error(api.get(sub("/reservations") + "?node=not-a-ulid", "budget-owner-read"),
                  400, "validation_failed");
    require_error(api.get(sub("/reservations") + "?after_reservation=not-a-ulid",
                           "budget-owner-read"),
                  400, "validation_failed");
    require_error(api.get(sub("/reservations"), "budget-limited-read"), 403,
                  "budget.permission_denied");

    // ── Period report over HTTP ──────────────────────────────────────────────
    require_error(api.get(sub("/report"), "budget-owner-reply"), 403,
                  "insufficient_scope");
    const auto report_body = body_at(api.get(sub("/report"), "budget-owner-read"), 200);
    CHECK(jstr(report_body.at("tenant")) == api.tenant.str());
    CHECK(jstr(report_body.at("unit")) == credit);
    const auto& report = report_body.at("report").as_object();
    CHECK(jstr(report.at("state")) == "open");
    CHECK(number(report.at("revision")) == 1);
    CHECK(number(report.at("node_count")) == 4);
    CHECK(number(report.at("limit_total")) == 200);
    CHECK(number(report.at("allocated_total")) == 100);
    CHECK(number(report.at("consumed_total")) == 4);
    CHECK(number(report.at("reserved_total")) == 10);
    CHECK(number(report.at("available_total")) == 86);
    CHECK(number(report.at("entries_scanned")) == 16);
    CHECK(report.at("reconciled").as_bool());
    bool saw_transfer_out = false;
    bool saw_transfer_in = false;
    for (const auto& item : report.at("entry_totals").as_array()) {
        const auto& total = item.as_object();
        if (jstr(total.at("kind")) == "transfer_out") {
            saw_transfer_out = true;
            CHECK(number(total.at("count")) == 2);
            CHECK(number(total.at("amount")) == 10);
        }
        if (jstr(total.at("kind")) == "transfer_in") {
            saw_transfer_in = true;
            CHECK(number(total.at("count")) == 2);
            CHECK(number(total.at("amount")) == 10);
        }
    }
    CHECK(saw_transfer_out);
    CHECK(saw_transfer_in);
    require_error(api.get(api.period_sub(credit, 2, "/report"), "budget-owner-read"), 404,
                  "budget.period_not_found");
    require_error(api.get(sub("/report"), "budget-limited-read"), 403,
                  "budget.permission_denied");
    // Usage unchanged and still reconciled for the moved nodes.
    for (const auto node : {*root_node, *world_node, *p3_node, *p7_node}) {
        const auto usage = body_at(
            api.get(sub("/usage") + "?node=" + node.str(), "budget-owner-read"), 200);
        CHECK(usage.at("usage").as_object().at("reconciled").as_bool());
    }
    // Sanity: the period path itself is unaffected by the new sub-resources.
    CHECK(jstr(body_at(api.get(p1, "budget-owner-read"), 200).at("period").as_object().at(
                   "state")) == "open");
}

TEST_CASE("F4 budget HTTP lease reservations expire due TTL once with audit scan",
          "[integration][api][cell][budget]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL budget HTTP e2e skipped");
    BudgetApiFixture api{*pg, true};
    const std::string credit = "credit";
    const std::int64_t p1_start = pg->now - 3600000;
    const std::int64_t p1_end = pg->now + 3600000;
    const auto sub = [&](std::string_view suffix) { return api.period_sub(credit, 1, suffix); };

    auto opened = body_at(api.post("/v1/cell/budget/periods",
                                   BudgetApiFixture::open_body(credit, 1, p1_start, p1_end,
                                                               "none",
                                                               pg->next_id<CommandId>()),
                                   "budget-owner-admin"),
                          201);
    const auto root_node = bg::BudgetNodeId::from_string(
        jstr(effect_of(opened).at("root").as_object().at("node_id")));
    REQUIRE(root_node.has_value());
    body_at(api.post(sub("/grants"),
                     BudgetApiFixture::grant_body(500, pg->next_id<CommandId>()),
                     "budget-owner-admin"),
            200);

    // Manual reservations keep informational expiry and cannot be expired over HTTP.
    auto manual_body = BudgetApiFixture::reserve_body(*root_node, 100,
                                                      pg->next_id<CommandId>());
    manual_body["expires_at_ms"] = pg->now + 60000;
    const auto manual = body_at(
        api.post(sub("/reserve"), manual_body, "budget-owner-reply"), 200);
    CHECK(jstr(effect_of(manual).at("reservation").as_object().at("expiry_policy")) == "manual");
    const auto manual_id = bg::BudgetReservationId::from_string(jstr(
        effect_of(manual).at("reservation").as_object().at("reservation_id")));
    REQUIRE(manual_id.has_value());
    require_error(api.post(sub("/reservations/" + manual_id->str() + "/expire"),
                           BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  409, "budget.reservation_not_expirable");

    // A lease before its deadline is not due.
    auto early_body = BudgetApiFixture::reserve_body(*root_node, 50,
                                                     pg->next_id<CommandId>());
    early_body["expires_at_ms"] = pg->now + 60000;
    early_body["expiry_policy"] = "lease";
    const auto early = body_at(api.post(sub("/reserve"), early_body, "budget-owner-reply"),
                               200);
    CHECK(jstr(effect_of(early).at("reservation").as_object().at("expiry_policy")) == "lease");
    const auto early_id = bg::BudgetReservationId::from_string(jstr(
        effect_of(early).at("reservation").as_object().at("reservation_id")));
    REQUIRE(early_id.has_value());
    require_error(api.post(sub("/reservations/" + early_id->str() + "/expire"),
                           BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  409, "budget.reservation_not_due");

    // Validation and scope gates on the new surface.
    auto lease_body = BudgetApiFixture::reserve_body(*root_node, 150,
                                                     pg->next_id<CommandId>());
    lease_body["expires_at_ms"] = pg->now + 500;
    lease_body["expiry_policy"] = "lease";
    auto bad_policy = lease_body;
    bad_policy["command"] = pg->next_id<CommandId>().str();
    bad_policy["expiry_policy"] = "forever";
    require_error(api.post(sub("/reserve"), bad_policy, "budget-owner-reply"), 400,
                  "validation_failed");
    auto missing_expiry = BudgetApiFixture::reserve_body(*root_node, 10,
                                                         pg->next_id<CommandId>());
    missing_expiry["expiry_policy"] = "lease";
    require_error(api.post(sub("/reserve"), missing_expiry, "budget-owner-reply"), 400,
                  "budget.invalid_expiry");

    const auto due = body_at(api.post(sub("/reserve"), lease_body, "budget-owner-reply"),
                             200);
    CHECK(jstr(effect_of(due).at("reservation").as_object().at("expiry_policy")) == "lease");
    const auto due_id = bg::BudgetReservationId::from_string(jstr(
        effect_of(due).at("reservation").as_object().at("reservation_id")));
    REQUIRE(due_id.has_value());

    std::this_thread::sleep_for(std::chrono::milliseconds(650));
    const auto due_list = body_at(
        api.get("/v1/cell/budget/due-reservations?unit=credit&limit=8", "budget-owner-read"),
        200);
    REQUIRE(due_list.at("reservations").as_array().size() >= 1);
    CHECK(jstr(due_list.at("reservations").as_array()[0].as_object().at("reservation_id")) ==
          due_id->str());
    CHECK_FALSE(due_list.at("truncated").as_bool());
    require_error(api.get("/v1/cell/budget/due-reservations", "budget-owner-read"), 400,
                  "validation_failed");
    require_error(api.get("/v1/cell/budget/due-reservations?unit=Bad",
                           "budget-owner-read"),
                  400, "budget.invalid_unit");
    require_error(api.get("/v1/cell/budget/due-reservations?unit=credit&limit=0",
                           "budget-owner-read"),
                  400, "validation_failed");
    require_error(api.get("/v1/cell/budget/due-reservations?unit=credit",
                           "budget-owner-reply"),
                  403, "insufficient_scope");

    const auto expire_path = sub("/reservations/" + due_id->str() + "/expire");
    require_error(api.post(expire_path, BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                           "budget-owner-reply"),
                  403, "insufficient_scope");
    require_error(api.post(expire_path, {}, "budget-owner-admin"), 400,
                  "validation_failed");
    require_error(api.post(expire_path, BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                           "budget-limited-admin"),
                  403, "budget.permission_denied");

    const auto expire_cmd = pg->next_id<CommandId>();
    const auto expired_body = body_at(
        api.post(expire_path, BudgetApiFixture::command_body(expire_cmd),
                 "budget-owner-admin"),
        200);
    CHECK(jstr(expired_body.at("state")) == "expired");
    CHECK_FALSE(expired_body.at("replayed").as_bool());
    CHECK(jstr(effect_of(expired_body).at("reservation").as_object().at("state")) == "expired");
    CHECK(effect_of(expired_body).at("reservation").as_object().at("settled_amount").is_null());
    CHECK(number(effect_of(expired_body).at("node").as_object().at("reserved")) == 150);
    CHECK(number(effect_of(expired_body).at("node").as_object().at("available")) == 350);
    CHECK(jstr(effect_of(expired_body).at("entry").as_object().at("kind")) == "expire");
    CHECK(number(effect_of(expired_body).at("entry").as_object().at("reserved_delta")) == -150);

    const auto replayed = body_at(
        api.post(expire_path, BudgetApiFixture::command_body(expire_cmd),
                 "budget-owner-admin"),
        200);
    CHECK(replayed.at("replayed").as_bool());
    CHECK(jstr(effect_of(replayed).at("reservation").as_object().at("state")) == "expired");
    require_error(api.post(expire_path, BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  409, "budget.reservation_conflict");

    const auto audit = body_at(api.get(sub("/reservations") + "?state=expired",
                                       "budget-owner-read"),
                               200);
    REQUIRE(audit.at("reservations").as_array().size() == 1);
    CHECK(jstr(audit.at("reservations").as_array()[0].as_object().at("reservation_id")) ==
          due_id->str());
    CHECK(jstr(audit.at("reservations").as_array()[0].as_object().at("expiry_policy")) ==
          "lease");
}

TEST_CASE("F4 budget endpoints fail closed without a budget store",
          "[integration][api][cell][budget]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL budget fail-closed e2e skipped");
    BudgetApiFixture api{*pg, false};
    const std::string unit = "credit";

    require_error(api.post("/v1/cell/budget/periods",
                           BudgetApiFixture::open_body(unit, 1, pg->now - 1000,
                                                       pg->now + 1000, "none",
                                                       pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  503, "budget.unavailable");
    require_error(api.get("/v1/cell/budget/periods", "budget-owner-read"), 503,
                  "budget.unavailable");
    require_error(api.get(api.period_path(unit, 1), "budget-owner-read"), 503,
                  "budget.unavailable");
    require_error(api.get(api.period_sub(unit, 1, "/nodes"), "budget-owner-read"), 503,
                  "budget.unavailable");
    require_error(api.post(api.period_sub(unit, 1, "/reserve"),
                           BudgetApiFixture::reserve_body(pg->next_id<bg::BudgetNodeId>(), 5,
                                                          pg->next_id<CommandId>()),
                           "budget-owner-reply"),
                  503, "budget.unavailable");
    require_error(api.get("/v1/cell/budget/roles", "budget-owner-read"), 503,
                  "budget.unavailable");
    require_error(api.get("/v1/cell/budget/role-grants", "budget-owner-read"), 503,
                  "budget.unavailable");
    require_error(api.get("/v1/cell/budget/owners", "budget-owner-read"), 503,
                  "budget.unavailable");
    require_error(api.get("/v1/cell/budget/permissions", "budget-owner-read"), 503,
                  "budget.unavailable");
    require_error(api.post("/v1/cell/budget/roles",
                           BudgetApiFixture::role_body("reader", bg::budget_perm_read, 0,
                                                       pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  503, "budget.unavailable");
    require_error(api.post(api.period_sub(unit, 1, "/transfers"),
                           bj::object{{"source_node", pg->next_id<bg::BudgetNodeId>().str()},
                                      {"target_node", pg->next_id<bg::BudgetNodeId>().str()},
                                      {"amount", 1},
                                      {"command", pg->next_id<CommandId>().str()}},
                           "budget-owner-admin"),
                  503, "budget.unavailable");
    require_error(api.get(api.period_sub(unit, 1, "/reservations"), "budget-owner-read"),
                  503, "budget.unavailable");
    require_error(api.get("/v1/cell/budget/due-reservations?unit=credit",
                           "budget-owner-read"),
                  503, "budget.unavailable");
    require_error(api.post(api.period_sub(unit, 1,
                                          "/reservations/" +
                                              pg->next_id<bg::BudgetReservationId>().str() +
                                              "/expire"),
                           BudgetApiFixture::command_body(pg->next_id<CommandId>()),
                           "budget-owner-admin"),
                  503, "budget.unavailable");
    require_error(api.get(api.period_sub(unit, 1, "/report"), "budget-owner-read"), 503,
                  "budget.unavailable");
}
