// OLY · director: pure-domain tests for F5++++++ autonomy executor run checkpoint,
// deterministic executor command identities and step prompt assembly.
// Tagged [director][autonomy] without [integration] so normal shards run it offline.
#include <oly/director/autonomy.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace oly;
using namespace oly::director;

namespace {

template <typename Id>
Id make_id(std::uint32_t n) {
    Ulid::Bytes bytes{};
    for (std::size_t i = 0; i != 4; ++i) {
        bytes[15 - i] = static_cast<std::byte>(n & 0xffu);
        n >>= 8;
    }
    return Id::from_bytes(bytes);
}

DirectorScope scope_a() {
    return {make_id<cell::TenantId>(0x11), make_id<world::WorldId>(0x12)};
}
DirectorTurnScope ledger_a() { return {scope_a(), make_id<SessionId>(0x13)}; }

std::int64_t command_time_ms(const CommandId& command) {
    std::uint64_t stamp = 0;
    for (std::size_t i = 0; i < 6; ++i) {
        stamp = (stamp << 8) | std::to_integer<std::uint8_t>(command.bytes()[i]);
    }
    return static_cast<std::int64_t>(stamp);
}

DirectorAutonomyRun active_run(AutonomyStepState state) {
    DirectorAutonomyRun run;
    run.ledger_scope = ledger_a();
    run.revision = 3;
    run.active_turn = make_id<DirectorTurnId>(0x77);
    run.active_turn_seq = 4;
    run.active_turn_created_at_ms = 1700000000000;
    run.active_turn_turns = 3;
    run.active_turn_injection_watermark = 6;
    run.active_step = 1;
    run.step_state = state;
    run.created_at_ms = 1700000000000;
    run.updated_at_ms = 1700000001000;
    return run;
}

DirectorInjection injection(std::uint64_t seq, std::string text,
                            DirectorInjectionKind kind = DirectorInjectionKind::narration) {
    DirectorInjection value;
    value.scope = scope_a();
    value.session = ledger_a().session;
    value.seq = seq;
    value.kind = kind;
    value.text = std::move(text);
    return value;
}

} // namespace

TEST_CASE("Autonomy step state vocabulary round trips", "[director][autonomy]") {
    CHECK(std::string_view{autonomy_step_state_name(AutonomyStepState::none)} == "none");
    CHECK(std::string_view{autonomy_step_state_name(AutonomyStepState::submitted)} == "submitted");
    CHECK(std::string_view{autonomy_step_state_name(AutonomyStepState::failed)} == "failed");
    for (const auto name : {"none", "submitted", "failed"}) {
        const auto state = autonomy_step_state_from_name(name);
        REQUIRE(state.has_value());
        CHECK(std::string_view{autonomy_step_state_name(*state)} == name);
    }
    CHECK_FALSE(autonomy_step_state_from_name("running").has_value());
    CHECK(autonomy_step_state_name(static_cast<AutonomyStepState>(0)) == nullptr);
}

TEST_CASE("Autonomy run validation enforces canonical idle and step shapes",
          "[director][autonomy]") {
    DirectorAutonomyRun idle;
    idle.ledger_scope = ledger_a();
    REQUIRE(validate_director_autonomy_run(idle));

    auto bad_idle = idle;
    bad_idle.active_turn = make_id<DirectorTurnId>(0x70);
    CHECK(validate_director_autonomy_run(bad_idle).error().code ==
          "director.invalid_autonomy_run");
    bad_idle = idle;
    bad_idle.created_at_ms = 1;
    CHECK_FALSE(validate_director_autonomy_run(bad_idle));

    auto stored_idle = idle;
    stored_idle.revision = 2;
    stored_idle.created_at_ms = 10;
    stored_idle.updated_at_ms = 11;
    REQUIRE(validate_director_autonomy_run(stored_idle));

    auto none = active_run(AutonomyStepState::none);
    none.step_attempts = 2;  // retries already spent before the fresh command is reserved
    REQUIRE(validate_director_autonomy_run(none));

    auto submitted = active_run(AutonomyStepState::submitted);
    submitted.step_command = make_id<CommandId>(0x91);
    REQUIRE(validate_director_autonomy_run(submitted));
    submitted.step_error = "x";
    CHECK_FALSE(validate_director_autonomy_run(submitted));

    auto failed = active_run(AutonomyStepState::failed);
    failed.step_command = make_id<CommandId>(0x92);
    failed.step_attempts = 3;
    failed.step_error = "text_task.upstream_failed";
    REQUIRE(validate_director_autonomy_run(failed));
    failed.step_attempts = 0;
    CHECK_FALSE(validate_director_autonomy_run(failed));
    failed.step_attempts = 3;
    failed.step_error.clear();
    CHECK_FALSE(validate_director_autonomy_run(failed));
    failed.step_error = "bad\n";
    CHECK_FALSE(validate_director_autonomy_run(failed));
    failed.step_error = std::string(65, 'a');
    CHECK_FALSE(validate_director_autonomy_run(failed));

    auto over_turns = active_run(AutonomyStepState::none);
    over_turns.active_step = over_turns.active_turn_turns;
    CHECK_FALSE(validate_director_autonomy_run(over_turns));
    auto over_attempts = active_run(AutonomyStepState::none);
    over_attempts.step_attempts = max_director_autonomy_attempts + 1;
    CHECK_FALSE(validate_director_autonomy_run(over_attempts));
}

TEST_CASE("Autonomy get/save request validation binds scope, actor and CAS bounds",
          "[director][autonomy]") {
    GetAutonomyRunRequest get;
    get.ledger_scope = ledger_a();
    get.reader = make_id<PrincipalId>(0x21);
    REQUIRE(validate_get_autonomy_run_request(get));
    get.reader = {};
    CHECK(validate_get_autonomy_run_request(get).error().code == "director.invalid_reader");

    SaveAutonomyRunRequest save;
    save.ledger_scope = ledger_a();
    save.actor = make_id<PrincipalId>(0x22);
    save.expected_revision = 0;
    save.next.ledger_scope = ledger_a();
    REQUIRE(validate_save_autonomy_run_request(save));
    // expected_revision 0 cannot smuggle an active turn into revision 1 without shape checks:
    // an active next IS allowed (insert revision 1 with active turn), but wrong scope is not.
    save.next = active_run(AutonomyStepState::none);
    save.next.step_attempts = 0;
    REQUIRE(validate_save_autonomy_run_request(save));
    save.next.ledger_scope.session = make_id<SessionId>(0x999);
    CHECK_FALSE(validate_save_autonomy_run_request(save));
    save.next = DirectorAutonomyRun{};
    save.next.ledger_scope = ledger_a();
    save.actor = {};
    CHECK(validate_save_autonomy_run_request(save).error().code == "director.invalid_actor");
    save.actor = make_id<PrincipalId>(0x22);
    save.expected_revision = max_director_counter + 1;
    CHECK_FALSE(validate_save_autonomy_run_request(save));
}

TEST_CASE("Autonomy deterministic commands separate domains and bind arguments and time",
          "[director][autonomy]") {
    const auto scope = scope_a();
    const auto session = ledger_a().session;
    const auto tick = director_autonomy_tick_command(scope, session, 3, 1700000123456);
    const auto tick_again = director_autonomy_tick_command(scope, session, 3, 1700000123456);
    const auto ack = director_autonomy_ack_command(scope, session, 3, 5, 1700000123456);
    const auto advance = director_autonomy_advance_command(scope, session, 9, 1700000123456);
    REQUIRE_FALSE(tick.is_nil());
    CHECK(tick == tick_again);
    CHECK(command_time_ms(tick) == 1700000123456);
    CHECK(tick != ack);
    CHECK(tick != advance);
    CHECK(ack != advance);
    CHECK(director_autonomy_tick_command(scope, session, 4, 1700000123456) != tick);
    CHECK(director_autonomy_tick_command(scope, make_id<SessionId>(0x555), 3,
                                         1700000123456) != tick);
    auto other_scope = scope;
    other_scope.world = make_id<world::WorldId>(0x888);
    CHECK(director_autonomy_tick_command(other_scope, session, 3, 1700000123456) != tick);
    // Different argument tuples must not collide just because the timestamp matches.
    CHECK(director_autonomy_ack_command(scope, session, 3, 5, 1700000123456) !=
          director_autonomy_ack_command(scope, session, 3, 6, 1700000123456));
    CHECK(director_autonomy_tick_command(scope, session, 3, -1).is_nil());
    CHECK(director_autonomy_tick_command(scope, session, 3, 0x1000000000000LL).is_nil());
}

TEST_CASE("Autonomy step memory identities separate subjects, domains and time",
          "[director][autonomy]") {
    const auto scope = scope_a();
    const auto session = ledger_a().session;
    const auto actor = make_id<PrincipalId>(0x21);
    const auto memory = director_autonomy_step_memory_id(scope, session, actor, 4, 1);
    REQUIRE_FALSE(memory.is_nil());
    CHECK(memory == director_autonomy_step_memory_id(scope, session, actor, 4, 1));
    CHECK(memory != director_autonomy_step_memory_id(scope, session, actor, 5, 1));
    CHECK(memory != director_autonomy_step_memory_id(scope, session, actor, 4, 0));
    CHECK(memory !=
          director_autonomy_step_memory_id(scope, session, make_id<PrincipalId>(0x22), 4, 1));
    CHECK(memory !=
          director_autonomy_step_memory_id(scope, make_id<SessionId>(0x555), actor, 4, 1));
    auto other_scope = scope;
    other_scope.tenant = make_id<cell::TenantId>(0x99);
    CHECK(memory != director_autonomy_step_memory_id(other_scope, session, actor, 4, 1));
    // Out-of-domain subjects yield nil instead of a reusable identity.
    CHECK(director_autonomy_step_memory_id(scope, session, actor, 0, 0).is_nil());
    CHECK(director_autonomy_step_memory_id(scope, session, actor, 4,
                                           max_director_autonomy_turns).is_nil());
    CHECK(director_autonomy_step_memory_id(scope, session, {}, 4, 1).is_nil());
    CHECK(director_autonomy_step_memory_id(scope, {}, actor, 4, 1).is_nil());

    const auto command =
        director_autonomy_step_memory_command(scope, session, actor, 4, 1, 1700000123456);
    REQUIRE_FALSE(command.is_nil());
    CHECK(command == director_autonomy_step_memory_command(scope, session, actor, 4, 1,
                                                           1700000123456));
    CHECK(command_time_ms(command) == 1700000123456);
    CHECK(command != director_autonomy_step_memory_command(scope, session, actor, 4, 1,
                                                           1700000123457));
    CHECK(command != director_autonomy_step_memory_command(scope, session, actor, 4, 0,
                                                           1700000123456));
    CHECK(command != director_autonomy_step_memory_command(scope, session, actor, 5, 1,
                                                           1700000123456));
    // The memory command domain never collides with the turn-ledger commands.
    CHECK(command != director_autonomy_tick_command(scope, session, 4, 1700000123456));
    CHECK(command != director_autonomy_ack_command(scope, session, 4, 1, 1700000123456));
    CHECK(command != director_autonomy_advance_command(scope, session, 4, 1700000123456));
    CHECK(director_autonomy_step_memory_command(scope, session, actor, 0, 1,
                                                1700000123456).is_nil());
    CHECK(director_autonomy_step_memory_command(scope, session, actor, 4,
                                                max_director_autonomy_turns,
                                                1700000123456).is_nil());
    CHECK(director_autonomy_step_memory_command(scope, session, actor, 4, 1, -1).is_nil());
    CHECK(director_autonomy_step_memory_command(scope, session, actor, 4, 1,
                                                0x1000000000000LL).is_nil());

    // The episode write-back constants are within the F3 memory input bounds.
    CHECK(std::string_view{director_autonomy_memory_inducer_version} ==
          "director.autonomy.step.v1");
    CHECK(director_autonomy_memory_confidence >= 0.0);
    CHECK(director_autonomy_memory_confidence <= 1.0);
    CHECK(director_autonomy_memory_importance >= 0.0);
    CHECK(director_autonomy_memory_importance <= 1.0);
}

TEST_CASE("Autonomy prompt filters the injection window and carries prior model outputs",
          "[director][autonomy]") {
    std::vector<DirectorInjection> pending{
        injection(1, "too-old"), injection(2, "first"), injection(3, "ambient-note", DirectorInjectionKind::ambient),
        injection(4, "second"), injection(5, "too-new")};
    auto prompt = build_director_autonomy_prompt(pending, 1, 4);
    REQUIRE(prompt);
    CHECK(prompt->injections_included == 3);
    CHECK_FALSE(prompt->injections_truncated);
    CHECK(prompt->prior_outputs_included == 0);
    CHECK(prompt->text.find("too-old") == std::string::npos);
    CHECK(prompt->text.find("too-new") == std::string::npos);
    CHECK(prompt->text.find("[narration] first") != std::string::npos);
    CHECK(prompt->text.find("[ambient] ambient-note") != std::string::npos);
    CHECK(prompt->text.find("[narration] second") != std::string::npos);

    const std::string o1 = "out-one";
    const std::string o2 = "out-two";
    const std::vector<std::string_view> outputs{o1, o2};
    auto with_prior = build_director_autonomy_prompt(pending, 1, 2, outputs);
    REQUIRE(with_prior);
    CHECK(with_prior->prior_outputs_included == 2);
    const auto first_pos = with_prior->text.find("[previous-output] out-one");
    const auto second_pos = with_prior->text.find("[previous-output] out-two");
    const auto injection_pos = with_prior->text.find("[narration] first");
    REQUIRE(first_pos != std::string::npos);
    REQUIRE(second_pos != std::string::npos);
    REQUIRE(injection_pos != std::string::npos);
    CHECK(first_pos < second_pos);
    CHECK(second_pos < injection_pos);

    // More than four prior outputs: keep the four most recent in chronological order.
    const std::string o0 = "out-zero";
    const std::string o3 = "out-three";
    const std::string o4 = "out-four";
    const std::string o5 = "out-five";
    const std::vector<std::string_view> five{o0, o1, o2, o4, o5};
    auto last_four = build_director_autonomy_prompt({}, 0, 0, five);
    REQUIRE(last_four);
    CHECK(last_four->prior_outputs_included == 4);
    CHECK(last_four->text.find("out-zero") == std::string::npos);
    CHECK(last_four->text.find("out-two") != std::string::npos);

    // Window reversed or out-of-order / oversized inputs are rejected.
    CHECK_FALSE(build_director_autonomy_prompt(pending, 4, 2));
    // seq <= after are skipped; true out-of-order within the window is rejected.
    std::vector<DirectorInjection> descending{injection(3, "b"), injection(2, "a")};
    CHECK_FALSE(build_director_autonomy_prompt(descending, 1, 4));
    std::vector<DirectorInjection> dup{injection(2, "a"), injection(2, "b")};
    CHECK_FALSE(build_director_autonomy_prompt(dup, 1, 4));
    const std::string huge(max_director_autonomy_prompt_bytes + 1, 'x');
    const std::vector<std::string_view> huge_out{huge};
    CHECK_FALSE(build_director_autonomy_prompt({}, 0, 0, huge_out));
}

TEST_CASE("Autonomy prompt truncates at item boundaries without cutting UTF-8",
          "[director][autonomy]") {
    const std::string utf8_piece = "星";  // 3-byte UTF-8
    std::string body;
    body.reserve(16 * 1024);
    while (body.size() + 3 <= 16 * 1024) body += utf8_piece;
    std::vector<DirectorInjection> many;
    for (std::uint64_t seq = 1; seq <= 8; ++seq) many.push_back(injection(seq, body));
    auto prompt = build_director_autonomy_prompt(many, 0, 8);
    REQUIRE(prompt);
    CHECK(prompt->injections_truncated);
    CHECK(prompt->injections_included < 8);
    CHECK(prompt->text.size() <= max_director_autonomy_prompt_bytes);
    // Whole blocks only: the last included block ends with the complete UTF-8 body.
    const std::string suffix = std::string("\n[narration] ") + body;
    std::size_t block_pos = prompt->text.find("\n[narration] ");
    std::size_t last_block = 0;
    while (block_pos != std::string::npos) {
        last_block = block_pos;
        block_pos = prompt->text.find("\n[narration] ", block_pos + 1);
    }
    CHECK(prompt->text.compare(last_block, suffix.size(), suffix) == 0);
}

TEST_CASE("Autonomy prompt carries recalled memories in bounded [memory] blocks",
          "[director][autonomy]") {
    std::vector<DirectorInjection> pending{injection(1, "gate-is-open")};
    const std::string m1 = "The guard mentioned gate-is-open before dusk.";
    const std::string m2 = "A lantern was left on the east tower.";
    const std::string o1 = "previous reply";
    const std::vector<std::string_view> memories{m1, m2};
    const std::vector<std::string_view> outputs{o1};
    auto prompt = build_director_autonomy_prompt(pending, 0, 1, outputs, memories);
    REQUIRE(prompt);
    CHECK(prompt->memories_included == 2);
    CHECK_FALSE(prompt->memories_truncated);
    CHECK(prompt->prior_outputs_included == 1);
    CHECK(prompt->injections_included == 1);
    const auto m1_pos = prompt->text.find("[memory] The guard mentioned gate-is-open");
    const auto m2_pos = prompt->text.find("[memory] A lantern was left");
    const auto out_pos = prompt->text.find("[previous-output] previous reply");
    const auto inj_pos = prompt->text.find("[narration] gate-is-open");
    REQUIRE(m1_pos != std::string::npos);
    REQUIRE(m2_pos != std::string::npos);
    REQUIRE(out_pos != std::string::npos);
    REQUIRE(inj_pos != std::string::npos);
    CHECK(m1_pos < m2_pos);
    CHECK(m2_pos < out_pos);
    CHECK(out_pos < inj_pos);

    // No memories keeps the prompt byte-for-byte compatible with the earlier form.
    auto plain = build_director_autonomy_prompt(pending, 0, 1, outputs);
    REQUIRE(plain);
    CHECK(plain->memories_included == 0);
    CHECK_FALSE(plain->memories_truncated);
    CHECK(plain->text ==
          "Continue this session as an autonomous agent. Respond with your next turn."
          "\n[previous-output] previous reply\n[narration] gate-is-open");

    // Empty or oversized recalled bodies are rejected instead of producing an empty block.
    const std::string empty;
    const std::vector<std::string_view> with_empty{empty};
    CHECK_FALSE(build_director_autonomy_prompt({}, 0, 0, {}, with_empty));
    const std::string huge(max_director_autonomy_prompt_bytes + 1, 'm');
    const std::vector<std::string_view> with_huge{huge};
    CHECK_FALSE(build_director_autonomy_prompt({}, 0, 0, {}, with_huge));

    // More memories than the bounded count are truncated (earlier/best hits kept).
    std::vector<std::string> many_storage;
    std::vector<std::string_view> many_views;
    for (std::size_t i = 0; i < max_director_autonomy_memories + 2; ++i) {
        many_storage.push_back("memory-" + std::to_string(i));
    }
    for (const auto& item : many_storage) many_views.push_back(item);
    auto capped = build_director_autonomy_prompt({}, 0, 0, {}, many_views);
    REQUIRE(capped);
    CHECK(capped->memories_included == max_director_autonomy_memories);
    CHECK(capped->memories_truncated);
    CHECK(capped->text.find("memory-0") != std::string::npos);
    CHECK(capped->text.find("memory-8") == std::string::npos);
    CHECK(capped->text.find("memory-9") == std::string::npos);

    // Byte budget: 18 KiB UTF-8 memories fit three whole blocks, the fourth is not cut.
    std::string block_body;
    block_body.reserve(18 * 1024);
    while (block_body.size() + 3 <= 18 * 1024) block_body += "星";
    std::vector<std::string_view> big{block_body, block_body, block_body, block_body};
    auto bounded = build_director_autonomy_prompt({}, 0, 0, {}, big);
    REQUIRE(bounded);
    CHECK(bounded->text.size() <= max_director_autonomy_prompt_bytes);
    CHECK(bounded->memories_included == 3);
    CHECK(bounded->memories_truncated);
    const std::string expected_block = std::string("\n[memory] ") + block_body;
    CHECK(bounded->text.size() >= expected_block.size());
    CHECK(bounded->text.compare(bounded->text.size() - expected_block.size(),
                                expected_block.size(), expected_block) == 0);
}
