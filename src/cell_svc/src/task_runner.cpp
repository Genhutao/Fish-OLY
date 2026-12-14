#include "oly/cell_svc/task_runner.hpp"
#include "oly/cell_svc/task_result_codec.hpp"
#include "oly/cell/commit_batch_codec.hpp"
#include "oly/core/hash.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <iterator>
#include <tuple>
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

Result<cell::TaskResultRecord> result_record(const TaskKnownResult& known, cell::OwnerEpoch epoch) {
    auto payload = encode_task_known_result(known);
    if (!payload) return unexpected(payload.error());
    cell::TaskResultRecord record;
    record.claim = known.intent.claim;
    record.claim.epoch = epoch;
    record.codec_version = task_result_codec_version;
    record.payload = std::move(*payload);
    record.payload_digest = oly::sha256(record.payload);
    return record;
}
bool same_result(const cell::TaskClaimRef& a, const cell::TaskClaimRef& b) {
    return a.stream == b.stream && a.task == b.task &&
           a.generation == b.generation && a.attempt == b.attempt;
}
bool same_identity(const cell::CommandIdentity& a, const cell::CommandIdentity& b) {
    return a.key == b.key && a.format == b.format &&
           a.issuer_generation == b.issuer_generation && a.issued_at == b.issued_at &&
           a.admission_until == b.admission_until && a.authentication == b.authentication;
}
bool same_evidence(const cell::TaskResultRecord& a, const cell::TaskResultRecord& b) {
    return same_result(a.claim, b.claim) && a.codec_version == b.codec_version &&
           a.payload_digest == b.payload_digest && a.payload == b.payload;
}
Result<TaskKnownResult> validate_result_record(const cell::TaskResultRecord& record,
                                              const TaskRunnerOptions& options) {
    if (record.claim.epoch != options.owner_epoch ||
        cell::partition_for(record.claim.stream) != options.partition ||
        record.codec_version != task_result_codec_version || record.payload.empty() ||
        record.payload.size() > cell::max_task_result_payload_bytes ||
        oly::sha256(record.payload) != record.payload_digest)
        return unexpected(err("cell.invalid_result_record"));
    auto known = decode_task_known_result(record.payload);
    if (!known) return unexpected(known.error());
    if (!same_result(record.claim, known->intent.claim))
        return unexpected(err("cell.task_scope_mismatch"));
    return known;
}
Result<void> validate_result_scope(const cell::CommitBatch& batch,
                                  const cell::CommitBatch& original,
                                  const TaskRunnerOptions& options, bool fresh) {
    if (!same_identity(batch.identity, original.identity) || batch.digest != original.digest ||
        batch.guard.partition != options.partition ||
        cell::partition_for(batch.identity.key.resource) != options.partition ||
        (fresh && batch.guard.epoch != options.owner_epoch))
        return unexpected(err("cell.result_revalidation_scope"));
    return {};
}
Result<void> validate_result_batch(const cell::CommitBatch& batch,
                                  const cell::CommitBatch& original,
                                  const TaskRunnerOptions& options, bool fresh) {
    if (auto valid = validate_result_scope(batch, original, options, fresh); !valid) return valid;
    auto bytes = cell::encode_commit_batch(batch);
    if (!bytes) return unexpected(bytes.error());
    return {};
}
Result<TaskKnownResult> validate_candidate(const cell::TaskInstallCandidate& candidate,
                                          const TaskRunnerOptions& options,
                                          const cell::TaskResultRecord* expected_record = nullptr,
                                          std::size_t* frame_bytes = nullptr) {
    auto known = validate_result_record(candidate.record, options);
    if (!known) return unexpected(known.error());
    if (candidate.created_epoch.value <= 0 ||
        (expected_record && !same_evidence(candidate.record, *expected_record)))
        return unexpected(err("cell.invalid_install_candidate"));
    auto batch = validate_result_scope(candidate.batch, known->completion.result, options, false);
    if (!batch) return unexpected(batch.error());
    const auto& claim = candidate.record.claim;
    auto ref = cell::measure_install_candidate_ref(
        {claim.stream, claim.task, claim.generation, claim.attempt}, candidate.batch);
    if (!ref) return unexpected(ref.error());
    if (ref->ref != candidate.candidate)
        return unexpected(err("cell.install_candidate_reference_mismatch"));
    if (frame_bytes) *frame_bytes = ref->encoded_bytes;
    return known;
}
cell::TaskResultKey result_key(const cell::TaskClaimRef& claim) {
    return {claim.stream, claim.task, claim.generation, claim.attempt};
}
auto key_order(const cell::TaskResultKey& key) {
    return std::tuple{key.stream.tenant.bytes(), key.stream.stream.bytes(), key.task.bytes(),
                      key.generation.value, key.attempt.value};
}
Result<TaskKnownResult> validate_successor(const cell::TaskInstallSuccessorDiscovery& value,
                                          const TaskRunnerOptions& options,
                                          const cell::TaskResultRecord* expected_record,
                                          std::size_t* frame_bytes = nullptr) {
    const auto& a = value.activation;
    const auto& candidate = a.candidate;
    const TaskInstallSuccessorBinding binding{value.predecessor, candidate.candidate};
    if (!binding.valid() || candidate.created_epoch != candidate.batch.guard.epoch ||
        a.activation_epoch.value <= 0 || a.activated_at.value < 0 ||
        candidate.installed != a.installed_epoch.has_value() ||
        candidate.installed != a.installed_at.has_value() ||
        (a.installed_epoch && a.installed_epoch->value <= 0) ||
        (a.installed_at && a.installed_at->value < 0) ||
        (a.confirmed_at && (!candidate.installed || a.confirmed_at->value < 0)))
        return unexpected(err("cell.invalid_successor_activation"));
    return validate_candidate(candidate, options, expected_record, frame_bytes);
}
bool confirmed_candidate_installation(const cell::TaskResultInstallation& installation,
                                      const cell::CommitBatch& batch) {
    if (installation.observation != cell::TaskResultInstallationObservation::confirmed ||
        !installation.receipt || !installation.evidence ||
        !cell::is_terminal(installation.receipt->state)) return false;
    return cell::validate_retry(*installation.receipt, batch.identity, batch.digest).has_value();
}
} // namespace

TaskResultFlushStats flush_task_result_handoff(TaskRunnerHandoff& handoff,
    cell::TaskResultJournal& journal, cell::OwnerEpoch epoch, std::uint32_t limit) {
    TaskResultFlushStats stats;
    for (auto& known : handoff.known_results) {
        if (known.journal_confirmed) continue;
        if (stats.attempted == limit) break;
        ++stats.attempted;
        try {
            if (!known.journal_record) {
                auto record = result_record(known, epoch);
                if (!record) {
                    ++stats.failed;
                    stats.last_error = record.error();
                    continue;
                }
                known.journal_record = std::move(*record);
            }
            known.journal_record->claim.epoch = epoch;
            auto outcome = journal.retain_result(*known.journal_record);
            if (is_confirmed(outcome)) {
                known.journal_confirmed = true;
                ++stats.confirmed;
            } else {
                ++stats.failed;
                stats.last_error = outcome.error;
            }
        } catch (...) {
            ++stats.failed;
            stats.last_error = err("cell.result_journal_flush_exception");
        }
    }
    return stats;
}

Result<TaskRunner> TaskRunner::open(TaskRunnerOptions options, cell::TaskStore& store,
                                    TaskExecutor& executor, cell::TaskResultJournal* journal,
                                    TaskResultRevalidator* revalidator) {
    if (options.partition.value >= cell::virtual_partition_count) {
        return unexpected(err("cell.invalid_partition", "partition out of range"));
    }
    if (options.owner_epoch.value <= 0) {
        return unexpected(err("cell.invalid_owner_epoch"));
    }
    if (options.journal_required && !journal)
        return unexpected(err("cell.result_journal_required"));
    if (options.candidate_required && !journal)
        return unexpected(err("cell.result_journal_required"));
    auto* candidates = options.candidate_required
        ? dynamic_cast<cell::TaskInstallCandidateStore*>(&store) : nullptr;
    if (options.candidate_required && !candidates)
        return unexpected(err("cell.install_candidate_store_required"));
    if (options.successor_recovery &&
        (!options.journal_required || !options.candidate_required ||
         !dynamic_cast<cell::TaskInstallCandidateLookup*>(&store) ||
         !dynamic_cast<cell::TaskInstallSuccessorRecoveryReader*>(&store) ||
         !dynamic_cast<cell::TaskInstallSuccessorStore*>(&store)))
        return unexpected(err("cell.successor_recovery_required"));
    if (options.max_retained_results_per_pump == 0 ||
        options.max_retained_results_per_pump > max_runner_batch ||
        options.max_claims_per_pump == 0 ||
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
    return TaskRunner(std::move(options), store, executor, journal, revalidator);
}

TaskRunner::TaskRunner(TaskRunnerOptions options, cell::TaskStore& store,
                       TaskExecutor& executor, cell::TaskResultJournal* journal,
                       TaskResultRevalidator* revalidator)
    : options_(std::move(options)), store_(store), executor_(executor),
      journal_(journal),
      candidate_store_(options_.candidate_required
          ? dynamic_cast<cell::TaskInstallCandidateStore*>(&store) : nullptr),
      candidate_lookup_(options_.candidate_required
          ? dynamic_cast<cell::TaskInstallCandidateLookup*>(&store) : nullptr),
      successor_reader_(options_.successor_recovery
          ? dynamic_cast<cell::TaskInstallSuccessorRecoveryReader*>(&store) : nullptr),
      successor_store_(options_.successor_recovery
          ? dynamic_cast<cell::TaskInstallSuccessorStore*>(&store) : nullptr),
      revalidator_(revalidator) {
    if (options_.successor_recovery)
        handled_successors_.reserve(options_.max_in_flight + 2 * options_.max_retained_results_per_pump);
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
    // Recovery takes an active slot by noexcept move after capacity was reserved; a
    // throwing move could lose the exact install candidate mid-hand-off.
    static_assert(std::is_nothrow_move_constructible_v<ActiveDispatch>);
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
    handled_successors_.clear();
    retry_pending_installs(stats);
    if (stats.last_error.code == "cell.stale_owner") return stats;
    process_completions(now, stats);
    if (stats.last_error.code == "cell.stale_owner") return stats;
    scan_install_candidates(stats);
    if (stats.last_error.code == "cell.stale_owner") return stats;
    if (successor_reader_ && !quiesced_) {
        scan_successors(stats);
        if (stats.last_error.code == "cell.stale_owner") return stats;
    }
    scan_retained_results(stats);
    if (stats.last_error.code == "cell.stale_owner") return stats;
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
        if (active.pending_result || active.result_retained || now < active.claim.claim_until) continue;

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
            if (recovered.error().code == "cell.result_retained")
                active_[index].result_retained = true;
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
        if (active != active_.end() && (active->pending_result || active->result_retained)) continue;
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
            if (recovered.error().code == "cell.result_retained" && active != active_.end())
                active->result_retained = true;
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

void TaskRunner::finish_candidate(std::size_t index, TaskPumpStats& stats) {
    auto& active = active_[index];
    if (active.pending_result->kind == TaskCompletion::Kind::delivered) ++stats.completed;
    else ++stats.rejected;
    release_candidate(index, claim_ref(active.claim));
}

void TaskRunner::release_candidate(std::size_t index, const cell::TaskClaimRef& ref) noexcept {
    static_assert(std::is_nothrow_move_assignable_v<ActiveDispatch>);
    static_assert(std::is_nothrow_move_assignable_v<PendingRecovery>);
    executor_.request_cancel(ref.stream, ref.task, ref.generation);
    pending_recoveries_.erase(std::remove_if(pending_recoveries_.begin(),
        pending_recoveries_.end(), [&](const auto& pending) {
            return same_result(ref, pending.claim);
        }), pending_recoveries_.end());
    erase_active(index);
}

bool TaskRunner::install_pending(std::size_t index, TaskPumpStats& stats,
                                  bool fresh_confirmation, bool fresh_proposal) {
    auto& active = active_[index];
    if (!active.pending_result) return false;
    if (active.discovering_successor)
        return discover_successor(index, stats) != DiscoveryResult::pending;
    if (active.successor_binding) return install_successor(index, stats);

    if (options_.candidate_required && !active.pending_install_confirmation &&
        !active.requires_revalidation) {
        // OLYC v1 already durably carries this exact batch across owned handoff.
        // Cache before any journal/candidate/install call; never use the direct path
        // for a journal-managed production result when candidate mode is enabled.
        active.pending_install_confirmation = active.pending_result->result;
    }

    if (options_.candidate_required) {
        if (!candidate_store_ || !journal_) {
            ++stats.errors;
            stats.last_error = err("cell.install_candidate_store_required");
            return false;
        }
        if (!active.pending_install_confirmation) {
            // Only journal recovery with authoritative lookup may create a fresh batch.
            // A missing batch alone never proves a previous write did not commit.
            return false;
        }
        if (!active.journal_record) {
            auto record = result_record(TaskKnownResult{active.claim, active.intent,
                                                        *active.pending_result, std::nullopt, false,
                                                        std::nullopt, false},
                                        options_.owner_epoch);
            if (!record) {
                ++stats.errors;
                ++stats.journal_retried;
                stats.last_error = record.error();
                return false;
            }
            active.journal_record = std::move(*record);
        }
        if (!active.journal_confirmed) {
            auto retained = journal_->retain_result(*active.journal_record);
            if (!is_confirmed(retained)) {
                ++stats.errors;
                ++stats.journal_retried;
                stats.last_error = retained.error;
                return false;
            }
            active.journal_confirmed = true;
            ++stats.journal_retained;
        }

        const auto& batch = *active.pending_install_confirmation;
        auto original = validate_result_record(*active.journal_record, options_);
        if (!original) {
            ++stats.errors;
            stats.last_error = original.error();
            return false;
        }
        auto valid = validate_result_scope(batch, original->completion.result, options_, false);
        if (!valid) {
            ++stats.errors;
            stats.last_error = valid.error();
            return false;
        }
        const cell::TaskResultKey key{active.journal_record->claim.stream,
            active.journal_record->claim.task, active.journal_record->claim.generation,
            active.journal_record->claim.attempt};
        auto expected = cell::install_candidate_ref(key, batch);
        if (!expected) {
            ++stats.errors;
            stats.last_error = expected.error();
            return false;
        }
        if (!active.candidate_retained && !active.candidate_installed) {
            auto retained = candidate_store_->retain_candidate(*active.journal_record, batch);
            // This permission exists only on the stack that just generated a proposal.
            // UNKNOWN, exceptions, prior pumps and owned handoff never inherit it.
            if (fresh_proposal && candidate_lookup_ &&
                retained.boundary.observation == cell::TaskBoundaryObservation::not_committed &&
                retained.boundary.error.code == "cell.candidate_conflict") {
                const cell::TaskResultInstallationRequest lookup{*active.journal_record,
                    original->completion.result.identity, original->completion.result.digest};
                auto winner = candidate_lookup_->lookup_candidate(lookup);
                if (!winner) {
                    ++stats.errors;
                    stats.last_error = winner.error();
                    return false;
                }
                if (*winner) {
                    auto checked = validate_candidate(**winner, options_, &*active.journal_record);
                    if (!checked) {
                        ++stats.errors;
                        stats.last_error = checked.error();
                        return false;
                    }
                    // outcome.candidate describes our proposal, never the stored winner.
                    active.pending_install_confirmation = std::move((**winner).batch);
                    active.candidate_retained = true;
                    active.candidate_installed = (**winner).installed;
                    return install_pending(index, stats);
                }
            }
            if (!retained.candidate || *retained.candidate != *expected ||
                !is_confirmed(retained.boundary)) {
                ++stats.errors;
                ++stats.install_retried;
                stats.last_error = retained.boundary.error.code.empty()
                    ? err("cell.invalid_install_candidate") : retained.boundary.error;
                return false;
            }
            active.candidate_retained = true;
        }

        const cell::TaskInstallCandidateRequest request{*active.journal_record, *expected};
        // A historical guard cannot authorize a first install. Keep the exact root
        // and check for an earlier commit under the current journal claim's epoch.
        if (!active.candidate_installed && batch.guard.epoch == options_.owner_epoch) {
            auto installed = candidate_store_->install_candidate(request);
            if (!std::holds_alternative<cell::ConfirmedReceipt>(installed)) {
                if (auto* unknown = std::get_if<cell::UnknownCommit>(&installed)) {
                    stats.last_error = unknown->observation_error;
                } else {
                    stats.last_error = std::get<cell::NotCommitted>(installed).reason;
                }
                ++stats.install_retried;
                return false; // exact pending batch/ref stay owned for the same retry
            }
            active.candidate_installed = true;
        }
        auto confirmed = candidate_store_->confirm_candidate(request);
        if (!confirmed) {
            ++stats.errors;
            ++stats.install_retried;
            stats.last_error = confirmed.error();
            return false;
        }
        if (!confirmed_candidate_installation(*confirmed, batch)) {
            ++stats.install_retried;
            stats.last_error = confirmed->reason.code.empty()
                ? err("cell.install_candidate_unconfirmed") : confirmed->reason;
            return false;
        }

        finish_candidate(index, stats);
        return true;
    }

    if (active.pending_install_confirmation) {
        // Reconcile the exact fresh command, including authentication/digest/guard,
        // even when its successful commit removed the outstanding journal record.
        auto outcome = store_.install_result(*active.pending_install_confirmation,
                                             active.claim.task.id, active.claim.generation);
        if (std::holds_alternative<cell::ConfirmedReceipt>(outcome)) {
            ++stats.revalidated;
            if (active.pending_result->kind == TaskCompletion::Kind::delivered) ++stats.completed;
            else ++stats.rejected;
            const auto ref = claim_ref(active.claim);
            executor_.request_cancel(ref.stream, ref.task, ref.generation);
            pending_recoveries_.erase(std::remove_if(pending_recoveries_.begin(),
                pending_recoveries_.end(), [&](const auto& pending) {
                    return same_result(ref, pending.claim);
                }), pending_recoveries_.end());
            erase_active(index);
            return true;
        }
        if (auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
            stats.last_error = unknown->observation_error;
        } else {
            stats.last_error = std::get<cell::NotCommitted>(outcome).reason;
            // An initial positive noncommit allows another business revalidation.
            // Once any observation is unknown, keep this exact command until confirmed.
            if (fresh_confirmation) active.pending_install_confirmation.reset();
        }
        ++stats.install_retried;
        return false;
    }
    // Recovered evidence carries the ORIGINAL, stale guard. Only the explicit
    // revalidator may turn it into an installable batch; never install it directly.
    if (active.requires_revalidation) return false;
    if (journal_ && !active.journal_confirmed) {
        if (!active.journal_record) {
            auto record = result_record(TaskKnownResult{active.claim, active.intent,
                                                        *active.pending_result, std::nullopt, false,
                                                        std::nullopt, false},
                                        options_.owner_epoch);
            if (!record) {
                ++stats.errors;
                ++stats.journal_retried;
                stats.last_error = record.error();
                return false;
            }
            active.journal_record = std::move(*record);
        }
        auto retained = journal_->retain_result(*active.journal_record);
        if (!is_confirmed(retained)) {
            ++stats.errors;
            ++stats.journal_retried;
            stats.last_error = retained.error;
            return false;
        }
        active.journal_confirmed = true;
        ++stats.journal_retained;
    }
    auto outcome = store_.install_result(active.pending_result->result,
                                         active.claim.task.id, active.claim.generation);
    if (std::holds_alternative<cell::ConfirmedReceipt>(outcome)) {
        if (active.pending_result->kind == TaskCompletion::Kind::delivered) ++stats.completed;
        else ++stats.rejected;
        erase_active(index);
        return true;
    }
    if (auto* unknown = std::get_if<cell::UnknownCommit>(&outcome)) {
        stats.last_error = unknown->observation_error;
    } else {
        const auto& reason = std::get<cell::NotCommitted>(outcome).reason;
        stats.last_error = reason;
        if (!journal_ && (reason.code == "cell.stale_generation" ||
            reason.code == "cell.task_missing" || reason.code == "cell.task_not_installable")) {
            ++stats.late_fenced;
            erase_active(index);
            return true;
        }
    }
    ++stats.install_retried; // original guard is never rewritten
    return false;
}

void TaskRunner::retry_pending_installs(TaskPumpStats& stats) {
    for (std::size_t index = 0; index < active_.size();) {
        const auto& active = active_[index];
        if (active.successor_binding || active.discovering_successor)
            handled_successors_.push_back(active.journal_record->claim);
        if (!install_pending(index, stats)) ++index;
        if (stats.last_error.code == "cell.stale_owner") return;
    }
}

void TaskRunner::bind_successor(ActiveDispatch& active,
                                cell::TaskInstallSuccessorDiscovery&& value) noexcept {
    auto& candidate = value.activation.candidate;
    active.successor_binding = TaskInstallSuccessorBinding{value.predecessor, candidate.candidate};
    active.pending_install_confirmation = std::move(candidate.batch);
    active.candidate_installed = candidate.installed;
    active.discovering_successor = false;
}

TaskRunner::DiscoveryResult TaskRunner::discover_successor(std::size_t index, TaskPumpStats& stats) {
    auto& active = active_[index];
    const auto& original = active.pending_result->result;
    auto found = successor_reader_->discover_successor_activation(
        {*active.journal_record, original.identity, original.digest});
    if (!found) {
        ++stats.errors;
        stats.last_error = found.error();
        return DiscoveryResult::pending;
    }
    if (!*found) {
        // This slot is exclusively for discovery of an unowned, prevented journal.
        // No batch has ever been attempted. The original is still durably outstanding.
        erase_active(index);
        return DiscoveryResult::absent;
    }
    auto checked = validate_successor(**found, options_, &*active.journal_record);
    if (!checked) {
        ++stats.errors;
        stats.last_error = checked.error();
        return DiscoveryResult::pending;
    }
    bind_successor(active, std::move(**found));
    return install_successor(index, stats) ? DiscoveryResult::confirmed : DiscoveryResult::pending;
}

bool TaskRunner::install_successor(std::size_t index, TaskPumpStats& stats) {
    auto& active = active_[index];
    const auto& binding = *active.successor_binding;
    const auto& batch = *active.pending_install_confirmation;
    const cell::TaskInstallSuccessorRequest request{*active.journal_record,
        binding.predecessor, binding.successor};
    // A historical guard cannot authorize a first install in this epoch. Do not
    // mistake that permanent guard mismatch for loss of the CURRENT partition.
    if (!active.candidate_installed && batch.guard.epoch == options_.owner_epoch) {
        auto outcome = successor_store_->install_successor(request);
        if (std::holds_alternative<cell::ConfirmedReceipt>(outcome)) {
            active.candidate_installed = true;
        } else {
            if (auto* unknown = std::get_if<cell::UnknownCommit>(&outcome))
                stats.last_error = unknown->observation_error;
            else
                stats.last_error = std::get<cell::NotCommitted>(outcome).reason;
            if (stats.last_error.code == "cell.stale_owner") {
                ++stats.install_retried;
                return false;
            }
            // Even a definite failure of THIS write cannot exclude a previous
            // commit. Ask for positive proof under the same binding in either case.
        }
    }
    auto proof = successor_store_->confirm_successor(request);
    if (!proof) {
        ++stats.errors;
        ++stats.install_retried;
        stats.last_error = proof.error();
        return false;
    }
    if (!confirmed_candidate_installation(*proof, batch) ||
        !proof->receipt->terminal_at || !proof->receipt->result_version ||
        proof->receipt->reconciliation_pending || proof->receipt->state != batch.terminal_state ||
        proof->receipt->result_code != batch.result_code || proof->receipt->result != batch.result) {
        ++stats.install_retried;
        stats.last_error = proof->reason.code.empty()
            ? err("cell.successor_installation_unproven") : proof->reason;
        return false;
    }
    finish_candidate(index, stats);
    return true;
}

void TaskRunner::scan_successors(TaskPumpStats& stats) {
    auto page = successor_reader_->scan_successor_activations(options_.partition,
        options_.owner_epoch, options_.max_retained_results_per_pump, successor_cursor_);
    if (!page) {
        ++stats.errors;
        stats.last_error = page.error();
        return;
    }
    const auto invalid_page = [&] {
        ++stats.errors;
        stats.last_error = err("cell.invalid_successor_page");
    };
    if (page->activations.size() > options_.max_retained_results_per_pump ||
        page->activations.empty() == page->next.has_value()) return invalid_page();
    if (page->activations.empty()) {
        successor_cursor_.reset();
        return;
    }

    // Validate the entire page before writing. Keep decoded originals for adoption.
    std::vector<TaskKnownResult> originals;
    originals.reserve(page->activations.size());
    auto previous = successor_cursor_;
    std::size_t total = 0;
    for (const auto& value : page->activations) {
        const auto& record = value.activation.candidate.record;
        const auto key = result_key(record.claim);
        if (value.activation.confirmed_at || (previous && key_order(key) <= key_order(*previous)))
            return invalid_page();
        std::size_t frame_bytes = 0;
        auto known = validate_successor(value, options_, nullptr, &frame_bytes);
        if (!known) {
            ++stats.errors;
            stats.last_error = known.error();
            return;
        }
        total += record.payload.size() + frame_bytes;
        if (!originals.empty() && total > cell::max_task_result_payload_bytes) return invalid_page();
        originals.push_back(std::move(*known));
        previous = key;
    }
    if (key_order(*page->next) != key_order(*previous)) return invalid_page();
    successor_cursor_ = page->next;
    for (std::size_t i = 0; i < originals.size(); ++i) {
        auto& value = page->activations[i];
        auto& record = value.activation.candidate.record;
        const bool retried = std::any_of(handled_successors_.begin(), handled_successors_.end(),
            [&](const auto& ref) { return same_result(record.claim, ref); });
        if (!retried) handled_successors_.push_back(record.claim);
        ++stats.retained_scanned;
        ++stats.retained_outstanding;
        const auto local = std::find_if(active_.begin(), active_.end(), [&](const auto& item) {
            return same_result(record.claim, claim_ref(item.claim));
        });
        if (local != active_.end()) {
            // No takeover of an existing dispatch, journal or fixed root. A matching
            // successor already had its retry at the start of this pump.
            local->result_retained = true;
            if ((local->journal_record && !same_evidence(*local->journal_record, record)) ||
                (local->successor_binding &&
                 (local->successor_binding->predecessor != value.predecessor ||
                  local->successor_binding->successor != value.activation.candidate.candidate))) {
                ++stats.errors;
                stats.last_error = err("cell.result_conflict");
            }
            continue;
        }
        if (retried) {
            --stats.retained_outstanding;
            continue;
        }
        if (active_.size() >= options_.max_in_flight) {
            ++stats.overload;
            continue;
        }
        ActiveDispatch recovered;
        recovered.claim = std::move(originals[i].claim);
        recovered.intent = std::move(originals[i].intent);
        recovered.pending_result = std::move(originals[i].completion);
        recovered.journal_record = std::move(record);
        recovered.journal_confirmed = true;
        recovered.result_retained = true;
        recovered.requires_revalidation = true;
        bind_successor(recovered, std::move(value));
        active_.push_back(std::move(recovered));
        if (install_successor(active_.size() - 1, stats)) --stats.retained_outstanding;
        if (stats.last_error.code == "cell.stale_owner") return;
    }
}

void TaskRunner::scan_install_candidates(TaskPumpStats& stats) {
    if (!options_.candidate_required || !journal_ || !candidate_store_) return;
    auto page = candidate_store_->scan_candidates(options_.partition, options_.owner_epoch,
        options_.max_retained_results_per_pump, candidate_cursor_);
    if (!page) {
        ++stats.errors;
        stats.last_error = page.error();
        return;
    }
    if (page->candidates.size() > options_.max_retained_results_per_pump) {
        ++stats.errors;
        stats.last_error = err("cell.invalid_install_candidate_page");
        return;
    }

    std::size_t page_bytes = 0;
    for (std::size_t i = 0; i < page->candidates.size(); ++i) {
        const auto& candidate = page->candidates[i];
        std::size_t frame_bytes = 0;
        auto known = validate_candidate(candidate, options_, nullptr, &frame_bytes);
        if (!known) {
            ++stats.errors;
            stats.last_error = known.error();
            return;
        }
        const auto combined = candidate.record.payload.size() + frame_bytes;
        if (combined > cell::max_task_result_payload_bytes +
                           cell::max_commit_batch_payload_bytes ||
            (i != 0 && (combined > cell::max_task_result_payload_bytes ||
                        page_bytes > cell::max_task_result_payload_bytes - combined))) {
            ++stats.errors;
            stats.last_error = err("cell.invalid_install_candidate_page");
            return;
        }
        page_bytes += combined;
    }

    // The port may return a short page because the byte budget cut it off. Keep a
    // keyset cursor at its final returned key; an extra empty page, not a short page,
    // ends and wraps the bounded sweep.
    if (page->candidates.empty()) {
        candidate_cursor_.reset();
    } else if (page->next) {
        candidate_cursor_ = page->next;
    } else {
        const auto& last = page->candidates.back().record.claim;
        candidate_cursor_ = cell::TaskResultKey{last.stream, last.task, last.generation,
                                                last.attempt};
    }

    for (auto& candidate : page->candidates) {
        ++stats.retained_scanned;
        ++stats.retained_outstanding;
        auto known = decode_task_known_result(candidate.record.payload);
        if (!known) { // validated above; retain defensive failure semantics
            ++stats.errors;
            stats.last_error = known.error();
            continue;
        }
        auto local = std::find_if(active_.begin(), active_.end(), [&](const auto& item) {
            return same_result(candidate.record.claim, claim_ref(item.claim));
        });
        if (local == active_.end() && active_.size() >= options_.max_in_flight) {
            ++stats.overload;
            continue;
        }
        if (local == active_.end()) {
            ActiveDispatch recovered;
            recovered.claim = std::move(known->claim);
            recovered.intent = std::move(known->intent);
            recovered.pending_result = std::move(known->completion);
            recovered.journal_record = std::move(candidate.record);
            recovered.journal_confirmed = true;
            recovered.result_retained = true;
            recovered.requires_revalidation = true;
            recovered.pending_install_confirmation = std::move(candidate.batch);
            recovered.candidate_installed = candidate.installed;
            recovered.candidate_retained = true;
            active_.push_back(std::move(recovered));
            local = std::prev(active_.end());
        } else {
            if (local->successor_binding || local->discovering_successor) continue;
            if (local->journal_record &&
                !same_evidence(*local->journal_record, candidate.record)) {
                ++stats.errors;
                stats.last_error = err("cell.result_conflict");
                continue;
            }
            if (local->pending_install_confirmation) {
                auto existing = cell::encode_commit_batch(*local->pending_install_confirmation);
                auto scanned = cell::encode_commit_batch(candidate.batch);
                if (!existing || !scanned || *existing != *scanned) {
                    ++stats.errors;
                    stats.last_error = (!existing || !scanned)
                        ? err("cell.invalid_install_candidate")
                        : err("cell.install_candidate_conflict");
                    continue; // never replace an already-owned exact batch
                }
            }
            local->journal_record = std::move(candidate.record);
            local->journal_confirmed = true;
            local->result_retained = true;
            local->pending_result = std::move(known->completion);
            if (!local->pending_install_confirmation)
                local->pending_install_confirmation = std::move(candidate.batch);
            local->requires_revalidation = true;
            local->candidate_installed = local->candidate_installed || candidate.installed;
            local->candidate_retained = true;
        }
        const auto index = static_cast<std::size_t>(local - active_.begin());
        if (install_pending(index, stats)) --stats.retained_outstanding;
        if (stats.last_error.code == "cell.stale_owner") return;
    }
}

void TaskRunner::scan_retained_results(TaskPumpStats& stats) {
    // Legacy candidate stores remain blocked: a bounded scan cannot prove absence.
    if (!journal_ || quiesced_ || (options_.candidate_required && !candidate_lookup_)) return;
    auto page = journal_->scan_retained_results(options_.partition, options_.owner_epoch,
        options_.max_retained_results_per_pump, result_cursor_);
    if (!page) {
        ++stats.errors;
        stats.last_error = page.error();
        return;
    }
    if (page->records.size() > options_.max_retained_results_per_pump) {
        ++stats.errors;
        stats.last_error = err("cell.invalid_result_page");
        return;
    }
    std::size_t page_bytes = 0;
    for (const auto& record : page->records) {
        if (record.payload.size() > cell::max_task_result_payload_bytes - page_bytes) {
            ++stats.errors;
            stats.last_error = err("cell.invalid_result_page");
            return;
        }
        page_bytes += record.payload.size();
    }
    result_cursor_ = page->next;
    for (auto& record : page->records) {
        if (std::any_of(handled_successors_.begin(), handled_successors_.end(),
                [&](const auto& ref) { return same_result(record.claim, ref); })) continue;
        ++stats.retained_scanned;
        ++stats.retained_outstanding;
        auto known = validate_result_record(record, options_);
        if (!known) {
            ++stats.errors;
            stats.last_error = known.error();
            continue;
        }
        auto local = std::find_if(active_.begin(), active_.end(), [&](const auto& item) {
            return same_result(record.claim, claim_ref(item.claim));
        });
        if (local != active_.end() && local->journal_record &&
            !same_evidence(*local->journal_record, record)) {
            ++stats.errors;
            stats.last_error = err("cell.result_conflict");
            continue;
        }
        if (local != active_.end()) local->result_retained = true;
        if (local != active_.end() && (local->discovering_successor || local->pending_install_confirmation ||
            (local->pending_result && !local->journal_confirmed))) continue;
        if (options_.candidate_required) {
            std::optional<Result<std::optional<cell::TaskInstallCandidate>>> lookup_result;
            if (local == active_.end()) {
                if (active_.size() >= options_.max_in_flight) {
                    ++stats.overload;
                    continue;
                }
                // Only an unowned journal scan may leave an authoritative never-install
                // result durable without taking a slot. Absence and all other errors
                // still take ownership before revalidation, writes or error handling.
                const auto take_ownership = [&] {
                    ActiveDispatch recovered;
                    recovered.claim = std::move(known->claim);
                    recovered.intent = std::move(known->intent);
                    recovered.pending_result = std::move(known->completion);
                    recovered.journal_record = std::move(record);
                    recovered.journal_confirmed = true;
                    recovered.result_retained = true;
                    recovered.requires_revalidation = true;
                    active_.push_back(std::move(recovered));
                    local = std::prev(active_.end());
                };
                try {
                    const auto& original = known->completion.result;
                    const cell::TaskResultInstallationRequest request{record,
                        original.identity, original.digest};
                    lookup_result.emplace(candidate_lookup_->lookup_candidate(request));
                } catch (...) {
                    // Preserve the prior handoff contract even if this read throws.
                    take_ownership();
                    throw;
                }
                if (!*lookup_result &&
                    lookup_result->error().code == "cell.candidate_never_install") {
                    if (successor_reader_) {
                        take_ownership();
                        local->discovering_successor = true;
                        handled_successors_.push_back(local->journal_record->claim);
                        if (discover_successor(active_.size() - 1, stats) == DiscoveryResult::confirmed)
                            --stats.retained_outstanding;
                        if (stats.last_error.code == "cell.stale_owner") return;
                    } else {
                        ++stats.errors;
                        stats.last_error = lookup_result->error();
                    }
                    continue;
                }
                take_ownership();
            } else {
                if (!local->journal_record) local->journal_record = std::move(record);
                if (!local->pending_result) local->pending_result = std::move(known->completion);
                local->journal_confirmed = true;
                local->requires_revalidation = true;
            }
            const auto index = static_cast<std::size_t>(local - active_.begin());
            const auto& original = local->pending_result->result;
            if (!lookup_result) {
                const cell::TaskResultInstallationRequest request{*local->journal_record,
                    original.identity, original.digest};
                lookup_result.emplace(candidate_lookup_->lookup_candidate(request));
            }
            auto& found = *lookup_result;
            if (!found) {
                ++stats.errors;
                stats.last_error = found.error();
                if (stats.last_error.code == "cell.stale_owner") return;
                continue; // errors are never absence and never authorize revalidation
            }
            bool fresh_proposal = false;
            if (*found) {
                auto checked = validate_candidate(**found, options_, &*local->journal_record);
                if (!checked) {
                    ++stats.errors;
                    stats.last_error = checked.error();
                    continue;
                }
                local->pending_install_confirmation = std::move((**found).batch);
                local->candidate_installed = (**found).installed;
                local->candidate_retained = true;
            } else {
                if (!revalidator_) continue;
                TaskKnownResult evidence{local->claim, local->intent, *local->pending_result,
                    local->journal_record, true, std::nullopt, true};
                auto batch = revalidator_->revalidate(evidence);
                if (!batch) {
                    ++stats.errors;
                    stats.last_error = batch.error();
                    if (stats.last_error.code == "cell.stale_owner") return;
                    continue;
                }
                if (!*batch) continue;
                auto valid = validate_result_batch(**batch, original, options_, true);
                if (!valid) {
                    ++stats.errors;
                    stats.last_error = valid.error();
                    continue;
                }
                // Exact evidence and fresh bytes have a bounded owner before any write.
                local->pending_install_confirmation = std::move(**batch);
                fresh_proposal = true;
                ++stats.revalidated;
            }
            if (install_pending(index, stats, false, fresh_proposal))
                --stats.retained_outstanding;
            if (stats.last_error.code == "cell.stale_owner") return;
            continue;
        }
        if (!revalidator_) continue;
        if (local == active_.end() && active_.size() >= options_.max_in_flight) {
            // A revalidation candidate must have a bounded owner before it may commit.
            // Leave the outstanding evidence in place for a later sweep instead of
            // calling the business callback and then dropping its result on the floor.
            ++stats.overload;
            continue;
        }
        auto batch = revalidator_->revalidate(*known);
        if (!batch) {
            ++stats.errors;
            stats.last_error = batch.error();
            if (stats.last_error.code == "cell.stale_owner") return;
            continue;
        }
        if (!*batch) continue;
        const auto& fresh = **batch;
        auto valid = validate_result_batch(fresh, known->completion.result, options_, true);
        if (!valid) {
            ++stats.errors;
            stats.last_error = valid.error();
            continue;
        }
        if (local != active_.end()) {
            // Keep the original completion and immutable evidence alongside the fresh
            // installation command. Cache BEFORE the adapter may commit or throw.
            if (!local->journal_record) local->journal_record = std::move(record);
            if (!local->pending_result) local->pending_result = std::move(known->completion);
            local->journal_confirmed = true;
            local->pending_install_confirmation = std::move(**batch);
            if (install_pending(static_cast<std::size_t>(local - active_.begin()), stats, true))
                --stats.retained_outstanding;
            if (stats.last_error.code == "cell.stale_owner") return;
            continue;
        }
        // No local slot: take ownership of the recovered evidence AND the exact fresh
        // candidate BEFORE the adapter may commit or throw, then reuse the same bounded
        // retry/handoff path as a locally produced result. Losing this state on an
        // UnknownCommit would let the same-command install vanish from the outstanding
        // scan without any evidence left to confirm it.
        ActiveDispatch recovered;
        recovered.claim = std::move(known->claim);
        recovered.intent = std::move(known->intent);
        recovered.pending_result = std::move(known->completion);
        recovered.journal_record = std::move(record);
        recovered.journal_confirmed = true;
        recovered.result_retained = true;
        recovered.requires_revalidation = true;
        recovered.pending_install_confirmation = std::move(**batch);
        active_.push_back(std::move(recovered));
        if (install_pending(active_.size() - 1, stats, true)) --stats.retained_outstanding;
        if (stats.last_error.code == "cell.stale_owner") return;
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
                install_pending(index, stats);
                if (stats.last_error.code == "cell.stale_owner") return;
                break;
            }
            case TaskCompletion::Kind::retryable: {
                auto& active = active_[index];
                if (active.result_retained) break;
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
        if (active_[index].pending_result || active_[index].result_retained ||
            !active_[index].cancel_deadline ||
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
    ActiveDispatch retained{claim, std::move(initial_intent), 0, std::nullopt,
                            std::nullopt, std::nullopt, false, false, std::nullopt, false};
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
        install_pending(active_.size() - 1, stats);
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
    if (active_[index].result_retained) return;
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

TaskKnownResult TaskRunner::move_known_result(ActiveDispatch& item) noexcept {
    return {std::move(item.claim), std::move(item.intent), std::move(*item.pending_result),
            std::move(item.journal_record), item.journal_confirmed,
            std::move(item.pending_install_confirmation), item.requires_revalidation,
            std::move(item.successor_binding)};
}

Result<TaskKnownResult> TaskRunner::take_prevented_root(
    const cell::TaskResultKey& key, const cell::InstallCandidateRef& expected) {
    auto* reader = options_.successor_recovery
        ? dynamic_cast<cell::TaskInstallCandidateResolutionReader*>(&store_) : nullptr;
    if (!reader) return unexpected(err("cell.root_resolution_required"));
    const cell::TaskClaimRef ref{key.task, key.stream, options_.owner_epoch, key.generation, key.attempt};
    auto item = std::find_if(active_.begin(), active_.end(), [&](const auto& active) {
        return same_result(ref, claim_ref(active.claim));
    });
    if (item == active_.end() || !item->pending_result || !item->journal_confirmed ||
        !item->journal_record || !item->pending_install_confirmation || item->candidate_installed ||
        item->discovering_successor || item->successor_binding ||
        !same_result(ref, item->journal_record->claim) || item->journal_record->claim.epoch != ref.epoch)
        return unexpected(err("cell.root_not_transferable"));

    const auto& batch = *item->pending_install_confirmation;
    auto candidate = cell::install_candidate_ref(key, batch);
    if (!candidate) return unexpected(candidate.error());
    if (*candidate != expected) return unexpected(err("cell.candidate_conflict"));
    try {
        auto proof = reader->resolve_candidate({*item->journal_record, batch.identity, batch.digest}, expected);
        if (!proof) return unexpected(err("cell.root_resolution_failed"));
        if (proof->kind != cell::TaskInstallCandidateResolutionKind::root_prevented ||
            proof->candidate != expected || proof->installation)
            return unexpected(err("cell.root_prevention_unproven"));
    } catch (...) {
        return unexpected(err("cell.root_resolution_exception"));
    }

    // All allocations and fallible operations precede the destructive transfer.
    static_assert(std::is_nothrow_move_constructible_v<Result<TaskKnownResult>>);
    static_assert(std::is_nothrow_move_assignable_v<TaskKnownResult>);
    TaskKnownResult empty;
    Result<TaskKnownResult> transferred{std::move(empty)};
    *transferred = move_known_result(*item);
    release_candidate(static_cast<std::size_t>(item - active_.begin()), ref);
    return transferred;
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
        if (item.pending_result) handoff_.known_results.push_back(move_known_result(item));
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
