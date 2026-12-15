// Real HTTP -> CellServiceGateway -> CellService -> PostgreSQL for pure-text model tasks.
// OLY_PG_DSN must name an explicitly provisioned test database; no DSN means SKIP.
#include "support/cell_pg_fixture.hpp"

#include <oly/api/server.hpp>
#include <oly/app/cell_service_gateway.hpp>
#include <oly/cell_svc/text_task.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace oly;

namespace {
namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;
using tcp = net::ip::tcp;
using PgFixture = oly::test::cell_pg::Fixture;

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

std::vector<std::byte> from_hex(std::string_view text) {
    REQUIRE(text.size() % 2 == 0);
    const auto nib = [](const char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<std::byte> bytes;
    bytes.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int hi = nib(text[i]);
        const int lo = nib(text[i + 1]);
        REQUIRE(hi >= 0);
        REQUIRE(lo >= 0);
        bytes.push_back(static_cast<std::byte>((hi << 4) | lo));
    }
    return bytes;
}

// The support fixture intentionally opens a neutral service. This test composes the
// exact same trusted options plus the server-fixed text task supplier configuration.
std::shared_ptr<cell_svc::CellService> make_text_service(const PgFixture& pg,
                                                         const bool configured) {
    cell_svc::CellServiceOptions options;
    options.store.connection_string = pg.dsn;
    options.store.connect_timeout_seconds = 10;
    options.store.statement_timeout_ms = 30000;
    options.store.lock_timeout_ms = 5000;
    options.store.verify_schema = true;
    options.signing_key.generation = cell::Generation{1};
    options.signing_key.secret.fill(std::byte{0x5a});
    options.signing_key.issue_from = cell::UnixMillis{pg.now - 86400000};
    options.signing_key.issue_until = cell::UnixMillis{pg.now + 86400000};
    options.signing_key.max_window_ms = 172800000;
    options.max_append_attempts = 3;
    options.identity_window_ms = 60000;
    options.receipt_retention_ms = 86400000;
    if (configured) {
        options.text_task_provider = "test-provider";
        options.text_task_model = "test-model";
        options.text_task_config_version = "cfg-v1";
        options.max_output_bytes_limit = 64;
    }
    auto service = cell_svc::CellService::open(std::move(options));
    if (!service) FAIL("CellService::open: " << service.error().code << " / "
                                            << service.error().message);
    return std::shared_ptr<cell_svc::CellService>{std::move(*service)};
}

struct ApiFixture {
    ApiFixture(PgFixture& fixture, const bool configured)
        : pg(fixture), text_tasks_configured(configured),
          stream(pg.next_unassigned_stream()),
          creator(pg.next_id<PrincipalId>()), reader(pg.next_id<PrincipalId>()),
          denied(pg.next_id<PrincipalId>()), authority(pg.seed(stream)),
          dir(std::filesystem::temp_directory_path() /
              ("oly-cell-model-task-" + pg.next_id<CommandId>().str())) {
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
        config.cell.gateway =
            std::make_shared<app::CellServiceGateway>(make_text_service(pg, text_tasks_configured));
        auto opened = api::Server::create(std::move(config));
        if (!opened) FAIL("Server::create: " << opened.error().code << " / "
                                            << opened.error().message);
        server = std::move(*opened);
        server->auth().register_service_token("pg-admin", creator, api::kScopeAdmin);
        server->auth().register_service_token("pg-writer", creator, api::kScopeReply);
        server->auth().register_service_token("pg-reader", reader, api::kScopeRead);
        server->auth().register_service_token("pg-denied-writer", denied, api::kScopeReply);
        const auto listening = server->start();
        REQUIRE(listening.has_value());
        port = *listening;
    }

    void stop() {
        if (server) server->stop();
        server.reset();
    }

    std::string path(std::string_view suffix) const {
        return "/v1/cell/streams/" + stream.stream.str() + std::string{suffix};
    }

    http::response<http::string_body> call(http::verb method, const std::string& target,
                                           const bj::object& body = {},
                                           const std::string& token = "pg-writer") const {
        return http_call(port, method, target,
                         method == http::verb::get ? std::string{} : bj::serialize(body), token);
    }

    http::response<http::string_body> call_raw(const std::string& target,
                                               const std::string& body,
                                               const std::string& token = "pg-writer") const {
        return http_call(port, http::verb::post, target, body, token);
    }

    bj::object create_request(CommandId command) const {
        return {{"stream", stream.stream.str()}, {"command", command.str()},
                {"state", "initial-state"}, {"kind", "world.created"},
                {"payload_hex", "0001ff"},
                {"acl", bj::array{
                    bj::object{{"principal", creator.str()}, {"permissions", 255}},
                    bj::object{{"principal", reader.str()}, {"permissions", 1}},
                    bj::object{{"principal", denied.str()}, {"permissions", 0}}}}};
    }

    bj::object create(CommandId command) const {
        return body_at(call(http::verb::post, "/v1/cell/streams", create_request(command),
                            "pg-admin"), 201);
    }

    bj::object task_request(CommandId command, std::string_view prompt,
                            std::uint32_t max_output_bytes = 32u) const {
        return {{"command", command.str()}, {"prompt", std::string{prompt}},
                {"max_output_bytes", max_output_bytes}};
    }

    bj::object submit(const bj::object& request, unsigned expected = 202,
                      const std::string& token = "pg-writer") const {
        return body_at(call(http::verb::post, path("/model-tasks"), request, token), expected);
    }

    PgFixture& pg;
    bool text_tasks_configured;
    cell::StreamKey stream;
    PrincipalId creator;
    PrincipalId reader;
    PrincipalId denied;
    oly::test::cell_pg::Authority authority;
    std::filesystem::path dir;
    std::unique_ptr<api::Server> server;
    std::uint16_t port{};
};

std::string to_hex(std::span<const std::byte> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        const auto value = std::to_integer<unsigned>(byte);
        text.push_back(digits[value >> 4]);
        text.push_back(digits[value & 15]);
    }
    return text;
}

void fill_task_args(oly::test::cell_pg::Args& args, const ApiFixture& api, CommandId command) {
    args.id(api.stream.tenant);
    args.id(api.stream.stream);
    args.id(api.creator);
    args.add("model.text.generate");
    args.id(command);
}

std::int64_t count_rows(PGconn* conn, const char* table, const ApiFixture& api,
                        CommandId command) {
    oly::test::cell_pg::Args args;
    fill_task_args(args, api, command);
    std::string statement = std::string{"SELECT count(*) FROM oly_cell."} + table;
    if (std::string_view{table} == "tasks") {
        statement += " WHERE tenant_id=$1 AND stream_id=$2 AND origin_principal_id=$3"
                     " AND origin_action=$4 AND origin_command_id=$5";
    } else {
        statement += " WHERE tenant_id=$1 AND stream_id=$2 AND principal_id=$3"
                     " AND action=$4 AND command_id=$5";
    }
    auto rows = oly::test::cell_pg::sql(conn, statement.c_str(), args);
    REQUIRE(PQntuples(rows) == 1);
    return oly::test::cell_pg::integer(rows, 0, 0);
}

} // namespace

TEST_CASE("Cell PG HTTP admits a text model task and replays one task and receipt",
          "[integration][api][cell][model_task]") {
    auto pg = PgFixture::open();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL model-task HTTP e2e skipped");
    ApiFixture api{*pg, true};
    api.create(pg->next_id<CommandId>());

    const auto command = pg->next_id<CommandId>();
    const auto request = api.task_request(command, "hello model", 32u);
    const auto accepted = api.submit(request);
    CHECK(accepted.at("state").as_string() == "accepted");
    CHECK_FALSE(accepted.at("replayed").as_bool());
    CHECK(accepted.at("tenant").as_string() == api.stream.tenant.str());
    CHECK(accepted.at("stream").as_string() == api.stream.stream.str());
    require_evidence(accepted.at("evidence").as_object());
    const auto receipt = accepted.at("receipt").as_object();
    const auto identity = receipt_identity(receipt);
    CHECK(identity.at("action").as_string() == "model.text.generate");
    CHECK(identity.at("principal").as_string() == api.creator.str());
    CHECK(identity.at("command").as_string() == command.str());
    CHECK(receipt.at("state").as_string() == "accepted");
    CHECK(receipt.at("result_code").as_string().empty());
    CHECK_FALSE(receipt.contains("execution_deadline_ms"));
    CHECK(number(identity.at("admission_until_ms")) -
          number(identity.at("issued_at_ms")) == 60000);

    REQUIRE(accepted.contains("task"));
    const auto task = accepted.at("task").as_object();
    CHECK_FALSE(task.at("id").as_string().empty());
    CHECK(task.at("state").as_string() == "ready");
    CHECK(number(task.at("generation")) == 1);
    CHECK(number(task.at("attempt")) == 0);
    CHECK(number(task.at("ready_at_ms")) == number(identity.at("issued_at_ms")));
    CHECK_FALSE(task.contains("execution_deadline_ms"));

    // 202 was returned only after receipt + inbox + task committed together.
    oly::test::cell_pg::Args args;
    fill_task_args(args, api, command);
    auto task_rows = oly::test::cell_pg::sql(pg->conn,
        "SELECT encode(task_id, 'hex'), state::text, generation, attempt, ready_at_ms, "
        "input_schema, encode(input, 'hex'), execution_deadline_ms FROM oly_cell.tasks "
        "WHERE tenant_id=$1 AND stream_id=$2 AND origin_principal_id=$3 "
        "AND origin_action=$4 AND origin_command_id=$5", args);
    REQUIRE(PQntuples(task_rows) == 1);
    const auto task_id_hex = oly::test::cell_pg::text(task_rows, 0, 0);
    const auto task_id_text = std::string{task.at("id").as_string().c_str(),
                                          task.at("id").as_string().size()};
    const auto parsed_task_id = cell::TaskId::from_string(task_id_text);
    REQUIRE(parsed_task_id);
    CHECK(task_id_hex == to_hex((*parsed_task_id).bytes()));
    const auto db_task_state = oly::test::cell_pg::text(task_rows, 0, 1);
    const auto db_task_generation = oly::test::cell_pg::integer(task_rows, 0, 2);
    const auto db_task_attempt = oly::test::cell_pg::integer(task_rows, 0, 3);
    const auto db_task_ready_at = oly::test::cell_pg::integer(task_rows, 0, 4);
    const auto db_task_input_schema = oly::test::cell_pg::integer(task_rows, 0, 5);
    CHECK(db_task_state == "ready");
    CHECK(db_task_generation == 1);
    CHECK(db_task_attempt == 0);
    CHECK(db_task_ready_at == number(identity.at("issued_at_ms")));
    CHECK(db_task_input_schema == 1);
    const auto task_input_hex = oly::test::cell_pg::text(task_rows, 0, 6);
    CHECK(PQgetisnull(task_rows, 0, 7) != 0);

    oly::test::cell_pg::Args inbox_args;
    fill_task_args(inbox_args, api, command);
    auto inbox_rows = oly::test::cell_pg::sql(pg->conn,
        "SELECT state::text, input_schema, encode(canonical_input, 'hex') "
        "FROM oly_cell.inbox WHERE tenant_id=$1 AND stream_id=$2 AND "
        "principal_id=$3 AND action=$4 AND command_id=$5", inbox_args);
    REQUIRE(PQntuples(inbox_rows) == 1);
    const auto db_inbox_state = oly::test::cell_pg::text(inbox_rows, 0, 0);
    const auto db_inbox_schema = oly::test::cell_pg::integer(inbox_rows, 0, 1);
    const auto db_inbox_input = oly::test::cell_pg::text(inbox_rows, 0, 2);
    CHECK(db_inbox_state == "accepted");
    CHECK(db_inbox_schema == 1);
    // Inbox canonical input and task input are separately persisted copies of the
    // exact same versioned envelope bytes.
    CHECK(db_inbox_input == task_input_hex);

    oly::test::cell_pg::Args receipt_args;
    fill_task_args(receipt_args, api, command);
    auto receipt_rows = oly::test::cell_pg::sql(pg->conn,
        "SELECT state::text, encode(request_digest, 'hex'), issued_at_ms, accepted_at_ms, "
        "execution_deadline_ms FROM oly_cell.receipts WHERE tenant_id=$1 AND stream_id=$2 AND "
        "principal_id=$3 AND action=$4 AND command_id=$5", receipt_args);
    REQUIRE(PQntuples(receipt_rows) == 1);
    const auto db_receipt_state = oly::test::cell_pg::text(receipt_rows, 0, 0);
    const auto db_receipt_digest = oly::test::cell_pg::text(receipt_rows, 0, 1);
    const auto db_issued_at = oly::test::cell_pg::integer(receipt_rows, 0, 2);
    const auto db_accepted_at = oly::test::cell_pg::integer(receipt_rows, 0, 3);
    CHECK(db_receipt_state == "accepted");
    CHECK(db_issued_at == number(identity.at("issued_at_ms")));
    CHECK(db_accepted_at >= db_issued_at);
    CHECK(PQgetisnull(receipt_rows, 0, 4) != 0);

    const auto envelope_bytes = from_hex(task_input_hex);
    const auto envelope = cell_svc::decode_text_task_envelope(envelope_bytes);
    REQUIRE(envelope);
    CHECK(envelope->prompt == "hello model");
    CHECK(envelope->max_output_bytes == std::uint32_t{32});
    CHECK(envelope->provider == "test-provider");
    CHECK(envelope->model == "test-model");
    CHECK(envelope->config_version == "cfg-v1");
    CHECK(envelope->required_permissions == cell_svc::message_write_permission);
    CHECK(envelope->origin.key.resource == api.stream);
    CHECK(envelope->origin.key.principal == api.creator);
    CHECK(envelope->origin.key.action == "model.text.generate");
    CHECK(envelope->origin.key.command == command);
    CHECK(envelope->origin.issued_at.value == number(identity.at("issued_at_ms")));
    CHECK(envelope->origin.admission_until.value ==
          number(identity.at("admission_until_ms")));
    CHECK(to_hex(envelope->origin.authentication.bytes) ==
          std::string{identity.at("authentication_hex").as_string().c_str(),
                      identity.at("authentication_hex").as_string().size()});
    CHECK(db_receipt_digest == to_hex(envelope->digest.hash.bytes));
    CHECK(envelope->admission_guard.partition == cell::partition_for(api.stream));
    CHECK(envelope->admission_guard.epoch == api.authority.epoch);
    CHECK(envelope->admission_guard.expected.head == cell::Sequence{1});
    CHECK(envelope->admission_guard.required_permissions ==
          cell_svc::message_write_permission);
    CHECK(envelope->receipt_retention_ms == 86400000);

    // Same key and digest replays the original receipt/task and creates no second row.
    const auto replayed = api.submit(request);
    CHECK(replayed.at("replayed").as_bool());
    CHECK(replayed.at("receipt") == accepted.at("receipt"));
    CHECK(replayed.at("task") == accepted.at("task"));
    const auto task_count = count_rows(pg->conn, "tasks", api, command);
    const auto receipt_count = count_rows(pg->conn, "receipts", api, command);
    const auto inbox_count = count_rows(pg->conn, "inbox", api, command);
    CHECK(task_count == 1);
    CHECK(receipt_count == 1);
    CHECK(inbox_count == 1);

    // A different request body under the same command is a signed identity conflict.
    const auto conflict_body = api.call(http::verb::post, api.path("/model-tasks"),
        api.task_request(command, "different prompt", 32u), "pg-writer");
    const auto conflict = body_at(conflict_body, 409);
    CHECK(conflict.at("error").at("code").as_string() == "cell.identity_conflict");
    const auto conflict_task_count = count_rows(pg->conn, "tasks", api, command);
    CHECK(conflict_task_count == 1);

    // Task admission adds no stream fact; existing history remains the single genesis.
    const auto history = body_at(api.call(http::verb::get,
        api.path("/history?max_events=16"), {}, "pg-reader"), 200);
    CHECK(number(history.at("upper_bound")) == 1);
    REQUIRE(history.at("facts").as_array().size() == 1);

    // Reusing the issued receipt is still the supported receipt reconciliation path.
    const auto found = body_at(api.call(http::verb::post, "/v1/cell/receipts", receipt,
                                        "pg-reader"), 200);
    CHECK(found.at("state").as_string() == "found");
    CHECK(found.at("receipt").as_object() == receipt);

    // Expiring the signed admission window must not expire already accepted work.
    // Advance only claim selection time; do not dispatch or bypass the DB lease checks.
    cell::PostgresStoreOptions store_options;
    store_options.connection_string = pg->dsn;
    store_options.connect_timeout_seconds = 10;
    store_options.statement_timeout_ms = 30000;
    store_options.lock_timeout_ms = 5000;
    auto store = cell::PostgresCellStore::open(std::move(store_options));
    REQUIRE(store);
    const cell::UnixMillis claim_now{envelope->origin.admission_until.value + 1};
    const cell::UnixMillis claim_until{claim_now.value + 60000};
    const auto claims = (*store)->claim_due(cell::partition_for(api.stream),
                                            api.authority.epoch, claim_now, claim_until, 64u);
    REQUIRE(claims);
    const cell::TaskClaim* claimed_task = nullptr;
    for (const auto& claim : *claims) {
        if (claim.task.id == *parsed_task_id && claim.task.stream == api.stream) {
            claimed_task = &claim;
            break;
        }
    }
    REQUIRE(claimed_task != nullptr);
    CHECK(claimed_task->task.origin == command);
    CHECK(claimed_task->task.state == cell::TaskState::claimed);
    CHECK_FALSE(claimed_task->task.execution_deadline.has_value());
    CHECK(claimed_task->generation == cell::Generation{2});
    CHECK(claimed_task->task.attempt == cell::Attempt{1});
    CHECK(claimed_task->claim_until == claim_until);
}

TEST_CASE("Cell PG HTTP rejects oversized, malformed and unconfigured text tasks",
          "[integration][api][cell][model_task]") {
    auto pg = PgFixture::open();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL model-task HTTP e2e skipped");

    ApiFixture api{*pg, true};
    api.create(pg->next_id<CommandId>());
    const auto command = pg->next_id<CommandId>();

    // Prompt is bounded at 1..65536 raw UTF-8 bytes.
    const auto oversized_prompt = api.call(http::verb::post, api.path("/model-tasks"),
        api.task_request(command, std::string(65537, 'a')), "pg-writer");
    INFO("oversized prompt: " << oversized_prompt.body());
    CHECK(oversized_prompt.result_int() == 400);
    const auto oversized_task_count = count_rows(pg->conn, "tasks", api, command);
    CHECK(oversized_task_count == 0);

    // Server-configured max_output_bytes_limit (64) is tighter than the global bound.
    const auto over_limit = api.call(http::verb::post, api.path("/model-tasks"),
        api.task_request(pg->next_id<CommandId>(), "limit", 65u), "pg-writer");
    const auto over_limit_body = body_at(over_limit, 400);
    INFO("over-limit: " << over_limit.body());
    CHECK(over_limit_body.at("error").at("code").as_string() == "cell.invalid_text_task");
    const auto zero_output = api.call(http::verb::post, api.path("/model-tasks"),
        api.task_request(pg->next_id<CommandId>(), "zero", 0u), "pg-writer");
    CHECK(zero_output.result_int() == 400);

    // Exact JSON member set: no unknown, missing or duplicate fields.
    auto unknown = api.task_request(pg->next_id<CommandId>(), "unknown", 8u);
    unknown["action"] = "message.send";
    CHECK(api.call(http::verb::post, api.path("/model-tasks"), unknown, "pg-writer")
              .result_int() == 400);
    const auto missing = bj::object{{"command", pg->next_id<CommandId>().str()},
                                    {"prompt", "missing"}};
    CHECK(api.call(http::verb::post, api.path("/model-tasks"), missing, "pg-writer")
              .result_int() == 400);
    const std::string duplicate =
        std::string{"{\"command\":\""} + pg->next_id<CommandId>().str() +
        "\",\"prompt\":\"first\",\"prompt\":\"second\",\"max_output_bytes\":8}";
    CHECK(api.call_raw(api.path("/model-tasks"), duplicate, "pg-writer").result_int() == 400);

    // Write scope is required, and the current stream ACL still decides authority.
    const auto read_only = api.call(http::verb::post, api.path("/model-tasks"),
        api.task_request(pg->next_id<CommandId>(), "scope", 8u), "pg-reader");
    CHECK(read_only.result_int() == 403);
    const auto denied = api.call(http::verb::post, api.path("/model-tasks"),
        api.task_request(pg->next_id<CommandId>(), "acl", 8u), "pg-denied-writer");
    const auto denied_body = body_at(denied, 403);
    CHECK(denied_body.at("error").at("code").as_string() == "cell.permission_denied");

    // Without server-fixed provider/model/config_version, admission is refused before
    // any identity, receipt, inbox or task is created.
    ApiFixture unconfigured{*pg, false};
    unconfigured.create(pg->next_id<CommandId>());
    const auto unconfigured_command = pg->next_id<CommandId>();
    const auto refused = unconfigured.call(http::verb::post,
        unconfigured.path("/model-tasks"),
        unconfigured.task_request(unconfigured_command, "unconfigured", 8u), "pg-writer");
    const auto refused_body = body_at(refused, 503);
    CHECK(refused_body.at("error").at("code").as_string() ==
          "cell.text_task_unconfigured");
    const auto unconfigured_tasks =
        count_rows(pg->conn, "tasks", unconfigured, unconfigured_command);
    const auto unconfigured_receipts =
        count_rows(pg->conn, "receipts", unconfigured, unconfigured_command);
    const auto unconfigured_inbox =
        count_rows(pg->conn, "inbox", unconfigured, unconfigured_command);
    CHECK(unconfigured_tasks == 0);
    CHECK(unconfigured_receipts == 0);
    CHECK(unconfigured_inbox == 0);
}

TEST_CASE("Cell PG HTTP cancels pending commands before dispatch and rejects in-flight or committed cancellation",
          "[integration][api][cell][model_task][cancel]") {
    auto pg = PgFixture::open();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL task cancellation HTTP test skipped");
    ApiFixture api{*pg, true};
    api.create(pg->next_id<CommandId>());

    const auto command = pg->next_id<CommandId>();
    const auto request = api.task_request(command, "cancel this task", 32u);
    const auto accepted = api.submit(request);
    REQUIRE(accepted.at("state").as_string() == "accepted");
    const auto task_id_text = std::string{accepted.at("task").at("id").as_string().c_str(),
                                          accepted.at("task").at("id").as_string().size()};
    const auto cancel_path = api.path("/model-tasks/" + command.str() + "/cancel");
    const auto response = api.call(http::verb::post, cancel_path, {}, "pg-writer");
    const auto cancelled = body_at(response, 200);
    CHECK(cancelled.at("state").as_string() == "cancelled");
    CHECK_FALSE(cancelled.at("replayed").as_bool());
    CHECK(cancelled.at("tenant").as_string() == api.stream.tenant.str());
    CHECK(cancelled.at("stream").as_string() == api.stream.stream.str());
    require_evidence(cancelled.at("evidence").as_object());
    const auto cancelled_receipt = cancelled.at("receipt").as_object();
    CHECK(cancelled_receipt.at("state").as_string() == "cancelled");
    CHECK(cancelled_receipt.at("principal").as_string() == api.creator.str());
    CHECK(cancelled_receipt.at("action").as_string() == "model.text.generate");
    CHECK(cancelled_receipt.at("command").as_string() == command.str());
    CHECK(number(cancelled_receipt.at("terminal_at_ms")) >=
          number(cancelled_receipt.at("accepted_at_ms")));
    CHECK(number(cancelled_receipt.at("retain_until_ms")) >=
          number(cancelled_receipt.at("terminal_at_ms")));

    const auto replay = body_at(
        api.call(http::verb::post, cancel_path, {}, "pg-writer"), 200);
    CHECK(replay.at("replayed").as_bool());
    CHECK(replay.at("receipt") == cancelled_receipt);

    {
        oly::test::cell_pg::Args args;
        fill_task_args(args, api, command);
        auto rows = oly::test::cell_pg::sql(pg->conn,
            "SELECT r.state::text, i.state::text, t.state::text "
            "FROM oly_cell.receipts r JOIN oly_cell.inbox i ON i.tenant_id=r.tenant_id "
            "AND i.principal_id=r.principal_id AND i.stream_id=r.stream_id AND i.action=r.action "
            "AND i.command_id=r.command_id JOIN oly_cell.tasks t ON t.tenant_id=r.tenant_id "
            "AND t.stream_id=r.stream_id AND t.origin_principal_id=r.principal_id "
            "AND t.origin_action=r.action AND t.origin_command_id=r.command_id "
            "WHERE r.tenant_id=$1 AND r.stream_id=$2 AND r.principal_id=$3 AND r.action=$4 "
            "AND r.command_id=$5", args);
        REQUIRE(PQntuples(rows) == 1);
        CHECK(oly::test::cell_pg::text(rows, 0, 0) == "cancelled");
        CHECK(oly::test::cell_pg::text(rows, 0, 1) == "cancelled");
        CHECK(oly::test::cell_pg::text(rows, 0, 2) == "terminal");
    }

    // Same command submission replays the cancelled terminal result, never dispatching again.
    const auto resubmitted = api.submit(request, 200);
    CHECK(resubmitted.at("state").as_string() == "cancelled");
    CHECK(resubmitted.at("replayed").as_bool());
    CHECK(resubmitted.at("receipt").as_object() == cancelled_receipt);
    CHECK(resubmitted.at("task").at("state").as_string() == "terminal");
    CHECK(count_rows(pg->conn, "tasks", api, command) == 1);

    // A generic pending command cancellation uses the same atomic terminalization path.
    const auto generic_command = pg->next_id<CommandId>();
    const auto generic_task = api.task_request(generic_command, "generic cancel", 16u);
    REQUIRE(api.submit(generic_task).at("state").as_string() == "accepted");
    const auto generic_path =
        api.path("/commands/" + generic_command.str() + "/cancel");
    const auto generic_bad = api.call(http::verb::post, generic_path,
                                      bj::object{{"action", "model.text.generate"}, {"extra", true}},
                                      "pg-writer");
    CHECK(generic_bad.result_int() == 400);
    const auto generic = body_at(api.call(http::verb::post, generic_path,
                                          bj::object{{"action", "model.text.generate"}},
                                          "pg-writer"), 200);
    CHECK(generic.at("state").as_string() == "cancelled");
    CHECK(generic.at("receipt").at("action").as_string() == "model.text.generate");
    CHECK(generic.at("receipt").at("principal").as_string() == api.creator.str());
    CHECK_FALSE(generic.at("replayed").as_bool());

    // Committed commands cannot be cancelled; they return the stable terminal conflict.
    const auto message_command = pg->next_id<CommandId>();
    const auto message = body_at(api.call(http::verb::post, api.path("/messages"),
        bj::object{{"command", message_command.str()}, {"text", "committed"}}, "pg-writer"), 200);
    CHECK(message.at("state").as_string() == "committed");
    const auto terminal = body_at(api.call(http::verb::post,
        api.path("/commands/" + message_command.str() + "/cancel"),
        bj::object{{"action", "message.send"}}, "pg-writer"), 409);
    CHECK(terminal.at("error").at("code").as_string() == "cell.command_terminal");

    // Missing commands and revoked principals fail closed.
    const auto missing = body_at(api.call(http::verb::post,
        api.path("/commands/" + pg->next_id<CommandId>().str() + "/cancel"),
        bj::object{{"action", "message.send"}}, "pg-writer"), 404);
    CHECK(missing.at("error").at("code").as_string() == "cell.receipt_missing");
    const auto bad_ulid = api.call(http::verb::post, api.path("/commands/not-a-ulid/cancel"),
                                   bj::object{{"action", "message.send"}}, "pg-writer");
    CHECK(bad_ulid.result_int() == 400);
    const auto insufficient_scope = api.call(http::verb::post, generic_path,
                                             bj::object{{"action", "model.text.generate"}},
                                             "pg-reader");
    CHECK(insufficient_scope.result_int() == 403);
    const auto denied_acl = api.call(http::verb::post,
        api.path("/commands/" + pg->next_id<CommandId>().str() + "/cancel"),
        bj::object{{"action", "message.send"}}, "pg-denied-writer");
    CHECK(denied_acl.result_int() == 403);

    // Once a dispatch intent exists the command is in flight and cancellation is refused.
    const auto inflight_command = pg->next_id<CommandId>();
    const auto inflight_task = api.task_request(inflight_command, "in flight", 16u);
    const auto inflight_accepted = api.submit(inflight_task);
    const auto inflight_task_text =
        std::string{inflight_accepted.at("task").at("id").as_string().c_str(),
                    inflight_accepted.at("task").at("id").as_string().size()};
    const auto inflight_task_id = cell::TaskId::from_string(inflight_task_text);
    REQUIRE(inflight_task_id);

    cell::PostgresStoreOptions store_options;
    store_options.connection_string = pg->dsn;
    store_options.connect_timeout_seconds = 10;
    store_options.statement_timeout_ms = 30000;
    store_options.lock_timeout_ms = 5000;
    auto store = cell::PostgresCellStore::open(std::move(store_options));
    REQUIRE(store);
    const cell::UnixMillis claim_now{number(inflight_accepted.at("task").at("ready_at_ms"))};
    const cell::UnixMillis claim_until{claim_now.value + 60000};
    auto claims = (*store)->claim_due(cell::partition_for(api.stream), api.authority.epoch,
                                      claim_now, claim_until, 64u);
    REQUIRE(claims);
    const cell::TaskClaim* claimed = nullptr;
    for (const auto& claim : *claims) {
        if (claim.task.id == *inflight_task_id && claim.task.stream == api.stream) {
            claimed = &claim;
            break;
        }
    }
    REQUIRE(claimed != nullptr);
    cell::TaskDispatchIntent intent;
    intent.claim = {claimed->task.id, claimed->task.stream, api.authority.epoch,
                    claimed->generation, claimed->task.attempt};
    intent.supplier = "cancel-test";
    intent.effect_key = "cancel-test-" + inflight_task_text;
    intent.supplier_supports_idempotency = true;
    auto dispatched = (*store)->begin_dispatch(intent);
    REQUIRE(dispatched.observation == cell::TaskBoundaryObservation::confirmed);
    const auto inflight = body_at(api.call(http::verb::post,
        api.path("/model-tasks/" + inflight_command.str() + "/cancel"), {}, "pg-writer"), 409);
    CHECK(inflight.at("error").at("code").as_string() == "cell.command_in_flight");
    {
        oly::test::cell_pg::Args args;
        fill_task_args(args, api, inflight_command);
        auto row = oly::test::cell_pg::sql(pg->conn,
            "SELECT r.state::text, t.state::text, "
            "(SELECT count(*) FROM oly_cell.task_attempts a WHERE a.tenant_id=t.tenant_id "
            "AND a.task_id=t.task_id) FROM oly_cell.receipts r JOIN oly_cell.tasks t "
            "ON t.tenant_id=r.tenant_id AND t.stream_id=r.stream_id "
            "AND t.origin_principal_id=r.principal_id AND t.origin_action=r.action "
            "AND t.origin_command_id=r.command_id WHERE r.tenant_id=$1 AND r.stream_id=$2 "
            "AND r.principal_id=$3 AND r.action=$4 AND r.command_id=$5", args);
        REQUIRE(PQntuples(row) == 1);
        CHECK(oly::test::cell_pg::text(row, 0, 0) == "accepted");
        CHECK(oly::test::cell_pg::text(row, 0, 1) == "dispatching");
        CHECK(oly::test::cell_pg::integer(row, 0, 2) == 1);
    }
}

TEST_CASE("Cell PG HTTP member_manage may cancel another principal's pending command",
          "[integration][api][cell][cancel][manager]") {
    auto pg = PgFixture::open();
    if (!pg) SKIP("OLY_PG_DSN is not set; real PostgreSQL manager cancellation HTTP test skipped");
    ApiFixture api{*pg, true};
    api.create(pg->next_id<CommandId>());
    const auto command = pg->next_id<CommandId>();
    REQUIRE(api.submit(api.task_request(command, "owned by creator", 16u)).at("state").as_string() ==
            "accepted");

    // A write-only member cannot cancel a different principal's command.
    const auto grant_write = body_at(api.call(http::verb::post, api.path("/members"),
        bj::object{{"member", api.denied.str()}, {"permissions", 2},
                   {"command", pg->next_id<CommandId>().str()}}, "pg-admin"), 200);
    CHECK(grant_write.at("state").as_string() == "committed");
    api.server->auth().register_service_token("pg-writeonly", api.denied, api::kScopeReply);
    const auto cancel_body = bj::object{{"action", "model.text.generate"},
                                        {"principal", api.creator.str()}};
    const auto cancel_path = api.path("/commands/" + command.str() + "/cancel");
    const auto denied = body_at(api.call(http::verb::post, cancel_path, cancel_body,
                                         "pg-writeonly"), 403);
    CHECK(denied.at("error").at("code").as_string() == "cell.permission_denied");

    // A member with current member_manage permission may cancel the pending command.
    const auto grant_manage = body_at(api.call(http::verb::post, api.path("/members"),
        bj::object{{"member", api.reader.str()}, {"permissions", 4},
                   {"command", pg->next_id<CommandId>().str()}}, "pg-admin"), 200);
    CHECK(grant_manage.at("state").as_string() == "committed");
    api.server->auth().register_service_token("pg-manager", api.reader, api::kScopeReply);
    const auto cancelled = body_at(api.call(http::verb::post, cancel_path, cancel_body,
                                            "pg-manager"), 200);
    CHECK(cancelled.at("state").as_string() == "cancelled");
    CHECK(cancelled.at("replayed").as_bool() == false);
    CHECK(cancelled.at("receipt").at("state").as_string() == "cancelled");
    CHECK(cancelled.at("receipt").at("principal").as_string() == api.creator.str());
    CHECK(cancelled.at("receipt").at("action").as_string() == "model.text.generate");
    const auto replay = body_at(api.call(http::verb::post, cancel_path, cancel_body,
                                         "pg-manager"), 200);
    CHECK(replay.at("replayed").as_bool());
    CHECK(replay.at("receipt") == cancelled.at("receipt"));

    // Unknown target principal and malformed optional field fail closed.
    const auto missing = body_at(api.call(http::verb::post,
        api.path("/commands/" + pg->next_id<CommandId>().str() + "/cancel"), cancel_body,
        "pg-manager"), 404);
    CHECK(missing.at("error").at("code").as_string() == "cell.receipt_missing");
    const auto bad_principal = api.call(http::verb::post, cancel_path,
        bj::object{{"action", "model.text.generate"}, {"principal", "not-a-ulid"}}, "pg-manager");
    CHECK(bad_principal.result_int() == 400);
    const auto extra = api.call(http::verb::post, cancel_path,
        bj::object{{"action", "model.text.generate"}, {"principal", api.creator.str()},
                   {"extra", true}}, "pg-manager");
    CHECK(extra.result_int() == 400);
}

