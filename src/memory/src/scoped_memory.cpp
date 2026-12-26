// OLY · memory: F3 scoped memory validation, canonical digests, tokenizer,
// lineage visibility, overlay folding and deterministic Q16.16 scoring.
#include "oly/memory/scoped_memory.hpp"

#include "oly/core/hash.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace oly::memory {
namespace {

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char raw : text) {
        out.push_back(static_cast<std::byte>(static_cast<unsigned char>(raw)));
    }
    return out;
}

std::vector<std::byte> u64_bytes(std::uint64_t value) {
    std::vector<std::byte> out(8);
    for (std::size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<std::byte>((value >> (56 - i * 8)) & 0xffu);
    }
    return out;
}

std::vector<std::byte> i64_bytes(std::int64_t value) {
    return u64_bytes(static_cast<std::uint64_t>(value));
}

std::vector<std::byte> double_bytes(double value) {
    return u64_bytes(std::bit_cast<std::uint64_t>(value));
}

template <typename Id>
std::vector<std::byte> id_bytes(const Id& id) {
    const auto& bytes = id.bytes();
    return std::vector<std::byte>(bytes.begin(), bytes.end());
}

std::vector<std::byte> content_bytes(const ContentId& id) {
    return std::vector<std::byte>(id.bytes.begin(), id.bytes.end());
}

void add(cell::CanonicalRequest& canonical, std::string name,
         std::vector<std::byte> value) {
    canonical.fields.push_back(cell::RequestField{std::move(name), std::move(value)});
}

void add_text(cell::CanonicalRequest& canonical, std::string name, std::string_view text) {
    add(canonical, std::move(name), bytes_of(text));
}

void add_u64(cell::CanonicalRequest& canonical, std::string name, std::uint64_t value) {
    add(canonical, std::move(name), u64_bytes(value));
}

void add_i64(cell::CanonicalRequest& canonical, std::string name, std::int64_t value) {
    add(canonical, std::move(name), i64_bytes(value));
}

void add_double(cell::CanonicalRequest& canonical, std::string name, double value) {
    add(canonical, std::move(name), double_bytes(value));
}

void add_scope(cell::CanonicalRequest& canonical, const MemoryScope& scope) {
    add(canonical, "scope.tenant", id_bytes(scope.tenant));
    add(canonical, "scope.world", id_bytes(scope.world));
    add(canonical, "scope.owner", id_bytes(scope.owner));
    add(canonical, "scope.persona", id_bytes(scope.persona));
    add(canonical, "scope.session", id_bytes(scope.session));
}

void add_revision_input(cell::CanonicalRequest& canonical, const MemoryRevisionInput& input) {
    add_u64(canonical, "input.kind", static_cast<std::uint64_t>(input.kind));
    add_text(canonical, "input.content", input.content);
    add_u64(canonical, "input.has_structure", input.structure ? 1u : 0u);
    if (input.structure) {
        add_u64(canonical, "input.structure.schema", 1u);
        add_text(canonical, "input.structure.lexicon", input.structure->lexicon_version);
        add_text(canonical, "input.structure.subject", input.structure->subject);
        add_text(canonical, "input.structure.predicate", input.structure->predicate);
        add_text(canonical, "input.structure.object", input.structure->object);
        add_u64(canonical, "input.structure.object_type",
                static_cast<std::uint64_t>(input.structure->object_type));
    }
    add_i64(canonical, "input.valid_from_ms", input.valid_from_ms);
    add_u64(canonical, "input.has_valid_to", input.valid_to_ms ? 1u : 0u);
    if (input.valid_to_ms) add_i64(canonical, "input.valid_to_ms", *input.valid_to_ms);
    add_i64(canonical, "input.observed_at_ms", input.observed_at_ms);
    add_double(canonical, "input.confidence", input.confidence);
    add_double(canonical, "input.importance", input.importance);
    add_i64(canonical, "input.decay_half_life_ms", input.decay_half_life_ms);
    add_u64(canonical, "input.source_seq", input.source_seq);
    add_text(canonical, "input.inducer_version", input.inducer_version);
}

bool valid_ascii_name(std::string_view text, std::size_t max_len) noexcept {
    if (text.empty() || text.size() > max_len) return false;
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')) {
            return false;
        }
    }
    return true;
}

bool valid_predicate(std::string_view text) noexcept {
    if (text.empty() || text.size() > max_scoped_memory_predicate) return false;
    const auto first = static_cast<unsigned char>(text.front());
    if (!(first >= 'a' && first <= 'z')) return false;
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
              c == '.' || c == '-')) {
            return false;
        }
    }
    return true;
}

bool valid_object_type(MemoryObjectType type) noexcept {
    return type == MemoryObjectType::entity || type == MemoryObjectType::literal ||
           type == MemoryObjectType::time;
}

bool valid_kind(MemoryKind kind) noexcept {
    return kind == MemoryKind::fact || kind == MemoryKind::summary ||
           kind == MemoryKind::episode;
}

bool valid_utf8(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const unsigned char first = static_cast<unsigned char>(text[i]);
        if (first == 0) return false;
        if (first < 0x80) {
            ++i;
            continue;
        }
        std::uint32_t cp = 0;
        std::size_t len = 0;
        std::uint32_t minimum = 0;
        if ((first & 0xe0) == 0xc0) {
            cp = first & 0x1f;
            len = 2;
            minimum = 0x80;
        } else if ((first & 0xf0) == 0xe0) {
            cp = first & 0x0f;
            len = 3;
            minimum = 0x800;
        } else if ((first & 0xf8) == 0xf0) {
            cp = first & 0x07;
            len = 4;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (i + len > text.size()) return false;
        for (std::size_t j = 1; j < len; ++j) {
            const unsigned char next = static_cast<unsigned char>(text[i + j]);
            if ((next & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (next & 0x3f);
        }
        if (cp < minimum || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) || cp == 0) {
            return false;
        }
        i += len;
    }
    return true;
}

Result<std::vector<std::uint32_t>> decode_utf8_codepoints(std::string_view text) {
    std::vector<std::uint32_t> cps;
    cps.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        const unsigned char first = static_cast<unsigned char>(text[i]);
        if (first == 0) return unexpected(err("memory.invalid_text", "NUL codepoint"));
        if (first < 0x80) {
            cps.push_back(first);
            ++i;
            continue;
        }
        std::uint32_t cp = 0;
        std::size_t len = 0;
        std::uint32_t minimum = 0;
        if ((first & 0xe0) == 0xc0) {
            cp = first & 0x1f;
            len = 2;
            minimum = 0x80;
        } else if ((first & 0xf0) == 0xe0) {
            cp = first & 0x0f;
            len = 3;
            minimum = 0x800;
        } else if ((first & 0xf8) == 0xf0) {
            cp = first & 0x07;
            len = 4;
            minimum = 0x10000;
        } else {
            return unexpected(err("memory.invalid_text", "invalid UTF-8 lead byte"));
        }
        if (i + len > text.size()) {
            return unexpected(err("memory.invalid_text", "truncated UTF-8 sequence"));
        }
        for (std::size_t j = 1; j < len; ++j) {
            const unsigned char next = static_cast<unsigned char>(text[i + j]);
            if ((next & 0xc0) != 0x80) {
                return unexpected(err("memory.invalid_text", "invalid UTF-8 continuation"));
            }
            cp = (cp << 6) | (next & 0x3f);
        }
        if (cp < minimum || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) || cp == 0) {
            return unexpected(err("memory.invalid_text", "invalid UTF-8 codepoint"));
        }
        cps.push_back(cp);
        i += len;
    }
    return cps;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else {
        out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
}

Result<std::vector<std::string>> tokenize_utf8_tokens(std::string_view text) {
    auto decoded = decode_utf8_codepoints(text);
    if (!decoded) return unexpected(decoded.error());
    const auto& codepoints = *decoded;
    std::vector<std::string> tokens;
    std::size_t i = 0;
    while (i < codepoints.size()) {
        const std::uint32_t cp = codepoints[i];
        if (cp < 0x80 && ((cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') ||
                          (cp >= 'a' && cp <= 'z'))) {
            std::string run;
            run.reserve(64);
            while (i < codepoints.size()) {
                const std::uint32_t c = codepoints[i];
                if (c >= 0x80 || !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                                   (c >= 'a' && c <= 'z'))) {
                    break;
                }
                char ch = static_cast<char>(c);
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
                run.push_back(ch);
                ++i;
                if (run.size() == 64) {
                    tokens.push_back(run);
                    run.clear();
                }
            }
            if (!run.empty()) tokens.push_back(std::move(run));
            continue;
        }
        if (cp >= 0x80) {
            std::vector<std::uint32_t> run;
            while (i < codepoints.size() && codepoints[i] >= 0x80) {
                run.push_back(codepoints[i]);
                ++i;
            }
            if (run.size() == 1) {
                std::string token;
                append_utf8(token, run.front());
                tokens.push_back(std::move(token));
            } else if (run.size() >= 2) {
                for (std::size_t j = 0; j + 1 < run.size(); ++j) {
                    std::string token;
                    append_utf8(token, run[j]);
                    append_utf8(token, run[j + 1]);
                    tokens.push_back(std::move(token));
                }
            }
            continue;
        }
        ++i;
    }
    return tokens;
}

bool valid_importance_or_zero(double value) noexcept {
    // Non-pin operations require exactly positive zero for their unused field.
    return value == 0.0 && !std::signbit(value);
}

bool valid_confidence(double value) noexcept {
    return std::isfinite(value) && value >= 0.0 && value <= 1.0 &&
           !(value == 0.0 && std::signbit(value));
}

bool valid_structure(const MemoryStructure& structure,
                     std::size_t max_lexicon, std::size_t max_subject,
                     std::size_t max_object, std::string& error) {
    if (!valid_ascii_name(structure.lexicon_version, max_lexicon)) {
        error = "invalid lexicon version";
        return false;
    }
    if (structure.subject.empty() || structure.subject.size() > max_subject ||
        !valid_utf8(structure.subject)) {
        error = "invalid structure subject";
        return false;
    }
    if (!valid_predicate(structure.predicate)) {
        error = "invalid structure predicate";
        return false;
    }
    if (structure.object.empty() || structure.object.size() > max_object ||
        !valid_utf8(structure.object)) {
        error = "invalid structure object";
        return false;
    }
    if (!valid_object_type(structure.object_type)) {
        error = "invalid structure object type";
        return false;
    }
    return true;
}

std::uint32_t q16_from_unit(double value) noexcept {
    if (!std::isfinite(value) || value <= 0.0) return 0;
    if (value >= 1.0) return 65536;
    const double scaled = std::floor(value * 65536.0 + 0.5);
    if (scaled <= 0.0) return 0;
    if (scaled >= 65536.0) return 65536;
    return static_cast<std::uint32_t>(scaled);
}

std::uint32_t ratio_q16(std::uint64_t numerator, std::uint64_t age) noexcept {
    if (numerator == 0) return 0;
    if (age == 0) return 65536;
    if (numerator > std::numeric_limits<std::uint64_t>::max() - age) return 0;
    if (numerator > std::numeric_limits<std::uint64_t>::max() / 65536ull) return 0;
    const std::uint64_t denominator = numerator + age;
    const std::uint64_t scaled = numerator * 65536ull;
    const std::uint64_t quotient = scaled / denominator;
    const std::uint64_t remainder = scaled % denominator;
    const std::uint64_t rounded =
        quotient + (remainder >= denominator - remainder ? 1ull : 0ull);
    if (rounded >= 65536ull) return 65536;
    return static_cast<std::uint32_t>(rounded);
}

std::uint32_t mul_q16(std::uint32_t a, std::uint32_t b) noexcept {
    const std::uint64_t product = static_cast<std::uint64_t>(a) * b;
    return static_cast<std::uint32_t>((product + 32768ull) / 65536ull);
}

} // namespace

const char* memory_overlay_op_name(MemoryOverlayOp op) noexcept {
    switch (op) {
        case MemoryOverlayOp::Accept: return "accept";
        case MemoryOverlayOp::Edit: return "edit";
        case MemoryOverlayOp::Merge: return "merge";
        case MemoryOverlayOp::Delete: return "delete";
        case MemoryOverlayOp::PinImportance: return "pin_importance";
        case MemoryOverlayOp::Restore: return "restore";
    }
    return "";
}

std::optional<MemoryOverlayOp> memory_overlay_op_from_name(std::string_view name) noexcept {
    if (name == "accept") return MemoryOverlayOp::Accept;
    if (name == "edit") return MemoryOverlayOp::Edit;
    if (name == "merge") return MemoryOverlayOp::Merge;
    if (name == "delete") return MemoryOverlayOp::Delete;
    if (name == "pin_importance") return MemoryOverlayOp::PinImportance;
    if (name == "restore") return MemoryOverlayOp::Restore;
    return std::nullopt;
}

const char* memory_kind_name(MemoryKind kind) noexcept {
    switch (kind) {
        case MemoryKind::fact: return "fact";
        case MemoryKind::summary: return "summary";
        case MemoryKind::episode: return "episode";
    }
    return "";
}

const char* memory_effective_state_name(MemoryEffectiveState state) noexcept {
    switch (state) {
        case MemoryEffectiveState::active: return "active";
        case MemoryEffectiveState::deleted: return "deleted";
        case MemoryEffectiveState::merged: return "merged";
    }
    return "";
}

const char* memory_retention_state_name(MemoryRetentionState state) noexcept {
    switch (state) {
        case MemoryRetentionState::retained: return "retained";
        case MemoryRetentionState::expired: return "expired";
        case MemoryRetentionState::forgotten: return "forgotten";
    }
    return "";
}

MemoryEffectiveState effective_memory_state(const MemoryOverlayState& overlay) noexcept {
    if (overlay.merge_target.has_value()) return MemoryEffectiveState::merged;
    if (overlay.deleted) return MemoryEffectiveState::deleted;
    return MemoryEffectiveState::active;
}

std::size_t MemoryScopeHash::operator()(const MemoryScope& scope) const noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    const auto mix = [&hash](const auto& id) {
        for (const auto byte : id.bytes()) {
            hash ^= static_cast<std::uint64_t>(
                std::to_integer<unsigned char>(byte));
            hash *= 1099511628211ull;
        }
    };
    mix(scope.tenant);
    mix(scope.world);
    mix(scope.owner);
    mix(scope.persona);
    mix(scope.session);
    return static_cast<std::size_t>(hash);
}

Result<void> validate_memory_scope(const MemoryScope& scope) {
    if (scope.tenant.is_nil() || scope.world.is_nil() || scope.owner.is_nil() ||
        scope.persona.is_nil() || scope.session.is_nil()) {
        return unexpected(err("memory.invalid_scope", "all scope identifiers are required"));
    }
    return {};
}

Result<void> validate_memory_mutation_identity(const MemoryScope& scope,
                                               const cell::CommandIdentity& identity,
                                               std::string_view expected_action) {
    const auto& key = identity.key;
    if (identity.format != cell::command_identity_version ||
        key.resource.tenant.is_nil() || key.resource.stream.is_nil() ||
        key.principal.is_nil() || key.command.is_nil() ||
        key.resource.tenant != scope.tenant ||
        key.resource.stream.bytes() != scope.session.bytes() ||
        key.principal != scope.owner ||
        std::string_view(key.action) != expected_action ||
        identity.issuer_generation.value <= 0 ||
        identity.issued_at.value < 0 ||
        identity.admission_until.value <= identity.issued_at.value ||
        identity.authentication.is_nil()) {
        return unexpected(err("memory.invalid_identity",
                              "command identity does not match scope or action"));
    }
    return {};
}

Result<cell::RequestDigest> digest_memory_put_revision(
    const MemoryPutRevisionRequest& request) {
    cell::CanonicalRequest canonical{1, {}};
    add_scope(canonical, request.scope);
    add(canonical, "memory", id_bytes(request.memory));
    add_u64(canonical, "expected_revision", request.expected_revision);
    add_revision_input(canonical, request.input);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_memory_review(const MemoryReviewRequest& request) {
    cell::CanonicalRequest canonical{1, {}};
    add_scope(canonical, request.scope);
    add(canonical, "memory", id_bytes(request.memory));
    add_u64(canonical, "expected_candidate_revision",
            request.expected_candidate_revision);
    add_u64(canonical, "expected_overlay_revision", request.expected_overlay_revision);
    add_text(canonical, "op", memory_overlay_op_name(request.op));
    add_text(canonical, "content", request.content);
    add_double(canonical, "importance", request.importance);
    add(canonical, "merge_target", id_bytes(request.merge_target));
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_memory_legacy_bind(
    const MemoryLegacyBindRequest& request) {
    cell::CanonicalRequest canonical{1, {}};
    add_scope(canonical, request.scope);
    add(canonical, "legacy_fingerprint", content_bytes(request.legacy_fingerprint));
    add(canonical, "memory", id_bytes(request.memory));
    add_u64(canonical, "candidate_revision", request.candidate_revision);
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_memory_set_retention(
    const MemorySetRetentionRequest& request) {
    cell::CanonicalRequest canonical{1, {}};
    add_scope(canonical, request.scope);
    add_u64(canonical, "retention_ms", static_cast<std::uint64_t>(request.retention_ms));
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_memory_forget(const MemoryForgetRequest& request) {
    cell::CanonicalRequest canonical{1, {}};
    add_scope(canonical, request.scope);
    add(canonical, "memory", id_bytes(request.memory));
    add_text(canonical, "reason", request.reason);
    return cell::digest_request(request.identity.key, canonical);
}

Result<void> validate_memory_put_revision_request(const MemoryPutRevisionRequest& request) {
    auto scope = validate_memory_scope(request.scope);
    if (!scope) return scope;
    if (request.memory.is_nil()) {
        return unexpected(err("memory.invalid_memory", "memory id must be non-nil"));
    }
    if (request.expected_revision >
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() - 1)) {
        return unexpected(err("memory.invalid_revision", "revision overflow"));
    }
    const auto& input = request.input;
    if (!valid_kind(input.kind)) {
        return unexpected(err("memory.invalid_kind", "unsupported memory kind"));
    }
    if (input.content.empty() || input.content.size() > max_scoped_memory_content ||
        !valid_utf8(input.content)) {
        return unexpected(err("memory.invalid_content",
                              "content must be 1..65536 bytes of valid UTF-8"));
    }
    if (input.structure) {
        std::string reason;
        if (!valid_structure(*input.structure, max_scoped_memory_lexicon_version,
                             max_scoped_memory_subject, max_scoped_memory_object, reason)) {
            return unexpected(err("memory.invalid_structure", reason));
        }
    }
    if (input.valid_from_ms < 0) {
        return unexpected(err("memory.invalid_time", "valid_from_ms must be non-negative"));
    }
    if (input.valid_to_ms && *input.valid_to_ms <= input.valid_from_ms) {
        return unexpected(err("memory.invalid_time", "valid_to_ms must exceed valid_from_ms"));
    }
    if (input.observed_at_ms < 0) {
        return unexpected(err("memory.invalid_time", "observed_at_ms must be non-negative"));
    }
    if (!valid_confidence(input.confidence)) {
        return unexpected(err("memory.invalid_confidence", "confidence must be in [0,1]"));
    }
    if (!valid_confidence(input.importance)) {
        return unexpected(err("memory.invalid_importance", "importance must be in [0,1]"));
    }
    if (input.decay_half_life_ms < 0 ||
        input.decay_half_life_ms > max_scoped_memory_decay_half_life_ms) {
        return unexpected(err("memory.invalid_decay", "decay half-life out of range"));
    }
    if (input.source_seq == 0 ||
        input.source_seq >
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("memory.invalid_source_seq",
                              "source_seq must fit a positive signed bigint"));
    }
    if (!valid_ascii_name(input.inducer_version, max_scoped_memory_inducer_version)) {
        return unexpected(err("memory.invalid_inducer", "invalid inducer version"));
    }
    auto identity = validate_memory_mutation_identity(request.scope, request.identity,
                                                       memory_revision_put_action);
    if (!identity) return identity;
    auto digest = digest_memory_put_revision(request);
    if (!digest) return unexpected(digest.error());
    if (!(request.digest == *digest)) {
        return unexpected(err("memory.identity_conflict", "digest mismatch"));
    }
    return {};
}

Result<void> validate_memory_review_request(const MemoryReviewRequest& request) {
    auto scope = validate_memory_scope(request.scope);
    if (!scope) return scope;
    if (request.memory.is_nil()) {
        return unexpected(err("memory.invalid_memory", "memory id must be non-nil"));
    }
    if (request.expected_candidate_revision == 0) {
        return unexpected(err("memory.review_invalid",
                              "expected candidate revision must be positive"));
    }
    if (request.expected_overlay_revision >=
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("memory.review_invalid", "revision expectation out of range"));
    }
    auto identity = validate_memory_mutation_identity(request.scope, request.identity,
                                                       memory_review_action);
    if (!identity) return identity;
    auto digest = digest_memory_review(request);
    if (!digest) return unexpected(digest.error());
    if (!(request.digest == *digest)) {
        return unexpected(err("memory.identity_conflict", "digest mismatch"));
    }
    switch (request.op) {
        case MemoryOverlayOp::Edit:
            if (request.content.empty() ||
                request.content.size() > max_scoped_memory_content ||
                !valid_utf8(request.content) || !valid_importance_or_zero(request.importance) ||
                !request.merge_target.is_nil()) {
                return unexpected(err("memory.review_invalid", "Edit requires only nonempty content"));
            }
            break;
        case MemoryOverlayOp::Merge:
            if (!request.content.empty() || !valid_importance_or_zero(request.importance) ||
                request.merge_target.is_nil() || request.merge_target == request.memory) {
                return unexpected(err("memory.review_invalid",
                                      "Merge requires a distinct merge target only"));
            }
            break;
        case MemoryOverlayOp::PinImportance:
            if (!request.content.empty() || !valid_confidence(request.importance) ||
                !request.merge_target.is_nil()) {
                return unexpected(err("memory.review_invalid",
                                      "PinImportance requires only importance in [0,1]"));
            }
            break;
        case MemoryOverlayOp::Accept:
        case MemoryOverlayOp::Delete:
        case MemoryOverlayOp::Restore:
            if (!request.content.empty() || !valid_importance_or_zero(request.importance) ||
                !request.merge_target.is_nil()) {
                return unexpected(err("memory.review_invalid", "unexpected review operation fields"));
            }
            break;
        default:
            return unexpected(err("memory.review_invalid", "unsupported review operation"));
    }
    return {};
}

Result<void> validate_memory_legacy_bind_request(const MemoryLegacyBindRequest& request) {
    auto scope = validate_memory_scope(request.scope);
    if (!scope) return scope;
    if (request.memory.is_nil()) {
        return unexpected(err("memory.invalid_memory", "memory id must be non-nil"));
    }
    if (request.legacy_fingerprint.is_nil()) {
        return unexpected(err("memory.invalid_legacy_fingerprint",
                              "legacy fingerprint must be non-zero"));
    }
    if (request.candidate_revision == 0) {
        return unexpected(err("memory.invalid_revision", "candidate revision must be positive"));
    }
    auto identity = validate_memory_mutation_identity(request.scope, request.identity,
                                                       memory_legacy_bind_action);
    if (!identity) return identity;
    auto digest = digest_memory_legacy_bind(request);
    if (!digest) return unexpected(digest.error());
    if (!(request.digest == *digest)) {
        return unexpected(err("memory.identity_conflict", "digest mismatch"));
    }
    return {};
}

bool valid_memory_retention_ms(std::int64_t retention_ms) noexcept {
    return retention_ms == 0 ||
           (retention_ms >= min_scoped_memory_retention_ms &&
            retention_ms <= max_scoped_memory_retention_ms);
}

Result<void> validate_memory_retention_reason(std::string_view reason) {
    if (reason.size() > max_scoped_memory_forget_reason_bytes || !valid_utf8(reason)) {
        return unexpected(err("memory.invalid_reason",
                              "reason must be <=200 bytes of valid UTF-8"));
    }
    for (const char ch : reason) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20 || byte == 0x7f) {
            return unexpected(err("memory.invalid_reason",
                                  "reason must not contain control characters"));
        }
    }
    return {};
}

Result<void> validate_memory_set_retention_request(
    const MemorySetRetentionRequest& request) {
    auto scope = validate_memory_scope(request.scope);
    if (!scope) return scope;
    if (!valid_memory_retention_ms(request.retention_ms)) {
        return unexpected(err("memory.invalid_retention",
                              "retention_ms must be 0 or 100..315360000000"));
    }
    auto identity = validate_memory_mutation_identity(request.scope, request.identity,
                                                       memory_retention_set_action);
    if (!identity) return identity;
    auto digest = digest_memory_set_retention(request);
    if (!digest) return unexpected(digest.error());
    if (!(request.digest == *digest)) {
        return unexpected(err("memory.identity_conflict", "digest mismatch"));
    }
    return {};
}

Result<void> validate_memory_forget_request(const MemoryForgetRequest& request) {
    auto scope = validate_memory_scope(request.scope);
    if (!scope) return scope;
    if (request.memory.is_nil()) {
        return unexpected(err("memory.invalid_memory", "memory id must be non-nil"));
    }
    auto reason = validate_memory_retention_reason(request.reason);
    if (!reason) return reason;
    auto identity = validate_memory_mutation_identity(request.scope, request.identity,
                                                       memory_forget_action);
    if (!identity) return identity;
    auto digest = digest_memory_forget(request);
    if (!digest) return unexpected(digest.error());
    if (!(request.digest == *digest)) {
        return unexpected(err("memory.identity_conflict", "digest mismatch"));
    }
    return {};
}

MemoryRetentionState compute_memory_retention_state(bool forgotten,
                                                    std::int64_t retention_ms,
                                                    std::int64_t recorded_at_ms,
                                                    std::int64_t now_ms) noexcept {
    if (forgotten) return MemoryRetentionState::forgotten;
    if (retention_ms <= 0 || now_ms < recorded_at_ms) {
        return MemoryRetentionState::retained;
    }
    if (now_ms - recorded_at_ms >= retention_ms) {
        return MemoryRetentionState::expired;
    }
    return MemoryRetentionState::retained;
}

Result<void> validate_memory_recall_request(const MemoryRecallRequest& request) {
    auto scope = validate_memory_scope(request.scope);
    if (!scope) return scope;
    // include_ancestors is an accepted F5 transport switch. It never grants visibility by
    // itself: only a resolved `lineage` graph widens memory_visibility_segments, so this
    // validator stays independent of the timeline domain/storage.
    (void)request.include_ancestors;
    if (request.query.size() > max_scoped_memory_query || !valid_utf8(request.query)) {
        return unexpected(err("memory.invalid_query", "query must be <=4096 bytes of valid UTF-8"));
    }
    if (request.subject) {
        if (request.subject->empty() || request.subject->size() > max_scoped_memory_subject ||
            !valid_utf8(*request.subject)) {
            return unexpected(err("memory.invalid_query", "invalid subject filter"));
        }
    }
    if (request.predicate) {
        if (!valid_predicate(*request.predicate)) {
            return unexpected(err("memory.invalid_query", "invalid predicate filter"));
        }
    }
    if (request.object) {
        if (request.object->empty() || request.object->size() > max_scoped_memory_object ||
            !valid_utf8(*request.object)) {
            return unexpected(err("memory.invalid_query", "invalid object filter"));
        }
    }
    if (request.valid_at_ms && *request.valid_at_ms < 0) {
        return unexpected(err("memory.invalid_query", "valid_at_ms must be non-negative"));
    }
    if (request.as_of_ms && *request.as_of_ms < 0) {
        return unexpected(err("memory.invalid_query", "as_of_ms must be non-negative"));
    }
    if (request.reference_time_ms < 0) {
        return unexpected(err("memory.invalid_query", "reference_time_ms must be non-negative"));
    }
    if (request.recency_window_ms <= 0 ||
        request.recency_window_ms > max_scoped_memory_decay_half_life_ms) {
        return unexpected(err("memory.invalid_query", "recency_window_ms out of range"));
    }
    if (request.kind && !valid_kind(*request.kind)) {
        return unexpected(err("memory.invalid_kind", "unsupported memory kind filter"));
    }
    if (request.include_persona_sessions &&
        (request.include_ancestors || request.lineage != nullptr)) {
        return unexpected(err("memory.invalid_query",
                              "include_persona_sessions cannot combine with include_ancestors"));
    }
    if (request.limit == 0 || request.limit > max_scoped_memory_result_limit) {
        return unexpected(err("memory.invalid_limit", "limit must be 1..64"));
    }
    if (request.candidate_limit == 0 ||
        request.candidate_limit > max_scoped_memory_candidate_limit) {
        return unexpected(err("memory.invalid_candidate_limit",
                              "candidate_limit must be 1..1024"));
    }
    auto requester_ok = resolve_memory_requester(request.scope, request.requester,
                                                 request.share_grant);
    if (!requester_ok) return unexpected(requester_ok.error());
    switch (request.mode) {
    case MemoryRecallMode::lexical:
    case MemoryRecallMode::hybrid:
    case MemoryRecallMode::vector: break;
    default:
        return unexpected(err("memory.invalid_query", "unsupported recall mode"));
    }
    switch (request.vector_consistency) {
    case MemoryVectorConsistency::best_effort:
    case MemoryVectorConsistency::strict: break;
    default:
        return unexpected(err("memory.invalid_query", "unsupported vector consistency"));
    }
    if (request.rrf_k == 0 || request.rrf_k > 10000) {
        return unexpected(err("memory.invalid_query", "rrf_k must be 1..10000"));
    }
    if (request.vector_candidate_limit == 0 ||
        request.vector_candidate_limit > max_scoped_memory_candidate_limit) {
        return unexpected(err("memory.invalid_candidate_limit",
                              "vector_candidate_limit must be 1..1024"));
    }
    if (request.lexical_weight_q16 > 65536) {
        return unexpected(err("memory.invalid_query", "lexical_weight_q16 must be 0..65536"));
    }
    if (request.embedding_profile) {
        auto prof = validate_memory_embedding_profile(*request.embedding_profile);
        if (!prof) return unexpected(prof.error());
    }
    if (request.mode != MemoryRecallMode::lexical) {
        if (request.query.empty() && !request.query_embedding) {
            return unexpected(err("memory.invalid_query",
                                  "vector or hybrid recall requires non-empty query or query_embedding"));
        }
        if (request.query_embedding) {
            if (!request.embedding_profile) {
                return unexpected(err("memory.invalid_query",
                                      "query_embedding requires embedding_profile"));
            }
            auto vals = validate_embedding_values(*request.query_embedding,
                                                  request.embedding_profile->dimensions);
            if (!vals) return unexpected(vals.error());
        }
    }
    auto terms = memory_query_terms(request.query);
    if (!terms) return unexpected(terms.error());
    auto segments = memory_visibility_segments(request);
    if (!segments) return unexpected(segments.error());
    return {};
}

Result<void> validate_memory_list_request(const MemoryListRequest& request) {
    if (request.scope.tenant.is_nil() || request.scope.world.is_nil() ||
        request.scope.owner.is_nil() ||
        (request.scope.persona && request.scope.persona->is_nil()) ||
        (request.scope.session && request.scope.session->is_nil())) {
        return unexpected(err("memory.invalid_scope", "invalid memory list scope"));
    }
    if (request.kind) {
        if (!valid_kind(*request.kind)) {
            return unexpected(err("memory.invalid_kind", "unsupported memory kind"));
        }
    }
    if (request.effective_state) {
        switch (*request.effective_state) {
            case MemoryEffectiveState::active:
            case MemoryEffectiveState::deleted:
            case MemoryEffectiveState::merged: break;
            default:
                return unexpected(err("memory.invalid_query",
                                      "unsupported effective state filter"));
        }
    }
    if (request.retention_state) {
        switch (*request.retention_state) {
            case MemoryRetentionState::retained:
            case MemoryRetentionState::expired:
            case MemoryRetentionState::forgotten: break;
            default:
                return unexpected(err("memory.invalid_query",
                                      "unsupported retention state filter"));
        }
    }
    if (request.limit == 0 || request.limit > max_scoped_memory_list_limit) {
        return unexpected(err("memory.invalid_limit", "limit must be 1..64"));
    }
    if (request.after_memory && request.after_memory->is_nil()) {
        return unexpected(err("memory.invalid_memory", "after_memory must be non-nil"));
    }
    // Composite (persona, session, memory_id) keyset is required when either filter is open;
    // exact-scope callers may keep using after_memory alone.
    if (request.after_persona.has_value() != request.after_session.has_value() ||
        (request.after_persona && !request.after_memory) ||
        (!request.after_persona && request.after_memory &&
         !(request.scope.persona && request.scope.session))) {
        return unexpected(err("memory.invalid_query", "incomplete or ambiguous memory list cursor"));
    }
    if ((request.after_persona && request.after_persona->is_nil()) ||
        (request.after_session && request.after_session->is_nil())) {
        return unexpected(err("memory.invalid_query", "cursor persona/session must be non-nil"));
    }
    const PrincipalId effective_requester = request.requester.is_nil()
                                                ? request.scope.owner
                                                : request.requester;
    if (effective_requester.is_nil()) {
        return unexpected(err("memory.invalid_query", "requester must be non-nil"));
    }
    if ((request.share_grant && request.share_grant->is_nil()) ||
        (effective_requester != request.scope.owner && !request.share_grant)) {
        return unexpected(err("memory.invalid_query",
                              "cross-owner list requires explicit non-nil share grant"));
    }
    return {};
}

bool valid_memory_share_permissions(std::uint64_t permissions) noexcept {
    return permissions == memory_share_perm_read ||
           permissions == memory_share_perm_recall ||
           permissions == memory_share_all_permissions;
}

namespace {

MemoryScope share_identity_scope(cell::TenantId tenant, world::WorldId world,
                                 PrincipalId grantor) {
    return MemoryScope{tenant, world, grantor, grantor,
                       memory_share_control_session(tenant, world, grantor)};
}

Result<void> validate_share_issue_identity(const MemoryShareIssueRequest& request) {
    return validate_memory_mutation_identity(
        share_identity_scope(request.tenant, request.world, request.grantor),
        request.identity, memory_share_issue_action);
}

Result<void> validate_share_revoke_identity(const MemoryShareRevokeRequest& request) {
    return validate_memory_mutation_identity(
        share_identity_scope(request.tenant, request.world, request.grantor),
        request.identity, memory_share_revoke_action);
}

} // namespace

const char* memory_share_state_name(MemoryShareState state) noexcept {
    switch (state) {
    case MemoryShareState::active: return "active";
    case MemoryShareState::expired: return "expired";
    case MemoryShareState::revoked: return "revoked";
    case MemoryShareState::all: return "all";
    }
    return "active";
}

std::optional<MemoryShareState> memory_share_state_from_name(std::string_view name) noexcept {
    if (name == "active") return MemoryShareState::active;
    if (name == "expired") return MemoryShareState::expired;
    if (name == "revoked") return MemoryShareState::revoked;
    if (name == "all") return MemoryShareState::all;
    return std::nullopt;
}

SessionId memory_share_control_session(cell::TenantId tenant, world::WorldId world,
                                       PrincipalId grantor) {
    auto bytes = bytes_of("oly.memory.share-control-session.v1");
    const auto t = id_bytes(tenant);
    const auto w = id_bytes(world);
    const auto g = id_bytes(grantor);
    bytes.insert(bytes.end(), t.begin(), t.end());
    bytes.insert(bytes.end(), w.begin(), w.end());
    bytes.insert(bytes.end(), g.begin(), g.end());
    const auto digest = sha256(bytes);
    Ulid::Bytes out{};
    std::copy_n(digest.bytes.begin(), 16, out.begin());
    if (out == Ulid::Bytes{}) out.back() = std::byte{1};
    return SessionId::from_bytes(out);
}

MemoryShareId memory_share_derive_id(cell::TenantId tenant, world::WorldId world,
                                     PrincipalId grantor, CommandId command) {
    auto bytes = bytes_of("oly.memory.share-grant-id.v1");
    const auto t = id_bytes(tenant);
    const auto w = id_bytes(world);
    const auto g = id_bytes(grantor);
    const auto c = id_bytes(command);
    bytes.insert(bytes.end(), t.begin(), t.end());
    bytes.insert(bytes.end(), w.begin(), w.end());
    bytes.insert(bytes.end(), g.begin(), g.end());
    bytes.insert(bytes.end(), c.begin(), c.end());
    const auto digest = sha256(bytes);
    Ulid::Bytes out{};
    std::copy_n(digest.bytes.begin(), 16, out.begin());
    if (out == Ulid::Bytes{}) out.back() = std::byte{1};
    return MemoryShareId::from_bytes(out);
}

Result<PrincipalId> resolve_memory_requester(const MemoryScope& scope,
                                             PrincipalId requester,
                                             const std::optional<MemoryShareId>& share_grant) {
    if (scope.owner.is_nil()) {
        return unexpected(err("memory.invalid_scope", "scope owner must be non-nil"));
    }
    const PrincipalId effective = requester.is_nil() ? scope.owner : requester;
    if (effective.is_nil()) {
        return unexpected(err("memory.invalid_query", "requester must be non-nil"));
    }
    if (share_grant && share_grant->is_nil()) {
        return unexpected(err("memory.invalid_query", "share grant id must be non-nil"));
    }
    if (effective != scope.owner && !share_grant) {
        return unexpected(err("memory.invalid_query",
                              "cross-owner read requires explicit share grant"));
    }
    return effective;
}

bool memory_share_covers_scope(const MemoryShareGrant& grant, const MemoryScope& scope,
                               std::uint64_t required_permission,
                               std::int64_t now_ms) noexcept {
    if (grant.tenant != scope.tenant || grant.world != scope.world ||
        grant.grantor != scope.owner || grant.grantee.is_nil() ||
        grant.persona != scope.persona || grant.revoked_at_ms.has_value()) {
        return false;
    }
    if ((grant.permissions & required_permission) != required_permission) return false;
    if (grant.expires_at_ms && now_ms >= *grant.expires_at_ms) return false;
    if (grant.session && *grant.session != scope.session) return false;
    return true;
}

Result<cell::RequestDigest> digest_memory_share_issue(
    const MemoryShareIssueRequest& request) {
    cell::CanonicalRequest canonical{1, {}};
    add(canonical, "tenant", id_bytes(request.tenant));
    add(canonical, "world", id_bytes(request.world));
    add(canonical, "grantor", id_bytes(request.grantor));
    add(canonical, "grantee", id_bytes(request.grantee));
    add(canonical, "persona", id_bytes(request.persona));
    add_u64(canonical, "has_session", request.session ? 1u : 0u);
    if (request.session) add(canonical, "session", id_bytes(*request.session));
    add_u64(canonical, "permissions", request.permissions);
    add_u64(canonical, "has_expiry", request.expires_at_ms ? 1u : 0u);
    if (request.expires_at_ms) add_i64(canonical, "expires_at_ms", *request.expires_at_ms);
    add(canonical, "grant_id", id_bytes(request.grant_id));
    return cell::digest_request(request.identity.key, canonical);
}

Result<cell::RequestDigest> digest_memory_share_revoke(
    const MemoryShareRevokeRequest& request) {
    cell::CanonicalRequest canonical{1, {}};
    add(canonical, "tenant", id_bytes(request.tenant));
    add(canonical, "world", id_bytes(request.world));
    add(canonical, "grant_id", id_bytes(request.grant));
    add(canonical, "grantor", id_bytes(request.grantor));
    return cell::digest_request(request.identity.key, canonical);
}

Result<void> validate_memory_share_issue_request(
    const MemoryShareIssueRequest& request) {
    if (request.tenant.is_nil() || request.world.is_nil() || request.grantor.is_nil() ||
        request.grantee.is_nil() || request.persona.is_nil() || request.grant_id.is_nil() ||
        (request.session && request.session->is_nil()) ||
        request.grantor == request.grantee) {
        return unexpected(err("memory.invalid_share",
                              "share tenant/world/grantor/grantee/persona/grant must be valid and distinct"));
    }
    if (!valid_memory_share_permissions(request.permissions)) {
        return unexpected(err("memory.invalid_share", "share permissions must be read, recall or both"));
    }
    if (request.expires_at_ms && *request.expires_at_ms < 0) {
        return unexpected(err("memory.invalid_share", "expires_at_ms must be non-negative"));
    }
    auto identity = validate_share_issue_identity(request);
    if (!identity) return identity;
    auto digest = digest_memory_share_issue(request);
    if (!digest) return unexpected(digest.error());
    if (!(request.digest == *digest)) {
        return unexpected(err("memory.identity_conflict", "share issue digest mismatch"));
    }
    return {};
}

Result<void> validate_memory_share_revoke_request(
    const MemoryShareRevokeRequest& request) {
    if (request.tenant.is_nil() || request.world.is_nil() || request.grant.is_nil() ||
        request.grantor.is_nil()) {
        return unexpected(err("memory.invalid_share", "invalid share revoke identifiers"));
    }
    auto identity = validate_share_revoke_identity(request);
    if (!identity) return identity;
    auto digest = digest_memory_share_revoke(request);
    if (!digest) return unexpected(digest.error());
    if (!(request.digest == *digest)) {
        return unexpected(err("memory.identity_conflict", "share revoke digest mismatch"));
    }
    return {};
}

Result<void> validate_memory_share_get_request(const MemoryShareGetRequest& request) {
    if (request.tenant.is_nil() || request.world.is_nil() || request.grant.is_nil() ||
        request.requester.is_nil()) {
        return unexpected(err("memory.invalid_share", "invalid share get identifiers"));
    }
    return {};
}

Result<void> validate_memory_share_list_request(const MemoryShareListRequest& request) {
    if (request.tenant.is_nil() || request.world.is_nil() || request.requester.is_nil()) {
        return unexpected(err("memory.invalid_share", "invalid share list scope"));
    }
    if (request.direction != MemoryShareDirection::issued &&
        request.direction != MemoryShareDirection::received) {
        return unexpected(err("memory.invalid_share", "invalid share direction"));
    }
    switch (request.state) {
    case MemoryShareState::active:
    case MemoryShareState::expired:
    case MemoryShareState::revoked:
    case MemoryShareState::all: break;
    default:
        return unexpected(err("memory.invalid_share", "invalid share state filter"));
    }
    if (request.limit == 0 || request.limit > max_memory_share_list_limit) {
        return unexpected(err("memory.invalid_limit", "share list limit must be 1..256"));
    }
    if ((request.after_grant && request.after_grant->is_nil()) ||
        (request.counterparty && request.counterparty->is_nil())) {
        return unexpected(err("memory.invalid_share", "share cursor or counterparty is nil"));
    }
    return {};
}

Result<MemoryOverlayState> fold_memory_overlay(const MemoryOverlayState& current,
                                                const MemoryReviewRequest& request) {
    if (current.revision >=
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return unexpected(err("memory.review_revision_exhausted", "overlay revision overflow"));
    }
    MemoryOverlayState next = current;
    next.revision = current.revision + 1;
    next.base_candidate_revision = request.expected_candidate_revision;
    next.last_op = request.op;
    switch (request.op) {
        case MemoryOverlayOp::Accept:
            next.deleted = false;
            next.merge_target.reset();
            break;
        case MemoryOverlayOp::Edit:
            next.edited_content = request.content;
            next.deleted = false;
            next.merge_target.reset();
            break;
        case MemoryOverlayOp::Merge:
            next.merge_target = request.merge_target;
            break;
        case MemoryOverlayOp::Delete:
            next.deleted = true;
            break;
        case MemoryOverlayOp::Restore:
            next.deleted = false;
            next.merge_target.reset();
            break;
        case MemoryOverlayOp::PinImportance:
            next.importance = request.importance;
            break;
        default:
            return unexpected(err("memory.review_invalid", "unsupported review operation"));
    }
    return next;
}

ContentId memory_content_digest(std::string_view content) {
    auto bytes = bytes_of("oly.memory.content.v1");
    const auto length = u64_bytes(content.size());
    bytes.insert(bytes.end(), length.begin(), length.end());
    const auto body = bytes_of(content);
    bytes.insert(bytes.end(), body.begin(), body.end());
    return sha256(bytes);
}

Result<std::vector<MemoryTermFrequency>> memory_document_terms(std::string_view text) {
    if (text.size() > max_scoped_memory_content) {
        return unexpected(err("memory.invalid_text", "text exceeds 65536 bytes"));
    }
    auto tokens = tokenize_utf8_tokens(text);
    if (!tokens) return unexpected(tokens.error());
    std::map<std::string, std::int32_t> counts;
    for (const std::string& token : *tokens) {
        const auto it = counts.find(token);
        if (it != counts.end()) {
            if (it->second < 65535) ++it->second;
        } else if (counts.size() < 128) {
            counts.emplace(token, 1);
        }
    }
    std::vector<MemoryTermFrequency> out;
    out.reserve(counts.size());
    for (const auto& entry : counts) {
        out.push_back(MemoryTermFrequency{entry.first, entry.second});
    }
    return out;
}

Result<std::vector<std::string>> memory_query_terms(std::string_view text) {
    if (text.size() > max_scoped_memory_query) {
        return unexpected(err("memory.invalid_query", "query exceeds 4096 bytes"));
    }
    auto tokens = tokenize_utf8_tokens(text);
    if (!tokens) return unexpected(tokens.error());
    std::set<std::string> unique(tokens->begin(), tokens->end());
    std::vector<std::string> terms;
    terms.reserve(std::min<std::size_t>(unique.size(), 64));
    for (const std::string& term : unique) {
        if (terms.size() == 64) break;
        terms.push_back(term);
    }
    return terms;
}

Result<std::vector<lineage::Segment>> memory_visibility_segments(
    const MemoryRecallRequest& request, std::span<const SessionId> enumerated_sessions) {
    auto scope = validate_memory_scope(request.scope);
    if (!scope) return unexpected(scope.error());
    if (request.include_persona_sessions) {
        if (request.include_ancestors || request.lineage != nullptr) {
            return unexpected(err("memory.invalid_query",
                                  "persona session visibility cannot use lineage"));
        }
        std::vector<lineage::Segment> out;
        out.reserve(enumerated_sessions.size());
        std::optional<SessionId> previous;
        for (const auto session : enumerated_sessions) {
            if (session.is_nil() || (previous && !(previous.value() < session))) {
                return unexpected(err("memory.invalid_query",
                                      "enumerated sessions must be non-nil, sorted and unique"));
            }
            previous = session;
            out.push_back(lineage::Segment{
                session, std::uint64_t{1},
                static_cast<std::uint64_t>(
                    std::numeric_limits<std::int64_t>::max())});
        }
        return out;
    }
    if (request.lineage == nullptr) {
        // The PostgreSQL projection stores source positions in bigint. Use the largest
        // representable signed value so a default exact-session visibility segment is
        // valid SQL as well as pure in-memory filtering.
        return std::vector<lineage::Segment>{
            lineage::Segment{request.scope.session, std::uint64_t{1},
                             static_cast<std::uint64_t>(
                                 std::numeric_limits<std::int64_t>::max())}};
    }
    if (!request.lineage->node(request.scope.session).has_value()) {
        return unexpected(err("memory.lineage_unknown", "viewer session is not registered"));
    }
    return request.lineage->replay_chain(request.scope.session);
}

Result<std::vector<MemoryHit>> fuse_memory_vector_lanes(
    const std::vector<MemoryRecordView>& lexical_cands,
    const std::vector<std::pair<MemoryRecordView, std::vector<double>>>& vector_cands,
    const std::vector<double>& query_vec, const MemoryRecallRequest& request) {
    auto terms = memory_query_terms(request.query);
    if (!terms) return unexpected(terms.error());
    struct Entry {
        MemoryRecordView view;
        bool in_lex{false};
        MemoryScoreBreakdown base_score{};
        bool base_scored{false};
        bool has_vec{false};
        std::uint32_t vec_unit_q16{};
        std::int32_t lex_rank{0};
        std::int32_t vec_rank{0};
    };
    std::map<std::pair<SessionId, MemoryId>, Entry> entries;
    for (const auto& view : lexical_cands) {
        const auto key = std::make_pair(view.scope.session, view.memory);
        auto [it, inserted] = entries.emplace(key, Entry{});
        if (inserted) it->second.view = view;
        it->second.in_lex = true;
        if (!it->second.base_scored) {
            auto sc = score_memory_record(it->second.view, request, *terms);
            if (!sc) return unexpected(sc.error());
            it->second.base_score = *sc;
            it->second.base_scored = true;
        }
    }
    std::vector<std::pair<SessionId, MemoryId>> lex_keys;
    for (const auto& [k, e] : entries) {
        if (e.in_lex) lex_keys.push_back(k);
    }
    std::sort(lex_keys.begin(), lex_keys.end(), [&](const auto& a, const auto& b) {
        const auto& ea = entries[a];
        const auto& eb = entries[b];
        if (ea.base_score.base_total_q16 != eb.base_score.base_total_q16) {
            return ea.base_score.base_total_q16 > eb.base_score.base_total_q16;
        }
        if (a.second != b.second) return a.second < b.second;
        return a.first < b.first;
    });
    for (std::size_t i = 0; i < lex_keys.size(); ++i) {
        entries[lex_keys[i]].lex_rank = static_cast<std::int32_t>(i + 1);
    }

    for (const auto& item : vector_cands) {
        const auto& view = item.first;
        auto cos_q16 = memory_cosine_unit_q16(query_vec, item.second);
        if (!cos_q16) return unexpected(cos_q16.error());
        const auto key = std::make_pair(view.scope.session, view.memory);
        auto [it, inserted] = entries.emplace(key, Entry{});
        if (inserted) it->second.view = view;
        it->second.has_vec = true;
        it->second.vec_unit_q16 = *cos_q16;
    }
    std::vector<std::pair<SessionId, MemoryId>> vec_keys;
    for (const auto& [k, e] : entries) {
        if (e.has_vec) vec_keys.push_back(k);
    }
    std::sort(vec_keys.begin(), vec_keys.end(), [&](const auto& a, const auto& b) {
        const auto& ea = entries[a];
        const auto& eb = entries[b];
        if (ea.vec_unit_q16 != eb.vec_unit_q16) return ea.vec_unit_q16 > eb.vec_unit_q16;
        if (a.second != b.second) return a.second < b.second;
        return a.first < b.first;
    });
    for (std::size_t i = 0; i < vec_keys.size(); ++i) {
        entries[vec_keys[i]].vec_rank = static_cast<std::int32_t>(i + 1);
    }

    const std::uint32_t lex_w = request.mode == MemoryRecallMode::vector
                                    ? 0u : request.lexical_weight_q16;
    const std::uint32_t vec_w = request.mode == MemoryRecallMode::vector
                                    ? 65536u : (65536u - request.lexical_weight_q16);
    std::vector<MemoryHit> hits;
    hits.reserve(entries.size());
    for (auto& [key, e] : entries) {
        if (!e.base_scored) {
            auto sc = score_memory_record(e.view, request, *terms);
            if (!sc) return unexpected(sc.error());
            e.base_score = *sc;
            e.base_scored = true;
        }
        MemoryScoreBreakdown score = e.base_score;
        score.lexical_rank = e.lex_rank;
        score.vector_rank = e.vec_rank;
        score.vector_q16 = e.has_vec ? e.vec_unit_q16 : 0u;
        score.rrf_q16 = memory_rrf_score_q16(e.lex_rank, e.vec_rank, lex_w, vec_w,
                                             request.rrf_k);
        score.total_q16 = memory_rerank_total_q16(request.mode, score.rrf_q16,
                                                  score.vector_q16,
                                                  score.base_total_q16);
        MemoryHit hit;
        hit.scope = e.view.scope;
        hit.memory = e.view.memory;
        hit.candidate_revision = e.view.candidate_revision;
        hit.overlay_revision = e.view.overlay.revision;
        hit.overlay_base_revision = e.view.overlay.base_candidate_revision;
        hit.content = e.view.effective_content;
        hit.effective_importance = e.view.effective_importance;
        hit.state = e.view.effective_state;
        hit.reviewed = e.view.reviewed;
        hit.kind = e.view.revision.kind;
        hit.score = std::move(score);
        hits.push_back(std::move(hit));
    }
    std::sort(hits.begin(), hits.end(), memory_hit_rank_before);
    return hits;
}

Result<MemoryScoreBreakdown> score_memory_record(const MemoryRecordView& record,
                                                  const MemoryRecallRequest& request,
                                                  const std::vector<std::string>& query_terms) {
    if (request.reference_time_ms < 0 || request.recency_window_ms <= 0 ||
        record.revision.observed_at_ms < 0) {
        return unexpected(err("memory.invalid_query", "invalid scoring time"));
    }
    auto doc_terms = memory_document_terms(record.effective_content);
    if (!doc_terms) return unexpected(doc_terms.error());
    std::set<std::string> doc_term_set;
    for (const auto& entry : *doc_terms) doc_term_set.insert(entry.term);

    std::set<std::string> query_set(query_terms.begin(), query_terms.end());
    std::vector<std::string> matched;
    for (const auto& term : query_set) {
        if (doc_term_set.contains(term)) matched.push_back(term);
    }
    const std::uint64_t lexical =
        query_set.empty()
            ? 0ull
            : ([&]() {
                  const std::uint64_t numerator =
                      static_cast<std::uint64_t>(matched.size()) * 65536ull;
                  const std::uint64_t denominator =
                      static_cast<std::uint64_t>(query_set.size());
                  return (numerator + denominator / 2) / denominator;
              })();

    const std::uint64_t reference = static_cast<std::uint64_t>(request.reference_time_ms);
    const std::uint64_t observed = static_cast<std::uint64_t>(record.revision.observed_at_ms);
    const std::uint64_t age = reference > observed ? reference - observed : 0ull;

    std::uint32_t importance = 0;
    std::uint32_t decay = 65536;
    if (record.overlay.importance.has_value()) {
        importance = q16_from_unit(*record.overlay.importance);
        decay = 65536;
    } else {
        const std::uint32_t base = q16_from_unit(record.revision.importance);
        if (record.revision.decay_half_life_ms > 0 && age > 0) {
            decay = ratio_q16(static_cast<std::uint64_t>(record.revision.decay_half_life_ms),
                              age);
            importance = mul_q16(base, decay);
        } else {
            importance = base;
        }
    }
    const std::uint32_t recency =
        ratio_q16(static_cast<std::uint64_t>(request.recency_window_ms), age);
    const std::uint32_t confidence = q16_from_unit(record.revision.confidence);
    const bool structure_filter =
        request.subject.has_value() || request.predicate.has_value() ||
        request.object.has_value();
    const std::uint32_t structure =
        structure_filter ? 65536u : (record.revision.structure ? 32768u : 0u);
    const std::uint64_t weighted =
        lexical * memory_weight_lexical_q16 +
        static_cast<std::uint64_t>(importance) * memory_weight_importance_q16 +
        static_cast<std::uint64_t>(recency) * memory_weight_recency_q16 +
        static_cast<std::uint64_t>(confidence) * memory_weight_confidence_q16 +
        static_cast<std::uint64_t>(structure) * memory_weight_structure_q16;
    std::uint64_t total = (weighted + 32768ull) / 65536ull;
    if (total > 65536ull) total = 65536ull;

    MemoryScoreBreakdown score;
    score.lexical_q16 = static_cast<std::uint32_t>(lexical);
    score.importance_q16 = importance;
    score.decay_factor_q16 = decay;
    score.recency_q16 = recency;
    score.confidence_q16 = confidence;
    score.structure_q16 = structure;
    score.total_q16 = static_cast<std::uint32_t>(total);
    score.base_total_q16 = score.total_q16;
    score.matched_terms = std::move(matched);
    return score;
}

const char* memory_recall_mode_name(MemoryRecallMode mode) noexcept {
    switch (mode) {
    case MemoryRecallMode::lexical: return "lexical";
    case MemoryRecallMode::hybrid: return "hybrid";
    case MemoryRecallMode::vector: return "vector";
    }
    return "lexical";
}

std::optional<MemoryRecallMode> memory_recall_mode_from_name(std::string_view name) noexcept {
    if (name == "lexical") return MemoryRecallMode::lexical;
    if (name == "hybrid") return MemoryRecallMode::hybrid;
    if (name == "vector") return MemoryRecallMode::vector;
    return std::nullopt;
}

const char* memory_vector_consistency_name(MemoryVectorConsistency value) noexcept {
    return value == MemoryVectorConsistency::strict ? "strict" : "best_effort";
}

std::optional<MemoryVectorConsistency> memory_vector_consistency_from_name(
    std::string_view name) noexcept {
    if (name == "best_effort") return MemoryVectorConsistency::best_effort;
    if (name == "strict") return MemoryVectorConsistency::strict;
    return std::nullopt;
}

Result<void> validate_memory_embedding_profile(const MemoryEmbeddingProfile& profile) {
    if (profile.model_id.empty() || profile.model_id.size() > 128 ||
        profile.model_version.empty() || profile.model_version.size() > 64) {
        return unexpected(err("memory.invalid_query", "invalid embedding profile model identity"));
    }
    for (const char raw : profile.model_id) {
        const auto c = static_cast<unsigned char>(raw);
        if (c < 0x21u || c > 0x7eu) {
            return unexpected(err("memory.invalid_query", "model_id must be visible ASCII"));
        }
    }
    for (const char raw : profile.model_version) {
        const auto c = static_cast<unsigned char>(raw);
        if (c < 0x21u || c > 0x7eu) {
            return unexpected(err("memory.invalid_query",
                                  "model_version must be visible ASCII"));
        }
    }
    if (profile.dimensions < min_memory_embedding_dimensions ||
        profile.dimensions > max_memory_embedding_dimensions) {
        return unexpected(err("memory.invalid_query", "embedding dimensions must be 8..4096"));
    }
    return {};
}

Result<void> validate_embedding_values(const std::vector<double>& values,
                                       std::uint32_t dimensions) {
    if (dimensions < min_memory_embedding_dimensions ||
        dimensions > max_memory_embedding_dimensions || values.size() != dimensions) {
        return unexpected(err("memory.embedding_invalid_response",
                              "embedding vector dimension mismatch"));
    }
    double norm_sq = 0.0;
    for (const double v : values) {
        if (!std::isfinite(v) || std::abs(v) > 1.0e6) {
            return unexpected(err("memory.embedding_invalid_response",
                                  "embedding vector contains non-finite or huge component"));
        }
        norm_sq += v * v;
    }
    if (!(norm_sq > 1.0e-20)) {
        return unexpected(err("memory.embedding_invalid_response",
                              "embedding vector must be non-zero"));
    }
    return {};
}

Result<std::uint32_t> memory_cosine_unit_q16(const std::vector<double>& a,
                                             const std::vector<double>& b) {
    if (a.size() != b.size() || a.empty()) {
        return unexpected(err("memory.invalid_query", "cosine vector length mismatch"));
    }
    double dot = 0.0;
    double na = 0.0;
    double nb = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!std::isfinite(a[i]) || !std::isfinite(b[i])) {
            return unexpected(err("memory.invalid_query", "cosine input must be finite"));
        }
        dot += a[i] * b[i];
        na += a[i] * a[i];
        nb += b[i] * b[i];
    }
    if (!(na > 0.0) || !(nb > 0.0)) {
        return unexpected(err("memory.invalid_query", "cosine input must be non-zero"));
    }
    double cos = dot / std::sqrt(na * nb);
    if (cos > 1.0) cos = 1.0;
    if (cos < -1.0) cos = -1.0;
    const auto scaled = static_cast<std::int64_t>(std::llround((cos + 1.0) * 32768.0));
    const std::int64_t clamped = std::max<std::int64_t>(0, std::min<std::int64_t>(65536, scaled));
    return static_cast<std::uint32_t>(clamped);
}

std::uint32_t memory_rrf_score_q16(std::int32_t lexical_rank, std::int32_t vector_rank,
                                   std::uint32_t lexical_weight_q16,
                                   std::uint32_t vector_weight_q16, std::uint32_t rrf_k) {
    if (rrf_k == 0 || lexical_weight_q16 + vector_weight_q16 == 0) return 0;
    // unit(rank) = 2^32 / (k + rank) — integer lane score with abundant precision.
    const std::uint64_t unit_one = (1ull << 32) / (static_cast<std::uint64_t>(rrf_k) + 1);
    const std::uint64_t unit_lex =
        lexical_rank > 0 ? (1ull << 32) / (static_cast<std::uint64_t>(rrf_k) +
                                           static_cast<std::uint64_t>(lexical_rank))
                         : 0ull;
    const std::uint64_t unit_vec =
        vector_rank > 0 ? (1ull << 32) / (static_cast<std::uint64_t>(rrf_k) +
                                          static_cast<std::uint64_t>(vector_rank))
                        : 0ull;
    // Normalize against a full-weight rank-1 item so two present lanes at rank 1 -> 65536.
    const std::uint64_t num = static_cast<std::uint64_t>(lexical_weight_q16) * unit_lex +
                              static_cast<std::uint64_t>(vector_weight_q16) * unit_vec;
    const std::uint64_t denom = static_cast<std::uint64_t>(lexical_weight_q16 + vector_weight_q16) *
                                unit_one;
    if (denom == 0) return 0;
    return static_cast<std::uint32_t>((num * 65536ull + denom / 2) / denom);
}

std::uint32_t memory_rerank_total_q16(MemoryRecallMode mode, std::uint32_t rrf_q16,
                                      std::uint32_t vector_q16, std::uint32_t base_total_q16) {
    if (mode == MemoryRecallMode::vector) return vector_q16;
    if (mode == MemoryRecallMode::lexical) return base_total_q16;
    const std::uint64_t weighted =
        static_cast<std::uint64_t>(rrf_q16) * memory_rerank_w_rrf_q16 +
        static_cast<std::uint64_t>(vector_q16) * memory_rerank_w_vector_q16 +
        static_cast<std::uint64_t>(base_total_q16) * memory_rerank_w_base_q16;
    return static_cast<std::uint32_t>((weighted + 32768ull) / 65536ull);
}

bool memory_hit_rank_before(const MemoryHit& a, const MemoryHit& b) noexcept {
    if (a.score.total_q16 != b.score.total_q16) return a.score.total_q16 > b.score.total_q16;
    if (a.score.base_total_q16 != b.score.base_total_q16) {
        return a.score.base_total_q16 > b.score.base_total_q16;
    }
    if (a.memory != b.memory) return a.memory < b.memory;
    if (a.scope.session != b.scope.session) return a.scope.session < b.scope.session;
    return a.candidate_revision < b.candidate_revision;
}

} // namespace oly::memory
