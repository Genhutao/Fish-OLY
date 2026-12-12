// OLY · cell_svc: read-only business revalidation for recovered pure-text task results.
//
// A recovered TaskKnownResult carries the ORIGINAL claim/intent/completion and therefore
// the original CommitGuard/epoch. It must never be installed directly. This revalidator
// decodes the admitted text-task envelope, verifies that the completion identity/digest
// bind exactly to that origin, validates the encoded text result against the task's
// provider/model/output budget, reads CURRENT authority, and builds a fresh installable
// CommitBatch bound to the runner's current partition/epoch. It performs no model call,
// no external effect, no signature minting and no journal mutation.
#pragma once

#include "oly/cell_svc/task_runner.hpp"

#include <cstdint>
#include <functional>
#include <optional>

namespace oly::cell {
class PostgresCellStore;
}

namespace oly::cell_svc {

// Stable outcome codes (the caller keeps the journal evidence on any error):
//   cell.text_task_evidence_invalid     envelope frame or reconstructed batch is untrusted
//   cell.text_task_scope_mismatch       claim/intent/completion/envelope disagree
//   cell.text_task_result_invalid       completion result frame cannot be decoded
//   cell.text_task_output_too_large     result output exceeds envelope.max_output_bytes
//   cell.text_task_provider_mismatch    result provider/model differs from the envelope
//   cell.text_task_retention_invalid    retention overflows or exceeds max_retain_ms
//   cell.text_task_revalidation_denied  current lifecycle/ACL denies installation
//   cell.stale_owner                    configured owner/partition is no longer current
// All other authority read/fencing failures are propagated unchanged.
class TextTaskRevalidator final : public TaskResultRevalidator {
public:
    // store is a blocking read-only dependency and must outlive this revalidator.
    // partition/owner_epoch are the runner's CURRENT write authority. max_retain_ms is an
    // optional upper bound on the envelope's executor retention horizon. clock defaults to
    // the production wall clock; tests inject a deterministic function.
    TextTaskRevalidator(cell::PostgresCellStore& store, cell::PartitionId partition,
                        cell::OwnerEpoch owner_epoch,
                        std::optional<std::int64_t> max_retain_ms = std::nullopt,
                        std::function<cell::UnixMillis()> clock = {});

    // Read CURRENT authority and business state. Returns a fresh batch on success;
    // unexpected(...) keeps the recovered evidence outstanding and installable by nobody.
    Result<std::optional<cell::CommitBatch>> revalidate(const TaskKnownResult& known) override;

private:
    cell::PostgresCellStore& store_;
    cell::PartitionId partition_;
    cell::OwnerEpoch owner_epoch_;
    std::optional<std::int64_t> max_retain_ms_;
    std::function<cell::UnixMillis()> clock_;
};

} // namespace oly::cell_svc
