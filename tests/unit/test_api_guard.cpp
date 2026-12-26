// 开放 API 速率面/审计面单测：GCRA 单原子 + 定容 RCU 环（无新锁/线程）。
#include <catch2/catch_test_macros.hpp>

#include "oly/api/api_guard.hpp"

#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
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

TEST_CASE("审计环：键集游标与 decision/status 过滤分页无重复且不过期回绕", "[api][audit]") {
    CHECK(valid_audit_decision_name("admit"));
    CHECK(valid_audit_decision_name("rate_limited"));
    CHECK(valid_audit_decision_name("table_full"));
    CHECK(valid_audit_decision_name("anonymous"));
    CHECK(valid_audit_decision_name("unknown_token"));
    CHECK_FALSE(valid_audit_decision_name("Admit"));
    CHECK_FALSE(valid_audit_decision_name(""));
    CHECK_FALSE(valid_audit_decision_name("bogus"));

    ApiAudit audit(10);
    for (std::uint64_t i = 1; i <= 25; ++i) {
        AuditEntry e;
        e.at_ms = i * 10;
        e.path = "/p/" + std::to_string(i);
        e.decision = (i % 3 == 0) ? "rate_limited" : "admit";
        e.status = (i % 3 == 0) ? 429u : 200u;
        audit.record(std::move(e));
    }
    CHECK(audit.recorded() == 25);

    // Retained window is seq 16..25. Full keyset walk with page size 3 must visit
    // each retained entry exactly once in strictly descending seq order.
    std::vector<std::uint64_t> walked;
    std::optional<std::uint64_t> cursor;
    while (true) {
        ApiAuditQuery q;
        q.limit = 3;
        q.before_seq = cursor;
        const auto page = audit.query(q);
        REQUIRE(!page.entries.empty());
        for (const auto& e : page.entries) walked.push_back(e->seq);
        if (!page.truncated) break;
        REQUIRE(page.entries.size() == 3);
        cursor = page.entries.back()->seq;
    }
    const std::vector<std::uint64_t> expected_full{25, 24, 23, 22, 21, 20, 19, 18, 17, 16};
    CHECK(walked == expected_full);

    // Exact boundary: limit equal to remaining matches yields truncated=false.
    {
        ApiAuditQuery q;
        q.limit = 10;
        const auto page = audit.query(q);
        REQUIRE(page.entries.size() == 10);
        CHECK_FALSE(page.truncated);
        q.before_seq = 21;
        const auto tail = audit.query(q);
        REQUIRE(tail.entries.size() == 5);
        CHECK(tail.entries.front()->seq == 20);
        CHECK(tail.entries.back()->seq == 16);
        CHECK_FALSE(tail.truncated);
    }

    // Decision filter: multiples of 3 in retained window are 24, 21, 18.
    {
        ApiAuditQuery q;
        q.limit = 2;
        q.decision = "rate_limited";
        const auto p1 = audit.query(q);
        REQUIRE(p1.entries.size() == 2);
        CHECK(p1.truncated);
        CHECK(p1.entries[0]->seq == 24);
        CHECK(p1.entries[1]->seq == 21);
        q.before_seq = 21;
        const auto p2 = audit.query(q);
        REQUIRE(p2.entries.size() == 1);
        CHECK(p2.entries[0]->seq == 18);
        CHECK_FALSE(p2.truncated);

        // Combined decision + status filters compose as AND.
        q.status = 200u;
        const auto none = audit.query(q);
        CHECK(none.entries.empty());
        CHECK_FALSE(none.truncated);

        q.decision = "admit";
        q.status = 200u;
        q.limit = 2;
        q.before_seq.reset();
        const auto admit_page = audit.query(q);
        REQUIRE(admit_page.entries.size() == 2);
        CHECK(admit_page.entries[0]->seq == 25);
        CHECK(admit_page.entries[1]->seq == 23);
        CHECK(admit_page.truncated);
    }

    // Cursors outside the retained window or at zero return empty pages safely.
    {
        ApiAuditQuery q;
        q.before_seq = 16;   // exclusive upper bound below oldest retained (16)
        CHECK(audit.query(q).entries.empty());
        CHECK_FALSE(audit.query(q).truncated);
        q.before_seq = 5;    // already evicted window
        CHECK(audit.query(q).entries.empty());
        q.before_seq = 0;    // invalid cursor value handled fail-empty
        CHECK(audit.query(q).entries.empty());
        q.before_seq = std::numeric_limits<std::uint64_t>::max();   // clamped to newest
        CHECK(audit.query(q).entries.front()->seq == 25);
    }
}
