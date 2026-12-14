#include <oly/cell_svc/task_handoff_codec.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/cell/commit_batch_codec.hpp>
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
template <class Id> Id id(unsigned n) {
    Ulid::Bytes bytes{};
    bytes[14] = static_cast<std::byte>((n >> 8) & 255u);
    bytes[15] = static_cast<std::byte>(n & 255u);
    return Id::from_bytes(bytes);
}
ContentId hash(unsigned n) {
    ContentId v;
    v.bytes[31] = static_cast<std::byte>(n);
    return v;
}
TaskKnownResult known() {
    TaskKnownResult v;
    auto& t = v.claim.task;
    t.id = id<TaskId>(1);
    t.stream = {id<TenantId>(2), id<StreamId>(3)};
    t.origin = id<CommandId>(4);
    t.state = TaskState::dispatching;
    t.generation = Generation{5}; t.attempt = Attempt{6};
    t.ready_at = UnixMillis{100}; t.execution_deadline = UnixMillis{900};
    t.ticket = id<TicketId>(7); t.input = {std::byte{0}, std::byte{255}};
    v.claim.generation = t.generation; v.claim.claim_until = UnixMillis{800};
    v.claim.evidence = {Durability::approved_replica_flush, "db-instance", Generation{8}, "0/12"};
    v.intent.claim = {t.id, t.stream, OwnerEpoch{11}, t.generation, t.attempt};
    v.intent.supplier = "supplier"; v.intent.effect_key = "effect";
    v.intent.supplier_supports_idempotency = true;
    auto& c = v.completion;
    c.kind = TaskCompletion::Kind::delivered;
    c.task = t.id; c.stream = t.stream; c.generation = t.generation;
    c.reason = {"reason", std::string("x\0\xff", 3)};
    auto& b = c.result;
    b.identity.key = {t.stream, id<PrincipalId>(9), "task.complete", t.origin};
    b.identity.issuer_generation = Generation{12};
    b.identity.issued_at = UnixMillis{101}; b.identity.admission_until = UnixMillis{200};
    b.identity.authentication = hash(13); b.digest.hash = hash(14);
    b.guard.partition = partition_for(t.stream); b.guard.epoch = v.intent.claim.epoch;
    b.guard.expected = {Sequence{15}, Revision{16}, Revision{17}, Revision{18}};
    b.guard.required_permissions = 19;
    b.now = UnixMillis{300}; b.retain_until = UnixMillis{400};
    b.terminal_state = CommandState::committed; b.result_code = "original";
    b.result = {std::byte{20}}; b.current_state = {std::byte{21}};
    b.facts = {{id<EventId>(22), 1, "original-fact", {std::byte{23}}, id<EventId>(24)}};
    b.acl = {{id<PrincipalId>(25), 26}};
    auto child = t;
    child.id = id<TaskId>(27); child.state = TaskState::ready;
    child.generation = Generation{1}; child.attempt = Attempt{0};
    b.tasks = {child};
    b.outbox = {{id<OutboxId>(28), t.stream, t.origin, OutboxState::pending,
                 t.id, Generation{1}, "effect", {std::byte{29}}}};
    b.reservations = {{id<TicketId>(30), id<PrincipalId>(31), "unit", 32}};
    b.settlements = {{id<TicketId>(33), ReservationState::settled, 34}};
    auto original = encode_task_known_result(v);
    INFO("Original result encode error: " << (original ? "" : original.error().code));
    REQUIRE(original);
    v.journal_record = TaskResultRecord{v.intent.claim, task_result_codec_version,
                                        *original, sha256(*original)};
    v.journal_record->claim.epoch = OwnerEpoch{22};
    v.journal_confirmed = true; v.requires_revalidation = true;
    v.pending_install_confirmation = b;
    auto& fresh = *v.pending_install_confirmation;
    // Revalidation preserves the exact authenticated identity; only current guard
    // and business result metadata below change in the fresh install batch.
    fresh.guard.epoch = OwnerEpoch{33};
    fresh.guard.expected = {Sequence{37}, Revision{38}, Revision{39}, Revision{40}};
    fresh.guard.required_permissions = 41; fresh.now = UnixMillis{700};
    fresh.retain_until = UnixMillis{800}; fresh.result_code = "fresh";
    fresh.result = {std::byte{42}}; fresh.current_state = {std::byte{43}};
    fresh.lifecycle = Lifecycle::archived;
    fresh.facts = {{id<EventId>(44), 2, "fresh-fact", {std::byte{45}}, std::nullopt}};
    fresh.acl = {{id<PrincipalId>(46), 47}};
    fresh.tasks[0].id = id<TaskId>(48); fresh.tasks[0].input = {std::byte{49}};
    fresh.outbox[0].id = id<OutboxId>(50); fresh.outbox[0].payload = {std::byte{51}};
    fresh.reservations = {{id<TicketId>(52), id<PrincipalId>(53), "fresh-unit", 54}};
    fresh.settlements = {{id<TicketId>(55), ReservationState::released, std::nullopt}};
    return v;
}
TaskHandoffSnapshot empty_snapshot() {
    TaskHandoffSnapshot v;
    v.store_namespace = hash(61); v.handoff_id = id<CommandId>(62);
    v.partition = partition_for({id<TenantId>(2), id<StreamId>(3)});
    v.source_epoch = OwnerEpoch{77};
    return v;
}
TaskHandoffSnapshot snapshot() {
    auto v = empty_snapshot();
    v.handoff.collection_error = {std::string("e\0\xff", 3), std::string("m\0\x80", 3)};
    v.handoff.known_results.push_back(known());
    // Overlap and identical duplicate refs are legal, retained without deduplication.
    v.handoff.unresolved_claims.assign(2, v.handoff.known_results[0].intent.claim);
    v.handoff.unresolved_claims[0].epoch = OwnerEpoch{66};
    v.handoff.unresolved_claims.push_back(v.handoff.unresolved_claims[1]);
    return v;
}
void same_ref(const TaskClaimRef& a, const TaskClaimRef& b) {
    CHECK(a.task == b.task); CHECK(a.stream == b.stream); CHECK(a.epoch == b.epoch);
    CHECK(a.generation == b.generation); CHECK(a.attempt == b.attempt);
}
void roundtrip(const TaskHandoffSnapshot& v) {
    auto bytes = encode_task_handoff_snapshot(v);
    INFO("Snapshot encode error: " << (bytes ? "" : bytes.error().code));
    REQUIRE(bytes);
    auto borrowed = encode_task_handoff_snapshot(TaskHandoffSnapshotView{
        v.store_namespace, v.handoff_id, v.partition, v.source_epoch, v.handoff});
    REQUIRE(borrowed);
    CHECK(*borrowed == *bytes);
    auto decoded = decode_task_handoff_snapshot(*bytes);
    INFO("Snapshot decode error: " << (decoded ? "" : decoded.error().code));
    REQUIRE(decoded);
    CHECK(decoded->store_namespace == v.store_namespace); CHECK(decoded->handoff_id == v.handoff_id);
    CHECK(decoded->partition == v.partition); CHECK(decoded->source_epoch == v.source_epoch);
    const auto& a = v.handoff; const auto& b = decoded->handoff;
    CHECK(a.collection_error.code == b.collection_error.code);
    CHECK(a.collection_error.message == b.collection_error.message);
    REQUIRE(a.known_results.size() == b.known_results.size());
    for (std::size_t i = 0; i < a.known_results.size(); ++i) {
        auto original = encode_task_result_recovery_record(a.known_results[i]);
        auto restored = encode_task_result_recovery_record(b.known_results[i]);
        INFO("Original recovery encode error: " << (original ? "" : original.error().code));
        REQUIRE(original);
        INFO("Restored recovery encode error: " << (restored ? "" : restored.error().code));
        REQUIRE(restored);
        CHECK(*original == *restored);
    }
    REQUIRE(a.unresolved_claims.size() == b.unresolved_claims.size());
    for (std::size_t i = 0; i < a.unresolved_claims.size(); ++i)
        same_ref(a.unresolved_claims[i], b.unresolved_claims[i]);
    auto again = encode_task_handoff_snapshot(*decoded);
    INFO("Reencoded snapshot error: " << (again ? "" : again.error().code));
    REQUIRE(again); CHECK(*again == *bytes);
    const auto digest = sha256(std::span<const std::byte>(*bytes).first(bytes->size() - 32));
    CHECK(std::equal(digest.bytes.begin(), digest.bytes.end(), bytes->end() - 32));
}
void put32(std::vector<std::byte>& bytes, std::size_t p, std::uint32_t v) {
    for (int i = 3; i >= 0; --i) { bytes[p + static_cast<std::size_t>(i)] = static_cast<std::byte>(v & 255u); v >>= 8; }
}
std::uint32_t get32(const std::vector<std::byte>& bytes, std::size_t p) {
    std::uint32_t v{};
    for (unsigned i = 0; i < 4; ++i) v = (v << 8) | std::to_integer<unsigned>(bytes[p + i]);
    return v;
}
void resign(std::vector<std::byte>& bytes) {
    const auto digest = sha256(std::span<const std::byte>(bytes).first(bytes.size() - 32));
    std::copy(digest.bytes.begin(), digest.bytes.end(), bytes.end() - 32);
}
struct Layout {
    std::size_t code_length{84}, message_length{};
    std::vector<std::size_t> known_lengths, ref_lengths;
    explicit Layout(const std::vector<std::byte>& bytes) {
        message_length = code_length + 4 + get32(bytes, code_length);
        auto p = message_length + 4 + get32(bytes, message_length);
        for (std::uint32_t i = 0; i < get32(bytes, 76); ++i) {
            known_lengths.push_back(p); p += 4 + get32(bytes, p);
        }
        for (std::uint32_t i = 0; i < get32(bytes, 80); ++i) {
            ref_lengths.push_back(p); p += 4 + get32(bytes, p);
        }
        REQUIRE(p == bytes.size() - 32);
    }
};
} // namespace

TEST_CASE("Handoff snapshot preserves exact original and fresh recovery evidence", "[cell_svc][task_handoff_codec]") {
    roundtrip(snapshot());
    auto value = snapshot();
    value.handoff.known_results[0].journal_confirmed = false;
    value.handoff.known_results[0].requires_revalidation = false;
    roundtrip(value); // flags are preserved evidence, never automatic authorization
    value.handoff.known_results[0].journal_record.reset();
    value.handoff.known_results[0].pending_install_confirmation.reset();
    roundtrip(value);
}

TEST_CASE("Handoff v1 preserves mixed OLYC versions and exact successor evidence", "[cell_svc][task_handoff_codec]") {
    auto value = snapshot();
    auto successor = known();
    const auto& c = successor.journal_record->claim;
    const auto ref = install_candidate_ref(
        TaskResultKey{c.stream, c.task, c.generation, c.attempt},
        *successor.pending_install_confirmation);
    REQUIRE(ref);
    const InstallCandidateRef predecessor{id<CommandId>(901), hash(91)};
    REQUIRE(predecessor != *ref);
    successor.successor_binding = TaskInstallSuccessorBinding{predecessor, *ref};
    value.handoff.known_results.push_back(successor);
    const auto encoded = encode_task_handoff_snapshot(value);
    REQUIRE(encoded);
    CHECK(get32(*encoded, 4) == 1); // Outer OLYHv1 is unchanged.
    const Layout layout(*encoded);
    REQUIRE(layout.known_lengths.size() == 2);
    for (std::size_t i = 0; i < 2; ++i) {
        const auto start = layout.known_lengths[i] + 4;
        CHECK((*encoded)[start + 3] == std::byte{'C'});
        CHECK(get32(*encoded, start + 4) == i + 1);
        const auto expected = encode_task_result_recovery_record(value.handoff.known_results[i]);
        REQUIRE(expected);
        const auto nested = std::span<const std::byte>(*encoded).subspan(start, get32(*encoded, start - 4));
        CHECK(std::equal(nested.begin(), nested.end(), expected->begin(), expected->end()));
    }
    const auto decoded = decode_task_handoff_snapshot(*encoded);
    REQUIRE(decoded);
    REQUIRE(decoded->handoff.known_results.size() == 2);
    CHECK_FALSE(decoded->handoff.known_results[0].successor_binding);
    const auto& restored = decoded->handoff.known_results[1];
    REQUIRE(restored.successor_binding);
    CHECK(restored.successor_binding->predecessor == predecessor);
    CHECK(restored.successor_binding->successor == *ref);
    roundtrip(value);
    // Recomputed outer checksums cannot hide a nested downgrade or changed ref.
    const auto start = layout.known_lengths[1] + 4;
    auto corrupt = *encoded; put32(corrupt, start + 4, 1); resign(corrupt);
    CHECK_FALSE(decode_task_handoff_snapshot(corrupt));
    corrupt = *encoded;
    const auto trailer = start + get32(corrupt, start - 4) - 96;
    corrupt[trailer + 64] ^= std::byte{1}; resign(corrupt);
    CHECK_FALSE(decode_task_handoff_snapshot(corrupt));
    corrupt = *encoded;
    corrupt[trailer - 1] = std::byte{2}; resign(corrupt); // Invalid v2 requires_revalidation flag.
    CHECK_FALSE(decode_task_handoff_snapshot(corrupt));
}

TEST_CASE("Handoff snapshot supports empty and unresolved-only transfers", "[cell_svc][task_handoff_codec]") {
    roundtrip(empty_snapshot());
    auto value = snapshot(); value.handoff.known_results.clear(); roundtrip(value);
    value.handoff.collection_error.code.assign(max_task_handoff_error_code_bytes, 'c');
    value.handoff.collection_error.message.assign(max_task_handoff_error_message_bytes, 'm');
    roundtrip(value);
}

TEST_CASE("Handoff snapshot enforces complete count and error bounds without consuming input", "[cell_svc][task_handoff_codec]") {
    auto value = snapshot();
    value.handoff.known_results.resize(max_task_handoff_known_results, value.handoff.known_results[0]);
    value.handoff.unresolved_claims.resize(max_task_handoff_unresolved_claims, value.handoff.unresolved_claims[0]);
    roundtrip(value);
    auto before = encode_task_result_recovery_record(value.handoff.known_results[0]); REQUIRE(before);
    value.handoff.known_results.push_back(value.handoff.known_results[0]);
    CHECK_FALSE(encode_task_handoff_snapshot(value));
    CHECK(value.handoff.known_results.size() == max_task_handoff_known_results + 1);
    value.handoff.known_results.pop_back();
    value.handoff.unresolved_claims.push_back(value.handoff.unresolved_claims[0]);
    CHECK_FALSE(encode_task_handoff_snapshot(value)); value.handoff.unresolved_claims.pop_back();
    value.handoff.collection_error.code.assign(max_task_handoff_error_code_bytes + 1, 'c');
    CHECK_FALSE(encode_task_handoff_snapshot(value)); value.handoff.collection_error.code.clear();
    value.handoff.collection_error.message.assign(max_task_handoff_error_message_bytes + 1, 'm');
    CHECK_FALSE(encode_task_handoff_snapshot(value));
    auto after = encode_task_result_recovery_record(value.handoff.known_results[0]); REQUIRE(after);
    CHECK(*before == *after);
}

TEST_CASE("Handoff snapshot rejects representable entries exceeding aggregate cap before framing", "[cell_svc][task_handoff_codec]") {
    auto value = empty_snapshot();
    auto item = known(); item.journal_record.reset(); item.pending_install_confirmation.reset();
    item.claim.task.input.resize(14 * 1024 * 1024, std::byte{7});
    value.handoff.known_results.assign(5, item);
    auto measured = measure_task_result_recovery_record(item); REQUIRE(measured);
    CHECK(*measured < max_task_result_payload_bytes);
    auto encoded = encode_task_handoff_snapshot(value);
    REQUIRE_FALSE(encoded); CHECK(encoded.error().code == "cell_svc.task_handoff_too_large");
    CHECK(value.handoff.known_results.size() == 5);
    CHECK(value.handoff.known_results.back().claim.task.input.size() == 14 * 1024 * 1024);
    std::vector<std::byte> oversized(max_task_handoff_snapshot_bytes + 1);
    CHECK_FALSE(decode_task_handoff_snapshot(oversized));
}

TEST_CASE("Handoff snapshot rejects invalid scope without requiring matching historical epochs", "[cell_svc][task_handoff_codec]") {
    auto good = snapshot();
    const auto reject = [&](TaskHandoffSnapshot value) { CHECK_FALSE(encode_task_handoff_snapshot(value)); };
    auto v = good; v.store_namespace = ContentId{}; reject(v);
    v = good; v.handoff_id = CommandId{}; reject(v);
    v = good; v.partition = PartitionId{virtual_partition_count}; reject(v);
    v = good; v.source_epoch = OwnerEpoch{0}; reject(v);
    v = good; v.source_epoch = OwnerEpoch{-1}; reject(v);
    v = good; v.partition = PartitionId{(good.partition.value + 1) % virtual_partition_count}; reject(v);
    for (int field = 0; field < 6; ++field) {
        v = good; auto& r = v.handoff.unresolved_claims[0];
        if (field == 0) r.task = TaskId{};
        if (field == 1) r.stream.tenant = TenantId{};
        if (field == 2) r.stream.stream = StreamId{};
        if (field == 3) r.epoch = OwnerEpoch{0};
        if (field == 4) r.generation = Generation{0};
        if (field == 5) r.attempt = Attempt{-1};
        reject(v);
    }
    v = good; v.source_epoch = OwnerEpoch{1}; roundtrip(v);
    v = good; v.handoff.unresolved_claims[0].attempt = Attempt{0}; roundtrip(v);
}

TEST_CASE("Handoff checksum covers every scope header payload and checksum byte", "[cell_svc][task_handoff_codec]") {
    auto encoded = encode_task_handoff_snapshot(snapshot());
    INFO("Snapshot encode error: " << (encoded ? "" : encoded.error().code));
    REQUIRE(encoded);
    const Layout layout(*encoded);
    const std::array<std::size_t, 9> positions{
        16, 48, 64, 75, layout.code_length + 4, layout.message_length + 4,
        layout.known_lengths[0] + 4 + 16, layout.ref_lengths[0] + 4, encoded->size() - 1};
    for (const auto position : positions) {
        auto corrupted = *encoded; corrupted[position] ^= std::byte{1};
        CHECK_FALSE(decode_task_handoff_snapshot(corrupted));
    }
}

TEST_CASE("Handoff snapshot rejects truncation trailing bytes versions and hostile lengths", "[cell_svc][task_handoff_codec]") {
    auto encoded = encode_task_handoff_snapshot(snapshot());
    INFO("Snapshot encode error: " << (encoded ? "" : encoded.error().code));
    REQUIRE(encoded);
    const Layout layout(*encoded);
    for (std::size_t n = 0; n < encoded->size(); ++n)
        CHECK_FALSE(decode_task_handoff_snapshot(std::span<const std::byte>(*encoded).first(n)));
    for (auto n : {std::uint32_t{0}, std::numeric_limits<std::uint32_t>::max()}) {
        std::vector<std::size_t> positions{4, 8, 12, 76, 80, layout.code_length, layout.message_length};
        positions.insert(positions.end(), layout.known_lengths.begin(), layout.known_lengths.end());
        positions.insert(positions.end(), layout.ref_lengths.begin(), layout.ref_lengths.end());
        for (const auto p : positions) {
            auto corrupted = *encoded; put32(corrupted, p, n); resign(corrupted);
            // Zero counts/error strings can only be accepted if their framing still matches.
            // This nonempty fixture leaves bytes behind, so all these mutations fail.
            CHECK_FALSE(decode_task_handoff_snapshot(corrupted));
        }
    }
    // Valid-checksum hostile bounds must be rejected by structural preflight.
    for (const auto [position, count] : {
             std::pair<std::size_t, std::uint32_t>{76, 65}, {80, 193},
             {layout.known_lengths[0], static_cast<std::uint32_t>(max_task_result_recovery_record_bytes + 1)},
             {layout.ref_lengths[0], 71}, {layout.ref_lengths[0], 73},
             {layout.code_length, 129}, {layout.message_length, 1025}}) {
        auto corrupted = *encoded; put32(corrupted, position, count); resign(corrupted);
        CHECK_FALSE(decode_task_handoff_snapshot(corrupted));
    }
    auto trailing = *encoded; trailing.insert(trailing.end() - 32, std::byte{0});
    put32(trailing, 12, static_cast<std::uint32_t>(trailing.size())); resign(trailing);
    CHECK_FALSE(decode_task_handoff_snapshot(trailing));
    auto corrupt_magic = *encoded; corrupt_magic[0] = std::byte{'X'}; resign(corrupt_magic);
    CHECK_FALSE(decode_task_handoff_snapshot(corrupt_magic));
}

TEST_CASE("Handoff snapshot validates all nested structures and partition scope", "[cell_svc][task_handoff_codec]") {
    auto value = snapshot(); value.handoff.known_results.push_back(value.handoff.known_results[0]);
    auto encoded = encode_task_handoff_snapshot(value);
    INFO("Snapshot encode error: " << (encoded ? "" : encoded.error().code));
    REQUIRE(encoded);
    const Layout layout(*encoded);
    auto corrupt = *encoded;
    const auto last = layout.known_lengths.back();
    corrupt[last + 4 + get32(corrupt, last) - 1] = std::byte{2}; // final nested bool
    resign(corrupt); CHECK_FALSE(decode_task_handoff_snapshot(corrupt));
    corrupt = *encoded;
    put32(corrupt, 64, (value.partition.value + 1) % virtual_partition_count); resign(corrupt);
    CHECK_FALSE(decode_task_handoff_snapshot(corrupt));
    // Full unresolved identities/counters are validated even with a valid checksum.
    const auto ref = layout.ref_lengths[0] + 4;
    for (const auto offset : {std::size_t{0}, std::size_t{16}, std::size_t{32}}) {
        corrupt = *encoded;
        std::fill_n(corrupt.begin() + ref + offset, 16, std::byte{0}); resign(corrupt);
        CHECK_FALSE(decode_task_handoff_snapshot(corrupt));
    }
    for (const auto offset : {std::size_t{48}, std::size_t{56}}) {
        corrupt = *encoded;
        std::fill_n(corrupt.begin() + ref + offset, 8, std::byte{0}); resign(corrupt);
        CHECK_FALSE(decode_task_handoff_snapshot(corrupt));
    }
    corrupt = *encoded;
    std::fill_n(corrupt.begin() + ref + 64, 8, std::byte{255}); resign(corrupt);
    CHECK_FALSE(decode_task_handoff_snapshot(corrupt));
    // Known-only scope must also be bound; no unresolved ref may mask the check.
    value.handoff.unresolved_claims.clear();
    encoded = encode_task_handoff_snapshot(value);
    INFO("Known-only snapshot encode error: " << (encoded ? "" : encoded.error().code));
    REQUIRE(encoded);
    corrupt = *encoded;
    put32(corrupt, 64, (value.partition.value + 1) % virtual_partition_count); resign(corrupt);
    CHECK_FALSE(decode_task_handoff_snapshot(corrupt));
    // Nil scope remains invalid even with a recomputed, valid checksum.
    for (const auto range : {std::pair<std::size_t, std::size_t>{16, 32}, {48, 16}, {68, 8}}) {
        corrupt = *encoded;
        std::fill_n(corrupt.begin() + range.first, range.second, std::byte{0}); resign(corrupt);
        CHECK_FALSE(decode_task_handoff_snapshot(corrupt));
    }
}
