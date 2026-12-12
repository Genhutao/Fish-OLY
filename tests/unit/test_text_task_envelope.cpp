// Text task envelope/result v1: roundtrip, strict boundaries, trusted derived fields.
#include <oly/cell_svc/text_task.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace oly;
using namespace oly::cell;
using namespace oly::cell_svc;

namespace {
template <class Id> Id id(std::uint32_t n) {
    Ulid::Bytes bytes{};
    for (std::size_t i = 0; i < 4; ++i) {
        bytes[15 - i] = static_cast<std::byte>(n & 255u);
        n >>= 8;
    }
    return Id::from_bytes(bytes);
}

const std::string utf8_prompt = "h\xC3\xA9llo \xF0\x9F\x98\x80";

TextTaskEnvelope sample_envelope() {
    TextTaskEnvelope value;
    auto& origin = value.origin;
    origin.format = command_identity_version;
    origin.key.resource = {id<TenantId>(1), id<StreamId>(2)};
    origin.key.principal = id<PrincipalId>(3);
    origin.key.action = "model.text.generate";
    origin.key.command = id<CommandId>(4);
    origin.issuer_generation = Generation{5};
    origin.issued_at = UnixMillis{1000};
    origin.admission_until = UnixMillis{61000};
    for (std::size_t i = 0; i < origin.authentication.bytes.size(); ++i) {
        origin.authentication.bytes[i] =
            static_cast<std::byte>((i * 7 + 3) & 0xffu);
    }
    value.digest.version = request_digest_version;
    for (std::size_t i = 0; i < value.digest.hash.bytes.size(); ++i) {
        value.digest.hash.bytes[i] = static_cast<std::byte>((i * 11 + 1) & 0xffu);
    }
    value.prompt = utf8_prompt;
    value.max_output_bytes = 4096u;
    value.provider = "test-provider";
    value.model = "gpt-4o";
    value.config_version = "cfg-v1";
    value.required_permissions = std::uint64_t{2};
    value.admission_guard = {partition_for(origin.key.resource), OwnerEpoch{7},
                             {Sequence{11}, Revision{12}, Revision{13}, Revision{14}},
                             std::uint64_t{2}};
    value.receipt_retention_ms = 86400000;
    return value;
}

TextTaskResult sample_result() {
    TextTaskResult value;
    value.output = "ok \xE4\xBD\xA0\xE5\xA5\xBD";
    value.provider = "test-provider";
    value.model = "gpt-4o";
    value.input_tokens = std::uint64_t{12};
    value.output_tokens = std::uint64_t{7};
    return value;
}

void same_identity(const CommandIdentity& a, const CommandIdentity& b) {
    CHECK(a.format == b.format);
    CHECK(a.key.resource == b.key.resource);
    CHECK(a.key.principal == b.key.principal);
    CHECK(a.key.action == b.key.action);
    CHECK(a.key.command == b.key.command);
    CHECK(a.issuer_generation == b.issuer_generation);
    CHECK(a.issued_at == b.issued_at);
    CHECK(a.admission_until == b.admission_until);
    CHECK(a.authentication == b.authentication);
}

void same_envelope(const TextTaskEnvelope& a, const TextTaskEnvelope& b) {
    same_identity(a.origin, b.origin);
    CHECK(a.digest == b.digest);
    CHECK(a.prompt == b.prompt);
    CHECK(a.max_output_bytes == b.max_output_bytes);
    CHECK(a.provider == b.provider);
    CHECK(a.model == b.model);
    CHECK(a.config_version == b.config_version);
    CHECK(a.required_permissions == b.required_permissions);
    CHECK(a.admission_guard.partition == b.admission_guard.partition);
    CHECK(a.admission_guard.epoch == b.admission_guard.epoch);
    CHECK(a.admission_guard.expected == b.admission_guard.expected);
    CHECK(a.admission_guard.required_permissions == b.admission_guard.required_permissions);
    CHECK(a.receipt_retention_ms == b.receipt_retention_ms);
}

void same_result(const TextTaskResult& a, const TextTaskResult& b) {
    CHECK(a.output == b.output);
    CHECK(a.provider == b.provider);
    CHECK(a.model == b.model);
    CHECK(a.input_tokens == b.input_tokens);
    CHECK(a.output_tokens == b.output_tokens);
}

void put32(std::vector<std::byte>& bytes, std::size_t p, std::uint32_t n) {
    for (int i = 3; i >= 0; --i) {
        bytes[p + static_cast<std::size_t>(i)] = static_cast<std::byte>(n & 255u);
        n >>= 8;
    }
}

void put64(std::vector<std::byte>& bytes, std::size_t p, std::uint64_t n) {
    for (int i = 7; i >= 0; --i) {
        bytes[p + static_cast<std::size_t>(i)] = static_cast<std::byte>(n & 255u);
        n >>= 8;
    }
}

struct EnvelopeLayout {
    const std::vector<std::byte>& bytes;
    std::size_t p{0};
    std::size_t format{}, digest_version{}, prompt_length{}, max_output{};
    std::size_t provider_length{}, model_length{}, config_length{};
    std::size_t required_permissions{}, guard_partition{}, guard_epoch{};
    std::size_t guard_expected{}, guard_required{}, retention{};

    std::uint32_t u32() {
        REQUIRE(p + 4 <= bytes.size());
        std::uint32_t n{};
        for (int i = 0; i < 4; ++i) n = (n << 8) | std::to_integer<unsigned>(bytes[p++]);
        return n;
    }
    void walk() {
        REQUIRE(p + 12 <= bytes.size());
        p = 12;
        format = p;
        p += 4;
        p += 16 + 16 + 16;
        const auto action_length = u32();
        p += action_length + 16 + 8 + 8 + 8 + 32;
        digest_version = p;
        p += 4 + 32;
        prompt_length = p;
        p += u32();
        max_output = p;
        p += 4;
        provider_length = p;
        p += u32();
        model_length = p;
        p += u32();
        config_length = p;
        p += u32();
        required_permissions = p;
        p += 8;
        guard_partition = p;
        p += 4;
        guard_epoch = p;
        p += 8;
        guard_expected = p;
        p += 32;
        guard_required = p;
        p += 8;
        retention = p;
        p += 8;
        REQUIRE(p == bytes.size());
    }
};

struct ResultLayout {
    const std::vector<std::byte>& bytes;
    std::size_t p{0};
    std::size_t output_length{}, provider_length{}, model_length{};
    std::size_t input_tag{}, output_tag{};

    std::uint32_t u32() {
        REQUIRE(p + 4 <= bytes.size());
        std::uint32_t n{};
        for (int i = 0; i < 4; ++i) n = (n << 8) | std::to_integer<unsigned>(bytes[p++]);
        return n;
    }
    void walk() {
        p = 12;
        output_length = p;
        p += u32();
        provider_length = p;
        p += u32();
        model_length = p;
        p += u32();
        input_tag = p;
        p += 1;
        if (bytes[input_tag] == std::byte{1}) p += 8;
        output_tag = p;
        p += 1;
        if (bytes[output_tag] == std::byte{1}) p += 8;
        REQUIRE(p == bytes.size());
    }
};
} // namespace

TEST_CASE("Text task envelope v1 roundtrips every field and stays byte stable",
          "[cell_svc][text_task]") {
    const auto value = sample_envelope();
    const auto encoded = encode_text_task_envelope(value);
    REQUIRE(encoded);
    const std::array<std::byte, 12> header{
        std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'T'},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
    CHECK(std::equal(header.begin(), header.end(), encoded->begin()));
    const auto decoded = decode_text_task_envelope(*encoded);
    REQUIRE(decoded);
    same_envelope(value, *decoded);
    const auto again = encode_text_task_envelope(*decoded);
    REQUIRE(again);
    CHECK(*again == *encoded);

    EnvelopeLayout layout{*encoded};
    layout.walk();
    CHECK(std::to_integer<unsigned>(encoded->at(layout.format + 3)) ==
          command_identity_version);
    CHECK(std::to_integer<unsigned>(encoded->at(layout.digest_version + 3)) ==
          request_digest_version);
}

TEST_CASE("Text task envelope v1 rejects every truncation and trailing bytes",
          "[cell_svc][text_task]") {
    const auto encoded = encode_text_task_envelope(sample_envelope());
    REQUIRE(encoded);
    REQUIRE(encoded->size() < 4096);
    for (std::size_t n = 0; n < encoded->size(); ++n) {
        INFO("truncated size " << n);
        CHECK_FALSE(decode_text_task_envelope(
            std::span<const std::byte>(*encoded).first(n)));
    }
    auto trailing = *encoded;
    trailing.push_back(std::byte{0});
    CHECK_FALSE(decode_text_task_envelope(trailing));
    std::vector<std::byte> oversized(max_text_task_envelope_bytes + 1, std::byte{0});
    CHECK_FALSE(decode_text_task_envelope(oversized));
}

TEST_CASE("Text task envelope v1 rejects versions fields and trusted guard bounds",
          "[cell_svc][text_task]") {
    const auto encoded = encode_text_task_envelope(sample_envelope());
    REQUIRE(encoded);
    EnvelopeLayout layout{*encoded};
    layout.walk();

    for (std::size_t offset : {std::size_t{4}, std::size_t{8}, layout.format}) {
        for (std::uint32_t version : {0u, 2u, std::numeric_limits<std::uint32_t>::max()}) {
            auto bytes = *encoded;
            put32(bytes, offset, version);
            CHECK_FALSE(decode_text_task_envelope(bytes));
        }
    }
    auto bytes = *encoded;
    bytes[0] = std::byte{'X'};
    CHECK_FALSE(decode_text_task_envelope(bytes));
    for (std::uint32_t version : {0u, 2u}) {
        bytes = *encoded;
        put32(bytes, layout.digest_version, version);
        CHECK_FALSE(decode_text_task_envelope(bytes));
    }
    bytes = *encoded;
    put32(bytes, layout.prompt_length, 0);
    CHECK_FALSE(decode_text_task_envelope(bytes));
    bytes = *encoded;
    put32(bytes, layout.prompt_length,
          static_cast<std::uint32_t>(max_text_task_prompt_bytes + 1));
    CHECK_FALSE(decode_text_task_envelope(bytes));
    bytes = *encoded;
    put32(bytes, layout.prompt_length, 0xffffffffu);
    CHECK_FALSE(decode_text_task_envelope(bytes));
    for (std::uint32_t max_output : {0u, 65537u}) {
        bytes = *encoded;
        put32(bytes, layout.max_output, max_output);
        CHECK_FALSE(decode_text_task_envelope(bytes));
    }
    bytes = *encoded;
    put32(bytes, layout.provider_length, 0);
    CHECK_FALSE(decode_text_task_envelope(bytes));
    bytes = *encoded;
    put64(bytes, layout.required_permissions, 0);
    CHECK_FALSE(decode_text_task_envelope(bytes));
    bytes = *encoded;
    put64(bytes, layout.required_permissions, 1ull << 63);
    CHECK_FALSE(decode_text_task_envelope(bytes));

    // Trusted derived fields: guard must bind the same stream, a positive epoch,
    // non-negative versions and the exact envelope permission mask.
    bytes = *encoded;
    put32(bytes, layout.guard_partition, 0xffffffffu);
    CHECK_FALSE(decode_text_task_envelope(bytes));
    bytes = *encoded;
    put64(bytes, layout.guard_epoch, 0);
    CHECK_FALSE(decode_text_task_envelope(bytes));
    bytes = *encoded;
    put64(bytes, layout.guard_required, 0);
    CHECK_FALSE(decode_text_task_envelope(bytes));
    bytes = *encoded;
    put64(bytes, layout.guard_required, 1ull << 63);
    CHECK_FALSE(decode_text_task_envelope(bytes));
    bytes = *encoded;
    put64(bytes, layout.guard_required, 4);
    CHECK_FALSE(decode_text_task_envelope(bytes));
    for (std::size_t offset = layout.guard_expected;
         offset < layout.guard_expected + 32; offset += 8) {
        bytes = *encoded;
        put64(bytes, offset, std::numeric_limits<std::uint64_t>::max());
        CHECK_FALSE(decode_text_task_envelope(bytes));
    }
    for (std::int64_t retention : {std::int64_t{0}, std::int64_t{-1},
                                   max_text_task_receipt_retention_ms + 1}) {
        bytes = *encoded;
        put64(bytes, layout.retention, std::bit_cast<std::uint64_t>(retention));
        CHECK_FALSE(decode_text_task_envelope(bytes));
    }
}

TEST_CASE("Text task envelope v1 rejects invalid UTF-8 and identifier shapes",
          "[cell_svc][text_task]") {
    auto reject = [](auto mutate) {
        auto value = sample_envelope();
        mutate(value);
        CHECK_FALSE(encode_text_task_envelope(value));
    };
    reject([](auto& v) { v.prompt.clear(); });
    reject([](auto& v) { v.prompt.assign(1, static_cast<char>(0xc0)); }); // Overlong lead.
    reject([](auto& v) { v.prompt = "x\x80"; });                        // Lone continuation.
    reject([](auto& v) { v.prompt = "x\xED\xA0\x80"; });                 // Surrogate.
    reject([](auto& v) { v.prompt = "x\xF5\x80\x80\x80"; });             // > U+10FFFF.
    reject([](auto& v) { v.prompt.assign(max_text_task_prompt_bytes + 1, 'a'); });
    reject([](auto& v) { v.max_output_bytes = 0u; });
    reject([](auto& v) { v.max_output_bytes = 65537u; });
    reject([](auto& v) { v.provider.clear(); });
    reject([](auto& v) { v.provider.assign(129, 'a'); });
    reject([](auto& v) { v.provider = "bad name"; });
    reject([](auto& v) { v.model = "bad\x7fname"; });
    reject([](auto& v) { v.config_version = "bad\x01name"; });
    reject([](auto& v) { v.required_permissions = std::uint64_t{0}; });
    reject([](auto& v) { v.required_permissions = 1ull << 63; });
    reject([](auto& v) { v.admission_guard.partition = PartitionId{1234}; });
    reject([](auto& v) { v.admission_guard.epoch = OwnerEpoch{0}; });
    reject([](auto& v) { v.admission_guard.expected.head = Sequence{-1}; });
    reject([](auto& v) {
        v.admission_guard.required_permissions = std::uint64_t{4};
    });
    reject([](auto& v) { v.receipt_retention_ms = 0; });
    reject([](auto& v) {
        v.receipt_retention_ms = max_text_task_receipt_retention_ms + 1;
    });
    reject([](auto& v) { v.origin.format = 2; });
    reject([](auto& v) { v.origin.key.resource.tenant = id<TenantId>(0); });
    reject([](auto& v) { v.origin.key.action.clear(); });
    reject([](auto& v) { v.origin.issuer_generation = Generation{0}; });
    reject([](auto& v) { v.origin.issued_at = UnixMillis{-1}; });
    reject([](auto& v) {
        v.origin.admission_until = v.origin.issued_at;
    });
    reject([](auto& v) { v.digest.version = 2; });
    reject([](auto& v) { v.digest.hash.bytes.fill(std::byte{0}); });
}

TEST_CASE("Text task result v1 preserves absent usage as absent not zero",
          "[cell_svc][text_task]") {
    const auto full = sample_result();
    const auto encoded = encode_text_task_result(full);
    REQUIRE(encoded);
    const auto decoded = decode_text_task_result(*encoded);
    REQUIRE(decoded);
    same_result(full, *decoded);
    const auto again = encode_text_task_result(*decoded);
    REQUIRE(again);
    CHECK(*again == *encoded);

    TextTaskResult absent;
    absent.output = "empty-usage";
    absent.provider = "test-provider";
    absent.model = "gpt-4o";
    const auto absent_bytes = encode_text_task_result(absent);
    REQUIRE(absent_bytes);
    const auto absent_decoded = decode_text_task_result(*absent_bytes);
    REQUIRE(absent_decoded);
    CHECK_FALSE(absent_decoded->input_tokens.has_value());
    CHECK_FALSE(absent_decoded->output_tokens.has_value());

    TextTaskResult only_output;
    only_output.output = "partial";
    only_output.provider = "test-provider";
    only_output.model = "gpt-4o";
    only_output.output_tokens = std::uint64_t{0}; // Explicit zero is present, not missing.
    const auto partial_bytes = encode_text_task_result(only_output);
    REQUIRE(partial_bytes);
    const auto partial_decoded = decode_text_task_result(*partial_bytes);
    REQUIRE(partial_decoded);
    CHECK_FALSE(partial_decoded->input_tokens.has_value());
    REQUIRE(partial_decoded->output_tokens.has_value());
    CHECK(*partial_decoded->output_tokens == std::uint64_t{0});

    ResultLayout layout{*absent_bytes};
    layout.walk();
    CHECK(absent_bytes->at(layout.input_tag) == std::byte{0});
    CHECK(absent_bytes->at(layout.output_tag) == std::byte{0});
}

TEST_CASE("Text task result v1 rejects truncation tags and field bounds",
          "[cell_svc][text_task]") {
    const auto encoded = encode_text_task_result(sample_result());
    REQUIRE(encoded);
    for (std::size_t n = 0; n < encoded->size(); ++n) {
        INFO("truncated result size " << n);
        CHECK_FALSE(decode_text_task_result(
            std::span<const std::byte>(*encoded).first(n)));
    }
    auto trailing = *encoded;
    trailing.push_back(std::byte{0});
    CHECK_FALSE(decode_text_task_result(trailing));
    std::vector<std::byte> oversized(max_text_task_result_bytes + 1, std::byte{0});
    CHECK_FALSE(decode_text_task_result(oversized));

    ResultLayout layout{*encoded};
    layout.walk();
    for (std::size_t offset : {layout.input_tag, layout.output_tag}) {
        for (std::uint8_t tag : {static_cast<std::uint8_t>(2),
                                 static_cast<std::uint8_t>(255)}) {
            auto bytes = *encoded;
            bytes[offset] = static_cast<std::byte>(tag);
            CHECK_FALSE(decode_text_task_result(bytes));
        }
    }
    for (std::uint32_t version : {0u, 2u}) {
        auto bytes = *encoded;
        put32(bytes, 4, version);
        CHECK_FALSE(decode_text_task_result(bytes));
        bytes = *encoded;
        put32(bytes, 8, version);
        CHECK_FALSE(decode_text_task_result(bytes));
    }
    auto bytes = *encoded;
    bytes[0] = std::byte{'X'};
    CHECK_FALSE(decode_text_task_result(bytes));
    bytes = *encoded;
    put32(bytes, layout.output_length,
          static_cast<std::uint32_t>(max_text_task_output_bytes + 1));
    CHECK_FALSE(decode_text_task_result(bytes));
    bytes = *encoded;
    put32(bytes, layout.output_length, 0xffffffffu);
    CHECK_FALSE(decode_text_task_result(bytes));
    bytes = *encoded;
    put32(bytes, layout.provider_length, 0);
    CHECK_FALSE(decode_text_task_result(bytes));

    auto value = sample_result();
    value.output.assign(max_text_task_output_bytes + 1, 'a');
    CHECK_FALSE(encode_text_task_result(value));
    value = sample_result();
    value.output = "x\x80";
    CHECK_FALSE(encode_text_task_result(value));
    value = sample_result();
    value.provider.clear();
    CHECK_FALSE(encode_text_task_result(value));
    value = sample_result();
    value.model = "bad name";
    CHECK_FALSE(encode_text_task_result(value));
}
