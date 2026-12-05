// P27 只读工具结果缓存与 provenance（docs/04-engineering.md M2-5 / 提案 §4.3 P27）。
//   ① 只有 pure_readonly 的工具可缓存（写类永不缓存）；
//   ② Key 含 canon/card_version/工具版本 → 任一失效事件后必然不命中；
//   ③ 受控开关：关闭时零命中、零落库（但计数照走，开关效果可观测）；
//   ④ TTL 过期与容量 LRU 淘汰都不返回脏结果。
#include <oly/tool/tool_gate.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>

using namespace oly;
using namespace oly::tool;

namespace {

ContentId cid(const char c) {
    ContentId id{};
    id.bytes[0] = static_cast<std::byte>(c);
    return id;
}

CacheKey key_of(const std::string& tool, const uint32_t ver, const char args,
                const std::string& scope, const char canon, const int card) {
    CacheKey k;
    k.tool_id = tool;
    k.version = ver;
    k.args_hash = cid(args);
    k.scope = scope;
    k.canon = cid(canon);
    k.card_version = card;
    return k;
}

CacheEntry entry_of(const std::string& result, const uint64_t seq) {
    CacheEntry e;
    e.result_json = result;
    e.source_seq = seq;
    return e;
}

}   // namespace

TEST_CASE("P27 可缓存性由声明决定：写类工具永不缓存", "[tool][p27]") {
    REQUIRE(ToolCache::cacheable(ToolDecl{"search", 1, true}));
    REQUIRE_FALSE(ToolCache::cacheable(ToolDecl{"write_note", 1, false}));
    REQUIRE_FALSE(ToolCache::cacheable(ToolDecl{}));
}

TEST_CASE("P27 命中/未命中与 provenance 回带", "[tool][p27]") {
    ToolCache cache;
    const auto k = key_of("search", 1, 'a', "s1", 'w', 3);
    REQUIRE_FALSE(cache.get(k, 1000).has_value());
    cache.put(k, entry_of("结果一", 42), 1000);

    const auto hit = cache.get(k, 1100);
    REQUIRE(hit.has_value());
    REQUIRE(hit->result_json == "结果一");
    REQUIRE(hit->source_seq == 42);   // tool.result{cache_hit,source_ref} 的原料

    const auto st = cache.stats();
    REQUIRE(st.hits == 1);
    REQUIRE(st.misses == 1);
    REQUIRE(st.stores == 1);
}

TEST_CASE("P27 100 次同调用：结果一致且只落一次（token 不再烧）", "[tool][p27]") {
    ToolCache cache;
    const auto k = key_of("search", 1, 'a', "s1", 'w', 1);
    cache.put(k, entry_of("稳定结果", 7), 0);
    for (int i = 0; i < 100; ++i) {
        const auto r = cache.get(k, 10);
        REQUIRE(r.has_value());
        REQUIRE(r->result_json == "稳定结果");
    }
    REQUIRE(cache.stats().hits == 100);
    REQUIRE(cache.stats().stores == 1);
}

TEST_CASE("P27 失效事件后不命中（canon/卡片/回滚/记忆审阅）", "[tool][p27]") {
    for (const auto why : {InvalidateReason::CanonSwitch, InvalidateReason::CardVersion,
                           InvalidateReason::MemoryReviewed, InvalidateReason::Rollback}) {
        ToolCache cache;
        const auto k = key_of("search", 1, 'a', "s1", 'w', 1);
        cache.put(k, entry_of("旧结果", 1), 0);
        REQUIRE(cache.get(k, 10).has_value());
        cache.invalidate(why);
        REQUIRE_FALSE(cache.get(k, 10).has_value());   // 宁可不中，不可脏读
        REQUIRE(cache.stats().invalidations == 1);
    }
}

TEST_CASE("P27 工具升级只清该工具，其他工具不受影响", "[tool][p27]") {
    ToolCache cache;
    const auto a = key_of("search", 1, 'a', "s1", 'w', 1);
    const auto b = key_of("lookup", 1, 'a', "s1", 'w', 1);
    cache.put(a, entry_of("A", 1), 0);
    cache.put(b, entry_of("B", 2), 0);

    cache.invalidate(InvalidateReason::ToolUpgrade, "search");
    REQUIRE_FALSE(cache.get(a, 10).has_value());
    REQUIRE(cache.get(b, 10).has_value());

    // 版本升级：旧键随升级清除，新版本键独立（版本是 Key 的一部分）
    cache.put(key_of("search", 2, 'a', "s1", 'w', 1), entry_of("A2", 3), 0);
    REQUIRE(cache.get(key_of("search", 2, 'a', "s1", 'w', 1), 10).has_value());
    REQUIRE_FALSE(cache.get(key_of("search", 1, 'a', "s1", 'w', 1), 10).has_value());
}

TEST_CASE("P27 受控开关：关闭时零命中零落库，计数仍可观测", "[tool][p27]") {
    ToolCache cache;
    const auto k = key_of("search", 1, 'a', "s1", 'w', 1);
    cache.set_enabled(false);
    cache.put(k, entry_of("不该进", 1), 0);
    REQUIRE(cache.size() == 0);
    REQUIRE_FALSE(cache.get(k, 10).has_value());
    REQUIRE(cache.stats().misses == 1);

    cache.set_enabled(true);
    cache.put(k, entry_of("现在可以", 2), 0);
    REQUIRE(cache.get(k, 10).has_value());
}

TEST_CASE("P27 TTL 过期与容量 LRU", "[tool][p27]") {
    ToolCache cache(2, 1000);   // 容量 2，TTL 1s
    const auto a = key_of("search", 1, 'a', "s", 'w', 1);
    const auto b = key_of("search", 1, 'b', "s", 'w', 1);
    const auto c = key_of("search", 1, 'c', "s", 'w', 1);
    cache.put(a, entry_of("A", 1), 0);
    cache.put(b, entry_of("B", 2), 0);
    REQUIRE(cache.get(a, 10).has_value());   // a 变最近使用
    cache.put(c, entry_of("C", 3), 20);      // 淘汰 b（最久未用）
    REQUIRE(cache.size() == 2);
    REQUIRE_FALSE(cache.get(b, 30).has_value());
    REQUIRE(cache.get(a, 30).has_value());
    REQUIRE(cache.get(c, 30).has_value());
    REQUIRE(cache.stats().evictions == 1);

    // TTL：stored_ms=20，TTL=1000 → 1020 之后过期
    REQUIRE(cache.get(c, 1020).has_value());
    REQUIRE_FALSE(cache.get(c, 2000).has_value());
    REQUIRE(cache.stats().expired == 1);
}

TEST_CASE("P27 Key 隔离：作用域/canon/卡片版本任一不同即不命中", "[tool][p27]") {
    ToolCache cache;
    cache.put(key_of("search", 1, 'a', "s1", 'w', 1), entry_of("S1", 1), 0);
    REQUIRE_FALSE(cache.get(key_of("search", 1, 'a', "s2", 'w', 1), 10).has_value());
    REQUIRE_FALSE(cache.get(key_of("search", 1, 'a', "s1", 'x', 1), 10).has_value());
    REQUIRE_FALSE(cache.get(key_of("search", 1, 'a', "s1", 'w', 2), 10).has_value());
    REQUIRE_FALSE(cache.get(key_of("search", 2, 'a', "s1", 'w', 1), 10).has_value());
}
