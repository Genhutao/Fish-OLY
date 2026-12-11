#include <oly/cell/store.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <limits>
#include <map>
#include <type_traits>

using namespace oly;
using namespace oly::cell;

namespace {
template <typename Id>
Id id(std::uint32_t suffix) {
    Ulid::Bytes bytes{};
    bytes[0] = std::byte{0x12}; // Same routing-prefix material, different full identities.
    bytes[13] = static_cast<std::byte>((suffix >> 16) & 0xffu);
    bytes[14] = static_cast<std::byte>((suffix >> 8) & 0xffu);
    bytes[15] = static_cast<std::byte>(suffix & 0xffu);
    return Id::from_bytes(bytes);
}
StreamKey stream() { return {id<TenantId>(1), id<StreamId>(2)}; }
CommitGuard guard() { return {partition_for(stream()), OwnerEpoch{7}, {Sequence{3}, Revision{4}, Revision{5}, Revision{6}}, 2}; }
AuthoritySnapshot authority() {
    return {{partition_for(stream()), id<CellId>(3), OwnerEpoch{7}, PartitionPhase::active},
            guard().expected, Lifecycle::active, 2};
}
Receipt receipt(CommandState state) {
    Receipt result;
    result.identity.key = {stream(), id<PrincipalId>(3), "message.send", id<CommandId>(4)};
    result.identity.admission_until = UnixMillis{200};
    result.accepted_at = UnixMillis{100};
    result.state = state;
    if (is_terminal(state)) {
        result.terminal_at = UnixMillis{150};
        result.retain_until = UnixMillis{300};
    }
    return result;
}
CommitBatch batch() {
    CommitBatch result;
    result.identity = receipt(CommandState::accepted).identity;
    result.identity.issuer_generation = Generation{1};
    result.identity.issued_at = UnixMillis{50};
    result.identity.authentication.bytes[0] = std::byte{1};
    result.digest.hash.bytes[0] = std::byte{2};
    result.guard = guard();
    result.now = UnixMillis{500}; // Accepted work can commit after identity expiration.
    result.retain_until = UnixMillis{1000};
    result.facts.push_back({id<EventId>(7), 1, "message.sent", {std::byte{42}}, {}});
    return result;
}
} // namespace

static_assert(!std::is_convertible_v<TenantId, StreamId>);
static_assert(!std::is_convertible_v<StreamId, SessionId>);
static_assert(!std::is_convertible_v<OwnerEpoch, Revision>);
static_assert(!std::is_convertible_v<Sequence, std::int64_t>);
static_assert(!std::is_convertible_v<TaskId, CommandId>);

TEST_CASE("Cell complete IDs retain same-prefix and tenant distinctions", "[cell][contract][id]") {
    const auto first = id<StreamId>(1);
    const auto second = id<StreamId>(2);
    REQUIRE(first.key() == second.key());
    REQUIRE(first != second);
    REQUIRE((StreamKey{id<TenantId>(1), first} != StreamKey{id<TenantId>(2), first}));

    // More complete keys than virtual partitions MUST collide; routing is not identity.
    std::map<std::uint32_t, StreamKey> routed;
    bool collision = false;
    for (std::uint32_t i = 1; i <= virtual_partition_count + 1; ++i) {
        const StreamKey key{id<TenantId>(1), id<StreamId>(i)};
        const auto partition = partition_for(key);
        REQUIRE(partition.value < virtual_partition_count);
        const auto [existing, inserted] = routed.emplace(partition.value, key);
        if (!inserted) {
            REQUIRE(existing->second != key);
            collision = true;
            break;
        }
    }
    REQUIRE(collision);
    REQUIRE(partition_mapping_version == 1);
    REQUIRE(virtual_partition_count == 65536);
}

TEST_CASE("Cell authority rejects stale owner, sealed partition, ACL and state races", "[cell][contract][commit]") {
    const auto expected = guard();
    REQUIRE(validate_guard(stream(), expected, authority()));
    SECTION("epoch") {
        auto changed = authority();
        changed.owner.epoch = OwnerEpoch{8};
        REQUIRE(validate_guard(stream(), expected, changed).error().code == "cell.stale_owner");
    }
    SECTION("seal") {
        auto changed = authority();
        changed.owner.phase = PartitionPhase::sealed;
        REQUIRE_FALSE(validate_guard(stream(), expected, changed));
    }
    SECTION("version") {
        for (int field = 0; field < 4; ++field) {
            auto changed = authority();
            if (field == 0) changed.version.head = Sequence{4};
            if (field == 1) changed.version.state = Revision{5};
            if (field == 2) changed.version.policy = Revision{6};
            if (field == 3) changed.version.acl = Revision{7};
            REQUIRE(validate_guard(stream(), expected, changed).error().code == "cell.version_conflict");
        }
    }
    SECTION("permission revocation") {
        auto changed = authority();
        changed.permissions = 0;
        REQUIRE(validate_guard(stream(), expected, changed).error().code == "cell.permission_denied");
    }
    SECTION("frozen") {
        auto changed = authority();
        changed.lifecycle = Lifecycle::frozen;
        REQUIRE(validate_guard(stream(), expected, changed).error().code == "cell.lifecycle_denied");
    }
    SECTION("wrong partition") {
        auto changed = expected;
        changed.partition = PartitionId{(changed.partition.value + 1) % virtual_partition_count};
        REQUIRE(validate_guard(stream(), changed, authority()).error().code == "cell.wrong_partition");
    }
}

TEST_CASE("Cell sequence allocation cannot wrap PostgreSQL bigint", "[cell][contract][commit]") {
    const auto maximum = std::numeric_limits<std::int64_t>::max();
    REQUIRE(advance(Sequence{0}, 2)->value == 2);
    REQUIRE(advance(Sequence{maximum}, 0)->value == maximum);
    REQUIRE_FALSE(advance(Sequence{maximum}, 1));
    REQUIRE_FALSE(advance(Sequence{-1}, 0));
    REQUIRE_FALSE(advance(Sequence{0}, std::numeric_limits<std::uint64_t>::max()));
}

TEST_CASE("Cell accepted work and unknown evidence survive identity expiry", "[cell][contract][receipt]") {
    for (const auto state : {CommandState::accepted, CommandState::running}) {
        auto pending = receipt(state);
        pending.retain_until = UnixMillis{250}; // Even malformed early-retention metadata cannot collect work.
        REQUIRE_FALSE(may_collect(pending, UnixMillis{1000000}, {}));
    }
    auto terminal = receipt(CommandState::committed);
    REQUIRE_FALSE(may_collect(terminal, UnixMillis{299}, {}));
    REQUIRE(may_collect(terminal, UnixMillis{300}, {}));
    terminal.reconciliation_pending = true;
    REQUIRE_FALSE(may_collect(terminal, UnixMillis{1000000}, {}));
    terminal.reconciliation_pending = false;
    terminal.identity.admission_until = UnixMillis{1000001};
    REQUIRE_FALSE(may_collect(terminal, UnixMillis{1000000}, {}));
    terminal.identity.admission_until = UnixMillis{200};
    for (const auto blockers : {RetentionBlockers{true, false, false, false, false},
                               RetentionBlockers{false, true, false, false, false},
                               RetentionBlockers{false, false, true, false, false},
                               RetentionBlockers{false, false, false, true, false},
                               RetentionBlockers{false, false, false, false, true}}) {
        REQUIRE_FALSE(may_collect(terminal, UnixMillis{1000000}, blockers));
    }
    const WriteOutcome outcome = UnknownCommit{terminal.identity.key, err("connection_lost")};
    REQUIRE(std::holds_alternative<UnknownCommit>(outcome));
    REQUIRE_FALSE(std::holds_alternative<NotCommitted>(outcome));
}

TEST_CASE("Cell retry binds original digest and absolute identity window", "[cell][contract][receipt]") {
    auto existing = receipt(CommandState::committed);
    existing.digest.hash.bytes[0] = std::byte{1};
    REQUIRE(validate_retry(existing, existing.identity, existing.digest));
    auto changed_digest = existing.digest;
    changed_digest.hash.bytes[31] ^= std::byte{1};
    REQUIRE(validate_retry(existing, existing.identity, changed_digest).error().code == "cell.identity_conflict");
    auto changed_identity = existing.identity;
    changed_identity.admission_until = UnixMillis{100000};
    REQUIRE_FALSE(validate_retry(existing, changed_identity, existing.digest));
    changed_identity = existing.identity;
    changed_identity.key.principal = id<PrincipalId>(99);
    REQUIRE_FALSE(validate_retry(existing, changed_identity, existing.digest));
    existing.state = CommandState::running;
    // Binding of pending work has no expiry/retention timer that could turn it into new work.
    REQUIRE(validate_retry(existing, existing.identity, existing.digest));
}

TEST_CASE("Cell state algebra never reopens terminal commands or blindly retries dispatch", "[cell][contract][task]") {
    REQUIRE(legal_transition(CommandState::accepted, CommandState::running));
    REQUIRE(legal_transition(CommandState::running, CommandState::committed));
    REQUIRE_FALSE(legal_transition(CommandState::committed, CommandState::cancelled));
    REQUIRE_FALSE(legal_transition(CommandState::failed, CommandState::running));
    REQUIRE_FALSE(legal_transition(CommandState::running, CommandState::accepted));
    REQUIRE(legal_transition(TaskState::dispatching, TaskState::unknown));
    REQUIRE(legal_transition(TaskState::unknown, TaskState::result));
    REQUIRE_FALSE(legal_transition(TaskState::dispatching, TaskState::ready));
    REQUIRE_FALSE(legal_transition(TaskState::unknown, TaskState::ready));
    REQUIRE_FALSE(legal_transition(TaskState::unknown, TaskState::claimed));
    REQUIRE_FALSE(legal_transition(TaskState::terminal, TaskState::ready));
}

TEST_CASE("Cell bounded candidate validation rejects duplicate facts and unaccounted usage", "[cell][contract][batch]") {
    auto candidate = batch();
    REQUIRE(validate_batch(candidate)); // now > identity deadline is valid for accepted work.
    SECTION("duplicate event") {
        candidate.facts.push_back(candidate.facts.front());
        REQUIRE(validate_batch(candidate).error().code == "cell.invalid_fact");
    }
    SECTION("cross tenant task") {
        TaskRecord task;
        task.id = id<TaskId>(1);
        task.stream = {id<TenantId>(99), stream().stream};
        task.origin = candidate.identity.key.command;
        candidate.tasks.push_back(task);
        REQUIRE(validate_batch(candidate).error().code == "cell.invalid_task");
    }
    SECTION("unknown usage") {
        candidate.settlements.push_back({id<TicketId>(1), ReservationState::settled, {}});
        REQUIRE(validate_batch(candidate).error().code == "cell.invalid_settlement");
    }
    SECTION("failure cannot append facts") {
        candidate.terminal_state = CommandState::failed;
        REQUIRE(validate_batch(candidate).error().code == "cell.noncommit_has_mutations");
    }
    SECTION("bounded facts") {
        candidate.facts.resize(max_commit_facts + 1);
        REQUIRE(validate_batch(candidate).error().code == "cell.commit_too_large");
    }
    SECTION("bounded payload") {
        candidate.current_state.resize(max_commit_bytes + 1);
        REQUIRE(validate_batch(candidate).error().code == "cell.commit_too_large");
    }
}
