// OLY · director: pure-domain implementation of the persistent director control plane.
//
// Every function here is deterministic and side-effect free: vocabulary mapping, state
// transition algebra, request/stored-row validation, canonical request digests and
// deterministic injection/recall identities. Storage adapters own locks, database time,
// world permission checks, receipts and the ambiguous-COMMIT mapping.
#include "oly/director/director.hpp"

#include "oly/core/hash.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oly::director {
namespace {

using Bytes = std::vector<std::byte>;

constexpr std::string_view director_injection_id_domain =
    "oly.director.injection-id.v1";
constexpr std::string_view director_recall_id_domain = "oly.director.recall-id.v1";
constexpr std::string_view director_memory_translation_id_domain =
    "oly.director.memory-translation-id.v1";
constexpr std::string_view director_memory_id_domain = "oly.director.memory-id.v1";
constexpr std::string_view director_memory_command_id_domain =
    "oly.director.memory-command-id.v1";
constexpr std::string_view director_batch_id_domain = "oly.director.batch-id.v1";
constexpr std::string_view director_batch_item_command_id_domain =
    "oly.director.batch-item-command-id.v1";

// ── Canonical byte helpers (length-framed, matching timeline/budget/world) ──

void append_u64(Bytes& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xffu));
    }
}

void append_bytes(Bytes& out, std::span<const std::byte> bytes) {
    append_u64(out, static_cast<std::uint64_t>(bytes.size()));
    out.insert(out.end(), bytes.begin(), bytes.end());
}

void append_text(Bytes& out, std::string_view text) {
    append_bytes(out, std::as_bytes(std::span{text.data(), text.size()}));
}

Ulid::Bytes first_16(const ContentId& digest) {
    Ulid::Bytes id{};
    std::copy_n(digest.bytes.begin(), id.size(), id.begin());
    return id;
}

template <typename Id>
Id derive_director_id(const cell::CommandKey& key, std::string_view domain) {
    Bytes bytes;
    append_text(bytes, domain);
    append_bytes(bytes, key.resource.tenant.bytes());
    append_bytes(bytes, key.resource.stream.bytes());
    append_bytes(bytes, key.principal.bytes());
    append_text(bytes, key.action);
    append_bytes(bytes, key.command.bytes());
    return Id::from_bytes(first_16(sha256(bytes)));
}

// ── Canonical request field helpers ─────────────────────────────────────────

Bytes text_bytes(std::string_view text) {
    Bytes out;
    out.reserve(text.size());
    for (const char raw : text) {
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(raw)));
    }
    return out;
}

Bytes u64_bytes(std::uint64_t value) {
    Bytes out(8);
    for (std::size_t i = 0; i != 8; ++i) {
        out[i] = static_cast<std::byte>((value >> (56 - i * 8)) & 0xffu);
    }
    return out;
}

template <typename Tag>
Bytes id_bytes(const UlidId<Tag>& id) {
    const auto& raw = id.bytes();
    return Bytes(raw.begin(), raw.end());
}

void add_field(cell::CanonicalRequest& canonical, std::string name, Bytes value) {
    canonical.fields.push_back(cell::RequestField{std::move(name), std::move(value)});
}

void add_text(cell::CanonicalRequest& canonical, std::string name, std::string_view text) {
    add_field(canonical, std::move(name), text_bytes(text));
}

void add_u64(cell::CanonicalRequest& canonical, std::string name, std::uint64_t value) {
    add_field(canonical, std::move(name), u64_bytes(value));
}

template <typename Tag>
void add_id(cell::CanonicalRequest& canonical, std::string name, const UlidId<Tag>& id) {
    add_field(canonical, std::move(name), id_bytes(id));
}

// Canonical requests are assembled by the small helper below to keep every digest field
// order explicit.
void start_canonical(cell::CanonicalRequest& canonical, const DirectorScope& scope,
                     SessionId session) {
    add_u64(canonical, "schema", director_request_schema_version);
    add_id(canonical, "tenant", scope.tenant);
    add_id(canonical, "world", scope.world);
    add_id(canonical, "session", session);
}

Result<void> require_digest(const cell::RequestDigest& provided,
                            Result<cell::RequestDigest> computed) {
    if (!computed.has_value()) return unexpected(computed.error());
    if (!(provided == *computed)) {
        return unexpected(err("director.identity_conflict",
                              "request digest does not match the canonical request"));
    }
    return {};
}

bool valid_kind(DirectorInjectionKind kind) noexcept {
    switch (kind) {
        case DirectorInjectionKind::narration:
        case DirectorInjectionKind::ambient:
            return true;
    }
    return false;
}

Result<void> validate_mutation(const cell::CommandIdentity& identity, std::string_view action,
                               cell::TenantId tenant) {
    return validate_director_command_identity(identity, action, tenant,
                                              identity.key.principal);
}

Result<void> validate_reader(PrincipalId reader) {
    if (reader.is_nil()) {
        return unexpected(err("director.invalid_reader", "authenticated reader is required"));
    }
    return {};
}

Result<void> validate_page_limit(std::uint32_t limit) {
    if (limit == 0 || limit > max_director_page_rows) {
        return unexpected(err("director.invalid_page",
                              "page limit is outside 1..maximum"));
    }
    return {};
}

Result<void> validate_cursor(std::optional<std::uint64_t> after_seq) {
    if (after_seq.has_value() && *after_seq == 0) {
        return unexpected(err("director.invalid_cursor",
                              "cursor must be a positive sequence number"));
    }
    return {};
}

Result<std::uint64_t> next_revision(const DirectorState& current) {
    if (current.revision >= max_director_counter) {
        return unexpected(err("director.revision_exhausted",
                              "director state revision is exhausted"));
    }
    return current.revision + 1;
}

// Pure transitions have no clock: absent timestamps become zero placeholders so the
// returned state is structurally valid and chains cleanly. Adapters replace them with
// database wall time before persisting (keeping the original created_at).
void stamp_placeholder_timestamps(DirectorState& next) {
    if (!next.created_at_ms) next.created_at_ms = 0;
    if (!next.updated_at_ms) next.updated_at_ms = *next.created_at_ms;
}

} // namespace

// ── Vocabulary ───────────────────────────────────────────────────────────────

const char* director_mode_name(DirectorMode mode) noexcept {
    switch (mode) {
        case DirectorMode::running: return "running";
        case DirectorMode::paused_autonomy: return "paused_autonomy";
        case DirectorMode::paused_full: return "paused_full";
    }
    return "";
}

std::optional<DirectorMode> director_mode_from_name(std::string_view name) noexcept {
    if (name == "running") return DirectorMode::running;
    if (name == "paused_autonomy") return DirectorMode::paused_autonomy;
    if (name == "paused_full") return DirectorMode::paused_full;
    return std::nullopt;
}

const char* director_injection_kind_name(DirectorInjectionKind kind) noexcept {
    switch (kind) {
        case DirectorInjectionKind::narration: return "narration";
        case DirectorInjectionKind::ambient: return "ambient";
    }
    return "";
}

std::optional<DirectorInjectionKind> director_injection_kind_from_name(
    std::string_view name) noexcept {
    if (name == "narration") return DirectorInjectionKind::narration;
    if (name == "ambient") return DirectorInjectionKind::ambient;
    return std::nullopt;
}

const char* director_memory_translation_status_name(
    DirectorMemoryTranslationStatus status) noexcept {
    switch (status) {
        case DirectorMemoryTranslationStatus::pending: return "pending";
        case DirectorMemoryTranslationStatus::applied: return "applied";
        case DirectorMemoryTranslationStatus::blocked: return "blocked";
    }
    return "";
}

std::optional<DirectorMemoryTranslationStatus>
director_memory_translation_status_from_name(std::string_view name) noexcept {
    if (name == "pending") return DirectorMemoryTranslationStatus::pending;
    if (name == "applied") return DirectorMemoryTranslationStatus::applied;
    if (name == "blocked") return DirectorMemoryTranslationStatus::blocked;
    return std::nullopt;
}

bool legal_director_pause_target(DirectorMode mode) noexcept {
    return mode == DirectorMode::paused_autonomy || mode == DirectorMode::paused_full;
}

// ── Scope / identity validation ─────────────────────────────────────────────

Result<void> validate_director_scope(const DirectorScope& scope) {
    if (scope.tenant.is_nil()) {
        return unexpected(err("director.invalid_scope", "tenant is required"));
    }
    if (scope.world.is_nil()) {
        return unexpected(err("director.invalid_scope", "world is required"));
    }
    return {};
}

Result<void> validate_director_session(SessionId session) {
    if (session.is_nil()) {
        return unexpected(err("director.invalid_session", "session is required"));
    }
    return {};
}

Result<void> validate_director_command_identity(const cell::CommandIdentity& identity,
                                                std::string_view expected_action,
                                                cell::TenantId tenant,
                                                PrincipalId expected_actor) {
    const auto& key = identity.key;
    if (identity.format != cell::command_identity_version ||
        key.resource.tenant.is_nil() || key.resource.tenant != tenant ||
        key.resource.stream.is_nil() || key.principal.is_nil() ||
        key.principal != expected_actor || key.command.is_nil() ||
        std::string_view(key.action) != expected_action ||
        identity.issuer_generation.value <= 0 || identity.issued_at.value < 0 ||
        identity.admission_until.value <= identity.issued_at.value ||
        identity.authentication.is_nil()) {
        return unexpected(err("director.invalid_identity",
                              "command identity does not match tenant, action or actor"));
    }
    return {};
}

// ── State / row validation ──────────────────────────────────────────────────

Result<void> validate_director_state(const DirectorState& state) {
    if (auto valid = validate_director_scope(state.scope); !valid) return valid;
    if (auto valid = validate_director_session(state.session); !valid) return valid;
    if (director_mode_name(state.mode)[0] == '\0') {
        return unexpected(err("director.invalid_state", "unknown director mode"));
    }
    if (!valid_director_rate_q16(state.rate_q16)) {
        return unexpected(err("director.invalid_state", "rate is outside 0.25..16"));
    }
    if (state.steps_issued > max_director_counter ||
        state.injections_total > max_director_counter ||
        state.recalls_total > max_director_counter ||
        state.revision > max_director_counter) {
        return unexpected(err("director.invalid_state",
                              "director counters exceed the signed 64-bit bound"));
    }
    if (state.initialized) {
        if (state.revision == 0) {
            return unexpected(err("director.invalid_state",
                                  "initialized state needs a positive revision"));
        }
        if (!state.created_at_ms.has_value() || !state.updated_at_ms.has_value()) {
            return unexpected(err("director.invalid_state",
                                  "initialized state needs created/updated timestamps"));
        }
        if (*state.created_at_ms < 0 || *state.updated_at_ms < 0 ||
            *state.updated_at_ms < *state.created_at_ms) {
            return unexpected(err("director.invalid_state",
                                  "state timestamps are inconsistent"));
        }
    } else {
        if (state.revision != 0 || state.created_at_ms.has_value() ||
            state.updated_at_ms.has_value() || state.mode != DirectorMode::paused_autonomy ||
            state.rate_q16 != director_default_rate_q16 || state.steps_issued != 0 ||
            state.injections_total != 0 || state.recalls_total != 0) {
            return unexpected(err("director.invalid_state",
                                  "uninitialized state must carry canonical defaults"));
        }
    }
    return {};
}

Result<void> validate_director_injection(const DirectorInjection& injection) {
    if (auto valid = validate_director_scope(injection.scope); !valid) return valid;
    if (auto valid = validate_director_session(injection.session); !valid) return valid;
    if (injection.injection_id.is_nil()) {
        return unexpected(err("director.invalid_injection", "injection id is required"));
    }
    if (injection.seq == 0) {
        return unexpected(err("director.invalid_injection",
                              "injection sequence must be positive"));
    }
    if (!valid_kind(injection.kind)) {
        return unexpected(err("director.invalid_injection", "unknown injection kind"));
    }
    if (!valid_director_injection_text(injection.text)) {
        return unexpected(err("director.invalid_injection",
                              "injection text is outside the bounded UTF-8 form"));
    }
    if (injection.actor.is_nil() || injection.command.is_nil()) {
        return unexpected(err("director.invalid_injection",
                              "injection actor and command are required"));
    }
    if (injection.created_at_ms < 0) {
        return unexpected(err("director.invalid_injection",
                              "injection timestamp must be non-negative"));
    }
    return {};
}

Result<void> validate_director_recall(const DirectorRecall& recall) {
    if (auto valid = validate_director_scope(recall.scope); !valid) return valid;
    if (auto valid = validate_director_session(recall.session); !valid) return valid;
    if (recall.recall_id.is_nil()) {
        return unexpected(err("director.invalid_recall", "recall id is required"));
    }
    if (recall.target_seq > max_director_counter) {
        return unexpected(err("director.invalid_recall",
                              "recall target exceeds the signed 64-bit bound"));
    }
    if (!valid_director_reason(recall.reason)) {
        return unexpected(err("director.invalid_recall",
                              "recall reason must be bounded printable ASCII"));
    }
    if (recall.actor.is_nil() || recall.command.is_nil()) {
        return unexpected(err("director.invalid_recall",
                              "recall actor and command are required"));
    }
    if (recall.created_at_ms < 0) {
        return unexpected(err("director.invalid_recall",
                              "recall timestamp must be non-negative"));
    }
    return {};
}

// ── Deterministic identities and canonical digests ──────────────────────────

DirectorInjectionId director_injection_id_for(const cell::CommandKey& key) {
    return derive_director_id<DirectorInjectionId>(key, director_injection_id_domain);
}

DirectorRecallId director_recall_id_for(const cell::CommandKey& key) {
    return derive_director_id<DirectorRecallId>(key, director_recall_id_domain);
}

Result<cell::RequestDigest> digest_pause_director(const PauseDirectorRequest& request) {
    cell::CanonicalRequest canonical{};
    start_canonical(canonical, request.scope, request.session);
    add_text(canonical, "mode", director_mode_name(request.mode));
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_resume_director(const ResumeDirectorRequest& request) {
    cell::CanonicalRequest canonical{};
    start_canonical(canonical, request.scope, request.session);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_step_director(const StepDirectorRequest& request) {
    cell::CanonicalRequest canonical{};
    start_canonical(canonical, request.scope, request.session);
    add_u64(canonical, "n", request.count);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_set_director_rate(const SetDirectorRateRequest& request) {
    cell::CanonicalRequest canonical{};
    start_canonical(canonical, request.scope, request.session);
    add_u64(canonical, "rate_q16", request.rate_q16);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_inject_director(const InjectDirectorRequest& request) {
    cell::CanonicalRequest canonical{};
    start_canonical(canonical, request.scope, request.session);
    add_text(canonical, "kind", director_injection_kind_name(request.kind));
    add_text(canonical, "text", request.text);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_recall_director(const RecallDirectorRequest& request) {
    cell::CanonicalRequest canonical{};
    start_canonical(canonical, request.scope, request.session);
    add_u64(canonical, "target_seq", request.target_seq);
    add_text(canonical, "reason", request.reason);
    return cell::digest_request(request.identity.key, canonical);
}

// ── Request validation ──────────────────────────────────────────────────────

Result<void> validate_pause_director_request(const PauseDirectorRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_director_session(request.session); !valid) return valid;
    if (!legal_director_pause_target(request.mode)) {
        return unexpected(err("director.invalid_mode",
                              "pause target must be paused_autonomy or paused_full"));
    }
    if (auto valid = validate_mutation(request.identity, director_action_pause,
                                       request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_pause_director(request));
}

Result<void> validate_resume_director_request(const ResumeDirectorRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_director_session(request.session); !valid) return valid;
    if (auto valid = validate_mutation(request.identity, director_action_resume,
                                       request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_resume_director(request));
}

Result<void> validate_step_director_request(const StepDirectorRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_director_session(request.session); !valid) return valid;
    if (!valid_director_step_count(request.count)) {
        return unexpected(err("director.invalid_step",
                              "step count must be in 1..16"));
    }
    if (auto valid = validate_mutation(request.identity, director_action_step,
                                       request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_step_director(request));
}

Result<void> validate_set_director_rate_request(const SetDirectorRateRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_director_session(request.session); !valid) return valid;
    if (!valid_director_rate_q16(request.rate_q16)) {
        return unexpected(err("director.invalid_rate",
                              "rate must be within 0.25..16"));
    }
    if (auto valid = validate_mutation(request.identity, director_action_set_rate,
                                       request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_set_director_rate(request));
}

Result<void> validate_inject_director_request(const InjectDirectorRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_director_session(request.session); !valid) return valid;
    if (!valid_kind(request.kind)) {
        return unexpected(err("director.invalid_kind", "unknown injection kind"));
    }
    if (!valid_director_injection_text(request.text)) {
        return unexpected(err("director.invalid_text",
                              "injection text must be bounded non-empty UTF-8 without control bytes"));
    }
    if (auto valid = validate_mutation(request.identity, director_action_inject,
                                       request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_inject_director(request));
}

Result<void> validate_recall_director_request(const RecallDirectorRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_director_session(request.session); !valid) return valid;
    if (request.target_seq > max_director_counter) {
        return unexpected(err("director.invalid_target",
                              "recall target exceeds the signed 64-bit bound"));
    }
    if (!valid_director_reason(request.reason)) {
        return unexpected(err("director.invalid_reason",
                              "recall reason must be bounded printable ASCII"));
    }
    if (auto valid = validate_mutation(request.identity, director_action_recall,
                                       request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_recall_director(request));
}

Result<void> validate_get_director_state_request(const GetDirectorStateRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_director_session(request.session); !valid) return valid;
    return validate_reader(request.reader);
}

Result<void> validate_list_director_injections_request(
    const ListDirectorInjectionsRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_director_session(request.session); !valid) return valid;
    if (auto valid = validate_reader(request.reader); !valid) return valid;
    if (auto valid = validate_page_limit(request.limit); !valid) return valid;
    return validate_cursor(request.after_seq);
}

Result<void> validate_list_director_recalls_request(
    const ListDirectorRecallsRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_director_session(request.session); !valid) return valid;
    if (auto valid = validate_reader(request.reader); !valid) return valid;
    if (auto valid = validate_page_limit(request.limit); !valid) return valid;
    return validate_cursor(request.after_seq);
}

// ── Pure state algebra ──────────────────────────────────────────────────────

DirectorState initial_director_state(const DirectorScope& scope, SessionId session) {
    DirectorState state;
    state.scope = scope;
    state.session = session;
    return state;
}

Result<DirectorState> apply_director_pause(const DirectorState& current,
                                           DirectorMode target) {
    if (auto valid = validate_director_state(current); !valid) {
        return unexpected(valid.error());
    }
    if (!legal_director_pause_target(target)) {
        return unexpected(err("director.invalid_mode",
                              "pause target must be paused_autonomy or paused_full"));
    }
    const bool allowed =
        current.mode == DirectorMode::running
            ? true
            : (current.mode == DirectorMode::paused_autonomy &&
               target == DirectorMode::paused_full);
    if (!allowed) {
        return unexpected(err("director.state_conflict",
                              "director cannot enter that paused mode from the current mode"));
    }
    auto revision = next_revision(current);
    if (!revision) return unexpected(revision.error());
    DirectorState next = current;
    next.mode = target;
    next.revision = *revision;
    next.initialized = true;
    stamp_placeholder_timestamps(next);
    return next;
}

Result<DirectorState> apply_director_resume(const DirectorState& current) {
    if (auto valid = validate_director_state(current); !valid) {
        return unexpected(valid.error());
    }
    if (current.mode == DirectorMode::running) {
        return unexpected(err("director.state_conflict",
                              "director is already running"));
    }
    auto revision = next_revision(current);
    if (!revision) return unexpected(revision.error());
    DirectorState next = current;
    next.mode = DirectorMode::running;
    next.revision = *revision;
    next.initialized = true;
    stamp_placeholder_timestamps(next);
    return next;
}

Result<DirectorState> apply_director_step(const DirectorState& current,
                                          std::uint32_t count) {
    if (auto valid = validate_director_state(current); !valid) {
        return unexpected(valid.error());
    }
    if (!valid_director_step_count(count)) {
        return unexpected(err("director.invalid_step", "step count must be in 1..16"));
    }
    if (current.mode == DirectorMode::running) {
        return unexpected(err("director.not_paused",
                              "manual steps require a paused director"));
    }
    if (current.steps_issued > max_director_counter - count) {
        return unexpected(err("director.amount_overflow",
                              "manual step counter would overflow signed 64-bit"));
    }
    auto revision = next_revision(current);
    if (!revision) return unexpected(revision.error());
    DirectorState next = current;
    next.steps_issued += count;
    next.revision = *revision;
    next.initialized = true;
    stamp_placeholder_timestamps(next);
    return next;
}

Result<DirectorState> apply_director_set_rate(const DirectorState& current,
                                              std::uint32_t rate_q16) {
    if (auto valid = validate_director_state(current); !valid) {
        return unexpected(valid.error());
    }
    if (!valid_director_rate_q16(rate_q16)) {
        return unexpected(err("director.invalid_rate", "rate must be within 0.25..16"));
    }
    if (rate_q16 == current.rate_q16) {
        return unexpected(err("director.state_conflict", "rate is already set to that value"));
    }
    auto revision = next_revision(current);
    if (!revision) return unexpected(revision.error());
    DirectorState next = current;
    next.rate_q16 = rate_q16;
    next.revision = *revision;
    next.initialized = true;
    stamp_placeholder_timestamps(next);
    return next;
}

Result<DirectorState> apply_director_inject(const DirectorState& current) {
    if (auto valid = validate_director_state(current); !valid) {
        return unexpected(valid.error());
    }
    if (current.injections_total >= max_director_counter) {
        return unexpected(err("director.amount_overflow",
                              "injection counter is exhausted"));
    }
    auto revision = next_revision(current);
    if (!revision) return unexpected(revision.error());
    DirectorState next = current;
    next.injections_total += 1;
    next.revision = *revision;
    next.initialized = true;
    stamp_placeholder_timestamps(next);
    return next;
}

Result<DirectorState> apply_director_recall(const DirectorState& current) {
    if (auto valid = validate_director_state(current); !valid) {
        return unexpected(valid.error());
    }
    if (current.recalls_total >= max_director_counter) {
        return unexpected(err("director.amount_overflow", "recall counter is exhausted"));
    }
    auto revision = next_revision(current);
    if (!revision) return unexpected(revision.error());
    DirectorState next = current;
    next.recalls_total += 1;
    next.revision = *revision;
    next.initialized = true;
    stamp_placeholder_timestamps(next);
    return next;
}

// ── Runtime turn ledger (F5++) ──────────────────────────────────────────────

constexpr std::string_view director_turn_id_domain = "oly.director.turn-id.v1";

Result<DirectorTurnDecision> decide_director_turn(DirectorMode mode,
                                                   std::uint32_t rate_q16,
                                                   std::uint64_t previous_accumulator,
                                                   std::uint32_t ticks) {
    if (director_mode_name(mode)[0] == '\0') {
        return unexpected(err("director.invalid_state", "unknown director mode"));
    }
    if (!valid_director_rate_q16(rate_q16)) {
        return unexpected(err("director.invalid_rate", "rate is outside 0.25..16"));
    }
    if (ticks == 0 || ticks > max_director_ticks) {
        return unexpected(err("director.invalid_ticks", "ticks must be in 1..maximum"));
    }
    if (previous_accumulator > max_director_accumulator) {
        return unexpected(err("director.invalid_accumulator",
                              "carried accumulator is out of Q16.16 range"));
    }

    // Paused modes never advance autonomously and hold the fraction unchanged: manual
    // steps are a separate control command, not an autonomous runtime tick.
    if (mode != DirectorMode::running) {
        return DirectorTurnDecision{0, previous_accumulator};
    }

    // rate_q16 <= 2^20, ticks <= 16 => product <= 2^24; plus a fraction < 2^16 cannot
    // overflow u64. Divide by the Q16.16 scale to obtain whole turns; the remainder is
    // carried to the next tick so fractional progress is exact across restart/platforms.
    const std::uint64_t total =
        previous_accumulator + static_cast<std::uint64_t>(rate_q16) * ticks;
    const std::uint64_t whole = total / director_accumulator_scale;
    const std::uint64_t fraction = total % director_accumulator_scale;
    if (whole > max_director_turns_per_tick) {
        // Saturate: the burst cap keeps a single stall from minting unbounded intent.
        return DirectorTurnDecision{max_director_turns_per_tick, max_director_accumulator};
    }
    return DirectorTurnDecision{static_cast<std::uint32_t>(whole), fraction};
}

DirectorTurnId director_turn_id_for(const cell::CommandKey& key) {
    return derive_director_id<DirectorTurnId>(key, director_turn_id_domain);
}

Result<cell::RequestDigest> digest_tick_director(const TickDirectorRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", director_request_schema_version);
    add_id(canonical, "tenant", request.ledger_scope.scope.tenant);
    add_id(canonical, "world", request.ledger_scope.scope.world);
    add_id(canonical, "session", request.ledger_scope.session);
    add_u64(canonical, "ticks", request.ticks);
    return cell::digest_request(request.identity.key, canonical);
}

Result<void> validate_director_turn_scope(const DirectorTurnScope& ledger_scope) {
    if (auto valid = validate_director_scope(ledger_scope.scope); !valid) return valid;
    return validate_director_session(ledger_scope.session);
}

Result<void> validate_director_turn(const DirectorTurn& turn) {
    if (auto valid = validate_director_turn_scope(turn.ledger_scope); !valid) return valid;
    if (turn.seq == 0 || turn.seq > max_director_turn_seq) {
        return unexpected(err("director.invalid_turn", "turn seq is out of range"));
    }
    if (director_mode_name(turn.mode)[0] == '\0') {
        return unexpected(err("director.invalid_turn", "unknown turn mode snapshot"));
    }
    if (!valid_director_rate_q16(turn.rate_q16)) {
        return unexpected(err("director.invalid_turn", "turn rate snapshot is out of range"));
    }
    if (turn.ticks == 0 || turn.ticks > max_director_ticks) {
        return unexpected(err("director.invalid_turn", "turn ticks is out of range"));
    }
    if (turn.turns > max_director_turns_per_tick) {
        return unexpected(err("director.invalid_turn", "turn grant exceeds burst cap"));
    }
    if (turn.accumulator > max_director_accumulator) {
        return unexpected(err("director.invalid_turn", "turn accumulator is out of range"));
    }
    if (turn.actor.is_nil() || turn.command.is_nil() || turn.turn_id.is_nil()) {
        return unexpected(err("director.invalid_turn", "turn identity fields are required"));
    }
    if (turn.digest.hash.is_nil()) {
        return unexpected(err("director.invalid_turn", "turn digest is required"));
    }
    if (turn.created_at_ms < 0) {
        return unexpected(err("director.invalid_turn", "turn timestamp must be non-negative"));
    }
    // A paused decision must never grant autonomous turns.
    if (turn.mode != DirectorMode::running && turn.turns != 0) {
        return unexpected(err("director.invalid_turn",
                              "paused turn snapshot cannot grant autonomous turns"));
    }
    return {};
}

Result<void> validate_tick_director_request(const TickDirectorRequest& request) {
    if (auto valid = validate_director_turn_scope(request.ledger_scope); !valid) return valid;
    if (request.ticks == 0 || request.ticks > max_director_ticks) {
        return unexpected(err("director.invalid_ticks", "ticks must be in 1..maximum"));
    }
    if (auto valid = validate_mutation(request.identity, director_action_tick,
                                       request.ledger_scope.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_tick_director(request));
}

Result<void> validate_get_director_turn_request(const GetDirectorTurnRequest& request) {
    if (auto valid = validate_director_turn_scope(request.ledger_scope); !valid) return valid;
    return validate_reader(request.reader);
}

Result<void> validate_list_director_turns_request(const ListDirectorTurnsRequest& request) {
    if (auto valid = validate_director_turn_scope(request.ledger_scope); !valid) return valid;
    if (auto valid = validate_reader(request.reader); !valid) return valid;
    if (auto valid = validate_page_limit(request.limit); !valid) return valid;
    return validate_cursor(request.after_seq);
}

// ── Consumption cursor (F5+++) ──────────────────────────────────────────────

DirectorCursor initial_director_cursor(const DirectorTurnScope& ledger_scope) {
    DirectorCursor cursor;
    cursor.ledger_scope = ledger_scope;
    return cursor;
}

Result<void> validate_director_cursor(const DirectorCursor& cursor) {
    if (auto valid = validate_director_turn_scope(cursor.ledger_scope); !valid) return valid;
    if (cursor.turn_seq > max_director_turn_seq || cursor.injection_seq > max_director_counter ||
        cursor.revision > max_director_counter) {
        return unexpected(err("director.invalid_cursor",
                              "cursor watermarks exceed the signed 64-bit bound"));
    }
    if (cursor.initialized) {
        if (cursor.revision == 0) {
            return unexpected(err("director.invalid_cursor",
                                  "initialized cursor needs a positive revision"));
        }
        if (!cursor.created_at_ms.has_value() || !cursor.updated_at_ms.has_value()) {
            return unexpected(err("director.invalid_cursor",
                                  "initialized cursor needs created/updated timestamps"));
        }
        if (*cursor.created_at_ms < 0 || *cursor.updated_at_ms < 0 ||
            *cursor.updated_at_ms < *cursor.created_at_ms) {
            return unexpected(err("director.invalid_cursor",
                                  "cursor timestamps are inconsistent"));
        }
    } else {
        if (cursor.revision != 0 || cursor.turn_seq != 0 || cursor.injection_seq != 0 ||
            cursor.created_at_ms.has_value() || cursor.updated_at_ms.has_value()) {
            return unexpected(err("director.invalid_cursor",
                                  "uninitialized cursor must carry canonical defaults"));
        }
    }
    return {};
}

Result<DirectorCursor> advance_director_cursor(const DirectorCursor& current,
                                               const std::optional<std::uint64_t>& turn_seq,
                                               const std::optional<std::uint64_t>& injection_seq,
                                               std::uint64_t latest_turn_seq,
                                               std::uint64_t latest_injection_seq) {
    if (auto valid = validate_director_cursor(current); !valid) {
        return unexpected(valid.error());
    }
    if (!turn_seq.has_value() && !injection_seq.has_value()) {
        return unexpected(err("director.invalid_ack",
                              "an ack must name at least one watermark"));
    }
    // An absent watermark keeps its value; an explicit one may hold or raise it, never
    // lower it. Recalled injections are skipped by the watermark, so any existing
    // injection sequence is a valid target.
    const bool rewind = (turn_seq.has_value() && *turn_seq < current.turn_seq) ||
                        (injection_seq.has_value() && *injection_seq < current.injection_seq);
    if (rewind) {
        return unexpected(err("director.cursor_behind",
                              "an ack may not move a watermark backwards"));
    }
    const bool turn_moves = turn_seq.has_value() && *turn_seq > current.turn_seq;
    const bool injection_moves =
        injection_seq.has_value() && *injection_seq > current.injection_seq;
    if (!turn_moves && !injection_moves) {
        return unexpected(err("director.cursor_not_advanced",
                              "an ack must move at least one watermark forward"));
    }
    // Acknowledging a turn or injection that does not exist yet would silently consume
    // future material, so the target must already be in a ledger.
    if ((turn_seq.has_value() && *turn_seq > latest_turn_seq) ||
        (injection_seq.has_value() && *injection_seq > latest_injection_seq)) {
        return unexpected(err("director.cursor_beyond_ledger",
                              "an ack may not pass the latest ledger sequence"));
    }
    if (current.revision >= max_director_counter) {
        return unexpected(err("director.revision_exhausted",
                              "consumption cursor revision is exhausted"));
    }
    DirectorCursor next = current;
    if (turn_seq.has_value()) next.turn_seq = *turn_seq;
    if (injection_seq.has_value()) next.injection_seq = *injection_seq;
    next.revision = current.revision + 1;
    next.initialized = true;
    if (!next.created_at_ms) next.created_at_ms = 0;
    if (!next.updated_at_ms) next.updated_at_ms = *next.created_at_ms;
    return next;
}

Result<cell::RequestDigest> digest_ack_director(const AckDirectorRequest& request) {
    cell::CanonicalRequest canonical{};
    start_canonical(canonical, request.ledger_scope.scope, request.ledger_scope.session);
    // An absent watermark is not part of the request: naming it (even with the value the
    // cursor already holds) is a different command and must digest differently.
    if (request.turn_seq.has_value()) add_u64(canonical, "turn_seq", *request.turn_seq);
    if (request.injection_seq.has_value()) {
        add_u64(canonical, "injection_seq", *request.injection_seq);
    }
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_recall_director_injection(
    const RecallDirectorInjectionRequest& request) {
    cell::CanonicalRequest canonical{};
    start_canonical(canonical, request.scope, request.session);
    add_u64(canonical, "injection_seq", request.injection_seq);
    add_text(canonical, "reason", request.reason);
    return cell::digest_request(request.identity.key, canonical);
}

Result<void> validate_director_cursor_ack(const DirectorCursorAck& ack) {
    if (auto valid = validate_director_turn_scope(ack.ledger_scope); !valid) return valid;
    if (ack.cursor_revision == 0 || ack.cursor_revision > max_director_counter ||
        ack.turn_seq > max_director_turn_seq || ack.injection_seq > max_director_counter) {
        return unexpected(err("director.invalid_ack",
                              "ack effect is outside the signed 64-bit bound"));
    }
    if (ack.actor.is_nil() || ack.command.is_nil()) {
        return unexpected(err("director.invalid_ack",
                              "ack actor and command are required"));
    }
    if (ack.digest.hash.is_nil()) {
        return unexpected(err("director.invalid_ack", "ack digest is required"));
    }
    if (ack.created_at_ms < 0) {
        return unexpected(err("director.invalid_ack",
                              "ack timestamp must be non-negative"));
    }
    return {};
}

Result<void> validate_director_injection_recall(const DirectorInjectionRecall& recall) {
    if (auto valid = validate_director_scope(recall.scope); !valid) return valid;
    if (auto valid = validate_director_session(recall.session); !valid) return valid;
    if (recall.recall_id.is_nil()) {
        return unexpected(err("director.invalid_recall", "recall id is required"));
    }
    if (recall.injection_seq == 0 || recall.injection_seq > max_director_counter) {
        return unexpected(err("director.invalid_recall",
                              "recalled injection sequence is out of range"));
    }
    if (!valid_director_reason(recall.reason)) {
        return unexpected(err("director.invalid_recall",
                              "recall reason must be bounded printable ASCII"));
    }
    if (recall.actor.is_nil() || recall.command.is_nil()) {
        return unexpected(err("director.invalid_recall",
                              "recall actor and command are required"));
    }
    if (recall.created_at_ms < 0) {
        return unexpected(err("director.invalid_recall",
                              "recall timestamp must be non-negative"));
    }
    return {};
}

Result<void> validate_ack_director_request(const AckDirectorRequest& request) {
    if (auto valid = validate_director_turn_scope(request.ledger_scope); !valid) return valid;
    const auto bounded = [](const std::optional<std::uint64_t>& value) {
        return !value.has_value() || *value <= max_director_counter;
    };
    if (!bounded(request.turn_seq) || !bounded(request.injection_seq)) {
        return unexpected(err("director.invalid_ack",
                              "ack watermarks exceed the signed 64-bit bound"));
    }
    if (!request.turn_seq.has_value() && !request.injection_seq.has_value()) {
        return unexpected(err("director.invalid_ack",
                              "an ack must name at least one watermark"));
    }
    if (auto valid = validate_mutation(request.identity, director_action_ack,
                                       request.ledger_scope.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_ack_director(request));
}

Result<void> validate_recall_director_injection_request(
    const RecallDirectorInjectionRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_director_session(request.session); !valid) return valid;
    if (request.injection_seq == 0 || request.injection_seq > max_director_counter) {
        return unexpected(err("director.invalid_target",
                              "recalled injection sequence is out of range"));
    }
    if (!valid_director_reason(request.reason)) {
        return unexpected(err("director.invalid_reason",
                              "recall reason must be bounded printable ASCII"));
    }
    if (auto valid = validate_mutation(request.identity, director_action_recall_injection,
                                       request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_recall_director_injection(request));
}

Result<void> validate_get_director_cursor_request(const GetDirectorCursorRequest& request) {
    if (auto valid = validate_director_turn_scope(request.ledger_scope); !valid) return valid;
    return validate_reader(request.reader);
}

Result<void> validate_list_director_pending_request(const ListDirectorPendingRequest& request) {
    if (auto valid = validate_director_turn_scope(request.ledger_scope); !valid) return valid;
    if (auto valid = validate_reader(request.reader); !valid) return valid;
    if (auto valid = validate_page_limit(request.limit); !valid) return valid;
    if (auto valid = validate_cursor(request.after_turn_seq); !valid) return valid;
    return validate_cursor(request.after_injection_seq);
}

// ── Injection -> memory translation (F5++++) ────────────────────────────────

namespace {

bool valid_director_memory_error_code(std::string_view code) {
    if (code.empty() || code.size() > max_director_memory_error_code) return false;
    for (const char c : code) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.')) {
            return false;
        }
    }
    return true;
}

} // namespace

DirectorMemoryTranslationId director_memory_translation_id_for(
    const DirectorInjectionId& injection_id) {
    Bytes material;
    append_text(material, director_memory_translation_id_domain);
    append_bytes(material, injection_id.bytes());
    return DirectorMemoryTranslationId::from_bytes(first_16(sha256(material)));
}

MemoryId director_memory_id_for(const DirectorMemoryTranslationId& translation_id) {
    Bytes material;
    append_text(material, director_memory_id_domain);
    append_bytes(material, translation_id.bytes());
    return MemoryId::from_bytes(first_16(sha256(material)));
}

CommandId director_memory_command_id_for(const DirectorMemoryTranslationId& translation_id,
                                         const CommandId& injection_command) {
    Ulid::Bytes bytes{};
    const auto& command_bytes = injection_command.bytes();
    std::copy_n(command_bytes.begin(), 6, bytes.begin());
    Bytes material;
    append_text(material, director_memory_command_id_domain);
    append_bytes(material, translation_id.bytes());
    append_bytes(material, command_bytes);
    const auto hash = sha256(material);
    std::copy_n(hash.bytes.begin(), 10, bytes.begin() + 6);
    return CommandId::from_bytes(bytes);
}

Result<void> validate_director_memory_translation(
    const DirectorMemoryTranslation& translation) {
    auto invalid = [](std::string_view message) {
        return unexpected(err("director.invalid_memory_translation",
                              std::string{message}));
    };
    if (auto valid = validate_director_scope(translation.scope); !valid) {
        return invalid(valid.error().message);
    }
    if (auto valid = validate_director_session(translation.session); !valid) {
        return invalid(valid.error().message);
    }
    if (translation.translation_id.is_nil() || translation.injection_id.is_nil() ||
        translation.memory.is_nil() || translation.owner.is_nil() ||
        translation.command.is_nil() || translation.memory_command.is_nil()) {
        return invalid("translation identifiers are required");
    }
    if (translation.injection_seq == 0 ||
        translation.injection_seq > max_director_counter) {
        return invalid("injection sequence is out of range");
    }
    if (!valid_kind(translation.kind)) return invalid("unsupported injection kind");
    if (translation.translation_id !=
            director_memory_translation_id_for(translation.injection_id) ||
        translation.memory != director_memory_id_for(translation.translation_id) ||
        translation.memory_command !=
            director_memory_command_id_for(translation.translation_id, translation.command)) {
        return invalid("deterministic translation identities do not match");
    }
    if (translation.created_at_ms < 0 ||
        translation.updated_at_ms < translation.created_at_ms) {
        return invalid("translation timestamps are invalid");
    }
    switch (translation.status) {
        case DirectorMemoryTranslationStatus::pending:
            if (!translation.error_code.empty() || translation.candidate_revision.has_value() ||
                translation.applied_at_ms.has_value()) {
                return invalid("pending translation carries terminal evidence");
            }
            break;
        case DirectorMemoryTranslationStatus::blocked:
            if (!valid_director_memory_error_code(translation.error_code) ||
                translation.candidate_revision.has_value() ||
                translation.applied_at_ms.has_value()) {
                return invalid("blocked translation requires only a bounded error code");
            }
            break;
        case DirectorMemoryTranslationStatus::applied:
            if (!translation.error_code.empty() ||
                !translation.candidate_revision.has_value() ||
                *translation.candidate_revision == 0 ||
                *translation.candidate_revision > max_director_counter ||
                !translation.applied_at_ms.has_value() ||
                *translation.applied_at_ms < translation.created_at_ms ||
                *translation.applied_at_ms > translation.updated_at_ms) {
                return invalid("applied translation requires candidate revision evidence");
            }
            break;
        default:
            return invalid("unknown translation status");
    }
    return {};
}

Result<void> validate_list_director_memory_translations_request(
    const ListDirectorMemoryTranslationsRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_director_session(request.session); !valid) return valid;
    if (auto valid = validate_reader(request.reader); !valid) return valid;
    if (request.limit == 0 || request.limit > max_director_page_rows) {
        return unexpected(err("director.invalid_page", "page limit is outside 1..maximum"));
    }
    if (request.after_translation.has_value() && request.after_translation->is_nil()) {
        return unexpected(err("director.invalid_cursor",
                              "cursor must be a non-nil translation id"));
    }
    return {};
}

Result<void> validate_prepare_director_memory_translations_request(
    const PrepareDirectorMemoryTranslationsRequest& request) {
    if (request.tenant.is_nil()) {
        return unexpected(err("director.invalid_scope", "tenant is required"));
    }
    if (request.actor.is_nil()) {
        return unexpected(err("director.invalid_actor", "authenticated actor is required"));
    }
    if (request.limit == 0 || request.limit > max_director_memory_translation_batch) {
        return unexpected(err("director.invalid_page",
                              "batch limit is outside 1..maximum"));
    }
    return {};
}

Result<void> validate_complete_director_memory_translation_request(
    const CompleteDirectorMemoryTranslationRequest& request) {
    if (request.tenant.is_nil()) {
        return unexpected(err("director.invalid_scope", "tenant is required"));
    }
    if (request.translation.is_nil()) {
        return unexpected(err("director.invalid_translation",
                              "translation id is required"));
    }
    if (request.applied) {
        if (!request.candidate_revision.has_value() ||
            *request.candidate_revision == 0 ||
            *request.candidate_revision > max_director_counter ||
            !request.error_code.empty()) {
            return unexpected(err("director.invalid_completion",
                                  "applied completion requires only a candidate revision"));
        }
    } else if (request.candidate_revision.has_value() ||
               !valid_director_memory_error_code(request.error_code)) {
        return unexpected(err("director.invalid_completion",
                              "blocked completion requires only a bounded error code"));
    }
    return {};
}

// ── World-level batch director control (F5+++++) ─────────────────────────────

const char* director_batch_action_name(DirectorBatchAction action) noexcept {
    switch (action) {
        case DirectorBatchAction::pause: return "pause";
        case DirectorBatchAction::resume: return "resume";
        case DirectorBatchAction::step: return "step";
    }
    return "";
}

std::optional<DirectorBatchAction> director_batch_action_from_name(
    std::string_view name) noexcept {
    if (name == "pause") return DirectorBatchAction::pause;
    if (name == "resume") return DirectorBatchAction::resume;
    if (name == "step") return DirectorBatchAction::step;
    return std::nullopt;
}

std::vector<SessionId> canonical_director_batch_sessions(
    const std::vector<SessionId>& sessions) {
    std::vector<SessionId> sorted = sessions;
    std::sort(sorted.begin(), sorted.end(), [](const SessionId& a, const SessionId& b) {
        return a.bytes() < b.bytes();
    });
    return sorted;
}

DirectorBatchId director_batch_id_for(const cell::CommandKey& key) {
    return derive_director_id<DirectorBatchId>(key, director_batch_id_domain);
}

CommandId director_batch_item_command_id_for(const CommandId& batch_command,
                                             const DirectorBatchId& batch_id,
                                             SessionId session) {
    Ulid::Bytes bytes{};
    const auto& command_bytes = batch_command.bytes();
    std::copy_n(command_bytes.begin(), 6, bytes.begin());
    Bytes material;
    append_text(material, director_batch_item_command_id_domain);
    append_bytes(material, batch_id.bytes());
    append_bytes(material, session.bytes());
    const auto hash = sha256(material);
    std::copy_n(hash.bytes.begin(), 10, bytes.begin() + 6);
    return CommandId::from_bytes(bytes);
}

Result<cell::RequestDigest> digest_batch_director(const BatchDirectorRequest& request) {
    cell::CanonicalRequest canonical{};
    add_u64(canonical, "schema", director_request_schema_version);
    add_id(canonical, "tenant", request.scope.tenant);
    add_id(canonical, "world", request.scope.world);
    add_text(canonical, "action", director_batch_action_name(request.action));
    if (request.action == DirectorBatchAction::pause) {
        add_text(canonical, "mode", director_mode_name(request.mode));
    } else if (request.action == DirectorBatchAction::step) {
        add_u64(canonical, "n", request.step_count);
    }
    const auto sessions = canonical_director_batch_sessions(request.sessions);
    add_u64(canonical, "session_count", sessions.size());
    Bytes sessions_bytes;
    sessions_bytes.reserve(sessions.size() * 16);
    for (const auto& session : sessions) {
        const auto& raw = session.bytes();
        sessions_bytes.insert(sessions_bytes.end(), raw.begin(), raw.end());
    }
    add_field(canonical, "sessions", std::move(sessions_bytes));
    return cell::digest_request(request.identity.key, canonical);
}

Result<void> validate_batch_director_request(const BatchDirectorRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (request.sessions.empty() || request.sessions.size() > max_director_batch_sessions) {
        return unexpected(err("director.invalid_batch",
                              "batch sessions must contain 1..maximum unique ids"));
    }
    for (const auto& session : request.sessions) {
        if (session.is_nil()) {
            return unexpected(err("director.invalid_session",
                                  "batch session ids must be non-nil"));
        }
    }
    const auto sorted = canonical_director_batch_sessions(request.sessions);
    for (std::size_t i = 1; i < sorted.size(); ++i) {
        if (sorted[i] == sorted[i - 1]) {
            return unexpected(err("director.invalid_batch",
                                  "batch sessions must be unique"));
        }
    }
    const char* action = nullptr;
    switch (request.action) {
        case DirectorBatchAction::pause:
            if (!legal_director_pause_target(request.mode)) {
                return unexpected(err("director.invalid_mode",
                                      "batch pause mode must be paused_autonomy or "
                                      "paused_full"));
            }
            action = director_action_batch_pause;
            break;
        case DirectorBatchAction::resume:
            action = director_action_batch_resume;
            break;
        case DirectorBatchAction::step:
            if (!valid_director_step_count(request.step_count)) {
                return unexpected(err("director.invalid_step",
                                      "batch step count must be in 1..16"));
            }
            action = director_action_batch_step;
            break;
        default:
            return unexpected(err("director.invalid_action", "unsupported batch action"));
    }
    if (auto valid = validate_mutation(request.identity, action, request.scope.tenant);
        !valid) {
        return valid;
    }
    return require_digest(request.digest, digest_batch_director(request));
}

Result<void> validate_director_batch(const DirectorBatch& batch) {
    if (auto valid = validate_director_scope(batch.scope); !valid) return valid;
    if (batch.batch_id.is_nil() || batch.actor.is_nil() || batch.command.is_nil()) {
        return unexpected(err("director.invalid_batch",
                              "batch identifiers are required"));
    }
    if (batch.session_count == 0 || batch.session_count > max_director_batch_sessions) {
        return unexpected(err("director.invalid_batch",
                              "batch session count is outside 1..maximum"));
    }
    if (batch.created_at_ms < 0) {
        return unexpected(err("director.invalid_batch",
                              "batch timestamp must be non-negative"));
    }
    switch (batch.action) {
        case DirectorBatchAction::pause:
            if (!batch.mode.has_value() ||
                !legal_director_pause_target(*batch.mode) ||
                batch.step_count.has_value()) {
                return unexpected(err("director.invalid_batch",
                                      "pause batch requires a legal pause mode only"));
            }
            break;
        case DirectorBatchAction::resume:
            if (batch.mode.has_value() || batch.step_count.has_value()) {
                return unexpected(err("director.invalid_batch",
                                      "resume batch carries no mode or step count"));
            }
            break;
        case DirectorBatchAction::step:
            if (batch.mode.has_value() || !batch.step_count.has_value() ||
                !valid_director_step_count(*batch.step_count)) {
                return unexpected(err("director.invalid_batch",
                                      "step batch requires a bounded step count only"));
            }
            break;
        default:
            return unexpected(err("director.invalid_action", "unsupported batch action"));
    }
    return {};
}

Result<void> validate_director_batch_item(const DirectorBatchItem& item) {
    if (auto valid = validate_director_scope(item.scope); !valid) return valid;
    if (item.batch_id.is_nil() || item.session.is_nil() || item.command.is_nil()) {
        return unexpected(err("director.invalid_batch_item",
                              "batch item identifiers are required"));
    }
    if (item.ordinal >= max_director_batch_sessions) {
        return unexpected(err("director.invalid_batch_item",
                              "batch item ordinal is out of range"));
    }
    if (item.state.scope != item.scope || item.state.session != item.session) {
        return unexpected(err("director.invalid_batch_item",
                              "batch item state does not match its scope/session"));
    }
    if (!item.state.initialized) {
        return unexpected(err("director.invalid_batch_item",
                              "batch item state must be initialized"));
    }
    return validate_director_state(item.state);
}

Result<void> validate_get_director_batch_request(const GetDirectorBatchRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (request.batch.is_nil()) {
        return unexpected(err("director.invalid_batch", "batch id is required"));
    }
    return validate_reader(request.reader);
}

Result<void> validate_list_director_batches_request(
    const ListDirectorBatchesRequest& request) {
    if (auto valid = validate_director_scope(request.scope); !valid) return valid;
    if (auto valid = validate_reader(request.reader); !valid) return valid;
    if (request.limit == 0 || request.limit > max_director_batch_page_rows) {
        return unexpected(err("director.invalid_page",
                              "batch page limit is outside 1..maximum"));
    }
    if (request.after_batch.has_value() && request.after_batch->is_nil()) {
        return unexpected(err("director.invalid_cursor",
                              "cursor must be a non-nil batch id"));
    }
    return {};
}

} // namespace oly::director
