// 开放 API 速率面/审计面单测：GCRA 单原子 + 定容 RCU 环（无新锁/线程）。
#include <catch2/catch_test_macros.hpp>

#include "oly/api/api_guard.hpp"

#include <atomic>
#include <string>
#include <thread>
#include <vector>

using namespace oly::api;

TEST_CASE("按令牌限流：突发耗尽 → 429；恢复时间按速率推导", "[api][rate]") {
    RateConfig cfg;
    cfg.rate_per_s = 10.0;    // 100ms/请求
    cfg.burst = 2;
    cfg.slots = 8;
    RateLimiter g(cfg);
    const auto fp = token_fingerprint("tok-a");

    CHECK(g.admit(fp, 0).code == RateVerdict::Code::Ok);
    CHECK(g.admit(fp, 0).code == RateVerdict::Code::Ok);
    const auto third = g.admit(fp, 0);
    CHECK(third.code == RateVerdict::Code::Limited);
    CHECK(third.retry_after_ms >= 100);   // 从 0 起要等一个 emission

    // 过了 emission 后应放行 1 个（桶按速率补）
    CHECK(g.admit(fp, 100000).code == RateVerdict::Code::Ok);
    CHECK(g.admit(fp, 100001).code == RateVerdict::Code::Limited);
    CHECK(g.admitted() == 3);
    CHECK(g.limited() == 2);
}

TEST_CASE("按令牌限流：不同令牌互不干扰；rate=0 = 放行（兼容既有形态）", "[api][rate]") {
    RateConfig cfg;
    cfg.rate_per_s = 1.0;
    cfg.burst = 1;
    RateLimiter g(cfg);
    const auto a = token_fingerprint("tok-a");
    const auto b = token_fingerprint("tok-b");
    CHECK(g.admit(a, 0).code == RateVerdict::Code::Ok);
    CHECK(g.admit(a, 0).code == RateVerdict::Code::Limited);
    CHECK(g.admit(b, 0).code == RateVerdict::Code::Ok);   // 另一令牌满桶起步
    CHECK(token_fingerprint("tok-a") != token_fingerprint("tok-b"));

    RateLimiter off(RateConfig{});
    CHECK(off.admit(a, 0).code == RateVerdict::Code::Disabled);
}

TEST_CASE("按令牌限流：并发同令牌只有 burst 个成功（CAS 不重复放行）", "[api][rate]") {
    RateConfig cfg;
    cfg.rate_per_s = 0.001;   // emission 极大 → 恢复窗口内只能吃 burst
    cfg.burst = 3;
    RateLimiter g(cfg);
    const auto fp = token_fingerprint("tok-c");
    std::atomic<int> ok{0};
    std::vector<std::thread> ts;
    for (int i = 0; i < 8; ++i) {
        ts.emplace_back([&] {
            if (g.admit(fp, 0).code == RateVerdict::Code::Ok) ok.fetch_add(1);
        });
    }
    for (auto& t : ts) t.join();
    CHECK(ok.load() == 3);
}

TEST_CASE("审计环：定容覆盖 + 最新在前 + 快照不可变（无锁读）", "[api][audit]") {
    ApiAudit audit(4);
    for (int i = 1; i <= 6; ++i) {
        AuditEntry e;
        e.at_ms = static_cast<uint64_t>(i);
        e.path = "/v1/thing/" + std::to_string(i);
        e.decision = i == 3 ? "rate_limited" : "admit";
        e.status = i == 3 ? 429u : 200u;
        audit.record(std::move(e));
    }
    CHECK(audit.recorded() == 6);
    const auto all = audit.snapshot(99);
    REQUIRE(all.size() == 4);
    CHECK(all[0]->seq == 6);              // 最新在前
    CHECK(all[3]->seq == 3);              // 最旧保留（容量 4）
    CHECK(all[1]->path == "/v1/thing/5");
    CHECK(all[1]->decision == "admit");
    // 快照指向不可变条目：再写也不改动已发出的快照
    const auto held = all[0];
    AuditEntry e;
    e.path = "later";
    audit.record(std::move(e));
    CHECK(held->path == "/v1/thing/6");
}
