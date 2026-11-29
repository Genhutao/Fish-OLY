// P22 制品热重载：状态机 / 在途语义 / 坏制品回滚 / 重放取史 / flag 与回放禁用。
#include <oly/artifact/artifact.hpp>
#include <oly/codec/codec.hpp>
#include <oly/core/hash.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <string>

using namespace oly;

namespace {

ContentId cid_of(std::string_view s) {
    codec::Encoder e;
    e.text(std::string{s});
    return sha256(e.span());
}

artifact::Artifact mk(const std::string& id, const std::string& ver, const artifact::ArtifactKind k,
                      const std::vector<ContentId>& deps = {}) {
    artifact::Artifact a;
    a.id = cid_of(id);
    a.kind = k;
    a.version = artifact::parse_version(ver).value();
    a.compat = artifact::CompatRange{a.version.major, 0};
    a.deps = deps;
    a.signature = "sig:" + id;
    return a;
}

artifact::ArtifactSet set_of(std::vector<artifact::Artifact> items, uint64_t gen) {
    artifact::ArtifactSet s;
    s.generation = gen;
    s.items = std::move(items);
    (void)artifact::compute_set_hash(s);
    return s;
}

}   // namespace

TEST_CASE("P22 版本解析：严格三段，不猜后缀", "[unit][p22]") {
    REQUIRE(artifact::parse_version("1.2.3") == artifact::Version{1, 2, 3});
    REQUIRE(artifact::parse_version("0.0.1") == artifact::Version{0, 0, 1});
    REQUIRE_FALSE(artifact::parse_version("1.2").has_value());
    REQUIRE_FALSE(artifact::parse_version("1.2.3.4").has_value());
    REQUIRE_FALSE(artifact::parse_version("1.2.3-rc1").has_value());
    REQUIRE_FALSE(artifact::parse_version("").has_value());
    REQUIRE(artifact::to_string(artifact::Version{2, 10, 7}) == "2.10.7");
}

TEST_CASE("P22 集合哈希：同集合同哈希（与构造顺序无关），改版本即变", "[unit][p22]") {
    auto a = mk("tool-a", "1.0.0", artifact::ArtifactKind::Tool);
    auto b = mk("tool-b", "1.0.1", artifact::ArtifactKind::Hook);
    const auto h1 = set_of({a, b}, 1).hash;
    const auto h2 = set_of({b, a}, 1).hash;
    REQUIRE(h1 == h2);   // ← 排序敏感是承诺：不同构造顺序不能产生两套历史

    auto c = mk("tool-b", "1.0.2", artifact::ArtifactKind::Hook);
    REQUIRE(set_of({a, c}, 1).hash != h1);

    // 依赖也是哈希的一部分
    auto d = mk("tool-a", "1.0.0", artifact::ArtifactKind::Tool, {b.id});
    REQUIRE(set_of({d, b}, 1).hash != h1);
}

TEST_CASE("P22 制品校验：未签/依赖缺失/compat 不符都是坏集合", "[unit][p22]") {
    auto good = mk("tool-a", "1.0.0", artifact::ArtifactKind::Tool);
    artifact::Artifact unsigned_one = good;
    unsigned_one.signature.clear();
    artifact::Artifact dep_missing = good;
    dep_missing.deps = {cid_of("nope")};
    artifact::Artifact bad_compat = good;
    bad_compat.compat = artifact::CompatRange{2, 0};   // 声明只收 2.x，自己却是 1.0.0

    artifact::ArtifactHost host({}, /*enabled=*/true);
    REQUIRE(host.prepare("s1", set_of({unsigned_one}, 1), 0) == artifact::ReloadError::BadSet);
    REQUIRE(host.prepare("s1", set_of({dep_missing}, 1), 0) == artifact::ReloadError::BadSet);
    REQUIRE(host.prepare("s1", set_of({bad_compat}, 1), 0) == artifact::ReloadError::BadSet);
    REQUIRE(host.state() == artifact::ReloadState::Idle);   // 坏集合不改变状态
    REQUIRE(host.prepare("s1", set_of({good}, 1), 0) == artifact::ReloadError::None);
}

TEST_CASE("P22 状态机：乱序拒绝，在途不换制品", "[unit][p22]") {
    artifact::ArtifactHost host({}, /*enabled=*/true);
    auto s1 = set_of({mk("a", "1.0.0", artifact::ArtifactKind::Tool)}, 1);

    REQUIRE(host.drain(0) == artifact::ReloadError::NotPrepared);   // 没 prepare
    REQUIRE(host.swap() == artifact::ReloadError::NotPrepared);
    REQUIRE(host.prepare("s1", s1, 0) == artifact::ReloadError::None);
    REQUIRE(host.prepare("s1", s1, 0) == artifact::ReloadError::NotPrepared);   // 事务未结束
    REQUIRE(host.drain(3) == artifact::ReloadError::InFlight);      // 在途 3 → 不换
    REQUIRE(host.state() == artifact::ReloadState::Prepare);        // 停在原地等
    REQUIRE(host.drain(0) == artifact::ReloadError::None);
    REQUIRE(host.swap() == artifact::ReloadError::None);
    REQUIRE(host.current_hash() == s1.hash);
    REQUIRE(host.verify(true) == artifact::ReloadError::None);
    const auto act = host.commit(42);
    REQUIRE(act.has_value());
    REQUIRE(act->artifact_set_hash == s1.hash);
    REQUIRE(act->scope == "s1");
    REQUIRE(act->at_seq == 42);
    REQUIRE(host.state() == artifact::ReloadState::Idle);
}

TEST_CASE("P22 在途语义：SWAP 只换指针，已持有的旧快照逐字节不变", "[unit][p22]") {
    auto v1 = set_of({mk("a", "1.0.0", artifact::ArtifactKind::Tool)}, 1);
    artifact::ArtifactHost host(std::move(v1), /*enabled=*/true);
    const auto old_hash = host.current_hash();

    // 模拟一个在途请求：它抓住了当前快照
    const auto in_flight = host.current();
    REQUIRE(in_flight != nullptr);
    REQUIRE(in_flight->hash == old_hash);

    auto s2 = set_of({mk("a", "1.1.0", artifact::ArtifactKind::Tool)}, 2);
    REQUIRE(host.prepare("s1", s2, 0) == artifact::ReloadError::None);
    REQUIRE(host.drain(0) == artifact::ReloadError::None);
    REQUIRE(host.swap() == artifact::ReloadError::None);
    REQUIRE(host.current_hash() == s2.hash);

    // 在途请求手里的还是旧集合（版本号没被"半个新制品"污染）
    REQUIRE(in_flight->hash == old_hash);
    REQUIRE(in_flight->items.front().version == artifact::Version{1, 0, 0});
    REQUIRE(host.current()->items.front().version == artifact::Version{1, 1, 0});

    REQUIRE(host.verify(true) == artifact::ReloadError::None);
    REQUIRE(host.commit(1).has_value());
}

TEST_CASE("P22 连续 50 次重载：零丢失、旧快照不失效", "[unit][p22]") {
    // 初始集合非空：保证"在途请求"每次都有制品可持（空集也有稳定哈希，
    // 但没有条目可断言版本，会让这条用例失去鉴别力）
    auto v0 = set_of({mk("a", "1.0.0", artifact::ArtifactKind::Tool)}, 0);
    artifact::ArtifactHost host(std::move(v0), /*enabled=*/true);
    std::size_t served = 0;      // 每次重载前发出一个"请求"
    std::size_t completed = 0;

    for (int i = 1; i <= 50; ++i) {
        const auto held = host.current();   // 请求抓住当前集合
        REQUIRE(held != nullptr);
        REQUIRE(held->items.front().version.major == 1);
        ++served;

        auto next = set_of({mk("a", "1.0." + std::to_string(i), artifact::ArtifactKind::Tool)},
                           static_cast<uint64_t>(i));
        REQUIRE(host.prepare("s1", next, static_cast<uint64_t>(i) * 1000) ==
                artifact::ReloadError::None);
        REQUIRE(host.drain(0) == artifact::ReloadError::None);
        REQUIRE(host.swap() == artifact::ReloadError::None);
        REQUIRE(host.verify(true) == artifact::ReloadError::None);
        const auto act = host.commit(static_cast<uint64_t>(i));
        REQUIRE(act.has_value());
        REQUIRE(act->artifact_set_hash == next.hash);

        // 请求在旧集合上完成：held 仍可用且自洽（零断连 = 指针没被做成悬垂）
        REQUIRE(held->items.front().version.patch == static_cast<uint16_t>(i - 1));
        ++completed;
    }
    REQUIRE(served == 50);
    REQUIRE(completed == 50);
    REQUIRE(host.state() == artifact::ReloadState::Idle);
}

TEST_CASE("P22 坏制品自动回滚：换回旧指针，耗时远小于 1s", "[unit][p22]") {
    auto v1 = set_of({mk("a", "1.0.0", artifact::ArtifactKind::Tool)}, 1);
    artifact::ArtifactHost host(std::move(v1), /*enabled=*/true);
    const auto good_hash = host.current_hash();

    auto bad = set_of({mk("a", "1.1.0", artifact::ArtifactKind::Tool)}, 2);
    REQUIRE(host.prepare("s1", bad, 0) == artifact::ReloadError::None);
    REQUIRE(host.drain(0) == artifact::ReloadError::None);
    REQUIRE(host.swap() == artifact::ReloadError::None);

    const auto t0 = std::chrono::steady_clock::now();
    REQUIRE(host.verify(false) == artifact::ReloadError::VerifyFailed);
    const auto dt = std::chrono::steady_clock::now() - t0;

    REQUIRE(host.current_hash() == good_hash);       // 回滚 = 换回旧指针
    REQUIRE(host.rollbacks() == 1);
    REQUIRE(host.state() == artifact::ReloadState::Idle);
    REQUIRE(dt < std::chrono::seconds(1));           // 验收上界（实测常数时间）
    REQUIRE_FALSE(host.commit(9).has_value());       // 回滚后没有可提交事务
}

TEST_CASE("P22 重放取史：缺制品显式失败，不退回当前版本", "[unit][p22]") {
    artifact::ArtifactHost host({}, /*enabled=*/true);
    auto v1 = set_of({mk("a", "1.0.0", artifact::ArtifactKind::Tool)}, 1);
    REQUIRE(host.prepare("s1", v1, 0) == artifact::ReloadError::None);
    REQUIRE(host.drain(0) == artifact::ReloadError::None);
    REQUIRE(host.swap() == artifact::ReloadError::None);
    REQUIRE(host.verify(true) == artifact::ReloadError::None);
    REQUIRE(host.commit(1).has_value());

    auto v2 = set_of({mk("a", "1.1.0", artifact::ArtifactKind::Tool)}, 2);
    REQUIRE(host.prepare("s1", v2, 10) == artifact::ReloadError::None);
    REQUIRE(host.drain(0) == artifact::ReloadError::None);
    REQUIRE(host.swap() == artifact::ReloadError::None);
    REQUIRE(host.verify(true) == artifact::ReloadError::None);
    REQUIRE(host.commit(2).has_value());

    // 两个历史集合都在库里
    REQUIRE(host.require(v1.hash).has_value());
    REQUIRE(host.require(v2.hash).has_value());
    REQUIRE((*host.require(v1.hash))->items.front().version == artifact::Version{1, 0, 0});

    // 未知集合：显式错误，绝不静默用当前版本顶上
    const auto miss = host.require(cid_of("never-built"));
    REQUIRE_FALSE(miss.has_value());
    REQUIRE(miss.error().code == "artifact:missing");
}

TEST_CASE("P22 门禁：flag 关闭与回放期一律拒，重载过频限流", "[unit][p22]") {
    auto v1 = set_of({mk("a", "1.0.0", artifact::ArtifactKind::Tool)}, 1);
    artifact::ArtifactHost off(std::move(v1), /*enabled=*/false);
    auto v2 = set_of({mk("a", "1.1.0", artifact::ArtifactKind::Tool)}, 2);
    REQUIRE(off.prepare("s1", v2, 0) == artifact::ReloadError::Disabled);
    off.set_enabled(true);
    off.set_replay(true);
    REQUIRE(off.prepare("s1", v2, 0) == artifact::ReloadError::ReplayLocked);
    off.set_replay(false);
    REQUIRE(off.prepare("s1", v2, 0) == artifact::ReloadError::None);
    REQUIRE(off.drain(0) == artifact::ReloadError::None);
    REQUIRE(off.swap() == artifact::ReloadError::None);
    REQUIRE(off.verify(true) == artifact::ReloadError::None);
    REQUIRE(off.commit(1).has_value());

    off.set_min_interval_ms(60'000);
    auto v3 = set_of({mk("a", "1.2.0", artifact::ArtifactKind::Tool)}, 3);
    REQUIRE(off.prepare("s1", v3, 30'000) == artifact::ReloadError::RateLimited);
    REQUIRE(off.prepare("s1", v3, 60'000) == artifact::ReloadError::None);   // 到点放行
}
