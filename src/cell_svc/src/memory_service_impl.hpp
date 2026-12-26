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
Result<memory::MemoryListPage> list_memories(const CellServiceOptions& options,
                                             const memory::MemoryListRequest& request);
Result<memory::MemoryRecallResult> recall_memory(
    const CellServiceOptions& options, const memory::MemoryRecallRequest& request);
Result<memory::MemoryExplainResult> explain_memory(
    const CellServiceOptions& options, const memory::MemoryRecallRequest& request);
Result<memory::MemoryContextView> pin_memory_context(
    const CellServiceOptions& options, const memory::MemoryContextPinRequest& request);
Result<memory::MemoryContextView> get_memory_context(
    const CellServiceOptions& options, const memory::GetMemoryContextRequest& request);
MemoryRetentionOutcome execute_set_memory_retention(
    const CellServiceOptions& options, const SetMemoryRetentionRequest& request);
MemoryForgetOutcome execute_forget_memory(const CellServiceOptions& options,
                                          const ForgetMemoryRequest& request);
Result<memory::MemoryRetentionPolicyView> read_memory_retention(
    const CellServiceOptions& options, const memory::MemoryScope& scope);
Result<memory::MemoryForgetView> read_memory_forget(
    const CellServiceOptions& options, const memory::MemoryScope& scope,
    memory::MemoryId memory);

MemoryShareOutcome execute_issue_memory_share(const CellServiceOptions& options,
                                               const IssueMemoryShareRequest& request);
MemoryShareOutcome execute_revoke_memory_share(const CellServiceOptions& options,
                                               const RevokeMemoryShareRequest& request);
Result<memory::MemoryShareGrant> read_memory_share(
    const CellServiceOptions& options, const memory::MemoryShareGetRequest& request);
Result<memory::MemorySharePage> list_memory_shares(
    const CellServiceOptions& options, const memory::MemoryShareListRequest& request);

} // namespace oly::cell_svc::detail
