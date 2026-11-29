// PG tierer（05 §8 归档分层器）单测。
// 验收：游标随镜像走、重启零重发；PG 不可用只 lag 增长不丢数据；
//   committed 游标纪律（未提交不镜像）；冷段上传。
#include <catch2/catch_test_macros.hpp>

#include "oly/archive/archive.hpp"
#include "oly/core/id.hpp"
#include "oly/events/envelope.hpp"

#include <map>
#include <string>
#include <vector>

using namespace oly;
using namespace oly::archive;
using namespace oly::events;

namespace {

// 静态初始化期构造：不得触碰 Catch2 断言（体外 REQUIRE = abort）
const SessionId kStream =
    SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();

EventEnvelope make_event(uint64_t seq, const std::string& type) {
    EventEnvelope e;
    e.stream = StreamRef{StreamKind::Session, kStream.bytes()};
    e.seq = seq;
    e.type = type;
    e.wall_ms = 1000 + static_cast<int64_t>(seq);
    seal(e);
    return e;
}

// 内存 PG fake：commit 即原子入档；down() 注入故障
class FakeSink final : public PgSink {
public:
    Result<void> begin_copy() override {
        if (down_) return unexpected(err("pg:down", "注入故障"));
        in_copy_ = true;
        return {};
    }
    Result<void> copy(std::span<const MirrorRow> rows) override {
        if (down_ || !in_copy_) return unexpected(err("pg:down", "注入故障"));
        staged_.insert(staged_.end(), rows.begin(), rows.end());
        return {};
    }
    Result<void> commit() override {
        if (down_ || !in_copy_) return unexpected(err("pg:down", "注入故障"));
        for (const auto& r : staged_) table_[r.seq] = r;
        in_copy_ = false;
        staged_.clear();
        return {};
    }
    std::optional<uint64_t> last_mirrored_seq() const override {
        return table_.empty() ? std::nullopt : std::optional{table_.rbegin()->first};
    }
    Result<void> attach_cold_segment(std::string_view name,
                                     std::span<const std::byte>) override {
        if (down_) return unexpected(err("pg:down", "注入故障"));
        ++cold_[std::string(name)];
        return {};
    }

    void down(bool d) { down_ = d; }
    std::map<uint64_t, MirrorRow> table_;      // seq → row（对账面）
    std::map<std::string, int> cold_;          // 冷段上传计数
    bool in_copy_ = false;
    bool down_ = false;
    std::vector<MirrorRow> staged_;
};

struct Fixture {
    std::vector<EventEnvelope> log;
    std::optional<uint64_t> committed;
    bool has_cold = false;

    EventSource source() {
        EventSource s;
        s.committed_seq = [this] { return committed; };
        s.read_range = [this](const uint64_t from, const std::size_t limit) {
            std::vector<EventEnvelope> out;
            for (const auto& e : log) {
                if (e.seq >= from && out.size() < limit) out.push_back(e);
            }
            return Result<std::vector<EventEnvelope>>{std::move(out)};
        };
        s.cold_segments = [this] {
            std::vector<std::pair<std::string, std::vector<std::byte>>> out;
            if (has_cold) out.emplace_back("seg-00000001.log", std::vector<std::byte>{});
            return out;
        };
        return s;
    }
};

}   // namespace

TEST_CASE("tierer 游标随镜像走：滞后镜像 + 零重发", "[pgtierer]") {
    Fixture fx;
    for (uint64_t i = 1; i <= 10; ++i) fx.log.push_back(make_event(i, "message.appended"));
    fx.committed = 6;                        // writer 完成游标：只镜像已提交部分
    FakeSink sink;
    Tierer tierer(fx.source(), sink);

    auto r = tierer.mirror();
    REQUIRE(r.has_value());
    CHECK(*r == 6);                          // 只镜像 committed 区间
    CHECK(sink.table_.size() == 6);
    CHECK(tierer.mirrored_seq() == 6);
    CHECK(tierer.lag() == 0);

    // writer 再提交 4 条 → 增量镜像，零重发
    fx.committed = 10;
    r = tierer.mirror();
    REQUIRE(r.has_value());
    CHECK(*r == 4);
    CHECK(sink.table_.size() == 10);
    CHECK(sink.table_.begin()->first == 1);  // 首条仍是 seq=1（无重发覆盖）
}

TEST_CASE("tierer 重启续接：sink 游标对齐，已镜像区间零重发", "[pgtierer]") {
    Fixture fx;
    for (uint64_t i = 1; i <= 20; ++i) fx.log.push_back(make_event(i, "message.appended"));
    fx.committed = 20;
    FakeSink sink;
    {
        Tierer tierer(fx.source(), sink);
        REQUIRE(tierer.mirror().has_value());
    }
    CHECK(sink.table_.size() == 20);

    // "重启"：新 Tierer 实例（本地游标丢失）+ 同 sink
    Tierer resumed(fx.source(), sink);
    CHECK(resumed.mirrored_seq() == std::nullopt);   // 本地游标空
    auto r = resumed.mirror();
    REQUIRE(r.has_value());
    CHECK(*r == 0);                          // sink 游标对齐 → 零重发
    CHECK(sink.table_.size() == 20);
    CHECK(resumed.lag() == 0);
}

TEST_CASE("tierer PG 不可用：lag 增长、数据不丢、恢复后追平", "[pgtierer]") {
    Fixture fx;
    for (uint64_t i = 1; i <= 12; ++i) fx.log.push_back(make_event(i, "message.appended"));
    fx.committed = 12;
    FakeSink sink;
    Tierer tierer(fx.source(), sink, TiererOptions{5, 1});

    REQUIRE(tierer.mirror().has_value());    // 镜像 5 条
    CHECK(tierer.mirrored_seq() == 5);
    CHECK(tierer.lag() == 7);

    sink.down(true);                         // PG 故障
    auto r = tierer.mirror();
    CHECK_FALSE(r.has_value());              // 显式失败（不吞错）
    CHECK(tierer.mirrored_seq() == 5);       // 游标不动
    CHECK(tierer.lag() == 7);                // 数据不丢
    CHECK(sink.table_.size() == 5);          // 半截不入档

    sink.down(false);                        // 恢复 → 追平
    r = tierer.mirror();
    REQUIRE(r.has_value());
    CHECK(*r == 5);
    CHECK(tierer.lag() == 2);                // 还剩 2 条（batch_rows=5）
    CHECK(sink.table_.size() == 10);
    r = tierer.mirror();                     // 再补余下 2 条
    REQUIRE(r.has_value());
    CHECK(*r == 2);
    CHECK(tierer.lag() == 0);
    CHECK(sink.table_.size() == 12);
}

TEST_CASE("tierer 纪律：无 committed 不镜像 + 冷段上传", "[pgtierer]") {
    Fixture fx;
    for (uint64_t i = 1; i <= 5; ++i) fx.log.push_back(make_event(i, "message.appended"));
    FakeSink sink;
    Tierer tierer(fx.source(), sink);

    auto r = tierer.mirror();                // committed 空 → 0 行
    REQUIRE(r.has_value());
    CHECK(*r == 0);
    CHECK(sink.table_.empty());

    fx.has_cold = true;
    CHECK(tierer.mirror_cold_segments() == 1);
    CHECK(sink.cold_.at("seg-00000001.log") == 1);
}

TEST_CASE("tierer 源回滚：committed 落后于镜像游标 → 宁拒勿猜", "[pgtierer]") {
    Fixture fx;
    for (uint64_t i = 1; i <= 8; ++i) fx.log.push_back(make_event(i, "message.appended"));
    fx.committed = 8;
    FakeSink sink;
    Tierer tierer(fx.source(), sink);
    REQUIRE(tierer.mirror().has_value());
    fx.committed = 4;                        // 源被截断/回滚
    auto r = tierer.mirror();
    CHECK_FALSE(r.has_value());
    CHECK(r.error().code == "archive:committed-behind");
}
