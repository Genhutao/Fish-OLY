#include <oly/app/task_handoff_spool.hpp>
#include <oly/cell/commit_batch_codec.hpp>
#include <oly/cell_svc/task_result_codec.hpp>
#include <oly/core/hash.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace oly;
using namespace oly::cell;
using namespace oly::cell_svc;
using namespace oly::app;

namespace {
using Spool = TaskHandoffSpool;
constexpr auto tags = "[app][task_handoff_spool]";
static_assert(!std::is_copy_constructible_v<Spool>);
static_assert(std::is_nothrow_move_constructible_v<Spool>);

template <class Id> Id identity(unsigned n) {
    Ulid::Bytes bytes{};
    bytes[14] = static_cast<std::byte>((n >> 8) & 255u);
    bytes[15] = static_cast<std::byte>(n & 255u);
    return Id::from_bytes(bytes);
}
ContentId store_id(unsigned n = 7) {
    ContentId id;
    id.bytes[31] = static_cast<std::byte>(n);
    return id;
}
TaskHandoffSnapshot snapshot(unsigned n = 1) {
    TaskHandoffSnapshot value;
    value.store_namespace = store_id();
    value.handoff_id = identity<CommandId>(n);
    const StreamKey stream{identity<TenantId>(2), identity<StreamId>(3)};
    value.partition = partition_for(stream);
    value.source_epoch = OwnerEpoch{71};
    value.handoff.collection_error = {"retain", std::string("binary\0evidence", 15)};
    value.handoff.unresolved_claims = {{identity<TaskId>(4), stream, OwnerEpoch{11}, Generation{6}, Attempt{2}}};
    return value;
}
TaskHandoffSnapshot successor_snapshot() {
    auto value = snapshot();
    TaskKnownResult known;
    known.intent.claim = value.handoff.unresolved_claims.front();
    known.intent.supplier = "supplier"; known.intent.effect_key = std::string("effect\0key", 10);
    known.intent.supplier_supports_idempotency = true;
    auto& task = known.claim.task;
    task.id = known.intent.claim.task; task.stream = known.intent.claim.stream;
    task.origin = identity<CommandId>(80); task.state = TaskState::dispatching;
    task.generation = known.intent.claim.generation; task.attempt = known.intent.claim.attempt;
    task.ready_at = UnixMillis{10}; task.input = {std::byte{0}, std::byte{255}};
    known.claim.generation = task.generation; known.claim.claim_until = UnixMillis{100};
    auto& completion = known.completion;
    completion.kind = TaskCompletion::Kind::delivered;
    completion.task = task.id; completion.stream = task.stream; completion.generation = task.generation;
    completion.reason = {"original", std::string("opaque\0result", 13)};
    auto& batch = completion.result;
    batch.identity.key = {task.stream, identity<PrincipalId>(81), "task.complete", task.origin};
    batch.identity.issuer_generation = Generation{1};
    batch.identity.issued_at = UnixMillis{1}; batch.identity.admission_until = UnixMillis{200};
    batch.identity.authentication = store_id(82); batch.digest.hash = store_id(83);
    batch.guard.partition = value.partition; batch.guard.epoch = known.intent.claim.epoch;
    batch.guard.expected = {Sequence{1}, Revision{2}, Revision{3}, Revision{4}};
    batch.now = UnixMillis{20}; batch.retain_until = UnixMillis{300};
    batch.terminal_state = CommandState::committed; batch.result_code = "original";
    batch.result = {std::byte{84}}; batch.current_state = {std::byte{85}};
    auto original = encode_task_known_result(known); REQUIRE(original);
    known.journal_record = TaskResultRecord{known.intent.claim, task_result_codec_version,
                                          *original, sha256(*original)};
    known.journal_record->claim.epoch = OwnerEpoch{22};
    known.journal_confirmed = true; known.requires_revalidation = true;
    known.pending_install_confirmation = batch;
    auto& fresh = *known.pending_install_confirmation;
    fresh.guard.epoch = OwnerEpoch{33};
    fresh.guard.expected = {Sequence{101}, Revision{102}, Revision{103}, Revision{104}};
    fresh.now = UnixMillis{40}; fresh.retain_until = UnixMillis{400};
    fresh.result_code = std::string("fresh\0code", 10);
    fresh.result = {std::byte{0}, std::byte{255}, std::byte{128}};
    fresh.lifecycle = Lifecycle::archived; fresh.current_state = {std::byte{86}};
    fresh.facts = {{identity<EventId>(87), 2, "fresh", {std::byte{88}}, std::nullopt}};
    fresh.acl = {{identity<PrincipalId>(89), 7}};
    auto child = task; child.id = identity<TaskId>(90); child.state = TaskState::ready;
    child.generation = Generation{1}; child.attempt = Attempt{0}; fresh.tasks = {child};
    fresh.outbox = {{identity<OutboxId>(91), task.stream, task.origin, OutboxState::pending,
                     task.id, Generation{1}, "fresh-effect", {std::byte{92}}}};
    fresh.reservations = {{identity<TicketId>(93), identity<PrincipalId>(94), "unit", 95}};
    fresh.settlements = {{identity<TicketId>(96), ReservationState::released, std::nullopt}};
    const auto& c = known.journal_record->claim;
    const auto successor = install_candidate_ref(TaskResultKey{c.stream, c.task, c.generation, c.attempt}, fresh);
    REQUIRE(successor);
    const InstallCandidateRef predecessor{identity<CommandId>(97), store_id(98)};
    REQUIRE(predecessor != *successor);
    known.successor_binding = TaskInstallSuccessorBinding{predecessor, *successor};
    value.handoff.known_results.push_back(std::move(known));
    return value;
}
void same_binding(const TaskHandoffSnapshot& expected, const TaskHandoffSnapshot& restored) {
    CHECK(restored.handoff_id == expected.handoff_id);
    REQUIRE(expected.handoff.known_results.size() == 1);
    REQUIRE(restored.handoff.known_results.size() == 1);
    const auto& original = expected.handoff.known_results.front();
    const auto& known = restored.handoff.known_results.front();
    REQUIRE(original.successor_binding); REQUIRE(known.successor_binding);
    CHECK(known.successor_binding->predecessor == original.successor_binding->predecessor);
    CHECK(known.successor_binding->successor == original.successor_binding->successor);
    const auto before = encode_task_result_recovery_record(original); REQUIRE(before);
    const auto after = encode_task_result_recovery_record(known); REQUIRE(after);
    CHECK((*after)[7] == std::byte{2});
    CHECK(*after == *before);
}
struct Directory {
    std::filesystem::path path;
    Directory() {
        UlidFactory ids;
        auto name = std::filesystem::path(u8"oly-交接-");
        name += ids.next().str();
        path = std::filesystem::temp_directory_path() / name;
        REQUIRE(std::filesystem::create_directory(path));
    }
    ~Directory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored); // test-owned evidence only
    }
    Spool::Options options() const {
        Spool::Options out;
        out.directory = path;
        out.store_namespace = store_id();
        out.partition = snapshot().partition;
        return out;
    }
};
std::filesystem::path committed(const Directory& dir, unsigned n = 1) {
    return dir.path / (identity<CommandId>(n).str() + ".pending");
}
std::filesystem::path temporary(const Directory& dir, unsigned n = 1) {
    return dir.path / (identity<CommandId>(n).str() + "." + identity<CommandId>(99).str() + ".tmp");
}
void write_bytes(const std::filesystem::path& path, const std::vector<std::byte>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(out.good());
    out.close();
    REQUIRE_FALSE(out.fail());
}
std::vector<std::byte> read_bytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    REQUIRE(in.is_open());
    const auto size = in.tellg(); REQUIRE(size >= 0);
    REQUIRE(static_cast<std::uintmax_t>(size) <= max_task_handoff_snapshot_bytes);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(in.good());
    return bytes;
}
std::vector<std::byte> encoded(const TaskHandoffSnapshot& value) {
    auto result = encode_task_handoff_snapshot(value);
    REQUIRE(result);
    return std::move(*result);
}
std::size_t files(const Directory& dir) {
    std::size_t count{};
    for (const auto& entry : std::filesystem::directory_iterator(dir.path)) {
        if (entry.path().filename() != ".oly-handoff.lock") ++count;
    }
    return count;
}
} // namespace

TEST_CASE("Handoff spool preserves immutable successor evidence across close and reopen", tags) {
    Directory dir;
    auto value = successor_snapshot();
    const auto before = encoded(value);
    {
        auto opened = Spool::open(dir.options()); REQUIRE(opened);
        auto result = (*opened)->publish(value); REQUIRE(result);
        CHECK(result->state == Spool::PublicationState::confirmed);
        CHECK_FALSE(result->replayed);
        auto replay = (*opened)->publish(value); REQUIRE(replay); CHECK(replay->replayed);
        CHECK(encoded(value) == before);
        CHECK(read_bytes(committed(dir)) == before);
        CHECK(files(dir) == 1);
    }
    auto reopened = Spool::open(dir.options()); REQUIRE(reopened);
    auto ids = (*reopened)->scan(); REQUIRE(ids); REQUIRE(ids->size() == 1);
    CHECK(ids->front() == value.handoff_id);
    auto restored = (*reopened)->read(ids->front()); REQUIRE(restored);
    CHECK(encoded(*restored) == before);
    same_binding(value, *restored);
    CHECK(restored->source_epoch == OwnerEpoch{71});
    REQUIRE(restored->handoff.unresolved_claims.size() == 1);
    CHECK(restored->handoff.unresolved_claims[0].epoch == OwnerEpoch{11});
    auto missing = (*reopened)->read(identity<CommandId>(999));
    REQUIRE_FALSE(missing); CHECK(missing.error().code == "app.task_handoff_spool.not_found");
}

TEST_CASE("Handoff spool accepts a borrowed immutable stop-report view", tags) {
    Directory dir;
    const auto value = snapshot();
    const auto before = encoded(value);
    const TaskHandoffSnapshotView view{value.store_namespace, value.handoff_id, value.partition,
                                       value.source_epoch, value.handoff};
    auto opened = Spool::open(dir.options()); REQUIRE(opened);
    auto result = (*opened)->publish(view); REQUIRE(result); CHECK_FALSE(result->replayed);
    auto replay = (*opened)->publish(value); REQUIRE(replay); CHECK(replay->replayed);
    auto restored = (*opened)->read(value.handoff_id); REQUIRE(restored);
    CHECK(encoded(*restored) == before); CHECK(encoded(value) == before);
}

TEST_CASE("Handoff spool refuses ID conflict and namespace or partition mixing", tags) {
    Directory dir;
    auto opened = Spool::open(dir.options()); REQUIRE(opened);
    const auto value = snapshot();
    REQUIRE((*opened)->publish(value));
    auto changed = value; changed.source_epoch = OwnerEpoch{72};
    const auto changed_before = encoded(changed);
    auto conflict = (*opened)->publish(changed); REQUIRE_FALSE(conflict);
    CHECK(conflict.error().code == "app.task_handoff_spool.conflict");
    CHECK(encoded(changed) == changed_before);
    auto restored = (*opened)->read(value.handoff_id); REQUIRE(restored);
    CHECK(encoded(*restored) == encoded(value));
    auto alien = snapshot(2); alien.store_namespace = store_id(8);
    auto scope = (*opened)->publish(alien); REQUIRE_FALSE(scope);
    CHECK(scope.error().code == "app.task_handoff_spool.scope");
    alien = snapshot(2); alien.partition = PartitionId{(alien.partition.value + 1) % virtual_partition_count};
    scope = (*opened)->publish(alien); REQUIRE_FALSE(scope);
    CHECK(scope.error().code == "app.task_handoff_spool.scope");
    CHECK(files(dir) == 1);
}

TEST_CASE("Handoff spool uses exclusive lifetime locks and releases failed opens", tags) {
    Directory dir;
    auto first = Spool::open(dir.options()); REQUIRE(first);
    auto second = Spool::open(dir.options()); CHECK_FALSE(second);
    auto owner = std::move(*first);
    Spool moved(std::move(*owner));
    auto while_moved = Spool::open(dir.options()); CHECK_FALSE(while_moved);
    // The moved-from object no longer has access or lock ownership.
    CHECK_FALSE(owner->scan());
    Directory other;
    auto other_owner = Spool::open(other.options()); REQUIRE(other_owner);
    **other_owner = std::move(moved); // releases other directory's lifetime lock
    auto released = Spool::open(other.options()); REQUIRE(released);
    auto still_locked = Spool::open(dir.options()); CHECK_FALSE(still_locked);
    other_owner->reset();
    auto again = Spool::open(dir.options()); REQUIRE(again);
}

TEST_CASE("Handoff spool keyset pages use complete numeric ULIDs", tags) {
    Directory dir;
    auto opened = Spool::open(dir.options()); REQUIRE(opened);
    for (auto n : {1024u, 1u, 256u, 2u}) REQUIRE((*opened)->publish(snapshot(n)));
    const std::vector<CommandId> expected{identity<CommandId>(1), identity<CommandId>(2),
                                           identity<CommandId>(256), identity<CommandId>(1024)};
    REQUIRE(std::is_sorted(expected.begin(), expected.end()));
    auto first = (*opened)->scan({}, 2); REQUIRE(first); REQUIRE(first->size() == 2);
    CAPTURE((*first)[0].str(), (*first)[1].str(), expected[0].str(), expected[1].str());
    CHECK((*first)[0] == expected[0]); CHECK((*first)[1] == expected[1]);
    auto second = (*opened)->scan(first->back(), 2); REQUIRE(second); REQUIRE(second->size() == 2);
    CAPTURE((*second)[0].str(), (*second)[1].str(), expected[2].str(), expected[3].str());
    CHECK((*second)[0] == expected[2]); CHECK((*second)[1] == expected[3]);
    auto done = (*opened)->scan(second->back(), 2); REQUIRE(done); CHECK(done->empty());
    auto oversized = (*opened)->scan({}, std::numeric_limits<std::size_t>::max());
    REQUIRE(oversized); CHECK(*oversized == expected);
    std::vector<CommandId> paged;
    std::optional<CommandId> cursor;
    for (std::size_t page = 0; page <= expected.size(); ++page) {
        auto next = (*opened)->scan(cursor, 1); REQUIRE(next);
        if (next->empty()) break;
        REQUIRE(next->size() == 1);
        if (cursor) CHECK(next->front() > *cursor);
        paged.push_back(next->front());
        cursor = next->front();
    }
    CHECK(paged == expected); // each ID exactly once, in cursor order
    CHECK_FALSE((*opened)->scan({}, 0));
}

TEST_CASE("Handoff spool bounds staging and counts orphan temps without replay", tags) {
    Directory dir;
    const auto value = snapshot();
    const auto bytes = encoded(value);
    write_bytes(temporary(dir), bytes);
    auto options = dir.options(); options.max_files = 2;
    options.max_total_bytes = bytes.size() * 2;
    auto opened = Spool::open(options); REQUIRE(opened);
    auto ids = (*opened)->scan(); REQUIRE(ids); CHECK(ids->empty());
#ifdef _WIN32
    auto first = (*opened)->publish(value); REQUIRE(first);
    CHECK(files(dir) == 2);
#else
    auto first = (*opened)->publish(value); REQUIRE_FALSE(first);
    CHECK(first.error().code == "app.task_handoff_spool.capacity");
    CHECK(files(dir) == 1);
#endif
    auto next = (*opened)->publish(snapshot(2)); REQUIRE_FALSE(next);
    CHECK(next.error().code == "app.task_handoff_spool.capacity");
    CHECK(std::filesystem::exists(temporary(dir)));
}

TEST_CASE("Handoff spool rejects insufficient byte capacity before staging", tags) {
    Directory dir;
    const auto value = snapshot();
    auto options = dir.options(); options.max_total_bytes = encoded(value).size() - 1;
    auto opened = Spool::open(options); REQUIRE(opened);
    auto result = (*opened)->publish(value); REQUIRE_FALSE(result);
    CHECK(result.error().code == "app.task_handoff_spool.capacity"); CHECK(files(dir) == 0);
    CHECK(encoded(value) == encoded(snapshot()));
}

TEST_CASE("Handoff spool stage failures preserve input and do not replay temps", tags) {
    for (auto stage : {Spool::FaultStage::write, Spool::FaultStage::file_sync,
                       Spool::FaultStage::close, Spool::FaultStage::publish}) {
        Directory dir;
        bool enabled = true;
        auto options = dir.options();
        options.fault_hook = [&](auto observed) { return enabled && stage == observed; };
        auto opened = Spool::open(options); REQUIRE(opened);
        const auto value = snapshot(); const auto before = encoded(value);
        auto failed = (*opened)->publish(value); REQUIRE_FALSE(failed);
        CHECK(failed.error().code == "app.task_handoff_spool.injected");
        CHECK(encoded(value) == before); CHECK_FALSE(std::filesystem::exists(committed(dir)));
        auto ids = (*opened)->scan(); REQUIRE(ids); CHECK(ids->empty());
        CHECK(files(dir) == 1);
        enabled = false;
        auto retry = (*opened)->publish(value); REQUIRE(retry); CHECK_FALSE(retry->replayed);
        CHECK(files(dir) == 2); // failed evidence remains, never auto-deleted
    }
}

TEST_CASE("Handoff spool uncertain post-publication sync reconciles exact successor binding", tags) {
    Directory dir;
    bool enabled = true;
    auto options = dir.options();
    options.fault_hook = [&](auto stage) { return enabled && stage == Spool::FaultStage::dir_sync; };
    auto opened = Spool::open(options); REQUIRE(opened);
    const auto value = successor_snapshot(); const auto before = encoded(value);
    auto uncertain = (*opened)->publish(value); REQUIRE_FALSE(uncertain);
    CHECK(uncertain.error().code == "app.task_handoff_spool.publication_unknown");
    CHECK(std::filesystem::exists(committed(dir))); CHECK(encoded(value) == before);
    CHECK(read_bytes(committed(dir)) == before);
    auto still_uncertain = (*opened)->publish(value); REQUIRE_FALSE(still_uncertain);
    CHECK(still_uncertain.error().code == "app.task_handoff_spool.publication_unknown");
    auto retained = (*opened)->read(value.handoff_id); REQUIRE(retained);
    CHECK(encoded(*retained) == before); same_binding(value, *retained);
    enabled = false;
    auto retry = (*opened)->publish(value); REQUIRE(retry); CHECK(retry->replayed);
    CHECK(retry->state == Spool::PublicationState::confirmed);
    CHECK(encoded(value) == before);
    CHECK(files(dir) == 1);
    opened->reset();
    auto reopened = Spool::open(dir.options()); REQUIRE(reopened);
    auto ids = (*reopened)->scan(); REQUIRE(ids); REQUIRE(ids->size() == 1);
    CHECK(ids->front() == value.handoff_id);
    retained = (*reopened)->read(value.handoff_id); REQUIRE(retained);
    CHECK(encoded(*retained) == before); same_binding(value, *retained);
    auto replay = (*reopened)->publish(*retained); REQUIRE(replay); CHECK(replay->replayed);
    CHECK(encoded(*retained) == before);
    CHECK(read_bytes(committed(dir)) == before);
    CHECK(files(dir) == 1);
}

#ifdef _WIN32
TEST_CASE("Handoff spool retry inventory IO preserves publication uncertainty", tags) {
    Directory dir;
    bool enabled = true;
    auto options = dir.options();
    options.fault_hook = [&](auto stage) { return enabled && stage == Spool::FaultStage::dir_sync; };
    auto opened = Spool::open(options); REQUIRE(opened);
    const auto value = snapshot(); const auto before = encoded(value);
    auto first = (*opened)->publish(value); REQUIRE_FALSE(first);
    CHECK(first.error().code == "app.task_handoff_spool.publication_unknown");
    enabled = false;
    {
        // Deny inventory's regular-file open using the real Windows sharing
        // contract, without expanding the production fault hook surface.
        struct ExclusiveFile {
            HANDLE handle{INVALID_HANDLE_VALUE};
            ~ExclusiveFile() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
        } exclusive;
        exclusive.handle = CreateFileW(committed(dir).c_str(), GENERIC_READ, 0, nullptr,
                                       OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        REQUIRE(exclusive.handle != INVALID_HANDLE_VALUE);
        auto blocked = (*opened)->publish(value); REQUIRE_FALSE(blocked);
        CHECK(blocked.error().code == "app.task_handoff_spool.publication_unknown");
        CHECK(blocked.error().message.find("app.task_handoff_spool.io") != std::string::npos);
        CHECK(blocked.error().message.find("OS error " + std::to_string(ERROR_SHARING_VIOLATION)) !=
              std::string::npos);
        CHECK(CloseHandle(std::exchange(exclusive.handle, INVALID_HANDLE_VALUE)) != 0);
    }
    CHECK(encoded(value) == before);
    auto retry = (*opened)->publish(value); REQUIRE(retry); CHECK(retry->replayed);
    CHECK(files(dir) == 1);
}
#endif

TEST_CASE("Handoff spool existing-file sync failure remains publication unknown", tags) {
    Directory dir;
    bool enabled = false;
    Spool::FaultStage selected = Spool::FaultStage::file_sync;
    auto options = dir.options();
    options.fault_hook = [&](auto stage) { return enabled && stage == selected; };
    auto opened = Spool::open(options); REQUIRE(opened);
    const auto value = snapshot(); REQUIRE((*opened)->publish(value));
    enabled = true;
    auto result = (*opened)->publish(value); REQUIRE_FALSE(result);
    CHECK(result.error().code == "app.task_handoff_spool.publication_unknown");
    selected = Spool::FaultStage::close;
    result = (*opened)->publish(value); REQUIRE_FALSE(result);
    CHECK(result.error().code == "app.task_handoff_spool.publication_unknown");
    enabled = false;
    result = (*opened)->publish(value); REQUIRE(result); CHECK(result->replayed);
}

TEST_CASE("Handoff spool rejects malformed committed frames and does not leak its lock", tags) {
    Directory dir;
    auto bytes = encoded(snapshot()); bytes.back() ^= std::byte{1};
    write_bytes(committed(dir), bytes);
    auto failed = Spool::open(dir.options()); REQUIRE_FALSE(failed);
    CHECK(failed.error().code == "app.task_handoff_spool.invalid_frame");
    write_bytes(committed(dir), encoded(snapshot()));
    auto recovered = Spool::open(dir.options()); REQUIRE(recovered);
    // Corruption outside a requested page still fails closed.
    write_bytes(committed(dir, 9), bytes);
    auto page = (*recovered)->scan({}, 1); REQUIRE_FALSE(page);
    auto read = (*recovered)->read(identity<CommandId>(1)); CHECK_FALSE(read);
    auto publish = (*recovered)->publish(snapshot(2)); REQUIRE_FALSE(publish);
    CHECK(publish.error().code == "app.task_handoff_spool.invalid_frame");
}

TEST_CASE("Handoff spool validates namespace filename and framing on recovery", tags) {
    Directory dir;
    auto wrong = snapshot(); wrong.store_namespace = store_id(8);
    write_bytes(committed(dir), encoded(wrong));
    auto result = Spool::open(dir.options()); REQUIRE_FALSE(result);
    CHECK(result.error().code == "app.task_handoff_spool.scope");
    write_bytes(committed(dir), encoded(snapshot(2)));
    result = Spool::open(dir.options()); REQUIRE_FALSE(result);
    CHECK(result.error().code == "app.task_handoff_spool.identity");
    auto bytes = encoded(snapshot()); bytes.push_back(std::byte{});
    write_bytes(committed(dir), bytes);
    result = Spool::open(dir.options()); REQUIRE_FALSE(result);
    CHECK(result.error().code == "app.task_handoff_spool.invalid_frame");
}

TEST_CASE("Handoff spool rejects unknown files nonregular entries and missing roots", tags) {
    Directory dir;
    auto options = dir.options(); options.directory /= "not-preprovisioned";
    CHECK_FALSE(Spool::open(options)); CHECK_FALSE(std::filesystem::exists(options.directory));
    write_bytes(dir.path / "unexpected.pending", {});
    auto unknown = Spool::open(dir.options()); REQUIRE_FALSE(unknown);
    CHECK(unknown.error().code == "app.task_handoff_spool.unknown_entry");
    std::filesystem::remove(dir.path / "unexpected.pending");
    REQUIRE(std::filesystem::create_directory(dir.path / "unexpected-directory"));
    auto unsafe = Spool::open(dir.options()); REQUIRE_FALSE(unsafe);
    CHECK(unsafe.error().code == "app.task_handoff_spool.unsafe_entry");
}

TEST_CASE("Handoff spool rejects symlink roots and entries when OS permits creating them", tags) {
    Directory dir;
    Directory links;
    const auto link = links.path / "root-link";
    std::error_code ec;
    std::filesystem::create_directory_symlink(dir.path, link, ec);
    if (ec) {
        // Windows commonly requires Developer Mode or a symlink privilege.
        SKIP("OS does not permit symlink creation for this test account");
    }
    auto options = dir.options(); options.directory = link;
    CHECK_FALSE(Spool::open(options));
    options.directory = link / "";
    CHECK_FALSE(Spool::open(options));
    std::filesystem::remove(link);
    write_bytes(links.path / "source", encoded(snapshot()));
    std::filesystem::create_symlink(links.path / "source", committed(dir), ec);
    REQUIRE_FALSE(ec);
    CHECK_FALSE(Spool::open(dir.options()));
}

TEST_CASE("Handoff spool rejects oversized existing evidence without reading its allocation", tags) {
    Directory dir;
    write_bytes(committed(dir), {});
    std::filesystem::resize_file(committed(dir), max_task_handoff_snapshot_bytes + 1);
    auto result = Spool::open(dir.options()); REQUIRE_FALSE(result);
    CHECK(result.error().code == "app.task_handoff_spool.invalid_frame");
}

TEST_CASE("Handoff spool validates options and existing orphan capacity", tags) {
    Directory dir;
    auto options = dir.options(); options.max_files = 0;
    CHECK_FALSE(Spool::open(options));
    options = dir.options(); options.max_total_bytes = 0;
    CHECK_FALSE(Spool::open(options));
    options = dir.options(); options.store_namespace = {};
    CHECK_FALSE(Spool::open(options));
    options = dir.options(); options.partition = PartitionId{virtual_partition_count};
    CHECK_FALSE(Spool::open(options));
    const auto bytes = encoded(snapshot());
    write_bytes(temporary(dir), bytes);
    options = dir.options(); options.max_total_bytes = bytes.size() - 1;
    auto over_bytes = Spool::open(options); REQUIRE_FALSE(over_bytes);
    CHECK(over_bytes.error().code == "app.task_handoff_spool.capacity");
    write_bytes(temporary(dir, 2), {});
    options = dir.options(); options.max_files = 1;
    auto over_files = Spool::open(options); REQUIRE_FALSE(over_files);
    CHECK(over_files.error().code == "app.task_handoff_spool.capacity");
    CHECK(files(dir) == 2);
}

TEST_CASE("Handoff spool can replay an exact file at retained capacity", tags) {
    Directory dir;
    const auto value = snapshot(); const auto bytes = encoded(value);
    write_bytes(committed(dir), bytes);
    auto options = dir.options(); options.max_files = 1; options.max_total_bytes = bytes.size();
    auto opened = Spool::open(options); REQUIRE(opened);
    auto result = (*opened)->publish(value); REQUIRE(result); CHECK(result->replayed);
    CHECK(files(dir) == 1);
    auto full = (*opened)->publish(snapshot(2)); REQUIRE_FALSE(full);
    CHECK(full.error().code == "app.task_handoff_spool.capacity");
}
