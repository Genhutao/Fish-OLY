// Conservative host checkpoint only; no dispatch, install, recovery or revalidation authority.
#pragma once

#include "oly/cell_svc/task_handoff_codec.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace oly::cell_svc {

enum class TaskHandoffEntryStatus {
    installed_confirmed,
    original_evidence_retained,
    unresolved,
    error,
    root_prevented
};

struct TaskHandoffReconcileOptions {
    ContentId expected_namespace;
    cell::PartitionId expected_partition;
    cell::OwnerEpoch current_epoch;
    std::size_t cursor{}; // Index into the same immutable snapshot's known_results.
    std::uint32_t max_entries{1}; // 1..64, including malformed entries and failures.
    bool exact_root_required{false}; // Only for pending entries without a successor binding.
};

struct TaskHandoffEntryReport {
    std::size_t index{};
    TaskHandoffEntryStatus status{TaskHandoffEntryStatus::unresolved};
    // Store-returned receipt/evidence only, present on installed_confirmed.
    std::optional<cell::TaskResultInstallation> installation;
    Error error; // Stable local code; adapter messages/exceptions are never exposed.
    std::optional<cell::InstallCandidateRef> prevented_root; // Only on root_prevented.
};

struct TaskHandoffReconcileReport {
    std::vector<TaskHandoffEntryReport> entries;
    std::size_t next_cursor{}; // Advances over failures too; caller chooses when to retry.
    bool end_of_known_results{}; // End of this sweep, never proof of consumption.
    std::size_t unresolved_claims{}; // Refs remain unchanged in the caller's snapshot.
    bool collection_error_present{};
    static constexpr bool is_acknowledgment = false;
    static constexpr bool permits_retirement = false;
};

// Blocking storage lane ONLY. Validate configuration/header before any storage call;
// validate each selected record before its call. At most max_entries storage calls,
// and at most one current-epoch TaskResultRecord copy is live at a time. The const
// snapshot must remain stable throughout this call and cursor continuation.
//
// Pending: confirm the EXACT saved identity/digest first, with original canonical
// evidence and CURRENT reader epoch. Unresolved/error never rewrites, regenerates,
// retains in place of, or clears pending evidence. No pending: retain the canonical
// ORIGINAL OLYR under current write authority, regardless of journal_confirmed.
// Confirmed retention proves evidence durability only, never business installation.
// With exact_root_required, unbound pending entries require root_reader. Resolve
// the full result key + saved batch once, with no fallback. A prevented root proves
// only prevention of that candidate, even if a successor shares its command identity.
// Successor binding: require the independent read-only successor_reader; absent port
// is a stable per-entry unsupported error with no storage call. Pass the exact original
// and both saved refs under CURRENT authority; never use the general reader or retain
// as fallback. Confirmed successor receipt must also match pending state/code/result.
// This read never writes successor confirmation timestamps.
//
// All original fields, epochs, flags, refs, pending batches and collection errors
// remain caller owned, unchanged even on exceptions/unknown outcomes. Result errors
// reject configuration/header; per-entry errors allow progress past bad records.
// No executor, TaskStore, revalidator, runner adoption, runtime write-ahead protocol,
// unknown-claim recovery, spool acknowledgment or whole-file retirement is provided.
// Even an empty/all-confirmed report is NOT an ack. Unresolved refs or ANY nonempty
// collection_error additionally block any future independent retirement policy.
Result<TaskHandoffReconcileReport> reconcile_task_handoff(
    const TaskHandoffSnapshot& snapshot, const TaskHandoffReconcileOptions& options,
    cell::TaskResultJournal& journal, cell::TaskResultInstallationReader& installation_reader,
    cell::TaskInstallSuccessorInstallationReader* successor_reader = nullptr,
    cell::TaskInstallCandidateResolutionReader* root_reader = nullptr);

} // namespace oly::cell_svc
