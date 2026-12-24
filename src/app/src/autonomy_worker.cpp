// OLY · app: bounded autonomy executor worker (F5++++++).
#include "oly/app/autonomy_worker.hpp"

#include "oly/cell_svc/text_task.hpp"
#include "oly/core/ulid.hpp"
#include "oly/log/log.hpp"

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
            stats.steps_waiting += result.steps_waiting;
            stats.steps_committed += result.steps_committed;
            stats.steps_retried += result.steps_retried;
            stats.steps_failed += result.steps_failed;
            stats.turns_acked += result.turns_acked;
            stats.skipped += result.skipped;
            stats.unknown += result.unknown;
            stats.failed += result.failed;
            if (result.scan_failed) ++stats.scan_failures;
            stats.last = result;
        }
        if (const char* code = autonomy_alert_code(result); code != nullptr) {
            OLY_LOG_WARN_RATE(65, 2, app,
                              "autonomy degraded code={} failed={} unknown={} step_failed={}",
                              code, result.failed, result.unknown, result.steps_failed);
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
            auto prompt = d::build_director_autonomy_prompt(
                pending.injections.injections, pending.cursor.injection_seq,
                run.active_turn_injection_watermark, output_views);
            if (!prompt) {
                ++result.failed;
                return;
            }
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
                if (!accepted->replayed) ++result.steps_submitted;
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
