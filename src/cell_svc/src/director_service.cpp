// OLY · cell_svc: persistent director control-plane command issuance and read surface.
//
// The service owns only what the port cannot: the signed command identity over the
// deterministic per-(tenant, world) director control resource, the canonical request
// digest and the mapping from the store's ambiguous-COMMIT code to cell::UnknownCommit.
// State transitions, world permission/lifecycle, session seals and recall target bounds
// stay inside the store transaction; the domain validators here are shape checks only.
#include "director_service_impl.hpp"

#include "oly/core/hash.hpp"
#include "oly/core/ulid.hpp"
#include "oly/memory/scoped_memory.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::cell_svc::detail {
namespace {

constexpr const char* director_commit_unknown_code = "director.commit_unknown";

std::int64_t command_issued_at(const CommandId& command) {
    return static_cast<std::int64_t>(Ulid::from_bytes(command.bytes()).timestamp_ms());
}

Error director_unavailable_error() {
    return err("director.unavailable", "director service is not configured");
}

Error director_invalid_scope_error() {
    return err("director.invalid_scope", "tenant and world are required");
}

Error director_invalid_actor_error() {
    return err("director.invalid_actor", "authenticated actor is required");
}

Error director_invalid_command_error() {
    return err("director.invalid_command",
               "command must be an explicit non-nil ULID; reuse the same request on retry");
}

void append_framed(std::vector<std::byte>& out, std::span<const std::byte> bytes) {
    const auto size = static_cast<std::uint64_t>(bytes.size());
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((size >> shift) & 0xffu));
    }
    out.insert(out.end(), bytes.begin(), bytes.end());
}

void append_framed_text(std::vector<std::byte>& out, std::string_view text) {
    append_framed(out, std::as_bytes(std::span{text.data(), text.size()}));
}

// Deterministic per-(tenant, world) director control resource: domain-separated framing
// keeps it distinct from timeline/world/budget control resources. Not a Cell stream.
cell::StreamId control_resource(const director::DirectorScope& scope) {
    std::vector<std::byte> bytes;
    append_framed_text(bytes, "oly.director.control-stream.v1");
    append_framed(bytes, scope.tenant.bytes());
    append_framed(bytes, scope.world.bytes());
    const auto hash = sha256(bytes);
    std::array<std::byte, 16> identifier{};
    std::copy_n(hash.bytes.begin(), identifier.size(), identifier.begin());
    return cell::StreamId::from_bytes(identifier);
}

Result<cell::CommandIdentity> issue_director_identity(
    const CellServiceOptions& options, const director::DirectorScope& scope,
    PrincipalId actor, const char* action, const CommandId& command) {
    const cell::StreamKey stream{scope.tenant, control_resource(scope)};
    const cell::CommandKey key{stream, actor, action, command};
    const auto issued_at = command_issued_at(command);
    if (issued_at < 0 ||
        issued_at > std::numeric_limits<std::int64_t>::max() - options.identity_window_ms) {
        return unexpected(err("director.invalid_command", "command timestamp out of range"));
    }
    const cell::UnixMillis admission_until{issued_at + options.identity_window_ms};
    return cell::issue_identity(key, cell::UnixMillis{issued_at}, admission_until,
                                options.signing_key);
}

bool mutation_rejected(const std::shared_ptr<director::DirectorStore>& store,
                       const director::DirectorScope& scope, PrincipalId actor,
                       const CommandId& command, Error& rejected) {
    if (!store) {
        rejected = director_unavailable_error();
        return true;
    }
    if (scope.tenant.is_nil() || scope.world.is_nil()) {
        rejected = director_invalid_scope_error();
        return true;
    }
    if (actor.is_nil()) {
        rejected = director_invalid_actor_error();
        return true;
    }
    if (command.is_nil()) {
        rejected = director_invalid_command_error();
        return true;
    }
    return false;
}

bool read_rejected(const std::shared_ptr<director::DirectorStore>& store,
                   const director::DirectorScope& scope, PrincipalId reader,
                   Error& rejected) {
    if (!store) {
        rejected = director_unavailable_error();
        return true;
    }
    if (scope.tenant.is_nil() || scope.world.is_nil()) {
        rejected = director_invalid_scope_error();
        return true;
    }
    if (reader.is_nil()) {
        rejected = director_invalid_actor_error();
        return true;
    }
    return false;
}

Error store_error_for(const cell::CommandIdentity& identity, const Error& error,
                      std::optional<cell::UnknownCommit>& unknown) {
    if (error.code == director_commit_unknown_code) {
        unknown = cell::UnknownCommit{identity.key, error};
    }
    return error;
}

// Stable machine error code stored on a blocked memory translation (column CHECK:
// ^[a-z0-9_.]{1,96}$). Unknown shapes collapse to one bounded code.
std::string memory_translation_error_code(const std::string& code) {
    if (!code.empty() && code.size() <= director::max_director_memory_error_code) {
        bool valid = true;
        for (const char c : code) {
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                  c == '.')) {
                valid = false;
                break;
            }
        }
        if (valid) return code;
    }
    return "director.memory_failed";
}

} // namespace

// ── State commands ──────────────────────────────────────────────────────────

DirectorStateOutcome execute_pause_director(const CellServiceOptions& options,
                                            const PauseDirectorCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.director_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_director_identity(options, command.scope, command.actor,
                                            director::director_action_pause,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    director::PauseDirectorRequest store_request;
    store_request.scope = command.scope;
    store_request.session = command.session;
    store_request.mode = command.mode;
    store_request.identity = std::move(*identity);
    auto digest = director::digest_pause_director(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = director::validate_pause_director_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.director_store->pause(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

DirectorStateOutcome execute_resume_director(const CellServiceOptions& options,
                                             const ResumeDirectorCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.director_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_director_identity(options, command.scope, command.actor,
                                            director::director_action_resume,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    director::ResumeDirectorRequest store_request;
    store_request.scope = command.scope;
    store_request.session = command.session;
    store_request.identity = std::move(*identity);
    auto digest = director::digest_resume_director(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = director::validate_resume_director_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.director_store->resume(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

DirectorStateOutcome execute_step_director(const CellServiceOptions& options,
                                           const StepDirectorCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.director_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_director_identity(options, command.scope, command.actor,
                                            director::director_action_step,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    director::StepDirectorRequest store_request;
    store_request.scope = command.scope;
    store_request.session = command.session;
    store_request.count = command.count;
    store_request.identity = std::move(*identity);
    auto digest = director::digest_step_director(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = director::validate_step_director_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.director_store->step(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

DirectorStateOutcome execute_set_director_rate(const CellServiceOptions& options,
                                               const SetDirectorRateCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.director_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_director_identity(options, command.scope, command.actor,
                                            director::director_action_set_rate,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    director::SetDirectorRateRequest store_request;
    store_request.scope = command.scope;
    store_request.session = command.session;
    store_request.rate_q16 = command.rate_q16;
    store_request.identity = std::move(*identity);
    auto digest = director::digest_set_director_rate(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = director::validate_set_director_rate_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.director_store->set_rate(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

DirectorInjectionOutcome execute_inject_director(const CellServiceOptions& options,
                                                 const InjectDirectorCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.director_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_director_identity(options, command.scope, command.actor,
                                            director::director_action_inject,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    director::InjectDirectorRequest store_request;
    store_request.scope = command.scope;
    store_request.session = command.session;
    store_request.kind = command.kind;
    store_request.text = command.text;
    store_request.identity = std::move(*identity);
    auto digest = director::digest_inject_director(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = director::validate_inject_director_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.director_store->inject(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

DirectorRecallOutcome execute_recall_director(const CellServiceOptions& options,
                                              const RecallDirectorCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.director_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_director_identity(options, command.scope, command.actor,
                                            director::director_action_recall,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    director::RecallDirectorRequest store_request;
    store_request.scope = command.scope;
    store_request.session = command.session;
    store_request.target_seq = command.target_seq;
    store_request.reason = command.reason;
    store_request.identity = std::move(*identity);
    auto digest = director::digest_recall_director(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = director::validate_recall_director_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.director_store->recall(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

DirectorTurnOutcome execute_tick_director(const CellServiceOptions& options,
                                          const TickDirectorCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.director_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_director_identity(options, command.scope, command.actor,
                                            director::director_action_tick,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    director::TickDirectorRequest store_request;
    store_request.ledger_scope = director::DirectorTurnScope{command.scope, command.session};
    store_request.ticks = command.ticks;
    store_request.identity = std::move(*identity);
    auto digest = director::digest_tick_director(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = director::validate_tick_director_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.director_store->tick(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

DirectorAckOutcome execute_ack_director(const CellServiceOptions& options,
                                        const AckDirectorCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.director_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_director_identity(options, command.scope, command.actor,
                                            director::director_action_ack,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    director::AckDirectorRequest store_request;
    store_request.ledger_scope = director::DirectorTurnScope{command.scope, command.session};
    store_request.turn_seq = command.turn_seq;
    store_request.injection_seq = command.injection_seq;
    store_request.identity = std::move(*identity);
    auto digest = director::digest_ack_director(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = director::validate_ack_director_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.director_store->ack_cursor(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

DirectorInjectionRecallOutcome execute_recall_director_injection(
    const CellServiceOptions& options, const RecallDirectorInjectionCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.director_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    auto identity = issue_director_identity(options, command.scope, command.actor,
                                            director::director_action_recall_injection,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    director::RecallDirectorInjectionRequest store_request;
    store_request.scope = command.scope;
    store_request.session = command.session;
    store_request.injection_seq = command.injection_seq;
    store_request.reason = command.reason;
    store_request.identity = std::move(*identity);
    auto digest = director::digest_recall_director_injection(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = director::validate_recall_director_injection_request(store_request);
        !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.director_store->recall_injection(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

// ── Read faces ─────────────────────────────────────────────────────────────

Result<director::DirectorState> read_director_state(const CellServiceOptions& options,
                                                    const DirectorStateQuery& query) {
    Error rejected{};
    if (read_rejected(options.director_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (auto valid = director::validate_director_scope(query.scope); !valid) {
        return unexpected(valid.error());
    }
    if (auto valid = director::validate_director_session(query.session); !valid) {
        return unexpected(valid.error());
    }
    director::GetDirectorStateRequest request;
    request.scope = query.scope;
    request.session = query.session;
    request.reader = query.reader;
    return options.director_store->get_state(request);
}

Result<director::DirectorInjectionPage> list_director_injections(
    const CellServiceOptions& options, const DirectorListInjectionsQuery& query) {
    Error rejected{};
    if (read_rejected(options.director_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    director::ListDirectorInjectionsRequest request;
    request.scope = query.scope;
    request.session = query.session;
    request.limit = query.limit;
    request.after_seq = query.after_seq;
    request.reader = query.reader;
    if (auto valid = director::validate_list_director_injections_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.director_store->list_injections(request);
}

Result<director::DirectorRecallPage> list_director_recalls(
    const CellServiceOptions& options, const DirectorListRecallsQuery& query) {
    Error rejected{};
    if (read_rejected(options.director_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    director::ListDirectorRecallsRequest request;
    request.scope = query.scope;
    request.session = query.session;
    request.limit = query.limit;
    request.after_seq = query.after_seq;
    request.reader = query.reader;
    if (auto valid = director::validate_list_director_recalls_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.director_store->list_recalls(request);
}

Result<director::DirectorTurn> read_director_turn(const CellServiceOptions& options,
                                                  const DirectorGetTurnQuery& query) {
    Error rejected{};
    if (read_rejected(options.director_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    director::GetDirectorTurnRequest request;
    request.ledger_scope = director::DirectorTurnScope{query.scope, query.session};
    request.reader = query.reader;
    if (auto valid = director::validate_get_director_turn_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.director_store->get_turn(request);
}

Result<director::DirectorTurnPage> list_director_turns(
    const CellServiceOptions& options, const DirectorListTurnsQuery& query) {
    Error rejected{};
    if (read_rejected(options.director_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    director::ListDirectorTurnsRequest request;
    request.ledger_scope = director::DirectorTurnScope{query.scope, query.session};
    request.limit = query.limit;
    request.after_seq = query.after_seq;
    request.reader = query.reader;
    if (auto valid = director::validate_list_director_turns_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.director_store->list_turns(request);
}

Result<director::DirectorCursor> read_director_cursor(const CellServiceOptions& options,
                                                      const DirectorCursorQuery& query) {
    Error rejected{};
    if (read_rejected(options.director_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    director::GetDirectorCursorRequest request;
    request.ledger_scope = director::DirectorTurnScope{query.scope, query.session};
    request.reader = query.reader;
    if (auto valid = director::validate_get_director_cursor_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.director_store->get_cursor(request);
}

Result<director::DirectorPending> list_director_pending(
    const CellServiceOptions& options, const DirectorPendingQuery& query) {
    Error rejected{};
    if (read_rejected(options.director_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    director::ListDirectorPendingRequest request;
    request.ledger_scope = director::DirectorTurnScope{query.scope, query.session};
    request.limit = query.limit;
    request.after_turn_seq = query.after_turn_seq;
    request.after_injection_seq = query.after_injection_seq;
    request.reader = query.reader;
    if (auto valid = director::validate_list_director_pending_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.director_store->list_pending(request);
}

// ── Injection -> memory translation (F5++++) ─────────────────────────────────

Result<DirectorMemoryApplyResult> apply_director_memory_translations(
    const CellServiceOptions& options,
    const ApplyDirectorMemoryTranslationsCommand& command) {
    if (!options.director_store) return unexpected(director_unavailable_error());
    if (!options.memory_store) {
        return unexpected(err("memory.unavailable", "memory service is not configured"));
    }
    director::PrepareDirectorMemoryTranslationsRequest prepare;
    prepare.tenant = command.tenant;
    prepare.limit = command.limit;
    prepare.retry_blocked = command.retry_blocked;
    prepare.actor = command.actor;
    if (auto valid =
            director::validate_prepare_director_memory_translations_request(prepare);
        !valid) {
        return unexpected(valid.error());
    }
    auto batch = options.director_store->prepare_memory_translations(prepare);
    if (!batch) return unexpected(batch.error());

    DirectorMemoryApplyResult out;
    out.truncated = batch->truncated;
    for (const auto& work : batch->items) {
        const auto& translation = work.translation;
        DirectorMemoryApplyItem item;
        item.translation = translation.translation_id;
        item.injection = translation.injection_id;
        item.scope = translation.scope;
        item.session = translation.session;
        item.injection_seq = translation.injection_seq;
        item.memory = translation.memory;
        item.status = translation.status;

        // The injection becomes an episode memory of the injecting principal in the
        // injection's session: owner = persona = actor, target session = source session.
        memory::MemoryScope scope{translation.scope.tenant, translation.scope.world,
                                  translation.owner, translation.owner,
                                  translation.session};
        memory::MemoryRevisionInput input;
        input.kind = memory::MemoryKind::episode;
        input.content = work.text;
        input.valid_from_ms = translation.created_at_ms;
        input.observed_at_ms = translation.created_at_ms;
        input.confidence = director::director_memory_confidence;
        input.importance = director::director_memory_importance;
        input.decay_half_life_ms = 0;
        input.source_seq = translation.injection_seq;
        input.inducer_version =
            std::string{director::director_memory_inducer_version};

        auto apply_memory = [&]() -> Result<memory::MemoryRevisionResult> {
            const cell::StreamKey stream{
                scope.tenant, cell::StreamId::from_bytes(scope.session.bytes())};
            const cell::CommandKey key{stream, scope.owner,
                                       memory::memory_revision_put_action,
                                       translation.memory_command};
            const auto issued_at = command_issued_at(translation.memory_command);
            if (issued_at < 0 ||
                issued_at >
                    std::numeric_limits<std::int64_t>::max() - options.identity_window_ms) {
                return unexpected(err("director.invalid_command",
                                      "memory command timestamp out of range"));
            }
            const cell::UnixMillis admission_until{issued_at + options.identity_window_ms};
            auto identity = cell::issue_identity(key, cell::UnixMillis{issued_at},
                                                 admission_until, options.signing_key);
            if (!identity) return unexpected(identity.error());
            memory::MemoryPutRevisionRequest request;
            request.scope = scope;
            request.memory = translation.memory;
            request.expected_revision = 0;
            request.input = input;
            request.identity = std::move(*identity);
            auto digest = memory::digest_memory_put_revision(request);
            if (!digest) return unexpected(digest.error());
            request.digest = *digest;
            if (auto valid = memory::validate_memory_put_revision_request(request);
                !valid) {
                return unexpected(valid.error());
            }
            return options.memory_store->put_revision(request);
        };

        auto result = apply_memory();
        if (result) {
            const auto revision = result->revision;
            item.candidate_revision = revision;
            item.memory_replayed = result->replayed;
            director::CompleteDirectorMemoryTranslationRequest complete;
            complete.tenant = translation.scope.tenant;
            complete.translation = translation.translation_id;
            complete.applied = true;
            complete.candidate_revision = revision;
            auto completion =
                options.director_store->complete_memory_translation(complete);
            if (!completion) {
                // Memory evidence holds but recording applied failed or is ambiguous;
                // leave the translation pending, the same memory command replays.
                item.unknown = true;
                item.error_code = completion.error().code;
                ++out.unknown;
                out.items.push_back(std::move(item));
                continue;
            }
            item.status = director::DirectorMemoryTranslationStatus::applied;
            if (completion->translation.candidate_revision) {
                item.candidate_revision = *completion->translation.candidate_revision;
            }
            item.error_code.clear();
            ++out.applied;
            out.items.push_back(std::move(item));
            continue;
        }
        const Error error = result.error();
        if (error.code == "memory.commit_unknown") {
            item.unknown = true;
            item.error_code = error.code;
            ++out.unknown;
            out.items.push_back(std::move(item));
            continue;
        }
        const auto code = memory_translation_error_code(error.code);
        director::CompleteDirectorMemoryTranslationRequest complete;
        complete.tenant = translation.scope.tenant;
        complete.translation = translation.translation_id;
        complete.applied = false;
        complete.error_code = code;
        auto completion = options.director_store->complete_memory_translation(complete);
        if (!completion) {
            item.unknown = true;
            item.error_code = completion.error().code;
            ++out.unknown;
            out.items.push_back(std::move(item));
            continue;
        }
        item.status = director::DirectorMemoryTranslationStatus::blocked;
        item.error_code = code;
        ++out.blocked;
        out.items.push_back(std::move(item));
    }
    return out;
}

Result<director::DirectorMemoryTranslationPage> list_director_memory_translations(
    const CellServiceOptions& options, const DirectorMemoryTranslationsQuery& query) {
    Error rejected{};
    if (read_rejected(options.director_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    director::ListDirectorMemoryTranslationsRequest request;
    request.scope = query.scope;
    request.session = query.session;
    request.status = query.status;
    request.limit = query.limit;
    request.after_translation = query.after_translation;
    request.reader = query.reader;
    if (auto valid =
            director::validate_list_director_memory_translations_request(request);
        !valid) {
        return unexpected(valid.error());
    }
    return options.director_store->list_memory_translations(request);
}

// ── World-level batch director control (F5+++++) ─────────────────────────────

DirectorBatchOutcome execute_batch_director(const CellServiceOptions& options,
                                            const BatchDirectorCommand& command) {
    Error rejected{};
    if (mutation_rejected(options.director_store, command.scope, command.actor,
                          command.command, rejected)) {
        return cell::NotCommitted{std::move(rejected)};
    }
    const char* action = nullptr;
    switch (command.action) {
        case director::DirectorBatchAction::pause:
            action = director::director_action_batch_pause;
            break;
        case director::DirectorBatchAction::resume:
            action = director::director_action_batch_resume;
            break;
        case director::DirectorBatchAction::step:
            action = director::director_action_batch_step;
            break;
        default:
            return cell::NotCommitted{
                err("director.invalid_action", "unsupported batch action")};
    }
    auto identity = issue_director_identity(options, command.scope, command.actor, action,
                                            command.command);
    if (!identity) return cell::NotCommitted{identity.error()};
    director::BatchDirectorRequest store_request;
    store_request.scope = command.scope;
    store_request.action = command.action;
    store_request.mode = command.mode;
    store_request.step_count = command.step_count;
    store_request.sessions = command.sessions;
    store_request.identity = std::move(*identity);
    auto digest = director::digest_batch_director(store_request);
    if (!digest) return cell::NotCommitted{digest.error()};
    store_request.digest = *digest;
    if (auto valid = director::validate_batch_director_request(store_request); !valid) {
        return cell::NotCommitted{valid.error()};
    }
    auto result = options.director_store->batch(store_request);
    if (result) return std::move(*result);
    std::optional<cell::UnknownCommit> unknown;
    const auto error = store_error_for(store_request.identity, result.error(), unknown);
    if (unknown) return std::move(*unknown);
    return cell::NotCommitted{error};
}

Result<director::DirectorBatchView> read_director_batch(
    const CellServiceOptions& options, const DirectorBatchQuery& query) {
    Error rejected{};
    if (read_rejected(options.director_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    director::GetDirectorBatchRequest request;
    request.scope = query.scope;
    request.batch = query.batch;
    request.reader = query.reader;
    if (auto valid = director::validate_get_director_batch_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.director_store->get_batch(request);
}

Result<director::DirectorBatchPage> list_director_batches(
    const CellServiceOptions& options, const DirectorListBatchesQuery& query) {
    Error rejected{};
    if (read_rejected(options.director_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    director::ListDirectorBatchesRequest request;
    request.scope = query.scope;
    request.limit = query.limit;
    request.after_batch = query.after_batch;
    request.reader = query.reader;
    if (auto valid = director::validate_list_director_batches_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.director_store->list_batches(request);
}

Result<director::DirectorAutonomyRun> read_director_autonomy_run(
    const CellServiceOptions& options, const DirectorAutonomyRunQuery& query) {
    Error rejected{};
    if (read_rejected(options.director_store, query.scope, query.reader, rejected)) {
        return unexpected(std::move(rejected));
    }
    director::GetAutonomyRunRequest request;
    request.ledger_scope = director::DirectorTurnScope{query.scope, query.session};
    request.reader = query.reader;
    if (auto valid = director::validate_get_autonomy_run_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.director_store->get_autonomy_run(request);
}

Result<director::DirectorAutonomyRun> save_director_autonomy_run(
    const CellServiceOptions& options, const SaveDirectorAutonomyRunCommand& command) {
    Error rejected{};
    if (read_rejected(options.director_store, command.scope, command.actor, rejected)) {
        return unexpected(std::move(rejected));
    }
    director::SaveAutonomyRunRequest request;
    request.ledger_scope = director::DirectorTurnScope{command.scope, command.session};
    request.expected_revision = command.expected_revision;
    request.next = command.next;
    // The command's scope/session own row identity; normalize the embedded copy so
    // callers never have to duplicate it consistently.
    request.next.ledger_scope = request.ledger_scope;
    request.actor = command.actor;
    if (auto valid = director::validate_save_autonomy_run_request(request); !valid) {
        return unexpected(valid.error());
    }
    return options.director_store->save_autonomy_run(request);
}

Result<director::DirectorAutonomyRun> retry_director_autonomy_run(
    const CellServiceOptions& options, const RetryDirectorAutonomyRunCommand& command) {
    Error rejected{};
    if (read_rejected(options.director_store, command.scope, command.actor, rejected)) {
        return unexpected(std::move(rejected));
    }
    if (command.session.is_nil()) {
        return unexpected(err("director.invalid_scope", "autonomy session is required"));
    }
    director::GetAutonomyRunRequest get;
    get.ledger_scope = director::DirectorTurnScope{command.scope, command.session};
    get.reader = command.actor;
    auto current = options.director_store->get_autonomy_run(get);
    if (!current) return unexpected(current.error());
    if (current->revision != command.expected_revision) {
        return unexpected(err("director.autonomy_conflict",
                              "autonomy run revision did not match"));
    }
    if (current->step_state != director::AutonomyStepState::failed) {
        return unexpected(err("director.autonomy_not_failed",
                              "only a failed autonomy step can be retried"));
    }
    director::DirectorAutonomyRun next = *current;
    next.step_state = director::AutonomyStepState::none;
    next.step_attempts = 0;
    next.step_command = CommandId{};
    next.step_error.clear();

    SaveDirectorAutonomyRunCommand save;
    save.scope = command.scope;
    save.session = command.session;
    save.expected_revision = current->revision;
    save.next = std::move(next);
    save.actor = command.actor;
    return save_director_autonomy_run(options, save);
}

} // namespace oly::cell_svc::detail

namespace oly::cell_svc {

cell::StreamId director_control_resource(const director::DirectorScope& scope) {
    return detail::control_resource(scope);
}

} // namespace oly::cell_svc
