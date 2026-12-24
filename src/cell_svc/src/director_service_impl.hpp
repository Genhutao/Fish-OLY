// OLY · cell_svc internal director control-plane operation helpers.
#pragma once

#include "oly/cell_svc/cell_service.hpp"
#include "oly/cell_svc/director_service.hpp"

namespace oly::cell_svc::detail {

DirectorStateOutcome execute_pause_director(const CellServiceOptions& options,
                                            const PauseDirectorCommand& command);
DirectorStateOutcome execute_resume_director(const CellServiceOptions& options,
                                             const ResumeDirectorCommand& command);
DirectorStateOutcome execute_step_director(const CellServiceOptions& options,
                                           const StepDirectorCommand& command);
DirectorStateOutcome execute_set_director_rate(const CellServiceOptions& options,
                                               const SetDirectorRateCommand& command);
DirectorInjectionOutcome execute_inject_director(
    const CellServiceOptions& options, const InjectDirectorCommand& command);
DirectorRecallOutcome execute_recall_director(const CellServiceOptions& options,
                                              const RecallDirectorCommand& command);
DirectorTurnOutcome execute_tick_director(const CellServiceOptions& options,
                                          const TickDirectorCommand& command);
DirectorAckOutcome execute_ack_director(const CellServiceOptions& options,
                                        const AckDirectorCommand& command);
DirectorInjectionRecallOutcome execute_recall_director_injection(
    const CellServiceOptions& options, const RecallDirectorInjectionCommand& command);

Result<director::DirectorState> read_director_state(const CellServiceOptions& options,
                                                    const DirectorStateQuery& query);
Result<director::DirectorInjectionPage> list_director_injections(
    const CellServiceOptions& options, const DirectorListInjectionsQuery& query);
Result<director::DirectorRecallPage> list_director_recalls(
    const CellServiceOptions& options, const DirectorListRecallsQuery& query);
Result<director::DirectorTurn> read_director_turn(const CellServiceOptions& options,
                                                  const DirectorGetTurnQuery& query);
Result<director::DirectorTurnPage> list_director_turns(
    const CellServiceOptions& options, const DirectorListTurnsQuery& query);
Result<director::DirectorCursor> read_director_cursor(const CellServiceOptions& options,
                                                      const DirectorCursorQuery& query);
Result<director::DirectorPending> list_director_pending(
    const CellServiceOptions& options, const DirectorPendingQuery& query);

Result<DirectorMemoryApplyResult> apply_director_memory_translations(
    const CellServiceOptions& options,
    const ApplyDirectorMemoryTranslationsCommand& command);
Result<director::DirectorMemoryTranslationPage> list_director_memory_translations(
    const CellServiceOptions& options, const DirectorMemoryTranslationsQuery& query);
DirectorBatchOutcome execute_batch_director(const CellServiceOptions& options,
                                            const BatchDirectorCommand& command);
Result<director::DirectorBatchView> read_director_batch(
    const CellServiceOptions& options, const DirectorBatchQuery& query);
Result<director::DirectorBatchPage> list_director_batches(
    const CellServiceOptions& options, const DirectorListBatchesQuery& query);
Result<director::DirectorAutonomyRun> read_director_autonomy_run(
    const CellServiceOptions& options, const DirectorAutonomyRunQuery& query);
Result<director::DirectorAutonomyRun> save_director_autonomy_run(
    const CellServiceOptions& options, const SaveDirectorAutonomyRunCommand& command);
Result<director::DirectorAutonomyRun> retry_director_autonomy_run(
    const CellServiceOptions& options, const RetryDirectorAutonomyRunCommand& command);

} // namespace oly::cell_svc::detail
