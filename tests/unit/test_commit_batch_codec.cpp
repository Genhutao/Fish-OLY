#include <oly/cell/commit_batch_codec.hpp>
#include <oly/core/hash.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <span>
#include <vector>

using namespace oly;
using namespace oly::cell;

namespace {
template <class Id>
Id id(std::uint32_t n) {
    Ulid::Bytes bytes{};
    for (std::size_t i = 0; i != 4; ++i) {
        bytes[15 - i] = static_cast<std::byte>(n & 0xffu);
        n >>= 8;
    }
    return Id::from_bytes(bytes);
}

std::vector<std::byte> bytes(std::initializer_list<unsigned> values) {
    std::vector<std::byte> out;
    for (const auto value : values) out.push_back(static_cast<std::byte>(value));
    return out;
}

CommitBatch sample() {
    CommitBatch batch;
    const auto stream = StreamKey{id<TenantId>(1), id<StreamId>(2)};
    const auto command = id<CommandId>(3);
    batch.identity.format = command_identity_version;
    batch.identity.key = {stream, id<PrincipalId>(4), "message.send", command};
    batch.identity.issuer_generation = Generation{5};
    batch.identity.issued_at = UnixMillis{100};
    batch.identity.admission_until = UnixMillis{200};
    for (std::size_t i = 0; i != batch.identity.authentication.bytes.size(); ++i)
        batch.identity.authentication.bytes[i] = static_cast<std::byte>(i + 1);
    batch.digest.version = request_digest_version;
    for (std::size_t i = 0; i != batch.digest.hash.bytes.size(); ++i)
        batch.digest.hash.bytes[i] = static_cast<std::byte>(0xa0u + i);
    batch.guard.partition = partition_for(stream);
    batch.guard.epoch = OwnerEpoch{6};
    batch.guard.expected = {Sequence{7}, Revision{8}, Revision{9}, Revision{10}};
    batch.guard.required_permissions = 0x0102030405060708ull;
    batch.now = UnixMillis{300};
    batch.terminal_state = CommandState::committed;
    batch.result_code = "ok";
    batch.result = bytes({0, 255, 128});
    batch.retain_until = UnixMillis{400};
    batch.lifecycle = Lifecycle::archived;
    // An empty current_state is a valid adapter semantic for this codec.
    batch.facts = {{id<EventId>(11), 7, "message.sent", bytes({42, 0}), id<EventId>(12)}};
    batch.acl = {{id<PrincipalId>(13), 123}, {id<PrincipalId>(14), 0}};

    TaskRecord task;
    task.id = id<TaskId>(15);
    task.stream = stream;
    task.origin = command;
    task.state = TaskState::ready;
    task.generation = Generation{1};
    task.attempt = Attempt{0};
    task.ready_at = UnixMillis{301};
    task.execution_deadline = UnixMillis{302};
    task.ticket = id<TicketId>(16);
    task.input = bytes({1, 2, 3});
    batch.tasks.push_back(task);

    batch.outbox.push_back({id<OutboxId>(17), stream, command, OutboxState::pending,
                            task.id, Generation{1}, "effect-key", bytes({4, 5})});
    batch.reservations.push_back({id<TicketId>(18), id<PrincipalId>(19), "credits", 12345});
    batch.settlements = {{id<TicketId>(20), ReservationState::settled, 123},
                         {id<TicketId>(21), ReservationState::released, std::nullopt}};
    return batch;
}

void same_batch(const CommitBatch& a, const CommitBatch& b) {
    CHECK(a.identity.format == b.identity.format);
    CHECK(a.identity.key.resource == b.identity.key.resource);
    CHECK(a.identity.key.principal == b.identity.key.principal);
    CHECK(a.identity.key.action == b.identity.key.action);
    CHECK(a.identity.key.command == b.identity.key.command);
    CHECK(a.identity.issuer_generation == b.identity.issuer_generation);
    CHECK(a.identity.issued_at == b.identity.issued_at);
    CHECK(a.identity.admission_until == b.identity.admission_until);
    CHECK(a.identity.authentication == b.identity.authentication);
    CHECK(a.digest.version == b.digest.version);
    CHECK(a.digest.hash == b.digest.hash);
    CHECK(a.guard.partition == b.guard.partition);
    CHECK(a.guard.epoch == b.guard.epoch);
    CHECK(a.guard.expected == b.guard.expected);
    CHECK(a.guard.required_permissions == b.guard.required_permissions);
    CHECK(a.now == b.now);
    CHECK(a.terminal_state == b.terminal_state);
    CHECK(a.result_code == b.result_code);
    CHECK(a.result == b.result);
    CHECK(a.retain_until == b.retain_until);
    CHECK(a.lifecycle == b.lifecycle);
    CHECK(a.current_state == b.current_state);
    REQUIRE(a.facts.size() == b.facts.size());
    for (std::size_t i = 0; i != a.facts.size(); ++i) {
        CHECK(a.facts[i].event == b.facts[i].event);
        CHECK(a.facts[i].schema_version == b.facts[i].schema_version);
        CHECK(a.facts[i].kind == b.facts[i].kind);
        CHECK(a.facts[i].payload == b.facts[i].payload);
        CHECK(a.facts[i].caused_by == b.facts[i].caused_by);
    }
    REQUIRE(a.acl.size() == b.acl.size());
    for (std::size_t i = 0; i != a.acl.size(); ++i) {
        CHECK(a.acl[i].principal == b.acl[i].principal);
        CHECK(a.acl[i].permissions == b.acl[i].permissions);
    }
    REQUIRE(a.tasks.size() == b.tasks.size());
    for (std::size_t i = 0; i != a.tasks.size(); ++i) {
        CHECK(a.tasks[i].id == b.tasks[i].id);
        CHECK(a.tasks[i].stream == b.tasks[i].stream);
        CHECK(a.tasks[i].origin == b.tasks[i].origin);
        CHECK(a.tasks[i].state == b.tasks[i].state);
        CHECK(a.tasks[i].generation == b.tasks[i].generation);
        CHECK(a.tasks[i].attempt == b.tasks[i].attempt);
        CHECK(a.tasks[i].ready_at == b.tasks[i].ready_at);
        CHECK(a.tasks[i].execution_deadline == b.tasks[i].execution_deadline);
        CHECK(a.tasks[i].ticket == b.tasks[i].ticket);
        CHECK(a.tasks[i].input == b.tasks[i].input);
    }
    REQUIRE(a.outbox.size() == b.outbox.size());
    for (std::size_t i = 0; i != a.outbox.size(); ++i) {
        CHECK(a.outbox[i].id == b.outbox[i].id);
        CHECK(a.outbox[i].stream == b.outbox[i].stream);
        CHECK(a.outbox[i].origin == b.outbox[i].origin);
        CHECK(a.outbox[i].state == b.outbox[i].state);
        CHECK(a.outbox[i].task == b.outbox[i].task);
        CHECK(a.outbox[i].generation == b.outbox[i].generation);
        CHECK(a.outbox[i].effect_key == b.outbox[i].effect_key);
        CHECK(a.outbox[i].payload == b.outbox[i].payload);
    }
    REQUIRE(a.reservations.size() == b.reservations.size());
    for (std::size_t i = 0; i != a.reservations.size(); ++i) {
        CHECK(a.reservations[i].ticket == b.reservations[i].ticket);
        CHECK(a.reservations[i].principal == b.reservations[i].principal);
        CHECK(a.reservations[i].unit == b.reservations[i].unit);
        CHECK(a.reservations[i].amount == b.reservations[i].amount);
    }
    REQUIRE(a.settlements.size() == b.settlements.size());
    for (std::size_t i = 0; i != a.settlements.size(); ++i) {
        CHECK(a.settlements[i].ticket == b.settlements[i].ticket);
        CHECK(a.settlements[i].state == b.settlements[i].state);
        CHECK(a.settlements[i].actual == b.settlements[i].actual);
    }
}

// Independent v1 oracle: deliberately retain the old contiguous concatenation
// and one-span SHA-256, rather than sharing the production prefix or concat path.
InstallCandidateRef concatenated_candidate_ref(const TaskResultKey& key,
                                              std::span<const std::byte> encoded) {
    constexpr char domain[] = "oly.cell.install_candidate_ref.v1";
    std::vector<std::byte> material;
    material.reserve(sizeof(domain) - 1 + 16 + 16 + 16 + 8 + 8 + encoded.size());
    const auto domain_bytes = std::as_bytes(
        std::span<const char>(domain, sizeof(domain) - 1));
    material.insert(material.end(), domain_bytes.begin(), domain_bytes.end());
    const auto append_id = [&material](const auto& value) {
        const auto raw = value.bytes();
        material.insert(material.end(), raw.begin(), raw.end());
    };
    const auto append_i64 = [&material](std::int64_t value) {
        const auto raw = static_cast<std::uint64_t>(value);
        for (int shift = 56; shift >= 0; shift -= 8)
            material.push_back(static_cast<std::byte>((raw >> shift) & 0xffu));
    };
    append_id(key.stream.tenant);
    append_id(key.stream.stream);
    append_id(key.task);
    append_i64(key.generation.value);
    append_i64(key.attempt.value);
    material.insert(material.end(), encoded.begin(), encoded.end());
    const auto hash = sha256(material);
    Ulid::Bytes command{};
    std::copy_n(hash.bytes.begin(), command.size(), command.begin());
    return {CommandId::from_bytes(command), sha256(encoded)};
}

void put32(std::vector<std::byte>& data, std::size_t offset, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8)
        data[offset++] = static_cast<std::byte>((value >> shift) & 0xffu);
}
} // namespace

TEST_CASE("CommitBatch OLYB roundtrip is canonical and preserves all fields", "[cell][commit_batch_codec]") {
    const auto original = sample();
    REQUIRE(validate_batch(original));
    const auto encoded = encode_commit_batch(original);
    REQUIRE(encoded);
    REQUIRE(encoded->size() < max_commit_batch_payload_bytes);

    const std::array<std::byte, 12> header{
        std::byte{'O'}, std::byte{'L'}, std::byte{'Y'}, std::byte{'B'},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
    REQUIRE(encoded->size() >= header.size());
    CHECK(std::equal(header.begin(), header.end(), encoded->begin()));

    // Exercise the shared StreamKey/ContentId field lists through a const batch.
    // OLYB v1 stores these wrappers as their complete raw bytes in both directions.
    REQUIRE(encoded->size() >= 188);
    const auto& tenant = original.identity.key.resource.tenant.bytes();
    const auto& stream = original.identity.key.resource.stream.bytes();
    const auto& authentication = original.identity.authentication.bytes;
    const auto& digest = original.digest.hash.bytes;
    CHECK(std::equal(tenant.begin(), tenant.end(), encoded->begin() + 16));
    CHECK(std::equal(stream.begin(), stream.end(), encoded->begin() + 32));
    CHECK(std::equal(authentication.begin(), authentication.end(), encoded->begin() + 120));
    CHECK(std::equal(digest.begin(), digest.end(), encoded->begin() + 156));

    const auto decoded = decode_commit_batch(*encoded);
    REQUIRE(decoded);
    const auto again = encode_commit_batch(*decoded);
    REQUIRE(again);
    CHECK(*again == *encoded);
    same_batch(original, *decoded);

    CHECK(decoded->current_state.empty());
}

TEST_CASE("CommitBatch OLYB rejects truncation, trailing bytes and fixed versions", "[cell][commit_batch_codec]") {
    const auto encoded = encode_commit_batch(sample());
    REQUIRE(encoded);
    for (std::size_t size = 0; size < encoded->size(); ++size) {
        INFO("truncated size " << size);
        CHECK_FALSE(decode_commit_batch(std::span<const std::byte>(*encoded).first(size)));
    }
    auto trailing = *encoded;
    trailing.push_back(std::byte{0});
    CHECK_FALSE(decode_commit_batch(trailing));

    for (const auto offset : {std::size_t{4}, std::size_t{8}}) {
        for (const auto version : {0u, 2u, std::numeric_limits<std::uint32_t>::max()}) {
            auto malformed = *encoded;
            put32(malformed, offset, version);
            CHECK_FALSE(decode_commit_batch(malformed));
        }
    }
    auto marker = *encoded;
    marker[0] = std::byte{'X'};
    CHECK_FALSE(decode_commit_batch(marker));
}

TEST_CASE("CommitBatch OLYB checks lengths counts enums and optional tags", "[cell][commit_batch_codec]") {
    const auto encoded = encode_commit_batch(sample());
    REQUIRE(encoded);
    // Every variable byte field is length-delimited. Oversized lengths must fail
    // structural preflight before any owned payload allocation.
    for (const auto offset : {std::size_t{64}, std::size_t{249}, std::size_t{255},
                              std::size_t{271}, std::size_t{299}, std::size_t{315},
                              std::size_t{509}, std::size_t{610}, std::size_t{624},
                              std::size_t{666}}) {
        auto malformed = *encoded;
        put32(malformed, offset, std::numeric_limits<std::uint32_t>::max());
        CHECK_FALSE(decode_commit_batch(malformed));
    }

    // Enums use strict declaration-order u8 tags.
    for (const auto offset : {std::size_t{248}, std::size_t{270}, std::size_t{458},
                              std::size_t{584}, std::size_t{705}, std::size_t{731}}) {
        auto malformed = *encoded;
        malformed[offset] = std::byte{255};
        CHECK_FALSE(decode_commit_batch(malformed));
    }

    // Count and optional tags are similarly checked before decode allocation.
    for (const auto offset : {std::size_t{275}, std::size_t{338}, std::size_t{390},
                              std::size_t{516}, std::size_t{630}, std::size_t{685}}) {
        auto malformed = *encoded;
        put32(malformed, offset, 1025);
        CHECK_FALSE(decode_commit_batch(malformed));
    }

    for (const auto offset : {std::size_t{321}, std::size_t{483}, std::size_t{492},
                              std::size_t{585}, std::size_t{706}, std::size_t{732}}) {
        auto malformed = *encoded;
        malformed[offset] = std::byte{2};
        CHECK_FALSE(decode_commit_batch(malformed));
    }

    auto malformed = *encoded;
    put32(malformed, 295, 0); // FactDraft application schema must be nonzero.
    CHECK_FALSE(decode_commit_batch(malformed));

    auto invalid = sample();
    invalid.terminal_state = static_cast<CommandState>(255);
    CHECK_FALSE(encode_commit_batch(invalid));
    invalid = sample();
    invalid.lifecycle = static_cast<Lifecycle>(255);
    CHECK_FALSE(encode_commit_batch(invalid));
    invalid = sample();
    invalid.tasks[0].state = static_cast<TaskState>(255);
    CHECK_FALSE(encode_commit_batch(invalid));
    invalid = sample();
    invalid.outbox[0].state = static_cast<OutboxState>(255);
    CHECK_FALSE(encode_commit_batch(invalid));
    invalid = sample();
    invalid.settlements[0].state = static_cast<ReservationState>(255);
    CHECK_FALSE(encode_commit_batch(invalid));

    invalid = sample();
    invalid.facts[0].caused_by.reset();
    const auto with_absent_cause = encode_commit_batch(invalid);
    REQUIRE(with_absent_cause);
    CHECK_FALSE(with_absent_cause->empty());
}

TEST_CASE("CommitBatch OLYB enforces whole-frame and business bounds", "[cell][commit_batch_codec]") {
    std::vector<std::byte> at_limit(max_commit_batch_payload_bytes);
    const auto accepted_size = decode_commit_batch(at_limit);
    REQUIRE_FALSE(accepted_size);
    CHECK(accepted_size.error().code == "cell.commit_batch_version");
    auto too_large = std::vector<std::byte>(max_commit_batch_payload_bytes + 1);
    const auto over_limit = decode_commit_batch(too_large);
    REQUIRE_FALSE(over_limit);
    CHECK(over_limit.error().code == "cell.commit_batch_too_large");

    auto invalid = sample();
    invalid.result.resize(max_commit_bytes + 1);
    CHECK_FALSE(encode_commit_batch(invalid));

    auto candidate = sample();
    const TaskResultKey key{candidate.identity.key.resource, id<TaskId>(31), Generation{32}, Attempt{33}};
    const auto first = install_candidate_ref(key, candidate);
    REQUIRE(first);
    const auto second = install_candidate_ref(key, candidate);
    REQUIRE(second);
    CHECK(first->id == second->id);
    CHECK(first->batch_digest == second->batch_digest);
    const auto canonical = encode_commit_batch(candidate);
    REQUIRE(canonical);
    CHECK(first->batch_digest == sha256(*canonical));
    for (int field = 0; field != 5; ++field) {
        auto changed_key = key;
        switch (field) {
        case 0: changed_key.stream.tenant = id<TenantId>(41); break;
        case 1: changed_key.stream.stream = id<StreamId>(42); break;
        case 2: changed_key.task = id<TaskId>(43); break;
        case 3: changed_key.generation = Generation{44}; break;
        case 4: changed_key.attempt = Attempt{45}; break;
        }
        const auto scoped = install_candidate_ref(changed_key, candidate);
        REQUIRE(scoped);
        CHECK(scoped->id != first->id);
        CHECK(scoped->batch_digest == first->batch_digest);
    }
    candidate.result.push_back(std::byte{99});
    const auto changed = install_candidate_ref(key, candidate);
    REQUIRE(changed);
    CHECK(changed->batch_digest != first->batch_digest);
    CHECK(changed->id != first->id);
}

TEST_CASE("Install candidate ref v1 matches old concatenation for the full result key", "[cell][commit_batch_codec]") {
    const auto batch = sample();
    const auto encoded = encode_commit_batch(batch);
    REQUIRE(encoded);
    const TaskResultKey key{batch.identity.key.resource, id<TaskId>(31), Generation{32}, Attempt{33}};
    std::array<TaskResultKey, 9> keys;
    keys.fill(key);
    keys[1].stream.tenant = id<TenantId>(0x01020304);
    keys[2].stream.stream = id<StreamId>(0x8090a0b0);
    keys[3].task = id<TaskId>(0xfedcba98);
    keys[4].generation = Generation{0x0102030405060708ll};
    keys[5].attempt = Attempt{0x1020304050607080ll};
    keys[6].generation = Generation{0};
    keys[6].attempt = Attempt{0};
    keys[7].generation = Generation{std::numeric_limits<std::int64_t>::min()};
    keys[7].attempt = Attempt{std::numeric_limits<std::int64_t>::max()};
    keys[8].generation = Generation{std::numeric_limits<std::int64_t>::max()};
    keys[8].attempt = Attempt{-1};
    // Cover every byte of all three IDs, including their high-order bytes.
    Ulid::Bytes raw{};
    for (std::size_t i = 0; i != raw.size(); ++i)
        raw[i] = static_cast<std::byte>(0x80u + i);
    keys[8].stream.tenant = TenantId::from_bytes(raw);
    std::reverse(raw.begin(), raw.end());
    keys[8].stream.stream = StreamId::from_bytes(raw);
    raw[0] = std::byte{0xff};
    keys[8].task = TaskId::from_bytes(raw);

    for (std::size_t i = 0; i != keys.size(); ++i) {
        INFO("key variant " << i);
        const auto expected = concatenated_candidate_ref(keys[i], *encoded);
        const auto actual = install_candidate_ref(keys[i], batch);
        REQUIRE(actual);
        CHECK(actual->id == expected.id);
        CHECK(actual->batch_digest == expected.batch_digest);
    }
}

TEST_CASE("Install candidate ref v1 matches old concatenation at SHA-256 batch boundaries", "[cell][commit_batch_codec]") {
    auto batch = sample();
    batch.result.clear();
    const auto base = encode_commit_batch(batch);
    REQUIRE(base);
    const TaskResultKey key{batch.identity.key.resource, id<TaskId>(31), Generation{32}, Attempt{33}};
    constexpr char domain[] = "oly.cell.install_candidate_ref.v1";
    constexpr std::size_t prefix_size = sizeof(domain) - 1 + 16 * 3 + 8 * 2;
    // Exercise padding and block transitions for both the OLYB digest and the
    // domain/key + OLYB candidate ID, with different valid encoded batch bytes.
    for (const auto prefix : {std::size_t{0}, prefix_size}) {
        for (const auto remainder : {0u, 1u, 55u, 56u, 63u}) {
            INFO("prefix bytes " << prefix << ", SHA-256 remainder " << remainder);
            const auto padding = (remainder + 64 - (base->size() + prefix) % 64) % 64;
            batch.result.assign(padding, std::byte{0xa5});
            const auto encoded = encode_commit_batch(batch);
            REQUIRE(encoded);
            REQUIRE((encoded->size() + prefix) % 64 == remainder);
            const auto expected = concatenated_candidate_ref(key, *encoded);
            const auto actual = install_candidate_ref(key, batch);
            REQUIRE(actual);
            CHECK(actual->id == expected.id);
            CHECK(actual->batch_digest == expected.batch_digest);
        }
    }
}
