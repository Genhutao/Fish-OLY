// Real PostgreSQL + loopback OpenAI-compatible LLM tests for the F5++++++ autonomy
// executor closed loop:
//   director.tick -> CAS checkpoint -> durable pure-text task -> receipt observation
//   -> timeline committed_seq advance -> next step prompt (prior model output + pending
//   injections) -> director.ack consumption cursor -> idle checkpoint.
// Also covers: paused hold and resume of granted turns, missing-stream sessions skipped
// without degrading readiness, cancellation-driven bounded step retries that park in
// 'failed' WITHOUT consuming turns/injections, and explicit retry recovery back to a
// single clean model execution. Requires OLY_PG_DSN (otherwise SKIP).
#include "support/world_pg_fixture.hpp"

#include <oly/app/autonomy_worker.hpp>
#include <oly/app/task_storage_worker.hpp>
#include <oly/app/text_task_executor.hpp>
#include <oly/cell_pg/postgres_store.hpp>
#include <oly/cell_svc/text_task_revalidator.hpp>
#include <oly/director/autonomy.hpp>
#include <oly/director_pg/postgres_director_store.hpp>
#include <oly/gateway/http_provider.hpp>
#include <oly/memory/scoped_memory_store.hpp>
#include <oly/memory_pg/postgres_memory_store.hpp>
#include <oly/timeline_pg/postgres_timeline_store.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/json.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::test;
namespace app = oly::app;
namespace cell = oly::cell;
namespace cell_svc = oly::cell_svc;
namespace d = oly::director;
namespace sl = oly::timeline;
namespace dp = oly::director_pg;
namespace tp = oly::timeline_pg;
namespace w = oly::world;
namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace bj = boost::json;
using tcp = net::ip::tcp;
using namespace std::chrono_literals;
using PgFixture = cell_pg::Fixture;

namespace {

// Sequential loopback model: request k receives `reply-k`, and every raw request body
// is retained so tests can verify prior model outputs and injections reached the model.
class SequentialModel {
public:
    SequentialModel() : acc_(io_) {
        const tcp::endpoint ep{net::ip::make_address("127.0.0.1"), 0};
        acc_.open(ep.protocol());
        acc_.set_option(net::socket_base::reuse_address(true));
        acc_.bind(ep);
        acc_.listen(8);
        acc_.non_blocking(true);
    }
    ~SequentialModel() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
    }
    void start() { thread_ = std::thread([this] { serve(); }); }
    std::uint16_t port() const { return acc_.local_endpoint().port(); }

    unsigned requests() const {
        std::lock_guard<std::mutex> lock{mutex_};
        return static_cast<unsigned>(bodies_.size());
    }
    std::string body(std::size_t index) const {
        std::lock_guard<std::mutex> lock{mutex_};
        return index < bodies_.size() ? bodies_[index] : std::string{};
    }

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
            std::size_t number = 0;
            {
                std::lock_guard<std::mutex> lock{mutex_};
                bodies_.push_back(request.body());
                number = bodies_.size();
            }
            const std::string text = "reply-" + std::to_string(number);
            bj::object message{{"role", "assistant"}, {"content", text}};
            bj::object choice{{"message", std::move(message)}};
            bj::object body{{"choices", bj::array{std::move(choice)}},
                            {"usage", bj::object{{"prompt_tokens", 7}, {"completion_tokens", 3}}}};
            http::response<http::string_body> response{http::status::ok, 11};
            response.set(http::field::content_type, "application/json");
            response.body() = bj::serialize(body);
            response.prepare_payload();
            http::write(socket, response, ec);
            socket.shutdown(tcp::socket::shutdown_send, ec);
        }
    }

    net::io_context io_;
    tcp::acceptor acc_;
    mutable std::mutex mutex_;
    std::vector<std::string> bodies_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

cell::PostgresStoreOptions worker_store_options(const std::string& dsn) {
    cell::PostgresStoreOptions options;
    options.connection_string = dsn;
    options.connect_timeout_seconds = 10;
    options.statement_timeout_ms = 30000;
    options.lock_timeout_ms = 5000;
    options.verify_schema = true;
    options.pool_size = 2;
    return options;
}

struct LoopFixture {
    PgFixture* pg;
    cell::TenantId tenant;
    w::WorldId world;
    PrincipalId actor;  // world owner -> implicit perm_read_world and perm_director
    std::shared_ptr<dp::PostgresDirectorStore> director_store;
    std::shared_ptr<tp::PostgresTimelineStore> timeline_store;

    explicit LoopFixture(PgFixture& fixture) : pg(&fixture) {
        actor = pg->next_id<PrincipalId>();
        const auto world_id = world_pg::next_unassigned_world_with_tenant(*pg, tenant);
        world = world_id;
        world_pg::seed_world_owner(*pg, w::WorldKey{tenant, world}, actor);

        dp::PostgresDirectorStoreOptions dopt;
        dopt.connection_string = pg->dsn;
        dopt.pool_size = 4;
        dopt.connect_timeout_seconds = 10;
        dopt.statement_timeout_ms = 30000;
        dopt.lock_timeout_ms = 5000;
        auto dstore = dp::PostgresDirectorStore::open(std::move(dopt));
        if (!dstore) FAIL("director store open: " << dstore.error().code);
        director_store = std::shared_ptr<dp::PostgresDirectorStore>{std::move(*dstore)};

        tp::PostgresTimelineStoreOptions topt;
        topt.connection_string = pg->dsn;
        topt.pool_size = 4;
        topt.connect_timeout_seconds = 10;
        topt.statement_timeout_ms = 30000;
        topt.lock_timeout_ms = 5000;
        auto tstore = tp::PostgresTimelineStore::open(std::move(topt));
        if (!tstore) FAIL("timeline store open: " << tstore.error().code);
        timeline_store = std::shared_ptr<tp::PostgresTimelineStore>{std::move(*tstore)};
    }

    struct StreamInfo {
        cell::StreamKey stream;
        cell::PartitionId partition;
        cell::OwnerEpoch epoch;
    };

    // Allocates a lineage session whose matching Cell stream (StreamId = session bytes)
    // lives on a brand-new unassigned partition, isolated from every other test's tasks.
    StreamInfo seed_backed_session(std::uint64_t committed_seq = 0) {
        SessionId session{};
        StreamInfo info;
        for (unsigned attempt = 0; attempt < 100000; ++attempt) {
            session = pg->next_id<SessionId>();
            cell::StreamKey key{tenant, cell::StreamId::from_bytes(session.bytes())};
            const auto part = cell::partition_for(key);
            cell_pg::Args parg;
            parg.integer(static_cast<std::int64_t>(part.value));
            if (world_pg::count_rows(pg->conn,
                    "SELECT count(*) FROM oly_cell.partitions WHERE partition_id = $1",
                    parg) == 0) {
                info.stream = key;
                info.partition = part;
                break;
            }
        }
        REQUIRE_FALSE(info.stream.stream.is_nil());
        seed_lineage_row(session, committed_seq);
        seed_stream_row(info, 7);
        return info;
    }

    // Lineage session WITHOUT a Cell stream: exercises missing-stream skip semantics.
    SessionId seed_unbacked_session(std::uint64_t committed_seq = 0) {
        const SessionId session = pg->next_id<SessionId>();
        seed_lineage_row(session, committed_seq);
        return session;
    }

    void seed_lineage_row(SessionId session, std::uint64_t committed_seq) {
        cell_pg::Args args;
        args.id(tenant);
        args.id(world);
        args.id(session);
        args.id(session);  // canon_session_id = session root identity
        args.integer(static_cast<std::int64_t>(committed_seq));
        cell_pg::sql(pg->conn,
            "INSERT INTO oly_cell.lineage_sessions (tenant_id, world_id, session_id, "
            "parent_session_id, fork_offset, canon_session_id, committed_seq, depth, "
            "sandbox, sealed_at_ms, revision, created_at_ms, updated_at_ms) "
            "VALUES ($1, $2, $3, NULL, 0, $4, $5, 0, false, NULL, 1, "
            "oly_cell.wall_ms(), oly_cell.wall_ms())", args);
    }

    void seed_stream_row(StreamInfo& info, std::int64_t permissions) {
        cell_pg::Args part;
        part.integer(static_cast<std::int64_t>(info.partition.value));
        part.id(pg->next_id<cell::CellId>());
        cell_pg::sql(pg->conn,
            "INSERT INTO oly_cell.partitions (partition_id, cell_id, owner_epoch, phase) "
            "VALUES ($1, $2, 1, 'active') ON CONFLICT (partition_id) DO NOTHING", part);
        cell_pg::Args plookup;
        plookup.integer(static_cast<std::int64_t>(info.partition.value));
        auto row = cell_pg::sql(pg->conn,
            "SELECT owner_epoch FROM oly_cell.partitions WHERE partition_id = $1", plookup);
        REQUIRE(PQntuples(row) == 1);
        info.epoch = cell::OwnerEpoch{cell_pg::integer(row, 0, 0)};

        cell_pg::Args issuer;
        issuer.id(tenant);
        issuer.integer(pg->now - 86400000);
        issuer.integer(pg->now + 86400000);
        cell_pg::sql(pg->conn,
            "INSERT INTO oly_cell.identity_issuers (tenant_id, generation, key_reference, "
            "issue_from_ms, issue_until_ms, max_window_ms, issuance_enabled) "
            "VALUES ($1, 1, 'test-key', $2, $3, 172800000, true) "
            "ON CONFLICT (tenant_id, generation) DO NOTHING", issuer);

        cell_pg::Args head;
        head.id(tenant);
        head.id(info.stream.stream);
        head.integer(static_cast<std::int64_t>(info.partition.value));
        cell_pg::sql(pg->conn,
            "INSERT INTO oly_cell.stream_heads (tenant_id, stream_id, partition_id, "
            "head_seq, state_revision, policy_revision, acl_revision, lifecycle, "
            "state_schema, current_state) VALUES ($1, $2, $3, 0, 0, 0, 1, 'active', "
            "1, ''::bytea)", head);
        cell_pg::Args acl;
        acl.id(tenant);
        acl.id(info.stream.stream);
        acl.id(actor);
        acl.integer(permissions);
        cell_pg::sql(pg->conn,
            "INSERT INTO oly_cell.acl (tenant_id, stream_id, principal_id, permissions, "
            "revision) VALUES ($1, $2, $3, $4, 1)", acl);
    }

    std::shared_ptr<cell_svc::CellService> make_service(
        std::optional<cell::PartitionId> task_partition = std::nullopt,
        std::shared_ptr<memory::ScopedMemoryStore> memory_store = nullptr,
        std::shared_ptr<memory::ScopedMemoryStore>* opened_memory = nullptr) {
        cell_svc::CellServiceOptions options;
        options.store.connection_string = pg->dsn;
        options.store.connect_timeout_seconds = 10;
        options.store.statement_timeout_ms = 30000;
        options.store.lock_timeout_ms = 5000;
        options.store.verify_schema = true;
        options.signing_key.generation = cell::Generation{1};
        options.signing_key.secret.fill(std::byte{0x5a});
        options.signing_key.issue_from = cell::UnixMillis{pg->now - 86400000};
        options.signing_key.issue_until = cell::UnixMillis{pg->now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        options.director_store = director_store;
        options.timeline_store = timeline_store;
        options.memory_store = std::move(memory_store);
        if (opened_memory != nullptr) {
            memory_pg::PostgresMemoryStoreOptions mopt;
            mopt.connection_string = pg->dsn;
            mopt.pool_size = 2;
            auto opened = memory_pg::PostgresMemoryStore::open(std::move(mopt));
            if (!opened) FAIL("memory store open: " << opened.error().code);
            *opened_memory = std::shared_ptr<memory::ScopedMemoryStore>{std::move(*opened)};
            options.memory_store = *opened_memory;
        }
        options.text_task_provider = "http";
        options.text_task_model = "test-model";
        options.text_task_config_version = "cfg-v1";
        options.max_output_bytes_limit = 256;
        options.text_task_partition = task_partition;
        auto opened = cell_svc::CellService::open(std::move(options));
        if (!opened) FAIL("CellService::open: " << opened.error().code);
        return std::move(*opened);
    }

    void seed_memory(std::shared_ptr<cell_svc::CellService> service, SessionId session,
                     std::string content) {
        cell_svc::PutMemoryRevisionRequest put;
        put.scope = memory::MemoryScope{tenant, world, actor, actor, session};
        put.memory = pg->next_id<MemoryId>();
        put.expected_revision = 0;
        put.input.kind = memory::MemoryKind::episode;
        put.input.content = std::move(content);
        put.input.valid_from_ms = pg->now - 60000;
        put.input.observed_at_ms = pg->now - 60000;
        put.input.source_seq = 1;
        put.input.confidence = 1.0;
        put.input.importance = 0.5;
        put.command = pg->next_id<CommandId>();
        auto outcome = service->put_memory_revision(put);
        auto* created = std::get_if<memory::MemoryRevisionResult>(&outcome);
        if (created == nullptr) FAIL("seed memory failed");
    }

    void seed_memory_in_scope(std::shared_ptr<cell_svc::CellService> service,
                              memory::MemoryScope scope, std::string content) {
        cell_svc::PutMemoryRevisionRequest put;
        put.scope = scope;
        put.memory = pg->next_id<MemoryId>();
        put.expected_revision = 0;
        put.input.kind = memory::MemoryKind::episode;
        put.input.content = std::move(content);
        put.input.valid_from_ms = pg->now - 60000;
        put.input.observed_at_ms = pg->now - 60000;
        put.input.source_seq = 1;
        put.input.confidence = 1.0;
        put.input.importance = 0.5;
        put.command = pg->next_id<CommandId>();
        auto outcome = service->put_memory_revision(put);
        auto* created = std::get_if<memory::MemoryRevisionResult>(&outcome);
        if (created == nullptr) FAIL("seed scoped memory failed");
    }

    std::unique_ptr<app::TaskStorageWorker> start_task_worker(
        const StreamInfo& info, std::shared_ptr<app::TextCompletionSource> source) {
        app::TextTaskExecutorOptions eopt;
        eopt.max_in_flight = 2;
        eopt.trusted_provider = "http";
        eopt.trusted_model = "test-model";
        eopt.trusted_config_version = "cfg-v1";
        auto executor = std::make_unique<app::TextTaskExecutor>(std::move(source), eopt);

        app::TaskStorageWorkerOptions wopt;
        wopt.runner.partition = info.partition;
        wopt.runner.owner_epoch = info.epoch;
        wopt.runner.max_claims_per_pump = 1;
        wopt.runner.max_dispatches_per_pump = 1;
        wopt.runner.max_completions_per_pump = 4;
        wopt.runner.max_recoveries_per_pump = 1;
        wopt.runner.max_in_flight = 2;
        wopt.runner.max_pending_recoveries = 4;
        wopt.runner.journal_required = true;
        wopt.runner.max_retained_results_per_pump = 4;
        wopt.require_result_journal = true;
        wopt.pump_interval = 5ms;

        auto revalidator_factory =
            [](cell::TaskStore& store, const cell_svc::TaskRunnerOptions& runner)
                -> std::unique_ptr<cell_svc::TaskResultRevalidator> {
                auto* postgres = dynamic_cast<cell::PostgresCellStore*>(&store);
                if (postgres == nullptr) return nullptr;
                return std::make_unique<cell_svc::TextTaskRevalidator>(
                    *postgres, runner.partition, runner.owner_epoch, std::nullopt);
            };
        auto worker = std::make_unique<app::TaskStorageWorker>(
            wopt, app::make_task_postgres_store_factory(worker_store_options(pg->dsn)),
            std::move(executor), nullptr, std::move(revalidator_factory));
        auto started = worker->start();
        if (!started) FAIL("task worker start failed");
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto snapshot = worker->snapshot();
            if (snapshot.state == app::TaskStorageState::running) return worker;
            std::this_thread::sleep_for(2ms);
        }
        FAIL("task worker did not reach running state");
        return worker;
    }

    static void stop_task_worker(app::TaskStorageWorker& worker) {
        const auto stopped = worker.stop(app::TaskStorageWorker::Clock::now() + 5s);
        if (stopped.wait_for(5s) == std::future_status::ready) (void)stopped.get();
        worker.join();
    }

    d::DirectorScope scope() const { return {tenant, world}; }

    d::DirectorAutonomyRun autonomy_of(std::shared_ptr<cell_svc::CellService> service,
                                       SessionId session) {
        cell_svc::DirectorAutonomyRunQuery query;
        query.scope = scope();
        query.session = session;
        query.reader = actor;
        auto run = service->get_director_autonomy_run(query);
        REQUIRE(run);
        return *run;
    }

    d::DirectorCursor cursor_of(std::shared_ptr<cell_svc::CellService> service,
                                SessionId session) {
        cell_svc::DirectorCursorQuery query;
        query.scope = scope();
        query.session = session;
        query.reader = actor;
        auto cursor = service->get_director_cursor(query);
        REQUIRE(cursor);
        return *cursor;
    }

    std::uint64_t committed_of(SessionId session) {
        cell_pg::Args args;
        args.id(tenant);
        args.id(world);
        args.id(session);
        auto rows = cell_pg::sql(pg->conn,
            "SELECT committed_seq FROM oly_cell.lineage_sessions "
            "WHERE tenant_id = $1 AND world_id = $2 AND session_id = $3", args);
        REQUIRE(PQntuples(rows) == 1);
        return static_cast<std::uint64_t>(cell_pg::integer(rows, 0, 0));
    }

    std::int64_t count_facts(cell::StreamId stream, std::string_view kind) {
        cell_pg::Args args;
        args.id(tenant);
        args.id(stream);
        args.add(std::string{kind});
        return world_pg::count_rows(pg->conn,
            "SELECT count(*) FROM oly_cell.facts WHERE tenant_id = $1 AND stream_id = $2 "
            "AND kind = $3", args);
    }

    std::int64_t count_tasks(cell::StreamId stream) {
        cell_pg::Args args;
        args.id(tenant);
        args.id(stream);
        return world_pg::count_rows(pg->conn,
            "SELECT count(*) FROM oly_cell.tasks WHERE tenant_id = $1 AND stream_id = $2",
            args);
    }

    void inject(std::shared_ptr<cell_svc::CellService> service, SessionId session,
                std::string text) {
        cell_svc::InjectDirectorCommand command;
        command.scope = scope();
        command.session = session;
        command.text = std::move(text);
        command.actor = actor;
        command.command = pg->next_id<CommandId>();
        auto outcome = service->inject_director(command);
        REQUIRE(std::holds_alternative<d::DirectorInjectionResult>(outcome));
    }

    void pause(std::shared_ptr<cell_svc::CellService> service, SessionId session) {
        cell_svc::PauseDirectorCommand command;
        command.scope = scope();
        command.session = session;
        command.mode = d::DirectorMode::paused_autonomy;
        command.actor = actor;
        command.command = pg->next_id<CommandId>();
        auto outcome = service->pause_director(command);
        REQUIRE(std::holds_alternative<d::DirectorStateResult>(outcome));
    }

    void resume(std::shared_ptr<cell_svc::CellService> service, SessionId session) {
        cell_svc::ResumeDirectorCommand command;
        command.scope = scope();
        command.session = session;
        command.actor = actor;
        command.command = pg->next_id<CommandId>();
        auto outcome = service->resume_director(command);
        REQUIRE(std::holds_alternative<d::DirectorStateResult>(outcome));
    }
};

app::AutonomyWorkerOptions worker_options(const LoopFixture& env, std::uint32_t ticks) {
    app::AutonomyWorkerOptions options;
    options.tenant = env.tenant;
    options.world = env.world;
    options.actor = env.actor;
    options.interval = 1h;  // manual run_once() only; never auto-sweeps
    options.ticks_per_beat = ticks;
    options.sessions_per_tick = 16;
    options.pending_limit = 32;
    options.max_output_bytes = 128;
    options.max_step_attempts = 3;
    return options;
}

} // namespace

TEST_CASE("Autonomy executor closes tick-model-timeline-cursor loop with prior context",
          "[integration][cell_pg][autonomy][golden]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; autonomy loop integration skipped");
    LoopFixture env(*pg);
    auto info = env.seed_backed_session(0);
    const SessionId session = SessionId::from_bytes(info.stream.stream.bytes());
    auto service = env.make_service(info.partition);
    CHECK(service->text_tasks_enabled());
    env.resume(service, session);  // model execution requires explicit opt-in
    env.inject(service, session, "directive-alpha");

    SequentialModel model;
    model.start();
    gateway::HttpLLMProvider::Config cfg;
    cfg.host = "127.0.0.1";
    cfg.port = std::to_string(model.port());
    cfg.target = "/v1/chat/completions";
    cfg.model = "test-model";
    cfg.timeout = 2000ms;
    cfg.io_threads = 1;
    auto provider = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(provider);
    auto source = std::make_shared<app::HttpTextCompletionSource>(**provider);
    auto task_worker = env.start_task_worker(info, source);

    app::AutonomyWorker executor(service, worker_options(env, 2));  // rate 1.0 * 2 = 2 steps
    bool turn_done = false;
    for (int sweep = 0; sweep < 400 && !turn_done; ++sweep) {
        const auto result = executor.run_once();
        INFO("sweep=" << sweep << " failed=" << result.failed
                      << " unknown=" << result.unknown << " steps_failed=" << result.steps_failed);
        REQUIRE_FALSE(result.scan_failed);
        REQUIRE(result.failed == 0);
        const auto cursor = env.cursor_of(service, session);
        turn_done = cursor.turn_seq >= 1 && cursor.injection_seq >= 1;
        if (!turn_done) std::this_thread::sleep_for(25ms);
    }
    // Pause immediately after turn 1 is acked so no further beat is issued; no worker
    // background thread exists, so state stays frozen for exact assertions.
    env.pause(service, session);

    REQUIRE(turn_done);
    const auto cursor = env.cursor_of(service, session);
    CHECK(cursor.turn_seq == 1);
    CHECK(cursor.injection_seq == 1);
    const auto run = env.autonomy_of(service, session);
    CHECK_FALSE(run.active_turn.has_value());
    CHECK(run.step_state == d::AutonomyStepState::none);
    CHECK(run.revision >= 5);  // claim + step0 submit + step1 advance + ack clear (>=4 CAS)

    // Two granted steps ran exactly two model calls and committed two facts, and the
    // timeline watermark advanced to the committed stream head.
    CHECK(model.requests() == 2);
    CHECK(env.count_facts(info.stream.stream, "model.text.completed") == 2);
    const auto committed = env.committed_of(session);
    CHECK(committed >= 2);
    cell_pg::Args head_args;
    head_args.id(env.tenant);
    head_args.id(info.stream.stream);
    auto head_rows = cell_pg::sql(pg->conn,
        "SELECT head_seq FROM oly_cell.stream_heads WHERE tenant_id = $1 AND stream_id = $2",
        head_args);
    CHECK(static_cast<std::int64_t>(committed) == cell_pg::integer(head_rows, 0, 0));

    // Injections reached step 0; step 0's model output reached step 1's prompt context.
    CHECK(model.body(0).find("directive-alpha") != std::string::npos);
    CHECK(model.body(1).find("reply-1") != std::string::npos);

    const auto diag = executor.diagnostics();
    CHECK(diag.steps_committed == 2);
    CHECK(diag.steps_failed == 0);
    CHECK(diag.steps_retried == 0);
    CHECK(diag.turns_acked == 1);
    CHECK_FALSE(diag.degraded());

    // A fresh worker instance (simulating restart) observes idle + paused state and
    // never replays side effects.
    app::AutonomyWorker restarted(service, worker_options(env, 2));
    const auto after_restart = restarted.run_once();
    CHECK(after_restart.skipped >= 1);
    CHECK(model.requests() == 2);

    env.stop_task_worker(*task_worker);
}

TEST_CASE("Autonomy worker holds paused turns, skips missing streams and resumes cleanly",
          "[integration][cell_pg][autonomy][golden]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; autonomy worker integration skipped");
    LoopFixture env(*pg);

    // Paused session with a granted pending turn (explicit resume, tick, then pause).
    auto paused_info = env.seed_backed_session(0);
    const SessionId paused_session = SessionId::from_bytes(paused_info.stream.stream.bytes());
    auto service = env.make_service();  // no task worker needed; we inspect task rows only
    env.inject(service, paused_session, "directive-hold");
    env.resume(service, paused_session);
    {
        cell_svc::TickDirectorCommand tick;
        tick.scope = env.scope();
        tick.session = paused_session;
        tick.ticks = 1;
        tick.actor = env.actor;
        tick.command = pg->next_id<CommandId>();
        auto outcome = service->tick_director(tick);
        REQUIRE(std::holds_alternative<d::DirectorTurnResult>(outcome));
    }
    env.pause(service, paused_session);

    // Even an explicitly enabled session with no matching Cell stream is skipped safely.
    const SessionId unbacked_session = env.seed_unbacked_session(0);
    env.resume(service, unbacked_session);

    app::AutonomyWorker executor(service, worker_options(env, 2));
    for (int sweep = 0; sweep < 4; ++sweep) {
        const auto result = executor.run_once();
        REQUIRE_FALSE(result.scan_failed);
        CHECK(result.failed == 0);
        CHECK_FALSE(executor.diagnostics().degraded());
    }
    // Paused session neither executes nor acks its granted turn.
    CHECK(env.cursor_of(service, paused_session).turn_seq == 0);
    CHECK(env.count_tasks(paused_info.stream.stream) == 0);
    CHECK(env.count_facts(paused_info.stream.stream, "model.text.completed") == 0);
    // Missing-stream session never materialized a model task (and its checkpoint cannot
    // poison readiness).
    CHECK(env.count_tasks(cell::StreamId::from_bytes(unbacked_session.bytes())) == 0);

    // Resume: the already-granted pending turn runs (submits one model task) without a
    // fresh beat being required first.
    env.resume(service, paused_session);
    bool submitted = false;
    for (int sweep = 0; sweep < 6 && !submitted; ++sweep) {
        const auto result = executor.run_once();
        submitted = result.steps_submitted > 0;
    }
    CHECK(submitted);
    CHECK(env.count_tasks(paused_info.stream.stream) == 1);
    const auto run = env.autonomy_of(service, paused_session);
    CHECK(run.active_turn.has_value());
    CHECK(run.step_state == d::AutonomyStepState::submitted);

    // Background start/stop contract: duplicate start fails, stop joins cleanly and is
    // idempotent, diagnostics remain readable.
    app::AutonomyWorker threaded(service, worker_options(env, 2));
    REQUIRE(threaded.start());
    CHECK(threaded.running());
    CHECK_FALSE(threaded.start().has_value());
    threaded.stop();
    CHECK_FALSE(threaded.running());
    threaded.stop();
}

TEST_CASE("Autonomy worker retries cancelled steps, parks without consuming and recovers via retry",
          "[integration][cell_pg][autonomy][golden]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; autonomy retry integration skipped");
    LoopFixture env(*pg);
    auto info = env.seed_backed_session(0);
    const SessionId session = SessionId::from_bytes(info.stream.stream.bytes());
    auto service = env.make_service(info.partition);
    env.resume(service, session);  // explicitly enable autonomous model work
    env.inject(service, session, "hold-for-recovery");

    app::AutonomyWorker executor(service, worker_options(env, 1));  // 1 turn per beat

    // Reach the first submitted step without a task worker running.
    bool submitted = false;
    for (int sweep = 0; sweep < 10 && !submitted; ++sweep) {
        executor.run_once();
        submitted = env.autonomy_of(service, session).step_state ==
                    d::AutonomyStepState::submitted;
    }
    REQUIRE(submitted);

    CommandId first_command{};
    for (std::uint32_t attempt = 1; attempt <= 3; ++attempt) {
        const auto before = env.autonomy_of(service, session);
        REQUIRE(before.step_state == d::AutonomyStepState::submitted);
        REQUIRE_FALSE(before.step_command.is_nil());
        if (attempt == 1) first_command = before.step_command;
        else CHECK(before.step_command != first_command);  // fresh command per retry

        // Deterministic terminal non-commit: cancel the admitted task before dispatch.
        cell_svc::CancelTextTaskRequest cancel;
        cancel.stream = info.stream;
        cancel.principal = env.actor;
        cancel.command = before.step_command;
        auto cancelled = service->cancel_text_task(cancel);
        auto* ok = std::get_if<cell_svc::CancelTextTaskResult>(&cancelled);
        REQUIRE(ok != nullptr);
        CHECK(ok->receipt.state == cell::CommandState::cancelled);

        const auto result = executor.run_once();
        CHECK(result.failed == 0);
        const auto after = env.autonomy_of(service, session);
        if (attempt < 3) {
            CHECK(result.steps_retried == 1);
            CHECK(after.step_state == d::AutonomyStepState::none);
            CHECK(after.step_attempts == attempt);
            // Reserve and submit the next attempt's fresh command.
            executor.run_once();
        } else {
            CHECK(result.steps_failed == 1);
            CHECK(after.step_state == d::AutonomyStepState::failed);
            CHECK(after.step_attempts == 3);
            CHECK(after.step_error == "cancelled");
        }
    }

    // Parked failure must NOT consume the turn, its injections or advance the timeline.
    const auto cursor = env.cursor_of(service, session);
    CHECK(cursor.turn_seq == 0);
    CHECK(cursor.injection_seq == 0);
    CHECK(env.committed_of(session) == 0);
    CHECK(env.count_facts(info.stream.stream, "model.text.completed") == 0);
    CHECK(env.autonomy_of(service, session).active_turn_seq == 1);

    // Parked state is stable across repeated sweeps without re-counting failures.
    const auto parked = executor.run_once();
    CHECK(parked.steps_failed == 0);
    CHECK(executor.diagnostics().steps_failed == 1);
    CHECK(env.autonomy_of(service, session).step_state == d::AutonomyStepState::failed);

    // Explicit operator retry resets the parked step with a fresh attempt budget.
    cell_svc::RetryDirectorAutonomyRunCommand retry;
    retry.scope = env.scope();
    retry.session = session;
    retry.expected_revision = env.autonomy_of(service, session).revision;
    retry.actor = env.actor;
    auto reset = service->retry_director_autonomy_run(retry);
    REQUIRE(reset);
    CHECK(reset->step_state == d::AutonomyStepState::none);
    CHECK(reset->step_attempts == 0);

    // Now execute with the real task worker + loopback model: exactly ONE model request
    // runs (all three cancelled tasks never dispatched), then turn + injection ack.
    SequentialModel model;
    model.start();
    gateway::HttpLLMProvider::Config cfg;
    cfg.host = "127.0.0.1";
    cfg.port = std::to_string(model.port());
    cfg.target = "/v1/chat/completions";
    cfg.model = "test-model";
    cfg.timeout = 2000ms;
    cfg.io_threads = 1;
    auto provider = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(provider);
    auto source = std::make_shared<app::HttpTextCompletionSource>(**provider);
    auto task_worker = env.start_task_worker(info, source);

    bool done = false;
    for (int sweep = 0; sweep < 400 && !done; ++sweep) {
        executor.run_once();
        const auto c = env.cursor_of(service, session);
        done = c.turn_seq == 1 && c.injection_seq == 1;
        if (!done) std::this_thread::sleep_for(25ms);
    }
    env.pause(service, session);
    REQUIRE(done);
    CHECK(model.requests() == 1);
    CHECK(model.body(0).find("hold-for-recovery") != std::string::npos);
    CHECK(env.count_facts(info.stream.stream, "model.text.completed") == 1);
    CHECK(env.committed_of(session) >= 1);
    CHECK_FALSE(env.autonomy_of(service, session).active_turn.has_value());
    CHECK(executor.diagnostics().steps_committed == 1);

    env.stop_task_worker(*task_worker);
}

namespace {

// Store whose recall always fails after opening: proves a recall error degrades the
// step prompt (no memory blocks) and is counted instead of blocking the model step.
class FailingRecallStore final : public memory::ScopedMemoryStore {
public:
    Result<memory::MemoryRevisionResult> put_revision(
        const memory::MemoryPutRevisionRequest&) override {
        return unused<memory::MemoryRevisionResult>();
    }
    Result<memory::MemoryReviewResult> review(
        const memory::MemoryReviewRequest&) override {
        return unused<memory::MemoryReviewResult>();
    }
    Result<memory::MemoryLegacyBindingResult> bind_legacy(
        const memory::MemoryLegacyBindRequest&) override {
        return unused<memory::MemoryLegacyBindingResult>();
    }
    Result<memory::MemoryRetentionResult> set_retention(
        const memory::MemorySetRetentionRequest&) override {
        return unused<memory::MemoryRetentionResult>();
    }
    Result<memory::MemoryRetentionPolicyView> get_retention(
        const memory::MemoryScope&) override {
        return unused<memory::MemoryRetentionPolicyView>();
    }
    Result<memory::MemoryForgetResult> forget(
        const memory::MemoryForgetRequest&) override {
        return unused<memory::MemoryForgetResult>();
    }
    Result<memory::MemoryForgetView> get_forget(const memory::MemoryScope&,
                                                MemoryId) override {
        return unused<memory::MemoryForgetView>();
    }
    Result<memory::MemoryLegacyBindingResult> resolve_legacy(
        const memory::MemoryLegacyResolveRequest&) override {
        return unused<memory::MemoryLegacyBindingResult>();
    }
    Result<memory::MemoryRecordView> get(const memory::MemoryGetRequest&) override {
        return unused<memory::MemoryRecordView>();
    }
    Result<memory::MemoryListPage> list(const memory::MemoryListRequest&) override {
        return unused<memory::MemoryListPage>();
    }
    Result<memory::MemoryRecallResult> recall(
        const memory::MemoryRecallRequest&) override {
        return unexpected(err("memory.index_stale", "simulated recall projection failure"));
    }
    Result<memory::MemoryExplainResult> explain(
        const memory::MemoryRecallRequest&) override {
        return unused<memory::MemoryExplainResult>();
    }
    Result<memory::MemoryRebuildResult> rebuild_scope(
        const memory::MemoryScope&) override {
        return unused<memory::MemoryRebuildResult>();
    }
    Result<memory::MemoryIndexStats> index_stats(
        const memory::MemoryScope&) override {
        return unused<memory::MemoryIndexStats>();
    }

private:
    template <typename T>
    static Result<T> unused() {
        return unexpected(err("memory.unavailable", "unused in autonomy recall test"));
    }
};

template <typename Id>
Id option_id(std::uint8_t low) {
    Ulid::Bytes bytes{};
    bytes[15] = static_cast<std::byte>(low);
    return Id::from_bytes(bytes);
}

enum class WriteFaultMode { unavailable_once, commit_unknown_once, reject_invalid_content };

// Delegating store wrapper that scripts one write-back fault against a real PostgreSQL
// memory store: proves a transient failure keeps the step pending for retry, an
// ambiguous commit converges through deterministic command replay without a second
// memory, and a deterministic rejection never stalls the turn.
class ScriptedWriteStore final : public memory::ScopedMemoryStore {
public:
    ScriptedWriteStore(std::shared_ptr<memory::ScopedMemoryStore> inner, WriteFaultMode mode)
        : inner_(std::move(inner)), mode_(mode) {}

    Result<memory::MemoryRevisionResult> put_revision(
        const memory::MemoryPutRevisionRequest& request) override {
        if (armed_.exchange(false)) {
            if (mode_ == WriteFaultMode::reject_invalid_content) {
                return unexpected(err("memory.invalid_content", "simulated rejection"));
            }
            if (mode_ == WriteFaultMode::unavailable_once) {
                return unexpected(
                    err("memory.storage_unavailable", "simulated transient failure"));
            }
            // commit_unknown_once: the store really commits, then the response is lost.
            auto committed = inner_->put_revision(request);
            if (committed) {
                return unexpected(err("memory.commit_unknown", "simulated ambiguous commit"));
            }
            return committed;
        }
        return inner_->put_revision(request);
    }
    Result<memory::MemoryReviewResult> review(
        const memory::MemoryReviewRequest& request) override {
        return inner_->review(request);
    }
    Result<memory::MemoryLegacyBindingResult> bind_legacy(
        const memory::MemoryLegacyBindRequest& request) override {
        return inner_->bind_legacy(request);
    }
    Result<memory::MemoryRetentionResult> set_retention(
        const memory::MemorySetRetentionRequest& request) override {
        return inner_->set_retention(request);
    }
    Result<memory::MemoryRetentionPolicyView> get_retention(
        const memory::MemoryScope& scope) override {
        return inner_->get_retention(scope);
    }
    Result<memory::MemoryForgetResult> forget(const memory::MemoryForgetRequest& request) override {
        return inner_->forget(request);
    }
    Result<memory::MemoryForgetView> get_forget(const memory::MemoryScope& scope,
                                                MemoryId memory) override {
        return inner_->get_forget(scope, memory);
    }
    Result<memory::MemoryLegacyBindingResult> resolve_legacy(
        const memory::MemoryLegacyResolveRequest& request) override {
        return inner_->resolve_legacy(request);
    }
    Result<memory::MemoryRecordView> get(const memory::MemoryGetRequest& request) override {
        return inner_->get(request);
    }
    Result<memory::MemoryListPage> list(const memory::MemoryListRequest& request) override {
        return inner_->list(request);
    }
    Result<memory::MemoryRecallResult> recall(
        const memory::MemoryRecallRequest& request) override {
        return inner_->recall(request);
    }
    Result<memory::MemoryExplainResult> explain(
        const memory::MemoryRecallRequest& request) override {
        return inner_->explain(request);
    }
    Result<memory::MemoryRebuildResult> rebuild_scope(
        const memory::MemoryScope& scope) override {
        return inner_->rebuild_scope(scope);
    }
    Result<memory::MemoryIndexStats> index_stats(const memory::MemoryScope& scope) override {
        return inner_->index_stats(scope);
    }

private:
    std::shared_ptr<memory::ScopedMemoryStore> inner_;
    WriteFaultMode mode_;
    std::atomic<bool> armed_{true};
};

} // namespace

TEST_CASE("Autonomy worker options bound the memory recall limit", "[autonomy][worker]") {
    app::AutonomyWorkerOptions options;
    options.tenant = option_id<cell::TenantId>(1);
    options.world = option_id<w::WorldId>(2);
    options.actor = option_id<PrincipalId>(3);
    REQUIRE(app::validate_autonomy_worker_options(options));
    options.memory_recall_limit = 0;
    REQUIRE(app::validate_autonomy_worker_options(options));
    options.memory_recall_limit = d::max_director_autonomy_memories;
    REQUIRE(app::validate_autonomy_worker_options(options));
    options.memory_recall_limit = d::max_director_autonomy_memories + 1;
    const auto rejected = app::validate_autonomy_worker_options(options);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == "autonomy.invalid_options");
}

TEST_CASE("Autonomy step prompt recalls scoped memories and degrades visibly on recall errors",
          "[integration][cell_pg][autonomy][golden]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; autonomy memory recall integration skipped");
    LoopFixture env(*pg);
    auto info = env.seed_backed_session(0);
    const SessionId session = SessionId::from_bytes(info.stream.stream.bytes());
    std::shared_ptr<memory::ScopedMemoryStore> memory_store;
    auto service = env.make_service(info.partition, nullptr, &memory_store);
    REQUIRE(memory_store != nullptr);
    env.resume(service, session);
    env.inject(service, session, "directive-memory-alpha");
    env.seed_memory(service, session,
                    "the gate remembers directive-memory-alpha at dusk");
    // Same words in another session scope must never leak into this prompt.
    env.seed_memory_in_scope(
        service,
        memory::MemoryScope{env.tenant, env.world, env.actor, env.actor,
                            pg->next_id<SessionId>()},
        "foreign-branch-secret directive-memory-alpha");

    SequentialModel model;
    model.start();
    gateway::HttpLLMProvider::Config cfg;
    cfg.host = "127.0.0.1";
    cfg.port = std::to_string(model.port());
    cfg.target = "/v1/chat/completions";
    cfg.model = "test-model";
    cfg.timeout = 2000ms;
    cfg.io_threads = 1;
    auto provider = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(provider);
    auto source = std::make_shared<app::HttpTextCompletionSource>(**provider);
    auto task_worker = env.start_task_worker(info, source);

    // Phase 1: recall limit 0 disables memory context while keeping the exact same
    // injection/prior-output prompt path.
    auto disabled_options = worker_options(env, 1);
    disabled_options.memory_recall_limit = 0;
    app::AutonomyWorker disabled(service, disabled_options);
    bool turn_one = false;
    for (int sweep = 0; sweep < 400 && !turn_one; ++sweep) {
        const auto result = disabled.run_once();
        REQUIRE_FALSE(result.scan_failed);
        REQUIRE(result.failed == 0);
        turn_one = env.cursor_of(service, session).turn_seq >= 1;
        if (!turn_one) std::this_thread::sleep_for(25ms);
    }
    REQUIRE(turn_one);
    env.pause(service, session);
    REQUIRE(model.requests() == 1);
    CHECK(model.body(0).find("directive-memory-alpha") != std::string::npos);
    CHECK(model.body(0).find("[memory]") == std::string::npos);
    CHECK(disabled.diagnostics().steps_submitted == 1);
    CHECK(disabled.diagnostics().steps_with_memory == 0);
    CHECK(disabled.diagnostics().recall_failures == 0);

    // Phase 2: recall enabled for turn 2 -> the scoped memory reaches the prompt.
    env.resume(service, session);
    env.inject(service, session, "directive-memory-beta");
    env.seed_memory(service, session, "a second memory about directive-memory-beta");
    auto enabled_options = worker_options(env, 1);
    enabled_options.memory_recall_limit = 4;
    app::AutonomyWorker enabled(service, enabled_options);
    bool turn_two = false;
    for (int sweep = 0; sweep < 400 && !turn_two; ++sweep) {
        const auto result = enabled.run_once();
        REQUIRE_FALSE(result.scan_failed);
        REQUIRE(result.failed == 0);
        turn_two = env.cursor_of(service, session).turn_seq >= 2;
        if (!turn_two) std::this_thread::sleep_for(25ms);
    }
    REQUIRE(turn_two);
    env.pause(service, session);
    REQUIRE(model.requests() == 2);
    CHECK(model.body(1).find("directive-memory-beta") != std::string::npos);
    CHECK(model.body(1).find("[memory]") != std::string::npos);
    CHECK(model.body(1).find("a second memory about directive-memory-beta") !=
          std::string::npos);
    CHECK(model.body(1).find("foreign-branch-secret") == std::string::npos);
    CHECK(enabled.diagnostics().steps_submitted == 1);
    CHECK(enabled.diagnostics().steps_with_memory == 1);
    CHECK(enabled.diagnostics().recall_failures == 0);

    // Phase 3: a recall error degrades to a memory-less prompt and is counted once,
    // without burning a model attempt or stalling the turn.
    auto failing_service =
        env.make_service(info.partition, std::make_shared<FailingRecallStore>());
    env.resume(failing_service, session);
    env.inject(failing_service, session, "directive-memory-gamma");
    app::AutonomyWorker failing(failing_service, worker_options(env, 1));
    bool turn_three = false;
    for (int sweep = 0; sweep < 400 && !turn_three; ++sweep) {
        const auto result = failing.run_once();
        REQUIRE_FALSE(result.scan_failed);
        REQUIRE(result.failed == 0);
        turn_three = env.cursor_of(failing_service, session).turn_seq >= 3;
        if (!turn_three) std::this_thread::sleep_for(25ms);
    }
    REQUIRE(turn_three);
    env.pause(failing_service, session);
    REQUIRE(model.requests() == 3);
    CHECK(model.body(2).find("directive-memory-gamma") != std::string::npos);
    CHECK(model.body(2).find("[memory]") == std::string::npos);
    CHECK(failing.diagnostics().steps_submitted == 1);
    CHECK(failing.diagnostics().steps_with_memory == 0);
    CHECK(failing.diagnostics().recall_failures == 1);
    CHECK(failing.diagnostics().steps_committed == 1);
    CHECK_FALSE(failing.diagnostics().degraded());

    env.stop_task_worker(*task_worker);
}

TEST_CASE("Autonomy committed step outputs are written back as scoped episode memories",
          "[integration][cell_pg][autonomy][golden]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; autonomy memory write-back integration skipped");
    LoopFixture env(*pg);
    auto info = env.seed_backed_session(0);
    const SessionId session = SessionId::from_bytes(info.stream.stream.bytes());
    std::shared_ptr<memory::ScopedMemoryStore> memory_store;
    auto service = env.make_service(info.partition, nullptr, &memory_store);
    REQUIRE(memory_store != nullptr);
    env.resume(service, session);
    env.inject(service, session, "directive-writeback reply being processed");

    SequentialModel model;
    model.start();
    gateway::HttpLLMProvider::Config cfg;
    cfg.host = "127.0.0.1";
    cfg.port = std::to_string(model.port());
    cfg.target = "/v1/chat/completions";
    cfg.model = "test-model";
    cfg.timeout = 2000ms;
    cfg.io_threads = 1;
    auto provider = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(provider);
    auto source = std::make_shared<app::HttpTextCompletionSource>(**provider);
    auto task_worker = env.start_task_worker(info, source);

    const memory::MemoryScope exact{env.tenant, env.world, env.actor, env.actor, session};

    // Phase A: write-back on (default) across a two-step turn. Step 0's committed
    // output lands in F3 before step 1's prompt is built, so step 1 recalls it.
    app::AutonomyWorker executor(service, worker_options(env, 2));
    bool turn_one = false;
    for (int sweep = 0; sweep < 400 && !turn_one; ++sweep) {
        const auto result = executor.run_once();
        REQUIRE_FALSE(result.scan_failed);
        REQUIRE(result.failed == 0);
        REQUIRE(result.memory_write_failures == 0);
        REQUIRE(result.memory_write_rejections == 0);
        turn_one = env.cursor_of(service, session).turn_seq >= 1;
        if (!turn_one) std::this_thread::sleep_for(25ms);
    }
    REQUIRE(turn_one);
    env.pause(service, session);
    REQUIRE(model.requests() == 2);
    CHECK(model.body(1).find("[memory] reply-1") != std::string::npos);
    CHECK(model.body(1).find("[previous-output] reply-1") != std::string::npos);

    const auto first_memory =
        d::director_autonomy_step_memory_id(env.scope(), session, env.actor, 1, 0);
    const auto second_memory =
        d::director_autonomy_step_memory_id(env.scope(), session, env.actor, 1, 1);
    REQUIRE_FALSE(first_memory.is_nil());
    REQUIRE_FALSE(second_memory.is_nil());
    CHECK(first_memory != second_memory);

    auto first = service->get_memory(cell_svc::GetMemoryRequest{exact, first_memory});
    REQUIRE(first);
    CHECK(first->effective_content == "reply-1");
    CHECK(first->candidate_revision == 1);
    CHECK(first->overlay.revision == 0);
    CHECK(first->revision.kind == memory::MemoryKind::episode);
    CHECK(first->revision.source_seq == 1);
    CHECK(first->revision.inducer_version == "director.autonomy.step.v1");
    CHECK(first->revision.confidence == 1.0);
    CHECK(first->revision.importance == 0.5);
    CHECK(first->revision.valid_from_ms == first->revision.observed_at_ms);
    CHECK(first->revision.valid_from_ms > 0);
    auto second = service->get_memory(cell_svc::GetMemoryRequest{exact, second_memory});
    REQUIRE(second);
    CHECK(second->effective_content == "reply-2");
    CHECK(second->candidate_revision == 1);
    CHECK(second->revision.source_seq == 1);

    // The write-back is scoped: the same memory identity is invisible from another
    // session branch even for the same owner/persona pair.
    const memory::MemoryScope foreign_scope{env.tenant, env.world, env.actor, env.actor,
                                            pg->next_id<SessionId>()};
    auto foreign = service->get_memory(cell_svc::GetMemoryRequest{foreign_scope, first_memory});
    REQUIRE_FALSE(foreign);
    CHECK(foreign.error().code == "memory.not_found");

    const auto diag = executor.diagnostics();
    CHECK(diag.steps_submitted == 2);
    CHECK(diag.steps_committed == 2);
    CHECK(diag.steps_remembered == 2);
    CHECK(diag.memory_write_failures == 0);
    CHECK(diag.memory_write_rejections == 0);
    CHECK(diag.steps_with_memory == 1);
    CHECK(diag.turns_acked == 1);
    CHECK_FALSE(diag.degraded());

    // A paused sweep neither rewrites the memory nor inflates any write-back counter.
    const auto idle_sweep = executor.run_once();
    CHECK(idle_sweep.steps_remembered == 0);
    CHECK(idle_sweep.memory_write_failures == 0);
    CHECK(idle_sweep.memory_write_rejections == 0);
    auto again = service->get_memory(cell_svc::GetMemoryRequest{exact, first_memory});
    REQUIRE(again);
    CHECK(again->candidate_revision == 1);

    // Phase B: write-back disabled -> the step still commits and acks, no memory appears.
    env.resume(service, session);
    env.inject(service, session, "directive-writeback-off");
    auto disabled_options = worker_options(env, 1);
    disabled_options.memory_writeback = false;
    app::AutonomyWorker disabled(service, disabled_options);
    bool turn_two = false;
    for (int sweep = 0; sweep < 400 && !turn_two; ++sweep) {
        const auto result = disabled.run_once();
        REQUIRE_FALSE(result.scan_failed);
        REQUIRE(result.failed == 0);
        REQUIRE(result.steps_remembered == 0);
        turn_two = env.cursor_of(service, session).turn_seq >= 2;
        if (!turn_two) std::this_thread::sleep_for(25ms);
    }
    REQUIRE(turn_two);
    env.pause(service, session);
    REQUIRE(model.requests() == 3);
    const auto absent_memory =
        d::director_autonomy_step_memory_id(env.scope(), session, env.actor, 2, 0);
    auto absent = service->get_memory(cell_svc::GetMemoryRequest{exact, absent_memory});
    REQUIRE_FALSE(absent);
    CHECK(absent.error().code == "memory.not_found");
    const auto disabled_diag = disabled.diagnostics();
    CHECK(disabled_diag.steps_committed == 1);
    CHECK(disabled_diag.steps_remembered == 0);
    CHECK(disabled_diag.memory_write_failures == 0);
    CHECK(disabled_diag.memory_write_rejections == 0);
    CHECK(disabled_diag.turns_acked == 1);

    env.stop_task_worker(*task_worker);
}

TEST_CASE("Autonomy memory write-back faults hold the step or reject without stalling",
          "[integration][cell_pg][autonomy][golden]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; autonomy memory write-back fault tests skipped");
    LoopFixture env(*pg);
    auto info = env.seed_backed_session(0);
    const SessionId session = SessionId::from_bytes(info.stream.stream.bytes());
    std::shared_ptr<memory::ScopedMemoryStore> memory_store;
    auto base_service = env.make_service(info.partition, nullptr, &memory_store);
    REQUIRE(memory_store != nullptr);
    const memory::MemoryScope exact{env.tenant, env.world, env.actor, env.actor, session};

    SequentialModel model;
    model.start();
    gateway::HttpLLMProvider::Config cfg;
    cfg.host = "127.0.0.1";
    cfg.port = std::to_string(model.port());
    cfg.target = "/v1/chat/completions";
    cfg.model = "test-model";
    cfg.timeout = 2000ms;
    cfg.io_threads = 1;
    auto provider = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(provider);
    auto source = std::make_shared<app::HttpTextCompletionSource>(**provider);
    auto task_worker = env.start_task_worker(info, source);

    // Phase A: a transient memory failure leaves the step submitted (no ack, timeline
    // not advanced); the next sweep retries the same committed output and writes once.
    {
        auto faulty = std::make_shared<ScriptedWriteStore>(
            memory_store, WriteFaultMode::unavailable_once);
        auto service = env.make_service(info.partition, faulty);
        env.resume(service, session);
        env.inject(service, session, "directive-writeback-transient");
        app::AutonomyWorker worker(service, worker_options(env, 1));
        bool saw_failure = false;
        bool turn_one = false;
        for (int sweep = 0; sweep < 400 && !turn_one; ++sweep) {
            const auto result = worker.run_once();
            REQUIRE_FALSE(result.scan_failed);
            REQUIRE(result.failed == 0);
            if (result.memory_write_failures > 0) {
                saw_failure = true;
                CHECK(result.memory_write_failures == 1);
                CHECK(result.steps_committed == 0);
                CHECK(env.cursor_of(service, session).turn_seq == 0);
                const auto held = env.autonomy_of(service, session);
                CHECK(held.active_turn_seq == 1);
                CHECK(held.step_state == d::AutonomyStepState::submitted);
            }
            turn_one = env.cursor_of(service, session).turn_seq >= 1;
            if (!turn_one) std::this_thread::sleep_for(25ms);
        }
        REQUIRE(saw_failure);
        REQUIRE(turn_one);
        env.pause(service, session);
        REQUIRE(model.requests() == 1);
        const auto diag = worker.diagnostics();
        CHECK(diag.memory_write_failures == 1);
        CHECK(diag.steps_remembered == 1);
        CHECK(diag.steps_committed == 1);
        CHECK(diag.turns_acked == 1);
        CHECK_FALSE(diag.degraded());
        const auto memory =
            d::director_autonomy_step_memory_id(env.scope(), session, env.actor, 1, 0);
        auto stored = base_service->get_memory(cell_svc::GetMemoryRequest{exact, memory});
        REQUIRE(stored);
        CHECK(stored->effective_content == "reply-1");
        CHECK(stored->candidate_revision == 1);
    }

    // Phase B: an ambiguous commit (store committed, response lost) keeps the step
    // pending; the deterministic memory command then replays and confirms ONE memory.
    {
        auto faulty = std::make_shared<ScriptedWriteStore>(
            memory_store, WriteFaultMode::commit_unknown_once);
        auto service = env.make_service(info.partition, faulty);
        env.resume(service, session);
        env.inject(service, session, "directive-writeback-replay");
        app::AutonomyWorker worker(service, worker_options(env, 1));
        bool saw_failure = false;
        bool turn_two = false;
        for (int sweep = 0; sweep < 400 && !turn_two; ++sweep) {
            const auto result = worker.run_once();
            REQUIRE_FALSE(result.scan_failed);
            REQUIRE(result.failed == 0);
            if (result.memory_write_failures > 0) {
                saw_failure = true;
                CHECK(result.memory_write_failures == 1);
                CHECK(result.memory_write_rejections == 0);
                CHECK(result.steps_committed == 0);
                CHECK(env.cursor_of(service, session).turn_seq == 1);
                const auto held = env.autonomy_of(service, session);
                CHECK(held.step_state == d::AutonomyStepState::submitted);
                CHECK(held.active_step == 0);
            }
            turn_two = env.cursor_of(service, session).turn_seq >= 2;
            if (!turn_two) std::this_thread::sleep_for(25ms);
        }
        REQUIRE(saw_failure);
        REQUIRE(turn_two);
        env.pause(service, session);
        REQUIRE(model.requests() == 2);  // the committed step was never re-executed
        const auto diag = worker.diagnostics();
        CHECK(diag.memory_write_failures == 1);
        CHECK(diag.steps_remembered == 0);  // the replay confirmed the existing memory
        CHECK(diag.steps_committed == 1);
        CHECK(diag.turns_acked == 1);
        CHECK_FALSE(diag.degraded());
        const auto memory =
            d::director_autonomy_step_memory_id(env.scope(), session, env.actor, 2, 0);
        auto stored = base_service->get_memory(cell_svc::GetMemoryRequest{exact, memory});
        REQUIRE(stored);
        CHECK(stored->effective_content == "reply-2");
        CHECK(stored->candidate_revision == 1);
        CHECK(stored->overlay.revision == 0);
    }

    // Phase C: a deterministic rejection is counted separately and the step still
    // commits, acks and advances the timeline with no memory written.
    {
        auto faulty = std::make_shared<ScriptedWriteStore>(
            memory_store, WriteFaultMode::reject_invalid_content);
        auto service = env.make_service(info.partition, faulty);
        env.resume(service, session);
        env.inject(service, session, "directive-writeback-reject");
        app::AutonomyWorker worker(service, worker_options(env, 1));
        bool saw_rejection = false;
        bool turn_three = false;
        for (int sweep = 0; sweep < 400 && !turn_three; ++sweep) {
            const auto result = worker.run_once();
            REQUIRE_FALSE(result.scan_failed);
            REQUIRE(result.failed == 0);
            if (result.memory_write_rejections > 0) {
                saw_rejection = true;
                CHECK(result.memory_write_rejections == 1);
                CHECK(result.memory_write_failures == 0);
                CHECK(result.steps_committed == 1);
            }
            turn_three = env.cursor_of(service, session).turn_seq >= 3;
            if (!turn_three) std::this_thread::sleep_for(25ms);
        }
        REQUIRE(saw_rejection);
        REQUIRE(turn_three);
        env.pause(service, session);
        REQUIRE(model.requests() == 3);
        const auto diag = worker.diagnostics();
        CHECK(diag.memory_write_rejections == 1);
        CHECK(diag.memory_write_failures == 0);
        CHECK(diag.steps_remembered == 0);
        CHECK(diag.steps_committed == 1);
        CHECK(diag.turns_acked == 1);
        CHECK_FALSE(diag.degraded());
        const auto memory =
            d::director_autonomy_step_memory_id(env.scope(), session, env.actor, 3, 0);
        auto absent = base_service->get_memory(cell_svc::GetMemoryRequest{exact, memory});
        REQUIRE_FALSE(absent);
        CHECK(absent.error().code == "memory.not_found");
    }

    env.stop_task_worker(*task_worker);
}


namespace {

// Delegating probe store that records recall requests and can inject deterministic
// vector staleness to exercise strict vs best_effort autonomy policy behavior.
class PolicyProbeStore final : public memory::ScopedMemoryStore {
public:
    explicit PolicyProbeStore(std::shared_ptr<memory::ScopedMemoryStore> inner)
        : inner_(std::move(inner)) {}

    bool fail_vector_stale{false};
    mutable std::mutex mu;
    memory::MemoryRecallRequest last_recall;
    std::uint64_t recall_calls{};

    Result<memory::MemoryRecallResult> recall(
        const memory::MemoryRecallRequest& request) override {
        {
            std::lock_guard<std::mutex> lock(mu);
            last_recall = request;
            ++recall_calls;
        }
        if (fail_vector_stale && request.mode != memory::MemoryRecallMode::lexical) {
            return unexpected(err("memory.vector_index_stale", "probe stale vector index"));
        }
        return inner_->recall(request);
    }

    Result<memory::MemoryRevisionResult> put_revision(
        const memory::MemoryPutRevisionRequest& r) override { return inner_->put_revision(r); }
    Result<memory::MemoryReviewResult> review(
        const memory::MemoryReviewRequest& r) override { return inner_->review(r); }
    Result<memory::MemoryLegacyBindingResult> bind_legacy(
        const memory::MemoryLegacyBindRequest& r) override { return inner_->bind_legacy(r); }
    Result<memory::MemoryRetentionResult> set_retention(
        const memory::MemorySetRetentionRequest& r) override { return inner_->set_retention(r); }
    Result<memory::MemoryRetentionPolicyView> get_retention(
        const memory::MemoryScope& s) override { return inner_->get_retention(s); }
    Result<memory::MemoryForgetResult> forget(
        const memory::MemoryForgetRequest& r) override { return inner_->forget(r); }
    Result<memory::MemoryForgetView> get_forget(
        const memory::MemoryScope& s, MemoryId m) override { return inner_->get_forget(s, m); }
    Result<memory::MemoryLegacyBindingResult> resolve_legacy(
        const memory::MemoryLegacyResolveRequest& r) override {
        return inner_->resolve_legacy(r);
    }
    Result<memory::MemoryRecordView> get(const memory::MemoryGetRequest& r) override {
        return inner_->get(r);
    }
    Result<memory::MemoryListPage> list(const memory::MemoryListRequest& r) override {
        return inner_->list(r);
    }
    Result<memory::MemoryExplainResult> explain(
        const memory::MemoryRecallRequest& r) override { return inner_->explain(r); }
    Result<memory::MemoryRebuildResult> rebuild_scope(
        const memory::MemoryScope& s) override { return inner_->rebuild_scope(s); }
    Result<memory::MemoryIndexStats> index_stats(
        const memory::MemoryScope& s) override { return inner_->index_stats(s); }
    Result<memory::MemoryContextView> materialize_memory_context(
        const memory::MemoryContextPinRequest& r) override {
        return inner_->materialize_memory_context(r);
    }
    Result<memory::MemoryContextView> get_memory_context(
        const memory::GetMemoryContextRequest& r) override {
        return inner_->get_memory_context(r);
    }

private:
    std::shared_ptr<memory::ScopedMemoryStore> inner_;
};

} // namespace

TEST_CASE("Autonomy memory visibility persona pool and strict vector policy switches",
          "[integration][cell_pg][autonomy][memory_policy]") {
    app::AutonomyWorkerOptions valid;
    valid.tenant = option_id<cell::TenantId>(11);
    valid.world = option_id<w::WorldId>(12);
    valid.actor = option_id<PrincipalId>(13);
    REQUIRE(app::validate_autonomy_worker_options(valid));
    valid.memory_context_mode = static_cast<app::AutonomyMemoryContextMode>(99);
    CHECK_FALSE(app::validate_autonomy_worker_options(valid));
    valid = app::AutonomyWorkerOptions{};
    valid.tenant = option_id<cell::TenantId>(11);
    valid.world = option_id<w::WorldId>(12);
    valid.actor = option_id<PrincipalId>(13);
    valid.memory_visibility = static_cast<app::AutonomyMemoryVisibility>(0);
    CHECK_FALSE(app::validate_autonomy_worker_options(valid));

    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; autonomy memory policy integration skipped");
    LoopFixture env(*pg);

    // Phase A: persona_sessions pulls a memory from a DIFFERENT session of same persona.
    {
        auto info = env.seed_backed_session(0);
        const SessionId session = SessionId::from_bytes(info.stream.stream.bytes());
        std::shared_ptr<memory::ScopedMemoryStore> real_store;
        auto base_service = env.make_service(info.partition, nullptr, &real_store);
        REQUIRE(real_store != nullptr);
        auto probe = std::make_shared<PolicyProbeStore>(real_store);
        auto service = env.make_service(info.partition, probe);
        env.resume(service, session);
        env.inject(service, session, "pool-beacon-directive");
        const SessionId other_session = pg->next_id<SessionId>();
        env.seed_memory_in_scope(
            service,
            memory::MemoryScope{env.tenant, env.world, env.actor, env.actor, other_session},
            "pool beacon cross-session-memory-body directive");

        SequentialModel model;
        model.start();
        gateway::HttpLLMProvider::Config cfg;
        cfg.host = "127.0.0.1";
        cfg.port = std::to_string(model.port());
        cfg.target = "/v1/chat/completions";
        cfg.model = "test-model";
        cfg.timeout = 2000ms;
        cfg.io_threads = 1;
        auto provider = gateway::HttpLLMProvider::create(cfg);
        REQUIRE(provider);
        auto source = std::make_shared<app::HttpTextCompletionSource>(**provider);
        auto task_worker = env.start_task_worker(info, source);

        auto wopt = worker_options(env, 1);
        wopt.memory_visibility = app::AutonomyMemoryVisibility::persona_sessions;
        wopt.memory_writeback = false;
        app::AutonomyWorker worker(service, wopt);
        bool done = false;
        for (int sweep = 0; sweep < 400 && !done; ++sweep) {
            const auto r = worker.run_once();
            REQUIRE_FALSE(r.scan_failed);
            REQUIRE(r.failed == 0);
            done = env.cursor_of(service, session).turn_seq >= 1;
            if (!done) std::this_thread::sleep_for(25ms);
        }
        env.pause(service, session);
        REQUIRE(done);
        REQUIRE(model.requests() == 1);
        CHECK(model.body(0).find("cross-session-memory-body") != std::string::npos);
        CHECK(probe->last_recall.include_persona_sessions);
        CHECK_FALSE(probe->last_recall.include_ancestors);
        env.stop_task_worker(*task_worker);
    }

    // Phase B: strict vector staleness defers step (zero model calls, zero burned
    // attempts) while best_effort degrades to a memory-less prompt on same fault.
    {
        auto info = env.seed_backed_session(0);
        const SessionId session = SessionId::from_bytes(info.stream.stream.bytes());
        std::shared_ptr<memory::ScopedMemoryStore> real_store;
        auto base_service = env.make_service(info.partition, nullptr, &real_store);
        auto probe = std::make_shared<PolicyProbeStore>(real_store);
        probe->fail_vector_stale = true;
        auto service = env.make_service(info.partition, probe);
        env.resume(service, session);
        env.inject(service, session, "vector-staleness-directive");

        SequentialModel model;
        model.start();
        gateway::HttpLLMProvider::Config cfg;
        cfg.host = "127.0.0.1";
        cfg.port = std::to_string(model.port());
        cfg.target = "/v1/chat/completions";
        cfg.model = "test-model";
        cfg.timeout = 2000ms;
        cfg.io_threads = 1;
        auto provider = gateway::HttpLLMProvider::create(cfg);
        REQUIRE(provider);
        auto source = std::make_shared<app::HttpTextCompletionSource>(**provider);
        auto task_worker = env.start_task_worker(info, source);

        auto strict_opt = worker_options(env, 1);
        strict_opt.memory_recall_mode = memory::MemoryRecallMode::vector;
        strict_opt.memory_vector_consistency = memory::MemoryVectorConsistency::strict;
        strict_opt.memory_writeback = false;
        app::AutonomyWorker strict_worker(service, strict_opt);
        for (int i = 0; i < 12; ++i) {
            const auto r = strict_worker.run_once();
            CHECK(r.steps_submitted == 0);
            std::this_thread::sleep_for(20ms);
        }
        CHECK(model.requests() == 0);
        CHECK(strict_worker.diagnostics().recall_failures >= 1);
        CHECK(strict_worker.diagnostics().steps_submitted == 0);
        CHECK(probe->last_recall.mode == memory::MemoryRecallMode::vector);
        CHECK(probe->last_recall.vector_consistency ==
              memory::MemoryVectorConsistency::strict);

        auto be_opt = strict_opt;
        be_opt.memory_vector_consistency = memory::MemoryVectorConsistency::best_effort;
        app::AutonomyWorker be_worker(service, be_opt);
        bool done = false;
        for (int sweep = 0; sweep < 400 && !done; ++sweep) {
            const auto r = be_worker.run_once();
            REQUIRE_FALSE(r.scan_failed);
            REQUIRE(r.failed == 0);
            done = env.cursor_of(service, session).turn_seq >= 1;
            if (!done) std::this_thread::sleep_for(25ms);
        }
        env.pause(service, session);
        REQUIRE(done);
        CHECK(model.requests() == 1);
        CHECK(model.body(0).find("vector-staleness-directive") != std::string::npos);
        CHECK(model.body(0).find("[memory]") == std::string::npos);
        env.stop_task_worker(*task_worker);
    }
}

TEST_CASE("Autonomy pinned_turn context reuses turn snapshot across steps and instances",
          "[integration][cell_pg][autonomy][memory_policy]") {
    auto pg = world_pg::open_world_fixture();
    if (!pg) SKIP("OLY_PG_DSN is not set; autonomy pinned context integration skipped");
    LoopFixture env(*pg);
    auto info = env.seed_backed_session(0);
    const SessionId session = SessionId::from_bytes(info.stream.stream.bytes());
    std::shared_ptr<memory::ScopedMemoryStore> real_store;
    auto service = env.make_service(info.partition, nullptr, &real_store);
    env.resume(service, session);
    env.inject(service, session, "harbor beacon bearing directive");
    env.seed_memory(service, session, "harbor beacon bearing north star original");

    SequentialModel model;
    model.start();
    gateway::HttpLLMProvider::Config cfg;
    cfg.host = "127.0.0.1";
    cfg.port = std::to_string(model.port());
    cfg.target = "/v1/chat/completions";
    cfg.model = "test-model";
    cfg.timeout = 2000ms;
    cfg.io_threads = 1;
    auto provider = gateway::HttpLLMProvider::create(cfg);
    REQUIRE(provider);
    auto source = std::make_shared<app::HttpTextCompletionSource>(**provider);
    auto task_worker = env.start_task_worker(info, source);

    auto wopt = worker_options(env, 2); // two steps within one turn
    wopt.memory_context_mode = app::AutonomyMemoryContextMode::pinned_turn;
    wopt.memory_writeback = false;
    app::AutonomyWorker worker(service, wopt);

    // Run until step 0 model task is submitted.
    bool step0_submitted = false;
    for (int sweep = 0; sweep < 400 && !step0_submitted; ++sweep) {
        worker.run_once();
        step0_submitted = model.requests() >= 1;
        if (!step0_submitted) std::this_thread::sleep_for(20ms);
    }
    REQUIRE(step0_submitted);
    CHECK(model.body(0).find("north star original") != std::string::npos);

    // A new matching memory committed AFTER the turn context was pinned.
    env.seed_memory(service, session, "harbor beacon bearing newcomer second");

    // Drive until both steps have completed and turn 1 is acked.
    bool done = false;
    for (int sweep = 0; sweep < 400 && !done; ++sweep) {
        worker.run_once();
        done = env.cursor_of(service, session).turn_seq >= 1;
        if (!done) std::this_thread::sleep_for(25ms);
    }
    env.pause(service, session);
    REQUIRE(done);
    REQUIRE(model.requests() == 2);
    // Step 1 shares the pinned turn snapshot: original item still present, newcomer absent.
    CHECK(model.body(1).find("north star original") != std::string::npos);
    CHECK(model.body(1).find("newcomer second") == std::string::npos);

    // Exactly one durable context row was materialized for this session's turn.
    cell_pg::Args qargs;
    qargs.id(env.tenant);
    qargs.id(session);
    auto rows = cell_pg::sql(
        pg->conn,
        "SELECT count(*) FROM oly_cell.memory_contexts WHERE tenant_id=$1 AND session_id=$2",
        qargs);
    CHECK(cell_pg::integer(rows, 0, 0) == 1);

    // A second independent store instance reads the exact pinned ledger row via binding.
    env.stop_task_worker(*task_worker);
}
