// F4+ subscription/entitlement HTTP e2e: real in-process server -> CellServiceGateway
// -> CellService -> PostgreSQL entitlement adapter + real PostgreSQL budget authority.
// OLY_PG_DSN is required for this suite (otherwise SKIP).
//
// The suite exercises the full translation path: subscription lifecycle with replay and
// identity conflicts, translation reconciliation into budget root grants/downgrades with
// deterministic budget commands, budget reconciliation reads, budget-governance permission
// reuse with immediate revocation and blocked retry, scope gates, input/error mapping,
// keyset pages and fail-closed assembly when the entitlement store is missing.
#include "support/world_pg_fixture.hpp"

#include <oly/api/server.hpp>
#include <oly/app/cell_service_gateway.hpp>
#include <oly/budget_pg/postgres_budget_store.hpp>
#include <oly/cell_svc/cell_service.hpp>
#include <oly/entitlement_pg/postgres_entitlement_store.hpp>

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

using namespace oly;
using namespace oly::test;
namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;
namespace bp = oly::budget_pg;
namespace bg = oly::budget;
namespace ep = oly::entitlement_pg;
namespace en = oly::entitlement;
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

std::string serialize_body(const bj::object& body) { return bj::serialize(body); }

struct EntitlementApiFixture {
    EntitlementApiFixture(PgFixture& fixture, bool with_entitlement)
        : pg(fixture), tenant(pg.next_id<cell::TenantId>()),
          owner(pg.next_id<PrincipalId>()), restricted(pg.next_id<PrincipalId>()),
          dir(std::filesystem::temp_directory_path() /
              ("oly-entitlement-api-pg-" + pg.next_id<CommandId>().str())),
          budget_store(open_budget_store()),
          entitlement_store(with_entitlement ? open_entitlement_store() : nullptr) {
        start();
    }

    ~EntitlementApiFixture() {
        stop();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::shared_ptr<bp::PostgresBudgetStore> open_budget_store() {
        bp::PostgresBudgetStoreOptions options;
        options.connection_string = pg.dsn;
        options.pool_size = 4;
        auto opened = bp::PostgresBudgetStore::open(std::move(options));
        if (!opened) FAIL("budget store open: " << opened.error().code);
        return std::shared_ptr<bp::PostgresBudgetStore>{std::move(*opened)};
    }

    std::shared_ptr<ep::PostgresEntitlementStore> open_entitlement_store() {
        ep::PostgresEntitlementStoreOptions options;
        options.connection_string = pg.dsn;
        options.pool_size = 4;
        auto opened = ep::PostgresEntitlementStore::open(std::move(options));
        if (!opened) FAIL("entitlement store open: " << opened.error().code);
        return std::shared_ptr<ep::PostgresEntitlementStore>{std::move(*opened)};
    }

    std::shared_ptr<cell_svc::CellService> make_service() {
        cell_svc::CellServiceOptions options;
        options.store.connection_string = pg.dsn;
        options.store.connect_timeout_seconds = 10;
        options.store.statement_timeout_ms = 30000;
        options.store.lock_timeout_ms = 5000;
        options.store.verify_schema = true;
        options.signing_key.generation = cell::Generation{1};
        options.signing_key.secret.fill(std::byte{0x63});
        options.signing_key.issue_from = cell::UnixMillis{pg.now - 86400000};
        options.signing_key.issue_until = cell::UnixMillis{pg.now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        options.budget_store = budget_store;
        options.entitlement_store = entitlement_store;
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
        server->auth().register_service_token("entitlement-owner-admin", owner,
                                              api::kScopeAdmin);
        server->auth().register_service_token("entitlement-owner-read", owner,
                                              api::kScopeRead);
        server->auth().register_service_token("entitlement-owner-reply", owner,
                                              api::kScopeReply);
        server->auth().register_service_token("entitlement-limited-admin", restricted,
                                              api::kScopeAdmin);
        server->auth().register_service_token("entitlement-limited-read", restricted,
                                              api::kScopeRead);
        const auto listening = server->start();
        REQUIRE(listening.has_value());
        port = *listening;
    }

    void stop() {
        if (server) server->stop();
        server.reset();
    }

    http::response<http::string_body> get(const std::string& target,
                                          const std::string& token) const {
        return http_call(port, http::verb::get, target, "", token);
    }

    http::response<http::string_body> post(const std::string& target, const bj::object& body,
                                           const std::string& token) const {
        return http_call(port, http::verb::post, target, serialize_body(body), token);
    }

    std::string budget_period_path(std::string_view unit, std::uint64_t period_no) const {
        return "/v1/cell/budget/periods/" + std::string{unit} + "/" +
               std::to_string(period_no);
    }

    void open_budget_period(const std::string& unit, std::uint64_t period_no) {
        const auto response = post(
            "/v1/cell/budget/periods",
            bj::object{{"unit", unit},
                       {"period_no", period_no},
                       {"starts_at_ms", pg.now - 3600000},
                       {"ends_at_ms", pg.now + 3600000},
                       {"command", pg.next_id<CommandId>().str()}},
            "entitlement-owner-admin");
        body_at(response, 201);
    }

    bj::object subscribe_body(std::string unit, PrincipalId subscriber, std::string plan,
                              std::int64_t amount, std::uint64_t period,
                              const CommandId& command) const {
        return bj::object{{"unit", std::move(unit)},
                          {"subscriber", subscriber.str()},
                          {"plan", std::move(plan)},
                          {"grant_amount", amount},
                          {"period_no", period},
                          {"command", command.str()}};
    }

    static bj::object change_body(std::string plan, std::int64_t amount,
                                  const CommandId& command) {
        return bj::object{{"plan", std::move(plan)},
                          {"grant_amount", amount},
                          {"command", command.str()}};
    }

    static bj::object command_body(const CommandId& command) {
        return bj::object{{"command", command.str()}};
    }

    static bj::object apply_body(std::uint32_t limit = 8, bool retry_blocked = false) {
        return bj::object{{"limit", limit}, {"retry_blocked", retry_blocked}};
    }

    static bj::object role_body(std::string role_name, std::uint64_t permissions,
                                const CommandId& command) {
        return bj::object{{"role_name", std::move(role_name)},
                          {"permissions", permissions},
                          {"max_delegation_depth", 0},
                          {"command", command.str()}};
    }

    static bj::object grant_body(PrincipalId principal, std::string role_name,
                                 const CommandId& command) {
        return bj::object{{"principal", principal.str()},
                          {"role_name", std::move(role_name)},
                          {"role_revision", 1},
                          {"extra_permissions", 0},
                          {"command", command.str()}};
    }

    bj::object grant_role(PrincipalId principal, std::string role_name) {
        const auto role_cmd = pg.next_id<CommandId>();
        auto role = post("/v1/cell/budget/roles",
                         role_body(role_name, bg::budget_perm_read |
                                                   bg::budget_perm_manage_periods,
                                   role_cmd),
                         "entitlement-owner-admin");
        body_at(role, 200);
        const auto issue_cmd = pg.next_id<CommandId>();
        auto issued = post("/v1/cell/budget/role-grants",
                           grant_body(principal, role_name, issue_cmd),
                           "entitlement-owner-admin");
        auto body = body_at(issued, 200);
        const auto& grant = effect_of(body).at("grant").as_object();
        const auto grant_id = bg::BudgetGrantId::from_string(jstr(grant.at("grant_id")));
        REQUIRE(grant_id.has_value());
        return bj::object{{"grant_id", grant_id->str()}};
    }

    void revoke_grant(const bj::object& granted) {
        auto response = post("/v1/cell/budget/role-grants/" +
                                 jstr(granted.at("grant_id")) + "/revoke",
                             command_body(pg.next_id<CommandId>()),
                             "entitlement-owner-admin");
        body_at(response, 200);
    }

    bj::object budget_root(const std::string& unit, std::uint64_t period_no) {
        auto body = body_at(
            get(budget_period_path(unit, period_no) + "/nodes?kind=tenant",
                "entitlement-owner-read"),
            200);
        REQUIRE(body.at("nodes").as_array().size() == 1);
        return body.at("nodes").as_array()[0].as_object();
    }

    bj::object budget_usage(const std::string& unit, std::uint64_t period_no) {
        const auto root = budget_root(unit, period_no);
        auto body = body_at(
            get(budget_period_path(unit, period_no) + "/usage?node=" +
                    jstr(root.at("node_id")),
                "entitlement-owner-read"),
            200);
        return body.at("usage").as_object();
    }

    PgFixture& pg;
    cell::TenantId tenant;
    PrincipalId owner;
    PrincipalId restricted;
    std::filesystem::path dir;
    std::shared_ptr<bp::PostgresBudgetStore> budget_store;
    std::shared_ptr<ep::PostgresEntitlementStore> entitlement_store;
    std::unique_ptr<api::Server> server;
    std::uint16_t port{};
};

} // namespace

TEST_CASE("F4+ entitlement HTTP lifecycle, apply and budget reconciliation",
          "[integration][api][cell][entitlement]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL entitlement HTTP e2e skipped");
    EntitlementApiFixture api{*pg, true};
    const std::string unit = "credit";
    api.open_budget_period(unit, 1);

    // No subscriptions yet; empty page and empty apply are both clean reads.
    {
        auto empty = body_at(
            api.get("/v1/cell/entitlement/subscriptions", "entitlement-owner-read"), 200);
        CHECK(empty.at("subscriptions").as_array().empty());
        CHECK_FALSE(empty.at("truncated").as_bool());
        auto applied = body_at(api.post("/v1/cell/entitlement/translations/apply",
                                        EntitlementApiFixture::apply_body(),
                                        "entitlement-owner-admin"),
                               200);
        CHECK(jstr(applied.at("state")) == "reconciled");
        CHECK(number(applied.at("applied")) == 0);
        CHECK(number(applied.at("blocked")) == 0);
        CHECK(number(applied.at("unknown")) == 0);
        CHECK(applied.at("items").as_array().empty());
    }

    // Subscribe: 201, pending translation, no budget effect until apply.
    const auto subscribe_cmd = pg->next_id<CommandId>();
    const auto subscribe_body = api.subscribe_body(unit, api.restricted, "pro", 1000, 1,
                                                   subscribe_cmd);
    auto subscribed =
        body_at(api.post("/v1/cell/entitlement/subscriptions", subscribe_body,
                         "entitlement-owner-admin"),
                201);
    CHECK(jstr(subscribed.at("state")) == "subscribed");
    CHECK_FALSE(subscribed.at("replayed").as_bool());
    const auto& sub = effect_of(subscribed).at("subscription").as_object();
    const auto& tr = effect_of(subscribed).at("translation").as_object();
    const auto subscription_id = en::EntitlementSubscriptionId::from_string(
        jstr(sub.at("subscription_id")));
    REQUIRE(subscription_id.has_value());
    CHECK(jstr(sub.at("state")) == "active");
    CHECK(jstr(sub.at("plan")) == "pro");
    CHECK(number(sub.at("grant_amount")) == 1000);
    CHECK(number(sub.at("period_no")) == 1);
    CHECK(number(sub.at("revision")) == 1);
    CHECK(number(sub.at("applied_revision")) == 0);
    CHECK(jstr(tr.at("status")) == "pending");
    CHECK(jstr(tr.at("action")) == "grant");
    CHECK(number(tr.at("amount")) == 1000);
    CHECK(tr.at("budget_entry").is_null());
    CHECK(jstr(tr.at("error_code")).empty());
    CHECK(number(api.budget_root(unit, 1).at("limit")) == 0);

    // Replay and digest conflict.
    auto replay_sub =
        body_at(api.post("/v1/cell/entitlement/subscriptions", subscribe_body,
                         "entitlement-owner-admin"),
                200);
    CHECK(replay_sub.at("replayed").as_bool());
    CHECK(jstr(effect_of(replay_sub).at("subscription").as_object().at("subscription_id")) ==
          subscription_id->str());
    {
        auto conflict_body = subscribe_body;
        conflict_body["plan"] = "scale";
        require_error(api.post("/v1/cell/entitlement/subscriptions", conflict_body,
                               "entitlement-owner-admin"),
                      409, "entitlement.identity_conflict");
    }
    {
        auto duplicate = api.subscribe_body(unit, api.restricted, "scale", 2000, 1,
                                            pg->next_id<CommandId>());
        require_error(api.post("/v1/cell/entitlement/subscriptions", duplicate,
                               "entitlement-owner-admin"),
                      409, "entitlement.subscription_exists");
    }

    // Apply the pending grant into the budget root.
    auto applied =
        body_at(api.post("/v1/cell/entitlement/translations/apply",
                         EntitlementApiFixture::apply_body(), "entitlement-owner-admin"),
                200);
    CHECK(number(applied.at("applied")) == 1);
    CHECK(number(applied.at("blocked")) == 0);
    CHECK(number(applied.at("unknown")) == 0);
    REQUIRE(applied.at("items").as_array().size() == 1);
    const auto& applied_item = applied.at("items").as_array()[0].as_object();
    CHECK(jstr(applied_item.at("action")) == "grant");
    CHECK(jstr(applied_item.at("status")) == "applied");
    CHECK_FALSE(applied_item.at("budget_replayed").as_bool());
    CHECK(applied_item.at("budget_entry").is_string());
    CHECK(number(api.budget_root(unit, 1).at("limit")) == 1000);
    {
        auto usage = api.budget_usage(unit, 1);
        CHECK(usage.at("reconciled").as_bool());
        CHECK(number(usage.at("node").as_object().at("limit")) == 1000);
        CHECK(number(usage.at("node").as_object().at("available")) == 1000);
    }
    {
        auto sub_read = body_at(
            api.get("/v1/cell/entitlement/subscriptions/" + subscription_id->str(),
                    "entitlement-owner-read"),
            200);
        CHECK(jstr(sub_read.at("state")) == "ok");
        const auto& read_sub = sub_read.at("subscription").as_object();
        CHECK(number(read_sub.at("applied_revision")) == 1);
        CHECK(number(read_sub.at("revision")) == 1);
        auto translations = body_at(
            api.get("/v1/cell/entitlement/subscriptions/" + subscription_id->str() +
                        "/translations",
                    "entitlement-owner-read"),
            200);
        REQUIRE(translations.at("translations").as_array().size() == 1);
        const auto& read_tr = translations.at("translations").as_array()[0].as_object();
        CHECK(jstr(read_tr.at("status")) == "applied");
        CHECK(jstr(read_tr.at("budget_entry")) == jstr(applied_item.at("budget_entry")));
    }

    // Upgrade 1000 -> 1500 (grant +500), replay, conflict and apply.
    const auto upgrade_cmd = pg->next_id<CommandId>();
    const auto upgrade_body =
        EntitlementApiFixture::change_body("scale", 1500, upgrade_cmd);
    auto upgraded = body_at(
        api.post("/v1/cell/entitlement/subscriptions/" + subscription_id->str() + "/upgrade",
                 upgrade_body, "entitlement-owner-admin"),
        201);
    CHECK(jstr(upgraded.at("state")) == "upgraded");
    CHECK(number(effect_of(upgraded).at("subscription").as_object().at("revision")) == 2);
    CHECK(jstr(effect_of(upgraded).at("translation").as_object().at("action")) == "grant");
    CHECK(number(effect_of(upgraded).at("translation").as_object().at("amount")) == 500);
    auto replayed_upgrade = body_at(
        api.post("/v1/cell/entitlement/subscriptions/" + subscription_id->str() + "/upgrade",
                 upgrade_body, "entitlement-owner-admin"),
        200);
    CHECK(replayed_upgrade.at("replayed").as_bool());
    {
        auto changed = upgrade_body;
        changed["grant_amount"] = 1600;
        require_error(
            api.post("/v1/cell/entitlement/subscriptions/" + subscription_id->str() +
                         "/upgrade",
                     changed, "entitlement-owner-admin"),
            409, "entitlement.identity_conflict");
    }
    {
        auto not_greater = EntitlementApiFixture::change_body("scale", 1500,
                                                              pg->next_id<CommandId>());
        require_error(
            api.post("/v1/cell/entitlement/subscriptions/" + subscription_id->str() +
                         "/upgrade",
                     not_greater, "entitlement-owner-admin"),
            409, "entitlement.amount_not_greater");
    }
    auto applied_upgrade =
        body_at(api.post("/v1/cell/entitlement/translations/apply",
                         EntitlementApiFixture::apply_body(), "entitlement-owner-admin"),
                200);
    CHECK(number(applied_upgrade.at("applied")) == 1);
    CHECK(number(api.budget_root(unit, 1).at("limit")) == 1500);

    // Downgrade 1500 -> 1200 (downgrade -300), apply and reconcile.
    const auto downgrade_cmd = pg->next_id<CommandId>();
    const auto downgrade_body =
        EntitlementApiFixture::change_body("starter", 1200, downgrade_cmd);
    auto downgraded = body_at(
        api.post("/v1/cell/entitlement/subscriptions/" + subscription_id->str() +
                     "/downgrade",
                 downgrade_body, "entitlement-owner-admin"),
        201);
    CHECK(jstr(downgraded.at("state")) == "downgraded");
    CHECK(jstr(effect_of(downgraded).at("translation").as_object().at("action")) ==
          "downgrade");
    CHECK(number(effect_of(downgraded).at("translation").as_object().at("amount")) == 300);
    {
        auto not_smaller = EntitlementApiFixture::change_body("starter", 1200,
                                                              pg->next_id<CommandId>());
        require_error(
            api.post("/v1/cell/entitlement/subscriptions/" + subscription_id->str() +
                         "/downgrade",
                     not_smaller, "entitlement-owner-admin"),
            409, "entitlement.amount_not_smaller");
    }
    auto applied_downgrade =
        body_at(api.post("/v1/cell/entitlement/translations/apply",
                         EntitlementApiFixture::apply_body(), "entitlement-owner-admin"),
                200);
    CHECK(number(applied_downgrade.at("applied")) == 1);
    CHECK(number(api.budget_root(unit, 1).at("limit")) == 1200);
    {
        auto usage = api.budget_usage(unit, 1);
        CHECK(usage.at("reconciled").as_bool());
        CHECK(number(usage.at("node").as_object().at("limit")) == 1200);
        bool saw_grant = false;
        bool saw_downgrade = false;
        for (const auto& entry : usage.at("entry_totals").as_array()) {
            const auto& item = entry.as_object();
            if (jstr(item.at("kind")) == "grant") {
                saw_grant = true;
                CHECK(number(item.at("count")) == 2);
                CHECK(number(item.at("amount")) == 1500);
            }
            if (jstr(item.at("kind")) == "downgrade") {
                saw_downgrade = true;
                CHECK(number(item.at("count")) == 1);
                CHECK(number(item.at("amount")) == 300);
            }
        }
        CHECK(saw_grant);
        CHECK(saw_downgrade);
    }

    // Cancel removes the remaining 1200 at apply time and leaves the subscription terminal.
    const auto cancel_body = EntitlementApiFixture::command_body(pg->next_id<CommandId>());
    auto cancelled = body_at(
        api.post("/v1/cell/entitlement/subscriptions/" + subscription_id->str() + "/cancel",
                 cancel_body, "entitlement-owner-admin"),
        201);
    CHECK(jstr(cancelled.at("state")) == "cancelled");
    CHECK(jstr(effect_of(cancelled).at("subscription").as_object().at("state")) ==
          "cancelled");
    CHECK(jstr(effect_of(cancelled).at("translation").as_object().at("action")) ==
          "downgrade");
    CHECK(number(effect_of(cancelled).at("translation").as_object().at("amount")) == 1200);
    auto replay_cancel = body_at(
        api.post("/v1/cell/entitlement/subscriptions/" + subscription_id->str() + "/cancel",
                 cancel_body, "entitlement-owner-admin"),
        200);
    CHECK(replay_cancel.at("replayed").as_bool());
    {
        auto second = EntitlementApiFixture::command_body(pg->next_id<CommandId>());
        require_error(api.post("/v1/cell/entitlement/subscriptions/" +
                                   subscription_id->str() + "/cancel",
                               second, "entitlement-owner-admin"),
                      409, "entitlement.subscription_state_conflict");
    }
    auto applied_cancel =
        body_at(api.post("/v1/cell/entitlement/translations/apply",
                         EntitlementApiFixture::apply_body(), "entitlement-owner-admin"),
                200);
    CHECK(number(applied_cancel.at("applied")) == 1);
    CHECK(number(api.budget_root(unit, 1).at("limit")) == 0);
    {
        auto usage = api.budget_usage(unit, 1);
        CHECK(usage.at("reconciled").as_bool());
        CHECK(number(usage.at("node").as_object().at("limit")) == 0);
    }

    // Re-subscribe after cancellation reuses the same subscription identity.
    auto reactivated = body_at(
        api.post("/v1/cell/entitlement/subscriptions",
                 api.subscribe_body(unit, api.restricted, "scale", 800, 1,
                                    pg->next_id<CommandId>()),
                 "entitlement-owner-admin"),
        201);
    CHECK(jstr(effect_of(reactivated).at("subscription").as_object().at("subscription_id")) ==
          subscription_id->str());
    CHECK(jstr(effect_of(reactivated).at("subscription").as_object().at("state")) ==
          "active");
    CHECK(number(effect_of(reactivated).at("subscription").as_object().at("revision")) == 5);
    auto applied_reactivate =
        body_at(api.post("/v1/cell/entitlement/translations/apply",
                         EntitlementApiFixture::apply_body(), "entitlement-owner-admin"),
                200);
    CHECK(number(applied_reactivate.at("applied")) == 1);
    CHECK(number(api.budget_root(unit, 1).at("limit")) == 800);

    // Global translation page with status filter and pagination.
    {
        auto page = body_at(
            api.get("/v1/cell/entitlement/translations?status=applied&limit=2",
                    "entitlement-owner-read"),
            200);
        REQUIRE(page.at("translations").as_array().size() == 2);
        CHECK(page.at("truncated").as_bool());
        for (const auto& item : page.at("translations").as_array()) {
            CHECK(jstr(item.as_object().at("status")) == "applied");
        }
        const auto cursor_text =
            jstr(page.at("translations").as_array()[1].as_object().at("translation_id"));
        const auto cursor = en::EntitlementTranslationId::from_string(cursor_text);
        REQUIRE(cursor.has_value());
        auto next = body_at(
            api.get("/v1/cell/entitlement/translations?status=applied&limit=2&"
                    "after_translation=" +
                        cursor_text,
                    "entitlement-owner-read"),
            200);
        REQUIRE(next.at("translations").as_array().size() == 2);
        const auto first_id = en::EntitlementTranslationId::from_string(
            jstr(next.at("translations").as_array()[0].as_object().at("translation_id")));
        REQUIRE(first_id.has_value());
        CHECK(*first_id > *cursor);
    }
}

TEST_CASE("F4+ entitlement HTTP permissions, dynamic grant, blocked retry and errors",
          "[integration][api][cell][entitlement]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL entitlement HTTP e2e skipped");
    EntitlementApiFixture api{*pg, true};
    const std::string unit = "credit";
    api.open_budget_period(unit, 1);

    // Scope gates are checked before any permission/store decision.
    {
        auto body = api.subscribe_body(unit, api.restricted, "pro", 100, 1,
                                       pg->next_id<CommandId>());
        require_error(api.post("/v1/cell/entitlement/subscriptions", body,
                               "entitlement-owner-read"),
                      403, "insufficient_scope");
        require_error(
            api.get("/v1/cell/entitlement/subscriptions", "entitlement-owner-admin"), 403,
            "insufficient_scope");
        require_error(api.post("/v1/cell/entitlement/translations/apply",
                               EntitlementApiFixture::apply_body(),
                               "entitlement-owner-reply"),
                      403, "insufficient_scope");
    }

    // A token without budget permissions is denied with 403 from the budget governance.
    {
        auto body = api.subscribe_body(unit, api.restricted, "pro", 100, 1,
                                       pg->next_id<CommandId>());
        require_error(api.post("/v1/cell/entitlement/subscriptions", body,
                               "entitlement-limited-admin"),
                      403, "entitlement.permission_denied");
        require_error(api.get("/v1/cell/entitlement/subscriptions",
                              "entitlement-limited-read"),
                      403, "entitlement.permission_denied");
        require_error(api.post("/v1/cell/entitlement/translations/apply",
                               EntitlementApiFixture::apply_body(),
                               "entitlement-limited-admin"),
                      403, "entitlement.permission_denied");
    }

    // Grant budget read + manage_periods to the restricted principal.
    const auto granted = api.grant_role(api.restricted, "operator");
    {
        auto body = api.subscribe_body(unit, api.restricted, "pro", 500, 1,
                                       pg->next_id<CommandId>());
        auto created =
            body_at(api.post("/v1/cell/entitlement/subscriptions", body,
                             "entitlement-limited-admin"),
                    201);
        CHECK(jstr(effect_of(created).at("translation").as_object().at("status")) ==
              "pending");
        auto page = body_at(
            api.get("/v1/cell/entitlement/subscriptions", "entitlement-limited-read"),
            200);
        CHECK(page.at("subscriptions").as_array().size() == 1);
    }

    // Revoking the actor's budget grant before apply blocks the translation with the
    // budget permission error instead of silently crediting the root.
    api.revoke_grant(granted);
    {
        require_error(api.get("/v1/cell/entitlement/subscriptions",
                              "entitlement-limited-read"),
                      403, "entitlement.permission_denied");
        require_error(api.post("/v1/cell/entitlement/subscriptions",
                               api.subscribe_body(unit, api.restricted, "other", 100, 1,
                                                  pg->next_id<CommandId>()),
                               "entitlement-limited-admin"),
                      403, "entitlement.permission_denied");
    }
    auto blocked =
        body_at(api.post("/v1/cell/entitlement/translations/apply",
                         EntitlementApiFixture::apply_body(), "entitlement-owner-admin"),
                200);
    CHECK(number(blocked.at("applied")) == 0);
    CHECK(number(blocked.at("blocked")) == 1);
    CHECK(number(blocked.at("unknown")) == 0);
    REQUIRE(blocked.at("items").as_array().size() == 1);
    const auto& blocked_item = blocked.at("items").as_array()[0].as_object();
    CHECK(jstr(blocked_item.at("status")) == "blocked");
    CHECK(jstr(blocked_item.at("error_code")) == "budget.permission_denied");
    CHECK(number(api.budget_root(unit, 1).at("limit")) == 0);

    // Normal apply skips blocked rows; retry_blocked resets and applies once permission is
    // restored.
    {
        auto skipped = body_at(api.post("/v1/cell/entitlement/translations/apply",
                                        EntitlementApiFixture::apply_body(),
                                        "entitlement-owner-admin"),
                               200);
        CHECK(number(skipped.at("applied")) == 0);
        CHECK(number(skipped.at("blocked")) == 0);
        CHECK(skipped.at("items").as_array().empty());
        auto blocked_list = body_at(
            api.get("/v1/cell/entitlement/translations?status=blocked",
                    "entitlement-owner-read"),
            200);
        REQUIRE(blocked_list.at("translations").as_array().size() == 1);
        CHECK(jstr(blocked_list.at("translations").as_array()[0].as_object().at(
                       "error_code")) == "budget.permission_denied");
    }
    api.grant_role(api.restricted, "operator-restored");
    {
        auto retried = body_at(api.post("/v1/cell/entitlement/translations/apply",
                                        EntitlementApiFixture::apply_body(8, true),
                                        "entitlement-owner-admin"),
                               200);
        CHECK(number(retried.at("applied")) == 1);
        CHECK(number(retried.at("blocked")) == 0);
        CHECK(number(api.budget_root(unit, 1).at("limit")) == 500);
        auto sub = body_at(
            api.get("/v1/cell/entitlement/subscriptions", "entitlement-limited-read"), 200);
        REQUIRE(sub.at("subscriptions").as_array().size() == 1);
        CHECK(number(sub.at("subscriptions").as_array()[0].as_object().at(
                  "applied_revision")) == 1);
    }

    // Input validation and error mapping.
    const auto sid = jstr(body_at(
                              api.get("/v1/cell/entitlement/subscriptions",
                                      "entitlement-owner-read"),
                              200)
                              .at("subscriptions")
                              .as_array()[0]
                              .as_object()
                              .at("subscription_id"));
    {
        auto bad_unit = api.subscribe_body("Bad Unit", api.restricted, "pro", 100, 1,
                                           pg->next_id<CommandId>());
        require_error(api.post("/v1/cell/entitlement/subscriptions", bad_unit,
                               "entitlement-owner-admin"),
                      400, "validation_failed");
        auto bad_amount = api.subscribe_body(unit, api.restricted, "pro", 0, 1,
                                             pg->next_id<CommandId>());
        require_error(api.post("/v1/cell/entitlement/subscriptions", bad_amount,
                               "entitlement-owner-admin"),
                      400, "validation_failed");
        auto missing_email = api.subscribe_body(unit, api.restricted, "pro", 100, 1,
                                                pg->next_id<CommandId>());
        missing_email.erase("plan");
        require_error(api.post("/v1/cell/entitlement/subscriptions", missing_email,
                               "entitlement-owner-admin"),
                      400, "validation_failed");
        auto bad_amount_change =
            EntitlementApiFixture::change_body("pro", -1, pg->next_id<CommandId>());
        require_error(api.post("/v1/cell/entitlement/subscriptions/" + sid + "/upgrade",
                               bad_amount_change, "entitlement-owner-admin"),
                      400, "validation_failed");
        const auto missing_sid = pg->next_id<en::EntitlementSubscriptionId>().str();
        require_error(api.get("/v1/cell/entitlement/subscriptions/" + missing_sid,
                              "entitlement-owner-read"),
                      404, "entitlement.subscription_not_found");
    }
    {
        require_error(
            api.get("/v1/cell/entitlement/subscriptions?limit=0",
                    "entitlement-owner-read"),
            400, "validation_failed");
        require_error(
            api.get("/v1/cell/entitlement/subscriptions?limit=257",
                    "entitlement-owner-read"),
            400, "validation_failed");
        require_error(
            api.get("/v1/cell/entitlement/subscriptions?after_subscription=bad",
                    "entitlement-owner-read"),
            400, "validation_failed");
        require_error(
            api.get("/v1/cell/entitlement/subscriptions/" + sid +
                        "/translations?after_revision=0",
                    "entitlement-owner-read"),
            400, "validation_failed");
        require_error(
            api.get("/v1/cell/entitlement/translations?status=weird",
                    "entitlement-owner-read"),
            400, "validation_failed");
        require_error(
            api.get("/v1/cell/entitlement/translations?after_translation=bad",
                    "entitlement-owner-read"),
            400, "validation_failed");
    }
    {
        require_error(api.post("/v1/cell/entitlement/translations/apply",
                               bj::object{{"limit", 0}}, "entitlement-owner-admin"),
                      400, "validation_failed");
        require_error(api.post("/v1/cell/entitlement/translations/apply",
                               bj::object{{"limit", 33}}, "entitlement-owner-admin"),
                      400, "validation_failed");
        require_error(api.post("/v1/cell/entitlement/translations/apply",
                               bj::object{{"retry_blocked", "yes"}},
                               "entitlement-owner-admin"),
                      400, "validation_failed");
    }
}

TEST_CASE("F4+ entitlement HTTP fail closed without entitlement store",
          "[integration][api][cell][entitlement]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL entitlement HTTP e2e skipped");
    EntitlementApiFixture api{*pg, false};
    const std::string unit = "credit";
    api.open_budget_period(unit, 1);

    // Scope checks come first; properly scoped requests fail closed as unavailable.
    require_error(api.get("/v1/cell/entitlement/subscriptions", "entitlement-owner-read"),
                  503, "entitlement.unavailable");
    require_error(api.get("/v1/cell/entitlement/translations", "entitlement-owner-read"),
                  503, "entitlement.unavailable");
    require_error(api.get("/v1/cell/entitlement/subscriptions/" +
                              pg->next_id<CommandId>().str(),
                          "entitlement-owner-read"),
                  503, "entitlement.unavailable");
    require_error(api.post("/v1/cell/entitlement/subscriptions",
                           api.subscribe_body(unit, api.restricted, "pro", 100, 1,
                                              pg->next_id<CommandId>()),
                           "entitlement-owner-admin"),
                  503, "entitlement.unavailable");
    require_error(api.post("/v1/cell/entitlement/translations/apply",
                           EntitlementApiFixture::apply_body(),
                           "entitlement-owner-admin"),
                  503, "entitlement.unavailable");
    require_error(api.post("/v1/cell/entitlement/subscriptions",
                           api.subscribe_body(unit, api.restricted, "pro", 100, 1,
                                              pg->next_id<CommandId>()),
                           "entitlement-owner-read"),
                  403, "insufficient_scope");
}
