// Real PostgreSQL tests for the F5++++ director injection -> F3 memory translation
// reconciliation worker: option validation, bounded reconciliation, applied/blocked/
// unknown/truncated batch accounting, permission gating inside the prepare query,
// retry_blocked opt-in, ambiguous memory COMMIT convergence and the background thread
// lifecycle.
//
// OLY_PG_DSN is an explicit opt-in to a dedicated test database; without it every case
// SKIPs. Shared tables are never cleared: each case allocates fresh tenant/world IDs.
#include "support/world_pg_fixture.hpp"

#include <oly/app/director_memory_reconcile_worker.hpp>
#include <oly/cell_svc/cell_service.hpp>
#include <oly/director_pg/postgres_director_store.hpp>
#include <oly/memory/scoped_memory_store.hpp>
#include <oly/memory_pg/postgres_memory_store.hpp>
#include <oly/timeline_pg/postgres_timeline_store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

using namespace oly;
using namespace oly::test;
namespace app = oly::app;
namespace cell = oly::cell;
namespace cell_svc = oly::cell_svc;
namespace d = oly::director;
namespace dp = oly::director_pg;
namespace mem = oly::memory;
namespace mpg = oly::memory_pg;
namespace tp = oly::timeline_pg;
namespace w = oly::world;

namespace {

enum class MemoryFaultMode { pass, reject_invalid_content_once, commit_unknown_once };

// Delegates to the real PostgreSQL memory store, injecting a single deterministic
// rejection or ambiguous COMMIT on the first put_revision call for fault-path tests.
class ScriptedMemoryStore final : public mem::ScopedMemoryStore {
public:
    explicit ScriptedMemoryStore(std::shared_ptr<mem::ScopedMemoryStore> inner)
        : inner_(std::move(inner)) {}

    void mode(MemoryFaultMode value) noexcept { mode_ = value; }

    Result<mem::MemoryRevisionResult> put_revision(
        const mem::MemoryPutRevisionRequest& request) override {
        switch (mode_) {
            case MemoryFaultMode::reject_invalid_content_once:
                mode_ = MemoryFaultMode::pass;
                return unexpected(
                    err("memory.invalid_content", "scripted deterministic rejection"));
            case MemoryFaultMode::commit_unknown_once:
                mode_ = MemoryFaultMode::pass;
                return unexpected(
                    err("memory.commit_unknown", "scripted ambiguous memory commit"));
            case MemoryFaultMode::pass:
                break;
        }
        return inner_->put_revision(request);
    }
    Result<mem::MemoryReviewResult> review(
        const mem::MemoryReviewRequest& request) override {
        return inner_->review(request);
    }
    Result<mem::MemoryLegacyBindingResult> bind_legacy(
        const mem::MemoryLegacyBindRequest& request) override {
        return inner_->bind_legacy(request);
    }
    Result<mem::MemoryRetentionResult> set_retention(
        const mem::MemorySetRetentionRequest& request) override {
        return inner_->set_retention(request);
    }
    Result<mem::MemoryRetentionPolicyView> get_retention(
        const mem::MemoryScope& scope) override {
        return inner_->get_retention(scope);
    }
    Result<mem::MemoryForgetResult> forget(
        const mem::MemoryForgetRequest& request) override {
        return inner_->forget(request);
    }
    Result<mem::MemoryForgetView> get_forget(const mem::MemoryScope& scope,
                                             MemoryId memory) override {
        return inner_->get_forget(scope, memory);
    }
    Result<mem::MemoryLegacyBindingResult> resolve_legacy(
        const mem::MemoryLegacyResolveRequest& request) override {
        return inner_->resolve_legacy(request);
    }
    Result<mem::MemoryRecordView> get(const mem::MemoryGetRequest& request) override {
        return inner_->get(request);
    }
    Result<mem::MemoryListPage> list(const mem::MemoryListRequest& request) override {
        return inner_->list(request);
    }
    Result<mem::MemoryRecallResult> recall(
        const mem::MemoryRecallRequest& request) override {
        return inner_->recall(request);
    }
    Result<mem::MemoryExplainResult> explain(
        const mem::MemoryRecallRequest& request) override {
        return inner_->explain(request);
    }
    Result<mem::MemoryRebuildResult> rebuild_scope(
        const mem::MemoryScope& scope) override {
        return inner_->rebuild_scope(scope);
    }
    Result<mem::MemoryIndexStats> index_stats(const mem::MemoryScope& scope) override {
        return inner_->index_stats(scope);
    }

private:
    std::shared_ptr<mem::ScopedMemoryStore> inner_;
    MemoryFaultMode mode_{MemoryFaultMode::pass};
};

struct MemoryReconcileFixture {
    explicit MemoryReconcileFixture(cell_pg::Fixture& fixture) : pg(fixture) {
        dp::PostgresDirectorStoreOptions director_options;
        director_options.connection_string = pg.dsn;
        director_options.pool_size = 4;
        auto opened_director =
            dp::PostgresDirectorStore::open(std::move(director_options));
        REQUIRE(opened_director.has_value());
        director_store =
            std::shared_ptr<dp::PostgresDirectorStore>{std::move(*opened_director)};

        tp::PostgresTimelineStoreOptions timeline_options;
        timeline_options.connection_string = pg.dsn;
        timeline_options.pool_size = 4;
        auto opened_timeline =
            tp::PostgresTimelineStore::open(std::move(timeline_options));
        REQUIRE(opened_timeline.has_value());
        timeline_store =
            std::shared_ptr<tp::PostgresTimelineStore>{std::move(*opened_timeline)};

        mpg::PostgresMemoryStoreOptions memory_options;
        memory_options.connection_string = pg.dsn;
        memory_options.pool_size = 4;
        auto opened_memory = mpg::PostgresMemoryStore::open(std::move(memory_options));
        REQUIRE(opened_memory.has_value());
        memory_store = std::shared_ptr<mem::ScopedMemoryStore>{std::move(*opened_memory)};

        world = world_pg::next_unassigned_world_with_tenant(pg, tenant);
        owner = pg.next_id<PrincipalId>();
        world_pg::seed_world_owner(pg, w::WorldKey{tenant, world}, owner);
        scope = d::DirectorScope{tenant, world};
        service = open_service(memory_store);
    }

    std::shared_ptr<cell_svc::CellService> open_service(
        std::shared_ptr<mem::ScopedMemoryStore> memory) {
        cell_svc::CellServiceOptions options;
        options.store.connection_string = pg.dsn;
        options.store.connect_timeout_seconds = 10;
        options.store.statement_timeout_ms = 30000;
        options.store.lock_timeout_ms = 5000;
        options.store.verify_schema = true;
        options.signing_key.generation = cell::Generation{1};
        options.signing_key.secret.fill(std::byte{0x6d});
        options.signing_key.issue_from = cell::UnixMillis{pg.now - 86400000};
        options.signing_key.issue_until = cell::UnixMillis{pg.now + 86400000};
        options.signing_key.max_window_ms = 172800000;
        options.max_append_attempts = 3;
        options.identity_window_ms = 60000;
        options.receipt_retention_ms = 86400000;
        options.director_store = director_store;
        options.timeline_store = timeline_store;
        options.memory_store = std::move(memory);
        auto opened = cell_svc::CellService::open(std::move(options));
        REQUIRE(opened.has_value());
        return std::shared_ptr<cell_svc::CellService>{std::move(*opened)};
    }

    SessionId seed_session() {
        const SessionId session = pg.next_id<SessionId>();
        const SessionId canon = pg.next_id<SessionId>();
        cell_pg::Args args;
        args.id(tenant);
        args.id(world);
        args.id(session);
        args.id(canon);
        cell_pg::sql(pg.conn,
                     "INSERT INTO oly_cell.lineage_sessions (tenant_id, world_id, "
                     "session_id, parent_session_id, fork_offset, canon_session_id, "
                     "committed_seq, depth, sandbox, sealed_at_ms, revision, "
                     "created_at_ms, updated_at_ms) VALUES ($1, $2, $3, NULL, 0, $4, 0, "
                     "0, false, NULL, 1, oly_cell.wall_ms(), oly_cell.wall_ms())",
                     args);
        return session;
    }

    d::DirectorInjectionResult inject(const std::shared_ptr<cell_svc::CellService>& svc,
                                      SessionId session, std::string text,
                                      PrincipalId actor) {
        cell_svc::InjectDirectorCommand command;
        command.scope = scope;
        command.session = session;
        command.kind = d::DirectorInjectionKind::narration;
        command.text = std::move(text);
        command.actor = actor;
        command.command = pg.next_id<CommandId>();
        auto outcome = svc->inject_director(command);
        if (auto* result = std::get_if<d::DirectorInjectionResult>(&outcome)) {
            return *result;
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
            FAIL("inject rejected: " << rejected->reason.code << " / "
                                     << rejected->reason.message);
        }
        FAIL("inject commit unknown");
    }

    mem::MemoryScope memory_scope(SessionId session, PrincipalId actor) const {
        return mem::MemoryScope{tenant, world, actor, actor, session};
    }

    d::DirectorMemoryTranslationPage translations(SessionId session,
                                                  std::optional<d::DirectorMemoryTranslationStatus>
                                                      status = std::nullopt) {
        cell_svc::DirectorMemoryTranslationsQuery query;
        query.scope = scope;
        query.session = session;
        query.status = status;
        query.limit = d::default_director_memory_translation_page;
        query.reader = owner;
        auto page = service->list_director_memory_translations(query);
        REQUIRE(page.has_value());
        return *page;
    }

    cell_pg::Fixture& pg;
    std::shared_ptr<dp::PostgresDirectorStore> director_store;
    std::shared_ptr<tp::PostgresTimelineStore> timeline_store;
    std::shared_ptr<mem::ScopedMemoryStore> memory_store;
    std::shared_ptr<cell_svc::CellService> service;
    cell::TenantId tenant;
    w::WorldId world;
    d::DirectorScope scope;
    PrincipalId owner;
};

} // namespace

TEST_CASE("Director memory reconcile worker validates bounded options", "[director]") {
    app::DirectorMemoryReconcileWorkerOptions options;
    options.tenant = cell::TenantId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    options.actor = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAW").value();
    options.batch_limit = app::default_director_memory_reconcile_batch;
    options.interval = std::chrono::milliseconds{1000};
    CHECK(app::validate_director_memory_reconcile_worker_options(options).has_value());

    auto bad = options;
    bad.tenant = cell::TenantId{};
    CHECK_FALSE(app::validate_director_memory_reconcile_worker_options(bad).has_value());
    bad = options;
    bad.actor = PrincipalId{};
    CHECK_FALSE(app::validate_director_memory_reconcile_worker_options(bad).has_value());
    bad = options;
    bad.batch_limit = 0;
    CHECK_FALSE(app::validate_director_memory_reconcile_worker_options(bad).has_value());
    bad = options;
    bad.batch_limit = d::max_director_memory_translation_batch + 1;
    CHECK_FALSE(app::validate_director_memory_reconcile_worker_options(bad).has_value());
    bad = options;
    bad.interval = std::chrono::milliseconds{0};
    CHECK_FALSE(app::validate_director_memory_reconcile_worker_options(bad).has_value());
    bad = options;
    bad.interval = std::chrono::milliseconds{3600001};
    CHECK_FALSE(app::validate_director_memory_reconcile_worker_options(bad).has_value());

    app::DirectorMemoryReconcileWorker unconfigured{nullptr, options};
    auto started = unconfigured.start();
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().code == "director.memory_worker_unavailable");
    CHECK_FALSE(unconfigured.running());
    const auto tick = unconfigured.run_once();
    CHECK(tick.failed);
    CHECK(tick.error_code == "director.unavailable");
}

TEST_CASE("Director memory reconcile worker diagnoses degraded ticks and classifies alerts",
          "[director]") {
    app::DirectorMemoryReconcileTickResult nominal;
    nominal.items = 2;
    nominal.applied = 1;
    CHECK(app::director_memory_reconcile_alert_code(nominal) == nullptr);

    auto blocked = nominal;
    blocked.blocked = 1;
    CHECK(std::string_view{app::director_memory_reconcile_alert_code(blocked)} ==
          "director.memory_reconcile_blocked");
    auto unknown = nominal;
    unknown.unknown = 1;
    CHECK(std::string_view{app::director_memory_reconcile_alert_code(unknown)} ==
          "director.memory_reconcile_unknown");
    auto failed = nominal;
    failed.failed = true;
    CHECK(std::string_view{app::director_memory_reconcile_alert_code(failed)} ==
          "director.memory_reconcile_failed");

    app::DirectorMemoryReconcileWorkerOptions options;
    options.tenant = cell::TenantId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    options.actor = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAW").value();
    app::DirectorMemoryReconcileWorker unconfigured{nullptr, options};
    CHECK(unconfigured.diagnostics().ticks == 0);
    CHECK_FALSE(unconfigured.diagnostics().degraded());

    const auto tick = unconfigured.run_once();
    CHECK(tick.failed);
    const auto diagnostics = unconfigured.diagnostics();
    CHECK(diagnostics.ticks == 1);
    CHECK(diagnostics.failed == 1);
    CHECK(diagnostics.degraded());
    CHECK(diagnostics.last.error_code == "director.unavailable");

    std::size_t observed = 0;
    std::chrono::microseconds observed_duration{-1};
    auto observed_options = options;
    observed_options.on_tick = [&](std::chrono::microseconds elapsed) {
        ++observed;
        observed_duration = elapsed;
    };
    app::DirectorMemoryReconcileWorker observed_worker{nullptr,
                                                        std::move(observed_options)};
    CHECK(observed_worker.run_once().failed);
    CHECK(observed == 1);
    CHECK(observed_duration.count() >= 0);
    CHECK(observed_worker.diagnostics().ticks == 1);

    std::size_t throwing_calls = 0;
    auto throwing_options = options;
    throwing_options.on_tick = [&](std::chrono::microseconds) {
        ++throwing_calls;
        throw std::runtime_error("observer failed");
    };
    app::DirectorMemoryReconcileWorker throwing_worker{nullptr,
                                                        std::move(throwing_options)};
    CHECK(throwing_worker.run_once().failed);
    CHECK(throwing_calls == 1);
    CHECK(throwing_worker.diagnostics().ticks == 1);
}

TEST_CASE("Director memory reconcile worker applies injection translations idempotently",
          "[integration][cell_pg][director]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture_ptr = cell_pg::Fixture::open();
    REQUIRE(fixture_ptr != nullptr);
    MemoryReconcileFixture fixture{*fixture_ptr};

    const auto session = fixture.seed_session();
    const std::string text = "A quiet lighthouse beam crosses the harbor at dusk.";
    const auto injection = fixture.inject(fixture.service, session, text, fixture.owner);
    const auto translation_id =
        d::director_memory_translation_id_for(injection.injection.injection_id);
    const auto memory_id = d::director_memory_id_for(translation_id);

    auto pending = fixture.translations(session, d::DirectorMemoryTranslationStatus::pending);
    REQUIRE(pending.translations.size() == 1);
    CHECK(pending.translations[0].translation_id == translation_id);
    CHECK(pending.translations[0].injection_seq == 1);

    app::DirectorMemoryReconcileWorkerOptions options;
    options.tenant = fixture.tenant;
    options.actor = fixture.owner;
    options.batch_limit = 8;
    options.interval = std::chrono::milliseconds{20};
    app::DirectorMemoryReconcileWorker worker{fixture.service, options};

    const auto first = worker.run_once();
    CHECK_FALSE(first.failed);
    CHECK(first.error_code.empty());
    CHECK(first.items == 1);
    CHECK(first.applied == 1);
    CHECK(first.blocked == 0);
    CHECK(first.unknown == 0);
    CHECK_FALSE(first.truncated);
    auto applied = fixture.translations(session, d::DirectorMemoryTranslationStatus::applied);
    REQUIRE(applied.translations.size() == 1);
    CHECK(applied.translations[0].candidate_revision.has_value());
    CHECK(*applied.translations[0].candidate_revision == 1);
    auto memory = fixture.service->get_memory(
        cell_svc::GetMemoryRequest{fixture.memory_scope(session, fixture.owner), memory_id});
    REQUIRE(memory.has_value());
    CHECK(memory->candidate_revision == 1);
    CHECK(memory->overlay.revision == 0);
    CHECK(memory->revision.kind == mem::MemoryKind::episode);
    CHECK(memory->revision.content == text);
    CHECK(memory->revision.source_seq == 1);
    CHECK(memory->revision.inducer_version == d::director_memory_inducer_version);

    // A second tick has no pending work and never rewrites the applied memory.
    const auto second = worker.run_once();
    CHECK_FALSE(second.failed);
    CHECK(second.items == 0);
    CHECK(second.applied == 0);
    CHECK(second.blocked == 0);
    CHECK(second.unknown == 0);
    auto reread = fixture.service->get_memory(
        cell_svc::GetMemoryRequest{fixture.memory_scope(session, fixture.owner), memory_id});
    REQUIRE(reread.has_value());
    CHECK(reread->candidate_revision == 1);
    CHECK(reread->overlay.revision == 0);
    const auto diagnostics = worker.diagnostics();
    CHECK(diagnostics.ticks == 2);
    CHECK(diagnostics.applied == 1);
    CHECK_FALSE(diagnostics.degraded());

    // An actor without perm_director sees an empty batch and cannot materialize memories.
    const auto denied_session = fixture.seed_session();
    const auto denied_injection =
        fixture.inject(fixture.service, denied_session, "A bell sounds beyond the fog.",
                       fixture.owner);
    const auto denied_translation =
        d::director_memory_translation_id_for(denied_injection.injection.injection_id);
    const auto denied_memory = d::director_memory_id_for(denied_translation);
    const PrincipalId outsider = fixture.pg.next_id<PrincipalId>();
    auto denied_options = options;
    denied_options.actor = outsider;
    app::DirectorMemoryReconcileWorker denied_worker{fixture.service, denied_options};
    const auto denied_tick = denied_worker.run_once();
    CHECK_FALSE(denied_tick.failed);
    CHECK(denied_tick.items == 0);
    CHECK(denied_tick.applied == 0);
    auto still_pending =
        fixture.translations(denied_session, d::DirectorMemoryTranslationStatus::pending);
    REQUIRE(still_pending.translations.size() == 1);
    CHECK(still_pending.translations[0].translation_id == denied_translation);
    CHECK_FALSE(fixture.service
                    ->get_memory(cell_svc::GetMemoryRequest{
                        fixture.memory_scope(denied_session, fixture.owner), denied_memory})
                    .has_value());
    // The authorized owner reconciles the still-pending translation afterwards, so the
    // truncation check below starts from a clear pending ledger.
    const auto denied_applied = worker.run_once();
    CHECK_FALSE(denied_applied.failed);
    CHECK(denied_applied.applied == 1);

    // Batch limit one reconciles two pending translations across two bounded ticks.
    const auto trunc_session = fixture.seed_session();
    for (const char* line :
         {"Lanterns are lit along the pier.", "Fog rolls over the old bell tower."}) {
        (void)fixture.inject(fixture.service, trunc_session, line, fixture.owner);
    }
    auto trunc_options = options;
    trunc_options.batch_limit = 1;
    app::DirectorMemoryReconcileWorker trunc_worker{fixture.service, trunc_options};
    const auto first_page = trunc_worker.run_once();
    CHECK_FALSE(first_page.failed);
    CHECK(first_page.items == 1);
    CHECK(first_page.applied == 1);
    CHECK(first_page.truncated);
    const auto second_page = trunc_worker.run_once();
    CHECK_FALSE(second_page.failed);
    CHECK(second_page.items == 1);
    CHECK(second_page.applied == 1);
    CHECK_FALSE(second_page.truncated);
    CHECK(trunc_worker.diagnostics().truncated_ticks == 1);
    CHECK(fixture.translations(trunc_session).translations.size() == 2);
}

TEST_CASE("Director memory reconcile worker handles blocked retries and ambiguous commits",
          "[integration][cell_pg][director]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture_ptr = cell_pg::Fixture::open();
    REQUIRE(fixture_ptr != nullptr);
    MemoryReconcileFixture fixture{*fixture_ptr};
    auto scripted_memory = std::make_shared<ScriptedMemoryStore>(fixture.memory_store);
    auto scripted_service = fixture.open_service(scripted_memory);

    app::DirectorMemoryReconcileWorkerOptions options;
    options.tenant = fixture.tenant;
    options.actor = fixture.owner;
    options.batch_limit = 8;
    options.interval = std::chrono::milliseconds{20};

    // Deterministic rejection marks the translation blocked without failing the tick.
    const auto blocked_session = fixture.seed_session();
    const auto blocked_injection =
        fixture.inject(scripted_service, blocked_session,
                       "Rain taps against the observatory dome.", fixture.owner);
    const auto blocked_translation =
        d::director_memory_translation_id_for(blocked_injection.injection.injection_id);
    const auto blocked_memory = d::director_memory_id_for(blocked_translation);
    scripted_memory->mode(MemoryFaultMode::reject_invalid_content_once);
    app::DirectorMemoryReconcileWorker worker{scripted_service, options};
    const auto blocked_tick = worker.run_once();
    CHECK_FALSE(blocked_tick.failed);
    CHECK(blocked_tick.items == 1);
    CHECK(blocked_tick.applied == 0);
    CHECK(blocked_tick.blocked == 1);
    CHECK(blocked_tick.unknown == 0);
    auto blocked_rows =
        fixture.translations(blocked_session, d::DirectorMemoryTranslationStatus::blocked);
    REQUIRE(blocked_rows.translations.size() == 1);
    CHECK(blocked_rows.translations[0].error_code == "memory.invalid_content");

    // Default retry_blocked=false leaves the blocked row untouched even after recovery.
    const auto skipped = worker.run_once();
    CHECK_FALSE(skipped.failed);
    CHECK(skipped.items == 0);
    CHECK(skipped.blocked == 0);
    auto still_blocked =
        fixture.translations(blocked_session, d::DirectorMemoryTranslationStatus::blocked);
    REQUIRE(still_blocked.translations.size() == 1);

    // With retry_blocked=true the row is reset and applied through the same command.
    auto retry_options = options;
    retry_options.retry_blocked = true;
    app::DirectorMemoryReconcileWorker retry_worker{scripted_service, retry_options};
    const auto retried = retry_worker.run_once();
    CHECK_FALSE(retried.failed);
    CHECK(retried.items == 1);
    CHECK(retried.applied == 1);
    CHECK(retried.blocked == 0);
    auto recovered = fixture.translations(blocked_session,
                                          d::DirectorMemoryTranslationStatus::applied);
    REQUIRE(recovered.translations.size() == 1);
    auto recovered_memory = scripted_service->get_memory(cell_svc::GetMemoryRequest{
        fixture.memory_scope(blocked_session, fixture.owner), blocked_memory});
    REQUIRE(recovered_memory.has_value());
    CHECK(recovered_memory->candidate_revision == 1);

    // An ambiguous memory COMMIT stays pending and converges on the same deterministic
    // memory command at the next tick without creating a second memory revision.
    const auto unknown_session = fixture.seed_session();
    const auto unknown_injection =
        fixture.inject(scripted_service, unknown_session,
                       "The keeper climbs the tower before dawn.", fixture.owner);
    const auto unknown_translation =
        d::director_memory_translation_id_for(unknown_injection.injection.injection_id);
    const auto unknown_memory = d::director_memory_id_for(unknown_translation);
    scripted_memory->mode(MemoryFaultMode::commit_unknown_once);
    const auto unknown_tick = retry_worker.run_once();
    CHECK_FALSE(unknown_tick.failed);
    CHECK(unknown_tick.items == 1);
    CHECK(unknown_tick.applied == 0);
    CHECK(unknown_tick.blocked == 0);
    CHECK(unknown_tick.unknown == 1);
    auto pending_after_unknown =
        fixture.translations(unknown_session, d::DirectorMemoryTranslationStatus::pending);
    REQUIRE(pending_after_unknown.translations.size() == 1);
    CHECK(pending_after_unknown.translations[0].translation_id == unknown_translation);
    CHECK_FALSE(scripted_service
                    ->get_memory(cell_svc::GetMemoryRequest{
                        fixture.memory_scope(unknown_session, fixture.owner), unknown_memory})
                    .has_value());
    const auto converged = retry_worker.run_once();
    CHECK_FALSE(converged.failed);
    CHECK(converged.items == 1);
    CHECK(converged.applied == 1);
    CHECK(converged.unknown == 0);
    auto converged_rows = fixture.translations(unknown_session,
                                               d::DirectorMemoryTranslationStatus::applied);
    REQUIRE(converged_rows.translations.size() == 1);
    auto converged_memory = scripted_service->get_memory(cell_svc::GetMemoryRequest{
        fixture.memory_scope(unknown_session, fixture.owner), unknown_memory});
    REQUIRE(converged_memory.has_value());
    CHECK(converged_memory->candidate_revision == 1);
    const auto diagnostics = retry_worker.diagnostics();
    CHECK(diagnostics.ticks == 3);
    CHECK(diagnostics.unknown == 1);
    CHECK(diagnostics.applied == 2);
    CHECK_FALSE(diagnostics.degraded());
}

TEST_CASE("Director memory reconcile worker reconciles pending translations on a background thread",
          "[integration][cell_pg][director]") {
    if (!world_pg::prepare_world_database()) SKIP("OLY_PG_DSN not set");
    auto fixture_ptr = cell_pg::Fixture::open();
    REQUIRE(fixture_ptr != nullptr);
    MemoryReconcileFixture fixture{*fixture_ptr};

    app::DirectorMemoryReconcileWorkerOptions options;
    options.tenant = fixture.tenant;
    options.actor = fixture.owner;
    options.batch_limit = 4;
    options.interval = std::chrono::milliseconds{20};
    app::DirectorMemoryReconcileWorker worker{fixture.service, options};
    REQUIRE(worker.start().has_value());
    CHECK(worker.running());
    auto second_start = worker.start();
    REQUIRE_FALSE(second_start.has_value());
    CHECK(second_start.error().code == "director.memory_worker_started");

    // Inject while the worker is already looping; the next interval must reconcile it.
    const auto session = fixture.seed_session();
    const auto injection =
        fixture.inject(fixture.service, session, "A gull cries over the empty quay.",
                       fixture.owner);
    const auto translation_id =
        d::director_memory_translation_id_for(injection.injection.injection_id);
    const auto memory_id = d::director_memory_id_for(translation_id);
    bool converged = false;
    for (int attempt = 0; attempt < 200 && !converged; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        cell_svc::DirectorMemoryTranslationsQuery query;
        query.scope = fixture.scope;
        query.session = session;
        query.status = d::DirectorMemoryTranslationStatus::applied;
        query.limit = d::default_director_memory_translation_page;
        query.reader = fixture.owner;
        auto page = fixture.service->list_director_memory_translations(query);
        converged = page.has_value() && page->translations.size() == 1;
    }
    worker.stop();
    CHECK_FALSE(worker.running());
    CHECK(converged);
    auto memory = fixture.service->get_memory(cell_svc::GetMemoryRequest{
        fixture.memory_scope(session, fixture.owner), memory_id});
    REQUIRE(memory.has_value());
    CHECK(memory->revision.content == "A gull cries over the empty quay.");
    CHECK(worker.diagnostics().applied >= 1);
    CHECK_FALSE(worker.diagnostics().degraded());
}
