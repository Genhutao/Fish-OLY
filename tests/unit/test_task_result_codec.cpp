#include <oly/cell_svc/task_result_codec.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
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
std::string opaque() { return std::string("x\0\xff\x80y", 5); }
std::vector<std::byte> blob() { return {std::byte{0}, std::byte{255}, std::byte{128}}; }

TaskKnownResult sample() {
    TaskKnownResult v;
    auto& t = v.claim.task;
    t.id = id<TaskId>(1);
    t.stream = {id<TenantId>(2), id<StreamId>(3)};
    t.origin = id<CommandId>(4);
    t.state = TaskState::dispatching;
    t.generation = Generation{17};
    t.attempt = Attempt{3};
    t.ready_at = UnixMillis{-77}; // Outer claim data is preserved, not business-revalidated.
    t.execution_deadline = UnixMillis{8901};
    t.ticket = id<TicketId>(5);
    t.input = blob();
    v.claim.generation = t.generation;
    v.claim.claim_until = UnixMillis{9901};
    v.claim.evidence = {Durability::approved_replica_flush, opaque(), Generation{29}, opaque()};
    v.intent.claim = {t.id, t.stream, OwnerEpoch{43}, t.generation, t.attempt};
    v.intent.supplier = opaque();
    v.intent.effect_key = opaque();
    v.intent.supplier_supports_idempotency = true;
    auto& c = v.completion;
    c.kind = TaskCompletion::Kind::delivered;
    c.task = t.id;
    c.stream = t.stream;
    c.generation = t.generation;
    c.reason = {opaque(), opaque()};
    auto& b = c.result;
    b.identity.key = {t.stream, id<PrincipalId>(6), opaque(), t.origin};
    b.identity.issuer_generation = Generation{37};
    b.identity.issued_at = UnixMillis{100};
    b.identity.admission_until = UnixMillis{200};
    for (std::size_t i = 0; i < 32; ++i) {
        b.identity.authentication.bytes[i] = static_cast<std::byte>(255 - i);
        b.digest.hash.bytes[i] = static_cast<std::byte>(i + 1);
    }
    b.guard.partition = partition_for(t.stream);
    b.guard.epoch = v.intent.claim.epoch;
    b.guard.expected = {Sequence{31}, Revision{32}, Revision{33}, Revision{34}};
    b.guard.required_permissions = 0x0102030405060708ull;
    b.now = UnixMillis{300}; // Already accepted work outlives its admission window.
    b.terminal_state = CommandState::committed;
    b.result_code = opaque();
    b.result = blob();
    b.retain_until = UnixMillis{400};
    b.lifecycle = Lifecycle::archived;
    b.current_state = blob();
    b.facts = {{id<EventId>(7), 7, opaque(), blob(), id<EventId>(8)},
               {id<EventId>(9), 1, "second", {}, std::nullopt}};
    b.acl = {{id<PrincipalId>(10), 123}, {id<PrincipalId>(11), 0}};
    auto child = t;
    child.id = id<TaskId>(12);
    child.state = TaskState::ready;
    child.generation = Generation{1};
    child.attempt = Attempt{0};
    child.ready_at = UnixMillis{301};
    b.tasks.push_back(child);
    child.id = id<TaskId>(13);
    child.execution_deadline.reset();
    child.ticket.reset();
    child.input.clear();
    b.tasks.push_back(child);
    b.outbox = {{id<OutboxId>(14), t.stream, t.origin, OutboxState::pending, t.id,
                 Generation{1}, opaque(), blob()},
                {id<OutboxId>(15), t.stream, t.origin, OutboxState::pending, std::nullopt,
                 Generation{1}, "second", {}}};
    b.reservations = {{id<TicketId>(16), id<PrincipalId>(17), opaque(), 12345}};
    b.settlements = {{id<TicketId>(18), ReservationState::settled, 123},
                     {id<TicketId>(19), ReservationState::released, std::nullopt}};
    return v;
}

void same_task(const TaskRecord& a, const TaskRecord& b) {
    CHECK(a.id == b.id); CHECK(a.stream == b.stream); CHECK(a.origin == b.origin);
    CHECK(a.state == b.state); CHECK(a.generation == b.generation); CHECK(a.attempt == b.attempt);
    CHECK(a.ready_at == b.ready_at); CHECK(a.execution_deadline == b.execution_deadline);
    CHECK(a.ticket == b.ticket); CHECK(a.input == b.input);
}
void same(const TaskKnownResult& a, const TaskKnownResult& b) {
    same_task(a.claim.task, b.claim.task);
    CHECK(a.claim.generation == b.claim.generation);
    CHECK(a.claim.claim_until == b.claim.claim_until);
    CHECK(a.claim.evidence.level == b.claim.evidence.level);
    CHECK(a.claim.evidence.database_instance == b.claim.evidence.database_instance);
    CHECK(a.claim.evidence.role_generation == b.claim.evidence.role_generation);
    CHECK(a.claim.evidence.commit_position == b.claim.evidence.commit_position);
    CHECK(a.intent.claim.task == b.intent.claim.task);
    CHECK(a.intent.claim.stream == b.intent.claim.stream);
    CHECK(a.intent.claim.epoch == b.intent.claim.epoch);
    CHECK(a.intent.claim.generation == b.intent.claim.generation);
    CHECK(a.intent.claim.attempt == b.intent.claim.attempt);
    CHECK(a.intent.supplier == b.intent.supplier);
    CHECK(a.intent.effect_key == b.intent.effect_key);
    CHECK(a.intent.supplier_supports_idempotency == b.intent.supplier_supports_idempotency);
    CHECK(a.completion.kind == b.completion.kind);
    CHECK(a.completion.task == b.completion.task);
    CHECK(a.completion.stream == b.completion.stream);
    CHECK(a.completion.generation == b.completion.generation);
    CHECK(a.completion.reason.code == b.completion.reason.code);
    CHECK(a.completion.reason.message == b.completion.reason.message);
    const auto& x = a.completion.result;
    const auto& y = b.completion.result;
    CHECK(x.identity.format == y.identity.format);
    CHECK(x.identity.key == y.identity.key);
    CHECK(x.identity.issuer_generation == y.identity.issuer_generation);
    CHECK(x.identity.issued_at == y.identity.issued_at);
    CHECK(x.identity.admission_until == y.identity.admission_until);
    CHECK(x.identity.authentication == y.identity.authentication);
    CHECK(x.digest == y.digest);
    CHECK(x.guard.partition == y.guard.partition);
    CHECK(x.guard.epoch == y.guard.epoch);
    CHECK(x.guard.expected == y.guard.expected);
    CHECK(x.guard.required_permissions == y.guard.required_permissions);
    CHECK(x.now == y.now); CHECK(x.terminal_state == y.terminal_state);
    CHECK(x.result_code == y.result_code); CHECK(x.result == y.result);
    CHECK(x.retain_until == y.retain_until); CHECK(x.lifecycle == y.lifecycle);
    CHECK(x.current_state == y.current_state);
    REQUIRE(x.facts.size() == y.facts.size());
    for (std::size_t i = 0; i < x.facts.size(); ++i) {
        CHECK(x.facts[i].event == y.facts[i].event);
        CHECK(x.facts[i].schema_version == y.facts[i].schema_version);
        CHECK(x.facts[i].kind == y.facts[i].kind);
        CHECK(x.facts[i].payload == y.facts[i].payload);
        CHECK(x.facts[i].caused_by == y.facts[i].caused_by);
    }
    REQUIRE(x.acl.size() == y.acl.size());
    for (std::size_t i = 0; i < x.acl.size(); ++i) {
        CHECK(x.acl[i].principal == y.acl[i].principal);
        CHECK(x.acl[i].permissions == y.acl[i].permissions);
    }
    REQUIRE(x.tasks.size() == y.tasks.size());
    for (std::size_t i = 0; i < x.tasks.size(); ++i) same_task(x.tasks[i], y.tasks[i]);
    REQUIRE(x.outbox.size() == y.outbox.size());
    for (std::size_t i = 0; i < x.outbox.size(); ++i) {
        CHECK(x.outbox[i].id == y.outbox[i].id);
        CHECK(x.outbox[i].stream == y.outbox[i].stream);
        CHECK(x.outbox[i].origin == y.outbox[i].origin);
        CHECK(x.outbox[i].state == y.outbox[i].state);
        CHECK(x.outbox[i].task == y.outbox[i].task);
        CHECK(x.outbox[i].generation == y.outbox[i].generation);
        CHECK(x.outbox[i].effect_key == y.outbox[i].effect_key);
        CHECK(x.outbox[i].payload == y.outbox[i].payload);
    }
    REQUIRE(x.reservations.size() == y.reservations.size());
    for (std::size_t i = 0; i < x.reservations.size(); ++i) {
        CHECK(x.reservations[i].ticket == y.reservations[i].ticket);
        CHECK(x.reservations[i].principal == y.reservations[i].principal);
        CHECK(x.reservations[i].unit == y.reservations[i].unit);
        CHECK(x.reservations[i].amount == y.reservations[i].amount);
    }
    REQUIRE(x.settlements.size() == y.settlements.size());
    for (std::size_t i = 0; i < x.settlements.size(); ++i) {
        CHECK(x.settlements[i].ticket == y.settlements[i].ticket);
        CHECK(x.settlements[i].state == y.settlements[i].state);
        CHECK(x.settlements[i].actual == y.settlements[i].actual);
    }
}
void roundtrip(const TaskKnownResult& v) {
    REQUIRE(validate_batch(v.completion.result));
    const auto encoded = encode_task_known_result(v);
    REQUIRE(encoded);
    const auto decoded = decode_task_known_result(*encoded);
    REQUIRE(decoded);
    same(v, *decoded);
    const auto again = encode_task_known_result(*decoded);
    REQUIRE(again);
    CHECK(*again == *encoded);
}

// Independent wire cursor records every enum, length, count and optional tag.
// It walks only a known-valid small fixture, never the hostile input under test.
struct Layout {
    const std::vector<std::byte>& bytes;
    std::size_t p{12};
    std::vector<std::size_t> enums, tags, lengths, counts, scopes, schemas;
    std::size_t identity_format{}, digest_version{}, completion_kind{}, ready_at{};
    std::uint32_t u32() {
        REQUIRE(p + 4 <= bytes.size());
        std::uint32_t n{};
        for (int i = 0; i < 4; ++i) n = (n << 8) | std::to_integer<unsigned>(bytes[p++]);
        return n;
    }
    void data() { lengths.push_back(p); const auto n = u32(); p += n; }
    void enumeration() { enums.push_back(p++); }
    void option(std::size_t n) {
        tags.push_back(p);
        if (bytes[p++] == std::byte{1}) p += n;
    }
    void scope(std::size_t n) { scopes.push_back(p); p += n; }
    void task(bool outer = false) {
        if (outer) { scope(16); scope(16); scope(16); scope(16); }
        else p += 64;
        enumeration();
        if (outer) { scope(8); scope(8); ready_at = p; }
        else p += 16;
        p += 8;
        option(8); option(16); data();
    }
    std::uint32_t count() { counts.push_back(p); return u32(); }
    void walk() {
        task(true); scope(8); p += 8;
        enumeration(); data(); p += 8; data(); // evidence
        scope(16); scope(16); scope(16); scope(8); scope(8); scope(8);
        data(); data(); tags.push_back(p++); // intent and its bool
        completion_kind = p; enumeration(); scope(16); scope(16); scope(16); scope(8);
        identity_format = p; p += 4;
        scope(16); scope(16); p += 16; data(); scope(16); p += 8 + 8 + 8 + 32;
        digest_version = p; p += 4 + 32;
        p += 4; scope(8); p += 32 + 8 + 8;
        enumeration(); data(); data(); p += 8; enumeration(); data();
        auto n = count();
        for (std::uint32_t i = 0; i < n; ++i) {
            p += 16; schemas.push_back(p); p += 4; data(); data(); option(16);
        }
        n = count(); p += n * 24;
        n = count(); for (std::uint32_t i = 0; i < n; ++i) task();
        n = count();
        for (std::uint32_t i = 0; i < n; ++i) {
            p += 64; enumeration(); option(16); p += 8; data(); data();
        }
        n = count();
        for (std::uint32_t i = 0; i < n; ++i) { p += 32; data(); p += 8; }
        n = count();
        for (std::uint32_t i = 0; i < n; ++i) { p += 16; enumeration(); option(8); }
        data(); data(); // Error
        REQUIRE(p == bytes.size());
    }
};
void put32(std::vector<std::byte>& bytes, std::size_t p, std::uint32_t n) {
    for (int i = 3; i >= 0; --i) {
        bytes[p + static_cast<std::size_t>(i)] = static_cast<std::byte>(n & 255u);
        n >>= 8;
    }
}
} // namespace

TEST_CASE("Task result codec preserves every field and opaque byte", "[cell_svc][task_result_codec]") {
    roundtrip(sample());
    auto empty = sample();
    empty.claim.task.input.clear();
    empty.claim.task.execution_deadline.reset();
    empty.claim.task.ticket.reset();
    CommitEvidence empty_evidence;
    empty.claim.evidence = std::move(empty_evidence);
    empty.intent.supplier_supports_idempotency = false;
    auto& b = empty.completion.result;
    b.result_code.clear(); b.result.clear(); b.current_state.clear();
    b.facts.clear(); b.acl.clear(); b.tasks.clear(); b.outbox.clear();
    b.reservations.clear(); b.settlements.clear();
    empty.completion.reason = {};
    roundtrip(empty);
}

TEST_CASE("Task result codec accepts pure preparation rejection with full claim", "[cell_svc][task_result_codec]") {
    auto v = sample();
    v.completion.kind = TaskCompletion::Kind::rejected;
    v.intent.supplier.clear(); v.intent.effect_key.clear();
    v.intent.supplier_supports_idempotency = false;
    auto& b = v.completion.result;
    b.terminal_state = CommandState::denied;
    b.current_state.clear(); b.facts.clear(); b.acl.clear(); b.tasks.clear();
    b.outbox.clear(); b.reservations.clear(); b.settlements.clear();
    roundtrip(v);
    TaskClaimRef empty_claim;
    v.intent.claim = std::move(empty_claim);
    CHECK_FALSE(encode_task_known_result(v));
    v = sample(); v.intent.supplier.clear();
    CHECK_FALSE(encode_task_known_result(v));
    v = sample(); v.intent.effect_key.clear();
    CHECK_FALSE(encode_task_known_result(v));
}

TEST_CASE("Task result v1 has stable integer and header encoding", "[cell_svc][task_result_codec]") {
    auto encoded = encode_task_known_result(sample());
    REQUIRE(encoded);
    const std::array<std::byte, 12> header{std::byte{'O'}, std::byte{'L'}, std::byte{'Y'},
        std::byte{'R'}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
    CHECK(std::equal(header.begin(), header.end(), encoded->begin()));
    CHECK((*encoded)[27] == std::byte{1}); // Task ULID raw final byte.
    Layout l{*encoded}; l.walk();
    for (std::size_t i = 0; i < 7; ++i) CHECK((*encoded)[l.ready_at + i] == std::byte{255});
    CHECK((*encoded)[l.ready_at + 7] == std::byte{179}); // -77, two's complement.
}

TEST_CASE("Task result codec rejects every truncation of a small complete frame", "[cell_svc][task_result_codec]") {
    auto encoded = encode_task_known_result(sample());
    REQUIRE(encoded);
    REQUIRE(encoded->size() < 4096);
    for (std::size_t n = 0; n < encoded->size(); ++n) {
        INFO("truncated size " << n);
        CHECK_FALSE(decode_task_known_result(std::span<const std::byte>(*encoded).first(n)));
    }
    encoded->push_back(std::byte{0});
    CHECK_FALSE(decode_task_known_result(*encoded));
}

TEST_CASE("Task result codec rejects unknown versions enums tags and schemas", "[cell_svc][task_result_codec]") {
    const auto encoded = encode_task_known_result(sample());
    REQUIRE(encoded);
    Layout l{*encoded}; l.walk();
    for (auto offset : {std::size_t{4}, std::size_t{8}, l.identity_format, l.digest_version}) {
        for (auto version : {0u, 2u, std::numeric_limits<std::uint32_t>::max()}) {
            auto bytes = *encoded; put32(bytes, offset, version);
            CHECK_FALSE(decode_task_known_result(bytes));
        }
    }
    auto bytes = *encoded; bytes[0] = std::byte{0};
    CHECK_FALSE(decode_task_known_result(bytes));
    for (auto offset : l.enums) {
        bytes = *encoded; bytes[offset] = std::byte{255};
        CHECK_FALSE(decode_task_known_result(bytes));
    }
    for (auto offset : l.tags) {
        bytes = *encoded; bytes[offset] = std::byte{2};
        CHECK_FALSE(decode_task_known_result(bytes));
    }
    for (auto kind : {2u, 3u}) {
        bytes = *encoded; bytes[l.completion_kind] = static_cast<std::byte>(kind);
        CHECK_FALSE(decode_task_known_result(bytes));
    }
    for (auto offset : l.schemas) {
        bytes = *encoded; put32(bytes, offset, 0);
        CHECK_FALSE(decode_task_known_result(bytes));
    }
    auto v = sample(); v.completion.kind = TaskCompletion::Kind::retryable;
    CHECK_FALSE(encode_task_known_result(v));
    v = sample(); v.completion.kind = TaskCompletion::Kind::unknown;
    CHECK_FALSE(encode_task_known_result(v));
    v = sample(); v.claim.task.state = static_cast<TaskState>(255);
    CHECK_FALSE(encode_task_known_result(v));
    v = sample(); v.claim.evidence.level = static_cast<Durability>(255);
    CHECK_FALSE(encode_task_known_result(v));
    v = sample(); v.completion.result.lifecycle = static_cast<Lifecycle>(255);
    CHECK_FALSE(encode_task_known_result(v));
    v = sample(); v.completion.result.settlements[0].state = static_cast<ReservationState>(255);
    CHECK_FALSE(encode_task_known_result(v));
    v = sample(); v.completion.result.identity.format = 2;
    CHECK_FALSE(encode_task_known_result(v));
    v = sample(); v.completion.result.digest.version = 2;
    CHECK_FALSE(encode_task_known_result(v));
}

TEST_CASE("Task result codec checks all length and vector budgets before allocation", "[cell_svc][task_result_codec]") {
    const auto encoded = encode_task_known_result(sample());
    REQUIRE(encoded);
    Layout l{*encoded}; l.walk();
    for (auto offset : l.lengths) {
        INFO("length offset " << offset);
        for (auto n : {static_cast<std::uint32_t>(encoded->size() + 1), 0xffffffffu}) {
            auto bytes = *encoded; put32(bytes, offset, n);
            CHECK_FALSE(decode_task_known_result(bytes));
        }
    }
    REQUIRE(l.counts.size() == 6);
    for (auto offset : l.counts) {
        for (auto n : {1025u, 0xffffffffu}) {
            auto bytes = *encoded; put32(bytes, offset, n);
            CHECK_FALSE(decode_task_known_result(bytes));
        }
        // A legal count is still rejected when the remaining frame cannot contain its items.
        auto bytes = *encoded; put32(bytes, offset, 1024);
        bytes.resize(offset + 4);
        CHECK_FALSE(decode_task_known_result(bytes));
    }
    for (int i = 0; i < 6; ++i) {
        auto v = sample(); auto& b = v.completion.result;
        switch (i) {
        case 0: b.facts.resize(1025); break;
        case 1: b.acl.resize(1025); break;
        case 2: b.tasks.resize(1025); break;
        case 3: b.outbox.resize(1025); break;
        case 4: b.reservations.resize(1025); break;
        case 5: b.settlements.resize(1025); break;
        }
        CHECK_FALSE(encode_task_known_result(v));
    }
    auto v = sample();
    v.completion.result.facts.clear();
    for (std::uint32_t i = 0; i < 1024; ++i)
        v.completion.result.facts.push_back({id<EventId>(i + 100), 1, "fact", {}, std::nullopt});
    roundtrip(v); // The contract permits more than 64 facts, up to 1024.
}

TEST_CASE("Task result codec rejects mixed claim completion and batch scopes", "[cell_svc][task_result_codec]") {
    const auto encoded = encode_task_known_result(sample());
    REQUIRE(encoded);
    Layout l{*encoded}; l.walk();
    for (auto offset : l.scopes) {
        auto bytes = *encoded; bytes[offset] ^= std::byte{1};
        CHECK_FALSE(decode_task_known_result(bytes));
    }
    auto reject = [](auto mutate) {
        auto v = sample(); mutate(v); CHECK_FALSE(encode_task_known_result(v));
    };
    reject([](auto& v) { v.claim.generation = Generation{18}; });
    reject([](auto& v) { v.intent.claim.task = id<TaskId>(999); });
    reject([](auto& v) { v.intent.claim.stream.tenant = id<TenantId>(999); });
    reject([](auto& v) { v.intent.claim.stream.stream = id<StreamId>(999); });
    reject([](auto& v) { v.intent.claim.generation = Generation{18}; });
    reject([](auto& v) { v.intent.claim.attempt = Attempt{4}; });
    reject([](auto& v) { v.intent.claim.epoch = OwnerEpoch{44}; });
    reject([](auto& v) { v.completion.task = id<TaskId>(999); });
    reject([](auto& v) { v.completion.stream.tenant = id<TenantId>(999); });
    reject([](auto& v) { v.completion.stream.stream = id<StreamId>(999); });
    reject([](auto& v) { v.completion.generation = Generation{18}; });
    reject([](auto& v) { v.completion.result.identity.key.resource.tenant = id<TenantId>(999); });
    reject([](auto& v) { v.completion.result.identity.key.command = id<CommandId>(999); });
}

TEST_CASE("Task result codec enforces whole frame and business byte limits", "[cell_svc][task_result_codec]") {
    auto v = sample();
    auto base = encode_task_known_result(v);
    REQUIRE(base);
    const auto extra = max_task_result_payload_bytes - base->size();
    v.claim.task.input.resize(v.claim.task.input.size() + extra);
    auto exact = encode_task_known_result(v);
    REQUIRE(exact);
    CHECK(exact->size() == max_task_result_payload_bytes);
    auto decoded = decode_task_known_result(*exact);
    REQUIRE(decoded);
    CHECK(decoded->claim.task.input == v.claim.task.input);
    v.claim.task.input.push_back(std::byte{1});
    CHECK_FALSE(encode_task_known_result(v));
    exact->push_back(std::byte{0});
    CHECK_FALSE(decode_task_known_result(*exact));
    // No all-truncations loop on this large frame.
    v = sample(); v.completion.result.result.resize(max_commit_bytes + 1);
    CHECK_FALSE(encode_task_known_result(v));
}
