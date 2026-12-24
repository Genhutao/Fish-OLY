// OLY · director: persistence port for the persistent director control plane.
//
// Implementations own the mutable per-session director head, immutable injections,
// immutable recalls and idempotent command receipts. Callers pass already-signed
// command identities and canonical request digests; an adapter re-checks the digest,
// world permissions and session/seal state inside its transaction and never turns an
// ambiguous COMMIT into a definite negative answer.
#pragma once

#include "oly/director/autonomy.hpp"
#include "oly/director/director.hpp"

#include <memory>

namespace oly::director {

class DirectorStore {
public:
    virtual ~DirectorStore() = default;

    virtual Result<DirectorStateResult> pause(const PauseDirectorRequest& request) = 0;
    virtual Result<DirectorStateResult> resume(const ResumeDirectorRequest& request) = 0;
    virtual Result<DirectorStateResult> step(const StepDirectorRequest& request) = 0;
    virtual Result<DirectorStateResult> set_rate(const SetDirectorRateRequest& request) = 0;
    virtual Result<DirectorInjectionResult> inject(const InjectDirectorRequest& request) = 0;
    virtual Result<DirectorRecallResult> recall(const RecallDirectorRequest& request) = 0;

    // Bounded read faces. Every read checks the reader's world read permission inside
    // the same transaction that produced the rows and never materializes a state row.
    virtual Result<DirectorState> get_state(const GetDirectorStateRequest& request) = 0;
    virtual Result<DirectorInjectionPage> list_injections(
        const ListDirectorInjectionsRequest& request) = 0;
    virtual Result<DirectorRecallPage> list_recalls(
        const ListDirectorRecallsRequest& request) = 0;

    // ── Runtime turn ledger ────────────────────────────────────────────────────
    // `tick` observes the current director state and appends one immutable turn intent:
    // it reads the state's mode/rate/counters, decides the bounded autonomous grant and
    // watermarks, inserts the turn row and its idempotent receipt in one transaction. The
    // timeline committed_seq and facts are never touched. Watermarks are visible evidence,
    // not consumption claims — the executor owns real consumption out of band.
    virtual Result<DirectorTurnResult> tick(const TickDirectorRequest& request) = 0;
    virtual Result<DirectorTurn> get_turn(const GetDirectorTurnRequest& request) = 0;
    virtual Result<DirectorTurnPage> list_turns(
        const ListDirectorTurnsRequest& request) = 0;

    // ── Consumption cursor (F5+++) ─────────────────────────────────────────────
    // `ack_cursor` moves the per-session consumption watermarks strictly forward inside
    // one transaction: world lock/lifecycle + perm_director, receipt replay, session
    // FOR UPDATE, cursor row FOR UPDATE, then the cursor write and its receipt. The
    // timeline committed_seq and both ledgers are never touched. An uninitialized
    // cursor starts from the canonical default (0, 0) and is not materialized before the
    // first accepted ack. `get_cursor` returns that default without inserting a row.
    // `list_pending` is one bounded snapshot: turns and unrecalled injections strictly
    // after the cursor, ascending. `recall_injection` binds a recall to one existing
    // injection so a pending read stops returning it immediately.
    virtual Result<AckDirectorResult> ack_cursor(const AckDirectorRequest& request) = 0;
    virtual Result<DirectorCursor> get_cursor(const GetDirectorCursorRequest& request) = 0;
    virtual Result<DirectorPending> list_pending(const ListDirectorPendingRequest& request) = 0;
    virtual Result<DirectorInjectionRecallResult> recall_injection(
        const RecallDirectorInjectionRequest& request) = 0;

    // ── Injection -> memory translation (F5++++) ──────────────────────────────
    // Every committed injection appends one pending translation inside the inject
    // transaction. `prepare_memory_translations` selects the earliest eligible pending
    // rows for one tenant (optionally resetting blocked rows for retry), locking them
    // for the reconciliation pass; `complete_memory_translation` records the applied
    // candidate revision or a bounded machine error code with terminal-state handling;
    // `list_memory_translations` is the bounded per-session read face. None of these
    // mutate injections, timeline heads or facts.
    virtual Result<DirectorMemoryTranslationPage> list_memory_translations(
        const ListDirectorMemoryTranslationsRequest& request) = 0;
    virtual Result<DirectorMemoryTranslationBatch> prepare_memory_translations(
        const PrepareDirectorMemoryTranslationsRequest& request) = 0;
    virtual Result<DirectorMemoryTranslationCompletion> complete_memory_translation(
        const CompleteDirectorMemoryTranslationRequest& request) = 0;

    // ── World-level batch control (F5+++++) ──────────────────────────────────
    // One signed batch command applies one action to an explicit bounded session set
    // of one world in a single transaction; each target mutates its existing head and
    // gets an immutable per-session outcome snapshot in the batch receipt. Replays
    // return the original snapshots without re-applying. Reads require perm_read_world.
    virtual Result<DirectorBatchResult> batch(const BatchDirectorRequest& request) = 0;
    virtual Result<DirectorBatchView> get_batch(const GetDirectorBatchRequest& request) = 0;
    virtual Result<DirectorBatchPage> list_batches(
        const ListDirectorBatchesRequest& request) = 0;

    // ── Autonomy executor run checkpoint (F5++++++) ──────────────────────────
    // One mutable head per (tenant, world, session). `get_autonomy_run` returns the
    // canonical default (revision 0, idle) without materializing a row and requires
    // perm_read_world. `save_autonomy_run` is an optimistic CAS over revision: 0 inserts
    // revision 1 and conflicts if a row already exists; N > 0 updates only when the
    // stored revision equals N and advances it to N + 1. It requires perm_director, an
    // active world, an existing unsealed session and records database time. A losing CAS
    // returns director.autonomy_conflict without changing the stored head.
    virtual Result<DirectorAutonomyRun> get_autonomy_run(
        const GetAutonomyRunRequest& request) = 0;
    virtual Result<DirectorAutonomyRun> save_autonomy_run(
        const SaveAutonomyRunRequest& request) = 0;
};

} // namespace oly::director
