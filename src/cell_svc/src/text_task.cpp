#include "oly/cell_svc/text_task.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace oly::cell_svc {
namespace {

using namespace oly::cell;

constexpr std::array<std::byte, 4> envelope_magic{
    std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'T'}};
constexpr std::array<std::byte, 4> result_magic{
    std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'U'}};

constexpr const char* err_too_large = "cell_svc.text_task_too_large";
constexpr const char* err_truncated = "cell_svc.text_task_truncated";
constexpr const char* err_version = "cell_svc.text_task_version";
constexpr const char* err_field = "cell_svc.text_task_field";
constexpr const char* err_utf8 = "cell_svc.text_task_utf8";
constexpr const char* err_trailing = "cell_svc.text_task_trailing";
constexpr const char* err_identity = "cell_svc.text_task_identity";
constexpr const char* err_digest = "cell_svc.text_task_digest";
constexpr const char* err_permissions = "cell_svc.text_task_permissions";
constexpr const char* err_guard = "cell_svc.text_task_guard";
constexpr const char* err_retention = "cell_svc.text_task_retention";
constexpr const char* err_allocation = "cell_svc.text_task_allocation";

// Printable ASCII 0x21..0x7e, 1..128 bytes. Provider/model/config identifiers are
// server fixed tokens, never free-form display text.
bool valid_name(std::string_view value) {
    if (value.empty() || value.size() > max_text_task_name_bytes) return false;
    return std::all_of(value.begin(), value.end(), [](const char raw) {
        const auto c = static_cast<unsigned char>(raw);
        return c >= 0x21 && c <= 0x7e;
    });
}

// Strict UTF-8: no overlong forms, no surrogates, no code points above U+10FFFF
// and no truncated sequences. Prompt output is stored as raw UTF-8 bytes.
bool valid_utf8(std::string_view value) {
    std::size_t i = 0;
    while (i < value.size()) {
        const auto c = static_cast<unsigned char>(value[i]);
        if (c <= 0x7f) {
            ++i;
            continue;
        }
        std::size_t continuation = 0;
        unsigned char lower = 0x80;
        unsigned char upper = 0xbf;
        if (c >= 0xc2 && c <= 0xdf) {
            continuation = 1;
        } else if (c == 0xe0) {
            continuation = 2;
            lower = 0xa0;
        } else if (c >= 0xe1 && c <= 0xec) {
            continuation = 2;
        } else if (c == 0xed) {
            continuation = 2;
            upper = 0x9f;
        } else if (c >= 0xee && c <= 0xef) {
            continuation = 2;
        } else if (c == 0xf0) {
            continuation = 3;
            lower = 0x90;
        } else if (c >= 0xf1 && c <= 0xf3) {
            continuation = 3;
        } else if (c == 0xf4) {
            continuation = 3;
            upper = 0x8f;
        } else {
            return false;
        }
        if (i + continuation >= value.size()) return false;
        for (std::size_t k = 1; k <= continuation; ++k) {
            const auto cc = static_cast<unsigned char>(value[i + k]);
            const unsigned char lo = k == 1 ? lower : 0x80;
            const unsigned char hi = k == 1 ? upper : 0xbf;
            if (cc < lo || cc > hi) return false;
        }
        i += continuation + 1;
    }
    return true;
}

Result<void> validate_identity(const CommandIdentity& identity) {
    const auto& key = identity.key;
    if (identity.format != command_identity_version ||
        key.resource.tenant.is_nil() || key.resource.stream.is_nil() ||
        key.principal.is_nil() || key.command.is_nil() ||
        !valid_name(key.action) ||
        identity.issuer_generation.value <= 0 || identity.issued_at.value < 0 ||
        identity.admission_until <= identity.issued_at) {
        return unexpected(err(err_identity));
    }
    return {};
}

Result<void> validate_digest(const RequestDigest& digest) {
    if (digest.version != request_digest_version || digest.hash.is_nil()) {
        return unexpected(err(err_digest));
    }
    return {};
}

Result<void> validate_permissions(const std::uint64_t permissions) {
    if (permissions == 0 || (permissions & (1ull << 63)) != 0) {
        return unexpected(err(err_permissions));
    }
    return {};
}

Result<void> validate_envelope(const TextTaskEnvelope& value) {
    if (auto valid = validate_identity(value.origin); !valid) return valid;
    if (auto valid = validate_digest(value.digest); !valid) return valid;
    if (value.prompt.empty()) return unexpected(err(err_field));
    if (value.prompt.size() > max_text_task_prompt_bytes)
        return unexpected(err(err_too_large));
    if (!valid_utf8(value.prompt)) return unexpected(err(err_utf8));
    if (value.max_output_bytes == 0 || value.max_output_bytes > max_text_task_output_bytes) {
        return unexpected(err(err_field));
    }
    if (!valid_name(value.provider) || !valid_name(value.model) ||
        !valid_name(value.config_version)) {
        return unexpected(err(err_field));
    }
    if (auto valid = validate_permissions(value.required_permissions); !valid) return valid;
    const auto& guard = value.admission_guard;
    if (guard.partition != partition_for(value.origin.key.resource) ||
        guard.epoch.value <= 0 ||
        guard.expected.head.value < 0 || guard.expected.state.value < 0 ||
        guard.expected.policy.value < 0 || guard.expected.acl.value < 0 ||
        guard.required_permissions != value.required_permissions ||
        (guard.required_permissions & (1ull << 63)) != 0) {
        return unexpected(err(err_guard));
    }
    if (value.receipt_retention_ms <= 0 ||
        value.receipt_retention_ms > max_text_task_receipt_retention_ms) {
        return unexpected(err(err_retention));
    }
    return {};
}

Result<void> validate_result(const TextTaskResult& value) {
    if (value.output.size() > max_text_task_output_bytes ||
        !valid_utf8(value.output)) {
        return unexpected(err(value.output.size() > max_text_task_output_bytes ? err_too_large
                                                                               : err_utf8));
    }
    if (!valid_name(value.provider) || !valid_name(value.model)) {
        return unexpected(err(err_field));
    }
    return {};
}

struct Writer {
    std::vector<std::byte>* output{}; // nullptr performs an allocation-free measure pass.
    std::size_t limit{};
    std::size_t size{};
    const char* error{};

    void raw(std::span<const std::byte> bytes) {
        if (error) return;
        if (limit < size || bytes.size() > limit - size) {
            error = err_too_large;
            return;
        }
        size += bytes.size();
        if (output) output->insert(output->end(), bytes.begin(), bytes.end());
    }
    template <class U> void integer(U value) {
        static_assert(std::is_unsigned_v<U>);
        std::uint64_t wide = static_cast<std::uint64_t>(value);
        std::array<std::byte, sizeof(U)> bytes{};
        for (std::size_t i = bytes.size(); i != 0; --i) {
            bytes[i - 1] = static_cast<std::byte>(wide & 0xffu);
            wide >>= 8;
        }
        raw(bytes);
    }
    void u8(std::uint8_t value) { integer(value); }
    void u32(std::uint32_t value) { integer(value); }
    void u64(std::uint64_t value) { integer(value); }
    void i64(std::int64_t value) { integer(std::bit_cast<std::uint64_t>(value)); }
    void text(std::string_view value) {
        if (error) return;
        if (value.size() > std::numeric_limits<std::uint32_t>::max()) {
            error = err_too_large;
            return;
        }
        u32(static_cast<std::uint32_t>(value.size()));
        if (error) return;
        raw(std::as_bytes(std::span<const char>(value.data(), value.size())));
    }
    template <class Id> void id(const Id& value) { raw(value.bytes()); }
};

struct Reader {
    std::span<const std::byte> remaining;
    const char* error{};

    bool need(std::size_t n) {
        if (error) return false;
        if (n <= remaining.size()) return true;
        error = err_truncated;
        return false;
    }
    bool empty() const { return remaining.empty(); }
    template <class U> U integer() {
        static_assert(std::is_unsigned_v<U>);
        if (!need(sizeof(U))) return U{};
        U value{};
        for (const auto byte : remaining.first(sizeof(U))) {
            value = static_cast<U>((value << 8) | std::to_integer<unsigned>(byte));
        }
        remaining = remaining.subspan(sizeof(U));
        return value;
    }
    std::uint8_t u8() { return integer<std::uint8_t>(); }
    std::uint32_t u32() { return integer<std::uint32_t>(); }
    std::uint64_t u64() { return integer<std::uint64_t>(); }
    std::int64_t i64() { return std::bit_cast<std::int64_t>(integer<std::uint64_t>()); }
    template <std::size_t N> std::array<std::byte, N> fixed() {
        std::array<std::byte, N> bytes{};
        if (!need(N)) return bytes;
        std::copy_n(remaining.begin(), N, bytes.begin());
        remaining = remaining.subspan(N);
        return bytes;
    }
    // Bounds are checked before any allocation; an untrusted length never resizes storage.
    std::string text(std::size_t minimum, std::size_t maximum, bool require_utf8) {
        const auto size = u32();
        if (error) return {};
        if (size < minimum || size > maximum) {
            error = size > maximum ? err_too_large : err_field;
            return {};
        }
        if (!need(size)) return {};
        const auto bytes = remaining.first(size);
        std::string value;
        try {
            value.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        } catch (const std::bad_alloc&) {
            error = err_allocation;
            return {};
        }
        remaining = remaining.subspan(size);
        if (require_utf8 && !valid_utf8(value)) {
            error = err_utf8;
            return {};
        }
        return value;
    }
    template <class Id> Id id() {
        const auto bytes = fixed<16>();
        if (error) return {};
        return Id::from_bytes(bytes);
    }
};

void write_identity(Writer& writer, const CommandIdentity& identity) {
    writer.u32(identity.format);
    if (writer.error) return;
    writer.id(identity.key.resource.tenant);
    writer.id(identity.key.resource.stream);
    writer.id(identity.key.principal);
    writer.text(identity.key.action);
    writer.id(identity.key.command);
    writer.i64(identity.issuer_generation.value);
    writer.i64(identity.issued_at.value);
    writer.i64(identity.admission_until.value);
    writer.raw(identity.authentication.bytes);
}

CommandIdentity read_identity(Reader& reader) {
    CommandIdentity identity;
    identity.format = reader.u32();
    if (reader.error) return identity;
    identity.key.resource.tenant = reader.id<TenantId>();
    identity.key.resource.stream = reader.id<StreamId>();
    identity.key.principal = reader.id<PrincipalId>();
    identity.key.action = reader.text(1, max_text_task_name_bytes, false);
    identity.key.command = reader.id<CommandId>();
    identity.issuer_generation.value = reader.i64();
    identity.issued_at.value = reader.i64();
    identity.admission_until.value = reader.i64();
    const auto authentication = reader.fixed<32>();
    if (!reader.error) identity.authentication = ContentId::from_bytes(authentication);
    return identity;
}

void write_digest(Writer& writer, const RequestDigest& digest) {
    writer.u32(digest.version);
    if (writer.error) return;
    writer.raw(digest.hash.bytes);
}

RequestDigest read_digest(Reader& reader) {
    RequestDigest digest;
    digest.version = reader.u32();
    const auto hash = reader.fixed<32>();
    if (!reader.error) digest.hash = ContentId::from_bytes(hash);
    return digest;
}

void write_guard(Writer& writer, const CommitGuard& guard) {
    writer.u32(guard.partition.value);
    writer.i64(guard.epoch.value);
    writer.i64(guard.expected.head.value);
    writer.i64(guard.expected.state.value);
    writer.i64(guard.expected.policy.value);
    writer.i64(guard.expected.acl.value);
    writer.u64(guard.required_permissions);
}

CommitGuard read_guard(Reader& reader) {
    CommitGuard guard;
    guard.partition.value = reader.u32();
    guard.epoch.value = reader.i64();
    guard.expected.head.value = reader.i64();
    guard.expected.state.value = reader.i64();
    guard.expected.policy.value = reader.i64();
    guard.expected.acl.value = reader.i64();
    guard.required_permissions = reader.u64();
    return guard;
}

void write_envelope(Writer& writer, const TextTaskEnvelope& value) {
    writer.raw(envelope_magic);
    writer.u32(text_task_codec_version);
    writer.u32(text_task_envelope_schema_version);
    if (writer.error) return;
    write_identity(writer, value.origin);
    if (writer.error) return;
    write_digest(writer, value.digest);
    if (writer.error) return;
    writer.text(value.prompt);
    writer.u32(value.max_output_bytes);
    writer.text(value.provider);
    writer.text(value.model);
    writer.text(value.config_version);
    writer.u64(value.required_permissions);
    if (writer.error) return;
    write_guard(writer, value.admission_guard);
    writer.i64(value.receipt_retention_ms);
}

TextTaskEnvelope read_envelope(Reader& reader) {
    TextTaskEnvelope value;
    value.origin = read_identity(reader);
    if (reader.error) return value;
    value.digest = read_digest(reader);
    if (reader.error) return value;
    value.prompt = reader.text(1, max_text_task_prompt_bytes, true);
    value.max_output_bytes = reader.u32();
    value.provider = reader.text(1, max_text_task_name_bytes, false);
    value.model = reader.text(1, max_text_task_name_bytes, false);
    value.config_version = reader.text(1, max_text_task_name_bytes, false);
    value.required_permissions = reader.u64();
    if (reader.error) return value;
    value.admission_guard = read_guard(reader);
    value.receipt_retention_ms = reader.i64();
    return value;
}

void write_result(Writer& writer, const TextTaskResult& value) {
    writer.raw(result_magic);
    writer.u32(text_task_codec_version);
    writer.u32(text_task_result_schema_version);
    if (writer.error) return;
    writer.text(value.output);
    writer.text(value.provider);
    writer.text(value.model);
    // Absence is an explicit tag, never an implicit zero.
    writer.u8(static_cast<std::uint8_t>(value.input_tokens.has_value()));
    if (value.input_tokens) writer.u64(*value.input_tokens);
    writer.u8(static_cast<std::uint8_t>(value.output_tokens.has_value()));
    if (value.output_tokens) writer.u64(*value.output_tokens);
}

TextTaskResult read_result(Reader& reader) {
    TextTaskResult value;
    value.output = reader.text(0, max_text_task_output_bytes, true);
    value.provider = reader.text(1, max_text_task_name_bytes, false);
    value.model = reader.text(1, max_text_task_name_bytes, false);
    const auto input_tag = reader.u8();
    if (!reader.error && input_tag > 1) reader.error = err_field;
    if (!reader.error && input_tag == 1) value.input_tokens = reader.u64();
    if (reader.error) return value;
    const auto output_tag = reader.u8();
    if (!reader.error && output_tag > 1) reader.error = err_field;
    if (!reader.error && output_tag == 1) value.output_tokens = reader.u64();
    return value;
}

} // namespace

Result<std::vector<std::byte>> encode_text_task_envelope(const TextTaskEnvelope& value) {
    if (auto valid = validate_envelope(value); !valid) return unexpected(valid.error());
    try {
        Writer measure{nullptr, max_text_task_envelope_bytes};
        write_envelope(measure, value);
        if (measure.error) return unexpected(err(measure.error));
        std::vector<std::byte> bytes;
        bytes.reserve(measure.size);
        Writer writer{&bytes, max_text_task_envelope_bytes};
        write_envelope(writer, value);
        if (writer.error) return unexpected(err(writer.error));
        return bytes;
    } catch (const std::bad_alloc&) {
        return unexpected(err(err_allocation));
    } catch (const std::length_error&) {
        return unexpected(err(err_too_large));
    }
}

Result<TextTaskEnvelope> decode_text_task_envelope(std::span<const std::byte> payload) {
    if (payload.size() > max_text_task_envelope_bytes)
        return unexpected(err(err_too_large));
    try {
        Reader reader{payload};
        const auto magic = reader.fixed<4>();
        const auto codec = reader.u32();
        const auto schema = reader.u32();
        if (reader.error) return unexpected(err(reader.error));
        if (magic != envelope_magic || codec != text_task_codec_version ||
            schema != text_task_envelope_schema_version) {
            return unexpected(err(err_version));
        }
        auto value = read_envelope(reader);
        if (reader.error) return unexpected(err(reader.error));
        if (!reader.empty()) return unexpected(err(err_trailing));
        if (auto valid = validate_envelope(value); !valid) return unexpected(valid.error());
        return value;
    } catch (const std::bad_alloc&) {
        return unexpected(err(err_allocation));
    } catch (const std::length_error&) {
        return unexpected(err(err_too_large));
    }
}

Result<std::vector<std::byte>> encode_text_task_result(const TextTaskResult& value) {
    if (auto valid = validate_result(value); !valid) return unexpected(valid.error());
    try {
        Writer measure{nullptr, max_text_task_result_bytes};
        write_result(measure, value);
        if (measure.error) return unexpected(err(measure.error));
        std::vector<std::byte> bytes;
        bytes.reserve(measure.size);
        Writer writer{&bytes, max_text_task_result_bytes};
        write_result(writer, value);
        if (writer.error) return unexpected(err(writer.error));
        return bytes;
    } catch (const std::bad_alloc&) {
        return unexpected(err(err_allocation));
    } catch (const std::length_error&) {
        return unexpected(err(err_too_large));
    }
}

Result<TextTaskResult> decode_text_task_result(std::span<const std::byte> payload) {
    if (payload.size() > max_text_task_result_bytes)
        return unexpected(err(err_too_large));
    try {
        Reader reader{payload};
        const auto magic = reader.fixed<4>();
        const auto codec = reader.u32();
        const auto schema = reader.u32();
        if (reader.error) return unexpected(err(reader.error));
        if (magic != result_magic || codec != text_task_codec_version ||
            schema != text_task_result_schema_version) {
            return unexpected(err(err_version));
        }
        auto value = read_result(reader);
        if (reader.error) return unexpected(err(reader.error));
        if (!reader.empty()) return unexpected(err(err_trailing));
        if (auto valid = validate_result(value); !valid) return unexpected(valid.error());
        return value;
    } catch (const std::bad_alloc&) {
        return unexpected(err(err_allocation));
    } catch (const std::length_error&) {
        return unexpected(err(err_too_large));
    }
}

} // namespace oly::cell_svc
