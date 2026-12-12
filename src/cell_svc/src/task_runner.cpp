#include "oly/cell_svc/task_runner.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <type_traits>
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
    completion_buffer_.reserve(TaskExecutor::completion_capacity);
    handoff_.known_results.reserve(options_.max_in_flight);
    handoff_.unresolved_claims.reserve(options_.max_in_flight +
        options_.max_pending_recoveries + options_.max_claims_per_pump);
    handoff_.collection_error = err("cell.executor_handoff_poll_failed");
    static_assert(std::is_nothrow_move_constructible_v<TaskKnownResult>);
    static_assert(std::is_nothrow_move_assignable_v<TaskCompletion>);
    static_assert(std::is_nothrow_move_constructible_v<TaskCompletion>);
    static_assert(std::is_nothrow_copy_constructible_v<cell::TaskClaimRef>);
    static_assert(std::is_nothrow_move_constructible_v<TaskRunnerHandoff>);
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
    if (!quiesced_) scan_durable_recoveries(now, stats, recovery_budget);
    if (stats.last_error.code == "cell.stale_owner") return stats;
    if (!local_first) {
        process_expired_active(now, stats, recovery_budget);
        if (stats.last_error.code == "cell.stale_owner") return stats;
    }
    process_pending_recoveries(now, stats, recovery_budget);
    if (stats.last_error.code == "cell.stale_owner") return stats;

    if (quiesced_ || active_.size() >= options_.max_in_flight ||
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
    unprocessed_claims_ = std::move(*claims);
    while (!unprocessed_claims_.empty()) {
        ++stats.claimed;
        try {
            process_claim(unprocessed_claims_.front(), now, stats);
        } catch (...) {
            quiesce();
            throw;
        }
        unprocessed_claims_.erase(unprocessed_claims_.begin());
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
            return same_claim(claim_ref(item.claim));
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
    for (std::uint32_t turn = 0; turn < options_.max_completions_per_pump; ++turn) {
        completion_buffer_.clear();
        try {
            executor_.poll(completion_buffer_, 1);
        } catch (...) {
            // poll may have transferred ownership before throwing. Retain every known
            // output before propagating; the final bounded drain owns the remainder.
            retain_polled_results();
            completion_buffer_.clear();
            quiesce();
            throw;
        }
        if (completion_buffer_.empty()) break;

        for (auto& completion : completion_buffer_) {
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
                // Retain ownership BEFORE calling a potentially throwing storage adapter.
                active_[index].pending_result = std::move(completion);
                const auto& known = *active_[index].pending_result;
                auto outcome = store_.install_result(known.result, known.task, known.generation);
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
                ++stats.install_retried;
                break;
            }
            case TaskCompletion::Kind::retryable: {
                auto& active = active_[index];
                if (quiesced_ || active.cancel_deadline || !active.intent.supplier_supports_idempotency ||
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
    // Prepare the only deep claim copy before prepare can return a known rejection.
    // Once that result exists, retaining its slot requires only no-throw moves.
    cell::TaskDispatchIntent initial_intent;
    ActiveDispatch retained{claim, std::move(initial_intent), 0,
                            std::nullopt, std::nullopt};
    auto preparation = executor_.prepare(claim);
    const auto ref = claim_ref(claim);

    if (preparation.kind == TaskPreparation::Kind::retryable) {
        handle_retry(ref, claim.claim_until, stats);
        return;
    }
    if (preparation.kind == TaskPreparation::Kind::rejected) {
        TaskCompletion known;
        known.kind = TaskCompletion::Kind::rejected;
        known.task = claim.task.id;
        known.stream = claim.task.stream;
        known.generation = claim.generation;
        known.result = std::move(preparation.rejection);
        retained.intent.claim = ref;
        retained.pending_result = std::move(known);
        active_.push_back(std::move(retained));
        retry_pending_installs(stats);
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

    // Record the sent boundary before hand-off: even a throwing executor cannot make
    // this possibly-sent dispatch disappear from shutdown/recovery accounting.
    retained.intent = std::move(intent);
    active_.push_back(std::move(retained));
    executor_.start(active_.back().claim, active_.back().intent);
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
    const auto& claim = active_[index].claim;
    executor_.request_cancel(claim.task.stream, claim.task.id, claim.generation);
    erase_active(index);
}

std::size_t TaskRunner::pending_results() const noexcept {
    return static_cast<std::size_t>(std::count_if(active_.begin(), active_.end(),
        [](const auto& item) { return item.pending_result.has_value(); }));
}

void TaskRunner::cancel_all(cell::UnixMillis now) {
    for (const auto& item : active_) {
        if (!item.pending_result) {
            request_cancel(item.claim.task.stream, item.claim.task.id,
                           item.claim.generation, now);
        }
    }
}

void TaskRunner::retain_polled_results() noexcept {
    for (auto& completion : completion_buffer_) {
        if (completion.kind != TaskCompletion::Kind::delivered &&
            completion.kind != TaskCompletion::Kind::rejected) continue;
        const auto found = std::find_if(active_.begin(), active_.end(), [&](const auto& item) {
            return item.claim.task.stream == completion.stream &&
                   item.claim.task.id == completion.task &&
                   item.claim.generation == completion.generation;
        });
        if (found != active_.end() && !found->pending_result) {
            found->pending_result = std::move(completion);
        }
    }
}

TaskRunnerHandoff TaskRunner::take_handoff() noexcept {
    if (handoff_taken_) return {};
    handoff_taken_ = true;
    quiesce();
    // Close every live publication gate before collecting, including retained-result
    // slots. Previously retired requests were completed or cancelled on this lane.
    for (const auto& item : active_) {
        executor_.request_cancel(item.claim.task.stream, item.claim.task.id,
                                 item.claim.generation);
    }
    bool poll_failed = false;
    // Includes late/stale entries: max_in_flight is NOT an executor queue bound.
    // Each nonempty call consumes >=1 entry, even when poll throws. The executor
    // contract bounds all remaining publications, so this loop cannot be unbounded.
    for (std::uint32_t turn = 0; turn < TaskExecutor::completion_capacity; ++turn) {
        completion_buffer_.clear();
        try {
            executor_.poll(completion_buffer_, 1);
        } catch (...) {
            poll_failed = true;
        }
        retain_polled_results();
        if (completion_buffer_.empty()) break;
    }
    completion_buffer_.clear();
    if (!poll_failed) {
        handoff_.collection_error.code.clear();
        handoff_.collection_error.message.clear();
    }
    // All capacity is prepared by open(). Move complete owned records, rather than
    // copying claims/intents after moving any result. Every operation below is no-throw.
    for (auto& item : active_) {
        handoff_.unresolved_claims.push_back(claim_ref(item.claim));
        if (item.pending_result) handoff_.known_results.push_back(
            TaskKnownResult{std::move(item.claim), std::move(item.intent),
                            std::move(*item.pending_result)});
    }
    for (const auto& item : pending_recoveries_) {
        handoff_.unresolved_claims.push_back(item.claim);
    }
    for (const auto& claim : unprocessed_claims_) {
        const auto ref = claim_ref(claim);
        const auto duplicate = std::find_if(handoff_.unresolved_claims.begin(),
            handoff_.unresolved_claims.end(), [&](const auto& item) {
                return item.stream == ref.stream && item.task == ref.task &&
                       item.generation == ref.generation && item.attempt == ref.attempt;
            });
        if (duplicate == handoff_.unresolved_claims.end()) handoff_.unresolved_claims.push_back(ref);
    }
    active_.clear();
    pending_recoveries_.clear();
    unprocessed_claims_.clear();
    active_recovery_index_ = 0;
    return std::move(handoff_);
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
