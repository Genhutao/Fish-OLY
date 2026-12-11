#include "oly/cell/contract.hpp"

#include <algorithm>
#include <limits>
#include <set>

namespace oly::cell {

bool is_terminal(CommandState state) noexcept {
    return state == CommandState::committed || state == CommandState::denied ||
           state == CommandState::cancelled || state == CommandState::failed;
}
bool legal_transition(CommandState from, CommandState to) noexcept {
    if (from == to) return true; // Reapplying a persisted result is idempotent.
    if (is_terminal(from)) return false;
    return (from == CommandState::accepted && to == CommandState::running) || is_terminal(to);
}
bool legal_transition(TaskState from, TaskState to) noexcept {
    if (from == to) return true;
    switch (from) {
    case TaskState::ready: return to == TaskState::claimed || to == TaskState::terminal;
    case TaskState::claimed:
        return to == TaskState::ready || to == TaskState::dispatching || to == TaskState::terminal;
    case TaskState::dispatching: return to == TaskState::result || to == TaskState::unknown;
    case TaskState::unknown: return to == TaskState::result || to == TaskState::terminal;
    case TaskState::result: return to == TaskState::terminal;
    case TaskState::terminal: return false;
    }
    return false;
}

Result<void> validate_retry(const Receipt& existing, const CommandIdentity& identity,
                            const RequestDigest& digest) {
    const auto& original = existing.identity;
    if (original.key != identity.key || existing.digest != digest ||
        original.format != identity.format || original.issuer_generation != identity.issuer_generation ||
        original.issued_at != identity.issued_at || original.admission_until != identity.admission_until ||
        original.authentication != identity.authentication) {
        return unexpected(err("cell.identity_conflict"));
    }
    return {};
}

bool may_collect(const Receipt& receipt, UnixMillis now, const RetentionBlockers& blockers) noexcept {
    return is_terminal(receipt.state) && receipt.terminal_at && receipt.retain_until &&
           *receipt.terminal_at >= receipt.accepted_at && *receipt.retain_until >= *receipt.terminal_at &&
           now >= *receipt.retain_until && now >= receipt.identity.admission_until &&
           !receipt.reconciliation_pending && !blockers.nonterminal_task &&
           !blockers.unknown_attempt && !blockers.reserved_charge &&
           !blockers.unpublished_outbox && !blockers.audit_or_recovery_hold;
}

Result<void> validate_guard(const StreamKey& stream, const CommitGuard& guard,
                            const AuthoritySnapshot& authority) {
    if (stream.tenant.is_nil() || stream.stream.is_nil() || guard.partition != partition_for(stream) ||
        guard.partition != authority.owner.partition) return unexpected(err("cell.wrong_partition"));
    if (guard.epoch.value <= 0 || authority.owner.epoch != guard.epoch ||
        authority.owner.phase != PartitionPhase::active) return unexpected(err("cell.stale_owner"));
    if (guard.expected != authority.version) return unexpected(err("cell.version_conflict"));
    if (authority.lifecycle != Lifecycle::active) return unexpected(err("cell.lifecycle_denied"));
    if ((guard.required_permissions & (std::uint64_t{1} << 63)) != 0 ||
        guard.required_permissions == 0 ||
        (authority.permissions & guard.required_permissions) != guard.required_permissions) {
        return unexpected(err("cell.permission_denied"));
    }
    return {};
}

Result<void> validate_batch(const CommitBatch& batch) {
    const auto& key = batch.identity.key;
    if (key.resource.tenant.is_nil() || key.resource.stream.is_nil() || key.principal.is_nil() ||
        key.command.is_nil() || key.action.empty() || key.action.size() > 128 ||
        batch.identity.format != command_identity_version || batch.identity.issuer_generation.value <= 0 ||
        batch.identity.authentication.is_nil() || batch.identity.issued_at.value < 0 ||
        batch.identity.admission_until <= batch.identity.issued_at ||
        batch.digest.version != request_digest_version || batch.digest.hash.is_nil()) {
        return unexpected(err("cell.invalid_command"));
    }
    if (batch.guard.partition != partition_for(key.resource) || batch.guard.epoch.value <= 0 ||
        batch.guard.expected.head.value < 0 || batch.guard.expected.state.value < 0 ||
        batch.guard.expected.policy.value < 0 || batch.guard.expected.acl.value < 0 ||
        batch.now.value < 0 || batch.retain_until < batch.now || !is_terminal(batch.terminal_state)) {
        return unexpected(err("cell.invalid_commit"));
    }
    if (batch.facts.size() > max_commit_facts || batch.acl.size() > 1024 || batch.tasks.size() > 1024 ||
        batch.outbox.size() > 1024 || batch.reservations.size() > 1024 || batch.settlements.size() > 1024) {
        return unexpected(err("cell.commit_too_large"));
    }
    if (auto next = advance(batch.guard.expected.head, batch.facts.size()); !next) {
        return unexpected(next.error());
    }
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    if (batch.guard.expected.state.value == maximum || batch.guard.expected.policy.value == maximum ||
        batch.guard.expected.acl.value == maximum) return unexpected(err("cell.revision_exhausted"));
    if (batch.terminal_state != CommandState::committed &&
        (!batch.facts.empty() || !batch.acl.empty() || !batch.tasks.empty() || !batch.outbox.empty() ||
         !batch.reservations.empty() || !batch.settlements.empty() || !batch.current_state.empty())) {
        return unexpected(err("cell.noncommit_has_mutations"));
    }
    std::size_t bytes = 0;
    const auto add = [&bytes](std::size_t count) {
        if (count > max_commit_bytes - bytes) return false;
        bytes += count;
        return true;
    };
    if (!add(batch.result_code.size()) || !add(batch.result.size()) || !add(batch.current_state.size())) {
        return unexpected(err("cell.commit_too_large"));
    }
    std::set<EventId> events;
    for (const auto& fact : batch.facts) {
        if (fact.event.is_nil() || fact.schema_version == 0 || fact.kind.empty() || fact.kind.size() > 128 ||
            (fact.caused_by && fact.caused_by->is_nil()) || !events.insert(fact.event).second) {
            return unexpected(err("cell.invalid_fact"));
        }
        if (!add(fact.payload.size()) || !add(fact.kind.size())) return unexpected(err("cell.commit_too_large"));
    }
    std::set<PrincipalId> members;
    for (const auto& acl : batch.acl) {
        if (acl.principal.is_nil() || acl.permissions > static_cast<std::uint64_t>(maximum) ||
            !members.insert(acl.principal).second) return unexpected(err("cell.invalid_acl"));
    }
    std::set<TaskId> tasks;
    for (const auto& task : batch.tasks) {
        if (task.id.is_nil() || task.stream != key.resource || task.origin != key.command ||
            task.state != TaskState::ready || task.generation != Generation{1} || task.attempt != Attempt{0} ||
            task.ready_at.value < 0 || (task.execution_deadline && task.execution_deadline->value < 0) ||
            (task.ticket && task.ticket->is_nil()) || !tasks.insert(task.id).second) {
            return unexpected(err("cell.invalid_task"));
        }
        if (!add(task.input.size())) return unexpected(err("cell.commit_too_large"));
    }
    std::set<OutboxId> outboxes;
    for (const auto& outbox : batch.outbox) {
        if (outbox.id.is_nil() || outbox.stream != key.resource || outbox.origin != key.command ||
            outbox.state != OutboxState::pending || outbox.generation != Generation{1} ||
            outbox.effect_key.empty() || outbox.effect_key.size() > 256 ||
            (outbox.task && outbox.task->is_nil()) || !outboxes.insert(outbox.id).second) {
            return unexpected(err("cell.invalid_outbox"));
        }
        if (!add(outbox.payload.size()) || !add(outbox.effect_key.size())) {
            return unexpected(err("cell.commit_too_large"));
        }
    }
    std::set<TicketId> tickets;
    for (const auto& charge : batch.reservations) {
        if (charge.ticket.is_nil() || charge.principal.is_nil() || charge.unit.empty() ||
            charge.unit.size() > 64 || charge.amount <= 0 || !tickets.insert(charge.ticket).second) {
            return unexpected(err("cell.invalid_reservation"));
        }
    }
    tickets.clear();
    for (const auto& settlement : batch.settlements) {
        if (settlement.ticket.is_nil() || settlement.state == ReservationState::reserved ||
            !tickets.insert(settlement.ticket).second ||
            (settlement.state == ReservationState::settled && (!settlement.actual || *settlement.actual < 0)) ||
            (settlement.state == ReservationState::released && settlement.actual)) {
            return unexpected(err("cell.invalid_settlement"));
        }
    }
    return {};
}

} // namespace oly::cell
