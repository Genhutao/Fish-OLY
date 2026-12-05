// E3.4 RCU（docs/04-engineering.md，B9）：api token 表的读侧无锁语义。
// 写侧 COW（签发低频：复制 → 插入 → 原子发布），读侧原子快照 + 透明比较查找。
#include <oly/api/auth.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace oly;
using oly::api::Auth;

TEST_CASE("凭据：user 全量 / service 按 scope 收缩 / 名称映射", "[api][auth][scope]") {
    Auth a;
    const auto p1 = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    a.register_token("tok-u", p1);
    a.register_service_token("tok-s", p1, oly::api::kScopeRead);

    const auto u = a.credential("tok-u");
    REQUIRE(u.has_value());
    CHECK_FALSE(u->is_service());
    CHECK(u->allows(oly::api::kScopeRead));
    CHECK(u->allows(oly::api::kScopeReply));
    CHECK(u->allows(oly::api::kScopeAdmin));   // 人类令牌不受 scope 限制

    const auto sc = a.credential("tok-s");
    REQUIRE(sc.has_value());
    CHECK(sc->is_service());
    CHECK(sc->allows(oly::api::kScopeRead));
    CHECK_FALSE(sc->allows(oly::api::kScopeReply));
    CHECK_FALSE(sc->allows(oly::api::kScopeAdmin));
    CHECK(a.resolve("tok-s") == std::optional<PrincipalId>{p1});   // 兼容读面

    // 名称与位的映射：未知名称必须显式失败（不静默当 0 = 全禁或全通）
    CHECK(oly::api::scope_from_name("read") == oly::api::kScopeRead);
    CHECK(oly::api::scope_from_name("reply") == oly::api::kScopeReply);
    CHECK(oly::api::scope_from_name("admin") == oly::api::kScopeAdmin);
    CHECK_FALSE(oly::api::scope_from_name("write").has_value());
    CHECK(oly::api::scope_list_text(oly::api::kScopeRead | oly::api::kScopeAdmin) == "read,admin");

    // 同 token 重签：种类随之改变（凭据是整条覆盖，不是合并）
    a.register_service_token("tok-u", p1, oly::api::kScopeAll);
    CHECK(a.credential("tok-u")->is_service());
}

TEST_CASE("Auth RCU：注册/解析 + 重签覆盖", "[api][auth][rcu]") {
    Auth a;
    REQUIRE_FALSE(a.resolve("tok-x").has_value());

    const auto p1 = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    const auto p2 = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
    a.register_token("tok-a", p1);
    a.register_token("tok-b", p2);

    REQUIRE(a.resolve("tok-a") == std::optional<PrincipalId>{p1});
    REQUIRE(a.resolve("tok-b") == std::optional<PrincipalId>{p2});
    REQUIRE_FALSE(a.resolve("tok-unknown").has_value());

    // 同 token 重签 = 覆盖（COW 发布新表，读侧立即看到新值）
    a.register_token("tok-a", p2);
    REQUIRE(a.resolve("tok-a") == std::optional<PrincipalId>{p2});
}

TEST_CASE("Auth RCU：并发读与签发不互斥", "[api][auth][rcu]") {
    Auth a;
    const auto p1 = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    a.register_token("tok-hot", p1);

    std::atomic<bool> stop{false};
    std::atomic<int> hits{0};
    std::vector<std::jthread> readers;
    for (int t = 0; t < 3; ++t) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                if (a.resolve("tok-hot").has_value()) ++hits;
            }
        });
    }
    // 签发路径持续 COW 发布（读者必须始终能解到已有 token，不得读到空表/半表）
    for (int i = 0; i < 200; ++i) {
        a.register_token("tok-gen-" + std::to_string(i), p1);
        if (i % 20 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stop.store(true);
    for (auto& t : readers) t.join();

    REQUIRE(hits.load() > 0);
    REQUIRE(a.resolve("tok-hot") == std::optional<PrincipalId>{p1});
    REQUIRE(a.resolve("tok-gen-199") == std::optional<PrincipalId>{p1});
}
