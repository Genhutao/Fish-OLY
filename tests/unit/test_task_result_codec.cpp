#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/core/hash.hpp>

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
void same_batch(const CommitBatch& x, const CommitBatch& y);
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
    same_batch(a.completion.result, b.completion.result);
}
void same_batch(const CommitBatch& x, const CommitBatch& y) {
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
    std::vector<std::size_t> enums, tags, lengths, counts, scopes, schemas, identity_metadata;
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
    void original() {
        task(true); scope(8); p += 8;
        enumeration(); data(); p += 8; data(); // evidence
        scope(16); scope(16); scope(16); scope(8); scope(8); scope(8);
        data(); data(); tags.push_back(p++); // intent and its bool
        completion_kind = p; enumeration(); scope(16); scope(16); scope(16); scope(8);
        batch();
        data(); data(); // Error
    }
    void batch(bool original_scope = true) {
        identity_format = p; p += 4;
        scope(16); scope(16); p += 16; data(); scope(16);
        identity_metadata.push_back(p); p += 8;
        identity_metadata.push_back(p); p += 8;
        identity_metadata.push_back(p); p += 8;
        identity_metadata.push_back(p); p += 32;
        digest_version = p; p += 4 + 32;
        p += 4;
        if (original_scope) scope(8); else p += 8;
        p += 32 + 8 + 8;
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
    }
    void walk() {
        original();
        REQUIRE(p == bytes.size());
    }
    void recovery() {
        original();
        tags.push_back(p);
        if (bytes[p++] == std::byte{1}) {
            scope(16); scope(16); scope(16); p += 8; scope(8); scope(8);
            p += 4; data(); p += 32;
        }
        tags.push_back(p++); // journal_confirmed
        tags.push_back(p);
        if (bytes[p++] == std::byte{1}) batch(false);
        tags.push_back(p++); // requires_revalidation
        REQUIRE(p == bytes.size());
    }
};
void put32(std::vector<std::byte>& bytes, std::size_t p, std::uint32_t n) {
    for (int i = 3; i >= 0; --i) {
        bytes[p + static_cast<std::size_t>(i)] = static_cast<std::byte>(n & 255u);
        n >>= 8;
    }
}
TaskKnownResult recovery_sample() {
    auto v = sample();
    auto payload = encode_task_known_result(v);
    REQUIRE(payload);
    v.journal_record = TaskResultRecord{v.intent.claim, task_result_codec_version,
                                        *payload, sha256(*payload)};
    v.journal_record->claim.epoch = OwnerEpoch{71};
    v.journal_confirmed = true;
    v.requires_revalidation = true;
    v.pending_install_confirmation = v.completion.result;
    auto& f = *v.pending_install_confirmation;
    // CommandIdentity remains the same; fresh installation state is independent.
    f.guard.epoch = OwnerEpoch{72}; // Neither journal epoch nor original epoch.
    f.guard.expected = {Sequence{101}, Revision{102}, Revision{103}, Revision{104}};
    f.guard.required_permissions = 0x1122334455667788ull;
    f.now = UnixMillis{700}; f.retain_until = UnixMillis{800};
    f.result_code = "fresh"; f.result = {std::byte{42}};
    f.lifecycle = Lifecycle::active; f.current_state = {std::byte{43}};
    // Generic task revalidation permits changed facts under the same identity/digest.
    f.facts = {{id<EventId>(121), 9, "fresh-fact", {std::byte{44}}, std::nullopt}};
    f.acl = {{id<PrincipalId>(122), 456}};
    f.tasks[0].id = id<TaskId>(123); f.tasks[0].ready_at = UnixMillis{701};
    f.tasks[0].input = {std::byte{45}}; f.tasks[1].execution_deadline = UnixMillis{900};
    f.outbox[0].id = id<OutboxId>(124); f.outbox[0].payload = {std::byte{46}};
    f.reservations = {{id<TicketId>(125), id<PrincipalId>(126), "fresh-unit", 999}};
    f.settlements = {{id<TicketId>(127), ReservationState::released, std::nullopt}};
    return v;
}
void same_recovery(const TaskKnownResult& a, const TaskKnownResult& b) {
    same(a, b);
    CHECK(a.journal_confirmed == b.journal_confirmed);
    CHECK(a.requires_revalidation == b.requires_revalidation);
    REQUIRE(a.journal_record.has_value() == b.journal_record.has_value());
    if (a.journal_record) {
        const auto& x = *a.journal_record; const auto& y = *b.journal_record;
        CHECK(x.claim.task == y.claim.task); CHECK(x.claim.stream == y.claim.stream);
        CHECK(x.claim.epoch == y.claim.epoch); CHECK(x.claim.generation == y.claim.generation);
        CHECK(x.claim.attempt == y.claim.attempt); CHECK(x.codec_version == y.codec_version);
        CHECK(x.payload == y.payload); CHECK(x.payload_digest == y.payload_digest);
    }
    REQUIRE(a.pending_install_confirmation.has_value() == b.pending_install_confirmation.has_value());
    if (a.pending_install_confirmation)
        same_batch(*a.pending_install_confirmation, *b.pending_install_confirmation);
}
void recovery_roundtrip(const TaskKnownResult& v) {
    auto encoded = encode_task_result_recovery_record(v);
    REQUIRE(encoded);
    const auto measured = measure_task_result_recovery_record(v);
    REQUIRE(measured);
    REQUIRE(*measured == encoded->size());
    REQUIRE(preflight_task_result_recovery_record(*encoded));
    auto decoded = decode_task_result_recovery_record(*encoded);
    REQUIRE(decoded);
    same_recovery(v, *decoded);
    auto again = encode_task_result_recovery_record(*decoded);
    REQUIRE(again);
    CHECK(*again == *encoded);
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

TEST_CASE("Recovery record preserves independently fresh confirmation and runtime metadata", "[cell_svc][task_result_codec]") {
    const auto v = recovery_sample();
    recovery_roundtrip(v);
    REQUIRE(v.pending_install_confirmation);
    CHECK(v.pending_install_confirmation->guard.epoch != v.intent.claim.epoch);
    CHECK(v.pending_install_confirmation->guard.expected != v.completion.result.guard.expected);
    CHECK(v.pending_install_confirmation->facts[0].event != v.completion.result.facts[0].event);
    CHECK(v.pending_install_confirmation->result != v.completion.result.result);
    CHECK(v.pending_install_confirmation->now != v.completion.result.now);
    // Every combination is transported, including false flags with present records,
    // or a true flag with absent evidence: flags confer no authority by themselves.
    for (unsigned mask = 0; mask < 16; ++mask) {
        auto value = v;
        if (!(mask & 1)) value.journal_record.reset();
        if (!(mask & 2)) value.pending_install_confirmation.reset();
        value.journal_confirmed = (mask & 4) != 0;
        value.requires_revalidation = (mask & 8) != 0;
        value.intent.supplier_supports_idempotency = false;
        if (value.journal_record) {
            auto payload = encode_task_known_result(value);
            REQUIRE(payload);
            value.journal_record->payload = *payload;
            value.journal_record->payload_digest = sha256(*payload);
        }
        recovery_roundtrip(value);
    }
    auto rejected = sample();
    rejected.completion.kind = TaskCompletion::Kind::rejected;
    rejected.intent.supplier.clear(); rejected.intent.effect_key.clear();
    recovery_roundtrip(rejected);
}

TEST_CASE("Recovery format leaves immutable OLYR v1 bytes and defaults unchanged", "[cell_svc][task_result_codec]") {
    const auto original = encode_task_known_result(sample());
    REQUIRE(original);
    auto v = recovery_sample();
    const auto with_metadata = encode_task_known_result(v);
    REQUIRE(with_metadata);
    CHECK(*with_metadata == *original);
    const auto recovery = encode_task_result_recovery_record(v);
    REQUIRE(recovery);
    const std::array<std::byte, 12> header{std::byte{'O'}, std::byte{'L'}, std::byte{'Y'},
        std::byte{'C'}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}};
    CHECK(std::equal(header.begin(), header.end(), recovery->begin()));
    CHECK(std::equal(original->begin() + 12, original->end(), recovery->begin() + 12));
    CHECK_FALSE(decode_task_known_result(*recovery));
    CHECK_FALSE(decode_task_result_recovery_record(*original));
    const auto decoded = decode_task_known_result(*original);
    REQUIRE(decoded);
    CHECK_FALSE(decoded->journal_record);
    CHECK_FALSE(decoded->journal_confirmed);
    CHECK_FALSE(decoded->pending_install_confirmation);
    CHECK_FALSE(decoded->requires_revalidation);
    // Even invalid runtime metadata must remain excluded from the original codec.
    v.journal_record->codec_version = 999;
    v.pending_install_confirmation->guard.epoch = OwnerEpoch{-1};
    const auto still_original = encode_task_known_result(v);
    REQUIRE(still_original);
    CHECK(*still_original == *original);
}

TEST_CASE("Recovery record rejects truncation trailing bytes and malformed wire domains", "[cell_svc][task_result_codec]") {
    const auto encoded = encode_task_result_recovery_record(recovery_sample());
    REQUIRE(encoded);
    REQUIRE(encoded->size() < 8192);
    for (std::size_t n = 0; n < encoded->size(); ++n) {
        INFO("recovery truncated size " << n);
        const auto truncated = std::span<const std::byte>(*encoded).first(n);
        CHECK_FALSE(preflight_task_result_recovery_record(truncated));
        CHECK_FALSE(decode_task_result_recovery_record(truncated));
    }
    auto bytes = *encoded; bytes.push_back(std::byte{0});
    CHECK_FALSE(decode_task_result_recovery_record(bytes));
    bytes = *encoded; bytes[0] = std::byte{0};
    CHECK_FALSE(decode_task_result_recovery_record(bytes));
    Layout l{*encoded}; l.recovery();
    for (auto offset : {std::size_t{4}, std::size_t{8}, l.identity_format, l.digest_version}) {
        for (auto version : {0u, 2u, 0xffffffffu}) {
            bytes = *encoded; put32(bytes, offset, version);
            CHECK_FALSE(decode_task_result_recovery_record(bytes));
        }
    }
    for (auto offset : l.enums) {
        bytes = *encoded; bytes[offset] = std::byte{255};
        CHECK_FALSE(decode_task_result_recovery_record(bytes));
    }
    for (auto offset : l.tags) {
        bytes = *encoded; bytes[offset] = std::byte{2};
        CHECK_FALSE(decode_task_result_recovery_record(bytes));
    }
    for (auto offset : l.lengths) {
        bytes = *encoded; put32(bytes, offset, 0xffffffffu);
        CHECK_FALSE(decode_task_result_recovery_record(bytes));
    }
    for (auto offset : l.counts) {
        for (auto count : {1025u, 0xffffffffu}) {
            bytes = *encoded; put32(bytes, offset, count);
            CHECK_FALSE(decode_task_result_recovery_record(bytes));
        }
    }
    for (auto offset : l.schemas) {
        bytes = *encoded; put32(bytes, offset, 0);
        CHECK_FALSE(decode_task_result_recovery_record(bytes));
    }
    // Corrupt the journal's version, nested OLYR frame, and hash independently.
    Layout j{*encoded}; j.original();
    const auto journal_start = j.p + 1;
    const auto journal_version = journal_start + 72;
    for (auto offset : {journal_version, journal_version + 8, journal_version + 12}) {
        bytes = *encoded; bytes[offset] ^= std::byte{1};
        CHECK_FALSE(decode_task_result_recovery_record(bytes));
    }
    j.p = journal_version + 4;
    const auto journal_size = j.u32();
    const auto journal_payload = j.p;
    bytes = *encoded; bytes[journal_payload + journal_size] ^= std::byte{1};
    CHECK_FALSE(decode_task_result_recovery_record(bytes));
    // A valid hash of altered opaque evidence still must match the original bytes.
    bytes = *encoded; bytes[journal_payload + journal_size - 1] ^= std::byte{1};
    const auto altered_hash = sha256(std::span<const std::byte>(bytes).subspan(journal_payload, journal_size));
    std::copy(altered_hash.bytes.begin(), altered_hash.bytes.end(), bytes.begin() + journal_payload + journal_size);
    CHECK_FALSE(decode_task_result_recovery_record(bytes));
    // All outer scope checks, including pending command key/digest, run on decode.
    for (auto offset : l.scopes) {
        bytes = *encoded; bytes[offset] ^= std::byte{1};
        CHECK_FALSE(decode_task_result_recovery_record(bytes));
    }
    for (auto offset : l.identity_metadata) {
        bytes = *encoded; bytes[offset] ^= std::byte{1};
        CHECK_FALSE(decode_task_result_recovery_record(bytes));
    }
    bytes = *encoded; bytes[l.digest_version + 4] ^= std::byte{1};
    CHECK_FALSE(decode_task_result_recovery_record(bytes));
}

TEST_CASE("Recovery record validates journal evidence and independent pending scope", "[cell_svc][task_result_codec]") {
    auto reject = [](auto mutate) {
        auto v = recovery_sample(); mutate(v);
        CHECK_FALSE(encode_task_result_recovery_record(v));
    };
    reject([](auto& v) { v.journal_record->claim.task = id<TaskId>(999); });
    reject([](auto& v) { v.journal_record->claim.stream.stream = id<StreamId>(999); });
    reject([](auto& v) { v.journal_record->claim.generation = Generation{999}; });
    reject([](auto& v) { v.journal_record->claim.attempt = Attempt{999}; });
    reject([](auto& v) { v.journal_record->claim.epoch = OwnerEpoch{0}; });
    reject([](auto& v) { v.journal_record->codec_version = 2; });
    reject([](auto& v) { v.journal_record->payload_digest.bytes[0] ^= std::byte{1}; });
    reject([](auto& v) { v.journal_record->payload.back() ^= std::byte{1}; });
    reject([](auto& v) { v.pending_install_confirmation->identity.authentication.bytes[0] ^= std::byte{1}; });
    reject([](auto& v) { v.pending_install_confirmation->identity.issuer_generation = Generation{999}; });
    reject([](auto& v) { v.pending_install_confirmation->identity.issued_at = UnixMillis{99}; });
    reject([](auto& v) { v.pending_install_confirmation->identity.admission_until = UnixMillis{999}; });
    reject([](auto& v) { v.pending_install_confirmation->identity.key.command = id<CommandId>(999); });
    reject([](auto& v) { v.pending_install_confirmation->identity.key.resource.stream = id<StreamId>(999); });
    reject([](auto& v) { v.pending_install_confirmation->identity.key.principal = id<PrincipalId>(999); });
    reject([](auto& v) { v.pending_install_confirmation->identity.key.action = "wrong"; });
    reject([](auto& v) { v.pending_install_confirmation->digest.hash.bytes[0] ^= std::byte{1}; });
    reject([](auto& v) { v.pending_install_confirmation->digest.version = 2; });
    reject([](auto& v) { v.pending_install_confirmation->guard.epoch = OwnerEpoch{0}; });
    reject([](auto& v) { v.pending_install_confirmation->guard.partition = PartitionId{0xffffffffu}; });
    reject([](auto& v) { v.pending_install_confirmation->lifecycle = static_cast<Lifecycle>(255); });
    reject([](auto& v) { v.pending_install_confirmation->facts[0].schema_version = 0; });
    // Correct SHA-256 alone cannot make an unrelated or malformed journal valid.
    for (unsigned mode = 0; mode < 7; ++mode) {
        auto v = recovery_sample(); auto other = sample();
        if (mode == 0) other.completion.result.digest.hash.bytes[0] ^= std::byte{1};
        if (mode == 1) other.completion.result.identity.key.principal = id<PrincipalId>(999);
        if (mode == 2) { other.claim.task.id = id<TaskId>(999); other.intent.claim.task = other.claim.task.id;
                         other.completion.task = other.claim.task.id; }
        if (mode == 4) other.completion.result.result.push_back(std::byte{99});
        if (mode == 5) other.claim.claim_until = UnixMillis{999};
        if (mode == 6) other.completion.result.facts[0].payload.push_back(std::byte{99});
        auto payload = encode_task_known_result(other);
        REQUIRE(payload);
        if (mode == 3) payload->push_back(std::byte{0});
        v.journal_record->payload = *payload;
        v.journal_record->payload_digest = sha256(*payload);
        CHECK_FALSE(encode_task_result_recovery_record(v));
    }
}

TEST_CASE("Recovery record enforces independent component and whole record caps", "[cell_svc][task_result_codec]") {
    STATIC_REQUIRE(max_task_result_recovery_record_bytes == 50331904);
    auto v = sample();
    auto original = encode_task_known_result(v);
    REQUIRE(original);
    v.claim.task.input.resize(v.claim.task.input.size() + max_task_result_payload_bytes - original->size());
    auto exact = encode_task_result_recovery_record(v);
    REQUIRE(exact);
    CHECK(exact->size() == max_task_result_payload_bytes + 4); // four absent/false tags
    auto decoded = decode_task_result_recovery_record(*exact);
    REQUIRE(decoded);
    CHECK(decoded->claim.task.input == v.claim.task.input);
    v.claim.task.input.push_back(std::byte{1});
    CHECK_FALSE(encode_task_result_recovery_record(v));
    // Increase the last input blob by one byte in an otherwise valid frame.
    Layout l{*exact}; l.recovery();
    const auto outer_input_length = l.lengths[0];
    Layout input{*exact}; input.p = outer_input_length;
    const auto input_size = input.u32();
    exact->insert(exact->begin() + static_cast<std::ptrdiff_t>(input.p + input_size), std::byte{1});
    put32(*exact, outer_input_length, input_size + 1);
    CHECK_FALSE(decode_task_result_recovery_record(*exact));
    v = recovery_sample();
    v.journal_record->payload.resize(max_task_result_payload_bytes + 1);
    CHECK_FALSE(encode_task_result_recovery_record(v));
    v = recovery_sample();
    v.pending_install_confirmation->result.resize(max_task_result_payload_bytes + 1);
    CHECK_FALSE(encode_task_result_recovery_record(v));
    v = recovery_sample();
    v.pending_install_confirmation->result.resize(max_commit_bytes + 1);
    CHECK_FALSE(encode_task_result_recovery_record(v));
    v = recovery_sample();
    v.pending_install_confirmation->facts.resize(1025);
    CHECK_FALSE(encode_task_result_recovery_record(v));
    std::vector<std::byte> over(max_task_result_recovery_record_bytes + 1);
    CHECK_FALSE(decode_task_result_recovery_record(over));
    CHECK_FALSE(preflight_task_result_recovery_record(over));
    CHECK_FALSE(measure_task_result_recovery_record(v)); // oversized fact count
}

TEST_CASE("Recovery sizing and preflight are structural helpers only", "[cell_svc][task_result_codec]") {
    auto v = recovery_sample();
    v.pending_install_confirmation->identity.authentication.bytes[0] ^= std::byte{1};
    CHECK(measure_task_result_recovery_record(v));
    CHECK_FALSE(encode_task_result_recovery_record(v));
    v = recovery_sample();
    auto encoded = encode_task_result_recovery_record(v);
    REQUIRE(encoded);
    Layout l{*encoded}; l.recovery();
    (*encoded)[l.digest_version + 4] ^= std::byte{1}; // structurally valid mismatched digest
    CHECK(preflight_task_result_recovery_record(*encoded));
    CHECK_FALSE(decode_task_result_recovery_record(*encoded));
}
