// Real PostgreSQL + real loopback HTTP closure for durable pure-text model tasks.
// The fixed lifecycle is exercised end to end: CellService issues the signed
// identity/envelope and admits the ready task, TaskStorageWorker pumps the durable
// runner on its storage lane, TextTaskExecutor performs one real OpenAI-compatible
// HTTP request, and the result is journaled and installed as receipt + fact.
//
// A recovered journal record is also installed by a second worker through
// TextTaskRevalidator without issuing any second upstream request.
//
// OLY_PG_DSN must name an explicitly provisioned test database; no DSN means SKIP.
// This file never logs the DSN, starts no server-side component and only uses public
// interfaces.
#include "support/cell_pg_fixture.hpp"

#include <oly/app/task_storage_host.hpp>
#include <oly/app/task_storage_worker.hpp>
#include <oly/app/text_task_executor.hpp>
#include <oly/cell/commit_batch_codec.hpp>
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/cell_svc/cell_service.hpp>
#include <oly/cell_svc/task_handoff_codec.hpp>
#include <oly/cell_svc/task_handoff_reconciler.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/cell_svc/text_task.hpp>
#include <oly/cell_svc/text_task_revalidator.hpp>
#include <oly/core/hash.hpp>
#include <oly/gateway/http_provider.hpp>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::cell;
using namespace oly::cell_svc;
using namespace oly::test::cell_pg;

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

using namespace std::chrono_literals;

constexpr std::uint64_t write_permission = message_write_permission;
constexpr std::uint32_t task_output_bound = 32;
constexpr const char* upstream_text = "bounded model answer";
// TextTaskExecutor binds the admitted envelope.provider (not transport naming) into
// TextTaskResult. The real loopback transport is named "http", so the service is
// configured with that same trusted supplier and live/revalidated results agree.
constexpr const char* upstream_provider = "http";
constexpr const char* upstream_model = "test-model";
constexpr const char* config_version = "cfg-v1";
constexpr const char* result_code = "model-text-ok";
// TextTaskExecutor's actual fact kind (verified in src/app/src/text_task_executor.cpp).
constexpr const char* observed_fact_kind = "model.text.completed";
constexpr const char* upstream_body =
    R"({"choices":[{"message":{"content":"bounded model answer"}}],)"
    R"("usage":{"prompt_tokens":7,"completion_tokens":3}})";
constexpr std::uint64_t upstream_input_tokens = 7;
constexpr std::uint64_t upstream_output_tokens = 3;

// Minimal loopback OpenAI-compatible upstream: one request per connection, fixed
// response body, and a thread-safe counter of the requests actually received.
class LoopbackServer {
public:
    LoopbackServer(std::string body, unsigned status)
        : acc_(io_), body_(std::move(body)), status_(status) {
        const tcp::endpoint ep{net::ip::make_address("127.0.0.1"), 0};
        acc_.open(ep.protocol());
        acc_.set_option(net::socket_base::reuse_address(true));
        acc_.bind(ep);
        acc_.listen(8);
        acc_.non_blocking(true);
    }

    ~LoopbackServer() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
    }

    unsigned short port() const { return acc_.local_endpoint().port(); }
    void start() { thread_ = std::thread([this] { serve(); }); }
    unsigned requests() const { return requests_.load(std::memory_order_relaxed); }

private:
    void serve() {
        while (!stop_.load()) {
            boost::system::error_code ec;
            tcp::socket socket(io_);
            acc_.accept(socket, ec);
            if (ec) {
                std::this_thread::sleep_for(1ms);
                continue;
            }
            beast::flat_buffer buffer;
            http::request<http::string_body> request;
            http::read(socket, buffer, request, ec);
            if (ec) continue;
            requests_.fetch_add(1, std::memory_order_relaxed);
            http::response<http::string_body> response{
                static_cast<http::status>(status_), 11};
            response.set(http::field::content_type, "application/json");
            response.body() = body_;
            response.prepare_payload();
            http::write(socket, response, ec);
            socket.shutdown(tcp::socket::shutdown_send, ec);
        }
    }

    net::io_context io_;
    tcp::acceptor acc_;
    std::string body_;
    unsigned status_;
    std::atomic<unsigned> requests_{0};
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

enum class WorkerSchema { journal, candidates, prevention, successor };

void apply_worker_migrations(PGconn* conn, WorkerSchema schema = WorkerSchema::journal) {
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const auto& [level, name] : {
             std::pair{WorkerSchema::journal, "0002_task_runner_dispatch_guard"},
             std::pair{WorkerSchema::journal, "0003_dispatch_authorization"},
             std::pair{WorkerSchema::journal, "0004_task_recovery_scan"},
             std::pair{WorkerSchema::journal, "0006_task_result_journal"},
             std::pair{WorkerSchema::candidates, "0007_task_install_candidates"},
             std::pair{WorkerSchema::prevention, "0008_task_candidate_prevention"},
             std::pair{WorkerSchema::successor, "0009_task_candidate_successor_proposals"},
             std::pair{WorkerSchema::successor, "0010_task_candidate_successor_installation"}}) {
        if (level > schema) break;
        Args args;
        args.add(name);
        auto installed = sql(conn, "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate=$1",
                             args);
        if (PQntuples(installed) == 1) continue;
        std::ifstream file(std::string(root && *root ? root : ".") + "/schema/" + name + ".sql",
                           std::ios::binary);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file),
                                 std::istreambuf_iterator<char>()};
        PgResult result{PQexec(conn, script.c_str())};
        REQUIRE(static_cast<PGresult*>(result) != nullptr);
        INFO("worker migration=" << name);
        REQUIRE(PQresultStatus(result) == PGRES_COMMAND_OK);
    }
}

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

std::string id_hex(std::span<const std::byte, 16> raw_bytes) {
    return to_hex(raw_bytes);
}

std::vector<std::byte> from_hex(std::string_view text) {
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    REQUIRE(text.size() % 2 == 0);
    std::vector<std::byte> bytes;
    bytes.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int hi = nibble(text[i]);
        const int lo = nibble(text[i + 1]);
        REQUIRE(hi >= 0);
        REQUIRE(lo >= 0);
        bytes.push_back(static_cast<std::byte>(hi << 4 | lo));
    }
    return bytes;
}

std::int64_t db_now(Fixture& fixture) {
    auto row = sql(fixture.conn, "SELECT oly_cell.wall_ms()");
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

bool same_identity(const CommandIdentity& a, const CommandIdentity& b) {
    return a.format == b.format && a.key == b.key &&
           a.issuer_generation == b.issuer_generation && a.issued_at == b.issued_at &&
           a.admission_until == b.admission_until && a.authentication == b.authentication;
}

struct World {
    std::string dsn;
    StreamKey stream;
    PrincipalId principal;
    PartitionId partition;
    OwnerEpoch epoch;
    std::int64_t now{};
    std::unique_ptr<CellService> service;
};

std::unique_ptr<CellService> make_text_service(const World& world) {
    CellServiceOptions options;
    options.store.connection_string = world.dsn;
    options.store.connect_timeout_seconds = 10;
    options.store.statement_timeout_ms = 30000;
    options.store.lock_timeout_ms = 5000;
    options.store.verify_schema = true;
    options.signing_key.generation = Generation{1};
    options.signing_key.secret.fill(std::byte{0x5a});
    options.signing_key.issue_from = UnixMillis{world.now - 86400000};
    options.signing_key.issue_until = UnixMillis{world.now + 86400000};
    options.signing_key.max_window_ms = 172800000;
    options.max_append_attempts = 3;
    options.identity_window_ms = 60000;
    options.receipt_retention_ms = 86400000;
    options.text_task_provider = upstream_provider;
    options.text_task_model = upstream_model;
    options.text_task_config_version = config_version;
    options.max_output_bytes_limit = 64;
    options.text_task_partition = world.partition;
    auto opened = CellService::open(std::move(options));
    if (!opened) {
        FAIL("CellService::open: " << opened.error().code);
    }
    return std::move(*opened);
}

World seed_world(Fixture& fixture) {
    World world;
    world.dsn = fixture.dsn;
    world.now = fixture.now;
    // Worker/runner scans are partition-wide. Pick a stream whose partition has never
    // been assigned so historical tasks from other integration cases cannot be
    // claimed and retained-result scans cannot leak into this section.
    world.stream = fixture.next_unassigned_stream();
    world.principal = fixture.next_id<PrincipalId>();
    const auto authority = fixture.seed(world.stream);
    world.partition = partition_for(world.stream);
    world.epoch = authority.epoch;

    Args head;
    head.id(world.stream.tenant);
    head.id(world.stream.stream);
    head.integer(world.partition.value);
    sql(fixture.conn, "INSERT INTO oly_cell.stream_heads (tenant_id,stream_id,partition_id,"
        "head_seq,state_revision,policy_revision,acl_revision,lifecycle,state_schema,current_state) "
        "VALUES ($1,$2,$3,0,0,0,1,'active',1,''::bytea)", head);
    Args acl;
    acl.id(world.stream.tenant);
    acl.id(world.stream.stream);
    acl.id(world.principal);
    sql(fixture.conn, "INSERT INTO oly_cell.acl (tenant_id,stream_id,principal_id,permissions,"
        "revision) VALUES ($1,$2,$3,7,1)", acl);

    world.service = make_text_service(world);
    return world;
}

SubmitTaskResult submit_text(CellService& service, const SubmitTextTaskRequest& request) {
    auto outcome = service.submit_text_task(request);
    if (auto* result = std::get_if<SubmitTaskResult>(&outcome)) return *result;
    if (auto* rejected = std::get_if<NotCommitted>(&outcome)) {
        FAIL("submit_text_task rejected: " << rejected->reason.code);
    }
    const auto& unknown = std::get<UnknownCommit>(outcome);
    FAIL("submit_text_task unknown: " << unknown.observation_error.code);
    SubmitTaskResult unreachable;
    return unreachable;
}

TextTaskEnvelope decode_envelope(const std::vector<std::byte>& bytes) {
    auto decoded = decode_text_task_envelope(std::span<const std::byte>(bytes));
    if (!decoded) FAIL("decode_text_task_envelope: " << decoded.error().code);
    return std::move(*decoded);
}

gateway::HttpLLMProvider::Config provider_config(const LoopbackServer& server) {
    gateway::HttpLLMProvider::Config cfg;
    cfg.host = "127.0.0.1";
    cfg.port = std::to_string(server.port());
    cfg.target = "/v1/chat/completions";
    cfg.model = upstream_model;
    cfg.timeout = std::chrono::milliseconds{2000};
    cfg.io_threads = 1;
    return cfg;
}

PostgresStoreOptions worker_store_options(const std::string& dsn) {
    PostgresStoreOptions options;
    options.connection_string = dsn;
    options.connect_timeout_seconds = 10;
    options.statement_timeout_ms = 30000;
    options.lock_timeout_ms = 5000;
    options.verify_schema = true;
    options.pool_size = 1;
    return options;
}

std::unique_ptr<PostgresCellStore> open_manual_store(const std::string& dsn) {
    auto options = worker_store_options(dsn);
    auto opened = PostgresCellStore::open(std::move(options));
    REQUIRE(opened);
    return std::move(*opened);
}

oly::app::TextTaskExecutorOptions text_executor_options() {
    oly::app::TextTaskExecutorOptions options;
    options.max_in_flight = 2;
    // Trusted supplier identity fixed by composition, not by transport naming.
    options.trusted_provider = upstream_provider;
    options.trusted_model = upstream_model;
    options.trusted_config_version = config_version;
    return options;
}

class ExecutorSpy final : public TaskExecutor {
public:
    ExecutorSpy(std::shared_ptr<oly::app::TextCompletionSource> source, std::atomic<unsigned>& starts)
        : delegate_(std::move(source), options()), starts_(starts) {}
    bool has_capacity() const noexcept override { return delegate_.has_capacity(); }
    TaskPreparation prepare(const TaskClaim& claim) override { return delegate_.prepare(claim); }
    void start(const TaskClaim& claim, const TaskDispatchIntent& intent) override {
        ++starts_;
        delegate_.start(claim, intent);
    }
    std::uint32_t poll(std::vector<TaskCompletion>& out, std::uint32_t limit) override {
        return delegate_.poll(out, limit);
    }
    void request_cancel(const StreamKey& stream, TaskId task, Generation generation) noexcept override {
        delegate_.request_cancel(stream, task, generation);
    }
private:
    static oly::app::TextTaskExecutorOptions options() {
        auto result = text_executor_options();
        result.max_in_flight = 1;
        return result;
    }
    oly::app::TextTaskExecutor delegate_;
    std::atomic<unsigned>& starts_;
};

oly::app::TaskStorageWorkerOptions worker_options(const World& world) {
    oly::app::TaskStorageWorkerOptions options;
    options.runner.partition = world.partition;
    options.runner.owner_epoch = world.epoch;
    options.runner.max_claims_per_pump = 1;
    options.runner.max_dispatches_per_pump = 1;
    options.runner.max_completions_per_pump = 4;
    options.runner.max_recoveries_per_pump = 1;
    options.runner.max_in_flight = 2;
    options.runner.max_pending_recoveries = 4;
    options.runner.journal_required = true;
    options.runner.max_retained_results_per_pump = 4;
    options.require_result_journal = true;
    options.pump_interval = std::chrono::milliseconds{5};
    return options;
}

oly::app::TaskStorageWorker::TaskRevalidatorFactory
text_revalidator_factory(std::int64_t fixed_now) {
    return [fixed_now](TaskStore& store, const TaskRunnerOptions& runner)
               -> std::unique_ptr<TaskResultRevalidator> {
        auto* postgres = dynamic_cast<PostgresCellStore*>(&store);
        if (postgres == nullptr) return nullptr;
        auto clock = [fixed_now] { return UnixMillis{fixed_now}; };
        return std::make_unique<TextTaskRevalidator>(*postgres, runner.partition,
                                                     runner.owner_epoch, std::nullopt, clock);
    };
}

struct ClosureRow {
    std::string task_state;
    std::int64_t generation{};
    std::int64_t attempt{};
    std::string receipt_state;
    bool journal_installed{};
};

ClosureRow read_closure(Fixture& fixture, const StreamKey& stream, TaskId task) {
    Args args;
    args.id(stream.tenant);
    args.id(task);
    auto row = sql(fixture.conn,
        "SELECT t.state::text,t.generation,t.attempt,r.state::text,"
        "coalesce(j.installed_at_ms IS NOT NULL,false) "
        "FROM oly_cell.tasks t JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id "
        "AND r.principal_id=t.origin_principal_id AND r.stream_id=t.stream_id "
        "AND r.action=t.origin_action AND r.command_id=t.origin_command_id "
        "LEFT JOIN oly_cell.task_result_journal j ON j.tenant_id=t.tenant_id "
        "AND j.task_id=t.task_id AND j.stream_id=t.stream_id "
        "AND j.generation=t.generation AND j.attempt=t.attempt "
        "WHERE t.tenant_id=$1 AND t.task_id=$2", args);
    REQUIRE(PQntuples(row) == 1);
    ClosureRow out;
    out.task_state = text(row, 0, 0);
    out.generation = integer(row, 0, 1);
    out.attempt = integer(row, 0, 2);
    out.receipt_state = text(row, 0, 3);
    out.journal_installed = text(row, 0, 4) == "t";
    return out;
}

struct ReceiptRow {
    std::string state;
    std::string result_code;
    std::vector<std::byte> result;
    std::int64_t identity_version{};
    std::string tenant_hex;
    std::string stream_hex;
    std::string principal_hex;
    std::string action;
    std::string command_hex;
    std::int64_t issuer_generation{};
    std::int64_t issued_at_ms{};
    std::int64_t admission_until_ms{};
    std::string authentication_hex;
    std::string digest_hex;
};

ReceiptRow read_receipt(Fixture& fixture, const World& world, CommandId command) {
    Args args;
    args.id(world.stream.tenant);
    args.id(world.principal);
    args.id(world.stream.stream);
    args.add(model_text_action);
    args.id(command);
    auto row = sql(fixture.conn,
        "SELECT state::text,result_code,encode(result,'hex'),identity_version,"
        "encode(tenant_id,'hex'),encode(stream_id,'hex'),encode(principal_id,'hex'),action,"
        "encode(command_id,'hex'),issuer_generation,issued_at_ms,admission_until_ms,"
        "encode(identity_authentication,'hex'),encode(request_digest,'hex') "
        "FROM oly_cell.receipts WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 "
        "AND action=$4 AND command_id=$5", args);
    REQUIRE(PQntuples(row) == 1);
    ReceiptRow out;
    out.state = text(row, 0, 0);
    out.result_code = text(row, 0, 1);
    out.result = from_hex(text(row, 0, 2));
    out.identity_version = integer(row, 0, 3);
    out.tenant_hex = text(row, 0, 4);
    out.stream_hex = text(row, 0, 5);
    out.principal_hex = text(row, 0, 6);
    out.action = text(row, 0, 7);
    out.command_hex = text(row, 0, 8);
    out.issuer_generation = integer(row, 0, 9);
    out.issued_at_ms = integer(row, 0, 10);
    out.admission_until_ms = integer(row, 0, 11);
    out.authentication_hex = text(row, 0, 12);
    out.digest_hex = text(row, 0, 13);
    return out;
}

struct JournalRow {
    bool installed{};
    std::string command_hex;
    std::string action;
    std::string digest_hex;
};

JournalRow read_journal(Fixture& fixture, const StreamKey& stream, TaskId task) {
    Args args;
    args.id(stream.tenant);
    args.id(task);
    auto row = sql(fixture.conn,
        "SELECT coalesce(installed_at_ms IS NOT NULL,false),"
        "coalesce(encode(installed_command_id,'hex'),''),"
        "coalesce(installed_action,''),"
        "coalesce(encode(installed_request_digest,'hex'),'') "
        "FROM oly_cell.task_result_journal WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(PQntuples(row) == 1);
    JournalRow out;
    out.installed = text(row, 0, 0) == "t";
    out.command_hex = text(row, 0, 1);
    out.action = text(row, 0, 2);
    out.digest_hex = text(row, 0, 3);
    return out;
}

struct FactRow {
    std::string kind;
    std::vector<std::byte> payload;
};

FactRow single_origin_fact(Fixture& fixture, const StreamKey& stream, CommandId command) {
    Args args;
    args.id(stream.tenant);
    args.id(stream.stream);
    args.id(command);
    auto row = sql(fixture.conn,
        "SELECT kind,encode(payload,'hex') FROM oly_cell.facts "
        "WHERE tenant_id=$1 AND stream_id=$2 AND origin_command_id=$3 "
        "ORDER BY seq LIMIT 2", args);
    REQUIRE(PQntuples(row) == 1);
    FactRow out;
    out.kind = text(row, 0, 0);
    out.payload = from_hex(text(row, 0, 1));
    return out;
}

std::int64_t count_origin_facts(Fixture& fixture, const StreamKey& stream, CommandId command) {
    Args args;
    args.id(stream.tenant);
    args.id(stream.stream);
    args.id(command);
    auto row = sql(fixture.conn,
        "SELECT count(*) FROM oly_cell.facts WHERE tenant_id=$1 AND stream_id=$2 "
        "AND origin_command_id=$3", args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

std::int64_t count_receipts(Fixture& fixture, const World& world, CommandId command) {
    Args args;
    args.id(world.stream.tenant);
    args.id(world.principal);
    args.id(world.stream.stream);
    args.add(model_text_action);
    args.id(command);
    auto row = sql(fixture.conn,
        "SELECT count(*) FROM oly_cell.receipts WHERE tenant_id=$1 AND principal_id=$2 "
        "AND stream_id=$3 AND action=$4 AND command_id=$5", args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

std::int64_t count_journal_rows(Fixture& fixture, const StreamKey& stream, TaskId task) {
    Args args;
    args.id(stream.tenant);
    args.id(task);
    auto row = sql(fixture.conn,
        "SELECT count(*) FROM oly_cell.task_result_journal "
        "WHERE tenant_id=$1 AND task_id=$2", args);
    REQUIRE(PQntuples(row) == 1);
    return integer(row, 0, 0);
}

bool wait_until_running(const oly::app::TaskStorageWorker& worker,
                        std::chrono::milliseconds cap) {
    const auto deadline = std::chrono::steady_clock::now() + cap;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto snapshot = worker.snapshot();
        if (snapshot.state == oly::app::TaskStorageState::running) return true;
        if (snapshot.state == oly::app::TaskStorageState::failed || snapshot.lane_exited) {
            return false;
        }
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

bool wait_until_closure(Fixture& fixture, const StreamKey& stream, TaskId task,
                        std::chrono::milliseconds cap) {
    const auto deadline = std::chrono::steady_clock::now() + cap;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto closure = read_closure(fixture, stream, task);
        if (closure.task_state == "terminal" && closure.receipt_state == "committed" &&
            closure.journal_installed) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

void require_clean_stop(const oly::app::TaskStorageStopReport& report) {
    CHECK(report.final.lane_exited);
    CHECK(report.final.state == oly::app::TaskStorageState::stopped);
    CHECK(report.final.journal_available);
    CHECK(report.locally_drained);
    CHECK_FALSE(report.deadline_reached);
    CHECK(report.final.in_flight == 0);
    CHECK(report.final.pending_results == 0);
    CHECK(report.final.pending_recoveries == 0);
    // After a clean drain the owned handoff is empty but fully readable; every
    // remaining claim/result would have been transferred here instead.
    CHECK(report.handoff.collection_error.code.empty());
    CHECK(report.handoff.known_results.empty());
    CHECK(report.handoff.unresolved_claims.empty());
    CHECK(report.final.completed >= 1);
}

} // namespace

TEST_CASE("Real PostgreSQL and loopback HTTP close a durable text model task",
          "[integration][cell_pg][model_task_worker][candidate_recovery]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    apply_worker_migrations(fixture->conn);

    SECTION("worker closure, journal install and idempotent replay") {
        auto world = seed_world(*fixture);
        const auto command = fixture->next_id<CommandId>();
        const SubmitTextTaskRequest request{
            world.stream, world.principal, command,
            "close the durable text task loop", task_output_bound};
        const auto accepted = submit_text(*world.service, request);
        REQUIRE_FALSE(accepted.replayed);
        REQUIRE(accepted.receipt.state == CommandState::accepted);
        REQUIRE(accepted.task.has_value());
        CHECK(accepted.task->state == TaskState::ready);
        CHECK(accepted.task->generation == Generation{1});
        CHECK(accepted.task->attempt == Attempt{0});
        CHECK(accepted.task->stream == world.stream);
        CHECK(accepted.task->origin == command);
        const auto task_id = accepted.task->id;
        const auto envelope = decode_envelope(accepted.task->input);
        CHECK(same_identity(accepted.receipt.identity, envelope.origin));
        CHECK(envelope.origin.key.action == model_text_action);
        CHECK(envelope.origin.key.resource == world.stream);
        CHECK(envelope.origin.key.principal == world.principal);
        CHECK(envelope.origin.key.command == command);
        CHECK(envelope.origin.issuer_generation == Generation{1});
        CHECK(envelope.prompt == request.prompt);
        CHECK(envelope.max_output_bytes == task_output_bound);
        CHECK(envelope.provider == upstream_provider);
        CHECK(envelope.model == upstream_model);
        CHECK(envelope.config_version == config_version);
        CHECK(envelope.required_permissions == write_permission);
        CHECK(envelope.admission_guard.partition == world.partition);
        CHECK(envelope.admission_guard.epoch == world.epoch);
        CHECK(envelope.admission_guard.expected ==
              (StreamVersion{Sequence{0}, Revision{0}, Revision{0}, Revision{1}}));
        CHECK(envelope.admission_guard.required_permissions == write_permission);
        CHECK(envelope.receipt_retention_ms == 86400000);

        LoopbackServer upstream(upstream_body, 200);
        upstream.start();
        auto provider_result = gateway::HttpLLMProvider::create(provider_config(upstream));
        REQUIRE(provider_result.has_value());
        auto& provider = **provider_result;
        auto source = std::make_shared<oly::app::HttpTextCompletionSource>(provider);

        {
            auto executor = std::make_unique<oly::app::TextTaskExecutor>(
                source, text_executor_options());
            oly::app::TaskStorageWorker worker(
                worker_options(world),
                oly::app::make_task_postgres_store_factory(worker_store_options(world.dsn)),
                std::move(executor), nullptr,
                text_revalidator_factory(world.now + 1000));
            REQUIRE(worker.start());
            INFO("worker state=" << static_cast<int>(worker.snapshot().state)
                 << " error=" << worker.snapshot().last_error.code);
            REQUIRE(wait_until_running(worker, 2s));

            const bool closed = wait_until_closure(*fixture, world.stream, task_id, 5s);
            INFO("worker state=" << static_cast<int>(worker.snapshot().state)
                 << " error=" << worker.snapshot().last_error.code);
            REQUIRE(closed);

            const auto closure = read_closure(*fixture, world.stream, task_id);
            REQUIRE(closure.task_state == "terminal");
            REQUIRE(closure.generation == 2);
            REQUIRE(closure.attempt == 1);
            REQUIRE(closure.receipt_state == "committed");
            REQUIRE(closure.journal_installed);

            const auto receipt = read_receipt(*fixture, world, command);
            REQUIRE(receipt.state == "committed");
            REQUIRE(receipt.result_code == result_code);
            CHECK(receipt.identity_version ==
                  static_cast<std::int64_t>(envelope.origin.format));
            CHECK(receipt.tenant_hex == id_hex(envelope.origin.key.resource.tenant.bytes()));
            CHECK(receipt.stream_hex == id_hex(envelope.origin.key.resource.stream.bytes()));
            CHECK(receipt.principal_hex == id_hex(envelope.origin.key.principal.bytes()));
            CHECK(receipt.action == envelope.origin.key.action);
            CHECK(receipt.command_hex == id_hex(envelope.origin.key.command.bytes()));
            CHECK(receipt.issuer_generation == envelope.origin.issuer_generation.value);
            CHECK(receipt.issued_at_ms == envelope.origin.issued_at.value);
            CHECK(receipt.admission_until_ms == envelope.origin.admission_until.value);
            CHECK(receipt.authentication_hex == envelope.origin.authentication.str());
            CHECK(receipt.digest_hex == envelope.digest.hash.str());

            const auto decoded = decode_text_task_result(
                std::span<const std::byte>(receipt.result.data(), receipt.result.size()));
            REQUIRE(decoded);
            CHECK(decoded->output == upstream_text);
            CHECK(decoded->provider == upstream_provider);
            CHECK(decoded->model == envelope.model);
            REQUIRE(decoded->input_tokens.has_value());
            REQUIRE(decoded->output_tokens.has_value());
            CHECK(*decoded->input_tokens == upstream_input_tokens);
            CHECK(*decoded->output_tokens == upstream_output_tokens);

            const auto journal = read_journal(*fixture, world.stream, task_id);
            CHECK(journal.installed);
            CHECK(journal.command_hex == id_hex(envelope.origin.key.command.bytes()));
            CHECK(journal.action == envelope.origin.key.action);
            CHECK(journal.digest_hex == envelope.digest.hash.str());

            REQUIRE(count_origin_facts(*fixture, world.stream, command) == 1);
            const auto fact = single_origin_fact(*fixture, world.stream, command);
            CHECK(fact.kind == observed_fact_kind);
            CHECK(to_hex(std::span<const std::byte>(fact.payload.data(), fact.payload.size())) ==
                  to_hex(std::span<const std::byte>(receipt.result.data(),
                                                   receipt.result.size())));
            CHECK(count_receipts(*fixture, world, command) == 1);
            CHECK(upstream.requests() == 1);

            // Same command + digest replay the original task and terminal receipt; the
            // model must not be called a second time.
            const auto replayed = submit_text(*world.service, request);
            CHECK(replayed.replayed);
            CHECK(replayed.receipt.state == CommandState::committed);
            CHECK(same_identity(replayed.receipt.identity, envelope.origin));
            CHECK(replayed.receipt.digest == envelope.digest);
            REQUIRE(replayed.task.has_value());
            CHECK(replayed.task->id == task_id);
            CHECK(replayed.task->state == TaskState::terminal);
            CHECK(replayed.task->generation == Generation{2});
            CHECK(replayed.task->attempt == Attempt{1});
            CHECK(replayed.receipt.result == receipt.result);
            CHECK(upstream.requests() == 1);
            CHECK(count_receipts(*fixture, world, command) == 1);
            CHECK(count_origin_facts(*fixture, world.stream, command) == 1);
            CHECK(count_journal_rows(*fixture, world.stream, task_id) == 1);

            const auto stopped = worker.stop(
                oly::app::TaskStorageWorker::Clock::now() + 2s);
            REQUIRE(stopped.wait_for(5s) == std::future_status::ready);
            const auto& report = stopped.get();
            worker.join();
            require_clean_stop(report);
        }
    }

    SECTION("retained result is revalidated and installed without a second upstream request") {
        bool candidate_recovery = false;
        SECTION("legacy journal recovery") {}
        SECTION("candidate-mode journal-only restart") {
            candidate_recovery = true;
            apply_worker_migrations(fixture->conn, WorkerSchema::candidates);
        }
        CAPTURE(candidate_recovery);
        auto world = seed_world(*fixture);
        const auto command_a = fixture->next_id<CommandId>();
        const SubmitTextTaskRequest request_a{
            world.stream, world.principal, command_a,
            "first task that produces the retained baseline", task_output_bound};
        const auto accepted_a = submit_text(*world.service, request_a);
        REQUIRE_FALSE(accepted_a.replayed);
        REQUIRE(accepted_a.task.has_value());
        REQUIRE(accepted_a.task->state == TaskState::ready);
        const auto task_a = accepted_a.task->id;
        const auto envelope_a = decode_envelope(accepted_a.task->input);
        CHECK(envelope_a.origin.key.command == command_a);

        LoopbackServer upstream(upstream_body, 200);
        upstream.start();
        auto provider_result = gateway::HttpLLMProvider::create(provider_config(upstream));
        REQUIRE(provider_result.has_value());
        auto& provider = **provider_result;
        auto source = std::make_shared<oly::app::HttpTextCompletionSource>(provider);

        {
            auto executor = std::make_unique<oly::app::TextTaskExecutor>(
                source, text_executor_options());
            oly::app::TaskStorageWorker worker(
                worker_options(world),
                oly::app::make_task_postgres_store_factory(worker_store_options(world.dsn)),
                std::move(executor), nullptr,
                text_revalidator_factory(world.now + 1000));
            REQUIRE(worker.start());
            INFO("worker state=" << static_cast<int>(worker.snapshot().state)
                 << " error=" << worker.snapshot().last_error.code);
            REQUIRE(wait_until_running(worker, 2s));
            const bool closed = wait_until_closure(*fixture, world.stream, task_a, 5s);
            INFO("worker state=" << static_cast<int>(worker.snapshot().state)
                 << " error=" << worker.snapshot().last_error.code);
            REQUIRE(closed);
            const auto closure_a = read_closure(*fixture, world.stream, task_a);
            REQUIRE(closure_a.task_state == "terminal");
            REQUIRE(closure_a.receipt_state == "committed");
            REQUIRE(closure_a.journal_installed);
            CHECK(upstream.requests() == 1);

            const auto stopped = worker.stop(
                oly::app::TaskStorageWorker::Clock::now() + 2s);
            REQUIRE(stopped.wait_for(5s) == std::future_status::ready);
            const auto& report = stopped.get();
            worker.join();
            require_clean_stop(report);
        }
        REQUIRE(upstream.requests() == 1);

        // A second task is admitted by the real service, claimed and dispatched by the
        // public store boundary, then left dispatch-only: no executor ever sees it.
        const auto command_b = fixture->next_id<CommandId>();
        const SubmitTextTaskRequest request_b{
            world.stream, world.principal, command_b,
            "second task left dispatch-only for recovered installation", task_output_bound};
        const auto accepted_b = submit_text(*world.service, request_b);
        REQUIRE_FALSE(accepted_b.replayed);
        REQUIRE(accepted_b.task.has_value());
        CHECK(accepted_b.task->state == TaskState::ready);
        const auto task_b = accepted_b.task->id;
        const auto envelope_b = decode_envelope(accepted_b.task->input);
        CHECK(envelope_b.origin.key.command == command_b);
        CHECK(envelope_b.admission_guard.expected ==
              (StreamVersion{Sequence{1}, Revision{0}, Revision{0}, Revision{1}}));

        auto manual = open_manual_store(world.dsn);
        // Claim after the admitted ready time but well before the execution deadline.
        const auto claim_now = UnixMillis{db_now(*fixture) + 1000};
        auto claims = manual->claim_due(world.partition, world.epoch, claim_now,
                                        UnixMillis{claim_now.value + 60000}, 1);
        REQUIRE(claims);
        REQUIRE(claims->size() == 1);
        REQUIRE(claims->front().task.id == task_b);
        auto claim = std::move(claims->front());
        REQUIRE(claim.generation == Generation{2});
        REQUIRE(claim.task.attempt == Attempt{1});

        const TaskDispatchIntent intent{
            TaskClaimRef{claim.task.id, claim.task.stream, world.epoch, claim.generation,
                         claim.task.attempt},
            "openai-http-text", "recovery-effect-v1", false};
        auto begun = manual->begin_dispatch(intent);
        REQUIRE(begun.observation == TaskBoundaryObservation::confirmed);
        auto sent = manual->confirm_dispatch_sent(intent);
        REQUIRE(sent.observation == TaskBoundaryObservation::confirmed);

        TextTaskResult payload;
        payload.output = upstream_text;
        payload.provider = upstream_provider;
        payload.model = envelope_b.model;
        payload.input_tokens = upstream_input_tokens;
        payload.output_tokens = upstream_output_tokens;
        auto encoded_result = encode_text_task_result(payload);
        REQUIRE(encoded_result);

        CommitBatch batch;
        batch.identity = envelope_b.origin;
        batch.digest = envelope_b.digest;
        batch.guard = envelope_b.admission_guard;
        batch.guard.required_permissions = envelope_b.required_permissions;
        batch.now = claim_now;
        batch.terminal_state = CommandState::committed;
        batch.result_code = result_code;
        batch.result = *encoded_result;
        batch.retain_until = UnixMillis{claim_now.value + envelope_b.receipt_retention_ms};
        batch.lifecycle = Lifecycle::active;
        FactDraft fact;
        fact.event = fixture->next_id<EventId>();
        fact.schema_version = 1;
        fact.kind = observed_fact_kind;
        fact.payload = *encoded_result;
        batch.facts.push_back(std::move(fact));
        REQUIRE(validate_batch(batch));

        TaskKnownResult known;
        known.claim = claim;
        known.intent = intent;
        known.completion.kind = TaskCompletion::Kind::delivered;
        known.completion.task = claim.task.id;
        known.completion.stream = claim.task.stream;
        known.completion.generation = claim.generation;
        known.completion.result = batch;
        auto known_payload = encode_task_known_result(known);
        REQUIRE(known_payload);
        TaskResultRecord record{intent.claim, task_result_codec_version, *known_payload,
                                sha256(*known_payload)};
        auto retained = manual->retain_result(record);
        REQUIRE(retained.observation == TaskBoundaryObservation::confirmed);
        auto page = manual->scan_retained_results(world.partition, world.epoch, 4);
        REQUIRE(page);
        REQUIRE(page->records.size() == 1);
        CHECK(page->records.front().payload == *known_payload);
        CHECK_FALSE(read_journal(*fixture, world.stream, task_b).installed);
        const TaskResultInstallationRequest lookup_request{record, batch.identity, batch.digest};
        // Keep the legacy clock unchanged; candidate recovery must persist a fresh
        // batch whose canonical bytes differ from the original journal completion.
        const auto recovery_now = UnixMillis{
            candidate_recovery ? claim_now.value + 1000 : world.now + 1000};
        auto expected_fresh = batch;
        expected_fresh.guard = envelope_b.admission_guard;
        expected_fresh.guard.required_permissions = envelope_b.required_permissions;
        expected_fresh.now = recovery_now;
        expected_fresh.retain_until =
            UnixMillis{recovery_now.value + envelope_b.receipt_retention_ms};
        const auto expected_bytes = encode_commit_batch(expected_fresh);
        REQUIRE(expected_bytes);
        const TaskResultKey key{world.stream, task_b, claim.generation, claim.task.attempt};
        const auto expected_candidate = install_candidate_ref(key, expected_fresh);
        REQUIRE(expected_candidate);
        if (candidate_recovery) {
            auto absent = manual->lookup_candidate(lookup_request);
            REQUIRE(absent);
            REQUIRE_FALSE(absent->has_value());
            auto candidates = manual->scan_candidates(world.partition, world.epoch, 4);
            REQUIRE(candidates);
            REQUIRE(candidates->candidates.empty());
            REQUIRE_FALSE(candidates->next.has_value());
            const auto original_batch = encode_commit_batch(batch);
            REQUIRE(original_batch);
            REQUIRE(*original_batch != *expected_bytes);
            REQUIRE(count_origin_facts(*fixture, world.stream, command_b) == 0);
            REQUIRE(read_receipt(*fixture, world, command_b).state == "accepted");
            REQUIRE(upstream.requests() == 1);
        }
        manual.reset();

        {
            auto executor = std::make_unique<oly::app::TextTaskExecutor>(
                source, text_executor_options());
            auto options = worker_options(world);
            options.require_install_candidates = candidate_recovery;
            options.runner.candidate_required = candidate_recovery;
            auto observer = candidate_recovery ? open_manual_store(world.dsn) : nullptr;
            oly::app::TaskStorageWorker worker(
                options,
                oly::app::make_task_postgres_store_factory(worker_store_options(world.dsn)),
                std::move(executor), nullptr,
                text_revalidator_factory(recovery_now.value));
            REQUIRE(worker.start());
            INFO("worker state=" << static_cast<int>(worker.snapshot().state)
                 << " error=" << worker.snapshot().last_error.code);
            REQUIRE(wait_until_running(worker, 2s));
            const bool closed = wait_until_closure(*fixture, world.stream, task_b, 5s);
            INFO("worker state=" << static_cast<int>(worker.snapshot().state)
                 << " error=" << worker.snapshot().last_error.code);
            REQUIRE(closed);
            CHECK(upstream.requests() == 1);

            const auto closure_b = read_closure(*fixture, world.stream, task_b);
            REQUIRE(closure_b.task_state == "terminal");
            REQUIRE(closure_b.generation == 2);
            REQUIRE(closure_b.attempt == 1);
            REQUIRE(closure_b.receipt_state == "committed");
            REQUIRE(closure_b.journal_installed);

            const auto receipt_b = read_receipt(*fixture, world, command_b);
            REQUIRE(receipt_b.state == "committed");
            REQUIRE(receipt_b.result_code == result_code);
            CHECK(receipt_b.identity_version ==
                  static_cast<std::int64_t>(envelope_b.origin.format));
            CHECK(receipt_b.tenant_hex == id_hex(envelope_b.origin.key.resource.tenant.bytes()));
            CHECK(receipt_b.stream_hex == id_hex(envelope_b.origin.key.resource.stream.bytes()));
            CHECK(receipt_b.principal_hex == id_hex(envelope_b.origin.key.principal.bytes()));
            CHECK(receipt_b.action == envelope_b.origin.key.action);
            CHECK(receipt_b.command_hex == id_hex(envelope_b.origin.key.command.bytes()));
            CHECK(receipt_b.issuer_generation == envelope_b.origin.issuer_generation.value);
            CHECK(receipt_b.issued_at_ms == envelope_b.origin.issued_at.value);
            CHECK(receipt_b.admission_until_ms == envelope_b.origin.admission_until.value);
            CHECK(receipt_b.authentication_hex == envelope_b.origin.authentication.str());
            CHECK(receipt_b.digest_hex == envelope_b.digest.hash.str());

            const auto decoded_b = decode_text_task_result(
                std::span<const std::byte>(receipt_b.result.data(), receipt_b.result.size()));
            REQUIRE(decoded_b);
            CHECK(decoded_b->output == upstream_text);
            CHECK(decoded_b->provider == upstream_provider);
            CHECK(decoded_b->model == envelope_b.model);
            REQUIRE(decoded_b->input_tokens.has_value());
            REQUIRE(decoded_b->output_tokens.has_value());
            CHECK(*decoded_b->input_tokens == upstream_input_tokens);
            CHECK(*decoded_b->output_tokens == upstream_output_tokens);

            const auto journal_b = read_journal(*fixture, world.stream, task_b);
            CHECK(journal_b.installed);
            CHECK(journal_b.command_hex == id_hex(envelope_b.origin.key.command.bytes()));
            CHECK(journal_b.action == envelope_b.origin.key.action);
            CHECK(journal_b.digest_hex == envelope_b.digest.hash.str());

            REQUIRE(count_origin_facts(*fixture, world.stream, command_b) == 1);
            const auto fact_b = single_origin_fact(*fixture, world.stream, command_b);
            CHECK(fact_b.kind == observed_fact_kind);
            CHECK(to_hex(std::span<const std::byte>(fact_b.payload.data(),
                                                    fact_b.payload.size())) ==
                  to_hex(std::span<const std::byte>(receipt_b.result.data(),
                                                   receipt_b.result.size())));
            CHECK(count_receipts(*fixture, world, command_b) == 1);
            CHECK(count_journal_rows(*fixture, world.stream, task_b) == 1);
            CHECK(upstream.requests() == 1);

            if (candidate_recovery) {
                // Terminal + installed is insufficient: wait for the worker's positive
                // confirmation before stopping. Lookup also includes confirmed rows.
                bool positively_confirmed = false;
                const auto deadline = std::chrono::steady_clock::now() + 5s;
                while (std::chrono::steady_clock::now() < deadline) {
                    auto saved = observer->lookup_candidate(lookup_request);
                    if (!saved) {
                        INFO("candidate lookup error=" << saved.error().code);
                        REQUIRE(saved.error().code == "cell.serialization_failure");
                        std::this_thread::sleep_for(5ms);
                        continue;
                    }
                    REQUIRE(saved->has_value());
                    if ((**saved).installed) {
                        auto outstanding = observer->scan_candidates(
                            world.partition, world.epoch, 4);
                        REQUIRE(outstanding);
                        if (outstanding->candidates.empty() && !outstanding->next) {
                            positively_confirmed = true;
                            break;
                        }
                    }
                    std::this_thread::sleep_for(5ms);
                }
                REQUIRE(positively_confirmed);
                auto saved = observer->lookup_candidate(lookup_request);
                REQUIRE(saved);
                REQUIRE(saved->has_value());
                const auto& candidate = **saved;
                REQUIRE(candidate.installed);
                CHECK(candidate.created_epoch == world.epoch);
                CHECK(candidate.candidate == *expected_candidate);
                CHECK(candidate.record.claim.stream == record.claim.stream);
                CHECK(candidate.record.claim.task == record.claim.task);
                CHECK(candidate.record.claim.epoch == world.epoch);
                CHECK(candidate.record.claim.generation == record.claim.generation);
                CHECK(candidate.record.claim.attempt == record.claim.attempt);
                CHECK(candidate.record.codec_version == record.codec_version);
                CHECK(candidate.record.payload == record.payload);
                CHECK(candidate.record.payload_digest == record.payload_digest);
                const auto canonical = encode_commit_batch(candidate.batch);
                REQUIRE(canonical);
                CHECK(*canonical == *expected_bytes);
                CHECK(sha256(*canonical) == candidate.candidate.batch_digest);
                CHECK(same_identity(candidate.batch.identity, envelope_b.origin));
                CHECK(candidate.batch.digest == envelope_b.digest);
                CHECK(candidate.batch.now == recovery_now);
                CHECK(candidate.batch.retain_until == expected_fresh.retain_until);
                CHECK(candidate.batch.result == receipt_b.result);
                REQUIRE(candidate.batch.facts.size() == 1);
                CHECK(candidate.batch.facts.front().event == batch.facts.front().event);
                CHECK(candidate.batch.facts.front().payload == fact_b.payload);

                Args args;
                args.id(world.stream.tenant);
                args.id(task_b);
                auto proof = sql(fixture->conn,
                    "SELECT encode(j.payload,'hex'),encode(j.payload_digest,'hex'),"
                    "j.codec_version,encode(c.batch_bytes,'hex'),encode(c.batch_digest,'hex'),"
                    "encode(c.original_payload_digest,'hex'),encode(c.candidate_id,'hex'),"
                    "j.retained_at_ms<=c.created_at_ms,c.created_at_ms<=c.installed_at_ms,"
                    "c.installed_at_ms<=c.confirmed_at_ms,c.confirmed_at_ms IS NOT NULL "
                    "FROM oly_cell.task_result_journal j "
                    "JOIN oly_cell.task_install_candidates c ON c.tenant_id=j.tenant_id "
                    "AND c.task_id=j.task_id AND c.stream_id=j.stream_id "
                    "AND c.partition_id=j.partition_id AND c.generation=j.generation "
                    "AND c.attempt=j.attempt WHERE j.tenant_id=$1 AND j.task_id=$2", args);
                REQUIRE(PQntuples(proof) == 1);
                REQUIRE(text(proof, 0, 10) == "t");
                CHECK(from_hex(text(proof, 0, 0)) == *known_payload);
                CHECK(text(proof, 0, 1) == record.payload_digest.str());
                CHECK(integer(proof, 0, 2) == record.codec_version);
                CHECK(from_hex(text(proof, 0, 3)) == *expected_bytes);
                CHECK(text(proof, 0, 4) == expected_candidate->batch_digest.str());
                CHECK(text(proof, 0, 5) == record.payload_digest.str());
                CHECK(text(proof, 0, 6) == id_hex(expected_candidate->id.bytes()));
                for (int column = 7; column <= 10; ++column) {
                    CAPTURE(column);
                    CHECK(text(proof, 0, column) == "t");
                }

                // Replaying the exact positive proof must preserve the saved candidate
                // and full authenticated receipt, without another business effect.
                auto confirmed = observer->confirm_candidate(
                    TaskInstallCandidateRequest{record, candidate.candidate});
                REQUIRE(confirmed);
                REQUIRE(confirmed->observation == TaskResultInstallationObservation::confirmed);
                REQUIRE(confirmed->receipt.has_value());
                REQUIRE(confirmed->evidence.has_value());
                CHECK(same_identity(confirmed->receipt->identity, envelope_b.origin));
                CHECK(confirmed->receipt->digest == envelope_b.digest);
                CHECK(confirmed->receipt->state == candidate.batch.terminal_state);
                CHECK(confirmed->receipt->result_code == candidate.batch.result_code);
                CHECK(confirmed->receipt->result == candidate.batch.result);
                REQUIRE(confirmed->receipt->retain_until.has_value());
                CHECK(*confirmed->receipt->retain_until == candidate.batch.retain_until);
                auto outstanding = observer->scan_retained_results(
                    world.partition, world.epoch, 4);
                REQUIRE(outstanding);
                CHECK(outstanding->records.empty());
                CHECK_FALSE(outstanding->next.has_value());
                CHECK(count_origin_facts(*fixture, world.stream, command_b) == 1);
                CHECK(count_receipts(*fixture, world, command_b) == 1);
                CHECK(count_journal_rows(*fixture, world.stream, task_b) == 1);
                CHECK(upstream.requests() == 1);
            }

            const auto stopped = worker.stop(
                oly::app::TaskStorageWorker::Clock::now() + 2s);
            REQUIRE(stopped.wait_for(5s) == std::future_status::ready);
            const auto& report = stopped.get();
            worker.join();
            require_clean_stop(report);
            CHECK(report.final.revalidated >= 1);
        }
        CHECK(upstream.requests() == 1);
    }
}

TEST_CASE("Real PostgreSQL and loopback HTTP confirm a candidate-managed text task",
          "[integration][cell_pg][model_task_worker][candidate_worker]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    // Schema 7 is opt-in here; the two legacy sections keep their original setup.
    apply_worker_migrations(fixture->conn, WorkerSchema::candidates);
    auto world = seed_world(*fixture);
    const auto command = fixture->next_id<CommandId>();
    const SubmitTextTaskRequest request{
        world.stream, world.principal, command,
        "persist and positively confirm the exact model install candidate", task_output_bound};
    const auto accepted = submit_text(*world.service, request);
    REQUIRE_FALSE(accepted.replayed);
    REQUIRE(accepted.receipt.state == CommandState::accepted);
    REQUIRE(accepted.task.has_value());
    REQUIRE(accepted.task->state == TaskState::ready);
    CHECK(accepted.task->generation == Generation{1});
    CHECK(accepted.task->attempt == Attempt{0});
    CHECK(accepted.task->stream == world.stream);
    CHECK(accepted.task->origin == command);
    const auto task_id = accepted.task->id;
    const auto envelope = decode_envelope(accepted.task->input);
    REQUIRE(same_identity(accepted.receipt.identity, envelope.origin));
    CHECK(accepted.receipt.digest == envelope.digest);
    CHECK(envelope.origin.key.action == model_text_action);
    CHECK(envelope.origin.key.resource == world.stream);
    CHECK(envelope.origin.key.principal == world.principal);
    CHECK(envelope.origin.key.command == command);
    CHECK(envelope.origin.issuer_generation == Generation{1});
    CHECK(envelope.prompt == request.prompt);
    CHECK(envelope.max_output_bytes == task_output_bound);
    CHECK(envelope.provider == upstream_provider);
    CHECK(envelope.model == upstream_model);
    CHECK(envelope.config_version == config_version);
    CHECK(envelope.required_permissions == write_permission);
    CHECK(envelope.admission_guard.partition == world.partition);
    CHECK(envelope.admission_guard.epoch == world.epoch);
    CHECK(envelope.admission_guard.expected ==
          (StreamVersion{Sequence{0}, Revision{0}, Revision{0}, Revision{1}}));
    CHECK(envelope.admission_guard.required_permissions == write_permission);
    CHECK(envelope.receipt_retention_ms == 86400000);

    LoopbackServer upstream(upstream_body, 200);
    upstream.start();
    auto provider_result = gateway::HttpLLMProvider::create(provider_config(upstream));
    REQUIRE(provider_result.has_value());
    auto source = std::make_shared<oly::app::HttpTextCompletionSource>(**provider_result);
    auto executor = std::make_unique<oly::app::TextTaskExecutor>(
        source, text_executor_options());
    auto options = worker_options(world);
    options.runner.candidate_required = true;
    options.require_install_candidates = true;
    auto observer = open_manual_store(world.dsn);
    oly::app::TaskStorageWorker worker(
        options,
        oly::app::make_task_postgres_store_factory(worker_store_options(world.dsn)),
        std::move(executor), nullptr, text_revalidator_factory(world.now + 1000));
    REQUIRE(worker.start());
    REQUIRE(wait_until_running(worker, 2s));

    // Installation can become visible before positive confirmation. Do not stop at
    // terminal alone: installed-but-unconfirmed candidates remain in this scan.
    bool closed_and_confirmed = false;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto closure = read_closure(*fixture, world.stream, task_id);
        if (closure.task_state == "terminal" && closure.receipt_state == "committed" &&
            closure.journal_installed) {
            auto candidates = observer->scan_candidates(world.partition, world.epoch, 4);
            REQUIRE(candidates);
            if (candidates->candidates.empty()) {
                closed_and_confirmed = true;
                break;
            }
        }
        std::this_thread::sleep_for(5ms);
    }
    INFO("worker state=" << static_cast<int>(worker.snapshot().state)
         << " error=" << worker.snapshot().last_error.code);
    REQUIRE(closed_and_confirmed);
    const auto stopped = worker.stop(oly::app::TaskStorageWorker::Clock::now() + 2s);
    REQUIRE(stopped.wait_for(5s) == std::future_status::ready);
    const auto& report = stopped.get();
    worker.join();
    require_clean_stop(report);
    CHECK(report.final.completed == 1);
    CHECK(report.final.journal_retained == 1);
    CHECK(upstream.requests() == 1);

    const auto closure = read_closure(*fixture, world.stream, task_id);
    REQUIRE(closure.task_state == "terminal");
    REQUIRE(closure.generation == 2);
    REQUIRE(closure.attempt == 1);
    REQUIRE(closure.receipt_state == "committed");
    REQUIRE(closure.journal_installed);
    const auto receipt = read_receipt(*fixture, world, command);
    REQUIRE(receipt.state == "committed");
    REQUIRE(receipt.result_code == result_code);
    CHECK(receipt.identity_version == static_cast<std::int64_t>(envelope.origin.format));
    CHECK(receipt.tenant_hex == id_hex(envelope.origin.key.resource.tenant.bytes()));
    CHECK(receipt.stream_hex == id_hex(envelope.origin.key.resource.stream.bytes()));
    CHECK(receipt.principal_hex == id_hex(envelope.origin.key.principal.bytes()));
    CHECK(receipt.action == envelope.origin.key.action);
    CHECK(receipt.command_hex == id_hex(envelope.origin.key.command.bytes()));
    CHECK(receipt.issuer_generation == envelope.origin.issuer_generation.value);
    CHECK(receipt.issued_at_ms == envelope.origin.issued_at.value);
    CHECK(receipt.admission_until_ms == envelope.origin.admission_until.value);
    CHECK(receipt.authentication_hex == envelope.origin.authentication.str());
    CHECK(receipt.digest_hex == envelope.digest.hash.str());
    const auto decoded = decode_text_task_result(std::span<const std::byte>(receipt.result));
    REQUIRE(decoded);
    CHECK(decoded->output == upstream_text);
    CHECK(decoded->provider == upstream_provider);
    CHECK(decoded->model == envelope.model);
    REQUIRE(decoded->input_tokens.has_value());
    REQUIRE(decoded->output_tokens.has_value());
    CHECK(*decoded->input_tokens == upstream_input_tokens);
    CHECK(*decoded->output_tokens == upstream_output_tokens);

    // Read the immutable bytes themselves, including the original OLYR journal.
    // The FK and ordered timestamps bind retention -> candidate -> install -> confirm;
    // requiring a row also prevents an empty scan from hiding a bypassed candidate.
    Args args;
    args.id(world.stream.tenant);
    args.id(task_id);
    auto row = sql(fixture->conn,
        "SELECT encode(c.batch_bytes,'hex'),encode(c.batch_digest,'hex'),"
        "encode(c.original_payload_digest,'hex'),encode(j.payload,'hex'),j.codec_version,"
        "encode(c.candidate_id,'hex'),c.created_epoch,c.installed_at_ms IS NOT NULL,"
        "c.confirmed_at_ms IS NOT NULL,j.retained_at_ms<=c.created_at_ms,"
        "c.created_at_ms<=c.installed_at_ms,c.installed_at_ms<=c.confirmed_at_ms,"
        "encode(c.installed_principal_id,'hex'),c.installed_action,"
        "encode(c.installed_command_id,'hex'),encode(c.installed_request_digest,'hex'),"
        "encode(t.result,'hex'),encode(j.payload_digest,'hex'),"
        "encode(c.stream_id,'hex'),c.partition_id,c.generation,c.attempt "
        "FROM oly_cell.task_install_candidates c "
        "JOIN oly_cell.task_result_journal j ON j.tenant_id=c.tenant_id AND j.task_id=c.task_id "
        "AND j.stream_id=c.stream_id AND j.partition_id=c.partition_id "
        "AND j.generation=c.generation AND j.attempt=c.attempt "
        "JOIN oly_cell.tasks t ON t.tenant_id=c.tenant_id AND t.task_id=c.task_id "
        "AND t.stream_id=c.stream_id AND t.partition_id=c.partition_id "
        "AND t.generation=c.generation AND t.attempt=c.attempt "
        "WHERE c.tenant_id=$1 AND c.task_id=$2", args);
    REQUIRE(PQntuples(row) == 1);
    const auto batch_bytes = from_hex(text(row, 0, 0));
    CHECK(sha256(batch_bytes).str() == text(row, 0, 1));
    const auto original_bytes = from_hex(text(row, 0, 3));
    CHECK(sha256(original_bytes).str() == text(row, 0, 2));
    CHECK(text(row, 0, 2) == text(row, 0, 17));
    REQUIRE(integer(row, 0, 4) == task_result_codec_version);
    CHECK(integer(row, 0, 6) == world.epoch.value);
    for (int column = 7; column <= 11; ++column) {
        CAPTURE(column);
        CHECK(text(row, 0, column) == "t");
    }
    CHECK(text(row, 0, 12) == receipt.principal_hex);
    CHECK(text(row, 0, 13) == receipt.action);
    CHECK(text(row, 0, 14) == receipt.command_hex);
    CHECK(text(row, 0, 15) == receipt.digest_hex);
    CHECK(from_hex(text(row, 0, 16)) == receipt.result);
    CHECK(text(row, 0, 18) == id_hex(world.stream.stream.bytes()));
    CHECK(integer(row, 0, 19) == world.partition.value);
    CHECK(integer(row, 0, 20) == closure.generation);
    CHECK(integer(row, 0, 21) == closure.attempt);

    const auto batch = decode_commit_batch(batch_bytes);
    REQUIRE(batch);
    CHECK(same_identity(batch->identity, envelope.origin));
    CHECK(batch->digest == envelope.digest);
    CHECK(batch->guard.partition == world.partition);
    CHECK(batch->guard.epoch == world.epoch);
    CHECK(batch->guard.expected == envelope.admission_guard.expected);
    CHECK(batch->guard.required_permissions == write_permission);
    CHECK(batch->terminal_state == CommandState::committed);
    CHECK(batch->result_code == receipt.result_code);
    CHECK(batch->result == receipt.result);
    CHECK(batch->lifecycle == Lifecycle::active);
    REQUIRE(batch->facts.size() == 1);
    CHECK(batch->facts.front().kind == observed_fact_kind);
    CHECK(batch->facts.front().payload == receipt.result);
    CHECK(batch->acl.empty());
    CHECK(batch->tasks.empty());
    CHECK(batch->outbox.empty());
    CHECK(batch->reservations.empty());
    CHECK(batch->settlements.empty());
    const auto original = decode_task_known_result(original_bytes);
    REQUIRE(original);
    CHECK(original->claim.task.id == task_id);
    CHECK(original->claim.task.stream == world.stream);
    CHECK(original->claim.task.origin == command);
    CHECK(original->claim.generation == Generation{2});
    CHECK(original->claim.task.attempt == Attempt{1});
    CHECK(original->intent.claim.epoch == world.epoch);
    CHECK(original->completion.kind == TaskCompletion::Kind::delivered);
    CHECK(original->completion.task == task_id);
    CHECK(original->completion.stream == world.stream);
    CHECK(original->completion.generation == Generation{2});
    const auto original_batch = encode_commit_batch(original->completion.result);
    REQUIRE(original_batch);
    // Only one task changes this head: the live candidate is the exact original
    // completion batch, rather than a later reconstruction of its identity/result.
    CHECK(*original_batch == batch_bytes);
    const TaskResultKey key{world.stream, task_id, Generation{2}, Attempt{1}};
    const auto candidate = install_candidate_ref(key, *batch);
    REQUIRE(candidate);
    CHECK(id_hex(candidate->id.bytes()) == text(row, 0, 5));
    CHECK(candidate->batch_digest.str() == text(row, 0, 1));

    // Replay the positive proof after the worker has already confirmed it. This
    // exercises current owner/ACL and the exact saved identity/digest, with no HTTP.
    const TaskResultRecord record{
        original->intent.claim, task_result_codec_version, original_bytes, sha256(original_bytes)};
    auto confirmed = observer->confirm_candidate(TaskInstallCandidateRequest{record, *candidate});
    REQUIRE(confirmed);
    REQUIRE(confirmed->observation == TaskResultInstallationObservation::confirmed);
    REQUIRE(confirmed->receipt.has_value());
    REQUIRE(confirmed->evidence.has_value());
    CHECK(same_identity(confirmed->receipt->identity, batch->identity));
    CHECK(confirmed->receipt->digest == batch->digest);
    CHECK(confirmed->receipt->state == batch->terminal_state);
    CHECK(confirmed->receipt->result_code == batch->result_code);
    CHECK(confirmed->receipt->result == batch->result);
    REQUIRE(confirmed->receipt->retain_until.has_value());
    CHECK(*confirmed->receipt->retain_until == batch->retain_until);
    auto candidates = observer->scan_candidates(world.partition, world.epoch, 4);
    REQUIRE(candidates);
    CHECK(candidates->candidates.empty());
    CHECK_FALSE(candidates->next.has_value());
    auto retained = observer->scan_retained_results(world.partition, world.epoch, 4);
    REQUIRE(retained);
    CHECK(retained->records.empty());

    const auto journal = read_journal(*fixture, world.stream, task_id);
    CHECK(journal.installed);
    CHECK(journal.command_hex == receipt.command_hex);
    CHECK(journal.action == receipt.action);
    CHECK(journal.digest_hex == receipt.digest_hex);
    const auto fact = single_origin_fact(*fixture, world.stream, command);
    CHECK(fact.kind == observed_fact_kind);
    CHECK(fact.payload == receipt.result);
    CHECK(count_origin_facts(*fixture, world.stream, command) == 1);
    CHECK(count_receipts(*fixture, world, command) == 1);
    CHECK(count_journal_rows(*fixture, world.stream, task_id) == 1);
    const auto replayed = submit_text(*world.service, request);
    CHECK(replayed.replayed);
    CHECK(replayed.receipt.state == CommandState::committed);
    CHECK(same_identity(replayed.receipt.identity, envelope.origin));
    CHECK(replayed.receipt.digest == envelope.digest);
    CHECK(replayed.receipt.result == receipt.result);
    REQUIRE(replayed.task.has_value());
    CHECK(replayed.task->id == task_id);
    CHECK(replayed.task->state == TaskState::terminal);
    CHECK(upstream.requests() == 1);
}

TEST_CASE("Real PostgreSQL prevented candidate leaves the sole runner slot for journal recovery",
          "[integration][cell_pg][prevention_progress][model_task_worker]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    apply_worker_migrations(fixture->conn, WorkerSchema::prevention);
    auto world = seed_world(*fixture);
    auto manual = open_manual_store(world.dsn);

    // Both commands are admitted by the real service on a fresh partition. No
    // executor or HTTP provider runs while the two original results are journaled.
    for (const auto* prompt : {"prevent one known text result", "recover another known text result"}) {
        const auto accepted = submit_text(*world.service, SubmitTextTaskRequest{
            world.stream, world.principal, fixture->next_id<CommandId>(),
            prompt, task_output_bound});
        REQUIRE_FALSE(accepted.replayed);
        REQUIRE(accepted.task.has_value());
        REQUIRE(accepted.task->state == TaskState::ready);
    }
    const auto claim_now = UnixMillis{db_now(*fixture) + 1000};
    auto claims = manual->claim_due(world.partition, world.epoch, claim_now,
                                    UnixMillis{claim_now.value + 60000}, 2);
    REQUIRE(claims);
    REQUIRE(claims->size() == 2);
    for (const auto& claim : *claims) {
        REQUIRE(claim.generation == Generation{2});
        REQUIRE(claim.task.attempt == Attempt{1});
        const auto envelope = decode_envelope(claim.task.input);
        const TaskDispatchIntent intent{
            TaskClaimRef{claim.task.id, claim.task.stream, world.epoch, claim.generation,
                         claim.task.attempt},
            "openai-http-text", "prevention-progress-" + id_hex(claim.task.id.bytes()), false};
        REQUIRE(manual->begin_dispatch(intent).observation == TaskBoundaryObservation::confirmed);
        REQUIRE(manual->confirm_dispatch_sent(intent).observation == TaskBoundaryObservation::confirmed);
        TextTaskResult payload;
        payload.output = upstream_text;
        payload.provider = upstream_provider;
        payload.model = envelope.model;
        payload.input_tokens = upstream_input_tokens;
        payload.output_tokens = upstream_output_tokens;
        auto encoded = encode_text_task_result(payload);
        REQUIRE(encoded);
        CommitBatch batch;
        batch.identity = envelope.origin;
        batch.digest = envelope.digest;
        batch.guard = envelope.admission_guard;
        batch.guard.required_permissions = envelope.required_permissions;
        batch.now = claim_now;
        batch.terminal_state = CommandState::committed;
        batch.result_code = result_code;
        batch.result = *encoded;
        batch.retain_until = UnixMillis{claim_now.value + envelope.receipt_retention_ms};
        batch.lifecycle = Lifecycle::active;
        FactDraft fact;
        fact.event = fixture->next_id<EventId>();
        fact.schema_version = 1;
        fact.kind = observed_fact_kind;
        fact.payload = *encoded;
        batch.facts.push_back(std::move(fact));
        REQUIRE(validate_batch(batch));
        TaskKnownResult known;
        known.claim = claim;
        known.intent = intent;
        known.completion.kind = TaskCompletion::Kind::delivered;
        known.completion.task = claim.task.id;
        known.completion.stream = claim.task.stream;
        known.completion.generation = claim.generation;
        known.completion.result = std::move(batch);
        auto bytes = encode_task_known_result(known);
        REQUIRE(bytes);
        const TaskResultRecord record{intent.claim, task_result_codec_version, *bytes, sha256(*bytes)};
        REQUIRE(manual->retain_result(record).observation == TaskBoundaryObservation::confirmed);
    }

    // Choose roles by the actual full-key journal ordering, never by raw ID or
    // admission/ULID generation order. Both records fit in the runner's first page.
    auto page = manual->scan_retained_results(world.partition, world.epoch, 2);
    REQUIRE(page);
    REQUIRE(page->records.size() == 2);
    const auto first = page->records[0];
    const auto second = page->records[1];
    Args order;
    order.id(first.claim.stream.tenant);
    order.id(first.claim.task);
    order.id(second.claim.stream.tenant);
    order.id(second.claim.task);
    auto ordered = sql(fixture->conn,
        "SELECT (a.tenant_id,a.stream_id,a.task_id,a.generation,a.attempt) < "
        "(b.tenant_id,b.stream_id,b.task_id,b.generation,b.attempt) "
        "FROM oly_cell.task_result_journal a CROSS JOIN oly_cell.task_result_journal b "
        "WHERE a.tenant_id=$1 AND a.task_id=$2 AND b.tenant_id=$3 AND b.task_id=$4", order);
    REQUIRE(PQntuples(ordered) == 1);
    REQUIRE(text(ordered, 0, 0) == "t");
    auto first_known = decode_task_known_result(first.payload);
    auto second_known = decode_task_known_result(second.payload);
    REQUIRE(first_known);
    REQUIRE(second_known);
    const auto& first_batch = first_known->completion.result;
    const auto& second_batch = second_known->completion.result;
    const TaskResultInstallationRequest first_lookup{first, first_batch.identity, first_batch.digest};
    const TaskResultInstallationRequest second_lookup{second, second_batch.identity, second_batch.digest};
    auto retained = manual->retain_candidate(first, first_batch);
    REQUIRE(retained.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(retained.candidate.has_value());
    const TaskInstallCandidateRequest prevent{first, *retained.candidate};
    REQUIRE(manual->prevent_candidate(prevent).observation == TaskBoundaryObservation::confirmed);
    auto forbidden = manual->lookup_candidate(first_lookup);
    REQUIRE_FALSE(forbidden);
    REQUIRE(forbidden.error().code == "cell.candidate_never_install");
    auto absent = manual->lookup_candidate(second_lookup);
    REQUIRE(absent);
    REQUIRE_FALSE(absent->has_value());
    auto candidates = manual->scan_candidates(world.partition, world.epoch, 2);
    REQUIRE(candidates);
    REQUIRE(candidates->candidates.empty());
    REQUIRE_FALSE(candidates->next.has_value());
    REQUIRE_FALSE(read_journal(*fixture, world.stream, first.claim.task).installed);
    REQUIRE_FALSE(read_journal(*fixture, world.stream, second.claim.task).installed);

    // A closed source cannot issue HTTP. The executor spy separately detects any
    // attempted redispatch, including one rejected before reaching that source.
    class ClosedSource final : public oly::app::TextCompletionSource {
    public:
        std::atomic<unsigned> starts{0};
        bool begin_notified(const gateway::CompletionRequest&, std::uint64_t, Ready) override {
            ++starts;
            return false;
        }
        std::optional<gateway::Completion> take(std::uint64_t) override { return std::nullopt; }
        std::optional<gateway::Completion> take_or_abort(std::uint64_t) noexcept override {
            return std::nullopt;
        }
    };
    auto source = std::make_shared<ClosedSource>();
    std::atomic<unsigned> executor_starts{0};
    auto options = worker_options(world);
    options.runner.max_in_flight = 1;
    options.runner.max_retained_results_per_pump = 2;
    options.runner.candidate_required = true;
    options.require_install_candidates = true;
    const auto recovery_now = UnixMillis{claim_now.value + 1000};
    oly::app::TaskStorageWorker worker(
        options, oly::app::make_task_postgres_store_factory(worker_store_options(world.dsn)),
        std::make_unique<ExecutorSpy>(source, executor_starts), nullptr,
        text_revalidator_factory(recovery_now.value));
    REQUIRE(worker.start());
    REQUIRE(wait_until_running(worker, 2s));
    bool positively_confirmed = false;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto snapshot = worker.snapshot();
        REQUIRE(snapshot.in_flight <= 1);
        INFO("worker error=" << snapshot.last_error.code);
        Args args;
        args.id(second.claim.stream.tenant);
        args.id(second.claim.task);
        auto proof = sql(fixture->conn,
            "SELECT installed_at_ms IS NOT NULL AND confirmed_at_ms IS NOT NULL "
            "FROM oly_cell.task_install_candidates WHERE tenant_id=$1 AND task_id=$2", args);
        if (PQntuples(proof) == 1 && text(proof, 0, 0) == "t") {
            positively_confirmed = true;
            break;
        }
        std::this_thread::sleep_for(5ms);
    }
    CHECK(positively_confirmed);
    const auto stopped = worker.stop(oly::app::TaskStorageWorker::Clock::now() + 2s);
    REQUIRE(stopped.wait_for(5s) == std::future_status::ready);
    const auto& report = stopped.get();
    worker.join();
    require_clean_stop(report);
    CHECK(report.final.revalidated >= 1);
    CHECK(executor_starts.load() == 0);
    CHECK(source->starts.load() == 0);

    const auto first_closure = read_closure(*fixture, world.stream, first.claim.task);
    CHECK(first_closure.task_state != "terminal");
    CHECK(first_closure.receipt_state != "committed");
    CHECK(first_closure.generation == first.claim.generation.value);
    CHECK(first_closure.attempt == first.claim.attempt.value);
    CHECK_FALSE(first_closure.journal_installed);
    CHECK(count_origin_facts(*fixture, world.stream, first_batch.identity.key.command) == 0);
    auto still_forbidden = manual->lookup_candidate(first_lookup);
    REQUIRE_FALSE(still_forbidden);
    CHECK(still_forbidden.error().code == "cell.candidate_never_install");
    Args prevented;
    prevented.id(first.claim.stream.tenant);
    prevented.id(first.claim.task);
    auto prevention = sql(fixture->conn,
        "SELECT prevented_at_ms IS NOT NULL,prevention_epoch,installed_at_ms IS NULL,"
        "confirmed_at_ms IS NULL FROM oly_cell.task_install_candidates "
        "WHERE tenant_id=$1 AND task_id=$2", prevented);
    REQUIRE(PQntuples(prevention) == 1);
    CHECK(text(prevention, 0, 0) == "t");
    CHECK(integer(prevention, 0, 1) == world.epoch.value);
    CHECK(text(prevention, 0, 2) == "t");
    CHECK(text(prevention, 0, 3) == "t");
    const auto second_closure = read_closure(*fixture, world.stream, second.claim.task);
    CHECK(second_closure.task_state == "terminal");
    CHECK(second_closure.receipt_state == "committed");
    CHECK(second_closure.journal_installed);
    auto saved = manual->lookup_candidate(second_lookup);
    REQUIRE(saved);
    REQUIRE(saved->has_value());
    CHECK((**saved).installed);
    CHECK((**saved).record.payload == second.payload);
    CHECK((**saved).record.payload_digest == second.payload_digest);
    CHECK((**saved).batch.now == recovery_now);
    const auto original_bytes = encode_commit_batch(second_batch);
    const auto fresh_bytes = encode_commit_batch((**saved).batch);
    REQUIRE(original_bytes);
    REQUIRE(fresh_bytes);
    CHECK(*original_bytes != *fresh_bytes);
    auto confirmed = manual->confirm_candidate(TaskInstallCandidateRequest{second, (**saved).candidate});
    REQUIRE(confirmed);
    REQUIRE(confirmed->observation == TaskResultInstallationObservation::confirmed);
    REQUIRE(confirmed->receipt.has_value());
    REQUIRE(confirmed->evidence.has_value());
    CHECK(same_identity(confirmed->receipt->identity, second_batch.identity));
    CHECK(confirmed->receipt->digest == second_batch.digest);
    CHECK(confirmed->receipt->result == second_batch.result);
    CHECK(count_origin_facts(*fixture, world.stream, second_batch.identity.key.command) == 1);
    auto outstanding = manual->scan_retained_results(world.partition, world.epoch, 2);
    REQUIRE(outstanding);
    REQUIRE(outstanding->records.size() == 1);
    CHECK(outstanding->records.front().claim.task == first.claim.task);
    CHECK(outstanding->records.front().payload == first.payload);
    CHECK(outstanding->records.front().payload_digest == first.payload_digest);
    auto remaining = manual->scan_candidates(world.partition, world.epoch, 2);
    REQUIRE(remaining);
    CHECK(remaining->candidates.empty());
    CHECK_FALSE(remaining->next.has_value());
}

namespace {

enum class SuccessorScenario {
    outstanding, installed, changed_before_install, prevented_transfer, prevented_host
};

struct HostSpoolDirectory {
    std::filesystem::path path;
    explicit HostSpoolDirectory(CommandId id)
        : path(std::filesystem::temp_directory_path() / ("oly-prevented-pg-" + id.str())) {
        REQUIRE(std::filesystem::create_directory(path));
    }
    ~HostSpoolDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

struct PreventedHost {
    using Spool = oly::app::TaskHandoffSpool;
    using Worker = oly::app::TaskStorageWorker;

    static std::unique_ptr<Spool> open_spool(const HostSpoolDirectory& directory,
                                             const oly::app::TaskStorageHandoffIdentity& id) {
        Spool::Options options;
        options.directory = directory.path;
        options.store_namespace = id.store_namespace;
        options.partition = id.partition;
        auto opened = Spool::open(std::move(options));
        REQUIRE(opened);
        return std::move(*opened);
    }

    // Open the spool before arming the fail-stop slot. The host detaches before
    // slot destruction, and the directory survives both publications and joins.
    HostSpoolDirectory directory;
    std::unique_ptr<Spool> spool;
    oly::app::TaskStorageShutdownSlot slot;
    // The host's noexcept destructor also joins and publishes on assertion failure.
    std::optional<oly::app::TaskStorageHost> host;

    PreventedHost(oly::app::TaskStorageHandoffIdentity id, std::unique_ptr<Worker> worker)
        : directory(id.handoff_id), spool(open_spool(directory, id)),
          slot(id, std::move(worker)), host(std::in_place, slot, *spool) {}

    template<class Predicate>
    void wait_running(Predicate ready) const {
        const auto deadline = Worker::Clock::now() + 5s;
        for (;;) {
            const auto view = slot.worker()->snapshot();
            INFO("worker error=" << view.last_error.code << " pumps=" << view.pumps);
            REQUIRE(view.state == oly::app::TaskStorageState::running);
            REQUIRE(view.in_flight <= 1);
            REQUIRE(view.unknown == 0);
            if (ready(view)) return;
            REQUIRE(Worker::Clock::now() < deadline);
            std::this_thread::sleep_for(5ms);
        }
    }
};

void check_text_successor_recovery(SuccessorScenario scenario) {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");
    const bool installed = scenario == SuccessorScenario::installed;
    const bool changed_before_install = scenario == SuccessorScenario::changed_before_install;
    apply_worker_migrations(fixture->conn, WorkerSchema::successor);
    auto world = seed_world(*fixture);
    auto manual = open_manual_store(world.dsn);
    const auto command = fixture->next_id<CommandId>();
    const SubmitTextTaskRequest request{world.stream, world.principal, command,
                                        "recover a saved text successor", task_output_bound};
    const auto accepted = submit_text(*world.service, request);
    REQUIRE_FALSE(accepted.replayed);
    REQUIRE(accepted.task);
    const auto task = accepted.task->id;
    // Drive each delivery up to the journal boundary on the real model executor.
    LoopbackServer upstream(upstream_body, 200);
    upstream.start();
    auto provider = gateway::HttpLLMProvider::create(provider_config(upstream));
    REQUIRE(provider);
    auto source = std::make_shared<oly::app::HttpTextCompletionSource>(**provider);
    oly::app::TextTaskExecutor producer(source, text_executor_options());
    const auto deliver = [&](TaskId id) {
        const auto now = UnixMillis{db_now(*fixture) + 1000};
        auto claims = manual->claim_due(world.partition, world.epoch, now,
                                        UnixMillis{now.value + 60000}, 1);
        REQUIRE(claims);
        REQUIRE(claims->size() == 1);
        TaskKnownResult known;
        known.claim = std::move(claims->front());
        const auto& claim = known.claim;
        REQUIRE(claim.task.id == id);
        REQUIRE(claim.generation == Generation{2});
        REQUIRE(claim.task.attempt == Attempt{1});
        auto prepared = producer.prepare(claim);
        REQUIRE(prepared.kind == TaskPreparation::Kind::dispatch);
        known.intent = std::move(prepared.intent);
        REQUIRE(known.intent.claim.epoch == world.epoch);
        REQUIRE(manual->begin_dispatch(known.intent).observation == TaskBoundaryObservation::confirmed);
        REQUIRE(manual->confirm_dispatch_sent(known.intent).observation == TaskBoundaryObservation::confirmed);
        producer.start(claim, known.intent);
        std::vector<TaskCompletion> out;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (producer.poll(out, 1)) break;
            std::this_thread::sleep_for(2ms);
        }
        REQUIRE(out.size() == 1);
        REQUIRE(out.front().kind == TaskCompletion::Kind::delivered);
        known.completion = std::move(out.front());
        auto bytes = encode_task_known_result(known);
        REQUIRE(bytes);
        TaskResultRecord record{known.intent.claim, task_result_codec_version, *bytes, sha256(*bytes)};
        REQUIRE(manual->retain_result(record).observation == TaskBoundaryObservation::confirmed);
        return std::pair{std::move(known), std::move(record)};
    };
    const auto [known, record] = deliver(task);
    const auto& claim = known.claim;
    REQUIRE(upstream.requests() == 1);
    const auto& original = known.completion.result;
    auto root = manual->retain_candidate(record, original);
    REQUIRE(root.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(root.candidate);
    const auto change_owner = [&] {
        Args owner;
        owner.integer(world.partition.value);
        owner.id(fixture->next_id<CellId>());
        auto changed = sql(fixture->conn, "UPDATE oly_cell.partitions SET cell_id=$2,"
            "owner_epoch=owner_epoch+1 WHERE partition_id=$1 RETURNING owner_epoch", owner);
        REQUIRE(PQntuples(changed) == 1);
        world.epoch = OwnerEpoch{integer(changed, 0, 0)};
        REQUIRE(world.epoch != record.claim.epoch);
    };
    const auto recovery_options = [&] {
        auto options = worker_options(world);
        options.runner.max_in_flight = 1;
        options.runner.journal_required = true;
        options.runner.candidate_required = true;
        options.runner.successor_recovery = true;
        options.require_install_candidates = true;
        return options;
    };
    std::atomic<unsigned> executor_starts{0};
    auto executor = std::make_unique<ExecutorSpy>(source, executor_starts);
    std::optional<TaskRunner> transfer_runner;
    std::optional<PreventedHost> hosted;
    const TaskResultKey key{world.stream, task, claim.generation, claim.task.attempt};
    TaskInstallCandidateRequest predecessor{record, *root.candidate};
    const auto fresh_now = UnixMillis{original.now.value + 1000};
    const bool transfer = scenario == SuccessorScenario::prevented_transfer ||
                          scenario == SuccessorScenario::prevented_host;
    if (transfer) {
        // Only the outer journal claim follows the new owner. The saved root still
        // carries the old guard, so the first pump must keep it pending.
        change_owner();
        predecessor.record.claim.epoch = world.epoch;
        REQUIRE(original.guard.epoch != world.epoch);
    }
    if (scenario == SuccessorScenario::prevented_host) {
        const oly::app::TaskStorageHandoffIdentity stop_id{sha256(world.stream.tenant.bytes()),
            fixture->next_id<CommandId>(), world.partition, world.epoch};
        hosted.emplace(stop_id, std::make_unique<oly::app::TaskStorageWorker>(
            recovery_options(), oly::app::make_task_postgres_store_factory(worker_store_options(world.dsn)),
            std::move(executor), nullptr, text_revalidator_factory(fresh_now.value + 1000)));
        auto& worker = *hosted->slot.worker();
        REQUIRE(worker.start());
        REQUIRE(wait_until_running(worker, 2s));
        hosted->wait_running([](const auto& view) {
            REQUIRE(view.completed == 0);
            return view.in_flight == 1 && view.pending_results == 1 &&
                   view.last_error.code == "cell.result_outstanding";
        });
    } else if (scenario == SuccessorScenario::prevented_transfer) {
        auto opened = TaskRunner::open(recovery_options().runner, *manual, *executor, manual.get());
        REQUIRE(opened);
        transfer_runner.emplace(std::move(*opened));
        const auto held = transfer_runner->pump(UnixMillis{db_now(*fixture)});
        REQUIRE(held.last_error.code == "cell.result_outstanding");
        REQUIRE(held.install_retried == 1);
        REQUIRE(held.completed == 0);
        REQUIRE(transfer_runner->in_flight() == 1);
        REQUIRE(transfer_runner->pending_results() == 1);
        REQUIRE_FALSE(transfer_runner->take_prevented_root(key, predecessor.candidate));
    }
    REQUIRE(manual->prevent_candidate(predecessor).observation == TaskBoundaryObservation::confirmed);

    // A fresh model batch has the same result and event but a distinct receipt lifetime.
    TextTaskRevalidator revalidator(*manual, world.partition, world.epoch, std::nullopt,
                                   [fresh_now] { return fresh_now; });
    auto fresh = revalidator.revalidate(known);
    REQUIRE(fresh);
    REQUIRE(fresh->has_value());
    const auto& batch = **fresh;
    REQUIRE(batch.retain_until != original.retain_until);
    REQUIRE(batch.guard.epoch == world.epoch);
    auto proposal = manual->retain_successor_proposal(predecessor.record, predecessor.candidate, batch);
    REQUIRE(proposal.boundary.observation == TaskBoundaryObservation::confirmed);
    REQUIRE(proposal.candidate);
    REQUIRE(*proposal.candidate != *root.candidate);
    TaskInstallSuccessorRequest successor{predecessor.record, predecessor.candidate, *proposal.candidate};
    REQUIRE(manual->activate_successor(successor).observation == TaskBoundaryObservation::confirmed);
    if (hosted) {
        // Allow a pump already in progress to finish, then observe a full sweep
        // with the activation visible. The sole slot must still own the root.
        const auto pumps = hosted->slot.worker()->snapshot().pumps;
        hosted->wait_running([&](const auto& view) {
            REQUIRE(view.in_flight == 1);
            REQUIRE(view.pending_results == 1);
            REQUIRE(view.completed == 0);
            return view.pumps >= pumps + 2 && view.last_error.code == "cell.candidate_never_install";
        });
    }
    // A historical root fails the owner fence before the prevention check.
    if (!transfer) {
        auto denied = manual->install_candidate(predecessor);
        REQUIRE(std::holds_alternative<NotCommitted>(denied));
        REQUIRE(std::get<NotCommitted>(denied).reason.code == "cell.candidate_never_install");
    }
    std::vector<std::byte> handoff_bytes;
    if (installed) {
        // Both pending batches share the same OLYR and business result. Only the
        // exact candidate can distinguish the prevented root from its successor.
        REQUIRE(same_identity(original.identity, batch.identity));
        REQUIRE(original.digest == batch.digest);
        REQUIRE(original.result_code == batch.result_code);
        REQUIRE(original.result == batch.result);
        REQUIRE(successor.predecessor.batch_digest != successor.successor.batch_digest);

        TaskHandoffSnapshot snapshot{sha256(world.stream.tenant.bytes()),
            fixture->next_id<CommandId>(), world.partition, world.epoch, {}};
        auto pending = known;
        pending.journal_record = record;
        pending.journal_confirmed = true;
        pending.requires_revalidation = true;
        pending.pending_install_confirmation = original;
        snapshot.handoff.known_results.push_back(pending); // OLYC v1
        pending.pending_install_confirmation = batch;
        pending.successor_binding = TaskInstallSuccessorBinding{successor.predecessor, successor.successor};
        snapshot.handoff.known_results.push_back(std::move(pending)); // OLYC v2
        auto encoded = encode_task_handoff_snapshot(snapshot);
        REQUIRE(encoded);
        handoff_bytes = std::move(*encoded);
        REQUIRE(std::holds_alternative<ConfirmedReceipt>(manual->install_successor(successor)));
    }
    if (installed || changed_before_install) {
        change_owner();
        successor.record.claim.epoch = world.epoch;
    }
    if (installed) {
        const auto reopened = decode_task_handoff_snapshot(handoff_bytes);
        REQUIRE(reopened);
        REQUIRE(reopened->source_epoch == record.claim.epoch);
        REQUIRE(reopened->source_epoch != world.epoch);
        const auto& results = reopened->handoff.known_results;
        REQUIRE(results.size() == 2);
        const auto v1 = encode_task_result_recovery_record(results[0]);
        const auto v2 = encode_task_result_recovery_record(results[1]);
        REQUIRE(v1);
        REQUIRE(v2);
        REQUIRE(v1->size() >= 8);
        REQUIRE(v2->size() >= 8);
        REQUIRE(to_hex(std::span<const std::byte>(*v1).first(8)) == "4f4c594300000001");
        REQUIRE(to_hex(std::span<const std::byte>(*v2).first(8)) == "4f4c594300000002");

        TaskHandoffReconcileOptions reconcile;
        reconcile.expected_namespace = sha256(world.stream.tenant.bytes());
        reconcile.expected_partition = world.partition;
        reconcile.current_epoch = world.epoch;
        reconcile.max_entries = 2;
        reconcile.exact_root_required = true;
        const auto report = reconcile_task_handoff(
            *reopened, reconcile, *manual, *manual, manual.get(), manual.get());
        REQUIRE(report);
        REQUIRE(report->entries.size() == 2);
        CHECK(report->next_cursor == 2);
        CHECK(report->end_of_known_results);
        CHECK_FALSE(report->is_acknowledgment);
        CHECK_FALSE(report->permits_retirement);
        const auto& prevented = report->entries[0];
        CHECK(prevented.index == 0);
        REQUIRE(prevented.status == TaskHandoffEntryStatus::root_prevented);
        REQUIRE(prevented.prevented_root);
        CHECK(*prevented.prevented_root == successor.predecessor);
        CHECK_FALSE(prevented.installation);
        const auto& confirmed = report->entries[1];
        CHECK(confirmed.index == 1);
        REQUIRE(confirmed.status == TaskHandoffEntryStatus::installed_confirmed);
        CHECK_FALSE(confirmed.prevented_root);
        REQUIRE(confirmed.installation);
        CHECK(confirmed.installation->observation == TaskResultInstallationObservation::confirmed);
        REQUIRE(confirmed.installation->evidence);
        REQUIRE(confirmed.installation->receipt);
        CHECK(confirmed.installation->receipt->result == batch.result);
        CHECK(confirmed.installation->receipt->retain_until == batch.retain_until);
        const auto unchanged = encode_task_handoff_snapshot(*reopened);
        REQUIRE(unchanged);
        CHECK(*unchanged == handoff_bytes);
    }
    // Read-only proof can already succeed for the installed row. It must still
    // be visible to the worker until the separate confirmation write succeeds.
    const auto prior = manual->confirm_successor_installation(successor);
    REQUIRE(prior);
    if (installed) {
        REQUIRE(prior->observation == TaskResultInstallationObservation::confirmed);
        REQUIRE(prior->receipt);
        REQUIRE(prior->receipt->terminal_at);
    } else {
        REQUIRE(prior->observation == TaskResultInstallationObservation::unresolved);
        REQUIRE_FALSE(prior->receipt);
    }
    auto journal = manual->scan_retained_results(world.partition, world.epoch, 1);
    REQUIRE(journal);
    REQUIRE(journal->records.size() == (installed ? 0u : 1u));
    if (!installed) CHECK(journal->records.front().payload == record.payload);
    auto candidates = manual->scan_candidates(world.partition, world.epoch, 1);
    REQUIRE(candidates);
    REQUIRE(candidates->candidates.empty());
    auto page = manual->scan_successor_activations(world.partition, world.epoch, 1);
    REQUIRE(page);
    REQUIRE(page->activations.size() == 1);
    const auto& before = page->activations.front().activation;
    REQUIRE(page->activations.front().predecessor == successor.predecessor);
    REQUIRE(before.candidate.candidate == successor.successor);
    REQUIRE(before.candidate.installed == installed);
    REQUIRE_FALSE(before.confirmed_at);
    REQUIRE(read_journal(*fixture, world.stream, task).installed == installed);
    REQUIRE(count_origin_facts(*fixture, world.stream, command) == (installed ? 1 : 0));
    REQUIRE(read_receipt(*fixture, world, command).state == (installed ? "committed" : "accepted"));

    auto options = recovery_options();
    if (changed_before_install) {
        // Discover the old guard before the second task even exists. A retry that
        // reports stale_owner would exit the next pump before scan_candidates().
        options.runner.max_in_flight = 2;
        auto runner = TaskRunner::open(options.runner, *manual, *executor, manual.get());
        REQUIRE(runner);
        const auto pump = [&](std::uint32_t expected_completed) {
            const auto stats = runner->pump(UnixMillis{db_now(*fixture)});
            INFO("runner error=" << stats.last_error.code);
            REQUIRE(stats.last_error.code == "cell.successor_installation_unproven");
            REQUIRE(stats.install_retried == 1);
            REQUIRE(stats.started == 0);
            REQUIRE(stats.unknown == 0);
            REQUIRE(stats.revalidated == 0);
            REQUIRE(runner->in_flight() == 1);
            REQUIRE(runner->pending_results() == 1);
            REQUIRE(stats.completed == expected_completed);
        };
        pump(0);
        const auto other_command = fixture->next_id<CommandId>();
        const auto other = submit_text(*world.service, SubmitTextTaskRequest{
            world.stream, world.principal, other_command, "progress under current owner", task_output_bound});
        REQUIRE(other.task);
        REQUIRE(other.task->id != task);
        const auto [second, second_record] = deliver(other.task->id);
        REQUIRE(second.completion.result.guard.epoch == world.epoch);
        auto candidate = manual->retain_candidate(second_record, second.completion.result);
        REQUIRE(candidate.boundary.observation == TaskBoundaryObservation::confirmed);
        REQUIRE(candidate.candidate);
        REQUIRE(count_origin_facts(*fixture, world.stream, other_command) == 0);
        pump(1);
        pump(0);
        const auto closed = read_closure(*fixture, world.stream, other.task->id);
        CHECK(closed.task_state == "terminal");
        CHECK(closed.receipt_state == "committed");
        CHECK(closed.journal_installed);
        CHECK(count_origin_facts(*fixture, world.stream, other_command) == 1);
        auto remaining = manual->scan_candidates(world.partition, world.epoch, 1);
        REQUIRE(remaining);
        CHECK(remaining->candidates.empty());

        auto pending = manual->lookup_successor_activation(successor);
        REQUIRE(pending);
        REQUIRE(pending->has_value());
        CHECK((**pending).activation_epoch == record.claim.epoch);
        CHECK((**pending).activated_at == before.activated_at);
        CHECK_FALSE((**pending).candidate.installed);
        CHECK_FALSE((**pending).installed_at);
        CHECK_FALSE((**pending).confirmed_at);
        const auto open = read_closure(*fixture, world.stream, task);
        CHECK(open.task_state != "terminal");
        CHECK(open.receipt_state == "accepted");
        CHECK_FALSE(open.journal_installed);
        CHECK(count_origin_facts(*fixture, world.stream, command) == 0);

        // Compare the entire OLYC v2 frame, including the original intent, the
        // current journal epoch, both immutable refs and the historical batch.
        auto expected = known;
        expected.journal_record = successor.record;
        expected.journal_confirmed = true;
        expected.requires_revalidation = true;
        expected.pending_install_confirmation = batch;
        expected.successor_binding = TaskInstallSuccessorBinding{successor.predecessor, successor.successor};
        const auto handoff = runner->take_handoff();
        REQUIRE(handoff.collection_error.code.empty());
        REQUIRE(handoff.unresolved_claims.size() == 1);
        CHECK(handoff.unresolved_claims.front().task == task);
        CHECK(handoff.unresolved_claims.front().epoch == world.epoch);
        REQUIRE(handoff.known_results.size() == 1);
        const auto expected_bytes = encode_task_result_recovery_record(expected);
        const auto actual_bytes = encode_task_result_recovery_record(handoff.known_results.front());
        REQUIRE(expected_bytes);
        REQUIRE(actual_bytes);
        CHECK(*actual_bytes == *expected_bytes);
        CHECK(executor_starts.load() == 0);
        CHECK(upstream.requests() == 2);
        return;
    }
    const auto expected_root = [&] {
        auto expected = known;
        expected.journal_record = predecessor.record;
        expected.journal_confirmed = true;
        expected.requires_revalidation = true;
        expected.pending_install_confirmation = original;
        return expected;
    };
    if (hosted) {
        using State = oly::app::PreventedRootState;
        auto& slot = hosted->slot;
        auto& host = *hosted->host;
        auto& spool = hosted->spool;
        const auto stop_id = slot.identity();
        const auto transfer_id = fixture->next_id<CommandId>();
        REQUIRE(transfer_id != stop_id.handoff_id);
        REQUIRE(before.activation_epoch == world.epoch);
        REQUIRE(host.prevented_root_state() == State::empty);
        REQUIRE(host.request_prevented_root(key, successor.predecessor, transfer_id) ==
                oly::app::TaskStorageAdmission::accepted);

        // No tick, stop or publication drives recovery. The lane must reuse the
        // freed slot while the host still owns the unpublished predecessor.
        hosted->wait_running([&](const auto& view) {
            const auto state = host.prevented_root_state();
            REQUIRE(state != State::failed);
            REQUIRE(state != State::closed);
            return state == State::retained && view.completed == 1 &&
                   view.in_flight == 0 && view.pending_results == 0;
        });
        REQUIRE(wait_until_closure(*fixture, world.stream, task, 5s));
        REQUIRE(executor_starts.load() == 0);
        REQUIRE(upstream.requests() == 1);
        const auto unpublished = spool->scan();
        REQUIRE(unpublished);
        REQUIRE(unpublished->empty());
        const auto published = host.publish_prevented_root();
        REQUIRE(published);
        CHECK_FALSE(published->replayed);
        REQUIRE(host.prevented_root_state() == State::confirmed);
        REQUIRE(slot.status() == oly::app::TaskStorageShutdownStatus::armed);
        const auto first = spool->scan();
        REQUIRE(first);
        REQUIRE(first->size() == 1);
        REQUIRE(first->front() == transfer_id);
        const auto initial = spool->read(transfer_id);
        REQUIRE(initial);
        TaskHandoffSnapshot expected{stop_id.store_namespace, transfer_id, world.partition, world.epoch, {}};
        expected.handoff.known_results.push_back(expected_root());
        expected.handoff.unresolved_claims.push_back(predecessor.record.claim);
        const auto expected_bytes = encode_task_handoff_snapshot(expected);
        const auto initial_bytes = encode_task_handoff_snapshot(*initial);
        REQUIRE(expected_bytes);
        REQUIRE(initial_bytes);
        REQUIRE(*initial_bytes == *expected_bytes);

        const auto stopped = host.stop_join_publish(oly::app::TaskStorageWorker::Clock::now() + 2s);
        REQUIRE(stopped);
        CHECK_FALSE(stopped->replayed);
        REQUIRE(slot.status() == oly::app::TaskStorageShutdownStatus::confirmed);
        const auto* report = slot.stop_report_after_join();
        REQUIRE(report);
        require_clean_stop(*report);
        CHECK(report->final.completed == 1);
        CHECK(report->final.unknown == 0);
        CHECK(report->final.revalidated == 0);
        // Encode the borrowed report before releasing its owning worker.
        const auto stop_bytes = encode_task_handoff_snapshot(TaskHandoffSnapshotView{
            stop_id.store_namespace, stop_id.handoff_id, world.partition, world.epoch, report->handoff});
        REQUIRE(stop_bytes);
        hosted->host.reset();
        REQUIRE(slot.release_after_confirmed());

        // Reopen under a fresh spool lock. Shutdown must not rewrite the first frame.
        spool.reset();
        spool = PreventedHost::open_spool(hosted->directory, stop_id);
        const auto ids = spool->scan();
        REQUIRE(ids);
        REQUIRE(ids->size() == 2);
        const auto transferred = spool->read(transfer_id);
        REQUIRE(transferred);
        const auto transferred_bytes = encode_task_handoff_snapshot(*transferred);
        REQUIRE(transferred_bytes);
        CHECK(*transferred_bytes == *initial_bytes);
        const auto drained = spool->read(stop_id.handoff_id);
        REQUIRE(drained);
        const auto drained_bytes = encode_task_handoff_snapshot(*drained);
        REQUIRE(drained_bytes);
        CHECK(*drained_bytes == *stop_bytes);
    } else if (transfer_runner) {
        auto& runner = *transfer_runner;
        REQUIRE(before.activation_epoch == world.epoch);
        // Sweep both the activation and the journal past their keyset cursors.
        // Neither scan may substitute the successor for an already owned root.
        for (int turn = 0; turn < 2; ++turn) {
            const auto blocked = runner.pump(UnixMillis{db_now(*fixture)});
            REQUIRE(blocked.last_error.code == "cell.candidate_never_install");
            REQUIRE(blocked.install_retried == 1);
            REQUIRE(blocked.retained_scanned >= 1);
            REQUIRE(blocked.completed == 0);
            REQUIRE(blocked.unknown == 0);
            REQUIRE(runner.in_flight() == 1);
            REQUIRE(runner.pending_results() == 1);
        }
        REQUIRE_FALSE(runner.take_prevented_root(key, successor.successor));
        auto taken = runner.take_prevented_root(key, successor.predecessor);
        REQUIRE(taken);
        REQUIRE(runner.in_flight() == 0);
        REQUIRE(runner.pending_results() == 0);
        REQUIRE(runner.locally_drained());
        REQUIRE_FALSE(taken->successor_binding);
        const auto expected_bytes = encode_task_result_recovery_record(expected_root());
        const auto actual_bytes = encode_task_result_recovery_record(*taken);
        REQUIRE(expected_bytes);
        REQUIRE(actual_bytes);
        REQUIRE(*actual_bytes == *expected_bytes);

        auto pending = manual->lookup_successor_activation(successor);
        REQUIRE(pending);
        REQUIRE(pending->has_value());
        REQUIRE_FALSE((**pending).candidate.installed);
        REQUIRE_FALSE((**pending).confirmed_at);
        REQUIRE_FALSE(read_journal(*fixture, world.stream, task).installed);
        REQUIRE(count_origin_facts(*fixture, world.stream, command) == 0);
        const auto recovered = runner.pump(UnixMillis{db_now(*fixture)});
        INFO("runner error=" << recovered.last_error.code);
        REQUIRE(recovered.completed == 1);
        CHECK(recovered.errors == 0);
        CHECK(recovered.unknown == 0);
        CHECK(recovered.revalidated == 0);
        CHECK(runner.locally_drained());
    } else {
        oly::app::TaskStorageWorker worker(
            options, oly::app::make_task_postgres_store_factory(worker_store_options(world.dsn)),
            std::move(executor), nullptr, text_revalidator_factory(fresh_now.value + 1000));
        REQUIRE(worker.start());
        REQUIRE(wait_until_running(worker, 2s));
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto snapshot = worker.snapshot();
            if (snapshot.completed || snapshot.lane_exited) break;
            std::this_thread::sleep_for(5ms);
        }
        const auto stopped = worker.stop(oly::app::TaskStorageWorker::Clock::now() + 2s);
        REQUIRE(stopped.wait_for(5s) == std::future_status::ready);
        const auto& report = stopped.get();
        worker.join();
        INFO("worker error=" << report.final.last_error.code);
        require_clean_stop(report);
        CHECK(report.final.completed == 1);
        CHECK(report.final.unknown == 0);
        CHECK(report.final.revalidated == 0);
    }
    CHECK(executor_starts.load() == 0);
    CHECK(upstream.requests() == 1);

    // Recovery must have recorded positive confirmation itself. This independent
    // observer uses only the read port for the successor proof.
    auto saved = manual->lookup_successor_activation(successor);
    REQUIRE(saved);
    REQUIRE(saved->has_value());
    const auto& after = **saved;
    REQUIRE(after.confirmed_at);
    CHECK(after.activation_epoch == batch.guard.epoch);
    CHECK(after.activated_at == before.activated_at);
    CHECK(after.installed_epoch == batch.guard.epoch);
    REQUIRE(after.installed_at);
    if (installed) CHECK(after.installed_at == before.installed_at);
    CHECK(after.candidate.record.claim.epoch == world.epoch);
    CHECK(after.candidate.record.payload == record.payload);
    CHECK(after.candidate.batch.guard.epoch == batch.guard.epoch);
    CHECK(after.candidate.candidate == successor.successor);
    auto proof = manual->confirm_successor_installation(successor);
    REQUIRE(proof);
    REQUIRE(proof->observation == TaskResultInstallationObservation::confirmed);
    REQUIRE(proof->receipt);
    REQUIRE(proof->evidence);
    CHECK(same_identity(proof->receipt->identity, accepted.receipt.identity));
    CHECK(proof->receipt->digest == accepted.receipt.digest);
    CHECK(proof->receipt->state == CommandState::committed);
    CHECK(proof->receipt->result_code == result_code);
    CHECK(proof->receipt->result == original.result);
    CHECK(proof->receipt->retain_until == batch.retain_until);
    REQUIRE(proof->receipt->result_version);
    CHECK(proof->receipt->result_version->head == Sequence{1});
    if (installed) CHECK(proof->receipt->terminal_at == prior->receipt->terminal_at);
    auto forbidden = manual->confirm_candidate({successor.record, successor.predecessor});
    REQUIRE_FALSE(forbidden);
    CHECK(forbidden.error().code == "cell.candidate_never_install");
    Args scope;
    scope.id(world.stream.tenant);
    scope.id(task);
    auto root_state = sql(fixture->conn, "SELECT prevented_at_ms IS NOT NULL AND installed_at_ms "
        "IS NULL AND confirmed_at_ms IS NULL FROM oly_cell.task_install_candidates "
        "WHERE tenant_id=$1 AND task_id=$2", scope);
    REQUIRE(PQntuples(root_state) == 1);
    CHECK(text(root_state, 0, 0) == "t");
    auto pending = manual->scan_successor_activations(world.partition, world.epoch, 1);
    REQUIRE(pending);
    CHECK(pending->activations.empty());
    auto outstanding = manual->scan_retained_results(world.partition, world.epoch, 1);
    REQUIRE(outstanding);
    CHECK(outstanding->records.empty());
    const auto closure = read_closure(*fixture, world.stream, task);
    CHECK(closure.task_state == "terminal");
    CHECK(closure.generation == claim.generation.value);
    CHECK(closure.attempt == claim.task.attempt.value);
    CHECK(closure.receipt_state == "committed");
    CHECK(closure.journal_installed);
    CHECK(count_receipts(*fixture, world, command) == 1);
    CHECK(count_journal_rows(*fixture, world.stream, task) == 1);
    const auto fact = single_origin_fact(*fixture, world.stream, command);
    CHECK(fact.kind == observed_fact_kind);
    CHECK(fact.payload == original.result);
}

} // namespace

TEST_CASE("Real PostgreSQL worker recovers a text successor without redispatch",
          "[integration][cell_pg][model_task_worker][successor_recovery][candidate_resolution]") {
    SECTION("activated successor still outstanding in the journal") {
        check_text_successor_recovery(SuccessorScenario::outstanding);
    }
    SECTION("new owner confirms an installed successor absent from the journal scan") {
        check_text_successor_recovery(SuccessorScenario::installed);
    }
    SECTION("new owner keeps an uninstalled successor and progresses in the other slot") {
        check_text_successor_recovery(SuccessorScenario::changed_before_install);
    }
}

TEST_CASE("Real PostgreSQL runner recovers a successor only after explicit prevented root transfer",
          "[integration][cell_pg][model_task_worker][successor_recovery][candidate_resolution][prevented_transfer]") {
    check_text_successor_recovery(SuccessorScenario::prevented_transfer);
}

TEST_CASE("Real PostgreSQL host transfers a prevented root and recovers its successor without redispatch",
          "[integration][cell_pg][model_task_worker][successor_recovery][candidate_resolution][prevented_host]") {
    check_text_successor_recovery(SuccessorScenario::prevented_host);
}

TEST_CASE("Real PostgreSQL worker expires due commands and preserves in-flight evidence",
          "[integration][cell_pg][model_task_worker][command_expiry]") {
    auto fixture = Fixture::open();
    if (!fixture) SKIP("OLY_PG_DSN is not set");

    // Ensure the full schema required by admission quota and command deadline expiry.
    const char* root = std::getenv("OLY_SOURCE_ROOT");
    for (const char* name : {
             "0002_task_runner_dispatch_guard",
             "0003_dispatch_authorization",
             "0004_task_recovery_scan",
             "0005_authority_provision",
             "0006_task_result_journal",
             "0007_task_install_candidates",
             "0008_task_candidate_prevention",
             "0009_task_candidate_successor_proposals",
             "0010_task_candidate_successor_installation",
             "0011_task_successor_recovery_index",
             "0012_admission_quota",
             "0013_synchronous_genesis",
             "0014_admission_bytes",
             "0015_admission_account_lifecycle",
             "0016_command_deadline_expiry"}) {
        Args args;
        args.add(name);
        auto installed = sql(fixture->conn,
            "SELECT 1 FROM oly_cell.schema_migrations WHERE candidate=$1", args);
        if (PQntuples(installed) == 1) continue;
        std::ifstream file(std::string(root && *root ? root : ".") + "/schema/" + name + ".sql",
                           std::ios::binary);
        REQUIRE(file.good());
        const std::string script{std::istreambuf_iterator<char>(file),
                                 std::istreambuf_iterator<char>()};
        PgResult result{PQexec(fixture->conn, script.c_str())};
        REQUIRE(static_cast<PGresult*>(result) != nullptr);
        INFO("required migration=" << name);
        REQUIRE(PQresultStatus(result) == PGRES_COMMAND_OK);
    }

    // The worker must never claim or dispatch an expired task in these cases.
    struct IdleExecutor final : TaskExecutor {
        bool has_capacity() const noexcept override { return false; }
        TaskPreparation prepare(const TaskClaim&) override {
            TaskPreparation out;
            out.kind = TaskPreparation::Kind::retryable;
            out.reason = oly::err("test.idle_executor_unused");
            return out;
        }
        void start(const TaskClaim&, const TaskDispatchIntent&) override {}
        std::uint32_t poll(std::vector<TaskCompletion>&, std::uint32_t) override { return 0; }
        void request_cancel(const StreamKey&, TaskId, Generation) noexcept override {}
    };

    auto expiry_worker_options = [&](const World& world) {
        auto options = worker_options(world);
        options.expire_due_commands = true;
        options.expiry_retention_ms = 3600000;
        options.expiry_interval = 1ms;
        options.max_expiries_per_pump = 8;
        return options;
    };

    auto configure_account = [&](const World& world) {
        Args args;
        args.id(world.stream.tenant);
        args.integer(world.partition.value);
        args.id(world.principal);
        sql(fixture->conn,
            "INSERT INTO oly_cell.admission_accounts "
            "(tenant_id,partition_id,principal_id,max_pending,max_pending_bytes) "
            "VALUES ($1,$2,$3,1,4096)", args);
    };

    auto account_usage = [&](const World& world) {
        Args args;
        args.id(world.stream.tenant);
        args.integer(world.partition.value);
        args.id(world.principal);
        auto row = sql(fixture->conn,
            "SELECT pending,pending_bytes FROM oly_cell.admission_accounts "
            "WHERE tenant_id=$1 AND partition_id=$2 AND principal_id=$3", args);
        REQUIRE(PQntuples(row) == 1);
        return std::pair<std::int64_t, std::int64_t>{integer(row, 0, 0),
                                                     integer(row, 0, 1)};
    };

    auto make_request = [&](const World& world, std::optional<UnixMillis> deadline,
                            std::optional<TaskId> task_id) {
        AdmissionRequest request;
        request.identity.key = {world.stream, world.principal, model_text_action,
                                fixture->next_id<CommandId>()};
        request.identity.issuer_generation = Generation{1};
        request.identity.issued_at = UnixMillis{world.now - 1000};
        request.identity.admission_until = UnixMillis{world.now + 60000};
        request.identity.authentication = sha256(std::vector<std::byte>{std::byte{0x41}});
        request.canonical_input = {std::byte{0x42}, std::byte{0x43}, std::byte{0x44}};
        request.digest = {request_digest_version, sha256(request.canonical_input)};
        request.guard = {world.partition, world.epoch,
                         {Sequence{0}, Revision{0}, Revision{0}, Revision{1}},
                         write_permission};
        request.now = UnixMillis{world.now};
        request.execution_deadline = deadline;
        if (task_id) {
            AdmissionRequest::TaskAdmission task;
            task.task = *task_id;
            task.ready_at = UnixMillis{world.now - 1000};
            task.ticket = std::nullopt;
            task.input_schema = 1;
            task.input = {std::byte{0x51}, std::byte{0x52}};
            request.task = std::move(task);
        }
        return request;
    };

    auto admit_request = [&](PostgresCellStore& store, const AdmissionRequest& request) {
        auto outcome = store.admit(request);
        if (auto* rejected = std::get_if<NotCommitted>(&outcome)) {
            FAIL("admission rejected: " << rejected->reason.code << " "
                                        << rejected->reason.message);
        }
        if (auto* unknown = std::get_if<UnknownCommit>(&outcome)) {
            FAIL("admission unknown: " << unknown->observation_error.code);
        }
        auto* confirmed = std::get_if<ConfirmedReceipt>(&outcome);
        REQUIRE(confirmed != nullptr);
        REQUIRE_FALSE(confirmed->replayed);
        REQUIRE(confirmed->receipt.state == CommandState::accepted);
        if (request.task) {
            REQUIRE(confirmed->task.has_value());
            CHECK(confirmed->task->id == request.task->task);
            CHECK(confirmed->task->state == TaskState::ready);
            CHECK(confirmed->task->generation == Generation{1});
            CHECK(confirmed->task->attempt == Attempt{0});
        } else {
            CHECK_FALSE(confirmed->task.has_value());
        }
    };

    struct ExpiryState {
        std::string receipt_state;
        std::string result_code;
        bool reconciliation_pending{};
        std::string inbox_state;
        std::string task_state;
        bool task_present{};
        std::int64_t task_generation{};
        std::int64_t task_attempt{};
        bool claim_until_set{};
    };

    auto read_expiry_state = [&](const World& world, CommandId command) {
        Args args;
        args.id(world.stream.tenant);
        args.id(world.principal);
        args.id(world.stream.stream);
        args.add(model_text_action);
        args.id(command);
        auto row = sql(fixture->conn,
            "SELECT r.state::text, coalesce(r.result_code,''), r.reconciliation_pending, "
            "i.state::text, coalesce(t.state::text,''), t.task_id IS NOT NULL, "
            "coalesce(t.generation,0), coalesce(t.attempt,0), "
            "t.claim_until_ms IS NOT NULL "
            "FROM oly_cell.receipts r JOIN oly_cell.inbox i "
            "ON i.tenant_id=r.tenant_id AND i.principal_id=r.principal_id "
            "AND i.stream_id=r.stream_id AND i.action=r.action "
            "AND i.command_id=r.command_id "
            "LEFT JOIN oly_cell.tasks t ON t.tenant_id=r.tenant_id "
            "AND t.stream_id=r.stream_id AND t.origin_principal_id=r.principal_id "
            "AND t.origin_action=r.action AND t.origin_command_id=r.command_id "
            "WHERE r.tenant_id=$1 AND r.principal_id=$2 AND r.stream_id=$3 "
            "AND r.action=$4 AND r.command_id=$5", args);
        REQUIRE(PQntuples(row) == 1);
        ExpiryState out;
        out.receipt_state = text(row, 0, 0);
        out.result_code = text(row, 0, 1);
        out.reconciliation_pending = text(row, 0, 2) == "t";
        out.inbox_state = text(row, 0, 3);
        out.task_state = text(row, 0, 4);
        out.task_present = text(row, 0, 5) == "t";
        out.task_generation = integer(row, 0, 6);
        out.task_attempt = integer(row, 0, 7);
        out.claim_until_set = text(row, 0, 8) == "t";
        return out;
    };

    auto wait_until = [&](auto&& predicate, std::chrono::milliseconds cap) {
        const auto deadline = std::chrono::steady_clock::now() + cap;
        while (std::chrono::steady_clock::now() < deadline) {
            if (predicate()) return true;
            std::this_thread::sleep_for(2ms);
        }
        return predicate();
    };

    auto stop_worker = [&](oly::app::TaskStorageWorker& worker) {
        const auto stopped = worker.stop(
            oly::app::TaskStorageWorker::Clock::now() + 2s);
        REQUIRE(stopped.wait_for(5s) == std::future_status::ready);
        const auto report = stopped.get();
        worker.join();
        return report;
    };

    SECTION("due ready task expires, releases quota and reports cleanly") {
        auto world = seed_world(*fixture);
        configure_account(world);
        const auto task_id = fixture->next_id<TaskId>();
        auto request = make_request(world, UnixMillis{world.now - 1000}, task_id);
        const auto command = request.identity.key.command;
        auto store = open_manual_store(world.dsn);
        admit_request(*store, request);
        const auto held = account_usage(world);
        REQUIRE(held.first == 1);
        REQUIRE(held.second > 0);

        oly::app::TaskStorageWorker worker(
            expiry_worker_options(world),
            oly::app::make_task_postgres_store_factory(worker_store_options(world.dsn)),
            std::make_unique<IdleExecutor>());
        REQUIRE(worker.start());
        REQUIRE(wait_until_running(worker, 2s));
        REQUIRE(wait_until([&] {
            const auto state = read_expiry_state(world, command);
            return state.receipt_state == "failed" && state.inbox_state == "failed" &&
                   state.task_state == "terminal" &&
                   worker.snapshot().commands_expired >= 1;
        }, 3s));

        const auto report = stop_worker(worker);
        CHECK(report.final.lane_exited);
        CHECK(report.final.state == oly::app::TaskStorageState::stopped);
        CHECK(report.final.commands_expired >= 1);
        CHECK(report.final.command_expiries_marked == 0);
        CHECK(report.final.command_expiry_errors == 0);

        const auto state = read_expiry_state(world, command);
        CHECK(state.receipt_state == "failed");
        CHECK(state.result_code == "deadline_exceeded");
        CHECK_FALSE(state.reconciliation_pending);
        CHECK(state.inbox_state == "failed");
        CHECK(state.task_state == "terminal");
        CHECK(state.task_present);
        CHECK(state.task_generation == 1);
        CHECK(state.task_attempt == 0);
        CHECK_FALSE(state.claim_until_set);

        const auto released = account_usage(world);
        CHECK(released.first == 0);
        CHECK(released.second == 0);

        Args args;
        args.id(world.stream.tenant);
        args.id(world.principal);
        args.id(world.stream.stream);
        args.add(model_text_action);
        args.id(command);
        args.id(task_id);
        auto detail = sql(fixture->conn,
            "SELECT r.terminal_at_ms IS NOT NULL, r.admission_metered, "
            "coalesce(r.admission_bytes,0), "
            "(SELECT count(*) FROM oly_cell.task_attempts a WHERE a.tenant_id=r.tenant_id "
            "AND a.task_id=$6) "
            "FROM oly_cell.receipts r "
            "WHERE r.tenant_id=$1 AND r.principal_id=$2 AND r.stream_id=$3 "
            "AND r.action=$4 AND r.command_id=$5", args);
        REQUIRE(PQntuples(detail) == 1);
        CHECK(text(detail, 0, 0) == "t");
        CHECK(text(detail, 0, 1) == "t");
        CHECK(integer(detail, 0, 2) > 0);
        CHECK(integer(detail, 0, 3) == 0);
    }

    SECTION("expired command with attempt evidence is marked for reconciliation") {
        auto world = seed_world(*fixture);
        configure_account(world);
        const auto task_id = fixture->next_id<TaskId>();
        auto request = make_request(world, UnixMillis{world.now + 60000}, task_id);
        const auto command = request.identity.key.command;
        auto store = open_manual_store(world.dsn);
        admit_request(*store, request);
        const auto held = account_usage(world);
        REQUIRE(held.first == 1);
        REQUIRE(held.second > 0);

        const auto claim_now = db_now(*fixture);
        auto claims = store->claim_due(world.partition, world.epoch,
                                       UnixMillis{claim_now + 1000},
                                       UnixMillis{claim_now + 60000}, 64);
        REQUIRE(claims);
        const TaskClaim* claimed = nullptr;
        for (const auto& claim : *claims) {
            if (claim.task.id == task_id) claimed = &claim;
        }
        REQUIRE(claimed != nullptr);
        TaskDispatchIntent intent;
        intent.claim = {claimed->task.id, claimed->task.stream, world.epoch,
                        claimed->generation, claimed->task.attempt};
        intent.supplier = "expiry-test";
        intent.effect_key = "expiry-effect";
        intent.supplier_supports_idempotency = true;
        const auto dispatched = store->begin_dispatch(intent);
        REQUIRE(dispatched.observation == TaskBoundaryObservation::confirmed);

        Args args;
        args.id(world.stream.tenant);
        args.id(world.principal);
        args.id(world.stream.stream);
        args.add(model_text_action);
        args.id(command);
        sql(fixture->conn,
            "UPDATE oly_cell.receipts SET execution_deadline_ms=oly_cell.wall_ms()-1 "
            "WHERE tenant_id=$1 AND principal_id=$2 AND stream_id=$3 AND action=$4 "
            "AND command_id=$5", args);

        oly::app::TaskStorageWorker worker(
            expiry_worker_options(world),
            oly::app::make_task_postgres_store_factory(worker_store_options(world.dsn)),
            std::make_unique<IdleExecutor>());
        REQUIRE(worker.start());
        REQUIRE(wait_until_running(worker, 2s));
        REQUIRE(wait_until([&] {
            const auto state = read_expiry_state(world, command);
            return state.reconciliation_pending &&
                   worker.snapshot().command_expiries_marked >= 1;
        }, 3s));

        const auto report = stop_worker(worker);
        CHECK(report.final.lane_exited);
        CHECK(report.final.state == oly::app::TaskStorageState::stopped);
        CHECK(report.final.commands_expired == 0);
        CHECK(report.final.command_expiries_marked >= 1);
        CHECK(report.final.command_expiry_errors == 0);

        const auto state = read_expiry_state(world, command);
        CHECK(state.receipt_state == "accepted");
        CHECK(state.result_code.empty());
        CHECK(state.reconciliation_pending);
        CHECK(state.inbox_state == "accepted");
        CHECK(state.task_state == "dispatching");
        CHECK(state.task_present);
        CHECK(state.task_generation == 2);
        CHECK(state.task_attempt == 1);
        CHECK(state.claim_until_set);
        const auto retained = account_usage(world);
        CHECK(retained.first == 1);
        CHECK(retained.second == held.second);

        Args scope;
        scope.id(world.stream.tenant);
        scope.id(task_id);
        auto attempts = sql(fixture->conn,
            "SELECT count(*) FROM oly_cell.task_attempts WHERE tenant_id=$1 AND task_id=$2",
            scope);
        REQUIRE(PQntuples(attempts) == 1);
        CHECK(integer(attempts, 0, 0) == 1);
    }

    SECTION("ordinary unexpired command keeps accepted state and pending quota") {
        auto world = seed_world(*fixture);
        configure_account(world);
        auto request = make_request(world, UnixMillis{world.now + 60000}, std::nullopt);
        const auto command = request.identity.key.command;
        auto store = open_manual_store(world.dsn);
        admit_request(*store, request);
        const auto held = account_usage(world);
        REQUIRE(held.first == 1);
        REQUIRE(held.second > 0);

        oly::app::TaskStorageWorker worker(
            expiry_worker_options(world),
            oly::app::make_task_postgres_store_factory(worker_store_options(world.dsn)),
            std::make_unique<IdleExecutor>());
        REQUIRE(worker.start());
        REQUIRE(wait_until_running(worker, 2s));
        REQUIRE(wait_until([&] { return worker.snapshot().pumps >= 3; }, 3s));

        const auto report = stop_worker(worker);
        CHECK(report.final.lane_exited);
        CHECK(report.final.state == oly::app::TaskStorageState::stopped);
        CHECK(report.final.commands_expired == 0);
        CHECK(report.final.command_expiries_marked == 0);
        CHECK(report.final.command_expiry_errors == 0);

        const auto state = read_expiry_state(world, command);
        CHECK(state.receipt_state == "accepted");
        CHECK(state.result_code.empty());
        CHECK_FALSE(state.reconciliation_pending);
        CHECK(state.inbox_state == "accepted");
        CHECK_FALSE(state.task_present);
        const auto still_held = account_usage(world);
        CHECK(still_held.first == 1);
        CHECK(still_held.second == held.second);
    }
}
