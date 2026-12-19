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

Result<director::DirectorState> read_director_state(const CellServiceOptions& options,
                                                    const DirectorStateQuery& query);
Result<director::DirectorInjectionPage> list_director_injections(
    const CellServiceOptions& options, const DirectorListInjectionsQuery& query);
Result<director::DirectorRecallPage> list_director_recalls(
    const CellServiceOptions& options, const DirectorListRecallsQuery& query);

} // namespace oly::cell_svc::detail
