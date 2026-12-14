#include "oly/cell_svc/task_handoff_reconciler.hpp"

#include "oly/cell/commit_batch_codec.hpp"
#include "oly/cell_svc/task_result_codec.hpp"
#include "oly/core/hash.hpp"

#include <algorithm>
#include <new>
#include <stdexcept>
#include <utility>

namespace oly::cell_svc {
namespace {

bool valid_ref(const cell::TaskClaimRef& ref, cell::PartitionId partition) {
    return !ref.task.is_nil() && !ref.stream.tenant.is_nil() && !ref.stream.stream.is_nil() &&
           cell::partition_for(ref.stream) == partition && ref.epoch.value > 0 &&
           ref.generation.value > 0 && ref.attempt.value >= 0;
}

bool valid_scope(const TaskKnownResult& value, cell::PartitionId partition) {
    return valid_ref(value.intent.claim, partition) &&
           cell::partition_for(value.claim.task.stream) == partition &&
           cell::partition_for(value.completion.stream) == partition &&
           value.completion.result.guard.partition == partition &&
           (!value.journal_record || valid_ref(value.journal_record->claim, partition)) &&
           (!value.pending_install_confirmation ||
            (value.pending_install_confirmation->guard.partition == partition &&
             cell::partition_for(value.pending_install_confirmation->identity.key.resource) == partition));
}

void fail(TaskHandoffEntryReport& entry, const char* code,
          TaskHandoffEntryStatus status = TaskHandoffEntryStatus::error) {
    entry.status = status;
    entry.error = err(code);
}

// Share the codec's bounded sizing, business validation, full authenticated
// identity linkage and canonical journal/SHA-256 checks without encoding OLYC.
bool valid_record(const TaskKnownResult& value) {
    return validate_task_result_recovery_record(value).has_value();
}

cell::TaskResultRecord current_record(const TaskKnownResult& value, cell::OwnerEpoch epoch) {
    if (value.journal_record) {
        auto record = *value.journal_record;
        record.claim.epoch = epoch;
        return record;
    }
    // valid_record already checked the same original. No mutation or revalidation.
    auto encoded = encode_task_known_result(value);
    if (!encoded) throw std::runtime_error("record_encoding_failed");
    const auto digest = sha256(*encoded);
    auto claim = value.intent.claim;
    claim.epoch = epoch;
    return {claim, task_result_codec_version, std::move(*encoded), digest};
}

bool valid_root_terminal(const cell::Receipt& receipt, const cell::CommitBatch& pending) {
    // Terminal time is assigned by storage, independently of the batch's caller clock.
    if (receipt.reconciliation_pending || receipt.accepted_at.value < 0 || !receipt.terminal_at ||
        *receipt.terminal_at < receipt.accepted_at || !receipt.retain_until ||
        *receipt.retain_until < *receipt.terminal_at || *receipt.retain_until != pending.retain_until ||
        !receipt.result_version) return false;

    // validate_batch already checked sequence/revision overflow. The previous state
    // bytes aren't in the handoff, so a nonempty replacement can also be a no-op.
    const auto& before = pending.guard.expected;
    const auto& after = *receipt.result_version;
    const auto head = cell::advance(before.head, pending.facts.size());
    const bool lifecycle_changed = pending.lifecycle != cell::Lifecycle::active;
    const bool state_unchanged = !lifecycle_changed && after.state == before.state;
    const bool state_changed = (lifecycle_changed || !pending.current_state.empty()) &&
                               after.state.value == before.state.value + 1;
    return head && after.head == *head && (state_unchanged || state_changed) &&
           after.policy.value == before.policy.value + (lifecycle_changed ? 1 : 0) &&
           after.acl.value == before.acl.value + (pending.acl.empty() ? 0 : 1);
}

void report_installation(cell::TaskResultInstallation&& outcome, const TaskKnownResult& value,
                         bool exact_root, TaskHandoffEntryReport& entry) {
    const auto& pending = *value.pending_install_confirmation;
    const auto& receipt = outcome.receipt;
    if (outcome.observation != cell::TaskResultInstallationObservation::confirmed ||
        !receipt || !outcome.evidence || !cell::is_terminal(receipt->state) ||
        !cell::validate_retry(*receipt, pending.identity, pending.digest) ||
        ((exact_root || value.successor_binding) &&
         (receipt->state != pending.terminal_state || receipt->result_code != pending.result_code ||
          receipt->result != pending.result)) ||
        (exact_root && !valid_root_terminal(*receipt, pending))) {
        fail(entry, "cell_svc.task_handoff_invalid_confirmation");
        return;
    }
    // Never expose an arbitrary adapter reason message in the report.
    outcome.reason = {};
    entry.installation = std::move(outcome);
    entry.status = TaskHandoffEntryStatus::installed_confirmed;
}

void resolve_root(const TaskKnownResult& value, cell::OwnerEpoch epoch,
                  cell::TaskInstallCandidateResolutionReader* reader, TaskHandoffEntryReport& entry) {
    if (!reader) {
        fail(entry, "cell_svc.task_handoff_root_resolution_unsupported");
        return;
    }
    const auto& claim = value.intent.claim;
    const auto& pending = *value.pending_install_confirmation;
    const auto root = cell::install_candidate_ref(
        {claim.stream, claim.task, claim.generation, claim.attempt}, pending);
    if (!root) {
        fail(entry, "cell_svc.task_handoff_invalid_record");
        return;
    }
    auto resolution = reader->resolve_candidate(
        {current_record(value, epoch), pending.identity, pending.digest}, *root);
    using Kind = cell::TaskInstallCandidateResolutionKind;
    if (!resolution) {
        fail(entry, "cell_svc.task_handoff_confirmation_failed");
    } else if (resolution->candidate != *root ||
               resolution->installation.has_value() != (resolution->kind == Kind::root_installed)) {
        fail(entry, "cell_svc.task_handoff_invalid_confirmation");
    } else if (resolution->kind == Kind::root_prevented) {
        entry.prevented_root = *root;
        entry.status = TaskHandoffEntryStatus::root_prevented;
    } else if (resolution->kind == Kind::root_installed) {
        report_installation(std::move(*resolution->installation), value, true, entry);
    } else if (resolution->kind == Kind::unresolved) {
        fail(entry, "cell_svc.task_handoff_installation_unresolved", TaskHandoffEntryStatus::unresolved);
    } else {
        fail(entry, "cell_svc.task_handoff_invalid_confirmation");
    }
}

void reconcile_entry(const TaskKnownResult& value, const TaskHandoffReconcileOptions& options,
                     cell::TaskResultJournal& journal,
                     cell::TaskResultInstallationReader& reader,
                     cell::TaskInstallSuccessorInstallationReader* successor_reader,
                     cell::TaskInstallCandidateResolutionReader* root_reader,
                     TaskHandoffEntryReport& entry) {
    if (!valid_scope(value, options.expected_partition) || !valid_record(value)) {
        fail(entry, "cell_svc.task_handoff_invalid_record");
        return;
    }
    if (options.exact_root_required && value.pending_install_confirmation && !value.successor_binding) {
        resolve_root(value, options.current_epoch, root_reader, entry);
        return;
    }
    if (value.successor_binding && !successor_reader) {
        fail(entry, "cell_svc.task_handoff_successor_confirmation_unsupported");
        return;
    }
    auto record = current_record(value, options.current_epoch);
    if (value.pending_install_confirmation) {
        const auto& pending = *value.pending_install_confirmation;
        auto outcome = [&]() -> Result<cell::TaskResultInstallation> {
            if (value.successor_binding) {
                const auto& binding = *value.successor_binding;
                return successor_reader->confirm_successor_installation(
                    {std::move(record), binding.predecessor, binding.successor});
            }
            return reader.confirm_result_installation(
                {std::move(record), pending.identity, pending.digest});
        }();
        if (!outcome) {
            fail(entry, "cell_svc.task_handoff_confirmation_failed");
        } else if (outcome->observation == cell::TaskResultInstallationObservation::unresolved) {
            fail(entry, "cell_svc.task_handoff_installation_unresolved", TaskHandoffEntryStatus::unresolved);
        } else {
            report_installation(std::move(*outcome), value, false, entry);
        }
        return; // Pending uncertainty MUST NOT fall through to a retain/write.
    }
    const auto outcome = journal.retain_result(record); // Ignore runtime journal_confirmed.
    switch (outcome.observation) {
    case cell::TaskBoundaryObservation::confirmed:
        entry.status = TaskHandoffEntryStatus::original_evidence_retained;
        break;
    case cell::TaskBoundaryObservation::unknown:
        fail(entry, "cell_svc.task_handoff_retention_unresolved", TaskHandoffEntryStatus::unresolved);
        break;
    default:
        fail(entry, "cell_svc.task_handoff_retention_failed");
        break;
    }
}

} // namespace

Result<TaskHandoffReconcileReport> reconcile_task_handoff(
    const TaskHandoffSnapshot& snapshot, const TaskHandoffReconcileOptions& options,
    cell::TaskResultJournal& journal, cell::TaskResultInstallationReader& installation_reader,
    cell::TaskInstallSuccessorInstallationReader* successor_reader,
    cell::TaskInstallCandidateResolutionReader* root_reader) {
    try {
        if (options.expected_namespace.is_nil() ||
            options.expected_partition.value >= cell::virtual_partition_count ||
            options.current_epoch.value <= 0 || options.max_entries == 0 || options.max_entries > 64 ||
            options.cursor > snapshot.handoff.known_results.size())
            return unexpected(err("cell_svc.task_handoff_reconcile_config"));
        if (snapshot.store_namespace != options.expected_namespace || snapshot.handoff_id.is_nil() ||
            snapshot.partition != options.expected_partition || snapshot.source_epoch.value <= 0)
            return unexpected(err("cell_svc.task_handoff_reconcile_scope"));
        const auto& handoff = snapshot.handoff;
        if (handoff.known_results.size() > max_task_handoff_known_results ||
            handoff.unresolved_claims.size() > max_task_handoff_unresolved_claims ||
            handoff.collection_error.code.size() > max_task_handoff_error_code_bytes ||
            handoff.collection_error.message.size() > max_task_handoff_error_message_bytes)
            return unexpected(err("cell_svc.task_handoff_reconcile_shape"));
        for (const auto& ref : handoff.unresolved_claims)
            if (!valid_ref(ref, snapshot.partition))
                return unexpected(err("cell_svc.task_handoff_reconcile_shape"));

        TaskHandoffReconcileReport report;
        report.next_cursor = options.cursor;
        report.unresolved_claims = handoff.unresolved_claims.size();
        report.collection_error_present = !handoff.collection_error.code.empty() ||
                                          !handoff.collection_error.message.empty();
        const auto count = std::min<std::size_t>(options.max_entries,
                                               handoff.known_results.size() - options.cursor);
        report.entries.reserve(count); // Allocate report slots before any storage effect.
        for (std::size_t offset = 0; offset < count; ++offset) {
            auto& entry = report.entries.emplace_back();
            entry.index = options.cursor + offset;
            try {
                reconcile_entry(handoff.known_results[entry.index], options, journal,
                                installation_reader, successor_reader, root_reader, entry);
            } catch (const std::bad_alloc&) {
                fail(entry, "cell_svc.task_handoff_reconcile_allocation");
            } catch (const std::length_error&) {
                fail(entry, "cell_svc.task_handoff_reconcile_allocation");
            } catch (...) {
                fail(entry, "cell_svc.task_handoff_reconcile_exception");
            }
            report.next_cursor = entry.index + 1;
        }
        report.end_of_known_results = report.next_cursor == handoff.known_results.size();
        return report;
    } catch (const std::bad_alloc&) {
        return unexpected(err("cell_svc.task_handoff_reconcile_allocation"));
    } catch (const std::length_error&) {
        return unexpected(err("cell_svc.task_handoff_reconcile_allocation"));
    }
}

} // namespace oly::cell_svc
