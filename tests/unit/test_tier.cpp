// 归档分层器（05 §8）单测。
// 验收：游标随镜像走、重启零重发；归档不可用只 lag 增长不丢数据；
//   持久游标纪律（未收口不镜像）；冷段上传；文件 sink 的崩溃/续接语义。
#include <catch2/catch_test_macros.hpp>

#include "oly/tier/file_sink.hpp"
#include "oly/tier/service.hpp"
#include "oly/tier/tier.hpp"
#include "oly/core/id.hpp"
#include "oly/core/ulid.hpp"
#include "oly/events/envelope.hpp"

#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace oly;
using namespace oly::tier;
using namespace oly::events;

namespace {

// 静态初始化期构造：不得触碰 Catch2 断言（体外 REQUIRE = abort）
const SessionId kStream =
    SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();
const SessionId kOther =
    SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FEZ").value();

EventEnvelope make_event(const uint64_t seq, const std::string& type,
                         const SessionId& sid = kStream) {
    EventEnvelope e;
    e.stream = StreamRef{StreamKind::Session, sid.bytes()};
    e.seq = seq;
    e.type = type;
    e.wall_ms = 1000 + static_cast<int64_t>(seq);
    seal(e);
    return e;
}

// 内存 sink fake（按流游标）：commit 即原子入档；down() 注入故障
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
    std::optional<uint64_t> last_mirrored_seq(const std::string_view stream) const override {
        std::optional<uint64_t> best;
        for (const auto& [seq, row] : table_) {
            if (row.stream == stream && (!best.has_value() || seq > *best)) best = seq;
        }
        return best;
    }
    Result<void> attach_cold_segment(std::string_view stream, std::string_view name,
                                     std::span<const std::byte>) override {
        if (down_) return unexpected(err("pg:down", "注入故障"));
        ++cold_[std::string(stream) + "|" + std::string(name)];
        return {};
    }

    void down(const bool d) { down_ = d; }
    std::map<uint64_t, MirrorRow> table_;   // seq → row（单流对账面）
    std::map<std::string, int> cold_;       // 冷段上传计数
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

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-tier-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

const std::string kKey = stream_key(StreamRef{StreamKind::Session, kStream.bytes()});

}   // namespace

TEST_CASE("tierer 游标随镜像走：滞后镜像 + 零重发", "[pgtierer]") {
    Fixture fx;
    for (uint64_t i = 0; i <= 9; ++i) fx.log.push_back(make_event(i, "message.appended"));
    fx.committed = 5;                        // 持久游标：只镜像已收口部分（seq 0..5）
    FakeSink sink;
    Tierer tierer(fx.source(), sink, kKey);

    auto r = tierer.mirror();
    REQUIRE(r.has_value());
    CHECK(*r == 6);                          // **含 seq=0**（seq 域从 0 起）
    CHECK(sink.table_.size() == 6);
    CHECK(sink.table_.begin()->first == 0);
    CHECK(tierer.mirrored_seq() == 5);
    CHECK(tierer.lag() == 0);

    // writer 再提交 4 条 → 增量镜像，零重发
    fx.committed = 9;
    r = tierer.mirror();
    REQUIRE(r.has_value());
    CHECK(*r == 4);
    CHECK(sink.table_.size() == 10);
    CHECK(sink.table_.begin()->first == 0);  // 首条仍是 seq=0（无重发覆盖）
}

TEST_CASE("tierer 重启续接：sink 游标对齐，已镜像区间零重发", "[pgtierer]") {
    Fixture fx;
    for (uint64_t i = 0; i <= 19; ++i) fx.log.push_back(make_event(i, "message.appended"));
    fx.committed = 19;
    FakeSink sink;
    {
        Tierer tierer(fx.source(), sink, kKey);
        REQUIRE(tierer.mirror().has_value());
    }
    CHECK(sink.table_.size() == 20);

    // "重启"：新 Tierer 实例（本地游标丢失）+ 同 sink
    Tierer resumed(fx.source(), sink, kKey);
    CHECK(resumed.mirrored_seq() == std::nullopt);   // 本地游标空
    auto r = resumed.mirror();
    REQUIRE(r.has_value());
    CHECK(*r == 0);                          // sink 游标对齐 → 零重发
    CHECK(sink.table_.size() == 20);
    CHECK(resumed.lag() == 0);
}

TEST_CASE("tierer 按流游标：两个流互不顶走对方游标", "[pgtierer]") {
    // 会话 A 已镜像到 seq=100；新流 B 从 seq=0 起 —— 单游标实现会把 B 的起点
    // 顶到 101，B 全部记录永不镜像（"新流一条都不归档"的静默缺陷）。
    Fixture fa;
    for (uint64_t i = 0; i <= 100; ++i) fa.log.push_back(make_event(i, "message.appended"));
    fa.committed = 100;
    FakeSink sink;
    Tierer a(fa.source(), sink, stream_key(StreamRef{StreamKind::Session, kStream.bytes()}));
    REQUIRE(a.mirror().has_value());
    REQUIRE(sink.table_.size() == 101);

    Fixture fb;
    for (uint64_t i = 0; i <= 2; ++i) {
        fb.log.push_back(make_event(i, "message.appended", kOther));
    }
    fb.committed = 2;
    Tierer b(fb.source(), sink, stream_key(StreamRef{StreamKind::Session, kOther.bytes()}));
    auto r = b.mirror();
    REQUIRE(r.has_value());
    CHECK(*r == 3);                          // B 的 3 条全部入档
    CHECK(b.mirrored_seq() == 2);
    CHECK(a.mirrored_seq() == 100);          // A 游标不受影响
}

TEST_CASE("tierer 归档不可用：lag 增长、数据不丢、恢复后追平", "[pgtierer]") {
    Fixture fx;
    for (uint64_t i = 0; i <= 11; ++i) fx.log.push_back(make_event(i, "message.appended"));
    fx.committed = 11;
    FakeSink sink;
    TiererOptions opt;
    opt.batch_rows = 5;
    Tierer tierer(fx.source(), sink, kKey, opt);

    REQUIRE(tierer.mirror().has_value());    // 镜像 5 条（seq 0..4）
    CHECK(tierer.mirrored_seq() == 4);
    CHECK(tierer.lag() == 7);

    sink.down(true);                         // 归档故障
    auto r = tierer.mirror();
    CHECK_FALSE(r.has_value());              // 显式失败（不吞错）
    CHECK(tierer.mirrored_seq() == 4);       // 游标不动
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

TEST_CASE("tierer 纪律：无持久游标不镜像 + 冷段按流上传", "[pgtierer]") {
    Fixture fx;
    for (uint64_t i = 0; i <= 4; ++i) fx.log.push_back(make_event(i, "message.appended"));
    FakeSink sink;
    Tierer tierer(fx.source(), sink, kKey);

    auto r = tierer.mirror();                // committed 空 → 0 行
    REQUIRE(r.has_value());
    CHECK(*r == 0);
    CHECK(sink.table_.empty());

    fx.has_cold = true;
    auto cold = tierer.mirror_cold_segments();
    REQUIRE(cold.has_value());
    CHECK(*cold == 1);
    CHECK(tierer.cold_uploaded() == 1);
    CHECK(sink.cold_.at(kKey + "|seg-00000001.log") == 1);
}

TEST_CASE("tierer 源回滚：持久游标落后于镜像游标 → 宁拒勿猜", "[pgtierer]") {
    Fixture fx;
    for (uint64_t i = 0; i <= 7; ++i) fx.log.push_back(make_event(i, "message.appended"));
    fx.committed = 7;
    FakeSink sink;
    Tierer tierer(fx.source(), sink, kKey);
    REQUIRE(tierer.mirror().has_value());
    fx.committed = 3;                        // 源被截断/回滚
    auto r = tierer.mirror();
    CHECK_FALSE(r.has_value());
    CHECK(r.error().code == "tier:committed-behind");
}

// ── 文件 sink：装配形态的游标/续接/崩溃语义 ─────────────────────────

TEST_CASE("file sink：批次入档、跨重启游标恢复、零重发", "[tiersink]") {
    TempDir dir{"reopen"};
    Fixture fx;
    for (uint64_t i = 0; i <= 7; ++i) fx.log.push_back(make_event(i, "message.appended"));
    fx.committed = 7;

    {
        auto sink = FileSink::open(dir.path);
        REQUIRE(sink.has_value());
        Tierer tierer(fx.source(), **sink, kKey);
        REQUIRE(tierer.mirror().has_value());
        CHECK((*sink)->rows() == 8);
        CHECK((*sink)->last_mirrored_seq(kKey) == 7);
    }
    // 重启：游标从文件内容派生（无第二份元数据）→ 已入档前缀零重发
    auto reopened = FileSink::open(dir.path);
    REQUIRE(reopened.has_value());
    CHECK((*reopened)->rows() == 8);
    CHECK((*reopened)->last_mirrored_seq(kKey) == 7);
    Tierer again(fx.source(), **reopened, kKey);
    auto r = again.mirror();
    REQUIRE(r.has_value());
    CHECK(*r == 0);
    CHECK((*reopened)->rows() == 8);
}

TEST_CASE("file sink：尾部半行截断后才继续追加（不粘连）", "[tiersink]") {
    TempDir dir{"torn"};
    {
        auto sink = FileSink::open(dir.path);
        REQUIRE(sink.has_value());
        Fixture fx;
        for (uint64_t i = 0; i <= 2; ++i) fx.log.push_back(make_event(i, "message.appended"));
        fx.committed = 2;
        Tierer tierer(fx.source(), **sink, kKey);
        REQUIRE(tierer.mirror().has_value());
    }
    // 模拟断电：追加半行（无换行）
    {
        std::ofstream out(dir.path / "events.jsonl", std::ios::binary | std::ios::app);
        REQUIRE(out.good());
        out << "3\t" << kKey << "\tmessage.app";
        out.flush();
        REQUIRE(out.good());
    }
    auto sink = FileSink::open(dir.path);
    REQUIRE(sink.has_value());
    CHECK((*sink)->rows() == 3);                  // 半行不计入
    CHECK((*sink)->last_mirrored_seq(kKey) == 2);

    Fixture fx;
    for (uint64_t i = 0; i <= 3; ++i) fx.log.push_back(make_event(i, "message.appended"));
    fx.committed = 3;
    Tierer tierer(fx.source(), **sink, kKey);
    REQUIRE(tierer.mirror().has_value());
    CHECK((*sink)->rows() == 4);                  // 追加的是 seq=3 一整行
    auto again = FileSink::open(dir.path);
    REQUIRE(again.has_value());
    CHECK((*again)->rows() == 4);                 // 重开仍可解析（无粘连行）
}

TEST_CASE("file sink：坏行 = 打开失败（不静默跳过）", "[tiersink]") {
    TempDir dir{"corrupt"};
    std::error_code ec;
    std::filesystem::create_directories(dir.path, ec);
    {
        std::ofstream out(dir.path / "events.jsonl", std::ios::binary | std::ios::trunc);
        REQUIRE(out.good());
        out << "not-a-seq\tstream\n";
        out.flush();
        REQUIRE(out.good());
    }
    auto sink = FileSink::open(dir.path);
    CHECK_FALSE(sink.has_value());
}

// ── 归档服务：注册表 + pass + 状态读面 ──────────────────────────────

TEST_CASE("tier service：多流注册、pass 追平、摘除后不再镜像", "[tierservice]") {
    TempDir dir{"service"};
    auto sink = FileSink::open(dir.path);
    REQUIRE(sink.has_value());
    TierService svc(**sink);

    Fixture fa;
    for (uint64_t i = 0; i <= 4; ++i) fa.log.push_back(make_event(i, "message.appended"));
    fa.committed = 4;
    const std::string key_a = stream_key(StreamRef{StreamKind::Session, kStream.bytes()});
    svc.attach(key_a, fa.source());

    Fixture fb;
    for (uint64_t i = 0; i <= 1; ++i) {
        fb.log.push_back(make_event(i, "message.appended", kOther));
    }
    fb.committed = 1;
    const std::string key_b = stream_key(StreamRef{StreamKind::Session, kOther.bytes()});
    svc.attach(key_b, fb.source());
    CHECK(svc.streams() == 2);

    CHECK(svc.run_once() == 7);
    const auto st = svc.status();
    REQUIRE(st.size() == 2);
    for (const auto& s : st) {
        CHECK(s.lag == 0);
        CHECK(s.committed.has_value());
        CHECK(s.mirrored.has_value());
        CHECK(s.committed == s.mirrored);
    }
    CHECK((*sink)->rows() == 7);

    // 新记录到达 → 下一轮增量
    fa.log.push_back(make_event(5, "message.appended"));
    fa.committed = 5;
    CHECK(svc.run_once() == 1);
    CHECK((*sink)->rows() == 8);

    CHECK(svc.detach(key_a));
    CHECK_FALSE(svc.detach(key_a));           // 幂等：第二次为 false
    CHECK(svc.streams() == 1);
    CHECK(svc.run_once() == 0);
    CHECK(svc.status().size() == 1);
}

TEST_CASE("tier service：归档线驱动冷段，失败显式可见", "[tierservice][cold]") {
    Fixture fx;
    for (uint64_t i = 0; i <= 2; ++i) fx.log.push_back(make_event(i, "message.appended"));
    fx.committed = 2;
    fx.has_cold = true;
    FakeSink sink;
    TierService svc(sink);
    svc.attach(kKey, fx.source());

    CHECK(svc.run_once() == 3);
    auto st = svc.status();
    REQUIRE(st.size() == 1);
    CHECK(st.front().cold_uploaded == 1);     // run_once 也上传冷段（非仅测试直调）
    CHECK(sink.cold_.at(kKey + "|seg-00000001.log") == 1);

    // lag 已为 0：第二轮只重投冷段，计数累计且不再增加镜像行数。
    CHECK(svc.run_once() == 0);
    CHECK(svc.status().front().cold_uploaded == 2);

    // 上传失败不能吞成"没有冷段"：sink 的错误码原样上抛（此处 FakeSink 注入 pg:down）
    sink.down(true);
    CHECK(svc.run_once() == 0);
    CHECK(svc.last_error().find("pg:down") != std::string::npos);
    CHECK(svc.status().front().cold_uploaded == 2);
}
