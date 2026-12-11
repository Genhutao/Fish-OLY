// 网关基础通路（07）：优先级车道、P0 背压、P2/P3 削减、deadline 回收、确定性 FakeProvider
#include <oly/gateway/domain.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/remote/remote.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <oly/core/id.hpp>
#include <oly/quota/quota.hpp>

#include <atomic>
#include <string>
#include <thread>

using namespace oly;
using namespace oly::gateway;

namespace {

CompletionRequest make_req(const Priority p, const std::string prompt = "内容",
                                    const uint64_t deadline = 0) {
    CompletionRequest r;
    r.priority = p;
    r.prompt = prompt;
    r.deadline_ms = deadline;
    return r;
}

}   // namespace

TEST_CASE("网关：优先级出队 P0 → P1 → P2 → P3，ref 回填", "[gateway]") {
    FakeProvider prov;
    Gateway gw(prov);

    const auto r3 = gw.submit(make_req(Priority::P3_Summary));
    const auto r1 = gw.submit(make_req(Priority::P1_Drama));
    const auto r0 = gw.submit(make_req(Priority::P0_Interactive));
    const auto r2 = gw.submit(make_req(Priority::P2_Ambient));
    REQUIRE(r0 != 0);
    REQUIRE(r3 != 0);
    REQUIRE(gw.counters().submitted == 4);

    const auto c0 = gw.pump(0);
    REQUIRE(c0.has_value());
    REQUIRE(c0->request_ref == r0);   // P0 先行
    REQUIRE(c0->ok);
    REQUIRE(c0->provider == "fake");
    REQUIRE(gw.pump(0)->request_ref == r1);
    REQUIRE(gw.pump(0)->request_ref == r2);
    REQUIRE(gw.pump(0)->request_ref == r3);
    REQUIRE_FALSE(gw.pump(0).has_value());
    REQUIRE(gw.counters().completed == 4);
}

TEST_CASE("网关：P0/P1 满即拒绝（背压，不丢）；P2/P3 满即丢弃计数", "[gateway]") {
    FakeProvider prov;
    Gateway::Caps caps;
    caps.lane_depth = {2, 2, 1, 1};
    Gateway gw(prov, caps);

    REQUIRE(gw.submit(make_req(Priority::P0_Interactive)) != 0);
    REQUIRE(gw.submit(make_req(Priority::P0_Interactive)) != 0);
    REQUIRE(gw.submit(make_req(Priority::P0_Interactive)) == 0);   // 满 → 拒绝
    REQUIRE(gw.counters().rejected_hi == 1);

    REQUIRE(gw.submit(make_req(Priority::P1_Drama)) != 0);
    REQUIRE(gw.submit(make_req(Priority::P1_Drama)) != 0);   // 恰满（cap 2）
    REQUIRE(gw.submit(make_req(Priority::P1_Drama)) == 0);
    REQUIRE(gw.counters().rejected_hi == 2);   // 1×P0 + 1×P1

    REQUIRE(gw.submit(make_req(Priority::P2_Ambient)) != 0);
    REQUIRE(gw.submit(make_req(Priority::P2_Ambient)) == 0);   // 满 → 丢弃
    REQUIRE(gw.counters().dropped_p2 == 1);

    REQUIRE(gw.submit(make_req(Priority::P3_Summary)) != 0);
    REQUIRE(gw.submit(make_req(Priority::P3_Summary)) == 0);   // 第 2 条才触发丢弃
    REQUIRE(gw.counters().dropped_p3 == 1);
}

TEST_CASE("网关：deadline 到期回收，供应商零调用", "[gateway]") {
    FakeProvider prov;
    Gateway gw(prov);
    const auto ref = gw.submit(make_req(Priority::P0_Interactive, "慢请求", 100));
    const auto c = gw.pump(200);
    REQUIRE(c.has_value());
    REQUIRE_FALSE(c->ok);
    REQUIRE(c->error == "gateway:deadline");
    REQUIRE(c->request_ref == ref);
    REQUIRE(prov.calls() == 0);
    REQUIRE(gw.counters().expired == 1);
    REQUIRE(gw.saturation() == 0.0f);   // 回收后队列空
}

TEST_CASE("网关：饱和度水位", "[gateway]") {
    FakeProvider prov;
    Gateway::Caps caps;
    caps.lane_depth = {4, 4, 4, 4};
    Gateway gw(prov, caps);
    REQUIRE(gw.saturation() == 0.0f);
    for (int i = 0; i < 4; ++i) (void)gw.submit(make_req(Priority::P2_Ambient));   // 恰满 P2 道
    (void)gw.submit(make_req(Priority::P2_Ambient));                              // 第 5 条被丢弃
    REQUIRE(gw.counters().dropped_p2 == 1);
    REQUIRE(gw.saturation() == Catch::Approx(4.0f / 16.0f));   // 水位按已入队计
}

TEST_CASE("网关域：独立 loop 池托管（07 §1 域拆分就位）", "[gateway]") {
    FakeProvider prov;
    auto dom = Domain::create(prov, {}, {}).take();
    auto& gw = dom.gateway();

    const auto ref = gw.submit(make_req(Priority::P0_Interactive, "内容"));
    REQUIRE(ref != 0);

    dom.start();
    const auto c = gw.pump(0);   // M0 同步通路（泵协程化属 M1）
    REQUIRE(c.has_value());
    REQUIRE(c->ok);
    REQUIRE_FALSE(c->text.empty());   // 模板兜底出句
    dom.stop();
    REQUIRE(dom.gateway().counters().completed == 1);
}

TEST_CASE("FakeProvider：scripted 顺序 → 模板兜底 → fail_from 失败", "[gateway]") {
    SECTION("脚本按序消耗，耗尽后同一 prompt 确定性选句") {
        FakeProvider p1({"甲一", "甲二"});
        FakeProvider p2({"甲一", "甲二"});
        CompletionRequest r;
        r.prompt = "同一输入";
        REQUIRE(p1.complete(r).text == "甲一");
        REQUIRE(p1.complete(r).text == "甲二");
        REQUIRE(p2.complete(r).text == "甲一");
        REQUIRE(p2.complete(r).text == "甲二");
        const auto t1 = p1.complete(r);   // 双双进入模板兜底
        const auto t2 = p2.complete(r);
        REQUIRE(t1.ok);
        REQUIRE(t2.ok);
        REQUIRE(t1.text == t2.text);   // 同 prompt → 同句（确定性闸门 13 §2）
        REQUIRE(t1.tokens_out > 0);
    }
    SECTION("fail_from：第 N 次起一律失败") {
        FakeProvider p({"乙"}, 1);   // 第 1 次成功，第 2 次起失败
        CompletionRequest r;
        r.prompt = "x";
        REQUIRE(p.complete(r).ok);
        const auto bad = p.complete(r);
        REQUIRE_FALSE(bad.ok);
        REQUIRE(bad.error.find("fake:failed") != std::string::npos);
        REQUIRE(p.calls() == 2);
    }
}


// ── M1-2：配额硬墙 / 熔断器 / 成本台账 ─────────────────────────────

namespace {

// 可切换成败的供应商（熔断演练：先坏后好，确定性序列）
class ToggleProvider final : public LLMProvider {
public:
    std::string name() const override { return "toggle"; }
    Completion complete(const CompletionRequest& /*req*/) override {
        Completion c;
        c.provider = name();
        c.tokens_in = 10;
        c.tokens_out = 5;
        c.ok = !fail_;
        if (fail_) c.error = "toggle:down";
        ++calls_;
        return c;
    }
    bool fail_ = false;
    uint64_t calls_ = 0;
};

}   // namespace

TEST_CASE("网关：配额硬墙——P0 硬失败 / P2 拒绝走降级，预留随到期释放", "[gateway][quota]") {
    FakeProvider prov;
    quota::Ledger ledger(quota::Limits{
        .burst = {1e9, 1e9},
        .volume = {.cap = 40.0, .window_ms = 1000},   // 主体体量很小
        .world = {.cap = 1e9, .window_ms = 1000}});
    Gateway gw(prov, {}, &ledger);

    gateway::CompletionRequest r0 = make_req(Priority::P0_Interactive, "一段有点长的提示词");
    r0.max_tokens = 16;   // est = 粗估 12 + 16 = 28 < 40（首件预留成功）
    r0.on_behalf_of = oly::PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    REQUIRE(gw.submit(r0, 0) != 0);
    (void)gw.pump(0);   // 结算 ≈ 28 → 桶见底

    // 体量见底 → 第二件 P0 硬失败（quota_exhausted 形状：ref=0 + 计数）
    REQUIRE(gw.submit(r0, 0) == 0);
    REQUIRE(gw.counters().quota_rejected == 1);

    // P2 同桶耗尽 → 拒绝走会话侧降级阶梯（不硬停，09 §5）
    gateway::CompletionRequest r2 = make_req(Priority::P2_Ambient, "内容");
    r2.on_behalf_of = r0.on_behalf_of;
    r2.max_tokens = 16;
    REQUIRE(gw.submit(r2, 0) == 0);
    REQUIRE(gw.counters().quota_dropped == 1);

    // 窗口滚动 → 恢复受理
    REQUIRE(gw.submit(r0, 2000) != 0);
    (void)gw.pump(2000);

    // deadline 到期 → 预留释放（无悬挂占用，07 §3）：独立主体桶
    gateway::CompletionRequest rd = make_req(Priority::P0_Interactive, "慢请求");
    rd.max_tokens = 16;
    rd.on_behalf_of = oly::PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
    rd.deadline_ms = 3000;
    REQUIRE(gw.submit(rd, 2000) != 0);
    (void)gw.pump(4000);
    REQUIRE(gw.counters().expired == 1);
    REQUIRE(gw.submit(rd, 4000) != 0);   // 已释放 → 可再次预留
}

TEST_CASE("BYOM 计费：客户端自报 0 token 不得退还预留（自报仅作统计）", "[gateway][quota][byom]") {
    using namespace oly::remote;
    const auto who = oly::PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
    const auto sid = oly::SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();

    Registry reg;
    auto box = std::make_shared<Outbox>();
    reg.bind("cli", box, Caps{});
    Broker broker(reg);

    quota::Ledger ledger(quota::Limits{
        .burst = {1e9, 1e9},
        .volume = {.cap = 40.0, .window_ms = 1000},
        .world = {.cap = 1e9, .window_ms = 1000}});
    FakeProvider prov;
    Gateway gw(prov, {}, &ledger);
    gw.attach_remote(&broker);

    CompletionRequest r = make_req(Priority::P0_Interactive, "一段有点长的提示词");
    r.max_tokens = 16;                 // est = 粗估 12 + 16 = 28
    r.route = RouteKind::Remote;
    r.byom_session = sid;
    r.byom_client_id = "cli";
    r.byom_model_id = "byom-model";
    r.on_behalf_of = who;
    r.deadline_ms = 5000;
    const auto ref = gw.submit(r, 0);
    REQUIRE(ref != 0);

    const auto key = who.key();
    const double after_reserve = ledger.levels(0, key, 0).volume_available;
    CHECK(after_reserve < 40.0);       // 预留已扣（≈ 12）

    // 客户端回包：成功，但自报 0 token（谎报用量）
    Reply reply;
    reply.ok = true;
    reply.text = "由客户端模型生成";
    reply.tokens_in = 0;
    reply.tokens_out = 0;
    REQUIRE(broker.deliver(ref, "cli", std::move(reply)) == Broker::Deliver::Accepted);

    auto done = gw.pump(100);
    REQUIRE(done.has_value());
    CHECK(done->ok);
    CHECK(done->tokens_in == 0);       // 自报值仍进统计面（仅作统计）
    // 成功按服务器侧预留计费：自报 0 不得让 settle 退还全部预留。
    CHECK(ledger.levels(100, key, 0).volume_available == after_reserve);

    // 反证口径：第二次同主体提交仍受同一窗口约束（余量没有凭空恢复）
    CompletionRequest r2 = r;
    r2.byom_client_id = "cli";
    REQUIRE(gw.submit(r2, 100) == 0);  // 28 > 剩余 ≈ 12 → 硬失败
}

TEST_CASE("网关：熔断器——滑窗失败率开断，冷却后半开探测恢复", "[gateway][breaker]") {
    ToggleProvider prov;
    Gateway::Caps caps;
    caps.breaker = {.window = 4, .fail_ratio = 0.5, .cooldown_ms = 100};
    Gateway gw(prov, caps);

    // 2 成功 + 2 失败 → 滑窗满且失败率达阈 → 熔断
    prov.fail_ = false;
    for (int i = 0; i < 2; ++i) {
        REQUIRE(gw.submit(make_req(Priority::P0_Interactive), 0) != 0);
        (void)gw.pump(0);
    }
    prov.fail_ = true;
    for (int i = 0; i < 2; ++i) {
        REQUIRE(gw.submit(make_req(Priority::P0_Interactive), 0) != 0);
        (void)gw.pump(0);
    }
    REQUIRE(gw.breaker_open());
    REQUIRE(gw.counters().breaker_openings == 1);

    // 开期：P2/P3 直接拒（P0 仍过——会话侧降级兜底，P0 永不丢）
    REQUIRE(gw.submit(make_req(Priority::P2_Ambient), 0) == 0);
    REQUIRE(gw.counters().breaker_dropped == 1);
    REQUIRE(gw.saturation() == 1.0f);   // 熔断开期 = 全饱和（07 §4 反馈上调）

    // 冷却期满 → 半开单件探测：失败 → 重新熔断（新冷却）
    REQUIRE(gw.submit(make_req(Priority::P2_Ambient), 100) != 0);   // 探测件放行
    REQUIRE_FALSE(gw.pump(100)->ok);
    REQUIRE(gw.breaker_open());
    REQUIRE(gw.submit(make_req(Priority::P2_Ambient), 150) == 0);   // 新冷却内仍拒

    // 再冷却 → 探测成功 → 闭合，滑窗重置
    prov.fail_ = false;
    REQUIRE(gw.submit(make_req(Priority::P2_Ambient), 300) != 0);
    REQUIRE(gw.pump(300)->ok);
    REQUIRE_FALSE(gw.breaker_open());
    REQUIRE(gw.submit(make_req(Priority::P3_Summary), 300) != 0);   // 正常受理
}

TEST_CASE("网关：成本台账累计（07 §7 计数雏形）", "[gateway][cost]") {
    FakeProvider prov;
    Gateway gw(prov);
    (void)gw.submit(make_req(Priority::P0_Interactive, "第一段"));
    (void)gw.pump(0);
    (void)gw.submit(make_req(Priority::P2_Ambient, "第二段更长的提示"));
    (void)gw.pump(0);
    const auto& c = gw.counters();
    REQUIRE(c.tokens_in_total > 0);
    REQUIRE(c.tokens_out_total > 0);
}

TEST_CASE("网关：B10 原子快照读——写侧变更后读侧可见 / 并发读零竞态", "[gateway][b10]") {
    FakeProvider prov;
    Gateway gw(prov);
    REQUIRE(gw.saturation() == Catch::Approx(0.0f).margin(0.001));
    // 受理一件 → 发布快照 → 读侧见水位 > 0、计数 submitted=1
    REQUIRE(gw.submit(make_req(Priority::P2_Ambient), 0) != 0);
    REQUIRE(gw.saturation() > 0.0f);
    REQUIRE(gw.counters().submitted == 1);
    // pump 完成 → 发布快照 → submitted/completed 同步可见
    REQUIRE(gw.pump(0).has_value());
    REQUIRE(gw.counters().completed == 1);

    // 并发：写侧反复 submit/pump，读侧只读快照；断言水位恒在 [0,1]
    std::atomic<bool> stop{false};
    std::atomic<bool> bad{false};
    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const float s = gw.saturation();
            const auto c = gw.counters();
            if (s < 0.0f || s > 1.0f || c.submitted < c.completed) {
                bad.store(true, std::memory_order_relaxed);
            }
        }
    });
    for (int i = 0; i < 2000; ++i) {
        gw.submit(make_req(Priority::P2_Ambient), 0);
        (void)gw.pump(0);
    }
    stop.store(true, std::memory_order_relaxed);
    reader.join();
    REQUIRE_FALSE(bad.load(std::memory_order_relaxed));
}

// ── P11（M2-3）：编译不可变网关快照 ────────────────────────────────────
// 车道深度/熔断参数不再是裸字段，改为不可变编译产物经原子换手发布：
// 读侧单次加载即得整份一致版本；换手后下一次调用立即按新值生效。
TEST_CASE("P11：编译快照换手（车道深度/饱和度分母同步生效）", "[unit][gateway][p11]") {
    FakeProvider prov;
    Gateway gw(prov);
    REQUIRE(gw.compiled() != nullptr);
    REQUIRE(gw.compiled()->lane_depth[0] == 64);   // 默认编译值

    auto cfg = std::make_shared<CompiledConfig>();
    cfg->lane_depth = {1, 1, 1, 1};
    cfg->breaker = BreakerConfig{8, 0.5, 1000};
    gw.apply_compiled(cfg);
    REQUIRE(gw.compiled()->lane_depth[0] == 1);
    REQUIRE(gw.compiled()->breaker.window == 8);

    // P0 车道深度 1：第二件满即拒（背压语义不变，只是深度来自快照）
    const auto r0 = make_req(Priority::P0_Interactive);
    REQUIRE(gw.submit(r0, 0) != 0);
    REQUIRE(gw.submit(r0, 0) == 0);
    REQUIRE(gw.counters().rejected_hi == 1);
    // 饱和度分母 = 4（1/1/1/1），1 件在队 → 0.25
    REQUIRE(gw.saturation() == Catch::Approx(0.25f).margin(0.001));

    // 换手至更宽的车道：同一次调用即可见（无重启、无重建网关）
    auto wider = std::make_shared<CompiledConfig>();
    wider->lane_depth = {8, 8, 8, 8};
    gw.apply_compiled(std::move(wider));
    REQUIRE(gw.compiled()->lane_depth[0] == 8);
    REQUIRE(gw.submit(r0, 0) != 0);
    REQUIRE(gw.saturation() == Catch::Approx(2.0f / 32.0f).margin(0.001));

    // 空指针 = 忽略（不得把配置清空）
    gw.apply_compiled(nullptr);
    REQUIRE(gw.compiled()->lane_depth[0] == 8);
}

// P11：域级发布通路——快照经网关 loop 投递生效（单写者域纪律）
TEST_CASE("P11：Domain 按网关 loop 发布编译快照", "[unit][gateway][p11]") {
    FakeProvider prov;
    auto d = Domain::create(prov, Gateway::Caps{});
    REQUIRE(d.has_value());
    d->start();

    auto cfg = std::make_shared<CompiledConfig>();
    cfg->lane_depth = {2, 2, 2, 2};
    d->publish_compiled(cfg);

    bool applied = false;
    for (int i = 0; i < 400 && !applied; ++i) {
        applied = d->gateway().compiled()->lane_depth[0] == 2;
        if (!applied) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(applied);
    d->stop();
}

// P2 接线：域多实例分片——loop_count 调大必须真的多实例，否则水平扩展是假的
TEST_CASE("P2：Domain 多实例分片——每 loop 一个 Gateway，各自独立状态", "[unit][gateway][p2]") {
    FakeProvider prov;
    auto d = Domain::create(prov, Gateway::Caps{}, {.loop_count = 2});
    REQUIRE(d.has_value());
    REQUIRE(d->shards() == 2);
    REQUIRE(d->pool().size() == 2);

    // 两个分片是**不同**实例（可证伪：改造前 loop_count=2 也只有 1 个 Gateway，
    // 此处 gateway_at(0)/(1) 同址，计数会被对方看到）
    Gateway& g0 = d->gateway_at(0);
    Gateway& g1 = d->gateway_at(1);
    REQUIRE(&g0 != &g1);

    // 分片键路由同一取模纪律：0 与 2 落同片，1 落另一片
    REQUIRE(&d->gateway_for(0) == &g0);
    REQUIRE(&d->gateway_for(1) == &g1);
    REQUIRE(&d->gateway_for(2) == &g0);
    REQUIRE(&d->gateway_for(3) == &g1);

    // 状态隔离：只往 0 号分片提交并 pump，1 号分片计数器必须纹丝不动
    const auto ref = g0.submit(make_req(Priority::P0_Interactive, "分片内容"));
    REQUIRE(ref != 0);
    REQUIRE(g1.counters().submitted == 0);
    const auto c = g0.pump(0);
    REQUIRE(c.has_value());
    REQUIRE(c->ok);
    REQUIRE(g0.counters().completed == 1);
    REQUIRE(g1.counters().completed == 0);
    REQUIRE(prov.calls() == 1);
}

// P2 接线：编译快照广播到全部 loop——非 0 号分片不得继续用旧配置
TEST_CASE("P2：Domain 编译快照广播到全部分片", "[unit][gateway][p2]") {
    FakeProvider prov;
    auto d = Domain::create(prov, Gateway::Caps{}, {.loop_count = 2});
    REQUIRE(d.has_value());
    d->start();

    auto cfg = std::make_shared<CompiledConfig>();
    cfg->lane_depth = {3, 3, 3, 3};
    d->publish_compiled(cfg);

    auto applied = [&d]() {
        return d->gateway_at(0).compiled()->lane_depth[0] == 3 &&
               d->gateway_at(1).compiled()->lane_depth[0] == 3;
    };
    bool ok = false;
    for (int i = 0; i < 400 && !ok; ++i) {
        ok = applied();
        if (!ok) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(ok);
    d->stop();
}

// ── P07 能力净化（docs/04-engineering.md M2-4）：三档能力 + fail-closed ─────────────
TEST_CASE("P07 能力净化：三档 Provider stats 与网关裁决一致", "[unit][gateway][p07]") {
    FakeProvider prov;
    ProviderCaps caps;
    caps.set(CapKind::Tools, CapLevel::Full);
    caps.set(CapKind::Json, CapLevel::Partial);
    caps.set(CapKind::Vision, CapLevel::Unavailable);
    prov.set_caps(caps);

    Gateway gw(prov);
    // 网关取的是 provider 自述：三档逐一相同（不重排、不漏项、不擅自放宽）
    REQUIRE(gw.provider_caps() == caps);
    for (const auto k : {CapKind::Tools, CapKind::Json, CapKind::Vision}) {
        REQUIRE(gw.provider_caps().of(k) == caps.of(k));
    }

    CompletionRequest base;
    base.prompt = "一句台词。";
    base.deadline_ms = 1000;

    // Full → 受理，记 full 档
    {
        auto r = base;
        r.need.need(CapKind::Tools);
        REQUIRE(gw.submit(std::move(r), 0) != 0);
        REQUIRE(gw.counters().capability_full == 1);
        REQUIRE(gw.counters().capability_partial == 0);
        REQUIRE(gw.counters().capability_denied == 0);
    }
    // Partial → 受理，记降级档（工具/JSON 输出由调用方校验）
    {
        auto r = base;
        r.need.need(CapKind::Json);
        REQUIRE(gw.submit(std::move(r), 0) != 0);
        REQUIRE(gw.counters().capability_partial == 1);
    }
    // Unavailable → 不受理（fail-closed，绝不"试试看"）
    {
        auto r = base;
        r.need.need(CapKind::Vision);
        REQUIRE(gw.submit(std::move(r), 0) == 0);
        REQUIRE(gw.counters().capability_denied == 1);
    }
    // 混合（Full + Unavailable）→ 仍拒：任一不可用即不送
    {
        auto r = base;
        r.need.need(CapKind::Tools);
        r.need.need(CapKind::Vision);
        REQUIRE(gw.submit(std::move(r), 0) == 0);
        REQUIRE(gw.counters().capability_denied == 2);
    }
    // 无能力声明 → 既有行为不变（不计任何能力档）
    {
        auto r = base;
        REQUIRE(gw.submit(std::move(r), 0) != 0);
        REQUIRE(gw.counters().capability_full == 1);
        REQUIRE(gw.counters().capability_partial == 1);
        REQUIRE(gw.counters().capability_denied == 2);
    }
    // 未声明的 provider（默认全 Unavailable）：任何能力要求都拒
    {
        FakeProvider bare;
        Gateway g2(bare);
        auto r = base;
        r.need.need(CapKind::Json);
        REQUIRE(g2.submit(std::move(r), 0) == 0);
        REQUIRE(g2.counters().capability_denied == 1);
        // 无要求仍可用（净化只作用于"声明了需求"的调用）
        auto plain = base;
        REQUIRE(g2.submit(std::move(plain), 0) != 0);
    }
}

// ── 异步在途（provider begin/take）与两个上限的可调性 ─────────────────
// 此前 kMaxInflight / kMaxSwitch 是硬编码常量，且**全库零用例覆盖**
// （FakeProvider 是同步的，从不走 begin/take）。参数化后补上覆盖。
namespace {

// 可控异步供应商：begin 只登记（绝不等待），take 由测试显式放货。
class AsyncProvider final : public LLMProvider {
public:
    struct Slot {
        uint64_t ref = 0;
        bool done = false;
        bool fail = false;
    };

    std::string name() const override { return "async"; }
    Completion complete(const CompletionRequest& req) override {
        // 同步兜底：不应被走到（begin 恒返回 true）
        Completion c;
        c.ok = true;
        c.text = req.prompt;
        return c;
    }
    ProviderCaps caps() const override { return ProviderCaps{}; }

    bool begin(const CompletionRequest& /*req*/, uint64_t ref) override {
        ++begins;
        slots.push_back(Slot{ref, false, false});
        return true;
    }
    std::optional<Completion> take(uint64_t ref) override {
        for (auto& s : slots) {
            if (s.ref != ref || !s.done) continue;
            s.done = false;   // 单次交付
            Completion c;
            c.request_ref = ref;
            c.provider = "async";
            c.ok = !s.fail;
            if (!s.fail) c.text = "ok";
            else {
                // context_too_long：decide_retry 走 truncate 分支（同号截断重投），
                // 不依赖凭据池即可真正重试——是 max_switch 封顶的干净注入面。
                // （Upstream/Rate/Quota 走 switch_key，无池时 can_retry=false 不会重投）
                c.error = "async:context_too_long";
                c.error_class = ErrorClass::Other;
                c.error_type = "context_too_long";
            }
            return c;
        }
        return std::nullopt;
    }
    void abort(uint64_t ref) override {
        for (auto& s : slots) {
            if (s.ref == ref) s.done = true;
        }
    }

    // 让某 ref 交付（ok 或失败）
    void deliver(uint64_t ref, bool ok = true) {
        for (auto& s : slots) {
            if (s.ref == ref) {
                s.done = true;
                s.fail = !ok;
                return;
            }
        }
    }
    std::size_t pending() const {
        std::size_t n = 0;
        for (const auto& s : slots) n += s.done ? 0 : 1;
        return n;
    }

    std::size_t begins = 0;
    std::vector<Slot> slots;
};

}   // namespace

TEST_CASE("P1：在途上限 max_inflight 可参数化并经编译快照热调", "[unit][gateway][p1]") {
    AsyncProvider prov;
    Gateway::Caps caps;
    caps.lane_depth = {16, 16, 16, 16};
    caps.max_inflight = 2;   // 只允许 2 件同时在途
    Gateway gw(prov, caps);

    REQUIRE(gw.compiled()->max_inflight == 2);

    // 投 4 件 P0。pump 每拍只推进一件队列件（begin 后立刻返回 nullopt）。
    // 前 2 拍填满在途；之后每拍 begin 都被 max_inflight 拦住，队列件原样留着。
    for (int i = 0; i < 4; ++i) {
        REQUIRE(gw.submit(make_req(Priority::P0_Interactive), 0) != 0);
    }
    REQUIRE(gw.counters().submitted == 4);

    REQUIRE_FALSE(gw.pump(1).has_value());   // begin#1 → 在途 1
    REQUIRE(prov.begins == 1);
    REQUIRE_FALSE(gw.pump(1).has_value());   // begin#2 → 在途 2（满）
    REQUIRE(prov.begins == 2);
    REQUIRE(gw.counters().async_started == 2);

    // 在途已满：再两拍 begin 都被上限拦住 → begin 次数不增、无结果
    REQUIRE_FALSE(gw.pump(1).has_value());
    REQUIRE_FALSE(gw.pump(1).has_value());
    REQUIRE(prov.begins == 2);
    REQUIRE(gw.counters().async_started == 2);
    // 关键：被拦住的件仍在队列里，没有丢弃/拒绝（上限是"缓一缓"不是"丢掉"）
    REQUIRE(gw.counters().rejected_hi == 0);
    REQUIRE(gw.counters().dropped_p2 == 0);
    REQUIRE(gw.counters().dropped_p3 == 0);

    // 放行一件 → 下一次 pump 先经 poll_inflight 交付它，在途降到 1
    prov.deliver(prov.slots[0].ref, true);
    const auto c0 = gw.pump(2);
    REQUIRE(c0.has_value());
    REQUIRE(c0->ok);
    REQUIRE(gw.counters().completed == 1);

    // 腾出位置后，下一拍才允许 begin 队列中的下一件（上限管"在途"非"总量"）
    REQUIRE_FALSE(gw.pump(2).has_value());
    REQUIRE(prov.begins == 3);

    // 热调上限：换手到 4 → 立刻可再塞三件
    auto wide = std::make_shared<CompiledConfig>();
    wide->lane_depth = {16, 16, 16, 16};
    wide->max_inflight = 4;
    gw.apply_compiled(std::move(wide));
    REQUIRE(gw.compiled()->max_inflight == 4);
}

TEST_CASE("P1：换号上限 max_switch 可参数化并经编译快照热调", "[unit][gateway][p1]") {
    // 失败 → 重试 → 再失败 … 的重试链必须封顶，否则故障被放大
    AsyncProvider prov;
    Gateway::Caps caps;
    caps.lane_depth = {16, 16, 16, 16};
    caps.max_switch = 0;   // 不重试：一次失败即终结
    Gateway gw(prov, caps);

    REQUIRE(gw.compiled()->max_switch == 0);

    REQUIRE(gw.submit(make_req(Priority::P0_Interactive), 0) != 0);
    REQUIRE_FALSE(gw.pump(1).has_value());   // begin，进在途
    REQUIRE(prov.begins == 1);

    // 失败交付：max_switch=0 → 不重投，直接终局失败
    prov.deliver(prov.slots[0].ref, false);
    const auto c = gw.pump(2);
    REQUIRE(c.has_value());
    REQUIRE_FALSE(c->ok);
    REQUIRE(gw.counters().failed == 1);
    REQUIRE(gw.counters().retried == 0);      // 一次都没重试
    REQUIRE(prov.begins == 1);                // 也没有第二次 begin

    // 热调：放宽到 2 → 同一个网关下次失败会重试
    auto loose = std::make_shared<CompiledConfig>();
    loose->lane_depth = {16, 16, 16, 16};
    loose->max_switch = 2;
    gw.apply_compiled(std::move(loose));
    REQUIRE(gw.compiled()->max_switch == 2);

    REQUIRE(gw.submit(make_req(Priority::P0_Interactive), 0) != 0);
    REQUIRE_FALSE(gw.pump(3).has_value());   // begin#2
    REQUIRE(prov.begins == 2);
    prov.deliver(prov.slots[1].ref, false);
    gw.pump(4);   // 失败 → 重试（重新 begin）
    REQUIRE(gw.counters().retried >= 1);
    REQUIRE(prov.begins > 2);   // 确实重新投了
}
