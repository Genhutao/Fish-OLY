// OLY · director: pure-domain implementation of the F5++++++ autonomy executor
// checkpoint and its deterministic helpers.
#include "oly/director/autonomy.hpp"

#include "oly/core/hash.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace oly::director {
namespace {

using Bytes = std::vector<std::byte>;

constexpr std::string_view tick_command_domain = "oly.director.autonomy.tick-command.v1";
constexpr std::string_view ack_command_domain = "oly.director.autonomy.ack-command.v1";
constexpr std::string_view advance_command_domain = "oly.director.autonomy.advance-command.v1";
constexpr std::string_view step_memory_id_domain = "oly.director.autonomy.memory-id.v1";
constexpr std::string_view step_memory_command_domain =
    "oly.director.autonomy.memory-command.v1";
constexpr std::uint64_t max_ulid_timestamp_ms = 0xFFFFFFFFFFFFull;
constexpr std::size_t max_injection_text_bytes = 16 * 1024;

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

bool printable_ascii(std::string_view value) {
    return std::all_of(value.begin(), value.end(),
                       [](unsigned char c) { return c >= 0x20 && c <= 0x7E; });
}

Error invalid_run(std::string_view message) {
    return err("director.invalid_autonomy_run", std::string{message});
}

CommandId derive_command(std::string_view domain, const DirectorScope& scope,
                         SessionId session, std::span<const std::uint64_t> arguments,
                         std::int64_t timestamp_ms) {
    if (timestamp_ms < 0 ||
        static_cast<std::uint64_t>(timestamp_ms) > max_ulid_timestamp_ms) {
        return {};
    }
    Bytes material;
    append_text(material, domain);
    append_bytes(material, scope.tenant.bytes());
    append_bytes(material, scope.world.bytes());
    append_bytes(material, session.bytes());
    for (const auto value : arguments) append_u64(material, value);
    const auto digest = sha256(material);
    Ulid::Bytes bytes{};
    const auto stamp = static_cast<std::uint64_t>(timestamp_ms);
    for (int i = 0; i < 6; ++i) {
        bytes[i] = static_cast<std::byte>((stamp >> (40 - 8 * i)) & 0xffu);
    }
    std::copy_n(digest.bytes.begin(), 10, bytes.begin() + 6);
    return CommandId::from_bytes(bytes);
}

bool valid_step_memory_subject(const DirectorScope& scope, SessionId session,
                               PrincipalId actor, std::uint64_t turn_seq,
                               std::uint32_t step_index) {
    return !scope.tenant.is_nil() && !scope.world.is_nil() && !session.is_nil() &&
           !actor.is_nil() && turn_seq > 0 && turn_seq <= max_director_counter &&
           step_index < max_director_autonomy_turns;
}

void append_step_memory_subject(Bytes& material, const DirectorScope& scope,
                                SessionId session, PrincipalId actor,
                                std::uint64_t turn_seq, std::uint32_t step_index) {
    append_bytes(material, scope.tenant.bytes());
    append_bytes(material, scope.world.bytes());
    append_bytes(material, session.bytes());
    append_bytes(material, actor.bytes());
    append_u64(material, turn_seq);
    append_u64(material, static_cast<std::uint64_t>(step_index));
}

// Shape validation shared by stored rows and proposed saves; revision and timestamps
// are checked separately because a save lets the store assign them.
Result<void> validate_run_content(const DirectorAutonomyRun& run) {
    if (run.revision > max_director_counter) {
        return unexpected(invalid_run("autonomy revision is out of range"));
    }
    const bool idle = !run.active_turn.has_value() && run.active_turn_seq == 0 &&
                      run.active_turn_created_at_ms == 0 && run.active_turn_turns == 0 &&
                      run.active_turn_injection_watermark == 0 && run.active_step == 0 &&
                      run.step_attempts == 0 &&
                      run.step_state == AutonomyStepState::none && run.step_command.is_nil() &&
                      run.step_error.empty();
    if (idle) return {};
    if (!run.active_turn.has_value() || run.active_turn->is_nil()) {
        return unexpected(invalid_run("an active turn id is required"));
    }
    if (run.active_turn_seq == 0 || run.active_turn_seq > max_director_counter) {
        return unexpected(invalid_run("active turn sequence must be positive and bounded"));
    }
    if (run.active_turn_created_at_ms < 0) {
        return unexpected(invalid_run("active turn timestamp must be non-negative"));
    }
    if (run.active_turn_turns == 0 || run.active_turn_turns > max_director_autonomy_turns) {
        return unexpected(invalid_run("active turn count must be 1..16"));
    }
    if (run.active_step >= run.active_turn_turns) {
        return unexpected(invalid_run("active step must be below the granted turn count"));
    }
    if (run.step_attempts > max_director_autonomy_attempts) {
        return unexpected(invalid_run("step attempts exceed the maximum budget"));
    }
    switch (run.step_state) {
    case AutonomyStepState::none:
        if (!run.step_command.is_nil() || !run.step_error.empty()) {
            return unexpected(invalid_run("a 'none' step carries no command or error"));
        }
        return {};
    case AutonomyStepState::submitted:
        if (run.step_command.is_nil() || !run.step_error.empty()) {
            return unexpected(invalid_run("a 'submitted' step needs a command and no error"));
        }
        return {};
    case AutonomyStepState::failed:
        if (run.step_command.is_nil() || run.step_attempts == 0) {
            return unexpected(invalid_run("a 'failed' step keeps its command and attempts"));
        }
        if (run.step_error.empty() ||
            run.step_error.size() > max_director_autonomy_error_chars ||
            !printable_ascii(run.step_error)) {
            return unexpected(invalid_run("a 'failed' step needs a bounded printable code"));
        }
        return {};
    }
    return unexpected(invalid_run("unknown autonomy step state"));
}

} // namespace

const char* autonomy_step_state_name(AutonomyStepState state) noexcept {
    switch (state) {
    case AutonomyStepState::none: return "none";
    case AutonomyStepState::submitted: return "submitted";
    case AutonomyStepState::failed: return "failed";
    }
    return nullptr;
}

std::optional<AutonomyStepState> autonomy_step_state_from_name(std::string_view name) noexcept {
    if (name == "none") return AutonomyStepState::none;
    if (name == "submitted") return AutonomyStepState::submitted;
    if (name == "failed") return AutonomyStepState::failed;
    return std::nullopt;
}

Result<void> validate_director_autonomy_run(const DirectorAutonomyRun& run) {
    if (auto valid = validate_director_turn_scope(run.ledger_scope); !valid) return valid;
    if (auto content = validate_run_content(run); !content) return content;
    if (run.revision == 0) {
        if (run.active_turn.has_value()) {
            return unexpected(invalid_run("an uninitialized run cannot hold an active turn"));
        }
        if (run.created_at_ms.has_value() || run.updated_at_ms.has_value()) {
            return unexpected(invalid_run("an uninitialized run has no timestamps"));
        }
        return {};
    }
    if (!run.created_at_ms.has_value() || *run.created_at_ms < 0) {
        return unexpected(invalid_run("a stored run needs a non-negative created_at"));
    }
    if (!run.updated_at_ms.has_value() || *run.updated_at_ms < *run.created_at_ms) {
        return unexpected(invalid_run("updated_at must not precede created_at"));
    }
    return {};
}

Result<void> validate_get_autonomy_run_request(const GetAutonomyRunRequest& request) {
    if (auto valid = validate_director_turn_scope(request.ledger_scope); !valid) return valid;
    if (request.reader.is_nil()) {
        return unexpected(err("director.invalid_reader", "autonomy reader is required"));
    }
    return {};
}

Result<void> validate_save_autonomy_run_request(const SaveAutonomyRunRequest& request) {
    if (auto valid = validate_director_turn_scope(request.ledger_scope); !valid) return valid;
    if (request.actor.is_nil()) {
        return unexpected(err("director.invalid_actor", "autonomy actor is required"));
    }
    if (request.expected_revision > max_director_counter) {
        return unexpected(invalid_run("expected revision is out of range"));
    }
    if (!(request.next.ledger_scope == request.ledger_scope)) {
        return unexpected(invalid_run("next state scope must match the request scope"));
    }
    return validate_run_content(request.next);
}

CommandId director_autonomy_tick_command(const DirectorScope& scope, SessionId session,
                                         std::uint64_t expected_turn_seq,
                                         std::int64_t timestamp_ms) {
    const std::array<std::uint64_t, 1> arguments{expected_turn_seq};
    return derive_command(tick_command_domain, scope, session, arguments, timestamp_ms);
}

CommandId director_autonomy_ack_command(const DirectorScope& scope, SessionId session,
                                        std::uint64_t turn_seq, std::uint64_t injection_seq,
                                        std::int64_t timestamp_ms) {
    const std::array<std::uint64_t, 2> arguments{turn_seq, injection_seq};
    return derive_command(ack_command_domain, scope, session, arguments, timestamp_ms);
}

CommandId director_autonomy_advance_command(const DirectorScope& scope, SessionId session,
                                            std::uint64_t target_seq,
                                            std::int64_t timestamp_ms) {
    const std::array<std::uint64_t, 1> arguments{target_seq};
    return derive_command(advance_command_domain, scope, session, arguments, timestamp_ms);
}

MemoryId director_autonomy_step_memory_id(const DirectorScope& scope, SessionId session,
                                          PrincipalId actor, std::uint64_t turn_seq,
                                          std::uint32_t step_index) {
    if (!valid_step_memory_subject(scope, session, actor, turn_seq, step_index)) return {};
    Bytes material;
    append_text(material, step_memory_id_domain);
    append_step_memory_subject(material, scope, session, actor, turn_seq, step_index);
    const auto digest = sha256(material);
    Ulid::Bytes bytes{};
    std::copy_n(digest.bytes.begin(), bytes.size(), bytes.begin());
    return MemoryId::from_bytes(bytes);
}

CommandId director_autonomy_step_memory_command(const DirectorScope& scope, SessionId session,
                                                PrincipalId actor, std::uint64_t turn_seq,
                                                std::uint32_t step_index,
                                                std::int64_t timestamp_ms) {
    if (!valid_step_memory_subject(scope, session, actor, turn_seq, step_index)) return {};
    if (timestamp_ms < 0 ||
        static_cast<std::uint64_t>(timestamp_ms) > max_ulid_timestamp_ms) {
        return {};
    }
    Bytes material;
    append_text(material, step_memory_command_domain);
    append_step_memory_subject(material, scope, session, actor, turn_seq, step_index);
    const auto digest = sha256(material);
    Ulid::Bytes bytes{};
    const auto stamp = static_cast<std::uint64_t>(timestamp_ms);
    for (int i = 0; i < 6; ++i) {
        bytes[i] = static_cast<std::byte>((stamp >> (40 - 8 * i)) & 0xffu);
    }
    std::copy_n(digest.bytes.begin(), 10, bytes.begin() + 6);
    return CommandId::from_bytes(bytes);
}

Result<AutonomyPrompt> build_director_autonomy_prompt(
    std::span<const DirectorInjection> pending_injections,
    std::uint64_t after_injection_seq, std::uint64_t through_injection_seq,
    std::span<const std::string_view> prior_outputs,
    std::span<const std::string_view> recalled_memories) {
    if (after_injection_seq > through_injection_seq) {
        return unexpected(err("director.invalid_autonomy_prompt",
                              "injection window must not be reversed"));
    }
    AutonomyPrompt prompt;
    prompt.text = "Continue this session as an autonomous agent. Respond with your next turn.";
    for (const auto memory : recalled_memories) {
        if (prompt.memories_included >= max_director_autonomy_memories) {
            prompt.memories_truncated = true;
            break;
        }
        if (memory.empty() || memory.size() > max_director_autonomy_prompt_bytes) {
            return unexpected(err("director.invalid_autonomy_prompt",
                                  "recalled memory is outside the bounded form"));
        }
        std::string block;
        block.reserve(memory.size() + 12);
        block += "\n[memory] ";
        block += memory;
        if (prompt.text.size() + block.size() > max_director_autonomy_prompt_bytes) {
            prompt.memories_truncated = true;
            break;
        }
        prompt.text += block;
        ++prompt.memories_included;
    }
    const std::size_t skip_outputs = prior_outputs.size() > max_director_autonomy_prior_outputs
                                         ? prior_outputs.size() - max_director_autonomy_prior_outputs
                                         : 0;
    for (std::size_t index = skip_outputs; index < prior_outputs.size(); ++index) {
        const auto output = prior_outputs[index];
        if (output.empty() || output.size() > max_director_autonomy_prompt_bytes) {
            return unexpected(err("director.invalid_autonomy_prompt",
                                  "prior model output is outside the bounded form"));
        }
        std::string block;
        block.reserve(output.size() + 20);
        block += "\n[previous-output] ";
        block += output;
        if (prompt.text.size() + block.size() > max_director_autonomy_prompt_bytes) {
            prompt.prior_outputs_truncated = true;
            break;
        }
        prompt.text += block;
        ++prompt.prior_outputs_included;
    }
    std::uint64_t last_seq = after_injection_seq;
    for (const auto& injection : pending_injections) {
        if (injection.seq <= after_injection_seq) continue;
        if (injection.seq > through_injection_seq) break;
        if (injection.seq <= last_seq) {
            return unexpected(err("director.invalid_autonomy_prompt",
                                  "pending injections must be in ascending sequence order"));
        }
        const char* kind = director_injection_kind_name(injection.kind);
        if (kind == nullptr || injection.text.empty() ||
            injection.text.size() > max_injection_text_bytes) {
            return unexpected(err("director.invalid_autonomy_prompt",
                                  "pending injection is outside the bounded form"));
        }
        last_seq = injection.seq;
        std::string block;
        block.reserve(injection.text.size() + 16);
        block += "\n[";
        block += kind;
        block += "] ";
        block += injection.text;
        if (prompt.text.size() + block.size() > max_director_autonomy_prompt_bytes) {
            prompt.injections_truncated = true;
            break;
        }
        prompt.text += block;
        ++prompt.injections_included;
    }
    return prompt;
}

} // namespace oly::director
