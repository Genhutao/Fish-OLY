// OLY · director: pure-domain tests for the persistent director control plane.
//
// Everything here runs without a database, clock or network: vocabulary, bounds,
// deterministic identities, canonical digests, request/row validation and the pure state
// transition algebra. Tagged [director] so the regular CTest shards pick it up without
// OLY_PG_DSN.
#include <oly/director/director.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

using namespace oly;
using namespace oly::director;

namespace {

// ── Fixtures ───────────────────────────────────────────────────────────────

template <typename Id>
Id make_id(std::uint32_t n) {
    Ulid::Bytes bytes{};
    for (std::size_t i = 0; i != 4; ++i) {
        bytes[15 - i] = static_cast<std::byte>(n & 0xffu);
        n >>= 8;
    }
    return Id::from_bytes(bytes);
}

ContentId content_fill(unsigned char fill) {
    std::array<std::byte, 32> bytes{};
    bytes.fill(static_cast<std::byte>(fill));
    return ContentId::from_bytes(bytes);
}

cell::RequestDigest digest_fill(unsigned char fill) {
    cell::RequestDigest result;
    result.hash = content_fill(fill);
    return result;
}

cell::TenantId tenant_a() { return make_id<cell::TenantId>(0x101); }
cell::TenantId tenant_b() { return make_id<cell::TenantId>(0x102); }
cell::StreamId director_stream() { return make_id<cell::StreamId>(0x201); }
cell::StreamId other_stream() { return make_id<cell::StreamId>(0x202); }
world::WorldId world_a() { return make_id<world::WorldId>(0x301); }
world::WorldId world_b() { return make_id<world::WorldId>(0x302); }
PrincipalId principal_a() { return make_id<PrincipalId>(0x401); }
PrincipalId principal_b() { return make_id<PrincipalId>(0x402); }
CommandId command_a() { return make_id<CommandId>(0x501); }
CommandId command_b() { return make_id<CommandId>(0x502); }
SessionId session_a() { return make_id<SessionId>(0x601); }
SessionId session_b() { return make_id<SessionId>(0x602); }
DirectorInjectionId injection_a() { return make_id<DirectorInjectionId>(0x701); }
DirectorRecallId recall_a() { return make_id<DirectorRecallId>(0x702); }
DirectorTurnId turn_a() { return make_id<DirectorTurnId>(0x703); }

DirectorScope scope_a() { return DirectorScope{tenant_a(), world_a()}; }
DirectorTurnScope turn_scope_a() { return DirectorTurnScope{scope_a(), session_a()}; }
DirectorScope scope_b() { return DirectorScope{tenant_b(), world_b()}; }

cell::CommandKey command_key(std::string_view action, cell::TenantId tenant = tenant_a(),
                             PrincipalId principal = principal_a(),
                             CommandId command = command_a(),
                             cell::StreamId stream = director_stream()) {
    return cell::CommandKey{cell::StreamKey{tenant, stream}, principal, std::string(action),
                            command};
}

cell::CommandIdentity identity_for(std::string_view action,
                                   cell::TenantId tenant = tenant_a(),
                                   PrincipalId principal = principal_a(),
                                   CommandId command = command_a()) {
    cell::CommandIdentity identity;
    identity.format = cell::command_identity_version;
    identity.key = command_key(action, tenant, principal, command);
    identity.issuer_generation = cell::Generation{3};
    identity.issued_at = cell::UnixMillis{1'000};
    identity.admission_until = cell::UnixMillis{2'000};
    identity.authentication = content_fill(0xa5u);
    return identity;
}

template <typename T>
void check_error(const Result<T>& result, const char* code) {
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == code);
}

cell::RequestDigest require_digest(Result<cell::RequestDigest> computed) {
    REQUIRE(computed.has_value());
    return *computed;
}

DirectorState valid_state() {
    DirectorState state;
    state.scope = scope_a();
    state.session = session_a();
    state.initialized = true;
    state.mode = DirectorMode::running;
    state.revision = 1;
    state.created_at_ms = 100;
    state.updated_at_ms = 100;
    return state;
}

PauseDirectorRequest pause_request() {
    PauseDirectorRequest request;
    request.scope = scope_a();
    request.session = session_a();
    request.mode = DirectorMode::paused_autonomy;
    request.identity = identity_for(director_action_pause);
    request.digest = require_digest(digest_pause_director(request));
    return request;
}

ResumeDirectorRequest resume_request() {
    ResumeDirectorRequest request;
    request.scope = scope_a();
    request.session = session_a();
    request.identity = identity_for(director_action_resume);
    request.digest = require_digest(digest_resume_director(request));
    return request;
}

StepDirectorRequest step_request() {
    StepDirectorRequest request;
    request.scope = scope_a();
    request.session = session_a();
    request.count = 3;
    request.identity = identity_for(director_action_step);
    request.digest = require_digest(digest_step_director(request));
    return request;
}

SetDirectorRateRequest rate_request() {
    SetDirectorRateRequest request;
    request.scope = scope_a();
    request.session = session_a();
    request.rate_q16 = 32768;
    request.identity = identity_for(director_action_set_rate);
    request.digest = require_digest(digest_set_director_rate(request));
    return request;
}

InjectDirectorRequest inject_request() {
    InjectDirectorRequest request;
    request.scope = scope_a();
    request.session = session_a();
    request.kind = DirectorInjectionKind::narration;
    request.text = "A storm gathers over the harbor.";
    request.identity = identity_for(director_action_inject);
    request.digest = require_digest(digest_inject_director(request));
    return request;
}

RecallDirectorRequest recall_request() {
    RecallDirectorRequest request;
    request.scope = scope_a();
    request.session = session_a();
    request.target_seq = 7;
    request.reason = "out-of-character";
    request.identity = identity_for(director_action_recall);
    request.digest = require_digest(digest_recall_director(request));
    return request;
}

TickDirectorRequest tick_request(std::uint32_t ticks = 1) {
    TickDirectorRequest request;
    request.ledger_scope = turn_scope_a();
    request.ticks = ticks;
    request.identity = identity_for(director_action_tick);
    request.digest = require_digest(digest_tick_director(request));
    return request;
}

DirectorTurn valid_turn() {
    DirectorTurn turn;
    turn.turn_id = turn_a();
    turn.ledger_scope = turn_scope_a();
    turn.seq = 1;
    turn.mode = DirectorMode::running;
    turn.rate_q16 = director_default_rate_q16;
    turn.ticks = 1;
    turn.turns = 1;
    turn.accumulator = 0;
    turn.injection_watermark = 0;
    turn.recall_watermark = 0;
    turn.actor = principal_a();
    turn.command = command_a();
    turn.digest = digest_fill(0xccu);
    turn.created_at_ms = 100;
    return turn;
}

// ── 1. Vocabulary and bounds ───────────────────────────────────────────────

} // namespace

TEST_CASE("Director vocabulary maps modes and injection kinds round trip", "[director]") {
    CHECK(std::string_view{director_mode_name(DirectorMode::running)} == "running");
    CHECK(std::string_view{director_mode_name(DirectorMode::paused_autonomy)} ==
          "paused_autonomy");
    CHECK(std::string_view{director_mode_name(DirectorMode::paused_full)} == "paused_full");
    CHECK(director_mode_from_name("running") == DirectorMode::running);
    CHECK(director_mode_from_name("paused_autonomy") == DirectorMode::paused_autonomy);
    CHECK(director_mode_from_name("paused_full") == DirectorMode::paused_full);
    CHECK_FALSE(director_mode_from_name("paused").has_value());
    CHECK_FALSE(director_mode_from_name("full").has_value());
    CHECK_FALSE(director_mode_from_name("").has_value());
    CHECK(legal_director_pause_target(DirectorMode::paused_autonomy));
    CHECK(legal_director_pause_target(DirectorMode::paused_full));
    CHECK_FALSE(legal_director_pause_target(DirectorMode::running));

    CHECK(std::string_view{director_injection_kind_name(DirectorInjectionKind::narration)} ==
          "narration");
    CHECK(std::string_view{director_injection_kind_name(DirectorInjectionKind::ambient)} ==
          "ambient");
    CHECK(director_injection_kind_from_name("narration") ==
          DirectorInjectionKind::narration);
    CHECK(director_injection_kind_from_name("ambient") == DirectorInjectionKind::ambient);
    CHECK_FALSE(director_injection_kind_from_name("scene_event").has_value());
    CHECK_FALSE(director_injection_kind_from_name("").has_value());

    CHECK(director_min_rate_q16 == 16384u);
    CHECK(director_default_rate_q16 == 65536u);
    CHECK(director_max_rate_q16 == 1048576u);
    CHECK(valid_director_rate_q16(16384u));
    CHECK(valid_director_rate_q16(65536u));
    CHECK(valid_director_rate_q16(1048576u));
    CHECK_FALSE(valid_director_rate_q16(0u));
    CHECK_FALSE(valid_director_rate_q16(16383u));
    CHECK_FALSE(valid_director_rate_q16(1048577u));

    CHECK(valid_director_step_count(1u));
    CHECK(valid_director_step_count(16u));
    CHECK_FALSE(valid_director_step_count(0u));
    CHECK_FALSE(valid_director_step_count(17u));
    CHECK(max_director_counter ==
          static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()));
}

TEST_CASE("Director injection text and recall reason enforce bounded safe encodings",
          "[director]") {
    CHECK(valid_director_injection_text("hello"));
    CHECK(valid_director_injection_text("line one\nline two\r\n\ttabbed"));
    CHECK(valid_director_injection_text("雷雨将至，港口起雾。"));
    CHECK_FALSE(valid_director_injection_text(""));
    CHECK_FALSE(valid_director_injection_text(std::string(16385, 'a')));
    CHECK(valid_director_injection_text(std::string(16 * 1024, 'a')));

    const std::string with_nul{"a\0b", 3};
    CHECK_FALSE(valid_director_injection_text(with_nul));
    CHECK_FALSE(valid_director_injection_text(std::string{"bad\x01" "byte"}));
    CHECK_FALSE(valid_director_injection_text(std::string{"bad\x7f" "del"}));
    CHECK_FALSE(valid_director_injection_text("\x80"));
    CHECK_FALSE(valid_director_injection_text("\xc0\x80"));     // overlong NUL
    CHECK_FALSE(valid_director_injection_text("\xed\xa0\x80")); // surrogate
    CHECK_FALSE(valid_director_injection_text("\xf4\x90\x80\x80")); // above U+10FFFF
    CHECK_FALSE(valid_director_injection_text("\xe4\xb8"));     // truncated CJK

    CHECK(valid_director_reason(""));
    CHECK(valid_director_reason("out-of-character"));
    CHECK(valid_director_reason("retconned by director"));
    CHECK_FALSE(valid_director_reason("bad\nreason"));
    CHECK_FALSE(valid_director_reason("bad\x7f" "reason"));
    CHECK_FALSE(valid_director_reason("非ASCII"));
    CHECK_FALSE(valid_director_reason(std::string(257, 'a')));
}

// ── 2. Deterministic identities and canonical digests ──────────────────────

TEST_CASE("Director identities and request digests bind every semantic field",
          "[director]") {
    const auto key = command_key(director_action_inject);
    const auto injection_identifier = director_injection_id_for(key);
    const auto recall_identifier = director_recall_id_for(key);
    CHECK_FALSE(injection_identifier.is_nil());
    CHECK_FALSE(recall_identifier.is_nil());
    CHECK(injection_identifier.bytes() != recall_identifier.bytes());
    CHECK(director_injection_id_for(key) == injection_identifier);
    CHECK(director_recall_id_for(key) == recall_identifier);
    // The same key under a different action/principal/command/stream/tenant derives a
    // different identity.
    for (const auto& changed : {
             command_key(director_action_recall),
             command_key(director_action_inject, tenant_a(), principal_b()),
             command_key(director_action_inject, tenant_a(), principal_a(), command_b()),
             command_key(director_action_inject, tenant_b()),
             command_key(director_action_inject, tenant_a(), principal_a(), command_a(),
                         other_stream()),
         }) {
        CHECK(director_injection_id_for(changed) != injection_identifier);
        CHECK(director_recall_id_for(changed) != recall_identifier);
    }

    const auto pause_digest = require_digest(digest_pause_director(pause_request()));
    const auto resume_digest = require_digest(digest_resume_director(resume_request()));
    const auto step_digest = require_digest(digest_step_director(step_request()));
    const auto rate_digest = require_digest(digest_set_director_rate(rate_request()));
    const auto inject_digest = require_digest(digest_inject_director(inject_request()));
    const auto recall_digest = require_digest(digest_recall_director(recall_request()));
    CHECK(pause_digest != resume_digest);
    CHECK(step_digest != rate_digest);
    CHECK(inject_digest != recall_digest);
    CHECK(pause_digest != inject_digest);

    // Every semantic field changes its digest.
    auto pause = pause_request();
    pause.mode = DirectorMode::paused_full;
    CHECK(require_digest(digest_pause_director(pause)) != pause_digest);
    pause = pause_request();
    pause.session = session_b();
    CHECK(require_digest(digest_pause_director(pause)) != pause_digest);
    pause = pause_request();
    pause.scope.world = world_b();
    CHECK(require_digest(digest_pause_director(pause)) != pause_digest);

    auto step = step_request();
    step.count = 4;
    CHECK(require_digest(digest_step_director(step)) != step_digest);

    auto rate = rate_request();
    rate.rate_q16 = 65536;
    CHECK(require_digest(digest_set_director_rate(rate)) != rate_digest);

    auto inject = inject_request();
    inject.kind = DirectorInjectionKind::ambient;
    CHECK(require_digest(digest_inject_director(inject)) != inject_digest);
    inject = inject_request();
    inject.text = "A storm gathers over the harbor?";
    CHECK(require_digest(digest_inject_director(inject)) != inject_digest);

    auto recall = recall_request();
    recall.target_seq = 8;
    CHECK(require_digest(digest_recall_director(recall)) != recall_digest);
    recall = recall_request();
    recall.reason = "retconned";
    CHECK(require_digest(digest_recall_director(recall)) != recall_digest);

    // The signed command identity contributes through the complete key.
    auto other_identity = inject_request();
    other_identity.identity = identity_for(director_action_inject, tenant_a(), principal_b());
    CHECK(require_digest(digest_inject_director(other_identity)) != inject_digest);
}

// ── 3. Request validation ──────────────────────────────────────────────────

TEST_CASE("Director mutation requests validate shape, action identity and digest",
          "[director]") {
    CHECK(validate_pause_director_request(pause_request()).has_value());
    CHECK(validate_resume_director_request(resume_request()).has_value());
    CHECK(validate_step_director_request(step_request()).has_value());
    CHECK(validate_set_director_rate_request(rate_request()).has_value());
    CHECK(validate_inject_director_request(inject_request()).has_value());
    CHECK(validate_recall_director_request(recall_request()).has_value());

    auto pause = pause_request();
    pause.digest.hash = content_fill(0x11u);
    check_error(validate_pause_director_request(pause), "director.identity_conflict");

    auto step = step_request();
    step.digest.hash = content_fill(0x12u);
    check_error(validate_step_director_request(step), "director.identity_conflict");

    auto rate = rate_request();
    rate.digest.hash = content_fill(0x13u);
    check_error(validate_set_director_rate_request(rate), "director.identity_conflict");

    auto inject = inject_request();
    inject.digest.hash = content_fill(0x14u);
    check_error(validate_inject_director_request(inject), "director.identity_conflict");

    auto recall = recall_request();
    recall.digest.hash = content_fill(0x15u);
    check_error(validate_recall_director_request(recall), "director.identity_conflict");

    // Wrong action / actor / tenant / invalid identity shape.
    auto wrong_action = resume_request();
    wrong_action.identity = identity_for(director_action_pause);
    check_error(validate_resume_director_request(wrong_action), "director.invalid_identity");

    auto wrong_actor = pause_request();
    wrong_actor.identity = identity_for(director_action_pause, tenant_a(), principal_b());
    // The complete CommandKey is bound by the digest, so replacing the principal without
    // recomputing the digest is an identity conflict rather than an invalid shape.
    check_error(validate_pause_director_request(wrong_actor), "director.identity_conflict");

    auto wrong_tenant = pause_request();
    wrong_tenant.identity = identity_for(director_action_pause, tenant_b());
    check_error(validate_pause_director_request(wrong_tenant), "director.invalid_identity");

    auto nil_session = pause_request();
    nil_session.session = SessionId{};
    check_error(validate_pause_director_request(nil_session), "director.invalid_session");

    auto nil_world = pause_request();
    nil_world.scope.world = world::WorldId{};
    check_error(validate_pause_director_request(nil_world), "director.invalid_scope");

    auto nil_tenant = pause_request();
    nil_tenant.scope.tenant = cell::TenantId{};
    check_error(validate_pause_director_request(nil_tenant), "director.invalid_scope");

    // Command-specific bounds.
    auto pause_running = pause_request();
    pause_running.mode = DirectorMode::running;
    check_error(validate_pause_director_request(pause_running), "director.invalid_mode");

    auto step_zero = step_request();
    step_zero.count = 0;
    check_error(validate_step_director_request(step_zero), "director.invalid_step");
    auto step_big = step_request();
    step_big.count = 17;
    check_error(validate_step_director_request(step_big), "director.invalid_step");

    auto rate_low = rate_request();
    rate_low.rate_q16 = 16383;
    check_error(validate_set_director_rate_request(rate_low), "director.invalid_rate");
    auto rate_high = rate_request();
    rate_high.rate_q16 = 1048577;
    check_error(validate_set_director_rate_request(rate_high), "director.invalid_rate");

    auto inject_bad_kind = inject_request();
    inject_bad_kind.kind = static_cast<DirectorInjectionKind>(99);
    check_error(validate_inject_director_request(inject_bad_kind), "director.invalid_kind");
    auto inject_empty = inject_request();
    inject_empty.text.clear();
    check_error(validate_inject_director_request(inject_empty), "director.invalid_text");
    auto inject_nul = inject_request();
    inject_nul.text = std::string{"a\0b", 3};
    check_error(validate_inject_director_request(inject_nul), "director.invalid_text");

    auto recall_future = recall_request();
    recall_future.target_seq = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1;
    check_error(validate_recall_director_request(recall_future), "director.invalid_target");
    auto recall_bad_reason = recall_request();
    recall_bad_reason.reason = "非ASCII";
    check_error(validate_recall_director_request(recall_bad_reason), "director.invalid_reason");

    // Read shape checks.
    GetDirectorStateRequest get;
    get.scope = scope_a();
    get.session = session_a();
    get.reader = principal_a();
    CHECK(validate_get_director_state_request(get).has_value());
    get.reader = PrincipalId{};
    check_error(validate_get_director_state_request(get), "director.invalid_reader");

    ListDirectorInjectionsRequest list;
    list.scope = scope_a();
    list.session = session_a();
    list.reader = principal_a();
    CHECK(validate_list_director_injections_request(list).has_value());
    list.limit = 0;
    check_error(validate_list_director_injections_request(list), "director.invalid_page");
    list.limit = max_director_page_rows + 1;
    check_error(validate_list_director_injections_request(list), "director.invalid_page");
    list.limit = max_director_page_rows;
    list.after_seq = 0;
    check_error(validate_list_director_injections_request(list), "director.invalid_cursor");
    list.after_seq = 5;
    CHECK(validate_list_director_injections_request(list).has_value());

    ListDirectorRecallsRequest recalls;
    recalls.scope = scope_a();
    recalls.session = session_a();
    recalls.reader = principal_a();
    CHECK(validate_list_director_recalls_request(recalls).has_value());
    recalls.after_seq = 0;
    check_error(validate_list_director_recalls_request(recalls), "director.invalid_cursor");
    recalls.after_seq = std::nullopt;
    recalls.reader = PrincipalId{};
    check_error(validate_list_director_recalls_request(recalls), "director.invalid_reader");
}

// ── 4. Stored row validation ───────────────────────────────────────────────

TEST_CASE("Director state and immutable row validators reject inconsistent values",
          "[director]") {
    const auto fresh = initial_director_state(scope_a(), session_a());
    CHECK_FALSE(fresh.initialized);
    CHECK(fresh.mode == DirectorMode::paused_autonomy);
    CHECK(fresh.rate_q16 == director_default_rate_q16);
    CHECK(fresh.revision == 0);
    CHECK_FALSE(fresh.created_at_ms.has_value());
    CHECK(validate_director_state(fresh).has_value());

    auto bad = fresh;
    bad.revision = 1;
    check_error(validate_director_state(bad), "director.invalid_state");
    bad = fresh;
    bad.initialized = true;
    check_error(validate_director_state(bad), "director.invalid_state");
    bad = fresh;
    bad.mode = DirectorMode::running;
    check_error(validate_director_state(bad), "director.invalid_state");
    bad = fresh;
    bad.mode = DirectorMode::paused_full;
    check_error(validate_director_state(bad), "director.invalid_state");
    bad = fresh;
    bad.rate_q16 = 1;
    check_error(validate_director_state(bad), "director.invalid_state");
    bad = fresh;
    bad.session = SessionId{};
    check_error(validate_director_state(bad), "director.invalid_session");
    bad = fresh;
    bad.scope.tenant = cell::TenantId{};
    check_error(validate_director_state(bad), "director.invalid_scope");

    auto state = valid_state();
    CHECK(validate_director_state(state).has_value());
    state.mode = static_cast<DirectorMode>(42);
    check_error(validate_director_state(state), "director.invalid_state");
    state = valid_state();
    state.rate_q16 = 100;
    check_error(validate_director_state(state), "director.invalid_state");
    state = valid_state();
    state.revision = 0;
    check_error(validate_director_state(state), "director.invalid_state");
    state = valid_state();
    state.updated_at_ms = 99;
    check_error(validate_director_state(state), "director.invalid_state");
    state = valid_state();
    state.created_at_ms = std::nullopt;
    check_error(validate_director_state(state), "director.invalid_state");
    state = valid_state();
    state.steps_issued = max_director_counter + 1;
    check_error(validate_director_state(state), "director.invalid_state");
    state = valid_state();
    state.mode = DirectorMode::paused_full;
    state.rate_q16 = director_max_rate_q16;
    state.steps_issued = 16;
    state.injections_total = 2;
    state.recalls_total = 1;
    state.revision = 99;
    state.updated_at_ms = 200;
    CHECK(validate_director_state(state).has_value());

    DirectorInjection injection;
    injection.injection_id = injection_a();
    injection.scope = scope_a();
    injection.session = session_a();
    injection.seq = 1;
    injection.kind = DirectorInjectionKind::ambient;
    injection.text = "mist";
    injection.actor = principal_a();
    injection.command = command_a();
    injection.digest.hash = content_fill(0x21u);
    injection.created_at_ms = 123;
    CHECK(validate_director_injection(injection).has_value());
    auto bad_injection = injection;
    bad_injection.injection_id = DirectorInjectionId{};
    check_error(validate_director_injection(bad_injection), "director.invalid_injection");
    bad_injection = injection;
    bad_injection.seq = 0;
    check_error(validate_director_injection(bad_injection), "director.invalid_injection");
    bad_injection = injection;
    bad_injection.kind = static_cast<DirectorInjectionKind>(7);
    check_error(validate_director_injection(bad_injection), "director.invalid_injection");
    bad_injection = injection;
    bad_injection.text = "bad\x01";
    check_error(validate_director_injection(bad_injection), "director.invalid_injection");
    bad_injection = injection;
    bad_injection.actor = PrincipalId{};
    check_error(validate_director_injection(bad_injection), "director.invalid_injection");

    DirectorRecall recall;
    recall.recall_id = recall_a();
    recall.scope = scope_a();
    recall.session = session_a();
    recall.target_seq = 4;
    recall.reason = "note";
    recall.actor = principal_a();
    recall.command = command_a();
    recall.digest.hash = content_fill(0x22u);
    recall.created_at_ms = 321;
    CHECK(validate_director_recall(recall).has_value());
    auto bad_recall = recall;
    bad_recall.recall_id = DirectorRecallId{};
    check_error(validate_director_recall(bad_recall), "director.invalid_recall");
    bad_recall = recall;
    bad_recall.reason = "bad\n";
    check_error(validate_director_recall(bad_recall), "director.invalid_recall");
    bad_recall = recall;
    bad_recall.created_at_ms = -1;
    check_error(validate_director_recall(bad_recall), "director.invalid_recall");
}

// ── 5. Pure state transitions ──────────────────────────────────────────────

TEST_CASE("Director pause/resume state machine only allows monotone restriction",
          "[director]") {
    auto state = initial_director_state(scope_a(), session_a());
    CHECK(state.mode == DirectorMode::paused_autonomy);
    check_error(apply_director_pause(state, DirectorMode::paused_autonomy),
                "director.state_conflict");

    auto running = apply_director_resume(state);
    REQUIRE(running.has_value());
    CHECK(running->mode == DirectorMode::running);
    CHECK(running->revision == 1);

    auto paused = apply_director_pause(*running, DirectorMode::paused_autonomy);
    REQUIRE(paused.has_value());
    CHECK(paused->mode == DirectorMode::paused_autonomy);
    CHECK(paused->initialized);
    CHECK(paused->revision == 2);
    CHECK(paused->scope == state.scope);
    CHECK(paused->session == state.session);
    CHECK(validate_director_state(*paused).has_value());

    // Same mode / de-escalation from full are conflicts, not silent no-ops.
    check_error(apply_director_pause(*paused, DirectorMode::paused_autonomy),
                "director.state_conflict");
    auto frozen = apply_director_pause(*paused, DirectorMode::paused_full);
    REQUIRE(frozen.has_value());
    CHECK(frozen->mode == DirectorMode::paused_full);
    CHECK(frozen->revision == 3);
    check_error(apply_director_pause(*frozen, DirectorMode::paused_full),
                "director.state_conflict");
    check_error(apply_director_pause(*frozen, DirectorMode::paused_autonomy),
                "director.state_conflict");

    auto resumed = apply_director_resume(*frozen);
    REQUIRE(resumed.has_value());
    CHECK(resumed->mode == DirectorMode::running);
    CHECK(resumed->revision == 4);
    check_error(apply_director_resume(*resumed), "director.state_conflict");
    CHECK(apply_director_resume(state).has_value());
    check_error(apply_director_pause(state, DirectorMode::running), "director.invalid_mode");
    check_error(apply_director_pause(*frozen, DirectorMode::running),
                "director.invalid_mode");

    // Direct pause(full) from running is allowed, then resume restores running.
    auto direct_full = apply_director_pause(state, DirectorMode::paused_full);
    REQUIRE(direct_full.has_value());
    CHECK(direct_full->mode == DirectorMode::paused_full);
    auto direct_resumed = apply_director_resume(*direct_full);
    REQUIRE(direct_resumed.has_value());
    CHECK(direct_resumed->mode == DirectorMode::running);
    CHECK(direct_resumed->revision == 2);
}

TEST_CASE("Director step, rate and counters validate state and signed 64-bit bounds",
          "[director]") {
    auto state = initial_director_state(scope_a(), session_a());
    check_error(apply_director_step(state, 0), "director.invalid_step");
    check_error(apply_director_step(state, 17), "director.invalid_step");

    auto running = apply_director_resume(state);
    REQUIRE(running.has_value());
    check_error(apply_director_step(*running, 1), "director.not_paused");
    auto paused = apply_director_pause(*running, DirectorMode::paused_autonomy);
    REQUIRE(paused.has_value());
    auto stepped = apply_director_step(*paused, 3);
    REQUIRE(stepped.has_value());
    CHECK(stepped->mode == DirectorMode::paused_autonomy);
    CHECK(stepped->steps_issued == 3);
    CHECK(stepped->revision == 3);
    CHECK(validate_director_state(*stepped).has_value());
    auto stepped_again = apply_director_step(*stepped, 16);
    REQUIRE(stepped_again.has_value());
    CHECK(stepped_again->steps_issued == 19);
    CHECK(stepped_again->revision == 4);

    // Once full-paused, steps still remain manual (read-only freeze applies to session
    // user commands, not to the director); missing/invalid counts are still rejected.
    auto full = apply_director_pause(*stepped_again, DirectorMode::paused_full);
    REQUIRE(full.has_value());
    auto full_step = apply_director_step(*full, 1);
    REQUIRE(full_step.has_value());
    CHECK(full_step->steps_issued == 20);
    CHECK(full_step->mode == DirectorMode::paused_full);

    auto near_limit = *paused;
    near_limit.steps_issued = max_director_counter - 2;
    auto ok_step = apply_director_step(near_limit, 2);
    REQUIRE(ok_step.has_value());
    CHECK(ok_step->steps_issued == max_director_counter);
    check_error(apply_director_step(*ok_step, 1), "director.amount_overflow");

    // Rate can change while running or paused; same value and out-of-range fail.
    auto rated = apply_director_set_rate(state, 32768);
    REQUIRE(rated.has_value());
    CHECK(rated->rate_q16 == 32768);
    CHECK(rated->mode == DirectorMode::paused_autonomy);
    CHECK(rated->initialized);
    CHECK(rated->revision == 1);
    CHECK(validate_director_state(*rated).has_value());
    check_error(apply_director_set_rate(*rated, 32768), "director.state_conflict");
    check_error(apply_director_set_rate(*rated, 16383), "director.invalid_rate");
    check_error(apply_director_set_rate(*rated, 1048577), "director.invalid_rate");
    auto re_rated = apply_director_set_rate(*full_step, 1048576);
    REQUIRE(re_rated.has_value());
    CHECK(re_rated->rate_q16 == 1048576);
    CHECK(re_rated->mode == DirectorMode::paused_full);
    CHECK(re_rated->steps_issued == 20);

    auto injected = apply_director_inject(state);
    REQUIRE(injected.has_value());
    CHECK(injected->injections_total == 1);
    CHECK(injected->revision == 1);
    CHECK(injected->mode == DirectorMode::paused_autonomy);
    auto injected_two = apply_director_inject(*injected);
    REQUIRE(injected_two.has_value());
    CHECK(injected_two->injections_total == 2);
    CHECK(injected_two->revision == 2);
    auto recalled = apply_director_recall(*injected_two);
    REQUIRE(recalled.has_value());
    CHECK(recalled->recalls_total == 1);
    CHECK(recalled->injections_total == 2);
    CHECK(recalled->revision == 3);

    auto exhausted = *injected;
    exhausted.injections_total = max_director_counter;
    check_error(apply_director_inject(exhausted), "director.amount_overflow");
    exhausted = *injected;
    exhausted.recalls_total = max_director_counter;
    check_error(apply_director_recall(exhausted), "director.amount_overflow");

    // Maxed revision cannot advance further.
    auto max_revision = valid_state();
    max_revision.revision = max_director_counter;
    check_error(apply_director_pause(max_revision, DirectorMode::paused_full),
                "director.revision_exhausted");
    check_error(apply_director_resume(valid_state()), "director.state_conflict");
}

// ── 7. Runtime turn decision algebra ───────────────────────────────────────

TEST_CASE("Director turn decision applies Q16.16 rate with bounded burst", "[director]") {
    // 1.0 rate, one beat, no carried fraction -> exactly one turn, zero remainder.
    auto one = decide_director_turn(DirectorMode::running, director_default_rate_q16, 0, 1);
    REQUIRE(one.has_value());
    CHECK(one->turns == 1);
    CHECK(one->accumulator == 0);

    // 0.5 rate accumulates a half turn: no turn on beat 1, one turn with remainder on beat 2.
    const std::uint32_t half = director_default_rate_q16 / 2; // 32768
    auto h1 = decide_director_turn(DirectorMode::running, half, 0, 1);
    REQUIRE(h1.has_value());
    CHECK(h1->turns == 0);
    CHECK(h1->accumulator == half);
    auto h2 = decide_director_turn(DirectorMode::running, half, h1->accumulator, 1);
    REQUIRE(h2.has_value());
    CHECK(h2->turns == 1);
    CHECK(h2->accumulator == 0);

    // Fraction is carried exactly across ticks (two beats at 0.5 == one whole turn).
    auto two_beats = decide_director_turn(DirectorMode::running, half, 0, 2);
    REQUIRE(two_beats.has_value());
    CHECK(two_beats->turns == 1);
    CHECK(two_beats->accumulator == 0);

    // Paused modes never grant autonomous turns and hold the fraction unchanged.
    auto pa = decide_director_turn(DirectorMode::paused_autonomy, director_default_rate_q16,
                                   half, 4);
    REQUIRE(pa.has_value());
    CHECK(pa->turns == 0);
    CHECK(pa->accumulator == half);
    auto pf = decide_director_turn(DirectorMode::paused_full, director_default_rate_q16, 0, 4);
    REQUIRE(pf.has_value());
    CHECK(pf->turns == 0);
    CHECK(pf->accumulator == 0);

    // Burst cap: 16.0 rate over 16 beats would be 256 turns; clamped to 16 with saturated
    // fraction so one stall cannot mint an unbounded grant.
    auto burst = decide_director_turn(DirectorMode::running, director_max_rate_q16,
                                      0, max_director_ticks);
    REQUIRE(burst.has_value());
    CHECK(burst->turns == max_director_turns_per_tick);
    CHECK(burst->accumulator == max_director_accumulator);
}

TEST_CASE("Director turn decision rejects out-of-range inputs", "[director]") {
    check_error(decide_director_turn(DirectorMode::running, director_default_rate_q16, 0, 0),
                "director.invalid_ticks");
    check_error(decide_director_turn(DirectorMode::running, director_default_rate_q16, 0,
                                     max_director_ticks + 1),
                "director.invalid_ticks");
    check_error(decide_director_turn(DirectorMode::running, 0, 0, 1),
                "director.invalid_rate");
    check_error(decide_director_turn(DirectorMode::running, director_default_rate_q16,
                                     max_director_accumulator + 1, 1),
                "director.invalid_accumulator");
    check_error(decide_director_turn(static_cast<DirectorMode>(99),
                                     director_default_rate_q16, 0, 1),
                "director.invalid_state");
}

TEST_CASE("Director turn identities and tick digests bind every semantic field",
          "[director]") {
    const auto id = director_turn_id_for(command_key(director_action_tick));
    CHECK_FALSE(id.is_nil());
    const auto id_two = director_turn_id_for(
        command_key(director_action_tick, tenant_a(), principal_a(), command_b()));
    CHECK(id != id_two);

    auto request = tick_request(4);
    const auto digest = require_digest(digest_tick_director(request));
    auto changed = request;
    changed.ticks = 5;
    CHECK_FALSE(digest == require_digest(digest_tick_director(changed)));
    auto other_session = request;
    other_session.ledger_scope.session = session_b();
    CHECK_FALSE(digest == require_digest(digest_tick_director(other_session)));
}

TEST_CASE("Director turn row and request validators enforce shape and identity",
          "[director]") {
    auto turn = valid_turn();
    REQUIRE(validate_director_turn(turn).has_value());

    // A paused snapshot cannot claim autonomous turns.
    auto paused = turn;
    paused.mode = DirectorMode::paused_full;
    check_error(validate_director_turn(paused), "director.invalid_turn");
    paused.turns = 0;
    REQUIRE(validate_director_turn(paused).has_value());

    auto bad_seq = turn;
    bad_seq.seq = 0;
    check_error(validate_director_turn(bad_seq), "director.invalid_turn");
    auto bad_acc = turn;
    bad_acc.accumulator = max_director_accumulator + 1;
    check_error(validate_director_turn(bad_acc), "director.invalid_turn");
    auto bad_ticks = turn;
    bad_ticks.ticks = max_director_ticks + 1;
    check_error(validate_director_turn(bad_ticks), "director.invalid_turn");
    auto bad_actor = turn;
    bad_actor.actor = PrincipalId{};
    check_error(validate_director_turn(bad_actor), "director.invalid_turn");

    auto request = tick_request(3);
    REQUIRE(validate_tick_director_request(request).has_value());
    auto bad_tick = request;
    bad_tick.digest = digest_fill(0x11u);
    check_error(validate_tick_director_request(bad_tick), "director.identity_conflict");
    auto zero_tick = tick_request(0);
    check_error(validate_tick_director_request(zero_tick), "director.invalid_ticks");

    GetDirectorTurnRequest get;
    get.ledger_scope = turn_scope_a();
    get.reader = principal_a();
    REQUIRE(validate_get_director_turn_request(get).has_value());
    get.reader = PrincipalId{};
    check_error(validate_get_director_turn_request(get), "director.invalid_reader");

    ListDirectorTurnsRequest list;
    list.ledger_scope = turn_scope_a();
    list.reader = principal_a();
    REQUIRE(validate_list_director_turns_request(list).has_value());
    list.limit = 0;
    check_error(validate_list_director_turns_request(list), "director.invalid_page");
    list = ListDirectorTurnsRequest{};
    list.ledger_scope = turn_scope_a();
    list.reader = principal_a();
    list.after_seq = 0;
    check_error(validate_list_director_turns_request(list), "director.invalid_cursor");
}

// ── 8. Consumption cursor (F5+++) ───────────────────────────────────────────

namespace {

AckDirectorRequest ack_request(std::optional<std::uint64_t> turn_seq,
                               std::optional<std::uint64_t> injection_seq) {
    AckDirectorRequest request;
    request.ledger_scope = turn_scope_a();
    request.turn_seq = turn_seq;
    request.injection_seq = injection_seq;
    request.identity = identity_for(director_action_ack);
    request.digest = require_digest(digest_ack_director(request));
    return request;
}

RecallDirectorInjectionRequest recall_injection_request(std::uint64_t injection_seq,
                                                        std::string reason) {
    RecallDirectorInjectionRequest request;
    request.scope = scope_a();
    request.session = session_a();
    request.injection_seq = injection_seq;
    request.reason = std::move(reason);
    request.identity = identity_for(director_action_recall_injection);
    request.digest = require_digest(digest_recall_director_injection(request));
    return request;
}

DirectorCursorAck valid_cursor_ack() {
    DirectorCursorAck ack;
    ack.ledger_scope = turn_scope_a();
    ack.turn_seq = 2;
    ack.injection_seq = 1;
    ack.cursor_revision = 1;
    ack.actor = principal_a();
    ack.command = command_a();
    ack.digest = digest_fill(0x41u);
    ack.created_at_ms = 100;
    return ack;
}

} // namespace

TEST_CASE("Director cursor advances strictly forward inside the ledgers", "[director]") {
    const auto fresh = initial_director_cursor(turn_scope_a());
    CHECK_FALSE(fresh.initialized);
    CHECK(fresh.turn_seq == 0);
    CHECK(fresh.injection_seq == 0);
    CHECK(fresh.revision == 0);
    CHECK_FALSE(fresh.created_at_ms.has_value());
    CHECK_FALSE(fresh.updated_at_ms.has_value());
    CHECK(fresh.ledger_scope == turn_scope_a());
    REQUIRE(validate_director_cursor(fresh).has_value());

    // The canonical default rejects every non-default field.
    auto bad = fresh;
    bad.revision = 1;
    check_error(validate_director_cursor(bad), "director.invalid_cursor");
    bad = fresh;
    bad.turn_seq = 1;
    check_error(validate_director_cursor(bad), "director.invalid_cursor");
    bad = fresh;
    bad.injection_seq = 1;
    check_error(validate_director_cursor(bad), "director.invalid_cursor");
    bad = fresh;
    bad.initialized = true;
    check_error(validate_director_cursor(bad), "director.invalid_cursor");
    bad = fresh;
    bad.created_at_ms = 5;
    check_error(validate_director_cursor(bad), "director.invalid_cursor");
    bad = fresh;
    bad.ledger_scope.session = SessionId{};
    check_error(validate_director_cursor(bad), "director.invalid_session");
    bad = fresh;
    bad.ledger_scope.scope.world = world::WorldId{};
    check_error(validate_director_cursor(bad), "director.invalid_scope");
    bad = fresh;
    bad.ledger_scope.scope.tenant = cell::TenantId{};
    check_error(validate_director_cursor(bad), "director.invalid_scope");

    // Naming no watermark is not an ack.
    check_error(advance_director_cursor(fresh, std::nullopt, std::nullopt, 3, 2),
                "director.invalid_ack");

    // Turn only: the first ack materializes revision 1 with placeholder timestamps.
    auto turn_one = advance_director_cursor(fresh, std::uint64_t{2}, std::nullopt, 3, 2);
    REQUIRE(turn_one.has_value());
    CHECK(turn_one->turn_seq == 2);
    CHECK(turn_one->injection_seq == 0);
    CHECK(turn_one->revision == 1);
    CHECK(turn_one->initialized);
    CHECK(turn_one->ledger_scope == turn_scope_a());
    REQUIRE(turn_one->created_at_ms.has_value());
    CHECK(turn_one->updated_at_ms == turn_one->created_at_ms);
    REQUIRE(validate_director_cursor(*turn_one).has_value());

    // Injection only: the turn watermark is untouched and the creation time survives.
    auto injection_one =
        advance_director_cursor(*turn_one, std::nullopt, std::uint64_t{1}, 3, 2);
    REQUIRE(injection_one.has_value());
    CHECK(injection_one->turn_seq == 2);
    CHECK(injection_one->injection_seq == 1);
    CHECK(injection_one->revision == 2);
    CHECK(injection_one->created_at_ms == turn_one->created_at_ms);

    // Both at once; holding one watermark while the other moves is a valid ack.
    auto both =
        advance_director_cursor(*injection_one, std::uint64_t{2}, std::uint64_t{2}, 3, 2);
    REQUIRE(both.has_value());
    CHECK(both->turn_seq == 2);
    CHECK(both->injection_seq == 2);
    CHECK(both->revision == 3);
    REQUIRE(validate_director_cursor(*both).has_value());

    // An initialized cursor needs a positive revision and consistent timestamps.
    auto row = *both;
    row.revision = 0;
    check_error(validate_director_cursor(row), "director.invalid_cursor");
    row = *both;
    row.created_at_ms = std::nullopt;
    check_error(validate_director_cursor(row), "director.invalid_cursor");
    row = *both;
    row.updated_at_ms = *row.created_at_ms - 1;
    check_error(validate_director_cursor(row), "director.invalid_cursor");
    row = *both;
    row.turn_seq = max_director_turn_seq + 1;
    check_error(validate_director_cursor(row), "director.invalid_cursor");
    row = *both;
    row.injection_seq = max_director_counter + 1;
    check_error(validate_director_cursor(row), "director.invalid_cursor");

    // Holding both watermarks moves nothing.
    check_error(advance_director_cursor(*both, std::uint64_t{2}, std::uint64_t{2}, 3, 2),
                "director.cursor_not_advanced");
    // Rewinding either watermark is rejected, alone and alongside a valid move.
    check_error(advance_director_cursor(*both, std::uint64_t{1}, std::nullopt, 3, 2),
                "director.cursor_behind");
    check_error(advance_director_cursor(*both, std::nullopt, std::uint64_t{1}, 3, 2),
                "director.cursor_behind");
    check_error(advance_director_cursor(*both, std::uint64_t{1}, std::uint64_t{2}, 3, 2),
                "director.cursor_behind");
    // Acknowledging material the ledgers do not hold yet is rejected.
    check_error(advance_director_cursor(*both, std::uint64_t{4}, std::nullopt, 3, 2),
                "director.cursor_beyond_ledger");
    check_error(advance_director_cursor(*both, std::nullopt, std::uint64_t{3}, 3, 2),
                "director.cursor_beyond_ledger");
    check_error(advance_director_cursor(*both, std::uint64_t{3}, std::uint64_t{3}, 3, 2),
                "director.cursor_beyond_ledger");
    // An empty ledger allows nothing.
    check_error(advance_director_cursor(fresh, std::uint64_t{1}, std::nullopt, 0, 0),
                "director.cursor_beyond_ledger");
    check_error(advance_director_cursor(fresh, std::nullopt, std::uint64_t{1}, 0, 0),
                "director.cursor_beyond_ledger");
    // The exact top of each ledger is reachable.
    REQUIRE(advance_director_cursor(*both, std::uint64_t{3}, std::nullopt, 3, 2).has_value());

    // A revision at the signed 64-bit bound cannot advance.
    auto exhausted = *both;
    exhausted.revision = max_director_counter;
    check_error(advance_director_cursor(exhausted, std::uint64_t{3}, std::nullopt, 3, 2),
                "director.revision_exhausted");
    // An inconsistent current cursor is never advanced.
    auto broken = *both;
    broken.initialized = false;
    check_error(advance_director_cursor(broken, std::uint64_t{3}, std::nullopt, 3, 2),
                "director.invalid_cursor");
}

TEST_CASE("Director ack digests bind each named watermark and its presence", "[director]") {
    const auto digest = require_digest(digest_ack_director(ack_request(2, 1)));
    CHECK_FALSE(digest.hash.is_nil());
    CHECK(require_digest(digest_ack_director(ack_request(2, 1))) == digest);
    CHECK_FALSE(digest == require_digest(digest_ack_director(ack_request(3, 1))));
    CHECK_FALSE(digest == require_digest(digest_ack_director(ack_request(2, 2))));
    // Presence is part of the request: naming a watermark differs from leaving it out,
    // even when the named value would be 0.
    CHECK_FALSE(digest == require_digest(digest_ack_director(ack_request(2, std::nullopt))));
    CHECK_FALSE(digest == require_digest(digest_ack_director(ack_request(std::nullopt, 1))));
    CHECK_FALSE(require_digest(digest_ack_director(ack_request(0, 0))) ==
                require_digest(digest_ack_director(ack_request(std::nullopt, std::nullopt))));
    CHECK_FALSE(require_digest(digest_ack_director(ack_request(0, std::nullopt))) ==
                require_digest(digest_ack_director(ack_request(std::nullopt, std::nullopt))));
    // Scope, session and the signed identity contribute through the complete key. The
    // command nonce is excluded by design: it is the idempotency key, not request content.
    auto other = ack_request(2, 1);
    other.ledger_scope.session = session_b();
    CHECK_FALSE(digest == require_digest(digest_ack_director(other)));
    other = ack_request(2, 1);
    other.ledger_scope.scope = scope_b();
    CHECK_FALSE(digest == require_digest(digest_ack_director(other)));
    other = ack_request(2, 1);
    other.identity = identity_for(director_action_ack, tenant_a(), principal_b());
    CHECK_FALSE(digest == require_digest(digest_ack_director(other)));
    other = ack_request(2, 1);
    other.identity = identity_for(director_action_ack, tenant_a(), principal_a(), command_b());
    other.digest = require_digest(digest_ack_director(other));
    REQUIRE(validate_ack_director_request(other).has_value());
    CHECK(require_digest(digest_ack_director(other)) == digest);

    REQUIRE(validate_ack_director_request(ack_request(2, 1)).has_value());
    REQUIRE(validate_ack_director_request(ack_request(std::nullopt, 4)).has_value());
    REQUIRE(validate_ack_director_request(ack_request(4, std::nullopt)).has_value());
    auto bad = ack_request(2, 1);
    bad.digest.hash = content_fill(0x31u);
    check_error(validate_ack_director_request(bad), "director.identity_conflict");
    check_error(validate_ack_director_request(ack_request(std::nullopt, std::nullopt)),
                "director.invalid_ack");
    check_error(validate_ack_director_request(
                    ack_request(max_director_counter + 1, std::nullopt)),
                "director.invalid_ack");
    check_error(validate_ack_director_request(
                    ack_request(std::nullopt, max_director_counter + 1)),
                "director.invalid_ack");
    auto wrong_action = ack_request(2, 1);
    wrong_action.identity = identity_for(director_action_tick);
    check_error(validate_ack_director_request(wrong_action), "director.invalid_identity");
    auto wrong_tenant = ack_request(2, 1);
    wrong_tenant.identity = identity_for(director_action_ack, tenant_b());
    check_error(validate_ack_director_request(wrong_tenant), "director.invalid_identity");
    auto nil_session = ack_request(2, 1);
    nil_session.ledger_scope.session = SessionId{};
    check_error(validate_ack_director_request(nil_session), "director.invalid_session");
    auto nil_world = ack_request(2, 1);
    nil_world.ledger_scope.scope.world = world::WorldId{};
    check_error(validate_ack_director_request(nil_world), "director.invalid_scope");

    // The receipted effect has its own shape.
    REQUIRE(validate_director_cursor_ack(valid_cursor_ack()).has_value());
    auto bad_ack = valid_cursor_ack();
    bad_ack.cursor_revision = 0;
    check_error(validate_director_cursor_ack(bad_ack), "director.invalid_ack");
    bad_ack = valid_cursor_ack();
    bad_ack.cursor_revision = max_director_counter + 1;
    check_error(validate_director_cursor_ack(bad_ack), "director.invalid_ack");
    bad_ack = valid_cursor_ack();
    bad_ack.turn_seq = max_director_turn_seq + 1;
    check_error(validate_director_cursor_ack(bad_ack), "director.invalid_ack");
    bad_ack = valid_cursor_ack();
    bad_ack.actor = PrincipalId{};
    check_error(validate_director_cursor_ack(bad_ack), "director.invalid_ack");
    bad_ack = valid_cursor_ack();
    bad_ack.command = CommandId{};
    check_error(validate_director_cursor_ack(bad_ack), "director.invalid_ack");
    bad_ack = valid_cursor_ack();
    bad_ack.digest.hash = ContentId{};
    check_error(validate_director_cursor_ack(bad_ack), "director.invalid_ack");
    bad_ack = valid_cursor_ack();
    bad_ack.created_at_ms = -1;
    check_error(validate_director_cursor_ack(bad_ack), "director.invalid_ack");
    bad_ack = valid_cursor_ack();
    bad_ack.ledger_scope.session = SessionId{};
    check_error(validate_director_cursor_ack(bad_ack), "director.invalid_session");
}

TEST_CASE("Director cursor and pending read requests validate shape", "[director]") {
    GetDirectorCursorRequest get;
    get.ledger_scope = turn_scope_a();
    get.reader = principal_a();
    REQUIRE(validate_get_director_cursor_request(get).has_value());
    get.reader = PrincipalId{};
    check_error(validate_get_director_cursor_request(get), "director.invalid_reader");
    get.reader = principal_a();
    get.ledger_scope.session = SessionId{};
    check_error(validate_get_director_cursor_request(get), "director.invalid_session");
    get.ledger_scope = turn_scope_a();
    get.ledger_scope.scope.tenant = cell::TenantId{};
    check_error(validate_get_director_cursor_request(get), "director.invalid_scope");

    ListDirectorPendingRequest list;
    list.ledger_scope = turn_scope_a();
    list.reader = principal_a();
    REQUIRE(validate_list_director_pending_request(list).has_value());
    CHECK(list.limit == default_director_page_rows);
    list.limit = max_director_page_rows;
    list.after_turn_seq = 5;
    list.after_injection_seq = 1;
    REQUIRE(validate_list_director_pending_request(list).has_value());
    list.limit = 0;
    check_error(validate_list_director_pending_request(list), "director.invalid_page");
    list.limit = max_director_page_rows + 1;
    check_error(validate_list_director_pending_request(list), "director.invalid_page");
    list.limit = default_director_page_rows;
    list.after_turn_seq = 0;
    check_error(validate_list_director_pending_request(list), "director.invalid_cursor");
    list.after_turn_seq = 5;
    list.after_injection_seq = 0;
    check_error(validate_list_director_pending_request(list), "director.invalid_cursor");
    list.after_injection_seq = std::nullopt;
    list.reader = PrincipalId{};
    check_error(validate_list_director_pending_request(list), "director.invalid_reader");
}

TEST_CASE("Director injection recall binds one injection, apart from timeline recalls",
          "[director]") {
    const auto request = recall_injection_request(3, "out-of-character");
    REQUIRE(validate_recall_director_injection_request(request).has_value());
    const auto digest = require_digest(digest_recall_director_injection(request));
    CHECK_FALSE(digest.hash.is_nil());
    CHECK(require_digest(digest_recall_director_injection(recall_injection_request(
              3, "out-of-character"))) == digest);

    // A timeline recall of the same number is a different command: different action,
    // different digest and a different deterministic recall id for the same key.
    auto position = recall_request();
    position.target_seq = 3;
    position.reason = "out-of-character";
    position.digest = require_digest(digest_recall_director(position));
    CHECK_FALSE(digest == require_digest(digest_recall_director(position)));
    CHECK(std::string_view{director_action_recall} != director_action_recall_injection);
    CHECK(director_recall_id_for(command_key(director_action_recall)) !=
          director_recall_id_for(command_key(director_action_recall_injection)));

    // Every semantic field changes the digest.
    auto changed = request;
    changed.injection_seq = 4;
    changed.digest = require_digest(digest_recall_director_injection(changed));
    CHECK_FALSE(digest == changed.digest);
    changed = request;
    changed.reason = "retconned";
    changed.digest = require_digest(digest_recall_director_injection(changed));
    CHECK_FALSE(digest == changed.digest);
    changed = request;
    changed.session = session_b();
    changed.digest = require_digest(digest_recall_director_injection(changed));
    CHECK_FALSE(digest == changed.digest);
    changed = request;
    changed.scope.world = world_b();
    changed.digest = require_digest(digest_recall_director_injection(changed));
    CHECK_FALSE(digest == changed.digest);

    // Request validation.
    auto bad = request;
    bad.digest.hash = content_fill(0x51u);
    check_error(validate_recall_director_injection_request(bad), "director.identity_conflict");
    check_error(validate_recall_director_injection_request(recall_injection_request(0, "")),
                "director.invalid_target");
    check_error(validate_recall_director_injection_request(
                    recall_injection_request(max_director_counter + 1, "")),
                "director.invalid_target");
    check_error(validate_recall_director_injection_request(
                    recall_injection_request(3, "非ASCII")),
                "director.invalid_reason");
    auto wrong_action = request;
    wrong_action.identity = identity_for(director_action_recall);
    check_error(validate_recall_director_injection_request(wrong_action),
                "director.invalid_identity");
    auto nil_session = request;
    nil_session.session = SessionId{};
    check_error(validate_recall_director_injection_request(nil_session),
                "director.invalid_session");
    auto nil_world = request;
    nil_world.scope.world = world::WorldId{};
    check_error(validate_recall_director_injection_request(nil_world), "director.invalid_scope");

    // Stored row validation.
    DirectorInjectionRecall recall;
    recall.recall_id = recall_a();
    recall.scope = scope_a();
    recall.session = session_a();
    recall.injection_seq = 3;
    recall.reason = "note";
    recall.actor = principal_a();
    recall.command = command_a();
    recall.digest.hash = content_fill(0x52u);
    recall.created_at_ms = 100;
    REQUIRE(validate_director_injection_recall(recall).has_value());
    auto bad_row = recall;
    bad_row.recall_id = DirectorRecallId{};
    check_error(validate_director_injection_recall(bad_row), "director.invalid_recall");
    bad_row = recall;
    bad_row.injection_seq = 0;
    check_error(validate_director_injection_recall(bad_row), "director.invalid_recall");
    bad_row = recall;
    bad_row.injection_seq = max_director_counter + 1;
    check_error(validate_director_injection_recall(bad_row), "director.invalid_recall");
    bad_row = recall;
    bad_row.reason = "bad\n";
    check_error(validate_director_injection_recall(bad_row), "director.invalid_recall");
    bad_row = recall;
    bad_row.actor = PrincipalId{};
    check_error(validate_director_injection_recall(bad_row), "director.invalid_recall");
    bad_row = recall;
    bad_row.command = CommandId{};
    check_error(validate_director_injection_recall(bad_row), "director.invalid_recall");
    bad_row = recall;
    bad_row.created_at_ms = -1;
    check_error(validate_director_injection_recall(bad_row), "director.invalid_recall");
}

namespace {

DirectorMemoryTranslation memory_translation() {
    DirectorMemoryTranslation translation;
    translation.injection_id = injection_a();
    translation.translation_id = director_memory_translation_id_for(translation.injection_id);
    translation.scope = scope_a();
    translation.session = session_a();
    translation.injection_seq = 3;
    translation.kind = DirectorInjectionKind::narration;
    translation.owner = principal_a();
    translation.memory = director_memory_id_for(translation.translation_id);
    translation.command = command_a();
    translation.digest = digest_fill(0xcdu);
    translation.memory_command =
        director_memory_command_id_for(translation.translation_id, translation.command);
    translation.status = DirectorMemoryTranslationStatus::pending;
    translation.created_at_ms = 100;
    translation.updated_at_ms = 100;
    return translation;
}

} // namespace

TEST_CASE("Director memory translations derive deterministic ids and validate rows",
          "[director]") {
    CHECK(std::string_view{director_memory_translation_status_name(
              DirectorMemoryTranslationStatus::pending)} == "pending");
    CHECK(director_memory_translation_status_from_name("applied") ==
          DirectorMemoryTranslationStatus::applied);
    CHECK(director_memory_translation_status_from_name("blocked") ==
          DirectorMemoryTranslationStatus::blocked);
    CHECK_FALSE(director_memory_translation_status_from_name("other").has_value());

    const auto injection = injection_a();
    const auto translation = director_memory_translation_id_for(injection);
    const auto memory = director_memory_id_for(translation);
    CHECK_FALSE(translation.is_nil());
    CHECK_FALSE(memory.is_nil());
    CHECK(translation == director_memory_translation_id_for(injection));
    CHECK(memory == director_memory_id_for(translation));
    CHECK(translation != director_memory_translation_id_for(
                            make_id<DirectorInjectionId>(0x799)));
    CHECK(memory != director_memory_id_for(director_memory_translation_id_for(
                            make_id<DirectorInjectionId>(0x799))));
    // Deterministic memory command keeps the injected command timestamp prefix (first
    // six bytes) and derives the remaining ten bytes from the translation and command.
    const auto memory_command = director_memory_command_id_for(translation, command_a());
    CHECK(memory_command == director_memory_command_id_for(translation, command_a()));
    for (std::size_t i = 0; i < 6; ++i) {
        CHECK(memory_command.bytes()[i] == command_a().bytes()[i]);
    }
    CHECK(memory_command != director_memory_command_id_for(translation, command_b()));
    CHECK(memory_command != director_memory_command_id_for(
                                director_memory_translation_id_for(
                                    make_id<DirectorInjectionId>(0x798)),
                                command_a()));

    const auto valid = memory_translation();
    REQUIRE(validate_director_memory_translation(valid).has_value());

    auto applied = valid;
    applied.status = DirectorMemoryTranslationStatus::applied;
    applied.candidate_revision = 2;
    applied.applied_at_ms = 150;
    applied.updated_at_ms = 200;
    REQUIRE(validate_director_memory_translation(applied).has_value());

    auto blocked = valid;
    blocked.status = DirectorMemoryTranslationStatus::blocked;
    blocked.error_code = "memory.invalid_content";
    blocked.updated_at_ms = 120;
    REQUIRE(validate_director_memory_translation(blocked).has_value());

    auto bad = valid;
    bad.translation_id = DirectorMemoryTranslationId{};
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = valid;
    bad.injection_id = make_id<DirectorInjectionId>(0x799);
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = valid;
    bad.memory = make_id<MemoryId>(0x799);
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = valid;
    bad.memory_command = command_b();
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = valid;
    bad.owner = PrincipalId{};
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = valid;
    bad.injection_seq = 0;
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = valid;
    bad.created_at_ms = -1;
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = valid;
    bad.updated_at_ms = 50;
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = valid;
    bad.status = DirectorMemoryTranslationStatus::applied;
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = valid;
    bad.error_code = "memory.invalid_content";
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = blocked;
    bad.error_code = "Memory.Invalid";
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = blocked;
    bad.error_code = std::string(97, 'a');
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = applied;
    bad.error_code = "memory.failed";
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = applied;
    bad.candidate_revision = 0;
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = applied;
    bad.applied_at_ms = 250;
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
    bad = applied;
    bad.applied_at_ms = 50;
    check_error(validate_director_memory_translation(bad),
                "director.invalid_memory_translation");
}

TEST_CASE("Director memory translation requests validate shape and bounds", "[director]") {
    ListDirectorMemoryTranslationsRequest list;
    list.scope = scope_a();
    list.session = session_a();
    list.reader = principal_a();
    REQUIRE(validate_list_director_memory_translations_request(list).has_value());
    CHECK(list.limit == default_director_memory_translation_page);
    list.status = DirectorMemoryTranslationStatus::blocked;
    list.limit = max_director_page_rows;
    list.after_translation = director_memory_translation_id_for(injection_a());
    REQUIRE(validate_list_director_memory_translations_request(list).has_value());
    auto bad_list = list;
    bad_list.limit = 0;
    check_error(validate_list_director_memory_translations_request(bad_list),
                "director.invalid_page");
    bad_list = list;
    bad_list.limit = max_director_page_rows + 1;
    check_error(validate_list_director_memory_translations_request(bad_list),
                "director.invalid_page");
    bad_list = list;
    bad_list.after_translation = DirectorMemoryTranslationId{};
    check_error(validate_list_director_memory_translations_request(bad_list),
                "director.invalid_cursor");
    bad_list = list;
    bad_list.reader = PrincipalId{};
    check_error(validate_list_director_memory_translations_request(bad_list),
                "director.invalid_reader");
    bad_list = list;
    bad_list.session = SessionId{};
    check_error(validate_list_director_memory_translations_request(bad_list),
                "director.invalid_session");
    bad_list = list;
    bad_list.scope.world = world::WorldId{};
    check_error(validate_list_director_memory_translations_request(bad_list),
                "director.invalid_scope");

    PrepareDirectorMemoryTranslationsRequest prepare;
    prepare.tenant = tenant_a();
    prepare.actor = principal_a();
    REQUIRE(validate_prepare_director_memory_translations_request(prepare).has_value());
    CHECK(prepare.limit == max_director_memory_translation_batch);
    prepare.limit = max_director_memory_translation_batch;
    prepare.retry_blocked = true;
    REQUIRE(validate_prepare_director_memory_translations_request(prepare).has_value());
    auto bad_prepare = prepare;
    bad_prepare.limit = 0;
    check_error(validate_prepare_director_memory_translations_request(bad_prepare),
                "director.invalid_page");
    bad_prepare = prepare;
    bad_prepare.limit = max_director_memory_translation_batch + 1;
    check_error(validate_prepare_director_memory_translations_request(bad_prepare),
                "director.invalid_page");
    bad_prepare = prepare;
    bad_prepare.tenant = cell::TenantId{};
    check_error(validate_prepare_director_memory_translations_request(bad_prepare),
                "director.invalid_scope");
    bad_prepare = prepare;
    bad_prepare.actor = PrincipalId{};
    check_error(validate_prepare_director_memory_translations_request(bad_prepare),
                "director.invalid_actor");

    CompleteDirectorMemoryTranslationRequest complete;
    complete.tenant = tenant_a();
    complete.translation = director_memory_translation_id_for(injection_a());
    complete.applied = true;
    complete.candidate_revision = 1;
    REQUIRE(validate_complete_director_memory_translation_request(complete).has_value());
    complete.applied = false;
    complete.candidate_revision.reset();
    complete.error_code = "memory.invalid_content";
    REQUIRE(validate_complete_director_memory_translation_request(complete).has_value());
    auto bad_complete = complete;
    bad_complete.error_code.clear();
    check_error(validate_complete_director_memory_translation_request(bad_complete),
                "director.invalid_completion");
    bad_complete = complete;
    bad_complete.error_code = "Bad.Code";
    check_error(validate_complete_director_memory_translation_request(bad_complete),
                "director.invalid_completion");
    bad_complete = complete;
    bad_complete.candidate_revision = 2;
    check_error(validate_complete_director_memory_translation_request(bad_complete),
                "director.invalid_completion");
    bad_complete = complete;
    bad_complete.translation = DirectorMemoryTranslationId{};
    check_error(validate_complete_director_memory_translation_request(bad_complete),
                "director.invalid_translation");
    bad_complete = complete;
    bad_complete.tenant = cell::TenantId{};
    check_error(validate_complete_director_memory_translation_request(bad_complete),
                "director.invalid_scope");
    bad_complete = complete;
    bad_complete.applied = true;
    check_error(validate_complete_director_memory_translation_request(bad_complete),
                "director.invalid_completion");
    bad_complete = complete;
    bad_complete.applied = true;
    bad_complete.candidate_revision = 0;
    check_error(validate_complete_director_memory_translation_request(bad_complete),
                "director.invalid_completion");
    bad_complete = complete;
    bad_complete.applied = true;
    bad_complete.candidate_revision = 3;
    bad_complete.error_code = "memory.failed";
    check_error(validate_complete_director_memory_translation_request(bad_complete),
                "director.invalid_completion");
}

namespace {

BatchDirectorRequest batch_request(DirectorBatchAction action = DirectorBatchAction::pause) {
    BatchDirectorRequest request;
    request.scope = scope_a();
    request.action = action;
    if (action == DirectorBatchAction::pause) {
        request.mode = DirectorMode::paused_autonomy;
        request.identity = identity_for(director_action_batch_pause);
    } else if (action == DirectorBatchAction::resume) {
        request.identity = identity_for(director_action_batch_resume);
    } else {
        request.step_count = 3;
        request.identity = identity_for(director_action_batch_step);
    }
    request.sessions = {session_b(), session_a()};
    request.digest = require_digest(digest_batch_director(request));
    return request;
}

} // namespace

TEST_CASE("Director batch control derives identities and canonicalizes the action",
          "[director]") {
    CHECK(std::string_view{director_batch_action_name(DirectorBatchAction::pause)} ==
          "pause");
    CHECK(std::string_view{director_batch_action_name(DirectorBatchAction::resume)} ==
          "resume");
    CHECK(std::string_view{director_batch_action_name(DirectorBatchAction::step)} ==
          "step");
    CHECK(director_batch_action_from_name("pause") == DirectorBatchAction::pause);
    CHECK(director_batch_action_from_name("resume") == DirectorBatchAction::resume);
    CHECK(director_batch_action_from_name("step") == DirectorBatchAction::step);
    CHECK_FALSE(director_batch_action_from_name("rate").has_value());

    const auto key = command_key(director_action_batch_pause);
    const auto batch_id = director_batch_id_for(key);
    CHECK_FALSE(batch_id.is_nil());
    CHECK(batch_id == director_batch_id_for(key));
    CHECK(batch_id != director_batch_id_for(command_key(director_action_batch_resume)));
    CHECK(batch_id != director_batch_id_for(
                          command_key(director_action_batch_pause, tenant_a(), principal_a(),
                                      command_b())));
    CHECK(batch_id != director_batch_id_for(
                          command_key(director_action_batch_pause, tenant_a(), principal_b())));
    CHECK(batch_id != director_batch_id_for(
                          command_key(director_action_batch_pause, tenant_b())));

    const auto item_command =
        director_batch_item_command_id_for(command_a(), batch_id, session_a());
    CHECK_FALSE(item_command.is_nil());
    CHECK(item_command ==
          director_batch_item_command_id_for(command_a(), batch_id, session_a()));
    for (std::size_t i = 0; i < 6; ++i) {
        CHECK(item_command.bytes()[i] == command_a().bytes()[i]);
    }
    CHECK(item_command !=
          director_batch_item_command_id_for(command_a(), batch_id, session_b()));
    CHECK(item_command != director_batch_item_command_id_for(
                              command_a(), director_batch_id_for(command_key(
                                              director_action_batch_resume)),
                              session_a()));

    const auto sorted = canonical_director_batch_sessions({session_b(), session_a()});
    REQUIRE(sorted.size() == 2);
    CHECK(sorted[0] == session_a());
    CHECK(sorted[1] == session_b());

    auto request = batch_request();
    REQUIRE(validate_batch_director_request(request).has_value());
    const auto digest = require_digest(digest_batch_director(request));
    auto reordered = request;
    reordered.sessions = {session_a(), session_b()};
    reordered.digest = require_digest(digest_batch_director(reordered));
    CHECK(reordered.digest == digest);
    require_digest(digest_batch_director(batch_request()));

    auto changed = request;
    changed.mode = DirectorMode::paused_full;
    REQUIRE(validate_batch_director_request(changed).has_value() == false);
    changed.digest = require_digest(digest_batch_director(changed));
    REQUIRE(validate_batch_director_request(changed).has_value());
    CHECK(changed.digest != digest);

    changed = request;
    changed.sessions = {session_a()};
    changed.digest = require_digest(digest_batch_director(changed));
    REQUIRE(validate_batch_director_request(changed).has_value());
    CHECK(changed.digest != digest);

    changed = request;
    changed.scope.world = world_b();
    changed.digest = require_digest(digest_batch_director(changed));
    REQUIRE(validate_batch_director_request(changed).has_value());
    CHECK(changed.digest != digest);

    auto resume = batch_request(DirectorBatchAction::resume);
    REQUIRE(validate_batch_director_request(resume).has_value());
    auto step = batch_request(DirectorBatchAction::step);
    REQUIRE(validate_batch_director_request(step).has_value());
    CHECK(require_digest(digest_batch_director(step)) != resume.digest);

    auto bad = request;
    bad.sessions.clear();
    check_error(validate_batch_director_request(bad), "director.invalid_batch");
    bad = request;
    bad.sessions.assign(max_director_batch_sessions + 1, session_a());
    check_error(validate_batch_director_request(bad), "director.invalid_batch");
    bad = request;
    bad.sessions = {session_a(), session_a()};
    check_error(validate_batch_director_request(bad), "director.invalid_batch");
    bad = request;
    bad.sessions = {SessionId{}};
    check_error(validate_batch_director_request(bad), "director.invalid_session");
    bad = request;
    bad.action = DirectorBatchAction::resume;
    check_error(validate_batch_director_request(bad), "director.invalid_identity");
    bad = request;
    bad.action = DirectorBatchAction::step;
    bad.identity = identity_for(director_action_batch_step);
    bad.step_count = 0;
    bad.digest = require_digest(digest_batch_director(bad));
    check_error(validate_batch_director_request(bad), "director.invalid_step");
    bad.step_count = 17;
    bad.digest = require_digest(digest_batch_director(bad));
    check_error(validate_batch_director_request(bad), "director.invalid_step");
    bad = request;
    bad.mode = DirectorMode::running;
    check_error(validate_batch_director_request(bad), "director.invalid_mode");
    bad = request;
    bad.digest = digest_fill(0xffu);
    check_error(validate_batch_director_request(bad), "director.identity_conflict");
}

TEST_CASE("Director batch audit rows validate action shape and state snapshots",
          "[director]") {
    DirectorBatch batch;
    batch.batch_id = director_batch_id_for(command_key(director_action_batch_pause));
    batch.scope = scope_a();
    batch.action = DirectorBatchAction::pause;
    batch.mode = DirectorMode::paused_autonomy;
    batch.actor = principal_a();
    batch.command = command_a();
    batch.digest = digest_fill(0x31u);
    batch.session_count = 2;
    batch.created_at_ms = 100;
    REQUIRE(validate_director_batch(batch).has_value());

    auto bad = batch;
    bad.batch_id = DirectorBatchId{};
    check_error(validate_director_batch(bad), "director.invalid_batch");
    bad = batch;
    bad.session_count = 0;
    check_error(validate_director_batch(bad), "director.invalid_batch");
    bad.session_count = max_director_batch_sessions + 1;
    check_error(validate_director_batch(bad), "director.invalid_batch");
    bad = batch;
    bad.created_at_ms = -1;
    check_error(validate_director_batch(bad), "director.invalid_batch");
    bad = batch;
    bad.mode.reset();
    check_error(validate_director_batch(bad), "director.invalid_batch");
    bad = batch;
    bad.mode = DirectorMode::running;
    check_error(validate_director_batch(bad), "director.invalid_batch");
    bad = batch;
    bad.step_count = 1;
    check_error(validate_director_batch(bad), "director.invalid_batch");
    bad = batch;
    bad.action = DirectorBatchAction::resume;
    check_error(validate_director_batch(bad), "director.invalid_batch");
    bad.mode.reset();
    bad.step_count.reset();
    REQUIRE(validate_director_batch(bad).has_value());
    bad.action = DirectorBatchAction::step;
    check_error(validate_director_batch(bad), "director.invalid_batch");
    bad.step_count = 1;
    REQUIRE(validate_director_batch(bad).has_value());
    bad.step_count = 0;
    check_error(validate_director_batch(bad), "director.invalid_batch");
    bad.step_count = 17;
    check_error(validate_director_batch(bad), "director.invalid_batch");

    DirectorBatchItem item;
    item.batch_id = batch.batch_id;
    item.scope = scope_a();
    item.ordinal = 1;
    item.session = session_a();
    item.command = director_batch_item_command_id_for(batch.command, batch.batch_id,
                                                      item.session);
    item.state = valid_state();
    item.state.mode = DirectorMode::paused_autonomy;
    REQUIRE(validate_director_batch_item(item).has_value());
    auto bad_item = item;
    bad_item.batch_id = DirectorBatchId{};
    check_error(validate_director_batch_item(bad_item), "director.invalid_batch_item");
    bad_item = item;
    bad_item.command = CommandId{};
    check_error(validate_director_batch_item(bad_item), "director.invalid_batch_item");
    bad_item = item;
    bad_item.ordinal = max_director_batch_sessions;
    check_error(validate_director_batch_item(bad_item), "director.invalid_batch_item");
    bad_item = item;
    bad_item.session = session_b();
    check_error(validate_director_batch_item(bad_item), "director.invalid_batch_item");
    bad_item = item;
    bad_item.state.scope = scope_b();
    check_error(validate_director_batch_item(bad_item), "director.invalid_batch_item");
    bad_item = item;
    bad_item.state.initialized = false;
    check_error(validate_director_batch_item(bad_item), "director.invalid_batch_item");

    ListDirectorBatchesRequest list;
    list.scope = scope_a();
    list.reader = principal_a();
    REQUIRE(validate_list_director_batches_request(list).has_value());
    auto bad_list = list;
    bad_list.limit = 0;
    check_error(validate_list_director_batches_request(bad_list), "director.invalid_page");
    bad_list.limit = max_director_batch_page_rows + 1;
    check_error(validate_list_director_batches_request(bad_list), "director.invalid_page");
    bad_list = list;
    bad_list.after_batch = DirectorBatchId{};
    check_error(validate_list_director_batches_request(bad_list), "director.invalid_cursor");
    bad_list = list;
    bad_list.reader = PrincipalId{};
    check_error(validate_list_director_batches_request(bad_list), "director.invalid_reader");
    GetDirectorBatchRequest get;
    get.scope = scope_a();
    get.batch = batch.batch_id;
    get.reader = principal_a();
    REQUIRE(validate_get_director_batch_request(get).has_value());
    get.batch = DirectorBatchId{};
    check_error(validate_get_director_batch_request(get), "director.invalid_batch");
}
