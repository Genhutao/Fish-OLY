// OLY · director: strong identifiers, bounded vocabulary and encoding bounds for the
// persistent director control plane over F5 timeline sessions. Header-only so services
// and codecs can name these types without a link-time dependency cycle.
#pragma once

#include "oly/core/id.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

namespace oly::director {

struct TagDirectorInjection {};
struct TagDirectorRecall {};
struct TagDirectorTurn {};
struct TagDirectorMemoryTranslation {};
struct TagDirectorBatch {};

using DirectorInjectionId = UlidId<TagDirectorInjection>;
using DirectorRecallId = UlidId<TagDirectorRecall>;
using DirectorTurnId = UlidId<TagDirectorTurn>;
using DirectorMemoryTranslationId = UlidId<TagDirectorMemoryTranslation>;
using DirectorBatchId = UlidId<TagDirectorBatch>;

// Speed is a fixed-point Q16.16 ratio applied to the session clock: 0.25 -> 16384,
// 1.0 -> 65536 (the default), 16.0 -> 1048576. Integers keep digests, storage and
// replays exact across restarts and platforms.
inline constexpr std::uint32_t director_min_rate_q16 = 1u << 14;   // 0.25
inline constexpr std::uint32_t director_max_rate_q16 = 16u << 16;  // 16.0
inline constexpr std::uint32_t director_default_rate_q16 = 1u << 16; // 1.0

// Manual step requests while paused are bounded per command and cumulative state never
// exceeds a signed 64-bit bigint (the storage head column width).
inline constexpr std::uint32_t min_director_step = 1;
inline constexpr std::uint32_t max_director_step = 16;
inline constexpr std::uint64_t max_director_counter =
    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

// Injection narration/ambient payload bound and recall reason bound. Text must be
// non-empty valid UTF-8 with no C0 control bytes except TAB/LF/CR and no DEL.
inline constexpr std::size_t max_director_injection_bytes = 16 * 1024;
inline constexpr std::size_t max_director_reason_bytes = 256;

inline constexpr std::uint32_t max_director_page_rows = 256;
inline constexpr std::uint32_t default_director_page_rows = 64;

// ── World-level batch director control bounds (F5+++++) ────────────────────
// One signed batch command targets an explicit, unique, canonicalized (ascending id)
// set of 1..32 sessions of one world; audit pages are bounded to 64 batch receipts.
inline constexpr std::uint32_t max_director_batch_sessions = 32;
inline constexpr std::uint32_t max_director_batch_page_rows = 64;
inline constexpr std::uint32_t default_director_batch_page_rows = 64;

inline constexpr std::uint32_t director_request_schema_version = 1;

// ── Injection -> memory translation bounds (F5++++) ───────────────────────
// One committed injection becomes one pending translation; reconciliation applies at
// most a bounded batch per call. The target memory candidate revision is a fixed
// episode of the injecting principal in the injection's session (owner=persona=actor).
inline constexpr std::uint32_t max_director_memory_translation_batch = 32;
inline constexpr std::uint32_t default_director_memory_translation_page = 64;
inline constexpr std::size_t max_director_memory_error_code = 96;
inline constexpr double director_memory_confidence = 1.0;
inline constexpr double director_memory_importance = 0.5;
inline constexpr std::string_view director_memory_inducer_version = "director.inject.v1";

// ── Runtime turn ledger bounds (F5++) ──────────────────────────────────────
// A tick is a bounded quantized beat count (1..16 autonomous beats since the last turn),
// never a wall-clock delta: the caller's beat pump owns time, the ledger owns deterministic
// accumulation. `rate_q16` is Q16.16 turns-per-beat; the fractional remainder is carried
// across ticks in [0, 65536). A tick whose raw turn count exceeds the burst cap is clamped
// to the cap with the accumulator saturated — turns are bounded intent snapshots, not
// committed work, so shedding surplus autonomous progress is safe and lossless for state.
inline constexpr std::uint32_t max_director_ticks = 16;                 // beats per tick
inline constexpr std::uint32_t max_director_turns_per_tick = 16;        // hard burst cap
inline constexpr std::uint64_t director_accumulator_scale = 1ull << 16; // Q16.16 divisor
inline constexpr std::uint64_t max_director_accumulator =
    director_accumulator_scale - 1; // remainder is always < one whole turn
inline constexpr std::uint64_t max_director_turn_seq =
    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

inline constexpr bool valid_director_rate_q16(std::uint32_t rate_q16) noexcept {
    return rate_q16 >= director_min_rate_q16 && rate_q16 <= director_max_rate_q16;
}

inline constexpr bool valid_director_step_count(std::uint32_t count) noexcept {
    return count >= min_director_step && count <= max_director_step;
}

// True when `text` is a non-empty bounded UTF-8 injection payload. Printable text,
// CJK and line breaks are accepted; NUL and other control bytes are rejected so a
// directive can never smuggle terminal/control sequences into audit logs.
inline bool valid_director_injection_text(std::string_view text) noexcept {
    if (text.empty() || text.size() > max_director_injection_bytes) return false;
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<unsigned char>(text[i]);
        if (lead == 0x09u || lead == 0x0au || lead == 0x0du) {
            ++i;
            continue;
        }
        if (lead < 0x20u || lead == 0x7fu) return false;
        if (lead < 0x80u) {
            ++i;
            continue;
        }
        std::size_t width = 0;
        unsigned char low = 0x80u;
        unsigned char high = 0xbfu;
        if (lead >= 0xc2u && lead <= 0xdfu) {
            width = 2;
        } else if (lead >= 0xe0u && lead <= 0xefu) {
            width = 3;
            if (lead == 0xe0u) low = 0xa0u;
            if (lead == 0xedu) high = 0x9fu;
        } else if (lead >= 0xf0u && lead <= 0xf4u) {
            width = 4;
            if (lead == 0xf0u) low = 0x90u;
            if (lead == 0xf4u) high = 0x8fu;
        } else {
            return false;
        }
        if (i + width > text.size()) return false;
        const auto second = static_cast<unsigned char>(text[i + 1]);
        if (second < low || second > high) return false;
        for (std::size_t j = 2; j < width; ++j) {
            const auto cont = static_cast<unsigned char>(text[i + j]);
            if ((cont & 0xc0u) != 0x80u) return false;
        }
        i += width;
    }
    return true;
}

// Recall reasons are optional human-facing evidence: empty or bounded printable ASCII
// (space..'~'), no control byte and no non-ASCII byte.
inline bool valid_director_reason(std::string_view reason) noexcept {
    if (reason.size() > max_director_reason_bytes) return false;
    for (const char raw : reason) {
        const auto c = static_cast<unsigned char>(raw);
        if (c < 0x20u || c > 0x7eu) return false;
    }
    return true;
}

} // namespace oly::director
