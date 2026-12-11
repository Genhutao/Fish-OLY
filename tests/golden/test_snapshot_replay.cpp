// 黄金场景（13 §1 M0 退出标准）：重启不丢世界（05 §5–6）。
//  阶段 A：装配 → 用户插话 → 12 拍 → 拍快照 → 再走 4 拍（快照落后 head，合法）；
//  阶段 B：换注册表 + 重开存储 → recover（快照 + 补缺口）→ 幂等集重建校验
//          → 续演至 30 拍收尾；与"无快照全量重放"逐条一致；
//  阶段 C：最新快照损坏 → 回退旧锚 → 恢复仍完整（尾部重放补齐）。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/autonomy.hpp>
#include <oly/session/replay.hpp>
#include <oly/session/session_runtime.hpp>
#include <oly/session/snapshot.hpp>

#include <oly/codec/codec.hpp>
#include <oly/core/hash.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}
SessionId sid_of(std::string_view s) {
    return SessionId::from_string(s).value();
}

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kAlice = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
constexpr const char* kBob = "01ARZ3NDEKTSV4RRFFQ69G5FCX";
constexpr const char* kSess = "01ARZ3NDEKTSV4RRFFQ69G5FDY";

// 世界装配（各阶段独立重建；canon/成员属身份域，由调用方先行装配）
void build_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    for (const auto [id, name] : {std::pair{pid_of(kAlice), "苍月千鹤"}, std::pair{pid_of(kBob), "白昼·艾尔"}}) {
        domain::Principal p;
        p.id = id;
        p.kind = domain::PrincipalKind::Persona;
        p.owner = pid_of(kRoot);
        REQUIRE(reg.add_principal(p).has_value());
        REQUIRE(reg.add_persona(id, pid_of(kRoot), domain::CardBody{name, "锚", ""}).has_value());
    }
    domain::Session s;
    s.id = sid_of(kSess);
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院：青石铺地，桂影婆娑。";
    s.members.push_back(domain::Member{s.owner, domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    s.members.push_back(domain::Member{pid_of(kBob), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

// 驱动更新一半后挂起，不产生事实；单靠日志位点无法识别这种半拍。
class SuspendedScoringDriver final : public session::AutonomyDriver {
public:
    explicit SuspendedScoringDriver(boost::asio::io_context& io)
        : release_(io, std::chrono::hours(1)) {}

    session::TickOutcome on_tick(const session::TickContext&) override { return {}; }

    boost::asio::awaitable<session::TickOutcome> async_tick(const session::TickContext&) override {
        scoring_.energy = 0.5f;
        boost::system::error_code ec;
        co_await release_.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
        scoring_.energy = 0.25f;
        co_return session::TickOutcome{};
    }

    bool export_scoring(session::ScoringState& out) const override {
        ++exports;
        out = scoring_;
        return true;
    }

    void release() { (void)release_.cancel(); }
    mutable unsigned exports = 0;

private:
    boost::asio::steady_timer release_;
    session::ScoringState scoring_;
};

std::vector<std::string> lines(const std::string& tag, const std::string& tail) {
    std::vector<std::string> out;
    for (int i = 0; i < 15; ++i) out.push_back("【" + tag + "】第" + std::to_string(i + 1) + tail);
    return out;
}

void write_snapshot_fixture(const std::filesystem::path& path, uint16_t version,
                            const std::vector<std::byte>& body) {
    std::filesystem::create_directories(path.parent_path());
    codec::Encoder frame;
    constexpr char magic[] = "OLYSNAP1";
    frame.raw({reinterpret_cast<const std::byte*>(magic), 8});
    frame.u16(version);
    frame.u32(static_cast<uint32_t>(body.size()));
    frame.content(sha256(body).bytes);
    frame.raw(body);
    const auto bytes = std::move(frame).take();
    std::ofstream f(path, std::ios::binary);
    REQUIRE(f.is_open());
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(f.good());
}

}   // namespace

TEST_CASE("黄金场景：快照 + 启动重放（重启不丢世界）", "[golden][snapshot]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-golden-snap-" + UlidFactory{}.next().str());
    const auto seg_dir = dir / "seg";
    const auto snap_dir = dir / "snap";
    constexpr uint64_t kPeriod = 1000;

    session::Command user_cmd;
    user_cmd.id = CommandId::from_string("01ARZ3NDEKTSV4RRFFQ69G5G2Z").value_or(CommandId{});
    user_cmd.actor = pid_of(kRoot);
    user_cmd.action = session::CmdAction::SendMessage;
    user_cmd.text = "（用户插话）两位继续。";

    // ── 阶段 A：创建 → 12 拍 → 快照 → 再 4 拍 ───────────────────────
    std::vector<domain::Msg> phase_a_messages;
    {
        domain::DomainRegistry reg;
        build_world(reg);
        auto store = logdb::SegmentStore::open(
            seg_dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
        REQUIRE(store.has_value());

        exec::TickWheel wheel_a;
        session::SessionRuntime::Deps deps{reg, *store, wheel_a, kPeriod, snap_dir};
        auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
        REQUIRE(rt.has_value());

        rt->attach_autonomy(pid_of(kAlice),
                            std::make_unique<session::ScriptedDriver>(lines("千鹤", "夜：月色未变。"), 2, 0));
        rt->attach_autonomy(pid_of(kBob),
                            std::make_unique<session::ScriptedDriver>(lines("艾尔", "夜：光在燃烧！"), 2, 1));

        REQUIRE(rt->enqueue(user_cmd) == session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);

        uint64_t now = 0;
        for (int t = 1; t <= 12; ++t) {
            now += kPeriod;
            (void)rt->advance_clock(now);
            (void)rt->drain(64);
        }
        REQUIRE(rt->ticks() == 12);

        // 快照锚：seq=13（created+用户+12 消息），落后于未来 head 永远合法
        const auto anchor = rt->snapshot_now();
        REQUIRE(anchor.has_value());
        REQUIRE_FALSE(anchor->is_nil());
        auto snap = session::load_latest_snapshot(snap_dir);
        REQUIRE(snap.has_value());
        REQUIRE(snap->has_value());
        REQUIRE(snap->value().seq == 13);
        REQUIRE(snap->value().messages.size() == 13);
        REQUIRE(snap->value().ticks == 12);

        for (int t = 13; t <= 16; ++t) {
            now += kPeriod;
            (void)rt->advance_clock(now);
            (void)rt->drain(64);
        }
        phase_a_messages = reg.session(sid_of(kSess))->messages;
        REQUIRE(phase_a_messages.size() == 17);
        REQUIRE(store->committed_seq() == 17);
    }   // store/runtime 释放（文件锁）

    // ── 阶段 B：recover（快照 + 补缺口）→ 幂等集 → 续演至 30 拍 ──────
    std::vector<domain::Msg> phase_b_messages;
    {
        domain::DomainRegistry reg;
        build_world(reg);
        auto store = logdb::SegmentStore::open(
            seg_dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
        REQUIRE(store.has_value());
        REQUIRE(store->committed_seq() == 17);   // 续链重建游标

        exec::TickWheel wheel_b;
        session::SessionRuntime::Deps deps{reg, *store, wheel_b, kPeriod, snap_dir};
        auto rt = session::SessionRuntime::recover(sid_of(kSess), deps, 16000);
        REQUIRE(rt.has_value());
        REQUIRE(rt->ticks() == 16);
        REQUIRE(reg.session(sid_of(kSess))->messages == phase_a_messages);   // 快照+重放 == 停机前

        // 幂等集跨重启：停机前的命令 ID 仍被识别（04 §5 恰一次）
        REQUIRE(rt->enqueue(user_cmd) == session::SessionRuntime::Enqueue::Duplicate);

        // 脚本驱动续演：进度由 tick 确定性推导（05 §5：驱动状态不进快照）
        rt->attach_autonomy(
            pid_of(kAlice), std::make_unique<session::ScriptedDriver>(lines("千鹤", "夜：月色未变。"), 2, 0, 16));
        rt->attach_autonomy(
            pid_of(kBob), std::make_unique<session::ScriptedDriver>(lines("艾尔", "夜：光在燃烧！"), 2, 1, 16));

        uint64_t now = 16000;
        for (int t = 17; t <= 30; ++t) {
            now += kPeriod;
            (void)rt->advance_clock(now);
            (void)rt->drain(64);
        }
        phase_b_messages = reg.session(sid_of(kSess))->messages;
        REQUIRE(phase_b_messages.size() == 31);   // 用户 + 30 轮
        REQUIRE(rt->ticks() == 30);
        const auto final_anchor = rt->snapshot_now();
        REQUIRE(final_anchor.has_value());   // 收尾再拍一版（seq=31）
    }

    // ── 全量读回：链完整（created + 用户 + 30 消息 = 32 条）──────────
    {
        auto store = logdb::SegmentStore::open(
            seg_dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
        REQUIRE(store.has_value());
        const auto all = store->read_range(0, 10000);
        REQUIRE(all.has_value());
        REQUIRE(all->size() == 32);
        REQUIRE(all->back().seq == 31);   // 链尾 = 最后一条消息事实
    }

    // ── 阶段 B2：无快照全量重放 == 快照路径结果 ─────────────────────
    {
        domain::DomainRegistry reg;
        build_world(reg);
        auto store = logdb::SegmentStore::open(
            seg_dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
        REQUIRE(store.has_value());
        exec::TickWheel wheel_c;
        session::SessionRuntime::Deps deps{reg, *store, wheel_c, kPeriod, {}};   // 快照禁用
        const auto rt = session::SessionRuntime::recover(sid_of(kSess), deps, 30000);
        REQUIRE(rt.has_value());
        REQUIRE(rt->ticks() == 30);
        REQUIRE(reg.session(sid_of(kSess))->messages == phase_b_messages);
    }

    // ── 阶段 C：最新快照损坏 → 回退旧锚（seq=13）→ 恢复仍完整 ────────
    {
        const auto newest = snap_dir / "snap-0000000000000031.bin";
        {
            std::fstream f(newest, std::ios::binary | std::ios::in | std::ios::out);
            REQUIRE(f.is_open());
            f.seekg(60);   // 落在 body 区（首条消息之后）
            char c;
            f.get(c);
            f.seekp(60);
            f.put(static_cast<char>(c ^ 0xFF));
        }
        auto snap = session::load_latest_snapshot(snap_dir);
        REQUIRE(snap.has_value());
        REQUIRE(snap->has_value());
        REQUIRE(snap->value().seq == 13);   // 回退旧锚

        domain::DomainRegistry reg;
        build_world(reg);
        auto store = logdb::SegmentStore::open(
            seg_dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
        REQUIRE(store.has_value());
        exec::TickWheel wheel_d;
        session::SessionRuntime::Deps deps{reg, *store, wheel_d, kPeriod, snap_dir};
        const auto rt = session::SessionRuntime::recover(sid_of(kSess), deps, 40000);
        REQUIRE(rt.has_value());
        REQUIRE(rt->ticks() == 30);   // 尾部重放补齐
        REQUIRE(reg.session(sid_of(kSess))->messages == phase_b_messages);
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("显式快照拒绝半途挂起的拍，收尾后保留驱动态", "[golden][snapshot]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-snap-turn-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    const auto snaps = dir / "snap";
    {
        domain::DomainRegistry reg;
        build_world(reg);
        auto store = logdb::SegmentStore::open(
            dir / "seg", events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
        REQUIRE(store.has_value());
        exec::TickWheel wheel;
        boost::asio::io_context io;
        auto rt = session::SessionRuntime::create(sid, {reg, *store, wheel, 1000, snaps}, 0);
        REQUIRE(rt.has_value());
        auto driver = std::make_unique<SuspendedScoringDriver>(io);
        auto* observed = driver.get();
        rt->attach_autonomy(pid_of(kAlice), std::move(driver));

        auto tick = boost::asio::co_spawn(io, rt->async_on_tick(1000), boost::asio::use_future);
        io.poll();   // 驱动挂在定时器：尚没有事实，但驱动态和拍计数已部分更新
        REQUIRE(rt->ticks() == 1);
        REQUIRE(store->durable_seq() == 0);
        const auto declined = rt->snapshot_now();
        REQUIRE_FALSE(declined.has_value());
        REQUIRE(declined.error().code == "session:snapshot-busy");
        const auto migration = rt->begin_migration(1, pid_of(kRoot));
        REQUIRE_FALSE(migration.has_value());
        REQUIRE(migration.error().code == "session:migrate-busy");
        REQUIRE(observed->exports == 0);   // 检查必须早于驱动态导出
        REQUIRE_FALSE(std::filesystem::exists(snaps));

        observed->release();
        io.restart();
        io.poll();
        REQUIRE(tick.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
        REQUIRE(tick.get() == 0);
        REQUIRE(rt->snapshot_now().has_value());   // 显式离线快照保留 seq=0 兼容性
        const auto loaded = session::load_latest_snapshot(snaps);
        REQUIRE(loaded.has_value());
        REQUIRE(loaded->has_value());
        REQUIRE(loaded->value().seq == 0);
        REQUIRE(loaded->value().ticks == 1);
        REQUIRE(loaded->value().scoring.size() == 1);
        REQUIRE(loaded->value().scoring.front().second.energy == 0.25f);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("显式快照拒绝仅刷新页缓存的游标", "[golden][snapshot]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-snap-weak-sync-" + UlidFactory{}.next().str());
    const auto sid = sid_of(kSess);
    const auto snaps = dir / "snap";
    {
        domain::DomainRegistry reg;
        build_world(reg);
        logdb::StoreOptions opts;
        opts.fsync_on_commit = false;
        auto store = logdb::SegmentStore::open(
            dir / "seg", events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0, opts);
        REQUIRE(store.has_value());
        exec::TickWheel wheel;
        auto rt = session::SessionRuntime::create(sid, {reg, *store, wheel, 1000, snaps}, 0);
        REQUIRE(rt.has_value());
        session::Command cmd;
        cmd.actor = pid_of(kRoot);
        cmd.action = session::CmdAction::SendMessage;
        cmd.text = "仅刷新页缓存";
        REQUIRE(rt->enqueue(std::move(cmd)) == session::SessionRuntime::Enqueue::Ok);
        REQUIRE(rt->drain(64).has_value());
        REQUIRE(rt->committed_seq() == 1);
        REQUIRE(store->durable_seq() == 1);   // sync() 的投影仍会推进，但并未 fsync
        const auto declined = rt->snapshot_now();
        REQUIRE_FALSE(declined.has_value());
        REQUIRE(declined.error().code == "session:snapshot-unconfirmed");
        REQUIRE_FALSE(std::filesystem::exists(snaps));
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("快照恢复：导演注入只折叠锚后事实", "[golden][snapshot]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-snap-injected-" + UlidFactory{}.next().str());
    {
        const auto stream = events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()};
        auto store = logdb::SegmentStore::open(dir, stream, 0);
        REQUIRE(store.has_value());
        const auto actor = pid_of(kRoot);
        const auto fact = [&](uint64_t seq, std::string_view text) {
            codec::Encoder payload;
            payload.text("narration");
            payload.text(text);
            events::EventEnvelope e;
            e.stream = stream;
            e.seq = seq;
            e.type = "director.injected";
            e.actor = actor;
            e.payload_bin = std::move(payload).take();
            return e;
        };
        std::vector batch{fact(0, "锚前注入"), fact(1, "锚后注入")};
        REQUIRE(store->append(batch).has_value());

        session::SnapshotData snap;
        snap.seq = 0;
        snap.messages.push_back(domain::Msg{0, actor, "锚前注入"});
        const auto recovered = session::recover(*store, snap);
        const auto full = session::recover(*store, std::nullopt);
        REQUIRE(recovered.has_value());
        REQUIRE(full.has_value());
        REQUIRE(recovered->messages.size() == 2);
        REQUIRE(recovered->messages == full->messages);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

// ── P20 版本治理（M2-1 Gate B 形态首验）：v1 快照经相邻 upcaster 读入等价 ──
TEST_CASE("快照 v1 upcaster：旧格式读入等价（actor=nil，投影/锚不受影响）",
          "[golden][snapshot][p20]") {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() /
                     ("oly-snap-v1-" + UlidFactory{}.next().str());
    fs::create_directories(dir);

    // 手工编码 v1 帧：magic + ver=1 + body{seq,ticks,count,(seq,text)*} + sha256
    codec::Encoder body;
    body.u64(7);          // seq 锚
    body.u64(12);         // ticks
    body.u32(2);          // 消息数
    body.u64(1);
    body.text("（v1）月下之约。");
    body.u64(3);
    body.text("【千鹤】锚点未忘。");
    const auto body_bytes = std::move(body).take();
    const auto hash = sha256(body_bytes);

    codec::Encoder frame;
    const char kMagic[8] = {'O', 'L', 'Y', 'S', 'N', 'A', 'P', '1'};
    frame.raw({reinterpret_cast<const std::byte*>(kMagic), 8});
    frame.u16(1);   // v1
    frame.u32(static_cast<uint32_t>(body_bytes.size()));
    frame.content(hash.bytes);
    auto bytes = std::move(frame).take();
    bytes.insert(bytes.end(), body_bytes.begin(), body_bytes.end());

    const auto path = dir / "snap-0000000000000007.bin";
    {
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
    }

    const auto loaded = session::load_latest_snapshot(dir);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->has_value());
    const auto& s = loaded->value();
    REQUIRE(s.seq == 7);
    REQUIRE(s.ticks == 12);
    REQUIRE(s.messages.size() == 2);
    REQUIRE(s.messages[0].seq == 1);
    REQUIRE(s.messages[0].text == "（v1）月下之约。");
    REQUIRE(s.messages[1].seq == 3);
    REQUIRE(s.messages[1].text == "【千鹤】锚点未忘。");
    REQUIRE(s.messages[0].actor.is_nil());   // upcaster：v1 无 actor → nil（不回感知窗）
    REQUIRE(s.body_hash == ContentId::from_bytes(hash.bytes));

    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("快照 v5：同前缀完整身份的 presence 与 scoring 独立往返",
          "[golden][snapshot][identity]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-snap-full-id-" + UlidFactory{}.next().str());
    auto same_prefix = [](const std::uint8_t tail) {
        Ulid::Bytes bytes{};
        for (std::size_t i = 0; i < 8; ++i) bytes[i] = std::byte{0x2A};
        bytes[15] = static_cast<std::byte>(tail);
        return domain::PrincipalId::from_bytes(bytes);
    };
    const auto alice = same_prefix(0xFA);
    const auto bob = same_prefix(0xFB);
    REQUIRE(alice != bob);
    REQUIRE(std::equal(alice.bytes().begin(), alice.bytes().begin() + 8, bob.bytes().begin()));
    session::SnapshotData snap;
    snap.seq = 7;
    snap.presence = {{alice, {domain::PresenceMode::Solo, 11}},
                     {bob, {domain::PresenceMode::Dormant, 22}}};
    session::ScoringState a, b;
    a.energy = 0.25f;
    b.energy = 0.75f;
    snap.scoring = {{alice, a}, {bob, b}};
    REQUIRE(session::write_snapshot(dir, snap).has_value());
    {
        std::ifstream f(dir / "snap-0000000000000007.bin", std::ios::binary);
        std::array<std::byte, 10> header{};
        f.read(reinterpret_cast<char*>(header.data()), static_cast<std::streamsize>(header.size()));
        REQUIRE(f.good());
        codec::Decoder d(header);
        (void)d.raw(8);
        REQUIRE(d.u16() == 5);
    }
    const auto loaded = session::load_latest_snapshot(dir);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->has_value());
    const auto& back = loaded->value();
    REQUIRE(back.presence.size() == 2);
    CHECK(back.presence[0].first == alice);
    CHECK(back.presence[0].second.mode == domain::PresenceMode::Solo);
    CHECK(back.presence[0].second.since_tick == 11);
    CHECK(back.presence[1].first == bob);
    CHECK(back.presence[1].second.mode == domain::PresenceMode::Dormant);
    CHECK(back.presence[1].second.since_tick == 22);
    REQUIRE(back.scoring.size() == 2);
    CHECK(back.scoring[0].first == alice);
    CHECK(back.scoring[0].second == a);
    CHECK(back.scoring[1].first == bob);
    CHECK(back.scoring[1].second == b);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("旧快照 v3/v4：丢弃前缀 presence 并从锚前完整身份事件恢复",
          "[golden][snapshot][identity]") {
    for (const uint16_t version : {uint16_t{3}, uint16_t{4}}) {
        const auto dir = std::filesystem::temp_directory_path() /
                         ("oly-snap-legacy-presence-" + UlidFactory{}.next().str());
        const auto snap_dir = dir / "snap";
        const auto alice = pid_of(kAlice);
        const auto bob = pid_of(kBob);
        codec::Encoder body;
        body.u64(1);
        body.u64(0);
        body.u32(0);   // messages
        body.u32(1);   // 旧缓存无法区分 alice 与 bob；故意写与事实不同的值。
        body.u64(domain::ulid_key(alice));
        body.u8(static_cast<uint8_t>(domain::PresenceMode::Social));
        body.u64(999);
        if (version >= 4) body.u32(0);   // 无不可重建的驱动态
        write_snapshot_fixture(snap_dir / "snap-0000000000000001.bin", version,
                               std::move(body).take());
        const auto loaded = session::load_latest_snapshot(snap_dir);
        REQUIRE(loaded.has_value());
        REQUIRE(loaded->has_value());
        CHECK(loaded->value().presence.empty());
        {
            const auto stream = events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()};
            auto store = logdb::SegmentStore::open(dir / "seg", stream, 0);
            REQUIRE(store.has_value());
            std::vector<events::EventEnvelope> batch;
            for (const auto [who, mode] :
                 {std::pair{alice, domain::PresenceMode::Solo},
                  std::pair{bob, domain::PresenceMode::Dormant}}) {
                events::EventEnvelope e;
                e.stream = stream;
                e.seq = batch.size();
                e.type = "presence.mode_changed";
                codec::Encoder p;
                p.ulid(who.bytes());
                p.u8(static_cast<uint8_t>(mode));
                p.text("explicit");
                p.u64(10 + e.seq);
                e.payload_bin = std::move(p).take();
                batch.push_back(std::move(e));
            }
            REQUIRE(store->append(batch).has_value());
            const auto recovered = session::recover(*store, loaded->value());
            const auto full = session::recover(*store, std::nullopt);
            REQUIRE(recovered.has_value());
            REQUIRE(full.has_value());
            REQUIRE(recovered->presence.size() == 2);
            REQUIRE(recovered->presence.find(alice) != recovered->presence.end());
            REQUIRE(recovered->presence.find(bob) != recovered->presence.end());
            REQUIRE(full->presence.find(alice) != full->presence.end());
            REQUIRE(full->presence.find(bob) != full->presence.end());
            CHECK(recovered->presence.find(alice)->second.mode == domain::PresenceMode::Solo);
            CHECK(recovered->presence.find(alice)->second.since_tick == 10);
            CHECK(recovered->presence.find(bob)->second.mode == domain::PresenceMode::Dormant);
            CHECK(recovered->presence.find(bob)->second.since_tick == 11);
            CHECK(full->presence.find(alice)->second.mode == recovered->presence.find(alice)->second.mode);
            CHECK(full->presence.find(bob)->second.mode == recovered->presence.find(bob)->second.mode);
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
}

TEST_CASE("快照 v4：非空前缀 scoring 显式拒绝身份升级且不回退旧锚",
          "[golden][snapshot][identity]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-snap-legacy-scoring-" + UlidFactory{}.next().str());
    codec::Encoder older;
    older.u64(0);
    older.u64(0);
    older.u32(0);
    write_snapshot_fixture(dir / "snap-0000000000000000.bin", 1, std::move(older).take());
    codec::Encoder body;
    body.u64(1);
    body.u64(0);
    body.u32(0);
    body.u32(0);
    body.u32(1);
    body.u64(domain::ulid_key(pid_of(kAlice)));
    body.u32(std::bit_cast<uint32_t>(0.25f));
    body.u32(0);
    body.u32(0);
    body.u32(0);
    write_snapshot_fixture(dir / "snap-0000000000000001.bin", 4, std::move(body).take());
    const auto loaded = session::load_latest_snapshot(dir);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error().code == "snapshot:identity-upgrade");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
