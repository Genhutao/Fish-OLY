#include <oly/core/ulid.hpp>
#include <oly/logdb/group_segment_log.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <utility>
#include <vector>

namespace {

using oly::events::EventEnvelope;
using oly::events::StreamKind;
using oly::events::StreamRef;
using oly::logdb::GroupSegmentLog;
using oly::logdb::JournalBatch;

struct TempGroupRoot {
    std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                ("oly-group-segment-log-" + oly::UlidFactory{}.next().str());
    std::filesystem::path path = dir / "journal.log";
    TempGroupRoot() { std::filesystem::create_directory(dir); }
    ~TempGroupRoot() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

StreamRef stream(StreamKind kind, std::uint8_t suffix) {
    StreamRef result;
    result.kind = kind;
    result.id.back() = std::byte{suffix};
    return result;
}

EventEnvelope fact(StreamRef stream, std::uint64_t seq) {
    EventEnvelope result;
    result.stream = stream;
    result.seq = seq;
    result.type = "fact.sample";
    return result;
}

GroupSegmentLog::Options options_for(std::uint32_t shard, std::uint32_t count) {
    GroupSegmentLog::Options options;
    options.shard_index = shard;
    options.journal_count = count;
    return options;
}

}   // namespace

TEST_CASE("group segment log rejects an invalid shard topology before touching disk",
          "[logdb][group]") {
    const TempGroupRoot temp;
    const auto zero_count = GroupSegmentLog::open(temp.path, options_for(0, 0));
    REQUIRE_FALSE(zero_count);
    CHECK(zero_count.error().code == "logdb:topology");
    CHECK_FALSE(std::filesystem::exists(temp.path));

    const auto out_of_range = GroupSegmentLog::open(temp.path, options_for(2, 2));
    REQUIRE_FALSE(out_of_range);
    CHECK(out_of_range.error().code == "logdb:topology");
    CHECK_FALSE(std::filesystem::exists(temp.path));
}

TEST_CASE("group segment log require_existing refuses to create a missing base journal",
          "[logdb][group]") {
    const TempGroupRoot temp;
    auto options = options_for(0, 1);
    options.require_existing = true;
    const auto missing = GroupSegmentLog::open(temp.path, options);
    REQUIRE_FALSE(missing);
    CHECK(missing.error().code == "logdb:missing-journal");
    CHECK_FALSE(std::filesystem::exists(temp.path));
    CHECK_FALSE(std::filesystem::exists(temp.path.string() + ".manifest"));

    options.require_existing = false;
    auto created = GroupSegmentLog::open(temp.path, options);
    REQUIRE(created);
    CHECK(std::filesystem::is_regular_file(temp.path));
    (*created).reset();

    options.require_existing = true;
    auto reopened = GroupSegmentLog::open(temp.path, options);
    REQUIRE(reopened);
    CHECK(std::filesystem::is_regular_file(temp.path));
}

TEST_CASE("group segment log bootstraps two streams with one sync and shares cursors",
          "[logdb][group]") {
    const TempGroupRoot temp;
    auto opened = GroupSegmentLog::open(temp.path, options_for(0, 1));
    REQUIRE(opened);
    auto& group = **opened;
    const auto a = stream(StreamKind::Session, 1);
    const auto b = stream(StreamKind::Identity, 1);

    CHECK_FALSE(group.contains(a));
    CHECK(group.streams().empty());
    // 引导前的普通 bind 允许拿到空流句柄；它不构成“已确认”。
    auto bound_a = group.bind(a);
    REQUIRE(bound_a);
    CHECK((*bound_a)->head_seq() == 0);
    CHECK_FALSE((*bound_a)->committed_seq().has_value());
    CHECK_FALSE(group.contains(a));
    const auto premature = group.bind_confirmed(a);
    REQUIRE_FALSE(premature);
    CHECK(premature.error().code == "logdb:not-found");

    std::array first{fact(a, 0)};
    std::array second{fact(b, 0)};
    std::array batches{JournalBatch{first}, JournalBatch{second}};
    const auto before = group.sync_attempts();
    auto committed = group.commit_bootstrap(batches);
    REQUIRE(committed);
    CHECK(*committed == 2);
    CHECK(group.sync_attempts() - before == 1);
    CHECK(first[0].prev_hash == oly::events::genesis_prev_hash);
    CHECK(second[0].prev_hash == oly::events::genesis_prev_hash);
    CHECK(group.contains(a));
    CHECK(group.contains(b));
    // bind 与提交共享同一权威游标，无需重绑即可看到新确认前缀。
    CHECK((*bound_a)->head_seq() == 1);
    CHECK((*bound_a)->durable_seq() == 0);
    CHECK(group.streams().size() == 2);

    auto confirmed_b = group.bind_confirmed(b);
    REQUIRE(confirmed_b);
    CHECK((*confirmed_b)->head_seq() == 1);
    CHECK((*confirmed_b)->durable_seq() == 0);
    const auto range = (*confirmed_b)->read_range(0, 10);
    REQUIRE(range);
    REQUIRE(range->size() == 1);
    CHECK(range->front().stream == b);
}

TEST_CASE("group segment log bind_confirmed reports unknown streams as not found",
          "[logdb][group]") {
    const TempGroupRoot temp;
    auto opened = GroupSegmentLog::open(temp.path, options_for(0, 1));
    REQUIRE(opened);
    auto& group = **opened;
    const auto unknown = stream(StreamKind::Session, 7);
    const auto missing = group.bind_confirmed(unknown);
    REQUIRE_FALSE(missing);
    CHECK(missing.error().code == "logdb:not-found");
    CHECK_FALSE(group.contains(unknown));

    // 预留空游标不会把流变成“已确认”，所以再次确认查询仍然拒绝。
    auto pending = group.bind(unknown);
    REQUIRE(pending);
    CHECK((*pending)->head_seq() == 0);
    const auto still_missing = group.bind_confirmed(unknown);
    REQUIRE_FALSE(still_missing);
    CHECK(still_missing.error().code == "logdb:not-found");
}

TEST_CASE("group segment log drops only an incomplete active tail when reopened",
          "[logdb][group][tail]") {
    const TempGroupRoot temp;
    auto options = options_for(0, 1);
    options.journal.max_group_bytes = 400;
    options.journal.max_file_bytes = 4096;   // keep both groups in the base segment
    options.journal.max_segments = 8;
    const auto a = stream(StreamKind::Session, 1);
    const auto b = stream(StreamKind::Identity, 1);
    std::uint64_t clean_size = 0;
    {
        auto opened = GroupSegmentLog::open(temp.path, options);
        REQUIRE(opened);
        auto& group = **opened;
        std::array a0{fact(a, 0)};
        std::array b0{fact(b, 0)};
        std::array batches{JournalBatch{a0}, JournalBatch{b0}};
        auto committed = group.commit_bootstrap(batches);
        REQUIRE(committed);
        CHECK(*committed == 2);
        clean_size = std::filesystem::file_size(temp.path);
        CHECK(clean_size > 0);
        (*opened).reset();
    }
    {
        // 模拟 sync 前崩溃留下的半个帧：只追加少量残字节。
        std::ofstream tail(temp.path, std::ios::binary | std::ios::app);
        REQUIRE(tail);
        std::array<char, 7> torn{};
        torn.fill('\x7f');
        tail.write(torn.data(), static_cast<std::streamsize>(torn.size()));
        REQUIRE(tail.good());
    }
    CHECK(std::filesystem::file_size(temp.path) == clean_size + 7);

    auto reopened = GroupSegmentLog::open(temp.path, options);
    REQUIRE(reopened);
    // 只截掉不完整尾，完整组前缀原样保留。
    CHECK(std::filesystem::file_size(temp.path) == clean_size);
    auto& group = **reopened;
    CHECK(group.contains(a));
    CHECK(group.contains(b));
    auto bound = group.bind_confirmed(a);
    REQUIRE(bound);
    CHECK((*bound)->durable_seq() == 0);
    const auto visible = (*bound)->read_range(0, 10);
    REQUIRE(visible);
    REQUIRE(visible->size() == 1);
    CHECK(visible->front().stream == a);

    // 截断后仍可继续按下一 seq 追加，链从已确认前缀继续。
    std::array a1{fact(a, 1)};
    std::array b1{fact(b, 1)};
    std::array continuation{JournalBatch{a1}, JournalBatch{b1}};
    const auto before = group.sync_attempts();
    auto committed = group.commit_bootstrap(continuation);
    REQUIRE(committed);
    CHECK(*committed == 2);
    CHECK(group.sync_attempts() - before == 1);
    CHECK((*bound)->durable_seq() == 1);
    CHECK(std::filesystem::file_size(temp.path) > clean_size);
}

TEST_CASE("group segment log delegates seal and drain lifecycle", "[logdb][group]") {
    const TempGroupRoot temp;
    auto opened = GroupSegmentLog::open(temp.path, options_for(0, 1));
    REQUIRE(opened);
    auto& group = **opened;
    // 引导阶段既不是 live 也不可密封，避免绕过 writer lane 的激活步骤。
    CHECK_FALSE(group.seal());
    const auto owner = std::make_shared<const int>(0);
    REQUIRE(group.domain().activate(owner).has_value());
    CHECK(group.seal());
    CHECK_FALSE(group.seal());
    CHECK(group.finish_drain());
    CHECK_FALSE(group.finish_drain());
}

TEST_CASE("group segment log exposes journal status and shard identity", "[logdb][group]") {
    const TempGroupRoot temp;
    auto options = options_for(2, 4);
    options.journal.max_file_bytes = 1u << 20;
    options.journal.max_group_bytes = 64u << 10;
    options.journal.max_segments = 8;
    auto opened = GroupSegmentLog::open(temp.path, options);
    REQUIRE(opened);
    auto& group = **opened;
    CHECK(group.path() == temp.path);
    CHECK(group.shard_index() == 2);
    CHECK(group.journal_count() == 4);
    CHECK(&group.domain() == group.share_domain().get());

    const auto status = group.status();
    CHECK(status.active_segment == 0);
    CHECK(status.segment_count == 1);
    CHECK(status.live_segments == 1);
    CHECK(status.max_file_bytes == options.journal.max_file_bytes);
    CHECK(status.max_group_bytes == options.journal.max_group_bytes);
    CHECK(status.max_segments == options.journal.max_segments);
    CHECK(status.capacity_bytes ==
          options.journal.max_file_bytes * options.journal.max_segments);
    CHECK(status.archive_root.empty());
}
