// R2 周期快照写者（docs/04-engineering.md）：把"写盘不占会话 loop"这条职责切分钉死。
// 断言写"应当是什么"：
//   ① 保留策略 = 每会话目录只留最近 keep 份（磁盘不随拍数单调增长）；
//   ② 队列满时丢最旧、不丢最新（快照是加速器，新者才有效）；
//   ③ 停机后不再受理（避免与析构竞态）；
//   ④ 写出的快照可被 load_latest_snapshot 读回（周期快照必须真的能加速恢复，
//      否则只是写了一堆没人能用的字节）。
#include <oly/core/ulid.hpp>
#include <oly/session/snapshot_writer.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

using namespace oly;

namespace {

std::filesystem::path unique_dir(std::string_view tag) {
    return std::filesystem::temp_directory_path() /
           ("oly-snapw-" + std::string(tag) + "-" + UlidFactory{}.next().str());
}

session::SnapshotData make_snap(const std::uint64_t seq) {
    session::SnapshotData s;
    s.seq = seq;
    s.ticks = seq * 2;
    s.messages.push_back(domain::Msg{seq, domain::PrincipalId{}, "m" + std::to_string(seq)});
    return s;
}

std::vector<std::uint64_t> seqs_in(const std::filesystem::path& dir) {
    std::vector<std::uint64_t> out;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return out;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.path().extension() != ".bin") continue;
        const auto stem = entry.path().stem().string();   // snap-0000000000000042
        if (stem.size() != 21 || !stem.starts_with("snap-")) continue;
        out.push_back(static_cast<std::uint64_t>(std::stoull(stem.substr(5))));
    }
    std::sort(out.begin(), out.end());
    return out;
}

}   // namespace

TEST_CASE("R2 写者：保留最近 keep 份且最新可读回", "[snapshot][writer]") {
    const auto dir = unique_dir("keep");
    session::SnapshotWriter::Options opt;
    opt.capacity = 16;
    opt.keep = 3;
    session::SnapshotWriter w(opt);

    for (std::uint64_t seq = 1; seq <= 5; ++seq) {
        REQUIRE(w.try_post(dir, make_snap(seq)));
    }
    w.wait_idle();

    REQUIRE(w.written() == 5);
    REQUIRE(w.failed() == 0);
    const auto seqs = seqs_in(dir);
    REQUIRE(seqs.size() == 3);                       // 保留策略生效
    REQUIRE(seqs == std::vector<std::uint64_t>{3, 4, 5});
    REQUIRE(w.pruned() == 2);

    // 写出来的必须是**可恢复**的快照，不是只写了个文件。
    const auto loaded = session::load_latest_snapshot(dir);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->has_value());
    REQUIRE(loaded->value().seq == 5);
    REQUIRE(loaded->value().ticks == 10);
    REQUIRE(loaded->value().messages.size() == 1);
    REQUIRE(loaded->value().messages.front().text == "m5");

    w.shutdown();
    REQUIRE_FALSE(w.try_post(dir, make_snap(6)));    // 停机后不受理
    REQUIRE(w.dropped() >= 1);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("R2 写者：队列满丢最旧，最新一份必定落盘", "[snapshot][writer]") {
    const auto dir = unique_dir("drop");
    session::SnapshotWriter::Options opt;
    opt.capacity = 1;   // 极小队列：制造背压
    opt.keep = 8;
    session::SnapshotWriter w(opt);

    for (std::uint64_t seq = 1; seq <= 8; ++seq) {
        (void)w.try_post(dir, make_snap(seq));   // 可能被丢，但绝不阻塞
    }
    w.wait_idle();

    // 无论丢弃多少，账要平：写入 + 丢弃 == 投递数（不静默丢失、不重复写）
    REQUIRE(w.written() + w.dropped() == 8);
    REQUIRE(w.written() >= 1);
    // 递送序保证：丢的是最旧，所以最后投递的 seq=8 一定在盘上。
    const auto loaded = session::load_latest_snapshot(dir);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->has_value());
    REQUIRE(loaded->value().seq == 8);

    w.shutdown();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
