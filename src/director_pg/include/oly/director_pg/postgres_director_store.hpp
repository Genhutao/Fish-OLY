// OLY · director_pg: PostgreSQL authority adapter for the persistent director control
// plane over F5 timeline sessions.
//
// The adapter owns the mutable per-session director head, immutable injections/recalls,
// the runtime turn ledger, the consumption cursor with its receipts and the idempotent
// command receipts. Every operation leases one slot from a fixed-size
// libpq pool, runs one short transaction with an absolute per-query deadline, re-checks
// the world lifecycle/permission and session seal state under row locks, and never
// reports an ambiguous COMMIT as a definite failure. A COMMIT with no definite reply is
// surfaced as director.commit_unknown for the service layer to map to UnknownCommit.
// No libpq type (PGconn/PGresult) is exposed through this public header.
#pragma once

#include "oly/director/director_store.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace oly::director_pg {

struct PostgresDirectorStoreOptions {
    // libpq conninfo or URI. Never logged or echoed.
    std::string connection_string;
    int connect_timeout_seconds{10};
    int statement_timeout_ms{30000};
    int lock_timeout_ms{5000};
    // Positive per-query budget (absolute, from the start of the operation). COMMIT sent
    // but unreplied remains unknown.
    int client_query_timeout_ms{30000};
    // Fixed slot bound (1..16). Each operation exclusively leases one connection.
    int pool_size{4};
    int pool_acquire_timeout_ms{5000};
};

class PostgresDirectorStore final : public oly::director::DirectorStore {
public:
    static Result<std::unique_ptr<PostgresDirectorStore>> open(
        PostgresDirectorStoreOptions options);

    ~PostgresDirectorStore() override;
    PostgresDirectorStore(const PostgresDirectorStore&) = delete;
    PostgresDirectorStore& operator=(const PostgresDirectorStore&) = delete;

    Result<director::DirectorStateResult> pause(
        const director::PauseDirectorRequest& request) override;
    Result<director::DirectorStateResult> resume(
        const director::ResumeDirectorRequest& request) override;
    Result<director::DirectorStateResult> step(
        const director::StepDirectorRequest& request) override;
    Result<director::DirectorStateResult> set_rate(
        const director::SetDirectorRateRequest& request) override;
    Result<director::DirectorInjectionResult> inject(
        const director::InjectDirectorRequest& request) override;
    Result<director::DirectorRecallResult> recall(
        const director::RecallDirectorRequest& request) override;

    Result<director::DirectorState> get_state(
        const director::GetDirectorStateRequest& request) override;
    Result<director::DirectorInjectionPage> list_injections(
        const director::ListDirectorInjectionsRequest& request) override;
    Result<director::DirectorRecallPage> list_recalls(
        const director::ListDirectorRecallsRequest& request) override;

    // ── Runtime turn ledger (F5++) ───────────────────────────────────────────
    Result<director::DirectorTurnResult> tick(
        const director::TickDirectorRequest& request) override;
    Result<director::DirectorTurn> get_turn(
        const director::GetDirectorTurnRequest& request) override;
    Result<director::DirectorTurnPage> list_turns(
        const director::ListDirectorTurnsRequest& request) override;

    // ── Consumption cursor (F5+++) ───────────────────────────────────────────
    Result<director::AckDirectorResult> ack_cursor(
        const director::AckDirectorRequest& request) override;
    Result<director::DirectorCursor> get_cursor(
        const director::GetDirectorCursorRequest& request) override;
    Result<director::DirectorPending> list_pending(
        const director::ListDirectorPendingRequest& request) override;
    Result<director::DirectorInjectionRecallResult> recall_injection(
        const director::RecallDirectorInjectionRequest& request) override;

    // ── Injection -> memory translation (F5++++) ─────────────────────────────
    Result<director::DirectorMemoryTranslationPage> list_memory_translations(
        const director::ListDirectorMemoryTranslationsRequest& request) override;
    Result<director::DirectorMemoryTranslationBatch> prepare_memory_translations(
        const director::PrepareDirectorMemoryTranslationsRequest& request) override;
    Result<director::DirectorMemoryTranslationCompletion> complete_memory_translation(
        const director::CompleteDirectorMemoryTranslationRequest& request) override;

    // ── World-level batch control (F5+++++) ──────────────────────────────────
    Result<director::DirectorBatchResult> batch(
        const director::BatchDirectorRequest& request) override;
    Result<director::DirectorBatchView> get_batch(
        const director::GetDirectorBatchRequest& request) override;
    Result<director::DirectorBatchPage> list_batches(
        const director::ListDirectorBatchesRequest& request) override;

    // ── Autonomy executor run checkpoint (F5++++++) ──────────────────────────
    Result<director::DirectorAutonomyRun> get_autonomy_run(
        const director::GetAutonomyRunRequest& request) override;
    Result<director::DirectorAutonomyRun> save_autonomy_run(
        const director::SaveAutonomyRunRequest& request) override;

private:
    struct Impl;
    explicit PostgresDirectorStore(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace oly::director_pg
