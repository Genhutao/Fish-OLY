// OLY · cell_svc internal scoped-memory operation helpers.
#pragma once

#include "oly/cell_svc/cell_service.hpp"
#include "oly/cell_svc/memory_service.hpp"

namespace oly::cell_svc::detail {

MemoryPutOutcome execute_put_memory(const CellServiceOptions& options,
                                    const PutMemoryRevisionRequest& request);
MemoryReviewOutcome execute_review_memory(const CellServiceOptions& options,
                                          const ReviewMemoryRequest& request);
Result<memory::MemoryRecordView> read_memory(const CellServiceOptions& options,
                                             const GetMemoryRequest& request);
Result<memory::MemoryRecallResult> recall_memory(
    const CellServiceOptions& options, const memory::MemoryRecallRequest& request);
Result<memory::MemoryExplainResult> explain_memory(
    const CellServiceOptions& options, const memory::MemoryRecallRequest& request);

} // namespace oly::cell_svc::detail
