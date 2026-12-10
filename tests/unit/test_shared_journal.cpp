#include <oly/core/hash.hpp>
#include <oly/logdb/journal_domain.hpp>
#include <oly/logdb/shared_journal.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <semaphore>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using oly::events::EventEnvelope;
using oly::events::StreamKind;
using oly::events::StreamRef;
using oly::logdb::JournalBatch;
using oly::logdb::SharedJournal;

struct TempJournal {
    std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                ("oly-shared-journal-" + oly::UlidFactory{}.next().str());
    std::filesystem::path path = dir / "journal.log";
    TempJournal() { std::filesystem::create_directory(dir); }
    ~TempJournal() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

struct TempArchive {
    std::filesystem::path dir;
    explicit TempArchive(const std::filesystem::path& journal)
        : dir(journal.parent_path() / (journal.filename().string() + "-archive")) {}
    ~TempArchive() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

StreamRef stream(StreamKind kind, uint8_t suffix) {
    StreamRef result;
    result.kind = kind;
    result.id.back() = std::byte{suffix};
    return result;
}

EventEnvelope fact(StreamRef stream, uint64_t seq) {
    EventEnvelope result;
    result.stream = stream;
    result.seq = seq;
    result.type = "fact.sample";
    return result;
}

std::atomic<bool> fail_next_sync{false};
bool inject_failed_sync() noexcept { return fail_next_sync.exchange(false); }

struct SyncPause {
    std::binary_semaphore entered{0};
    std::binary_semaphore resume{0};
};
std::atomic<SyncPause*> pause_next_sync{nullptr};

bool pause_after_sync() noexcept {
    if (auto* pause = pause_next_sync.exchange(nullptr)) {
        pause->entered.release();
        pause->resume.acquire();
    }
    return false;
}

SharedJournal::Options truncate_tail_options() {
    SharedJournal::Options options;
    options.tail_recovery = SharedJournal::Options::TailRecovery::TruncateIncompleteActiveGroup;
    return options;
}

struct ResumeSyncOnExit {
    SyncPause& pause;
    ~ResumeSyncOnExit() {
        pause_next_sync.store(nullptr);
        pause.resume.release();
    }
};

}   // namespace

TEST_CASE("shared journal commits interleaved exact streams with one sync and recovers them", "[logdb][journal]") {
    const TempJournal temp;
    const auto a = stream(StreamKind::Session, 1);
    const auto b = stream(StreamKind::Identity, 1); // same ID, different kind
    const auto c = stream(StreamKind::Session, 2);  // same kind and first 15 bytes
    auto opened = SharedJournal::open(temp.path);
    REQUIRE(opened);
    auto& journal = **opened;
    REQUIRE_FALSE(SharedJournal::open(temp.path));
    REQUIRE_FALSE(journal.durable_seq(a));
    std::array first{fact(a, 0), fact(a, 1)};
    std::array second{fact(b, 0)};
    std::array third{fact(c, 0)};
    std::array fourth{fact(a, 2)};
    std::array batches{JournalBatch{first}, JournalBatch{second}, JournalBatch{third}, JournalBatch{fourth}};
    auto before = journal.sync_attempts();
    auto committed = journal.commit_ready(batches);
    REQUIRE(committed);
    CHECK(*committed == batches.size());
    CHECK(journal.sync_attempts() - before == 1);
    CHECK(journal.durable_seq(a) == 2);
    CHECK(journal.durable_seq(b) == 0);
    CHECK(journal.durable_seq(c) == 0);
    CHECK(first[0].prev_hash == oly::events::genesis_prev_hash);
    CHECK(first[1].prev_hash == first[0].hash);
    CHECK(second[0].prev_hash == oly::events::genesis_prev_hash);
    CHECK(third[0].prev_hash == oly::events::genesis_prev_hash);
    CHECK(fourth[0].prev_hash == first[1].hash);
    auto range = journal.read_range(a, 1, 1);
    REQUIRE(range);
    REQUIRE(range->size() == 1);
    CHECK(range->front().seq == 1);
    CHECK(range->front().hash == first[1].hash);
    (*opened).reset();

    auto recovered = SharedJournal::open(temp.path);
    REQUIRE(recovered);
    auto& reopened = **recovered;
    CHECK(reopened.sync_attempts() > 0);
    CHECK(reopened.durable_seq(a) == 2);
    auto all = reopened.read_range(a, 0, 10);
    REQUIRE(all);
    REQUIRE(all->size() == 3);
    CHECK((*all)[0].hash == first[0].hash);
    CHECK((*all)[1].hash == first[1].hash);
    CHECK((*all)[2].hash == fourth[0].hash);
    auto only_b = reopened.read_range(b, 0, 10);
    REQUIRE(only_b);
    REQUIRE(only_b->size() == 1);
    CHECK(only_b->front().stream == b);
    CHECK(only_b->front().hash == second[0].hash);
    auto only_c = reopened.read_range(c, 0, 10);
    REQUIRE(only_c);
    REQUIRE(only_c->size() == 1);
    CHECK(only_c->front().stream == c);
    CHECK(only_c->front().hash == third[0].hash);

    std::array next{fact(a, 3)};
    std::array continuation{JournalBatch{next}};
    before = reopened.sync_attempts();
    REQUIRE(reopened.commit_ready(continuation));
    CHECK(reopened.sync_attempts() - before == 1);
    CHECK(next[0].prev_hash == fourth[0].hash);
    (*recovered).reset();
    auto continued = SharedJournal::open(temp.path);
    REQUIRE(continued);
    CHECK((*continued)->durable_seq(a) == 3);
}

TEST_CASE("shared journal cold reads see only confirmed data while a multi-stream sync awaits publication",
          "[logdb][journal]") {
    const TempJournal temp;
    SharedJournal::Options options;
    options.force_sync_failure_for_test = pause_after_sync;
    auto opened = SharedJournal::open(temp.path, options);
    REQUIRE(opened);
    auto& journal = **opened;
    const SharedJournal& cold = journal;
    const auto a = stream(StreamKind::Session, 1);
    const auto b = stream(StreamKind::Identity, 1);
    const auto c = stream(StreamKind::Session, 2);
    const auto end = std::numeric_limits<uint64_t>::max();
    const auto pinned_a = journal.pin_cursor(a);
    REQUIRE(pinned_a);
    CHECK((*pinned_a)->next_seq() == 0);
    std::array a_first{fact(a, 0)};
    std::array b_first{fact(b, 0)};
    std::array initial{JournalBatch{a_first}, JournalBatch{b_first}};
    REQUIRE(journal.commit_ready(initial));
    CHECK((*pinned_a)->next_seq() == 1);

    std::array a_next{fact(a, 1), fact(a, 2)};
    std::array b_next{fact(b, 1)};
    std::array c_first{fact(c, 0)};
    std::array next{JournalBatch{a_next}, JournalBatch{b_next}, JournalBatch{c_first}};
    const auto attempts = cold.sync_attempts();
    const auto observe_a = [&] {
        return std::tuple{(*pinned_a)->next_seq(), cold.durable_seq(a),
                          cold.read_range(a, 0, 10), cold.read_tail(a, end, 10)};
    };
    const auto observe_b = [&] {
        auto pinned_b = journal.pin_cursor(b); // existing stream, first pin during sync
        auto pinned_c = journal.pin_cursor(c); // first pin while its node is still staged
        const auto b_seq = pinned_b ? (*pinned_b)->next_seq() : end;
        const auto c_seq = pinned_c ? (*pinned_c)->next_seq() : end;
        return std::tuple{std::move(pinned_b), std::move(pinned_c), b_seq, c_seq,
                          cold.read_range(b, 0, 10), cold.read_tail(b, end, 10),
                          cold.read_tail(c, end, 10)};
    };
    SyncPause pause;
    std::future<oly::Result<std::size_t>> writer;
    std::future<decltype(observe_a())> first_reader;
    std::future<decltype(observe_b())> second_reader;
    {
        // Resume even on a failed assertion before any future joins its worker.
        const ResumeSyncOnExit release{pause};
        pause_next_sync.store(&pause);
        writer = std::async(std::launch::async, [&] { return journal.commit_ready(next); });
        constexpr auto timeout = std::chrono::seconds{10};
        REQUIRE(pause.entered.try_acquire_for(timeout));
        CHECK(cold.sync_attempts() - attempts == 1);
        first_reader = std::async(std::launch::async, observe_a);
        second_reader = std::async(std::launch::async, observe_b);
        REQUIRE(first_reader.wait_for(timeout) == std::future_status::ready);
        REQUIRE(second_reader.wait_for(timeout) == std::future_status::ready);
    }
    const auto committed = writer.get();
    REQUIRE(committed);
    CHECK(*committed == next.size());
    const auto [old_a, a_durable, a_range, a_tail] = first_reader.get();
    const auto [pinned_b, pinned_c, old_b, old_c, b_range, b_tail, c_tail] = second_reader.get();
    CHECK(old_a == 1);
    CHECK(a_durable == 0);
    CHECK(old_b == 1);
    CHECK(old_c == 0);
    REQUIRE(a_range);
    REQUIRE(a_tail);
    REQUIRE(b_range);
    REQUIRE(b_tail);
    REQUIRE(c_tail);
    REQUIRE(a_range->size() == 1);
    REQUIRE(a_tail->events.size() == 1);
    REQUIRE(b_range->size() == 1);
    REQUIRE(b_tail->events.size() == 1);
    CHECK(a_range->front().hash == a_first[0].hash);
    CHECK(a_tail->events.front().hash == a_first[0].hash);
    CHECK(b_range->front().hash == b_first[0].hash);
    CHECK(b_tail->events.front().hash == b_first[0].hash);
    CHECK(c_tail->events.empty());

    REQUIRE(pinned_b);
    REQUIRE(pinned_c);
    CHECK((*pinned_a)->next_seq() == 3);
    CHECK((*pinned_b)->next_seq() == 2);
    CHECK((*pinned_c)->next_seq() == 1);
    const auto repinned_c = journal.pin_cursor(c);
    REQUIRE(repinned_c);
    CHECK(*repinned_c == *pinned_c);
    const auto a_confirmed = cold.read_range(a, 1, 10);
    REQUIRE(a_confirmed);
    REQUIRE(a_confirmed->size() == 2);
    CHECK(a_confirmed->front().prev_hash == a_first[0].hash);
    CHECK(a_confirmed->back().hash == a_next[1].hash);
    const auto b_confirmed = cold.read_tail(b, end, 10);
    REQUIRE(b_confirmed);
    REQUIRE(b_confirmed->events.size() == 2);
    CHECK(b_confirmed->events.front().hash == b_first[0].hash);
    CHECK(b_confirmed->events.back().hash == b_next[0].hash);
    const auto c_confirmed = cold.read_range(c, 0, 10);
    REQUIRE(c_confirmed);
    REQUIRE(c_confirmed->size() == 1);
    CHECK(c_confirmed->front().stream == c);
    CHECK(c_confirmed->front().hash == c_first[0].hash);
}

TEST_CASE("shared journal empty cursor reservations are bounded and become confirmed pins", "[logdb][journal]") {
    const TempJournal temp;
    auto opened = SharedJournal::open(temp.path);
    REQUIRE(opened);
    auto& journal = **opened;
    const auto established = stream(StreamKind::Identity, 1);
    std::array first{fact(established, 0)};
    std::array initial{JournalBatch{first}};
    REQUIRE(journal.commit_ready(initial));

    const auto reserved = [](std::size_t n) {
        auto ref = stream(StreamKind::Session, static_cast<uint8_t>(n));
        ref.id[ref.id.size() - 2] = std::byte{static_cast<uint8_t>(n >> 8)};
        return ref;
    };
    const auto promoted = journal.pin_cursor(reserved(0));
    REQUIRE(promoted);
    for (std::size_t i = 1; i < SharedJournal::kMaxEmptyCursors; ++i) {
        const auto cursor = journal.pin_cursor(reserved(i));
        REQUIRE(cursor);
        CHECK((*cursor)->next_seq() == 0);
    }
    const auto overflow = reserved(SharedJournal::kMaxEmptyCursors);
    const auto rejected = journal.pin_cursor(overflow);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == "logdb:limit");
    const auto duplicate = journal.pin_cursor(reserved(0));
    REQUIRE(duplicate);
    CHECK(*duplicate == *promoted);
    const auto existing = journal.pin_cursor(established);
    REQUIRE(existing);
    CHECK((*existing)->next_seq() == 1);

    std::array record{fact(reserved(0), 0)};
    std::array batch{JournalBatch{record}};
    REQUIRE(journal.commit_ready(batch));
    const auto confirmed = journal.pin_cursor(reserved(0));
    REQUIRE(confirmed);
    CHECK(*confirmed == *promoted);
    CHECK((*promoted)->next_seq() == 1);
    const auto now_available = journal.pin_cursor(overflow);
    REQUIRE(now_available);
    CHECK((*now_available)->next_seq() == 0);
}

TEST_CASE("shared journal does not confirm any prefix of a group with an invalid seq", "[logdb][journal]") {
    const TempJournal temp;
    const auto id = stream(StreamKind::Session, 1);
    auto opened = SharedJournal::open(temp.path);
    REQUIRE(opened);
    auto& journal = **opened;
    std::array good{fact(id, 0)};
    std::array duplicate{fact(id, 0)};
    std::array batches{JournalBatch{good}, JournalBatch{duplicate}};
    const auto before = journal.sync_attempts();
    const auto size = std::filesystem::file_size(temp.path);
    const auto rejected = journal.commit_ready(batches);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == "logdb:seq-mismatch");
    CHECK(journal.sync_attempts() == before);
    CHECK(std::filesystem::file_size(temp.path) == size);
    CHECK_FALSE(journal.durable_seq(id));
    CHECK(good[0].hash == oly::ContentId{});
    std::array mixed{fact(id, 0), fact(stream(StreamKind::Identity, 1), 0)};
    std::array mixed_batch{JournalBatch{mixed}};
    const auto wrong_stream = journal.commit_ready(mixed_batch);
    REQUIRE_FALSE(wrong_stream);
    CHECK(wrong_stream.error().code == "logdb:batch");
    CHECK(journal.sync_attempts() == before);
    duplicate[0].seq = 2;
    REQUIRE_FALSE(journal.commit_ready(batches));
    duplicate[0].seq = 1;
    const auto committed = journal.commit_ready(batches);
    REQUIRE(committed);
    CHECK(*committed == 2);
    CHECK(journal.durable_seq(id) == 1);
}

TEST_CASE("shared journal splits only at whole batches and rolls at the segment bound", "[logdb][journal]") {
    const TempJournal temp;
    SharedJournal::Options options;
    options.max_group_bytes = 400;
    options.max_file_bytes = 620;
    auto opened = SharedJournal::open(temp.path, options);
    REQUIRE(opened);
    auto& journal = **opened;
    const auto id = stream(StreamKind::Session, 1);
    std::array oversized{fact(id, 0), fact(id, 1), fact(id, 2)};
    std::array too_large{JournalBatch{oversized}};
    const auto before = journal.sync_attempts();
    REQUIRE_FALSE(journal.commit_ready(too_large));
    CHECK(journal.sync_attempts() == before);

    std::array first{fact(id, 0), fact(id, 1)};
    std::array second{fact(id, 2)};
    std::array third{fact(id, 3)};
    std::array batches{JournalBatch{first}, JournalBatch{second}, JournalBatch{third}};
    auto rest = std::span{batches};
    const auto one = journal.commit_ready(rest);
    REQUIRE(one);
    CHECK(*one == 1);   // first alone fills the group budget
    CHECK(journal.durable_seq(id) == 1);
    CHECK(second[0].hash == oly::ContentId{});
    const auto two = journal.commit_ready(rest.subspan(1));
    REQUIRE(two);
    CHECK(*two == 2);   // second+third fit one group, so the segment rolls
    CHECK(journal.durable_seq(id) == 3);
    CHECK(journal.segment_count() == 2);
    CHECK(journal.sync_attempts() - before >= 3);   // two groups + rollover metadata
    const auto size = std::filesystem::file_size(temp.path);
    CHECK(size <= options.max_file_bytes);
    const auto rolled = std::filesystem::path(temp.path.string() + ".000001");
    REQUIRE(std::filesystem::is_regular_file(rolled));
    CHECK(std::filesystem::file_size(rolled) <= options.max_file_bytes);
    CHECK(journal.total_bytes() == size + std::filesystem::file_size(rolled));
    const auto all = journal.read_range(id, 0, 10);
    REQUIRE(all);
    REQUIRE(all->size() == 4);
    (*opened).reset();
    options.max_file_bytes = size - 1;
    REQUIRE_FALSE(SharedJournal::open(temp.path, options));
    CHECK(std::filesystem::file_size(temp.path) == size);
}

TEST_CASE("shared journal rolls segments and reads chains across them", "[logdb][journal]") {
    const TempJournal temp;
    SharedJournal::Options options;
    options.max_group_bytes = 400;
    options.max_file_bytes = 440;   // header 28 + two 196-byte groups = 420
    options.max_segments = 8;
    auto opened = SharedJournal::open(temp.path, options);
    REQUIRE(opened);
    auto& journal = **opened;
    const auto a = stream(StreamKind::Session, 1);
    const auto b = stream(StreamKind::Identity, 1);

    std::array<EventEnvelope, 5> a_events;
    for (uint64_t i = 0; i < a_events.size(); ++i) a_events[i] = fact(a, i);
    std::array<EventEnvelope, 3> b_events;
    for (uint64_t i = 0; i < b_events.size(); ++i) b_events[i] = fact(b, i);

    // Interleave streams so both chains cross segment boundaries.
    std::array<EventEnvelope*, 8> order{
        &a_events[0], &a_events[1], &a_events[2], &b_events[0],
        &a_events[3], &b_events[1], &a_events[4], &b_events[2]};
    for (auto* event : order) {
        std::array<EventEnvelope, 1> one{*event};
        std::array<JournalBatch, 1> batch{JournalBatch{one}};
        const auto committed = journal.commit_ready(batch);
        REQUIRE(committed);
        CHECK(*committed == 1);
    }
    CHECK(journal.segment_count() == 4);
    CHECK(journal.durable_seq(a) == 4);
    CHECK(journal.durable_seq(b) == 2);
    std::uint64_t total = 0;
    for (const auto* suffix : {"", ".000001", ".000002", ".000003"}) {
        const auto path = std::filesystem::path(temp.path.string() + suffix);
        REQUIRE(std::filesystem::is_regular_file(path));
        const auto size = std::filesystem::file_size(path);
        CHECK(size <= options.max_file_bytes);
        total += size;
    }
    CHECK(journal.total_bytes() == total);
    const auto st = journal.status();
    CHECK(st.active_segment == 3);
    CHECK(st.segment_count == 4);
    CHECK(st.total_bytes == total);
    CHECK(st.max_file_bytes == options.max_file_bytes);
    CHECK(st.max_group_bytes == options.max_group_bytes);
    CHECK(st.max_segments == options.max_segments);
    CHECK(st.capacity_bytes == options.max_file_bytes * options.max_segments);

    const auto verify = [&](SharedJournal& subject) {
        auto all_a = subject.read_range(a, 0, 10);
        REQUIRE(all_a);
        REQUIRE(all_a->size() == 5);
        for (std::size_t i = 0; i < all_a->size(); ++i) {
            CHECK((*all_a)[i].seq == i);
            CHECK((*all_a)[i].prev_hash ==
                  (i == 0 ? oly::events::genesis_prev_hash : (*all_a)[i - 1].hash));
        }
        auto all_b = subject.read_range(b, 0, 10);
        REQUIRE(all_b);
        REQUIRE(all_b->size() == 3);
        for (std::size_t i = 0; i < all_b->size(); ++i) {
            CHECK((*all_b)[i].seq == i);
            CHECK((*all_b)[i].prev_hash ==
                  (i == 0 ? oly::events::genesis_prev_hash : (*all_b)[i - 1].hash));
        }
    };
    verify(journal);
    (*opened).reset();

    auto recovered = SharedJournal::open(temp.path, options);
    REQUIRE(recovered);
    CHECK((*recovered)->segment_count() == 4);
    CHECK((*recovered)->durable_seq(a) == 4);
    CHECK((*recovered)->durable_seq(b) == 2);
    const auto recovered_status = (*recovered)->status();
    CHECK(recovered_status.active_segment == 3);
    CHECK(recovered_status.segment_count == 4);
    CHECK(recovered_status.total_bytes == total);
    verify(**recovered);
}

TEST_CASE("shared journal rejects new commits at the segment capacity bound", "[logdb][journal]") {
    const TempJournal temp;
    SharedJournal::Options options;
    options.max_group_bytes = 400;
    options.max_file_bytes = 440;
    options.max_segments = 2;
    auto opened = SharedJournal::open(temp.path, options);
    REQUIRE(opened);
    auto& journal = **opened;
    const auto id = stream(StreamKind::Session, 1);
    std::array<EventEnvelope, 5> events;
    for (uint64_t i = 0; i < events.size(); ++i) events[i] = fact(id, i);
    for (std::size_t i = 0; i < 4; ++i) {
        std::array<EventEnvelope, 1> one{events[i]};
        std::array<JournalBatch, 1> batch{JournalBatch{one}};
        const auto committed = journal.commit_ready(batch);
        REQUIRE(committed);
        CHECK(*committed == 1);
    }
    CHECK(journal.segment_count() == 2);
    CHECK(journal.durable_seq(id) == 3);
    const auto before = journal.sync_attempts();
    std::array<EventEnvelope, 1> one{events[4]};
    std::array<JournalBatch, 1> batch{JournalBatch{one}};
    const auto rejected = journal.commit_ready(batch);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == "logdb:limit");
    CHECK(journal.sync_attempts() == before);
    CHECK(journal.durable_seq(id) == 3);
    CHECK(one[0].hash == oly::ContentId{});
    CHECK(journal.segment_count() == 2);
    (*opened).reset();

    auto recovered = SharedJournal::open(temp.path, options);
    REQUIRE(recovered);
    CHECK((*recovered)->segment_count() == 2);
    CHECK((*recovered)->durable_seq(id) == 3);
    const auto all = (*recovered)->read_range(id, 0, 10);
    REQUIRE(all);
    REQUIRE(all->size() == 4);
}

TEST_CASE("shared journal detects a missing trailing segment through its manifest", "[logdb][journal]") {
    const TempJournal temp;
    SharedJournal::Options options;
    options.max_group_bytes = 400;
    options.max_file_bytes = 440;
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        auto& journal = **opened;
        const auto id = stream(StreamKind::Session, 1);
        for (uint64_t i = 0; i < 3; ++i) {
            std::array<EventEnvelope, 1> one{fact(id, i)};
            std::array<JournalBatch, 1> batch{JournalBatch{one}};
            REQUIRE(journal.commit_ready(batch));
        }
        CHECK(journal.segment_count() == 2);
    }
    REQUIRE(std::filesystem::remove(temp.path.string() + ".000001"));
    const auto opened = SharedJournal::open(temp.path, options);
    REQUIRE_FALSE(opened);
    CHECK(opened.error().code == "logdb:corrupt");
}

TEST_CASE("shared journal repairs an interrupted trailing rollover header", "[logdb][journal]") {
    const TempJournal temp;
    SharedJournal::Options options;
    options.max_group_bytes = 400;
    options.max_file_bytes = 440;
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        auto& journal = **opened;
        const auto id = stream(StreamKind::Session, 1);
        std::array<EventEnvelope, 1> one{fact(id, 0)};
        std::array<JournalBatch, 1> batch{JournalBatch{one}};
        REQUIRE(journal.commit_ready(batch));
    }
    {
        // Simulate a crash while the new segment header was being written: the
        // manifest still points at segment 0 and the extra file has no groups.
        std::ofstream out(temp.path.string() + ".000001", std::ios::binary | std::ios::trunc);
        out.put('\0');
    }
    auto opened = SharedJournal::open(temp.path, options);
    REQUIRE(opened);
    auto& journal = **opened;
    CHECK(journal.segment_count() == 2);
    const auto id = stream(StreamKind::Session, 1);
    CHECK(journal.durable_seq(id) == 0);
    std::array<EventEnvelope, 1> one{fact(id, 1)};
    std::array<JournalBatch, 1> batch{JournalBatch{one}};
    REQUIRE(journal.commit_ready(batch));
    CHECK(journal.durable_seq(id) == 1);
    const auto all = journal.read_range(id, 0, 10);
    REQUIRE(all);
    REQUIRE(all->size() == 2);
}

TEST_CASE("shared journal rebuilds a corrupt base-only manifest and rejects it after rollover",
          "[logdb][journal]") {
    const TempJournal temp;
    SharedJournal::Options options;
    options.max_group_bytes = 400;
    options.max_file_bytes = 440;
    const auto manifest = std::filesystem::path(temp.path.string() + ".manifest");
    const auto id = stream(StreamKind::Session, 1);
    const auto corrupt_manifest = [&] {
        std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        std::array<char, 64> junk{};
        junk.fill('\x7f');
        out.write(junk.data(), static_cast<std::streamsize>(junk.size()));
    };
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        auto& journal = **opened;
        std::array<EventEnvelope, 1> one{fact(id, 0)};
        std::array<JournalBatch, 1> batch{JournalBatch{one}};
        REQUIRE(journal.commit_ready(batch));
    }
    // No rollover segments: both slots may be lost without ambiguity, so open rebuilds.
    corrupt_manifest();
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        CHECK((*opened)->durable_seq(id) == 0);
    }
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        auto& journal = **opened;
        for (uint64_t i = 1; i < 3; ++i) {
            std::array<EventEnvelope, 1> one{fact(id, i)};
            std::array<JournalBatch, 1> batch{JournalBatch{one}};
            REQUIRE(journal.commit_ready(batch));
        }
        CHECK(journal.segment_count() == 2);
    }
    // Once rollover segments exist, losing both slots is indistinguishable from loss.
    corrupt_manifest();
    const auto rejected = SharedJournal::open(temp.path, options);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == "logdb:corrupt");
}

TEST_CASE("shared journal archives sealed segments and keeps history readable",
          "[logdb][journal][archive]") {
    const TempJournal temp;
    const TempArchive archive(temp.dir);
    SharedJournal::Options options;
    options.max_group_bytes = 400;
    options.max_file_bytes = 440;
    options.max_segments = 8;
    options.archive_root = archive.dir;
    options.retain_live_segments = 1;
    const auto id = stream(StreamKind::Session, 1);
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        auto& journal = **opened;
        for (uint64_t i = 0; i < 6; ++i) {
            std::array<EventEnvelope, 1> one{fact(id, i)};
            std::array<JournalBatch, 1> batch{JournalBatch{one}};
            REQUIRE(journal.commit_ready(batch));
        }
        CHECK(journal.segment_count() == 3);
    }
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        auto& journal = **opened;
        const auto st = journal.status();
        CHECK(st.archived_segments == 1);
        CHECK(st.live_segments == 2);
        CHECK(st.segment_count == 3);
        CHECK(st.archived_bytes > 0);
        CHECK(st.live_bytes > 0);
        CHECK(st.total_bytes == st.live_bytes + st.archived_bytes);
        CHECK(st.retain_live_segments == 1);
        CHECK(st.archive_root == archive.dir);
        CHECK(std::filesystem::is_regular_file(archive.dir / "journal.log.000000"));
        CHECK(std::filesystem::is_regular_file(archive.dir / "journal.log.archive"));
        // The first archive pass keeps the live copy; the next open removes it.
        CHECK(std::filesystem::is_regular_file(temp.path));
        const auto all = journal.read_range(id, 0, 10);
        REQUIRE(all);
        REQUIRE(all->size() == 6);
        for (std::size_t i = 0; i < all->size(); ++i) {
            CHECK((*all)[i].seq == i);
            CHECK((*all)[i].prev_hash ==
                  (i == 0 ? oly::events::genesis_prev_hash : (*all)[i - 1].hash));
        }
    }
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        auto& journal = **opened;
        CHECK_FALSE(std::filesystem::exists(temp.path));
        const auto all = journal.read_range(id, 0, 10);
        REQUIRE(all);
        REQUIRE(all->size() == 6);
        const auto st = journal.status();
        CHECK(st.archived_segments == 1);
        CHECK(st.live_segments == 2);
    }
}

TEST_CASE("shared journal rejects an archive root inside the live directory",
          "[logdb][journal][archive]") {
    const TempJournal temp;
    SharedJournal::Options options;
    options.archive_root = temp.dir / "archive";
    auto opened = SharedJournal::open(temp.path, options);
    REQUIRE_FALSE(opened);
    CHECK(opened.error().code == "logdb:options");
}

TEST_CASE("shared journal rejects a missing archived segment", "[logdb][journal][archive]") {
    const TempJournal temp;
    const TempArchive archive(temp.dir);
    SharedJournal::Options options;
    options.max_group_bytes = 400;
    options.max_file_bytes = 440;
    options.max_segments = 8;
    options.archive_root = archive.dir;
    options.retain_live_segments = 1;
    const auto id = stream(StreamKind::Session, 1);
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        auto& journal = **opened;
        for (uint64_t i = 0; i < 6; ++i) {
            std::array<EventEnvelope, 1> one{fact(id, i)};
            std::array<JournalBatch, 1> batch{JournalBatch{one}};
            REQUIRE(journal.commit_ready(batch));
        }
    }
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        CHECK((*opened)->status().archived_segments == 1);
    }
    REQUIRE(std::filesystem::remove(archive.dir / "journal.log.000000"));
    const auto rejected = SharedJournal::open(temp.path, options);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == "logdb:corrupt");
}

TEST_CASE("shared journal truncates a torn archive catalog before appending",
          "[logdb][journal][archive]") {
    const TempJournal temp;
    const TempArchive archive(temp.dir);
    SharedJournal::Options options;
    options.max_group_bytes = 400;
    options.max_file_bytes = 440;
    options.max_segments = 8;
    options.archive_root = archive.dir;
    options.retain_live_segments = 0;
    const auto id = stream(StreamKind::Session, 1);
    const auto commit_range = [&](const uint64_t begin, const uint64_t end) {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        auto& journal = **opened;
        for (uint64_t i = begin; i < end; ++i) {
            std::array<EventEnvelope, 1> one{fact(id, i)};
            std::array<JournalBatch, 1> batch{JournalBatch{one}};
            REQUIRE(journal.commit_ready(batch));
        }
    };
    commit_range(0, 6);
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        CHECK((*opened)->status().archived_segments == 2);
    }
    {
        std::ofstream out(archive.dir / "journal.log.archive",
                          std::ios::binary | std::ios::app);
        REQUIRE(out);
        const std::array<char, 10> torn{'\x7f', '\x7f', '\x7f', '\x7f', '\x7f',
                                        '\x7f', '\x7f', '\x7f', '\x7f', '\x7f'};
        out.write(torn.data(), static_cast<std::streamsize>(torn.size()));
    }
    commit_range(6, 16);
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        auto& journal = **opened;
        CHECK(journal.status().archived_segments == 7);
        CHECK(std::filesystem::file_size(archive.dir / "journal.log.archive") ==
              7 * 32);
        const auto all = journal.read_range(id, 0, 20);
        REQUIRE(all);
        REQUIRE(all->size() == 16);
        for (std::size_t i = 0; i < all->size(); ++i) CHECK((*all)[i].seq == i);
    }
}

TEST_CASE("shared journal read windows are bounded and can be continued", "[logdb][journal]") {
    const TempJournal temp;
    auto opened = SharedJournal::open(temp.path);
    REQUIRE(opened);
    auto& journal = **opened;
    const auto id = stream(StreamKind::Session, 1);
    std::vector<EventEnvelope> events;
    for (uint64_t i = 0; i != 4100; ++i) events.push_back(fact(id, i));
    events[3969].type = "fact.wanted";
    events[4099].type = "fact.wanted";
    std::array batch{JournalBatch{events}};
    REQUIRE(journal.commit_ready(batch));
    const auto window = journal.read_range(id, 0, std::numeric_limits<std::size_t>::max());
    REQUIRE(window);
    REQUIRE(window->size() == 4096);
    CHECK(window->back().seq == 4095);
    const auto tail = journal.read_range(id, window->back().seq + 1, 10);
    REQUIRE(tail);
    REQUIRE(tail->size() == 4);
    CHECK(tail->front().seq == 4096);
    CHECK(tail->back().seq == 4099);

    const auto limited = journal.read_tail(id, 4101, 2, "fact.wanted", 129);
    REQUIRE(limited);
    REQUIRE(limited->events.size() == 1);
    CHECK(limited->events.front().seq == 4099);
    CHECK(limited->truncated);
    const auto found = journal.read_tail(id, 4101, 2, "fact.wanted", 131);
    REQUIRE(found);
    REQUIRE(found->events.size() == 2);
    CHECK(found->events.front().seq == 3969);
    CHECK(found->events.back().seq == 4099);
    CHECK_FALSE(found->truncated);
    const auto default_budget = journal.read_tail(id, 4099, 1, "fact.wanted");
    REQUIRE(default_budget);
    CHECK(default_budget->events.empty());
    CHECK(default_budget->truncated);
    const auto genesis = journal.read_tail(id, 2, 1, "fact.wanted", 2);
    REQUIRE(genesis);
    CHECK(genesis->events.empty());
    CHECK_FALSE(genesis->truncated);
}

TEST_CASE("shared journal rejects damaged data without truncating or treating it as new", "[logdb][journal]") {
    const TempJournal temp;
    SECTION("existing zero-length file") {
        std::ofstream file(temp.path, std::ios::binary);
        REQUIRE(file.good());
    }
    SECTION("incomplete tail group") {
        {
            auto opened = SharedJournal::open(temp.path);
            REQUIRE(opened);
            std::array events{fact(stream(StreamKind::Session, 1), 0)};
            std::array batch{JournalBatch{events}};
            REQUIRE((*opened)->commit_ready(batch));
        }
        std::ofstream file(temp.path, std::ios::binary | std::ios::app);
        file.put('\x7f');
        REQUIRE(file.good());
    }
    SECTION("group boundary damaged") {
        {
            auto opened = SharedJournal::open(temp.path);
            REQUIRE(opened);
            std::array events{fact(stream(StreamKind::Session, 1), 0)};
            std::array batch{JournalBatch{events}};
            REQUIRE((*opened)->commit_ready(batch));
        }
        std::fstream file(temp.path, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(16 + 4 + 8); // first group batch count, covered by group CRC
        file.put('\x02');
        REQUIRE(file.good());
    }
    SECTION("wrong group ordinal even with a valid group CRC") {
        {
            auto opened = SharedJournal::open(temp.path);
            REQUIRE(opened);
            std::array events{fact(stream(StreamKind::Session, 1), 0)};
            std::array batch{JournalBatch{events}};
            REQUIRE((*opened)->commit_ready(batch));
        }
        constexpr auto header_bytes = 16;
        constexpr auto crc_bytes = 4;
        std::vector<std::byte> group(static_cast<std::size_t>(std::filesystem::file_size(temp.path)) -
                                     header_bytes - crc_bytes);
        std::fstream file(temp.path, std::ios::binary | std::ios::in | std::ios::out);
        file.seekg(header_bytes);
        file.read(reinterpret_cast<char*>(group.data()), static_cast<std::streamsize>(group.size()));
        REQUIRE(file.good());
        group[4] = std::byte{1};  // first ordinal must be 0
        oly::codec::Encoder crc;
        crc.u32(oly::crc32c(group));
        file.seekp(header_bytes);
        file.write(reinterpret_cast<const char*>(group.data()), static_cast<std::streamsize>(group.size()));
        file.write(reinterpret_cast<const char*>(crc.span().data()), static_cast<std::streamsize>(crc.size()));
        REQUIRE(file.good());
    }
    const auto size = std::filesystem::file_size(temp.path);
    auto opened = SharedJournal::open(temp.path);
    REQUIRE_FALSE(opened);
    CHECK(opened.error().code == "logdb:corrupt");
    CHECK(std::filesystem::file_size(temp.path) == size);
}

TEST_CASE("shared journal tail recovery discards only an incomplete active group",
          "[logdb][journal][tail]") {
    const TempJournal temp;
    const auto a = stream(StreamKind::Session, 1);
    const auto b = stream(StreamKind::Identity, 1);
    uint64_t after_first = 0;
    uint64_t clean_size = 0;
    {
        auto opened = SharedJournal::open(temp.path, truncate_tail_options());
        REQUIRE(opened);
        auto& journal = **opened;
        CHECK_FALSE(journal.contains(a));
        std::array a0{fact(a, 0)};
        std::array b0{fact(b, 0)};
        std::array first{JournalBatch{a0}, JournalBatch{b0}};
        REQUIRE(journal.commit_ready(first));
        after_first = std::filesystem::file_size(temp.path);
        std::array a1{fact(a, 1)};
        std::array b1{fact(b, 1)};
        std::array second{JournalBatch{a1}, JournalBatch{b1}};
        REQUIRE(journal.commit_ready(second));
        clean_size = std::filesystem::file_size(temp.path);
        CHECK(clean_size > after_first);
        CHECK(journal.contains(a));
        CHECK(journal.contains(b));
        CHECK_FALSE(journal.contains(stream(StreamKind::Session, 9)));
    }

    SECTION("a cut inside the last group rolls back that whole group") {
        std::filesystem::resize_file(temp.path, clean_size - 2);
        auto reopened = SharedJournal::open(temp.path, truncate_tail_options());
        REQUIRE(reopened);
        CHECK(std::filesystem::file_size(temp.path) == after_first);
        CHECK((*reopened)->durable_seq(a) == 0);
        CHECK((*reopened)->durable_seq(b) == 0);
        const auto visible = (*reopened)->read_range(a, 0, 10);
        REQUIRE(visible);
        CHECK(visible->size() == 1);

        // The discarded group was never acknowledged; committing it again starts at the
        // next sequence and continues the existing hash chain.
        std::array a1{fact(a, 1)};
        std::array b1{fact(b, 1)};
        std::array second{JournalBatch{a1}, JournalBatch{b1}};
        REQUIRE((*reopened)->commit_ready(second));
        (*reopened).reset();

        // A strict open (default policy) now accepts the repaired file, proving that the
        // truncation left a complete group prefix rather than resynchronising past damage.
        auto strict = SharedJournal::open(temp.path);
        REQUIRE(strict);
        CHECK((*strict)->durable_seq(a) == 1);
        CHECK((*strict)->durable_seq(b) == 1);
        const auto all = (*strict)->read_range(a, 0, 10);
        REQUIRE(all);
        REQUIRE(all->size() == 2);
        CHECK((*all)[1].prev_hash == (*all)[0].hash);
    }

    SECTION("a torn length prefix claiming an oversized frame is discarded") {
        {
            std::ofstream file(temp.path, std::ios::binary | std::ios::app);
            std::vector<char> junk(196, '\0');
            junk[0] = '\x00';
            junk[1] = '\x00';
            junk[2] = '\x00';
            junk[3] = '\x01';   // 16 MiB, above the 8 MiB group bound
            file.write(junk.data(), static_cast<std::streamsize>(junk.size()));
            REQUIRE(file.good());
        }
        auto reopened = SharedJournal::open(temp.path, truncate_tail_options());
        REQUIRE(reopened);
        CHECK(std::filesystem::file_size(temp.path) == clean_size);
        CHECK((*reopened)->durable_seq(a) == 1);
        CHECK((*reopened)->durable_seq(b) == 1);
    }

    SECTION("a complete frame with a bad CRC is never discarded") {
        {
            std::fstream file(temp.path, std::ios::binary | std::ios::in | std::ios::out);
            const auto offset = static_cast<std::streamoff>(after_first + 20);  // record length
            file.seekg(offset);
            char byte = 0;
            file.get(byte);
            REQUIRE(file.good());
            file.seekp(offset);
            file.put(static_cast<char>(byte ^ 0xFF));
            REQUIRE(file.good());
        }
        const auto damaged = std::filesystem::file_size(temp.path);
        auto rejected = SharedJournal::open(temp.path, truncate_tail_options());
        REQUIRE_FALSE(rejected);
        CHECK(rejected.error().code == "logdb:corrupt");
        CHECK(std::filesystem::file_size(temp.path) == damaged);
    }
}

TEST_CASE("shared journal tail recovery never truncates a sealed segment",
          "[logdb][journal][tail]") {
    const TempJournal temp;
    auto options = truncate_tail_options();
    options.max_group_bytes = 400;
    options.max_file_bytes = 440;   // header 28 + two 196-byte groups = 420
    options.max_segments = 8;
    {
        auto opened = SharedJournal::open(temp.path, options);
        REQUIRE(opened);
        auto& journal = **opened;
        const auto id = stream(StreamKind::Session, 1);
        std::array<EventEnvelope, 5> events;
        for (uint64_t i = 0; i < events.size(); ++i) events[i] = fact(id, i);
        for (const auto& event : events) {
            std::array one{event};
            std::array batch{JournalBatch{one}};
            REQUIRE(journal.commit_ready(batch));
        }
        REQUIRE(journal.segment_count() == 3);
    }
    const auto sealed = std::filesystem::path(temp.path.string() + ".000001");
    const auto sealed_size = std::filesystem::file_size(sealed);
    {
        std::ofstream file(sealed, std::ios::binary | std::ios::app);
        file.put('x');
        REQUIRE(file.good());
    }
    auto rejected = SharedJournal::open(temp.path, options);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().code == "logdb:corrupt");
    CHECK(std::filesystem::file_size(sealed) == sealed_size + 1);
}

TEST_CASE("shared journal tail repair requires a successful sync before open",
          "[logdb][journal][tail]") {
    const TempJournal temp;
    const auto id = stream(StreamKind::Session, 1);
    uint64_t clean_size = 0;
    {
        auto opened = SharedJournal::open(temp.path, truncate_tail_options());
        REQUIRE(opened);
        std::array events{fact(id, 0)};
        std::array batch{JournalBatch{events}};
        REQUIRE((*opened)->commit_ready(batch));
        clean_size = std::filesystem::file_size(temp.path);
    }
    {
        std::ofstream file(temp.path, std::ios::binary | std::ios::app);
        file.put('x');
        REQUIRE(file.good());
    }
    auto options = truncate_tail_options();
    options.force_sync_failure_for_test = inject_failed_sync;
    fail_next_sync = true;
    REQUIRE_FALSE(SharedJournal::open(temp.path, options));
    CHECK_FALSE(fail_next_sync.load());
    // Only unconfirmed tail bytes were removed; the journal itself was never exposed.
    CHECK(std::filesystem::file_size(temp.path) == clean_size);
    auto healthy = SharedJournal::open(temp.path);
    REQUIRE(healthy);
    CHECK((*healthy)->durable_seq(id) == 0);
}

TEST_CASE("shared journal sync failure withholds heads and stops writes until verified reopen", "[logdb][journal]") {
    const TempJournal temp;
    SharedJournal::Options options;
    options.force_sync_failure_for_test = inject_failed_sync;
    auto opened = SharedJournal::open(temp.path, options);
    REQUIRE(opened);
    auto& journal = **opened;
    const auto id = stream(StreamKind::Session, 1);
    const auto other = stream(StreamKind::Session, 2);
    const auto id_cursor = journal.pin_cursor(id);
    const auto other_cursor = journal.pin_cursor(other);
    REQUIRE(id_cursor);
    REQUIRE(other_cursor);
    std::array first{fact(id, 0)};
    std::array initial{JournalBatch{first}};
    REQUIRE(journal.commit_ready(initial));
    std::array next{fact(id, 1)};
    std::array fresh{fact(other, 0)};
    std::array pending{JournalBatch{next}, JournalBatch{fresh}};
    const auto before = journal.sync_attempts();
    fail_next_sync = true;
    REQUIRE_FALSE(journal.commit_ready(pending));
    CHECK(journal.sync_attempts() - before == 1);
    CHECK(journal.durable_seq(id) == 0);
    CHECK_FALSE(journal.durable_seq(other));
    CHECK((*id_cursor)->next_seq() == 1);
    CHECK((*other_cursor)->next_seq() == 0);
    CHECK(next[0].prev_hash == oly::ContentId{});
    CHECK(next[0].hash == oly::ContentId{});
    CHECK(fresh[0].hash == oly::ContentId{});
    REQUIRE_FALSE(journal.commit_ready(pending));
    CHECK(journal.sync_attempts() - before == 1);
    const auto visible = journal.read_range(id, 0, 10);
    REQUIRE(visible);
    REQUIRE(visible->size() == 1);
    CHECK(visible->front().hash == first[0].hash);
    (*opened).reset();

    fail_next_sync = true;
    REQUIRE_FALSE(SharedJournal::open(temp.path, options)); // readable alone is not a recovery sync
    auto reopened = SharedJournal::open(temp.path);
    REQUIRE(reopened);
    // The injection reports failure after a real sync; a later healthy open can recover
    // those bytes, without retroactively acknowledging the failed caller's batch.
    CHECK((*reopened)->durable_seq(id) == 1);
    CHECK((*reopened)->durable_seq(other) == 0);
    const auto tail = (*reopened)->read_range(id, 1, 1);
    REQUIRE(tail);
    REQUIRE(tail->size() == 1);
    CHECK(tail->front().prev_hash == first[0].hash);
}

TEST_CASE("journal domain bootstrap batch commits multiple streams with one sync",
          "[logdb][journal][bootstrap]") {
    const TempJournal temp;
    auto opened = oly::logdb::JournalDomain::open(temp.path);
    REQUIRE(opened.has_value());
    auto& domain = **opened;
    const auto a = stream(StreamKind::Session, 1);
    const auto b = stream(StreamKind::Identity, 1);
    const auto c = stream(StreamKind::Session, 2);

    std::array first{fact(a, 0)};
    std::array second{fact(b, 0)};
    std::array batches{JournalBatch{first}, JournalBatch{second}};
    const auto before = domain.sync_attempts();
    const auto committed = domain.commit_bootstrap(batches);
    REQUIRE(committed.has_value());
    CHECK(*committed == 2);
    CHECK(domain.sync_attempts() - before == 1);
    CHECK(first[0].prev_hash == oly::events::genesis_prev_hash);
    CHECK(second[0].prev_hash == oly::events::genesis_prev_hash);

    auto bound = domain.bind(a);
    REQUIRE(bound.has_value());
    CHECK((*bound)->durable_seq() == 0);

    // 激活后进入 live 阶段：引导批量入口必须拒绝，避免绕过 writer lane。
    auto owner = std::make_shared<const int>(0);
    REQUIRE(domain.activate(owner).has_value());
    std::array late{fact(c, 0)};
    std::array rejected_batch{JournalBatch{late}};
    const auto rejected = domain.commit_bootstrap(rejected_batch);
    CHECK_FALSE(rejected.has_value());
    CHECK(rejected.error().code == "logdb:state");

    if (bound.has_value()) bound.value().reset();   // 释放 stream 对 domain 的持有
    (*opened).reset();
    auto reopened = oly::logdb::JournalDomain::open(temp.path);
    REQUIRE(reopened.has_value());
    auto range_a = (*reopened)->bind(a);
    REQUIRE(range_a.has_value());
    auto events_a = (*range_a)->read_range(0, 10);
    REQUIRE(events_a.has_value());
    REQUIRE(events_a->size() == 1);
    CHECK((*events_a)[0].hash == first[0].hash);
    auto range_b = (*reopened)->bind(b);
    REQUIRE(range_b.has_value());
    auto events_b = (*range_b)->read_range(0, 10);
    REQUIRE(events_b.has_value());
    REQUIRE(events_b->size() == 1);
    CHECK((*events_b)[0].hash == second[0].hash);
}
