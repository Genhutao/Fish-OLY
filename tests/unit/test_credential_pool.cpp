// P09 凭据池与重试决策矩阵 + P19 五态错误观测（docs/04-engineering.md M2-5 / 提案 §4.3）。
// 四块验收：
//   ① 五态分类：success/auth/rate/quota/upstream/other + 精确 err_type；
//   ② 决策矩阵：auth→刷凭据；rate/quota/5xx→换号；context 过长→同号截断；
//      network→换号（经全局代理则否）；已推流→一律不换（语义断裂）；
//   ③ 选号：分片轮转 + 片内 in_flight 最小（确定性）+ 冷却跳过 + 全冷却 → 空；
//      **稳态只触碰 1 个分片**——"p99 与 key 数无关"的结构性依据；
//   ④ 网关接线：失败自动换号重试成功、失败号进冷却、全池冷却时受理即拒。
#include <oly/gateway/credential_pool.hpp>
#include <oly/gateway/gateway.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace oly;
using namespace oly::gateway;

namespace {

// 注：decide_retry / classify_error / CredentialPool 都是纯逻辑，直接构造即可。
Credential mk(const uint64_t id, LLMProvider* p = nullptr) {
    Credential c;
    c.id = id;
    c.name = "k" + std::to_string(id);
    c.provider = p;
    return c;
}

std::vector<Credential> mk_pool(const std::size_t n) {
    std::vector<Credential> v;
    v.reserve(n);
    for (std::size_t i = 0; i < n; ++i) v.push_back(mk(i + 1));
    return v;
}

}   // namespace

TEST_CASE("P19 五态分类：分桶 + 精确二级类型", "[gateway][p09][p19]") {
    REQUIRE(classify_error("") == ErrorInfo{ErrorClass::Other, "unclassified"});
    REQUIRE(classify_error("401 unauthorized") == ErrorInfo{ErrorClass::Auth, "auth_failed"});
    REQUIRE(classify_error("invalid api key") == ErrorInfo{ErrorClass::Auth, "auth_failed"});
    REQUIRE(classify_error("429 too many requests") == ErrorInfo{ErrorClass::Rate, "rate_limited"});
    REQUIRE(classify_error("RateLimited") == ErrorInfo{ErrorClass::Rate, "rate_limited"});
    REQUIRE(classify_error("quota exceeded") == ErrorInfo{ErrorClass::Quota, "quota_exhausted"});
    REQUIRE(classify_error("insufficient balance") ==
            ErrorInfo{ErrorClass::Quota, "quota_exhausted"});
    REQUIRE(classify_error("503 service unavailable") ==
            ErrorInfo{ErrorClass::Upstream, "upstream_5xx"});
    REQUIRE(classify_error("upstream connect error") ==
            ErrorInfo{ErrorClass::Upstream, "upstream_5xx"});
    REQUIRE(classify_error("context length too long") ==
            ErrorInfo{ErrorClass::Other, "context_too_long"});
    REQUIRE(classify_error("network unreachable") == ErrorInfo{ErrorClass::Other, "network"});
    // 未知错误不猜：归 other，绝不误当限流去换号（放大故障）
    REQUIRE(classify_error("boom") == ErrorInfo{ErrorClass::Other, "unclassified"});
    // 五态名与分桶一一对应（观测面字符串稳定）
    REQUIRE(error_class_name(ErrorClass::Success) == "success");
    REQUIRE(error_class_name(ErrorClass::Auth) == "auth");
    REQUIRE(error_class_name(ErrorClass::Rate) == "rate");
    REQUIRE(error_class_name(ErrorClass::Quota) == "quota");
    REQUIRE(error_class_name(ErrorClass::Upstream) == "upstream");
    REQUIRE(error_class_name(ErrorClass::Other) == "other");
}

TEST_CASE("P09 决策矩阵：换号 / 刷新 / 截断 / 放弃", "[gateway][p09]") {
    // auth：同号刷新凭据（换号会掩盖凭据过期，运营看不见）
    {
        const auto d = decide_retry({ErrorClass::Auth, "auth_failed"}, false);
        REQUIRE(d.retry);
        REQUIRE(d.refresh_token);
        REQUIRE_FALSE(d.switch_key);
        REQUIRE(d.cooldown_ms == 0);
    }
    // rate / quota / 5xx：换号 + 冷却
    for (const auto cls : {ErrorClass::Rate, ErrorClass::Quota, ErrorClass::Upstream}) {
        const auto d = decide_retry({cls, "x"}, false);
        REQUIRE(d.retry);
        REQUIRE(d.switch_key);
        REQUIRE_FALSE(d.refresh_token);
        REQUIRE(d.cooldown_ms > 0);
    }
    // 冷却按类型分半衰期（限流/配额 > 上游抖动）
    REQUIRE(CredentialPool::cooldown_for(ErrorClass::Quota) >
            CredentialPool::cooldown_for(ErrorClass::Rate));
    REQUIRE(CredentialPool::cooldown_for(ErrorClass::Rate) >
            CredentialPool::cooldown_for(ErrorClass::Upstream));
    // context 过长：同号截断（换号无济于事：窗口一样大）
    {
        const auto d = decide_retry({ErrorClass::Other, "context_too_long"}, false);
        REQUIRE(d.retry);
        REQUIRE(d.truncate);
        REQUIRE_FALSE(d.switch_key);
    }
    // network：换号；经全局代理则换号无效
    {
        const auto d = decide_retry({ErrorClass::Other, "network"}, false);
        REQUIRE(d.retry);
        REQUIRE(d.switch_key);
        const auto p = decide_retry({ErrorClass::Other, "network"}, false, /*via_proxy=*/true);
        REQUIRE_FALSE(p.retry);
    }
    // 已推流：一律不换号不重试（换号 = 换作者；交给 P12 降级阶梯）
    for (const auto cls : {ErrorClass::Auth, ErrorClass::Rate, ErrorClass::Quota,
                           ErrorClass::Upstream, ErrorClass::Other}) {
        const auto d = decide_retry({cls, "x"}, /*streamed=*/true);
        REQUIRE_FALSE(d.retry);
        REQUIRE_FALSE(d.switch_key);
    }
    // 未知错误：不重试
    REQUIRE_FALSE(decide_retry({ErrorClass::Other, "unclassified"}, false).retry);
    // 成功：不重试
    REQUIRE_FALSE(decide_retry({ErrorClass::Success, "ok"}, false).retry);
}

TEST_CASE("P09 选号：分片轮转、in_flight 最小、冷却跳过、稳态单分片", "[gateway][p09]") {
    CredentialPool pool(mk_pool(16));   // 8 分片 × 每片 2 号
    REQUIRE(pool.size() == 16);

    // 轮转：连续 acquire 落在不同分片（起点自增），且稳态只碰 1 片
    for (int i = 0; i < 8; ++i) {
        const auto idx = pool.acquire(0);
        REQUIRE(idx.has_value());
        REQUIRE(pool.last_touched_shards() == 1);
        REQUIRE(*idx % pool.shards() == static_cast<std::size_t>(i));
        pool.release(*idx);
    }

    // 片内 in_flight 最小：占住 0 号后，同片应选 8 号（id 序确定性）
    CredentialPool p3(mk_pool(16));
    REQUIRE(p3.acquire(0).value() == 0);   // 分片 0：0/8 两个号，平手取 id 小者
    p3.hold(0);                            // 0 号 in_flight=2
    // 轮转起点已到 1；转一圈后回到分片 0
    for (int i = 0; i < 7; ++i) {
        const auto x = p3.acquire(0);
        REQUIRE(x.has_value());
        p3.release(*x);
    }
    REQUIRE(p3.acquire(0).value() == 8);   // 0 号占着 → 选同片 8 号

    // 冷却跳过
    CredentialPool p4(mk_pool(8));   // 每片 1 号
    p4.cool_down(0, 1000, ErrorClass::Rate);   // 0 号冷却到 61000
    REQUIRE(p4.state(0).cooldown_until ==
            1000 + CredentialPool::cooldown_for(ErrorClass::Rate));
    REQUIRE(p4.acquire(1000).value() != 0);   // 冷却中的号不会被选中
    // 冷却期满后 0 号重回候选池（轮转一圈内必被选中）
    const uint64_t t = p4.state(0).cooldown_until;
    bool saw0 = false;
    for (int i = 0; i < 8; ++i) {
        const auto x = p4.acquire(t);
        REQUIRE(x.has_value());
        if (*x == 0) saw0 = true;
        p4.release(*x);
    }
    REQUIRE(saw0);

    // 全冷却 → 空；并且此时才会扫全部分片
    CredentialPool p5(mk_pool(8));
    for (std::size_t i = 0; i < 8; ++i) p5.cool_down(i, 0, ErrorClass::Rate);
    REQUIRE_FALSE(p5.acquire(0).has_value());
    REQUIRE(p5.last_touched_shards() == p5.shards());

    // 空池：不崩、返回空
    CredentialPool empty(std::vector<Credential>{});
    REQUIRE_FALSE(empty.acquire(0).has_value());
}

TEST_CASE("P1 分片数构造期可配：片内候选随分片数变化", "[gateway][p09][p1]") {
    // 原实现 8 是编译期常量，池规模变化时无法调整：16 号配 8 片尚可，
    // 但 4 号配 8 片会让一半分片恒空（轮转白扫空片）。
    // 可证伪：旧实现下 shards() 不存在（编译失败）；即便只把常量换成员但
    // 忘了在 acquire 里用它，下面"每片 1 号"的断言会红。
    CredentialPool wide(mk_pool(16), 16);   // 每片 1 号
    REQUIRE(wide.size() == 16);
    REQUIRE(wide.shards() == 16);
    // 连续 16 次 acquire 落在 16 个不同分片（起点自增、每片恰一个号）
    std::vector<bool> seen(16, false);
    for (int i = 0; i < 16; ++i) {
        const auto idx = wide.acquire(0);
        REQUIRE(idx.has_value());
        REQUIRE(wide.last_touched_shards() == 1);   // 稳态仍只碰 1 片
        REQUIRE_FALSE(seen[*idx]);                  // 16 片轮转，不该重复
        seen[*idx] = true;
        wide.release(*idx);
    }
    for (const bool b : seen) REQUIRE(b);

    // 分片数 > 池规模：空片跳过、不崩、仍能选出全部号
    CredentialPool narrow(mk_pool(4), 8);   // 4 号 8 片 → 后 4 片恒空
    REQUIRE(narrow.shards() == 8);
    std::vector<bool> got(4, false);
    for (int i = 0; i < 8; ++i) {
        const auto idx = narrow.acquire(0);
        REQUIRE(idx.has_value());
        got[*idx] = true;
        narrow.release(*idx);
    }
    for (const bool b : got) REQUIRE(b);

    // 分片数 0 → 回落默认值（不产生 %0 除零）
    CredentialPool dflt(mk_pool(4), 0);
    REQUIRE(dflt.shards() == CredentialPool::kDefaultShards);
    REQUIRE(dflt.acquire(0).has_value());
}

TEST_CASE("P09 换表（RCU）：同 id 冷却随迁移保留", "[gateway][p09]") {
    CredentialPool pool(mk_pool(4));
    pool.cool_down(1, 0, ErrorClass::Upstream);   // 2 号冷却 10s
    REQUIRE(pool.state(1).cooldown_until > 0);

    // 换表：顺序颠倒（状态按 id 迁移，不按位置）
    std::vector<Credential> reordered{mk(4), mk(3), mk(2), mk(1)};
    pool.replace(reordered);
    REQUIRE(pool.size() == 4);
    REQUIRE(pool.credentials()->at(2).id == 2);
    REQUIRE(pool.state(2).cooldown_until > 0);   // 2 号仍在冷却
    REQUIRE(pool.state(0).cooldown_until == 0);
}

TEST_CASE("P09/P19 网关接线：429 自动换号重试成功，失败号冷却", "[gateway][p09][p19]") {
    FakeProvider bad({}, 0);   // 恒失败（fail_from=0），错误文本 = 429
    bad.set_error_text("429 rate limited");
    FakeProvider good({"好的一句。"});

    CredentialPool pool({mk(11, &bad), mk(12, &good)});
    Gateway gw(bad, {}, nullptr, &pool);

    CompletionRequest req;
    req.priority = Priority::P0_Interactive;
    req.prompt = "问一句";
    const auto ref = gw.submit(req, 0);
    REQUIRE(ref != 0);

    const auto c = gw.pump(0);
    REQUIRE(c.has_value());
    REQUIRE(c->ok);                    // 换到 12 号后成功
    REQUIRE(c->switch_count == 1);
    REQUIRE(c->credential_id == 12);   // 归因到实际服务的号
    REQUIRE(c->error_class == ErrorClass::Success);
    REQUIRE(c->error_type == "ok");

    const auto ct = gw.counters();
    REQUIRE(ct.switched == 1);
    REQUIRE(ct.retried == 1);
    REQUIRE(ct.cooldown_applied == 1);
    REQUIRE(ct.completed == 1);
    REQUIRE(ct.error_class[static_cast<std::size_t>(ErrorClass::Success)] == 1);
    // 失败号进冷却（11 号在 0 时刻被 429 → 冷却中）
    REQUIRE(pool.state(0).cooldown_until > 0);
    REQUIRE(pool.state(0).switched == 1);
    // 占位已释放（无悬挂）
    REQUIRE(pool.state(0).in_flight == 0);
    REQUIRE(pool.state(1).in_flight == 0);
}

TEST_CASE("P19 网关五态：失败分桶与计数对账", "[gateway][p09][p19]") {
    FakeProvider a({}, 0);   // 全失败，默认文本 → other/unclassified（不重试）
    Gateway gw(a);
    CompletionRequest req;
    req.priority = Priority::P0_Interactive;
    req.prompt = "x";
    REQUIRE(gw.submit(req, 0) != 0);
    const auto c = gw.pump(0);
    REQUIRE(c.has_value());
    REQUIRE_FALSE(c->ok);
    REQUIRE(c->error_class == ErrorClass::Other);
    REQUIRE(c->error_type == "unclassified");
    REQUIRE(c->switch_count == 0);   // 未知错误不重试

    const auto ct = gw.counters();
    REQUIRE(ct.failed == 1);
    REQUIRE(ct.error_class[static_cast<std::size_t>(ErrorClass::Other)] == 1);
    REQUIRE(ct.error_class[static_cast<std::size_t>(ErrorClass::Success)] == 0);
}

TEST_CASE("P09 全池冷却：受理即拒（P0 背压，不静默）", "[gateway][p09]") {
    FakeProvider p({"x"});
    CredentialPool pool({mk(21, &p), mk(22, &p)});
    for (std::size_t i = 0; i < pool.size(); ++i) pool.cool_down(i, 0, ErrorClass::Quota);
    Gateway gw(p, {}, nullptr, &pool);

    CompletionRequest req;
    req.priority = Priority::P0_Interactive;
    req.prompt = "x";
    REQUIRE(gw.submit(req, 0) == 0);   // 无号可用 → 拒绝
    REQUIRE(gw.counters().credential_exhausted == 1);
    REQUIRE(gw.counters().rejected_hi == 1);
    REQUIRE(gw.pump(0) == std::nullopt);   // 队列里没有半截请求
}

TEST_CASE("P09 同号重试：auth 刷新凭据（不换号）", "[gateway][p09]") {
    // 首次调用失败（auth），之后成功——单号形态下只能同号重试
    FakeProvider a;
    a.set_error_text("401 unauthorized");
    a.set_fail_first(1);

    CredentialPool pool({mk(31, &a)});
    Gateway gw(a, {}, nullptr, &pool);

    CompletionRequest req;
    req.priority = Priority::P0_Interactive;
    req.prompt = "x";
    REQUIRE(gw.submit(req, 0) != 0);
    const auto c = gw.pump(0);
    REQUIRE(c.has_value());
    REQUIRE(c->ok);                      // 同号重试后成功
    REQUIRE(c->switch_count == 1);       // 重试了一次，但没有换号
    REQUIRE(gw.counters().switched == 0);
    REQUIRE(gw.counters().retried == 1);
    REQUIRE(pool.state(0).switched == 0);
    REQUIRE(pool.state(0).in_flight == 0);   // 占位已释放
}
