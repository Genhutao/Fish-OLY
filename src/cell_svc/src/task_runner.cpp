#include "oly/cell_svc/task_runner.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <utility>
#include <variant>

namespace oly::cell_svc {
namespace {

constexpr std::uint32_t max_runner_batch = 64;
constexpr std::uint32_t max_runner_in_flight = 64;

bool is_confirmed(const cell::TaskBoundaryOutcome& outcome) {
    return outcome.observation == cell::TaskBoundaryObservation::confirmed;
}
bool is_unknown(const cell::TaskBoundaryOutcome& outcome) {
    return outcome.observation == cell::TaskBoundaryObservation::unknown;
}
const oly::Error& outcome_error(const cell::TaskBoundaryOutcome& outcome) {
    return outcome.error;
}
bool terminal_recovery_error(const Error& error) {
    return error.code == "cell.claim_not_reclaimable" || error.code == "cell.task_missing" ||
           error.code == "cell.stale_generation" || error.code == "cell.stale_attempt";
}

std::optional<std::int64_t> checked_add_ms(std::int64_t base, std::int64_t delta) {
    if (base < 0 || delta < 0) return std::nullopt;
    const auto maximum = std::numeric_limits<std::int64_t>::max();
    if (base > maximum - delta) return std::nullopt;
    return base + delta;
}

} // namespace

Result<TaskRunner> TaskRunner::open(TaskRunnerOptions options, cell::TaskStore& store,
                                    TaskExecutor& executor) {
    if (options.partition.value >= cell::virtual_partition_count) {
        return unexpected(err("cell.invalid_partition", "partition out of range"));
    }
    if (options.owner_epoch.value <= 0) {
        return unexpected(err("cell.invalid_owner_epoch"));
    }
    if (options.max_claims_per_pump == 0 ||
        options.max_claims_per_pump > max_runner_batch ||
        options.max_dispatches_per_pump == 0 ||
        options.max_dispatches_per_pump > max_runner_batch ||
        options.max_completions_per_pump == 0 ||
        options.max_completions_per_pump > max_runner_batch ||
        options.max_recoveries_per_pump == 0 ||
        options.max_recoveries_per_pump > max_runner_batch ||
        options.max_in_flight == 0 || options.max_in_flight > max_runner_in_flight ||
        options.max_pending_recoveries == 0 ||
        options.max_pending_recoveries > max_runner_in_flight) {
        return unexpected(err("cell.invalid_runner_bounds"));
    }
    if (options.claim_lease_ms <= 0 || options.cancel_grace_ms < 0 ||
        options.recovery_retry_ms < 0) {
        return unexpected(err("cell.invalid_runner_timing"));
    }
    return TaskRunner(std::move(options), store, executor);
}

TaskRunner::TaskRunner(TaskRunnerOptions options, cell::TaskStore& store,
                       TaskExecutor& executor)
    : options_(std::move(options)), store_(store), executor_(executor) {
    active_.reserve(options_.max_in_flight);
    pending_recoveries_.reserve(options_.max_pending_recoveries);
}

cell::TaskClaimRef TaskRunner::claim_ref(const cell::TaskClaim& claim) const {
    return cell::TaskClaimRef{claim.task.id, claim.task.stream, options_.owner_epoch,
                              claim.generation, claim.task.attempt};
}

TaskPumpStats TaskRunner::pump(cell::UnixMillis now) {
    TaskPumpStats stats;
    if (now.value < 0) {
        stats.errors = 1;
        stats.last_error = err("cell.invalid_time", "negative pump time");
        return stats;
    }

    // Install/drain known results before expiry work. A retained known result must never
    // be replaced by recovery's external-effect unknown while installation is retried.
    retry_pending_installs(stats);
    process_completions(now, stats);
    process_cancellation_deadlines(now, stats);
    std::uint32_t recovery_budget = options_.max_recoveries_per_pump;
    // Alternate priority so neither local active claims nor durable discovery can
    // monopolize a one-call budget. A zero-budget scan is skipped entirely.
    const bool local_first = local_recovery_first_;
    local_recovery_first_ = !local_recovery_first_;
    if (local_first) {
        process_expired_active(now, stats, recovery_budget);
        if (stats.last_error.code == "cell.stale_owner") return stats;
    }
    scan_durable_recoveries(now, stats, recovery_budget);
    if (stats.last_error.code == "cell.stale_owner") return stats;
    if (!local_first) {
        process_expired_active(now, stats, recovery_budget);
        if (stats.last_error.code == "cell.stale_owner") return stats;
    }
    process_pending_recoveries(now, stats, recovery_budget);
    if (stats.last_error.code == "cell.stale_owner") return stats;

    if (active_.size() >= options_.max_in_flight ||
        pending_recoveries_.size() + active_.size() >= options_.max_pending_recoveries ||
        !executor_.has_capacity()) {
        return stats;
    }

    const auto free_in_flight =
        static_cast<std::uint32_t>(options_.max_in_flight - active_.size());
    const auto free_recoveries = static_cast<std::uint32_t>(
        options_.max_pending_recoveries - pending_recoveries_.size() - active_.size());
    const std::uint32_t limit =
        std::min({options_.max_claims_per_pump, options_.max_dispatches_per_pump,
                  free_in_flight, free_recoveries});
    if (limit == 0) return stats;

    const auto claim_until = checked_add_ms(now.value, options_.claim_lease_ms);
    if (!claim_until) {
        stats.errors = 1;
        stats.last_error = err("cell.time_overflow", "claim lease timestamp overflow");
        return stats;
    }
    auto claims = store_.claim_due(options_.partition, options_.owner_epoch, now,
                                  cell::UnixMillis{*claim_until}, limit);
    if (!claims) {
        stats.errors = 1;
        stats.last_error = claims.error();
        return stats;
    }
    for (const auto& claim : *claims) {
        ++stats.claimed;
        if (active_.size() >= options_.max_in_flight) break;
        process_claim(claim, now, stats);
    }
    return stats;
}

bool TaskRunner::request_cancel(const cell::StreamKey& stream, cell::TaskId task,
                                cell::Generation generation, cell::UnixMillis now) {
    for (auto& active : active_) {
        if (active.claim.task.stream != stream || active.claim.task.id != task ||
            active.claim.generation != generation) continue;
        executor_.request_cancel(stream, task, generation);
        if (!active.cancel_deadline) {
            const auto deadline = checked_add_ms(now.value, options_.cancel_grace_ms);
            active.cancel_deadline = cell::UnixMillis{
                deadline.value_or(std::numeric_limits<std::int64_t>::max())};
        }
        return true;
    }
    return false;
}

void TaskRunner::process_expired_active(cell::UnixMillis now, TaskPumpStats& stats,
                                        std::uint32_t& budget) {
    const auto count = active_.size();
    for (std::size_t visited = 0;
         visited < count && !active_.empty() && budget > 0; ++visited) {
        const auto index = active_recovery_index_;
        active_recovery_index_ = (index + 1) % active_.size();
        const auto& active = active_[index];
        if (active.pending_result || now < active.claim.claim_until) continue;

        // Local expiry is only a polling hint. The store rechecks the current epoch,
        // complete claim identity and DB clock, even when discovery no longer sees it.
        const auto claim = active.intent.claim;
        --budget;
        auto recovered = store_.recover_claim(claim, now);
        if (recovered || terminal_recovery_error(recovered.error())) {
            if (recovered) ++stats.recovered;
            executor_.request_cancel(claim.stream, claim.task, claim.generation);
            erase_active(index);
        } else {
            ++stats.errors;
            stats.last_error = recovered.error();
            if (recovered.error().code == "cell.stale_owner") return;
        }
    }
}

void TaskRunner::scan_durable_recoveries(cell::UnixMillis now, TaskPumpStats& stats,
                                         std::uint32_t& budget) {
    if (budget == 0) return;
    auto page = store_.scan_expired_claims(options_.partition, options_.owner_epoch,
                                           budget, recovery_cursor_);
    if (!page) {
        ++stats.errors;
        stats.last_error = page.error();
        return;
    }
    if (page->claims.size() > budget) {
        ++stats.errors;
        stats.last_error = err("cell.invalid_recovery_page", "store exceeded requested limit");
        return;
    }
    // Advance even if a candidate cannot currently be recovered. On the next sweep it
    // remains discoverable, while other streams are guaranteed a turn in this sweep.
    recovery_cursor_ = page->next;
    for (const auto& claim : page->claims) {
        if (budget == 0) break;
        --budget;
        const auto same_claim = [&](const auto& ref) {
            return ref.stream == claim.stream && ref.task == claim.task &&
                   ref.generation == claim.generation && ref.attempt == claim.attempt;
        };
        const auto active = std::find_if(active_.begin(), active_.end(), [&](const auto& item) {
            return same_claim(item.intent.claim);
        });
        if (active != active_.end() && active->pending_result) continue;
        // Defend the port boundary too: a malformed candidate must never borrow the
        // runner's epoch or recover another partition's work.
        if (claim.epoch != options_.owner_epoch ||
            cell::partition_for(claim.stream) != options_.partition) {
            ++stats.errors;
            stats.last_error = err("cell.task_scope_mismatch");
            continue;
        }
        auto recovered = store_.recover_claim(claim, now);
        if (recovered || terminal_recovery_error(recovered.error())) {
            if (recovered) ++stats.recovered;
            if (active != active_.end()) {
                executor_.request_cancel(claim.stream, claim.task, claim.generation);
                erase_active(static_cast<std::size_t>(active - active_.begin()));
            }
            pending_recoveries_.erase(std::remove_if(pending_recoveries_.begin(),
                pending_recoveries_.end(), [&](const auto& pending) {
                    return same_claim(pending.claim);
                }), pending_recoveries_.end());
        } else {
            ++stats.errors;
            stats.last_error = recovered.error();
            if (recovered.error().code == "cell.stale_owner") return;
        }
    }
}

void TaskRunner::process_pending_recoveries(cell::UnixMillis now, TaskPumpStats& stats,
                                            std::uint32_t& budget) {
    std::size_t index = 0;
    while (index < pending_recoveries_.size() && budget > 0) {
        auto& pending = pending_recoveries_[index];
        if (now.value < pending.not_before.value) {
            ++index;
            continue;
        }
        --budget;
        auto recovered = store_.recover_claim(pending.claim, now);
        if (recovered) {
            ++stats.recovered;
            pending_recoveries_.erase(pending_recoveries_.begin() +
                                      static_cast<std::ptrdiff_t>(index));
            continue;
        }
        if (terminal_recovery_error(recovered.error())) {
            pending_recoveries_.erase(pending_recoveries_.begin() +
                                      static_cast<std::ptrdiff_t>(index));
            continue;
        }
        if (pending.attempts != std::numeric_limits<std::uint32_t>::max()) {
            ++pending.attempts;
        }
        ++stats.errors;
        stats.last_error = recovered.error();
        if (recovered.error().code == "cell.stale_owner") return;
        // Keep the unresolved claim in this bounded queue; durable indexed discovery also
        // finds it after restart, independently of this process-local retry schedule.
        const auto next = checked_add_ms(now.value, options_.recovery_retry_ms);
        pending.not_before = cell::UnixMillis{
            next.value_or(std::numeric_limits<std::int64_t>::max())};
        ++index;
    }
}

void TaskRunner::retry_pending_installs(TaskPumpStats& stats) {
    std::size_t index = 0;
    while (index < active_.size()) {
        auto& active = active_[index];
        if (!active.pending_result) {
            ++index;
            continue;
        }
        auto outcome = store_.install_result(active.pending_result->result,
                                             active.claim.task.id,
                                             active.claim.generation);
        if (std::holds_alternative<cell::ConfirmedReceipt>(outcome)) {
            if (active.pending_result->kind == TaskCompletion::Kind::delivered) {
                ++stats.completed;
            } else {
                ++stats.rejected;
            }
            erase_active(index);
            continue;
        }
        if (std::holds_alternative<cell::UnknownCommit>(outcome)) {
            stats.last_error = std::get<cell::UnknownCommit>(outcome).observation_error;
            ++stats.install_retried;
            ++index;
            continue;
        }
        const auto& reason = std::get<cell::NotCommitted>(outcome).reason;
        stats.last_error = reason;
        if (reason.code == "cell.stale_generation" || reason.code == "cell.task_missing" ||
            reason.code == "cell.task_not_installable") {
            // The result belongs to an older/terminal attempt; the store already fenced it.
            ++stats.late_fenced;
            erase_active(index);
            continue;
        }
        // Keep the known result in the bounded active slot. Do NOT convert it to an
        // external-effect unknown or drop it; version/serialization conflicts are retried
        // here without freeing capacity for new work.
        ++stats.install_retried;
        ++index;
    }
}

void TaskRunner::process_completions(cell::UnixMillis now, TaskPumpStats& stats) {
    std::vector<TaskCompletion> completions;
    completions.reserve(options_.max_completions_per_pump);
    const auto polled = executor_.poll(completions, options_.max_completions_per_pump);
    (void)polled; // The executor contract bounds this; process every delivered completion.

    for (auto& completion : completions) {
        std::size_t index = 0;
        bool found = false;
        for (; index < active_.size(); ++index) {
            if (active_[index].claim.task.stream == completion.stream &&
                active_[index].claim.task.id == completion.task &&
                active_[index].claim.generation == completion.generation) {
                found = true;
                break;
            }
        }
        if (!found) {
            // The store also fences by generation; refusing here avoids even attempting a
            // stale result against a newer claim or a different stream.
            ++stats.late_fenced;
            continue;
        }
        if (active_[index].pending_result) {
            // A known result is already retained and being retried; ignore a duplicate
            // completion instead of overwriting it.
            ++stats.late_fenced;
            continue;
        }

        switch (completion.kind) {
        case TaskCompletion::Kind::delivered:
        case TaskCompletion::Kind::rejected: {
            auto outcome = store_.install_result(completion.result, completion.task,
                                                 completion.generation);
            if (std::holds_alternative<cell::ConfirmedReceipt>(outcome)) {
                if (completion.kind == TaskCompletion::Kind::delivered) {
                    ++stats.completed;
                } else {
                    ++stats.rejected;
                }
                erase_active(index);
                break;
            }
            if (std::holds_alternative<cell::NotCommitted>(outcome)) {
                const auto& reason = std::get<cell::NotCommitted>(outcome).reason;
                stats.last_error = reason;
                if (reason.code == "cell.stale_generation" ||
                    reason.code == "cell.task_missing" ||
                    reason.code == "cell.task_not_installable") {
                    ++stats.late_fenced;
                    erase_active(index);
                    break;
                }
            } else {
                stats.last_error = std::get<cell::UnknownCommit>(outcome).observation_error;
            }
            // The result is known and the effect already crossed the boundary. Keep it in
            // the bounded active slot and retry install_result; never redispatch and never
            // silently replace the known result with an external-effect unknown.
            active_[index].pending_result = std::move(completion);
            ++stats.install_retried;
            break;
        }
        case TaskCompletion::Kind::retryable: {
            auto& active = active_[index];
            if (active.cancel_deadline || !active.intent.supplier_supports_idempotency ||
                active.retries >= options_.max_idempotent_retries) {
                // Only a supplier-idempotent same-attempt retry is safe after hand-off.
                mark_active_unknown(index, now, stats);
                break;
            }
            // Re-validate the SAME intent/attempt against the CURRENT owner epoch and real
            // DB lease before handing it to the executor again. confirm_dispatch_sent is
            // idempotent in the row but still rechecks identity and lease; a stale lease
            // therefore cannot be bypassed by the duplicate confirmation.
            auto recheck = store_.confirm_dispatch_sent(active.intent);
            if (!is_confirmed(recheck)) {
                stats.last_error = outcome_error(recheck);
                mark_active_unknown(index, now, stats);
                break;
            }
            ++active.retries;
            executor_.start(active.claim, active.intent);
            ++stats.retried;
            break;
        }
        case TaskCompletion::Kind::unknown:
            mark_active_unknown(index, now, stats);
            break;
        }
    }
}

void TaskRunner::process_cancellation_deadlines(cell::UnixMillis now,
                                                TaskPumpStats& stats) {
    std::size_t index = 0;
    while (index < active_.size()) {
        // A known result must keep its active slot until installation is resolved.
        // Cancellation expiry cannot turn it into unknown or discard the result.
        if (active_[index].pending_result || !active_[index].cancel_deadline ||
            now.value < active_[index].cancel_deadline->value) {
            ++index;
            continue;
        }
        ++stats.cancel_expired;
        mark_active_unknown(index, now, stats);
    }
}

void TaskRunner::process_claim(const cell::TaskClaim& claim, cell::UnixMillis now,
                               TaskPumpStats& stats) {
    (void)now; // The boundary methods use the DB clock; this lane must not fabricate time.
    auto preparation = executor_.prepare(claim);
    const auto ref = claim_ref(claim);

    if (preparation.kind == TaskPreparation::Kind::retryable) {
        handle_retry(ref, claim.claim_until, stats);
        return;
    }
    if (preparation.kind == TaskPreparation::Kind::rejected) {
        auto outcome = store_.install_result(preparation.rejection, claim.task.id,
                                             claim.generation);
        if (std::holds_alternative<cell::ConfirmedReceipt>(outcome)) {
            ++stats.rejected;
            return;
        }
        if (std::holds_alternative<cell::NotCommitted>(outcome)) {
            stats.last_error = std::get<cell::NotCommitted>(outcome).reason;
            // No dispatch boundary was written, so returning to ready is safe.
            handle_retry(ref, claim.claim_until, stats);
            return;
        }
        stats.last_error = std::get<cell::UnknownCommit>(outcome).observation_error;
        ++stats.errors;
        handle_boundary_unknown(ref, claim.claim_until, stats);
        return;
    }

    auto intent = preparation.intent;
    intent.claim = ref;
    auto begun = store_.begin_dispatch(intent);
    if (!is_confirmed(begun)) {
        if (is_unknown(begun)) {
            ++stats.errors;
            stats.last_error = outcome_error(begun);
            handle_boundary_unknown(ref, claim.claim_until, stats);
        } else {
            // begin_dispatch did not commit, so no boundary exists. The same task may
            // safely return to ready before anything was handed to the executor.
            stats.last_error = outcome_error(begun);
            handle_retry(ref, claim.claim_until, stats);
        }
        return;
    }

    auto sent = store_.confirm_dispatch_sent(intent);
    if (!is_confirmed(sent)) {
        if (is_unknown(sent)) {
            ++stats.errors;
            stats.last_error = outcome_error(sent);
            handle_boundary_unknown(ref, claim.claim_until, stats);
        } else {
            // The boundary is intent-only, so a safe retry may still release the task
            // without deleting the persisted attempt evidence.
            stats.last_error = outcome_error(sent);
            handle_retry(ref, claim.claim_until, stats);
        }
        return;
    }

    executor_.start(claim, intent);
    active_.push_back(ActiveDispatch{claim, std::move(intent), 0, std::nullopt});
    ++stats.started;
}

void TaskRunner::handle_retry(cell::TaskClaimRef claim, cell::UnixMillis not_before,
                              TaskPumpStats& stats) {
    auto outcome = store_.retry_undispatched(claim);
    if (is_confirmed(outcome)) {
        ++stats.retried;
        return;
    }
    if (is_unknown(outcome)) {
        ++stats.errors;
        stats.last_error = outcome_error(outcome);
        handle_boundary_unknown(claim, not_before, stats);
        return;
    }
    ++stats.errors;
    stats.last_error = outcome_error(outcome);
}

void TaskRunner::handle_boundary_unknown(cell::TaskClaimRef claim,
                                         cell::UnixMillis not_before,
                                         TaskPumpStats& stats) {
    ++stats.unknown;
    for (const auto& pending : pending_recoveries_) {
        if (pending.claim.stream == claim.stream && pending.claim.task == claim.task &&
            pending.claim.generation == claim.generation) {
            return; // already scheduled; the durable row is not lost
        }
    }
    if (pending_recoveries_.size() >= options_.max_pending_recoveries) {
        ++stats.overload;
        stats.last_error = err("cell.runner_recovery_backlog", "pending recovery bound reached");
        return;
    }
    pending_recoveries_.push_back(PendingRecovery{claim, not_before, 0});
}

void TaskRunner::mark_active_unknown(std::size_t index, cell::UnixMillis now,
                                     TaskPumpStats& stats) {
    (void)now;
    auto outcome = store_.mark_dispatch_unknown(active_[index].intent);
    if (is_confirmed(outcome)) {
        ++stats.unknown;
    } else {
        ++stats.errors;
        stats.last_error = outcome_error(outcome);
        handle_boundary_unknown(active_[index].intent.claim,
                                active_[index].claim.claim_until, stats);
    }
    erase_active(index);
}

void TaskRunner::erase_active(std::size_t index) {
    active_.erase(active_.begin() + static_cast<std::ptrdiff_t>(index));
    // Keep the next unvisited slot when completion, cancellation or either recovery
    // path erases an element before the round-robin cursor.
    if (index < active_recovery_index_) --active_recovery_index_;
    if (active_.empty()) {
        active_recovery_index_ = 0;
    } else {
        active_recovery_index_ %= active_.size();
    }
}

} // namespace oly::cell_svc
