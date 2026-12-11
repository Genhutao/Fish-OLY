// 主备复制（M2 多节点·数据面）单测。
// 验收（每条都对应一条可证伪的实现承诺）：
//   ① 批量编解码：逐帧 hash 校验；截断/越界/坏帧/尾随字节一律拒绝；
//   ② 收包：重发幂等（回包丢失后的重投不该变成 seq-mismatch）、缺口显式失败、
//      链分叉拒绝（不"自愈"成两份各自合法的副本）；
//   ③ 发送：游标只认**备份的持久游标**（未收口 → 重发而不是推进）、失败不推进、
//      追平后零重发；
//   ④ 重启：游标从盘上派生（零重发）；备份比源新 → 显式错误（不猜）。
#include <catch2/catch_test_macros.hpp>

#include "oly/core/id.hpp"
#include "oly/core/ulid.hpp"
#include "oly/events/envelope.hpp"
#include "oly/logdb/store.hpp"
#include "oly/replica/replica.hpp"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <chrono>

using namespace oly;
using namespace oly::replica;
using namespace oly::events;

namespace {

const SessionId kSid = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();
const SessionId kOther = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FEZ").value();

std::string key_of(const SessionId& sid) {
    return events::stream_key(StreamRef{StreamKind::Session, sid.bytes()});
}

EventEnvelope make_event(const uint64_t seq, const SessionId& sid = kSid) {
    EventEnvelope e;
    e.stream = StreamRef{StreamKind::Session, sid.bytes()};
    e.seq = seq;
    e.type = "message.appended";
    e.wall_ms = 1000 + static_cast<int64_t>(seq);
    return e;
}

// 从 prev 起手工接一条链：复制收包侧必须看到**已封链**的记录（生产上这些记录
// 来自源段存储的 read_range）。未接链的 envelope 会被判 chain-mismatch。
std::vector<EventEnvelope> make_chain(const ContentId& prev, const uint64_t first_seq,
                                      const uint64_t n) {
    std::vector<EventEnvelope> out;
    ContentId head = prev;
    for (uint64_t i = 0; i < n; ++i) {
        EventEnvelope e = make_event(first_seq + i);
        e.prev_hash = head;
        seal(e);
        head = e.hash;
        out.push_back(e);
    }
    return out;
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-replica-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::shared_ptr<logdb::SegmentStore> make_store(const std::filesystem::path& dir,
                                                const SessionId& sid = kSid) {
    auto st = logdb::SegmentStore::open(dir / sid.str(),
                                        StreamRef{StreamKind::Session, sid.bytes()}, 0);
    REQUIRE(st.has_value());
    return std::make_shared<logdb::SegmentStore>(std::move(st.value()));
}

void append_n(const std::shared_ptr<logdb::SegmentStore>& st, const uint64_t first,
              const uint64_t n) {
    std::vector<EventEnvelope> batch;
    for (uint64_t i = 0; i < n; ++i) batch.push_back(make_event(first + i));
    REQUIRE(st->append(batch).has_value());
}

StreamSource source_of(const std::shared_ptr<logdb::SegmentStore>& st) {
    StreamSource s;
    s.durable_seq = [st] { return st->durable_seq(); };
    s.read_range = [st](const uint64_t from, const std::size_t limit) {
        return st->read_range(from, limit);
    };
    return s;
}

// 同进程的备份面（等价 rpc::LocalTransport 这一档）：cursor/append 直调收包侧。
class LoopShipper final : public Shipper {
public:
    explicit LoopShipper(Receiver& r) : r_(r) {}
    Result<std::optional<uint64_t>> durable_cursor(const std::string_view stream) override {
        return r_.durable_cursor(stream);
    }
    Result<void> append(const std::string_view stream, const std::string_view payload) override {
        if (fail_next > 0) {
            --fail_next;
            return unexpected(err("test:down", "injected transport failure"));
        }
        const auto r = r_.append(stream, payload);
        if (!r) return unexpected(r.error());
        return {};
    }
    int fail_next = 0;

private:
    Receiver& r_;
};

// 游标可控的备份面（用来构造"备份比源新"的分叉形态）。
class FixedCursorShipper final : public Shipper {
public:
    explicit FixedCursorShipper(const std::optional<uint64_t> cur) : cur_(cur) {}
    Result<std::optional<uint64_t>> durable_cursor(std::string_view) override { return cur_; }
    Result<void> append(std::string_view, std::string_view) override { return {}; }
    std::optional<uint64_t> cur_;
};

const StreamStatus* find_status(const std::vector<StreamStatus>& v, const std::string_view key) {
    for (const auto& s : v) {
        if (s.stream == key) return &s;
    }
    return nullptr;
}

}   // namespace

TEST_CASE("批量载荷：往返一致；截断/越界/坏帧/尾随字节一律拒绝", "[replica][batch]") {
    const auto batch = make_chain(genesis_prev_hash, 0, 3);

    const std::string payload = encode_batch(batch);
    const auto back = decode_batch(payload);
    REQUIRE(back.has_value());
    REQUIRE(back.value().size() == 3);
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(back.value()[i].seq == i);
        CHECK(back.value()[i].hash == batch[i].hash);   // 逐帧 hash 由 decode 校验
        CHECK(back.value()[i].prev_hash == batch[i].prev_hash);
        CHECK(back.value()[i].type == "message.appended");
    }

    // ① 截断：少一个字节 → 帧长度与剩余不符
    const auto cut = decode_batch(std::string_view(payload).substr(0, payload.size() - 1));
    CHECK_FALSE(cut.has_value());

    // ② 尾随字节：不是"忽略多余"，而是拒绝（帧边界必须精确）
    const auto trailing = decode_batch(payload + std::string(1, 'x'));
    CHECK_FALSE(trailing.has_value());

    // ③ 坏帧：改一个 payload 字节（hash 与规范字节不再一致）
    std::string tampered = payload;
    tampered[tampered.size() - 3] = static_cast<char>(0x7F);
    CHECK_FALSE(decode_batch(tampered).has_value());

    // ④ 空载荷 / 巨量 count：不得分配无界内存
    CHECK_FALSE(decode_batch("").has_value());
    std::string bomb(4, '\0');
    bomb[0] = static_cast<char>(0xFF);
    bomb[1] = static_cast<char>(0xFF);
    bomb[2] = static_cast<char>(0xFF);
    bomb[3] = static_cast<char>(0xFF);
    CHECK_FALSE(decode_batch(bomb).has_value());
}

TEST_CASE("收包：幂等重发、缺口失败、分叉拒绝、持久游标只在收口后推进",
          "[replica][receiver]") {
    const TempDir dir("recv");
    Receiver recv(dir.path);
    const auto key = key_of(kSid);

    const auto whole = make_chain(genesis_prev_hash, 0, 5);   // 一条完整链 0..4
    const std::vector<EventEnvelope> first(whole.begin(), whole.begin() + 3);
    // 收包只到页缓存：committed 前进，durable 不动（发送侧只认 durable）
    REQUIRE(recv.append(key, encode_batch(first)).has_value());
    CHECK(recv.durable_cursor(key) == std::nullopt);
    REQUIRE(recv.store(key) != nullptr);
    CHECK(recv.store(key)->committed_seq() == std::optional<uint64_t>{2});

    REQUIRE(recv.sync_all().has_value());
    CHECK(recv.durable_cursor(key) == std::optional<uint64_t>{2});

    // 重发同一批（回包丢失后的重投）：幂等，不重复、不报错
    REQUIRE(recv.append(key, encode_batch(first)).has_value());
    CHECK(recv.store(key)->committed_seq() == std::optional<uint64_t>{2});
    CHECK(recv.streams().size() == 1);

    // 部分重叠：只追加尾部（尾部首条的 prev_hash 必须接上本地链头）
    const std::vector<EventEnvelope> more(whole.begin() + 2, whole.end());   // seq 2,3,4
    REQUIRE(recv.append(key, encode_batch(more)).has_value());
    CHECK(recv.store(key)->committed_seq() == std::optional<uint64_t>{4});

    // 缺口：跳过 seq=5 直接送 6 → 显式失败（复制里没有"本地补一条"）
    auto gap_batch = make_chain(whole.back().hash, 6, 1);   // 跳到 6（缺 5）
    const auto gap = recv.append(key, encode_batch(gap_batch));
    REQUIRE_FALSE(gap.has_value());
    CHECK(gap.error().code == "replica:seq-mismatch");

    // 分叉：seq 正确、prev_hash 接不上本地链头 → 拒绝（而不是静默重封成另一条链）
    EventEnvelope fork = make_event(5);
    fork.prev_hash = genesis_prev_hash;   // 人为打断链
    seal(fork);
    const auto split = recv.append(key, encode_batch(std::vector<EventEnvelope>{fork}));
    REQUIRE_FALSE(split.has_value());
    CHECK(split.error().code == "replica:chain-mismatch");

    // 非会话流显式拒绝（本批只复制会话流）
    const auto sealed_one = make_chain(genesis_prev_hash, 0, 1);
    const auto unsupported = recv.append(events::stream_key(StreamRef{StreamKind::Process, {}}),
                                         encode_batch(sealed_one));
    REQUIRE_FALSE(unsupported.has_value());
    CHECK(unsupported.error().code == "replica:unsupported-stream");
}

TEST_CASE("发送：只认备份持久游标——未收口重发、收口后零重发、失败不推进",
          "[replica][service]") {
    const TempDir dir("ship");
    auto src = make_store(dir.path / "src");
    append_n(src, 0, 4);   // 源 durable = 3

    Receiver recv(dir.path / "backup");
    LoopShipper shipper(recv);
    ReplicaService::Options opt;
    opt.interval_ms = 0;   // 手动 pass（测试要确定性）
    opt.batch_rows = 2;    // 单轮单批：一轮最多 2 条（游标只认备份持久值）
    ReplicaService svc(&shipper, opt);
    const auto key = key_of(kSid);
    svc.attach(key, source_of(src));

    // 本轮送第一批（0..1）
    CHECK(svc.run_once() == 2);
    // 备份未收口 → 持久游标仍空 → 下一轮**从原处重发同一窗口**（幂等，不是推进）。
    // 这一条是纪律②的可证伪面：若改成按本地游标推进，这里会返回 0 且备份缺一段。
    CHECK(svc.run_once() == 2);
    CHECK(recv.store(key)->committed_seq() == std::optional<uint64_t>{1});

    // 备份收口 → 游标推进 → 下一轮从 2 起
    REQUIRE(recv.sync_all().has_value());
    CHECK(recv.durable_cursor(key) == std::optional<uint64_t>{1});
    CHECK(svc.run_once() == 2);
    REQUIRE(recv.sync_all().has_value());
    CHECK(recv.durable_cursor(key) == std::optional<uint64_t>{3});
    CHECK(svc.run_once() == 0);   // 追平 → 零重发
    {
        const auto st = svc.status();
        const auto* row = find_status(st, key);
        REQUIRE(row != nullptr);
        CHECK(row->source == std::optional<uint64_t>{3});
        CHECK(row->mirrored == std::optional<uint64_t>{3});
        CHECK(row->lag == 0);
    }

    // 源增长 → 只送增量
    append_n(src, 4, 2);
    CHECK(svc.run_once() == 2);
    REQUIRE(recv.sync_all().has_value());
    CHECK(svc.run_once() == 0);
    CHECK(recv.store(key)->committed_seq() == std::optional<uint64_t>{5});

    // 传输失败：游标不推进、错误可见；恢复后从原处重试（零丢失）
    append_n(src, 6, 2);
    shipper.fail_next = 1;
    CHECK(svc.run_once() == 0);
    CHECK_FALSE(svc.last_error().empty());
    {
        const auto st = svc.status();
        const auto* row = find_status(st, key);
        REQUIRE(row != nullptr);
        CHECK(row->lag == 2);   // 两条未确认
    }
    CHECK(svc.run_once() == 2);
    REQUIRE(recv.sync_all().has_value());
    CHECK(svc.run_once() == 0);
    CHECK(recv.store(key)->committed_seq() == std::optional<uint64_t>{7});
}

TEST_CASE("发送只吃持久前缀：页缓存可见但未收口的记录不得进入副本",
          "[replica][durable]") {
    const TempDir dir("durable");
    auto src = make_store(dir.path / "src");
    std::vector<EventEnvelope> batch;
    batch.push_back(make_event(0));
    batch.push_back(make_event(1));
    // 两段式写：页缓存可见（committed 推进），但**没有收口**（durable 不动）。
    REQUIRE(src->write_batch(batch, /*page_flush=*/true).has_value());
    CHECK(src->committed_seq() == std::optional<uint64_t>{1});
    CHECK(src->durable_seq() == std::nullopt);

    Receiver recv(dir.path / "backup");
    LoopShipper shipper(recv);
    ReplicaService::Options opt;
    opt.interval_ms = 0;
    ReplicaService svc(&shipper, opt);
    const auto key = key_of(kSid);
    svc.attach(key, source_of(src));

    // ① 没有持久前缀 → 一条都不送；② 只是"问一句游标"不会在备份上建出空副本
    CHECK(svc.run_once() == 0);
    CHECK(recv.store(key) == nullptr);
    CHECK(recv.streams().empty());

    // 收口之后才允许进入副本（否则崩溃会留下"归档/副本里有、事实流里没有"的尾段）
    REQUIRE(src->sync().has_value());
    CHECK(svc.run_once() == 2);
    REQUIRE(recv.sync_all().has_value());
    CHECK(recv.durable_cursor(key) == std::optional<uint64_t>{1});
}

TEST_CASE("重启：备份游标从盘上派生（零重发）；备份超前 → 显式错误", "[replica][restart]") {
    const TempDir dir("restart");
    auto src = make_store(dir.path / "src");
    append_n(src, 0, 5);   // durable = 4

    const auto key = key_of(kSid);
    {
        Receiver recv(dir.path / "backup");
        LoopShipper shipper(recv);
        ReplicaService::Options opt;
        opt.interval_ms = 0;
        ReplicaService svc(&shipper, opt);
        svc.attach(key, source_of(src));
        CHECK(svc.run_once() == 5);
        REQUIRE(recv.sync_all().has_value());
        CHECK(recv.durable_cursor(key) == std::optional<uint64_t>{4});
    }

    // 新实例（= 备份进程重启）：游标从段存储派生，已镜像区间零重发
    Receiver fresh(dir.path / "backup");
    CHECK(fresh.durable_cursor(key) == std::optional<uint64_t>{4});
    LoopShipper shipper2(fresh);
    ReplicaService::Options opt2;
    opt2.interval_ms = 0;
    ReplicaService svc2(&shipper2, opt2);
    svc2.attach(key, source_of(src));
    CHECK(svc2.run_once() == 0);

    // 链逐字一致：备份读回的 hash 与源相同（分叉会在读时被链校验抓住）
    const auto from_src = src->read_range(0, 16);
    const auto from_bak = fresh.store(key)->read_range(0, 16);
    REQUIRE(from_src.has_value());
    REQUIRE(from_bak.has_value());
    REQUIRE(from_src->size() == from_bak->size());
    for (std::size_t i = 0; i < from_src->size(); ++i) {
        CHECK((*from_src)[i].hash == (*from_bak)[i].hash);
        CHECK((*from_src)[i].seq == (*from_bak)[i].seq);
    }

    // 备份比源新：分叉或接错节点 → 不猜、不下传、显式报错
    FixedCursorShipper ahead(std::optional<uint64_t>{9});
    ReplicaService::Options opt3;
    opt3.interval_ms = 0;
    ReplicaService svc3(&ahead, opt3);
    svc3.attach(key, source_of(src));
    CHECK(svc3.run_once() == 0);
    CHECK(svc3.last_error().find("replica:cursor-ahead") != std::string::npos);
}

TEST_CASE("流键：生成与解析同源（复制/归档/观测共用一份格式）", "[replica][key]") {
    const auto key = key_of(kSid);
    const auto back = events::parse_stream_key(key);
    REQUIRE(back.has_value());
    CHECK(back.value().kind == StreamKind::Session);
    CHECK(back.value().id == kSid.bytes());
    CHECK(events::stream_key(back.value()) == key);   // 往返闭合

    CHECK_FALSE(events::parse_stream_key("").has_value());
    CHECK_FALSE(events::parse_stream_key("1").has_value());
    CHECK_FALSE(events::parse_stream_key("9:00").has_value());
    CHECK_FALSE(events::parse_stream_key("1:zz").has_value());
    CHECK_FALSE(events::parse_stream_key("1:" + std::string(32, 'Z')).has_value());   // 非 hex
    CHECK(key != key_of(kOther));
}

TEST_CASE("备份侧 epoch 栅栏：旧主 append/cursor 被拒且不落盘",
          "[replica][fence]") {
    const TempDir temp("fence");
    ReceiverOptions opt;
    opt.epoch = 2;
    Receiver recv(temp.path, opt);
    REQUIRE(recv.adopt_epoch(2).has_value());

    const auto key = key_of(kSid);
    const auto chain = make_chain(genesis_prev_hash, 0, 2);
    const auto payload = encode_batch(chain);

    // 低 epoch 必须在解码/建流/写页缓存之前失败：旧主不应留下任何副本痕迹。
    const auto stale = recv.append(key, payload, 1);
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error().code == "replica:fenced");
    const auto stale_cursor = recv.durable_cursor(key, 1);
    REQUIRE_FALSE(stale_cursor.has_value());
    CHECK(stale_cursor.error().code == "replica:fenced");
    CHECK_FALSE(std::filesystem::exists(temp.path / kSid.str()));

    const auto accepted = recv.append(key, payload, 2);
    REQUIRE(accepted.has_value());
    CHECK(*accepted == 1);
    const auto cursor = recv.durable_cursor(key, 2);
    REQUIRE(cursor.has_value());
    // 页缓存 append 尚未 fsync；持久游标仍为空，直到 sync_all。
    CHECK_FALSE(cursor.value().has_value());
    REQUIRE(recv.sync_all().has_value());
    const auto durable = recv.durable_cursor(key, 2);
    REQUIRE(durable.has_value());
    CHECK(durable.value().has_value());

    // 重开只从盘上恢复最高 epoch：旧主重启仍被拒。
    Receiver reopened(temp.path);
    REQUIRE(reopened.adopt_epoch(0).has_value());
    CHECK(reopened.epoch() == 2);
    const auto after_restart = reopened.append(key, encode_batch(make_chain(
                                                     genesis_prev_hash, 0, 2)),
                                               1);
    REQUIRE_FALSE(after_restart.has_value());
    CHECK(after_restart.error().code == "replica:fenced");
}

TEST_CASE("复制线收到 fenced 后锁存，供 API 停止本地写",
          "[replica][fence]") {
    const TempDir temp("fenced-service");
    const auto st = make_store(temp.path / "src");
    append_n(st, 0, 1);

    class FencedShipper final : public Shipper {
    public:
        Result<std::optional<uint64_t>> durable_cursor(std::string_view) override {
            return unexpected(err("replica:fenced", "backup epoch is newer"));
        }
        Result<void> append(std::string_view, std::string_view) override { return {}; }
    } ship;
    ReplicaService service(&ship);
    service.attach(key_of(kSid), source_of(st));
    CHECK_FALSE(service.fenced());
    (void)service.run_once();
    CHECK(service.fenced());
    CHECK(service.last_error().find("fenced") != std::string::npos);
}

// ── P1-6 租约（写权栅栏的"活分区"那一半）──────────────────────────────────
// 旧 epoch 栅栏只挡"已知自己被取代"的主；分区中的旧主既收不到 409，也没有任何
// 观测面能告诉它该停。租约是唯一不依赖对端发话的刹车：它自己会过期。

namespace {

// 授予方可控的备份面：窗口与故障都可注入，好让"续租失败但未到期"与
// "窗口耗尽"两条路径分别可证伪。
class LeaseShipper final : public Shipper {
public:
    Result<std::optional<uint64_t>> durable_cursor(std::string_view) override {
        return std::optional<uint64_t>{};
    }
    Result<void> append(std::string_view, std::string_view) override { return {}; }
    Result<std::uint64_t> renew_lease() override {
        if (!lease_failure_code.empty()) {
            return unexpected(err(lease_failure_code, "injected lease failure"));
        }
        return lease_window;
    }
    std::uint64_t lease_window = 0;
    std::string lease_failure_code;   // 空 = 续租成功；否则作为错误码注入
};

}   // namespace

TEST_CASE("租约授予：只给已持有该代次的主；续租不能悄悄提升代次", "[replica][lease]") {
    const TempDir temp("lease-grant");
    auto wall = std::chrono::system_clock::time_point{std::chrono::seconds(1'700'000'000)};
    ReceiverOptions opt;
    opt.epoch = 1;
    opt.lease_ms = 1000;
    opt.wall_now = [&wall] { return wall; };
    Receiver recv(temp.path, opt);
    REQUIRE(recv.adopt_epoch(1).has_value());

    // 旧代次：明确 fenced（不是"没有租约可给"这种含糊结果）。
    const auto stale = recv.renew_lease(0);
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error().code == "replica:fenced");

    // 未持有的更高代次：续租不是晋升通道——提高 epoch 只能经 adopt_epoch。
    const auto future = recv.renew_lease(2);
    REQUIRE_FALSE(future.has_value());
    CHECK(future.error().code == "replica:epoch-not-owned");
    CHECK(recv.epoch() == 1);

    const auto granted = recv.renew_lease(1);
    REQUIRE(granted.has_value());
    CHECK(granted.value() == 1000);
    CHECK(recv.lease_until_unix_ms() ==
          std::chrono::duration_cast<std::chrono::milliseconds>(wall.time_since_epoch()).count() +
              1000);

    // 未启用租约（lease_ms=0）时返回 0：调用方据此不得宣称 fencing。
    ReceiverOptions plain;
    plain.epoch = 1;
    Receiver bare(temp.path, plain);
    const auto none = bare.renew_lease(1);
    REQUIRE(none.has_value());
    CHECK(none.value() == 0);
}

TEST_CASE("提升必须等旧租约过期：提升即接管是脑裂的充分条件", "[replica][lease]") {
    const TempDir temp("lease-hold");
    auto wall = std::chrono::system_clock::time_point{std::chrono::seconds(1'700'000'000)};
    ReceiverOptions opt;
    opt.epoch = 1;
    opt.lease_ms = 1000;
    opt.wall_now = [&wall] { return wall; };
    Receiver recv(temp.path, opt);
    REQUIRE(recv.adopt_epoch(1).has_value());
    REQUIRE(recv.renew_lease(1).has_value());

    // 旧主可能仍在写：此刻提升被拒，并报出还要等多久。
    const auto early = recv.adopt_epoch(2);
    REQUIRE_FALSE(early.has_value());
    CHECK(early.error().code == "replica:lease-hold");
    CHECK(recv.epoch() == 1);

    // 窗口一过，提升放行；旧租约同时作废（新代次不继承上一代的写窗口）。
    wall += std::chrono::milliseconds(1001);
    REQUIRE(recv.adopt_epoch(2).has_value());
    CHECK(recv.epoch() == 2);
    CHECK(recv.lease_until_unix_ms() == 0);
    const auto old = recv.renew_lease(1);
    REQUIRE_FALSE(old.has_value());
    CHECK(old.error().code == "replica:fenced");
}

TEST_CASE("租约跨重启仍生效：重启不重置旧主的可写窗口", "[replica][lease]") {
    const TempDir temp("lease-restart");
    auto wall = std::chrono::system_clock::time_point{std::chrono::seconds(1'700'000'000)};
    {
        ReceiverOptions opt;
        opt.epoch = 1;
        opt.lease_ms = 1000;
        opt.wall_now = [&wall] { return wall; };
        Receiver recv(temp.path, opt);
        REQUIRE(recv.adopt_epoch(1).has_value());
        REQUIRE(recv.renew_lease(1).has_value());
    }
    // 备份刚重启（还没来得及续租）：盘上的租约仍必须挡住过早提升，
    // 否则"重启一次"就成了绕过栅栏的捷径。
    ReceiverOptions opt;
    opt.lease_ms = 1000;
    opt.wall_now = [&wall] { return wall; };
    Receiver reopened(temp.path, opt);
    REQUIRE(reopened.adopt_epoch(0).has_value());
    CHECK(reopened.epoch() == 1);
    const auto blocked = reopened.adopt_epoch(2);
    REQUIRE_FALSE(blocked.has_value());
    CHECK(blocked.error().code == "replica:lease-hold");

    wall += std::chrono::milliseconds(1001);
    REQUIRE(reopened.adopt_epoch(2).has_value());
    CHECK(reopened.epoch() == 2);
}

TEST_CASE("主侧租约门：未续租/已过期停写，短暂抖动不停写，fenced 终局",
          "[replica][lease]") {
    LeaseShipper ship;
    auto now = std::chrono::steady_clock::time_point{};
    ReplicaService::Options opt;
    opt.lease_ms = 1000;
    opt.now = [&now] { return now; };
    ReplicaService service(&ship, opt);

    // 配置了窗口就是承诺：还没拿到租约之前一律 pending。
    CHECK(service.writes_blocked());
    CHECK(service.write_block_reason() == "lease-pending");
    CHECK(service.lease_remaining_ms() == 0);

    ship.lease_window = 800;
    (void)service.run_once();
    CHECK_FALSE(service.writes_blocked());
    CHECK(service.write_block_reason().empty());
    CHECK(service.lease_remaining_ms() == 800);
    CHECK(service.lease_supported());

    // 一次续租失败不该立刻停写：窗口是"容忍一次故障"的预算。
    ship.lease_failure_code = "replica:transport";
    now += std::chrono::milliseconds(100);
    (void)service.run_once();
    CHECK_FALSE(service.writes_blocked());
    CHECK(service.lease_remaining_ms() == 700);
    CHECK(service.last_error().find("lease") != std::string::npos);

    // 窗口耗尽：这就是活分区旧主的刹车，不需要任何人来告知。
    now += std::chrono::milliseconds(701);
    CHECK(service.writes_blocked());
    CHECK(service.write_block_reason() == "lease-expired");
    CHECK(service.lease_remaining_ms() == 0);

    // 恢复联系即自动回到可写（不需要重启）。
    ship.lease_failure_code.clear();
    (void)service.run_once();
    CHECK_FALSE(service.writes_blocked());
    CHECK(service.lease_remaining_ms() == 800);

    // fenced 是终局：即使租约还新鲜也必须停写。
    ship.lease_failure_code = "replica:fenced";
    (void)service.run_once();
    CHECK(service.fenced());
    CHECK(service.writes_blocked());
    CHECK(service.write_block_reason() == "fenced");
}

TEST_CASE("未配置租约窗口的节点保持旧形态：不因租约停写", "[replica][lease]") {
    LeaseShipper ship;
    ship.lease_window = 800;
    ReplicaService service(&ship);   // lease_ms 默认 0
    CHECK_FALSE(service.writes_blocked());
    (void)service.run_once();
    CHECK_FALSE(service.lease_supported());
    CHECK_FALSE(service.writes_blocked());
    CHECK(service.lease_remaining_ms() == 0);
}

// ── P1-6 quorum（多数派承诺）───────────────────────────────────────────────
// 单 peer 租约只能证明"备份在"；quorum 证明"多数派不再接受更低代次"。
// 任意两个多数派有交集 ⇒ 旧主的续租必然被至少一个已承诺新代次的节点拒绝。

namespace {

class QuorumShipper final : public Shipper {
public:
    Result<std::optional<uint64_t>> durable_cursor(std::string_view) override {
        return std::optional<uint64_t>{};
    }
    Result<void> append(std::string_view, std::string_view) override { return {}; }
    Result<std::uint64_t> renew_lease() override {
        if (!renew_error.empty()) return unexpected(err(renew_error, "injected renew failure"));
        return lease_window;
    }
    Result<void> promise(std::uint64_t) override {
        if (!promise_error.empty()) return unexpected(err(promise_error, "injected promise failure"));
        return {};
    }
    std::uint64_t lease_window = 800;
    std::string renew_error;
    std::string promise_error;
};

}   // namespace

TEST_CASE("quorum：承诺与续租都只认多数派，单个投票者可缺席", "[replica][quorum]") {
    QuorumShipper a;
    QuorumShipper b;
    auto now = std::chrono::steady_clock::time_point{};
    ReplicaService::Options opt;
    opt.lease_ms = 1000;
    opt.now = [&now] { return now; };
    opt.voters = {&a, &b};
    opt.quorum_epoch = 2;
    ReplicaService service(nullptr, opt);

    CHECK(service.quorum_enabled());
    CHECK(service.quorum_need() == 2);   // 总 3 节点（自己 + 2 voter），多数派 2
    CHECK(service.writes_blocked());     // 还没取得承诺

    // 一个投票者缺席仍能凑够多数派（3 节点容错 1）。
    b.promise_error = "test:down";
    REQUIRE(service.promise_quorum(2).has_value());
    // 多数派承诺后仍要等满旧窗：活分区的旧主可能还在自己的窗口里写。
    CHECK(service.write_block_reason() == "promotion-hold");
    now += std::chrono::milliseconds(1001);
    CHECK(service.write_block_reason() == "lease-pending");

    // 续租同样要多数派：两个都在 → 可写。
    (void)service.run_once();
    CHECK_FALSE(service.writes_blocked());
    CHECK(service.lease_remaining_ms() == 800);

    // 两个投票者都联系不上：只剩自己一票，窗口内不停写（抖动容忍），到期停。
    a.renew_error = "test:down";
    now += std::chrono::milliseconds(100);
    (void)service.run_once();
    CHECK_FALSE(service.writes_blocked());
    now += std::chrono::milliseconds(800);
    CHECK(service.writes_blocked());
    CHECK(service.write_block_reason() == "lease-expired");
}

TEST_CASE("quorum：拿不到多数派承诺就不可写；有人报告更高代次立即停写",
          "[replica][quorum]") {
    QuorumShipper a;
    QuorumShipper b;
    auto now = std::chrono::steady_clock::time_point{};
    ReplicaService::Options opt;
    opt.lease_ms = 1000;
    opt.now = [&now] { return now; };
    opt.voters = {&a, &b};
    opt.quorum_epoch = 3;
    ReplicaService service(nullptr, opt);

    a.promise_error = "test:down";
    b.promise_error = "test:down";
    const auto denied = service.promise_quorum(3);
    REQUIRE_FALSE(denied.has_value());
    CHECK(denied.error().code == "replica:quorum-unavailable");
    CHECK(service.write_block_reason() == "lease-pending");
    CHECK(service.last_error().find("quorum") != std::string::npos);

    b.promise_error.clear();
    REQUIRE(service.promise_quorum(3).has_value());
    now += std::chrono::milliseconds(1001);
    (void)service.run_once();
    CHECK_FALSE(service.writes_blocked());

    // 某个投票者已承诺更高代次：这不是"这次没续上"，而是终局，立即停写。
    a.renew_error = "replica:fenced";
    b.renew_error.clear();
    (void)service.run_once();
    CHECK(service.fenced());
    CHECK(service.write_block_reason() == "fenced");
}
