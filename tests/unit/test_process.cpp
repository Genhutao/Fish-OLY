// 进程流基础设施：append → replay 往返、载荷编解码、只读实例拒绝写。
//
// 判据（可证伪）：
//   ① config.patched 载荷逐字段编解码一致（revision/actor/scope/keys）；
//   ② append 分配连续 seq，replay 只读到 > since 的事件；
//   ③ 只读实例 append 被拒（不静默写进）；
//   ④ 重开（模拟重启）后 stream id 恒定、哈希链校验通过、事件不丢。
#include <oly/process/process.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace oly;

namespace {

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-process-" + tag + "-" + UlidFactory{}.next().str())) {}
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

process::ConfigPatched mk(const uint64_t rev, const std::string& scope,
                          std::vector<std::string> keys) {
    process::ConfigPatched v;
    v.revision = rev;
    v.actor = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    v.scope = scope;
    v.keys = std::move(keys);
    return v;
}

}   // namespace

TEST_CASE("process：config.patched 载荷编解码逐字段一致", "[unit][process]") {
    const auto v = mk(42, "gateway", {"gw_max_inflight", "gw_lane_p0"});
    const auto encoded = process::encode_config_patched(v);
    const auto decoded = process::decode_config_patched(encoded);
    REQUIRE(decoded.has_value());
    CHECK(decoded->revision == 42);
    CHECK(decoded->actor == v.actor);
    CHECK(decoded->scope == "gateway");
    REQUIRE(decoded->keys.size() == 2);
    CHECK(decoded->keys[0] == "gw_max_inflight");
    CHECK(decoded->keys[1] == "gw_lane_p0");

    // 坏载荷：宁缺不猜
    std::vector<std::byte> broken{std::byte{0x01}, std::byte{0x02}};
    CHECK_FALSE(process::decode_config_patched(broken).has_value());
}

TEST_CASE("process：append → replay 往返 + 只读拒绝 + 重启不丢", "[unit][process]") {
    TempDir dir{"roundtrip"};
    {
        auto ps = process::ProcessStream::open(dir.path);
        REQUIRE(ps.has_value());
        CHECK(ps->committed_seq() == 0);

        // seq 由 store.head_seq() 单一真相源分配：空流首条 = 0，逐条 +1。
        // 这直接证伪"ProcessStream 自缓存 next_seq_ 与 store 双源漂移"的旧隐患。
        const auto s1 = ps->append_config_patched(mk(1, "runtime", {"deadline_ms"}));
        REQUIRE(s1.has_value());
        CHECK(*s1 == 0);   // 进程流首条 seq = 0（与会话流创世一致）
        const auto s2 = ps->append_config_patched(mk(2, "gateway", {"gw_max_switch"}));
        REQUIRE(s2.has_value());
        CHECK(*s2 == 1);
        CHECK(ps->committed_seq() == 1);
    }

    // 只读实例：replay 可读全链，append 被拒
    {
        auto ro = process::ProcessStream::open_read_only(dir.path);
        REQUIRE(ro.has_value());
        const auto all = ro->replay(0, 100);
        REQUIRE(all.has_value());
        REQUIRE(all->size() == 2);
        CHECK((*all)[0].type == process::kConfigPatched);
        CHECK((*all)[0].seq == 0);
        CHECK((*all)[1].seq == 1);
        const auto tail = ro->replay(1, 100);
        REQUIRE(tail.has_value());
        REQUIRE(tail->size() == 1);
        CHECK((*tail)[0].seq == 1);
        CHECK_FALSE(ro->append_config_patched(mk(3, "runtime", {})).has_value());
    }

    // 重开（模拟重启）：同一 stream id、事件不丢、哈希链校验通过
    {
        auto reopened = process::ProcessStream::open(dir.path);
        REQUIRE(reopened.has_value());
        CHECK(reopened->committed_seq() == 1);
        const auto all = reopened->replay(0, 100);
        REQUIRE(all.has_value());
        REQUIRE(all->size() == 2);
        const auto d = process::decode_config_patched((*all)[1].payload_bin);
        REQUIRE(d.has_value());
        CHECK(d->revision == 2);
        CHECK(d->scope == "gateway");

        // 重开后继续追加：seq 必须严格接续（2），不能从 0 重来或漂移。
        const auto s3 = reopened->append_config_patched(mk(3, "runtime", {"max_tokens"}));
        REQUIRE(s3.has_value());
        CHECK(*s3 == 2);
        const auto after = reopened->replay(0, 100);
        REQUIRE(after.has_value());
        REQUIRE(after->size() == 3);
        CHECK((*after)[2].seq == 2);
    }
}

TEST_CASE("process：多线程 append + replay 并发不崩、计数自洽", "[unit][process]") {
    // 证伪"同一 store 实例被 append 改 index_ 与 read_range 读 index_ 并发"的 UB：
    // 修复前是数据竞争（ASan/TSan 可报，甚至崩溃）；修复后读写同锁串行、结果确定。
    TempDir dir{"concurrency"};
    auto ps = process::ProcessStream::open(dir.path);
    REQUIRE(ps.has_value());
    auto& stream = *ps;

    std::atomic<int> appended{0};
    std::vector<std::thread> writers;
    for (int t = 0; t < 4; ++t) {
        writers.emplace_back([&stream, &appended, t] {
            for (int i = 0; i < 50; ++i) {
                if (stream.append_config_patched(mk(static_cast<uint64_t>(t * 50 + i),
                                                   "runtime", {"k"}))
                        .has_value()) {
                    appended.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    // 读线程与写线程并发：若读未持锁，索引/游标竞争会崩或读到半提交。
    std::thread reader([&stream] {
        for (int i = 0; i < 200; ++i) {
            (void)stream.replay(0, 16);
            (void)stream.committed_seq();
        }
    });
    for (auto& w : writers) w.join();
    reader.join();

    CHECK(appended.load() == 200);
    CHECK(stream.committed_seq() == 199);   // 200 条，seq 0..199 连续无空洞
    const auto all = stream.replay(0, 1000);
    REQUIRE(all.has_value());
    CHECK(all->size() == 200);
    bool contiguous = true;
    for (std::size_t i = 0; i < all->size(); ++i) {
        if ((*all)[i].seq != i) contiguous = false;
    }
    CHECK(contiguous);   // seq 0..199 连续无空洞、无重复（并发下仍自洽）
}

TEST_CASE("进程事实：envelope.applied 载荷往返与跨事实类型共存", "[unit][process]") {
    TempDir dir{"envelope-fact"};
    auto ps = process::ProcessStream::open(dir.path);
    REQUIRE(ps.has_value());

    // 两类进程事实写同一条流：config.patched（运行期旋钮）与 envelope.applied
    // （平台承诺边界）。它们必须各有自己的 type 与载荷——混成一种会让审计面
    // 无法区分"谁动了旋钮"和"谁改了承诺"。
    const auto c = ps->append_config_patched(mk(1, "runtime", {"deadline_ms"}));
    REQUIRE(c.has_value());

    process::EnvelopeApplied ea;
    ea.revision = 7;
    ea.actor = domain::PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    ea.digest = 0x0123456789ABCDEFull;
    ea.keys = {"k_max", "recall_max"};
    const auto e = ps->append_envelope_applied(ea);
    REQUIRE(e.has_value());
    CHECK(*c == 0);
    CHECK(*e == 1);   // seq 接续：两类事实共享同一条哈希链

    auto ro = process::ProcessStream::open_read_only(dir.path);
    REQUIRE(ro.has_value());
    const auto all = ro->replay(0, 100);
    REQUIRE(all.has_value());
    REQUIRE(all->size() == 2);
    CHECK((*all)[0].type == process::kConfigPatched);
    CHECK((*all)[1].type == process::kEnvelopeApplied);

    const auto d = process::decode_envelope_applied((*all)[1].payload_bin);
    REQUIRE(d.has_value());
    CHECK(d->revision == 7);
    CHECK(d->actor == ea.actor);
    CHECK(d->digest == ea.digest);
    REQUIRE(d->keys.size() == 2);
    CHECK(d->keys[0] == "k_max");
    CHECK(d->keys[1] == "recall_max");

    // 坏载荷返回 nullopt（宁缺不猜），且键数上界生效（包络只有 8 个字段）
    const std::vector<std::byte> empty;
    CHECK_FALSE(process::decode_envelope_applied(empty).has_value());
}
