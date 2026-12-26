// OLY · app: bounded autonomy executor worker (F5++++++).
#include "oly/app/autonomy_worker.hpp"

#include "oly/cell_svc/text_task.hpp"
#include "oly/core/ulid.hpp"
#include "oly/log/log.hpp"
#include "oly/memory/scoped_memory.hpp"
#include "oly/memory/memory_context.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

namespace oly::app {
namespace {

constexpr std::int64_t min_autonomy_interval_ms = 1;
constexpr std::int64_t max_autonomy_interval_ms = 3600000;
constexpr std::uint32_t max_autonomy_sessions_per_tick = 64;

namespace d = oly::director;
namespace sl = oly::timeline;

Error invalid_option(const char* field, const char* detail) {
    return err("autonomy.invalid_options",
               std::string{"autonomy worker "} + field + " " + detail);
}

std::string sanitize_error_code(std::string_view raw) {
    std::string out;
    out.reserve(std::min<std::size_t>(raw.size(), d::max_director_autonomy_error_chars));
    for (const char c : raw) {
        if (out.size() >= d::max_director_autonomy_error_chars) break;
        const auto byte = static_cast<unsigned char>(c);
        out.push_back(byte >= 0x20 && byte <= 0x7E ? c : '_');
    }
    if (out.empty()) out = "not_committed";
    return out;
}

std::string receipt_failure_code(const cell::Receipt& receipt) {
    if (!receipt.result_code.empty()) return receipt.result_code;
    switch (receipt.state) {
    case cell::CommandState::denied: return "denied";
    case cell::CommandState::cancelled: return "cancelled";
    case cell::CommandState::failed: return "failed";
    default: return "not_committed";
    }
}

// Per-session stream eligibility failures (missing stream, stream ACL/lifecycle or a
// different text-task partition) are a property of that lineage node, not a broken
// executor: skipping them keeps autonomous sessions progressing and never marks the
// server itself unready. Actor/world-level director errors are deliberately absent.
bool session_ineligible_code(std::string_view code) {
    return code == "cell.stream_missing" || code == "cell.permission_denied" ||
           code == "cell.lifecycle_denied" ||
           code == "cell.text_task_partition_mismatch" || code == "cell.invalid_text_task";
}

std::string sanitize_machine_code(std::string_view raw) {
    std::string out = sanitize_error_code(raw);
    // Bounded lowercase/dotted codes are nicer to operators than sanitized sentences;
    // unknown shapes collapse to one stable token.
    for (const char c : out) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            return "not_committed";
        }
    }
    return out;
}

enum class CasStatus { saved, conflict, unknown, failed };
enum class MemoryWriteStatus { remembered, skipped, rejected, failed };

// Deterministic memory write rejections are request/terminal-state answers that cannot
// change on retry; every other non-unavailable error stays retryable so a step output is
// never acknowledged and dropped because of a transient memory failure.
bool deterministic_memory_write_rejection(std::string_view code) {
    return code == "memory.invalid_command" || code == "memory.invalid_scope" ||
           code == "memory.invalid_identity" || code == "memory.invalid_memory" ||
           code == "memory.invalid_revision" || code == "memory.invalid_kind" ||
           code == "memory.invalid_content" || code == "memory.invalid_text" ||
           code == "memory.invalid_structure" || code == "memory.invalid_time" ||
           code == "memory.invalid_confidence" || code == "memory.invalid_importance" ||
           code == "memory.invalid_decay" || code == "memory.invalid_source_seq" ||
           code == "memory.invalid_inducer" || code == "memory.invalid_options" ||
           code == "memory.forgotten_terminal" || code == "memory.revision_conflict" ||
           code == "memory.revision_exhausted" || code == "memory.identity_conflict";
}

void count_cas_failure(CasStatus status, AutonomyTickResult& result) {
    if (status == CasStatus::conflict) {
        ++result.skipped;
    } else if (status == CasStatus::unknown) {
        ++result.unknown;
    } else {
        ++result.failed;
    }
}

CasStatus cas_save(cell_svc::CellService& service, const AutonomyWorkerOptions& options,
                   const d::DirectorTurnScope& ledger, const d::DirectorAutonomyRun& current,
                   d::DirectorAutonomyRun next, d::DirectorAutonomyRun& saved_out) {
    cell_svc::SaveDirectorAutonomyRunCommand command;
    command.scope = ledger.scope;
    command.session = ledger.session;
    command.expected_revision = current.revision;
    next.ledger_scope = ledger;
    command.next = std::move(next);
    command.actor = options.actor;
    auto saved = service.save_director_autonomy_run(command);
    if (!saved) {
        if (saved.error().code == "director.autonomy_conflict") return CasStatus::conflict;
        if (saved.error().code == "director.commit_unknown") return CasStatus::unknown;
        return CasStatus::failed;
    }
    saved_out = std::move(*saved);
    return CasStatus::saved;
}

} // namespace

const char* autonomy_alert_code(const AutonomyTickResult& result) noexcept {
    if (result.scan_failed) return "autonomy.scan_failed";
    if (result.failed > 0) return "autonomy.action_failed";
    if (result.unknown > 0) return "autonomy.unknown";
    if (result.steps_failed > 0) return "autonomy.step_failed";
    return nullptr;
}

const char* autonomy_memory_visibility_name(AutonomyMemoryVisibility v) noexcept {
    switch (v) {
    case AutonomyMemoryVisibility::exact_session: return "exact_session";
    case AutonomyMemoryVisibility::lineage_chain: return "lineage_chain";
    case AutonomyMemoryVisibility::persona_sessions: return "persona_sessions";
    }
    return "exact_session";
}

std::optional<AutonomyMemoryVisibility> autonomy_memory_visibility_from_name(
    std::string_view name) noexcept {
    if (name == "exact_session") return AutonomyMemoryVisibility::exact_session;
    if (name == "lineage_chain") return AutonomyMemoryVisibility::lineage_chain;
    if (name == "persona_sessions") return AutonomyMemoryVisibility::persona_sessions;
    return std::nullopt;
}

const char* autonomy_memory_context_mode_name(AutonomyMemoryContextMode m) noexcept {
    switch (m) {
    case AutonomyMemoryContextMode::ephemeral: return "ephemeral";
    case AutonomyMemoryContextMode::pinned_turn: return "pinned_turn";
    }
    return "ephemeral";
}

std::optional<AutonomyMemoryContextMode> autonomy_memory_context_mode_from_name(
    std::string_view name) noexcept {
    if (name == "ephemeral") return AutonomyMemoryContextMode::ephemeral;
    if (name == "pinned_turn") return AutonomyMemoryContextMode::pinned_turn;
    return std::nullopt;
}

Result<void> validate_autonomy_worker_options(const AutonomyWorkerOptions& options) {
    if (options.tenant.is_nil()) {
        return unexpected(invalid_option("tenant", "must be a non-nil ULID"));
    }
    if (options.world.is_nil()) {
        return unexpected(invalid_option("world", "must be a non-nil ULID"));
    }
    if (options.actor.is_nil()) {
        return unexpected(invalid_option("actor", "must be a non-nil principal ULID"));
    }
    const auto interval_ms = options.interval.count();
    if (interval_ms < min_autonomy_interval_ms || interval_ms > max_autonomy_interval_ms) {
        return unexpected(invalid_option("interval", "must be 1..3600000 ms"));
    }
    if (options.ticks_per_beat == 0 ||
        options.ticks_per_beat > d::max_director_autonomy_ticks_per_beat) {
        return unexpected(invalid_option("ticks_per_beat", "must be 1..16"));
    }
    if (options.sessions_per_tick == 0 ||
        options.sessions_per_tick > max_autonomy_sessions_per_tick) {
        return unexpected(invalid_option("sessions_per_tick", "must be 1..64"));
    }
    if (options.pending_limit == 0 || options.pending_limit > d::default_director_page_rows * 4) {
        return unexpected(invalid_option("pending_limit", "must be 1..256"));
    }
    if (options.max_output_bytes == 0 || options.max_output_bytes > 65536) {
        return unexpected(invalid_option("max_output_bytes", "must be 1..65536"));
    }
    if (options.max_step_attempts == 0 ||
        options.max_step_attempts > d::max_director_autonomy_attempts) {
        return unexpected(invalid_option("max_step_attempts", "must be 1..8"));
    }
    if (options.memory_recall_limit > d::max_director_autonomy_memories) {
        return unexpected(invalid_option("memory_recall_limit", "must be 0..8"));
    }
    switch (options.memory_visibility) {
    case AutonomyMemoryVisibility::exact_session:
    case AutonomyMemoryVisibility::lineage_chain:
    case AutonomyMemoryVisibility::persona_sessions: break;
    default: return unexpected(invalid_option("memory_visibility", "is not supported"));
    }
    switch (options.memory_recall_mode) {
    case memory::MemoryRecallMode::lexical:
    case memory::MemoryRecallMode::hybrid:
    case memory::MemoryRecallMode::vector: break;
    default: return unexpected(invalid_option("memory_recall_mode", "is not supported"));
    }
    switch (options.memory_vector_consistency) {
    case memory::MemoryVectorConsistency::best_effort:
    case memory::MemoryVectorConsistency::strict: break;
    default:
        return unexpected(invalid_option("memory_vector_consistency", "is not supported"));
    }
    switch (options.memory_context_mode) {
    case AutonomyMemoryContextMode::ephemeral:
    case AutonomyMemoryContextMode::pinned_turn: break;
    default:
        return unexpected(invalid_option("memory_context_mode", "is not supported"));
    }
    if (options.memory_context_ttl_ms < memory::min_memory_context_ttl_ms ||
        options.memory_context_ttl_ms > memory::max_memory_context_ttl_ms) {
        return unexpected(invalid_option("memory_context_ttl_ms", "must be 100..2592000000 ms"));
    }
    return {};
}

struct AutonomyWorker::Impl {
    Impl(std::shared_ptr<cell_svc::CellService> value, AutonomyWorkerOptions opts)
        : service(std::move(value)), options(std::move(opts)) {
        options_valid = validate_autonomy_worker_options(options).has_value();
    }

    std::shared_ptr<cell_svc::CellService> service;
    AutonomyWorkerOptions options;
    bool options_valid{};
    std::mutex tick_mutex;
    UlidFactory command_factory;
    std::optional<SessionId> after_session;
    std::mutex lifecycle_mutex;
    std::condition_variable wake;
    std::thread thread;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> running_flag{false};
    // Short critical section isolated from tick_mutex so readiness reads never wait for
    // an in-flight sweep that may own blocking store calls.
    mutable std::mutex stats_mutex;
    AutonomyWorkerDiagnostics stats;

    void record_stats(const AutonomyTickResult& result) {
        {
            std::lock_guard<std::mutex> lock{stats_mutex};
            ++stats.ticks;
            stats.sessions_scanned += result.sessions_scanned;
            stats.beats_issued += result.beats_issued;
            stats.beats_replayed += result.beats_replayed;
            stats.steps_submitted += result.steps_submitted;
            stats.steps_with_memory += result.steps_with_memory;
            stats.steps_waiting += result.steps_waiting;
            stats.steps_committed += result.steps_committed;
            stats.steps_remembered += result.steps_remembered;
            stats.steps_retried += result.steps_retried;
            stats.steps_failed += result.steps_failed;
            stats.turns_acked += result.turns_acked;
            stats.skipped += result.skipped;
            stats.unknown += result.unknown;
            stats.failed += result.failed;
            stats.recall_failures += result.recall_failures;
            stats.memory_write_failures += result.memory_write_failures;
            stats.memory_write_rejections += result.memory_write_rejections;
            if (result.scan_failed) ++stats.scan_failures;
            stats.last = result;
        }
        if (const char* code = autonomy_alert_code(result); code != nullptr) {
            OLY_LOG_WARN_RATE(65, 2, app,
                              "autonomy degraded code={} failed={} unknown={} step_failed={}",
                              code, result.failed, result.unknown, result.steps_failed);
        }
        if (result.recall_failures > 0) {
            OLY_LOG_WARN_RATE(67, 2, app,
                              "autonomy memory recall degraded failures={}",
                              result.recall_failures);
        }
        if (result.memory_write_failures > 0) {
            OLY_LOG_WARN_RATE(68, 2, app,
                              "autonomy memory write-back degraded failures={}",
                              result.memory_write_failures);
        }
    }

    AutonomyWorkerDiagnostics snapshot_stats() const {
        std::lock_guard<std::mutex> lock{stats_mutex};
        return stats;
    }

    CommandId next_command() { return CommandId::from_bytes(command_factory.next().bytes()); }

    AutonomyTickResult tick() {
        AutonomyTickResult result;
        std::chrono::microseconds elapsed{0};
        {
            std::lock_guard<std::mutex> serial{tick_mutex};
            const auto started = std::chrono::steady_clock::now();
            result = sweep();
            elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started);
            record_stats(result);
        }
        if (options.on_tick) {
            try {
                options.on_tick(elapsed);
            } catch (...) {
            }
        }
        return result;
    }

    AutonomyTickResult sweep() {
        AutonomyTickResult result;
        if (!service || !options_valid) {
            result.scan_failed = true;
            return result;
        }
        const d::DirectorScope scope{options.tenant, options.world};
        const sl::TimelineScope timeline_scope{options.tenant, options.world};
        cell_svc::TimelineListNodesQuery query;
        query.scope = timeline_scope;
        query.state = sl::TimelineNodeState::active;
        query.limit = options.sessions_per_tick;
        query.after_session = after_session;
        query.reader = options.actor;
        auto page = service->list_timeline_nodes(query);
        if (!page) {
            result.scan_failed = true;
            return result;
        }
        if (page->nodes.empty()) {
            after_session.reset();
            return result;
        }
        for (const auto& node : page->nodes) {
            ++result.sessions_scanned;
            after_session = node.session;
            visit_session(scope, node, result);
        }
        if (!page->truncated) after_session.reset();
        return result;
    }

    void visit_session(const d::DirectorScope& scope, const sl::TimelineNode& node,
                       AutonomyTickResult& result) {
        if (node.sealed) {
            ++result.skipped;
            return;
        }
        const SessionId session = node.session;
        const d::DirectorTurnScope ledger{scope, session};

        cell_svc::DirectorStateQuery state_query;
        state_query.scope = scope;
        state_query.session = session;
        state_query.reader = options.actor;
        auto state = service->get_director_state(state_query);
        if (!state) {
            if (state.error().code == "director.session_not_found") ++result.skipped;
            else ++result.failed;
            return;
        }
        // Paused modes never issue autonomous beats and hold already granted turns until
        // the director resumes: an explicit pause must stop model work immediately.
        if (state->mode != d::DirectorMode::running) {
            ++result.skipped;
            return;
        }

        cell_svc::DirectorAutonomyRunQuery run_query;
        run_query.scope = scope;
        run_query.session = session;
        run_query.reader = options.actor;
        auto loaded = service->get_director_autonomy_run(run_query);
        if (!loaded) {
            if (loaded.error().code == "director.session_not_found") ++result.skipped;
            else ++result.failed;
            return;
        }
        d::DirectorAutonomyRun run = std::move(*loaded);

        cell_svc::DirectorPendingQuery pending_query;
        pending_query.scope = scope;
        pending_query.session = session;
        pending_query.limit = options.pending_limit;
        pending_query.reader = options.actor;
        auto pending = service->list_director_pending(pending_query);
        if (!pending) {
            if (pending.error().code == "director.session_not_found") ++result.skipped;
            else ++result.failed;
            return;
        }

        if (run.active_turn.has_value()) {
            const bool still_earliest =
                !pending->turns.turns.empty() &&
                pending->turns.turns.front().seq == run.active_turn_seq &&
                pending->turns.turns.front().turn_id == *run.active_turn;
            if (!still_earliest) {
                // The cursor moved past the checkpointed turn (e.g. an ack committed but
                // its response was lost, or a sealed session was repaired): converge to
                // idle instead of re-running a consumed turn.
                d::DirectorAutonomyRun idle;
                idle.ledger_scope = ledger;
                d::DirectorAutonomyRun saved;
                const auto status = cas_save(*service, options, ledger, run, idle, saved);
                if (status == CasStatus::saved) ++result.skipped;
                else count_cas_failure(status, result);
                return;
            }
            process_active_turn(ledger, node, run, *pending, result);
            return;
        }

        if (!pending->turns.turns.empty()) {
            const auto& turn = pending->turns.turns.front();
            if (turn.turns == 0) {
                // A paused-at-decision beat or a fractional grant may produce a zero-turn
                // intent: consume it through the cursor so pending does not stall.
                ack_turn(ledger, turn.seq, turn.injection_watermark, turn.created_at_ms,
                         pending->cursor, nullptr, result);
                return;
            }
            d::DirectorAutonomyRun next;
            next.ledger_scope = ledger;
            next.active_turn = turn.turn_id;
            next.active_turn_seq = turn.seq;
            next.active_turn_created_at_ms = turn.created_at_ms;
            next.active_turn_turns = turn.turns;
            next.active_turn_injection_watermark = turn.injection_watermark;
            next.active_step = 0;
            next.step_attempts = 0;
            next.step_state = d::AutonomyStepState::none;
            d::DirectorAutonomyRun saved;
            const auto status = cas_save(*service, options, ledger, run, next, saved);
            if (status != CasStatus::saved) {
                count_cas_failure(status, result);
                return;
            }
            process_active_turn(ledger, node, saved, *pending, result);
            return;
        }

        // No active turn and nothing pending: issue one bounded beat. The tick command
        // is derived from the next expected turn sequence and the previous turn's
        // creation time (or the session creation time for the first beat), so a retry
        // or a concurrent executor converges on the same immutable turn row.
        std::uint64_t next_seq = 1;
        std::int64_t base_ts = node.created_at_ms;
        cell_svc::DirectorGetTurnQuery latest_query;
        latest_query.scope = scope;
        latest_query.session = session;
        latest_query.reader = options.actor;
        auto latest = service->get_director_turn(latest_query);
        if (latest) {
            if (latest->seq >= std::numeric_limits<std::uint64_t>::max()) {
                ++result.failed;
                return;
            }
            next_seq = latest->seq + 1;
            base_ts = latest->created_at_ms;
        } else if (latest.error().code != "director.turn_not_found") {
            if (latest.error().code == "director.session_not_found") ++result.skipped;
            else ++result.failed;
            return;
        }
        const auto command = d::director_autonomy_tick_command(scope, session, next_seq, base_ts);
        if (command.is_nil()) {
            ++result.failed;
            return;
        }
        cell_svc::TickDirectorCommand tick;
        tick.scope = scope;
        tick.session = session;
        tick.ticks = options.ticks_per_beat;
        tick.actor = options.actor;
        tick.command = command;
        auto ticked = service->tick_director(tick);
        if (auto* ok = std::get_if<d::DirectorTurnResult>(&ticked)) {
            if (ok->replayed) ++result.beats_replayed;
            else ++result.beats_issued;
        } else if (auto* rejected = std::get_if<cell::NotCommitted>(&ticked)) {
            if (rejected->reason.code == "director.session_sealed") ++result.skipped;
            else ++result.failed;
        } else {
            ++result.unknown;
        }
    }

    void process_active_turn(const d::DirectorTurnScope& ledger,
                             const sl::TimelineNode& node, d::DirectorAutonomyRun run,
                             const d::DirectorPending& pending, AutonomyTickResult& result) {
        const auto& scope = ledger.scope;
        const SessionId session = ledger.session;
        const cell::StreamKey stream{options.tenant,
                                     cell::StreamId::from_bytes(session.bytes())};

        if (run.step_state == d::AutonomyStepState::failed) {
            // Parked step: never advance or ack past a failed step (which would mark its
            // injections consumed). It stays visible via GET .../director/autonomy until
            // an operator resets it through retry_director_autonomy_run.
            ++result.skipped;
            return;
        }

        if (run.step_state == d::AutonomyStepState::none) {
            // Persist the fresh step command before anything can reach the stream: a
            // retry after a crash observes the same command and replays the receipt.
            d::DirectorAutonomyRun next = run;
            next.step_state = d::AutonomyStepState::submitted;
            next.step_command = next_command();
            next.step_error.clear();
            d::DirectorAutonomyRun saved;
            const auto status = cas_save(*service, options, ledger, run, next, saved);
            if (status != CasStatus::saved) {
                count_cas_failure(status, result);
                return;
            }
            run = std::move(saved);
        }

        if (run.step_state == d::AutonomyStepState::submitted) {
            auto lookup = service->lookup_text_task_receipt(stream, options.actor,
                                                            run.step_command, options.actor);
            if (!lookup) {
                if (session_ineligible_code(lookup.error().code)) ++result.skipped;
                else ++result.unknown;  // read-only observation failed; retry next sweep
                return;
            }
            const auto observation = lookup->observation;
            if (observation == cell::ReceiptObservation::found && lookup->receipt) {
                const cell::Receipt& receipt = *lookup->receipt;
                if (receipt.state == cell::CommandState::committed) {
                    if (!receipt.result_version) {
                        ++result.failed;
                        return;
                    }
                    const auto seq = static_cast<std::uint64_t>(receipt.result_version->head.value);
                    // The committed step output becomes an episode memory in the exact
                    // acting scope before the step is finished or the turn is acked. A
                    // transient write failure leaves the step `submitted` (same durable
                    // command) so the next sweep retries; the memory id/command derive
                    // from the turn/step, so a crash between write and finish replays
                    // exactly one memory instead of creating a second one.
                    if (remember_step_output(session, run, receipt.result, result) ==
                        MemoryWriteStatus::failed) {
                        return;
                    }
                    if (!advance_timeline(scope, session, seq, node, run, result)) return;
                    if (finish_step(ledger, run, pending, result)) ++result.steps_committed;
                    return;
                }
                if (cell::is_terminal(receipt.state)) {
                    const std::uint32_t attempts = std::min(
                        d::max_director_autonomy_attempts, run.step_attempts + 1);
                    d::DirectorAutonomyRun next = run;
                    next.step_attempts = attempts;
                    if (attempts < options.max_step_attempts) {
                        next.step_state = d::AutonomyStepState::none;
                        next.step_command = CommandId{};
                        next.step_error.clear();
                    } else {
                        next.step_state = d::AutonomyStepState::failed;
                        next.step_error = sanitize_machine_code(receipt_failure_code(receipt));
                    }
                    d::DirectorAutonomyRun saved;
                    const auto status = cas_save(*service, options, ledger, run, next, saved);
                    if (status == CasStatus::saved) {
                        if (next.step_state == d::AutonomyStepState::failed) {
                            ++result.steps_failed;
                            OLY_LOG_WARN_RATE(66, 2, app,
                                              "autonomy step parked after attempts={} code={}",
                                              attempts, next.step_error);
                        } else {
                            ++result.steps_retried;
                        }
                    } else {
                        count_cas_failure(status, result);
                    }
                    return;
                }
                // accepted / running: the durable task lane still owns this step.
                ++result.steps_waiting;
                return;
            }
            if (observation == cell::ReceiptObservation::unknown) {
                ++result.unknown;
                return;
            }
            if (observation == cell::ReceiptObservation::expired) {
                // No receipt exists and the old admission window closed: rotate the step
                // command so the next attempt is a fresh, admittable identity.
                d::DirectorAutonomyRun next = run;
                next.step_command = next_command();
                d::DirectorAutonomyRun saved;
                const auto status = cas_save(*service, options, ledger, run, next, saved);
                if (status != CasStatus::saved) {
                    count_cas_failure(status, result);
                    return;
                }
                run = std::move(saved);
            }

            const auto outputs = recent_model_outputs(stream, node.committed_seq);
            std::vector<std::string_view> output_views;
            output_views.reserve(outputs.size());
            for (const auto& output : outputs) output_views.push_back(output);
            bool defer_for_context = false;
            const auto memories = recall_memory_context(session, run, pending, outputs,
                                                        result, defer_for_context);
            if (defer_for_context) {
                // Strict vector freshness could not be satisfied: never silently run
                // the model without the demanded memory context and never burn a
                // model attempt; retry on a later sweep.
                ++result.skipped;
                return;
            }
            std::vector<std::string_view> memory_views;
            memory_views.reserve(memories.size());
            for (const auto& memory : memories) memory_views.push_back(memory);
            auto prompt = d::build_director_autonomy_prompt(
                pending.injections.injections, pending.cursor.injection_seq,
                run.active_turn_injection_watermark, output_views, memory_views);
            if (!prompt) {
                ++result.failed;
                return;
            }
            const bool carries_memory = prompt->memories_included > 0;
            const std::uint32_t output_bytes =
                std::min(options.max_output_bytes, service->text_task_max_output_bytes());
            cell_svc::SubmitTextTaskRequest request;
            request.stream = stream;
            request.principal = options.actor;
            request.command = run.step_command;
            request.prompt = std::move(prompt->text);
            request.max_output_bytes = output_bytes;
            auto submitted = service->submit_text_task(request);
            if (auto* accepted = std::get_if<cell_svc::SubmitTaskResult>(&submitted)) {
                if (!accepted->replayed) {
                    ++result.steps_submitted;
                    if (carries_memory) ++result.steps_with_memory;
                }
                return;
            }
            if (auto* rejected = std::get_if<cell::NotCommitted>(&submitted)) {
                if (rejected->reason.code == "cell.identity_conflict") {
                    // A task exists under this key with a different digest (for example a
                    // recall changed the pending injections between attempts): observe the
                    // existing receipt on the next sweep rather than failing the turn.
                    ++result.skipped;
                    return;
                }
                if (rejected->reason.code == "cell.identity_expired") {
                    d::DirectorAutonomyRun next = run;
                    next.step_command = next_command();
                    d::DirectorAutonomyRun saved;
                    const auto status = cas_save(*service, options, ledger, run, next, saved);
                    if (status != CasStatus::saved) count_cas_failure(status, result);
                    else ++result.skipped;
                    return;
                }
                if (session_ineligible_code(rejected->reason.code) ||
                    rejected->reason.code == "cell.admission_quota_exhausted") {
                    // Eligibility mismatch or admission throttling: keep the reserved
                    // step without burning a model attempt; retry when eligible.
                    ++result.skipped;
                    return;
                }
                ++result.failed;
                return;
            }
            // UnknownCommit: keep the reserved command and retry the same identity.
            ++result.unknown;
            return;
        }
        ++result.skipped;
    }

    // Step output -> F3 memory write-back (D-AUTO-9): the committed model output is
    // stored as an episode memory in the same exact scope recall reads (tenant, world,
    // owner=actor, persona=actor, session) with a deterministic id/command derived from
    // (tenant, world, session, actor, turn_seq, step_index). `memory.unavailable` (no
    // memory store configured) is skipped silently; deterministic rejections (empty or
    // undecodable output, content outside the memory bounds, terminal forget, digest or
    // revision conflict) count separately and never stall the turn; every other error
    // (including UnknownCommit) is retryable and keeps the step pending without losing
    // the committed output.
    MemoryWriteStatus remember_step_output(SessionId session, const d::DirectorAutonomyRun& run,
                                           const std::vector<std::byte>& payload,
                                           AutonomyTickResult& result) {
        if (!options.memory_writeback) return MemoryWriteStatus::skipped;
        auto decoded = cell_svc::decode_text_task_result(payload);
        if (!decoded || decoded->output.empty()) {
            ++result.memory_write_rejections;
            return MemoryWriteStatus::rejected;
        }
        const d::DirectorScope scope{options.tenant, options.world};
        const auto memory = d::director_autonomy_step_memory_id(
            scope, session, options.actor, run.active_turn_seq, run.active_step);
        const auto command = d::director_autonomy_step_memory_command(
            scope, session, options.actor, run.active_turn_seq, run.active_step,
            run.active_turn_created_at_ms);
        if (memory.is_nil() || command.is_nil()) {
            ++result.memory_write_rejections;
            return MemoryWriteStatus::rejected;
        }
        cell_svc::PutMemoryRevisionRequest request;
        request.scope = memory::MemoryScope{options.tenant, options.world, options.actor,
                                            options.actor, session};
        request.memory = memory;
        request.expected_revision = 0;
        request.input.kind = memory::MemoryKind::episode;
        request.input.content = std::move(decoded->output);
        request.input.valid_from_ms = run.active_turn_created_at_ms;
        request.input.observed_at_ms = run.active_turn_created_at_ms;
        request.input.confidence = d::director_autonomy_memory_confidence;
        request.input.importance = d::director_autonomy_memory_importance;
        request.input.decay_half_life_ms = 0;
        request.input.source_seq = run.active_turn_seq;
        request.input.inducer_version =
            std::string{d::director_autonomy_memory_inducer_version};
        request.command = command;
        auto outcome = service->put_memory_revision(request);
        if (auto* stored = std::get_if<memory::MemoryRevisionResult>(&outcome)) {
            // A replayed receipt confirms an already-written memory; count only the
            // first successful write so restarts do not inflate the remembered metric.
            if (!stored->replayed) ++result.steps_remembered;
            return MemoryWriteStatus::remembered;
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
            if (rejected->reason.code == "memory.unavailable") {
                return MemoryWriteStatus::skipped;
            }
            if (deterministic_memory_write_rejection(rejected->reason.code)) {
                ++result.memory_write_rejections;
                return MemoryWriteStatus::rejected;
            }
        }
        ++result.memory_write_failures;
        return MemoryWriteStatus::failed;
    }

    // Best-effort context enrichment: the last few committed model.text.completed
    // outputs in the recent confirmed window. A history read failure never blocks a
    // step; the prompt then carries injections only.
    std::vector<std::string> recent_model_outputs(const cell::StreamKey& stream,
                                                  std::uint64_t committed_seq) {
        std::vector<std::string> out;
        if (committed_seq == 0) return out;
        constexpr std::uint64_t window = 32;
        cell::HistoryPageRequest request;
        request.stream = stream;
        request.reader = options.actor;
        request.after = cell::Sequence{static_cast<std::int64_t>(
            committed_seq > window ? committed_seq - window : 0)};
        request.through = cell::Sequence{static_cast<std::int64_t>(committed_seq)};
        request.max_events = 32;
        request.max_bytes = 64 * 1024;
        auto page = service->get_history(request);
        if (!page) return out;
        for (const auto& fact : page->facts) {
            if (fact.data.kind != "model.text.completed") continue;
            auto decoded = cell_svc::decode_text_task_result(fact.data.payload);
            if (!decoded || decoded->output.empty()) continue;
            if (out.size() == d::max_director_autonomy_prior_outputs) out.erase(out.begin());
            out.push_back(std::move(decoded->output));
        }
        return out;
    }

    // Whole-scalar UTF-8 prefix bounded by bytes; callers only pass validated text.
    static std::string utf8_prefix(std::string_view text, std::size_t max_bytes) {
        if (text.size() <= max_bytes) return std::string{text};
        std::size_t used = 0;
        while (used < text.size()) {
            const auto lead = static_cast<unsigned char>(text[used]);
            std::size_t length = 1;
            if ((lead & 0x80u) == 0) {
                length = 1;
            } else if ((lead & 0xE0u) == 0xC0u) {
                length = 2;
            } else if ((lead & 0xF0u) == 0xE0u) {
                length = 3;
            } else if ((lead & 0xF8u) == 0xF0u) {
                length = 4;
            } else {
                break;
            }
            if (used + length > max_bytes || used + length > text.size()) break;
            used += length;
        }
        return std::string{text.substr(0, used)};
    }

    // Deterministic recall query grounded in the same window the step prompt uses: the
    // turn's pending injection texts, falling back to the newest prior model output.
    // Bounded to the F3 query limit on a UTF-8 scalar boundary.
    static std::string memory_recall_query(const d::DirectorPending& pending,
                                           const d::DirectorAutonomyRun& run,
                                           const std::vector<std::string>& outputs) {
        std::string query;
        for (const auto& injection : pending.injections.injections) {
            if (injection.seq <= pending.cursor.injection_seq) continue;
            if (injection.seq > run.active_turn_injection_watermark) break;
            if (injection.text.empty()) continue;
            if (!query.empty()) {
                if (query.size() + 1 > memory::max_scoped_memory_query) break;
                query.push_back('\n');
            }
            const std::size_t remaining = memory::max_scoped_memory_query - query.size();
            query += utf8_prefix(injection.text, remaining);
            if (query.size() >= memory::max_scoped_memory_query) break;
        }
        if (!query.empty()) return query;
        if (!outputs.empty()) {
            return utf8_prefix(outputs.back(), memory::max_scoped_memory_query);
        }
        return {};
    }

    // Best-effort F3 recall for the exact acting scope: owner and persona are the worker
    // actor and the session is the exact provenance branch point. `memory.unavailable`
    // (no memory store configured) silently degrades; any other recall error is counted
    // as a recall failure and the step still runs without memory blocks.
    std::vector<std::string> recall_memory_context(const SessionId session,
                                                   const d::DirectorAutonomyRun& run,
                                                   const d::DirectorPending& pending,
                                                   const std::vector<std::string>& outputs,
                                                   AutonomyTickResult& result,
                                                   bool& defer_step) {
        defer_step = false;
        std::vector<std::string> memories;
        if (options.memory_recall_limit == 0) return memories;
        memory::MemoryRecallRequest request;
        request.scope = memory::MemoryScope{options.tenant, options.world, options.actor,
                                            options.actor, session};
        request.requester = options.actor;
        request.query = memory_recall_query(pending, run, outputs);
        request.reference_time_ms = run.active_turn_created_at_ms;
        request.limit = options.memory_recall_limit;
        request.mode = options.memory_recall_mode;
        request.vector_consistency = options.memory_vector_consistency;
        switch (options.memory_visibility) {
        case AutonomyMemoryVisibility::exact_session: break;
        case AutonomyMemoryVisibility::lineage_chain:
            request.include_ancestors = true;
            break;
        case AutonomyMemoryVisibility::persona_sessions:
            request.include_persona_sessions = true;
            break;
        }

        const auto collect_error = [&](const oly::Error& e) {
            if (e.code != "memory.unavailable") ++result.recall_failures;
            if (options.memory_vector_consistency == memory::MemoryVectorConsistency::strict &&
                options.memory_recall_mode != memory::MemoryRecallMode::lexical &&
                (e.code == "memory.vector_index_stale" ||
                 e.code == "memory.embedding_unavailable" ||
                 e.code == "memory.embedding_provider_rejected" ||
                 e.code == "memory.embedding_invalid_response")) {
                defer_step = true;
            }
        };

        if (options.memory_context_mode == AutonomyMemoryContextMode::pinned_turn) {
            memory::MemoryContextPinRequest pin;
            pin.recall = request;
            pin.turn_seq = run.active_turn_seq;
            pin.ttl_ms = options.memory_context_ttl_ms;
            pin.origin = memory::MemoryContextOrigin::autonomy;
            pin.policy_label = std::string{"autonomy."} +
                               autonomy_memory_visibility_name(options.memory_visibility) +
                               "." + memory::memory_recall_mode_name(options.memory_recall_mode);
            auto pinned = service->pin_memory_context(pin);
            if (!pinned) {
                collect_error(pinned.error());
                return memories;
            }
            memories.reserve(pinned->items.size());
            for (const auto& item : pinned->items) {
                if (!item.content.empty()) memories.push_back(item.content);
            }
            return memories;
        }

        auto recalled = service->recall_memory(request);
        if (!recalled) {
            collect_error(recalled.error());
            return memories;
        }
        memories.reserve(recalled->hits.size());
        for (const auto& hit : recalled->hits) {
            if (!hit.content.empty()) memories.push_back(hit.content);
        }
        return memories;
    }

    bool advance_timeline(const d::DirectorScope& scope, SessionId session,
                          std::uint64_t seq, const sl::TimelineNode& node,
                          const d::DirectorAutonomyRun& run, AutonomyTickResult& result) {
        if (node.committed_seq >= seq) return true;
        const auto command = d::director_autonomy_advance_command(
            scope, session, seq, run.active_turn_created_at_ms);
        if (command.is_nil()) {
            ++result.failed;
            return false;
        }
        cell_svc::AdvanceTimelineCommand advance;
        advance.scope = sl::TimelineScope{scope.tenant, scope.world};
        advance.session = session;
        advance.committed_seq = seq;
        advance.actor = options.actor;
        advance.command = command;
        auto outcome = service->advance_timeline(advance);
        if (std::holds_alternative<sl::TimelineNodeResult>(outcome)) return true;
        if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
            if (rejected->reason.code == "timeline.watermark_invalid") {
                // A concurrent advance may already have moved the head to/past this
                // sequence; confirm from the authority before reporting a failure.
                cell_svc::TimelineGetNodeQuery query;
                query.scope = sl::TimelineScope{scope.tenant, scope.world};
                query.session = session;
                query.reader = options.actor;
                auto fresh = service->get_timeline_node(query);
                if (fresh && fresh->committed_seq >= seq) return true;
                ++result.failed;
                return false;
            }
            if (rejected->reason.code == "timeline.session_sealed") {
                ++result.skipped;
                return false;
            }
            ++result.failed;
            return false;
        }
        ++result.unknown;
        return false;
    }

    bool finish_step(const d::DirectorTurnScope& ledger, const d::DirectorAutonomyRun& run,
                     const d::DirectorPending& pending, AutonomyTickResult& result) {
        if (run.active_step + 1 < run.active_turn_turns) {
            d::DirectorAutonomyRun next = run;
            ++next.active_step;
            next.step_attempts = 0;
            next.step_state = d::AutonomyStepState::none;
            next.step_command = CommandId{};
            next.step_error.clear();
            d::DirectorAutonomyRun saved;
            const auto status = cas_save(*service, options, ledger, run, next, saved);
            if (status != CasStatus::saved) {
                count_cas_failure(status, result);
                return false;
            }
            return true;
        }
        return ack_turn(ledger, run.active_turn_seq, run.active_turn_injection_watermark,
                        run.active_turn_created_at_ms, pending.cursor, &run, result);
    }

    bool ack_turn(const d::DirectorTurnScope& ledger, std::uint64_t turn_seq,
                  std::uint64_t injection_watermark, std::int64_t turn_created_at_ms,
                  const d::DirectorCursor& cursor,
                  const d::DirectorAutonomyRun* active,
                  AutonomyTickResult& result) {
        const auto& scope = ledger.scope;
        const SessionId session = ledger.session;
        const std::uint64_t injection_target =
            std::max(cursor.injection_seq, injection_watermark);
        const bool turn_moves = turn_seq > cursor.turn_seq;
        const bool move_injection = injection_target > cursor.injection_seq;
        const auto clear_active = [&]() {
            if (active == nullptr) return;
            d::DirectorAutonomyRun idle;
            idle.ledger_scope = ledger;
            d::DirectorAutonomyRun saved;
            const auto status = cas_save(*service, options, ledger, *active, idle, saved);
            if (status != CasStatus::saved) count_cas_failure(status, result);
        };
        if (turn_seq < cursor.turn_seq) {
            clear_active();
            ++result.skipped;
            return true;
        }
        if (!turn_moves && !move_injection) {
            // Already consumed (for example an ack response was lost and the next sweep
            // observes the moved cursor): only clear the checkpointed turn.
            clear_active();
            ++result.skipped;
            return true;
        }
        const auto command = d::director_autonomy_ack_command(
            scope, session, turn_seq, injection_target, turn_created_at_ms);
        if (command.is_nil()) {
            ++result.failed;
            return false;
        }
        cell_svc::AckDirectorCommand ack;
        ack.scope = scope;
        ack.session = session;
        // Always name both watermarks so one deterministic command id always maps to
        // exactly one canonical ack digest across retries and restarts.
        ack.turn_seq = turn_seq;
        ack.injection_seq = injection_target;
        ack.actor = options.actor;
        ack.command = command;
        auto outcome = service->ack_director_cursor(ack);
        if (std::holds_alternative<d::AckDirectorResult>(outcome)) {
            ++result.turns_acked;
            clear_active();
            return true;
        }
        if (auto* rejected = std::get_if<cell::NotCommitted>(&outcome)) {
            if (rejected->reason.code == "director.cursor_not_advanced") {
                clear_active();
                ++result.skipped;
                return true;
            }
            if (rejected->reason.code == "director.session_sealed") {
                ++result.skipped;
                return false;
            }
            ++result.failed;
            return false;
        }
        ++result.unknown;
        return false;
    }

    void loop() {
        for (;;) {
            (void)tick();
            std::unique_lock<std::mutex> lock{lifecycle_mutex};
            if (stop_requested.load(std::memory_order_acquire)) break;
            wake.wait_for(lock, options.interval, [this] {
                return stop_requested.load(std::memory_order_acquire);
            });
            if (stop_requested.load(std::memory_order_acquire)) break;
        }
        running_flag.store(false, std::memory_order_release);
    }
};

AutonomyWorker::AutonomyWorker(std::shared_ptr<cell_svc::CellService> service,
                               AutonomyWorkerOptions options)
    : impl_(std::make_unique<Impl>(std::move(service), std::move(options))) {}

AutonomyWorker::~AutonomyWorker() { stop(); }

Result<void> AutonomyWorker::start() {
    std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
    if (impl_->running_flag.load(std::memory_order_acquire) || impl_->thread.joinable()) {
        return unexpected(err("autonomy.worker_started", "autonomy worker is already running"));
    }
    if (!impl_->service) {
        return unexpected(err("autonomy.worker_unavailable",
                              "autonomy worker requires a cell service"));
    }
    if (!impl_->options_valid) {
        return unexpected(validate_autonomy_worker_options(impl_->options).error());
    }
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->running_flag.store(true, std::memory_order_release);
    try {
        impl_->thread = std::thread([this] { impl_->loop(); });
    } catch (...) {
        impl_->running_flag.store(false, std::memory_order_release);
        return unexpected(err("autonomy.worker_start_failed",
                              "cannot start autonomy worker thread"));
    }
    return {};
}

void AutonomyWorker::stop() {
    {
        std::lock_guard<std::mutex> lock(impl_->lifecycle_mutex);
        impl_->stop_requested.store(true, std::memory_order_release);
        impl_->running_flag.store(false, std::memory_order_release);
    }
    impl_->wake.notify_all();
    if (impl_->thread.joinable()) impl_->thread.join();
}

bool AutonomyWorker::running() const noexcept {
    return impl_->running_flag.load(std::memory_order_acquire);
}

AutonomyTickResult AutonomyWorker::run_once() { return impl_->tick(); }

AutonomyWorkerDiagnostics AutonomyWorker::diagnostics() const {
    return impl_->snapshot_stats();
}

} // namespace oly::app
