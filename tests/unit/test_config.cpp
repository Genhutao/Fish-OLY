// 单元：配置面（08）——分层合并 / 包络钳制 / 三级自调 / 规范编码 / canon_lock。
#include <oly/config/config.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <oly/core/id.hpp>

using namespace oly;
using namespace oly::config;

namespace {
const auto kCreator = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
const auto kPersonaSelf = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
}   // namespace

TEST_CASE("配置：分层合并 / 包络 / canon_lock", "[unit][config]") {
    // 下层覆盖上层
    Patch session_p;
    session_p.tau_base = 2.0f;
    Patch persona_p;
    persona_p.hard_cooldown = 7;
    const Layer eff_layers[] = {Layer{session_p}, Layer{persona_p}};
    const auto eff = merge(eff_layers);
    REQUIRE(eff.values.tau_base == 2.0f);
    REQUIRE(eff.values.hard_cooldown == 7);
    REQUIRE(eff.values.max_decisions == 2);   // 未触字段 = platform 基线

    // 包络：合并端防御钳制（历史 blob 越界兜底）
    Patch wild;
    wild.tau_base = 0.0001f;   // 低于 τ 地板
    wild.max_decisions = 999;  // 超 K 上限
    const Layer wild_layers[] = {Layer{wild}};
    const auto clamped = merge(wild_layers);
    REQUIRE(clamped.values.tau_base == 0.05f);
    REQUIRE(clamped.values.max_decisions == 8);

    // 提示板地板：Identity/Output 锁死（平台承诺）
    Patch floor_break;
    std::array<float, kSlotCount> b{0.01f, 0.13f, 0.08f, 0.25f, 0.22f, 0.08f, 0.01f};
    floor_break.budgets = b;
    const Layer fb_layers[] = {Layer{floor_break}};
    const auto fb = merge(fb_layers);
    REQUIRE(fb.values.budgets[kIdentity] == 0.12f);
    REQUIRE(fb.values.budgets[kOutput] == 0.12f);
    float sum = 0.0f;
    for (const auto x : fb.values.budgets) sum += x;
    REQUIRE(sum <= 1.0f + 0.001f);

    // 内容寻址：同值同 id、异值异 id（行为归因粒度）
    const auto eff2 = merge(eff_layers);   // 同输入重跑 → 同 id（内容寻址）
    REQUIRE(eff.content_id == eff2.content_id);
    Patch other;
    other.tau_base = 2.5f;
    const Layer only_session[] = {Layer{session_p}};
    REQUIRE(merge(only_session).content_id != eff.content_id);
    const Layer only_other[] = {Layer{other}};
    REQUIRE(merge(only_other).content_id != eff.content_id);

    // canon_lock（08 §3 世界锁定类）：world 层锁定 → session/persona 覆盖整体失效
    Layer world;
    Patch wp;
    wp.tau_base = 3.0f;
    world.patch = wp;
    world.canon_lock = true;
    const Layer locked_layers[] = {world, Layer{session_p}, Layer{persona_p}};
    const auto locked = merge(locked_layers);
    REQUIRE(locked.values.tau_base == 3.0f);
    REQUIRE(locked.values.hard_cooldown == 2);   // persona 覆盖被锁
}

TEST_CASE("配置：三级自调裁决（08 §3）", "[unit][config]") {
    Patch persona_fields;   // 人格类：外向度（τ）+ 记忆召回
    persona_fields.tau_base = 0.8f;
    persona_fields.recall_topk = 8;

    // 人格类仅创建者
    const auto by_creator = authorize_persona(persona_fields, kCreator, kCreator, false);
    REQUIRE(by_creator.allow);
    const auto by_self = authorize_persona(persona_fields, kPersonaSelf, kCreator, true);
    REQUIRE_FALSE(by_self.allow);   // 角色自调性格 = 越权（denial 可见）
    REQUIRE(by_self.reason == "config:persona-fields-creator-only");

    Patch ops_fields;   // 操作类：提示板预算微调
    std::array<float, kSlotCount> b{0.12f, 0.10f, 0.08f, 0.30f, 0.22f, 0.06f, 0.12f};
    ops_fields.budgets = b;

    // 操作类：创建者天然可调；角色需 tune_self 授权边
    REQUIRE(authorize_persona(ops_fields, kCreator, kCreator, false).allow);
    REQUIRE_FALSE(authorize_persona(ops_fields, kPersonaSelf, kCreator, false).allow);
    REQUIRE(authorize_persona(ops_fields, kPersonaSelf, kCreator, true).allow);

    // 空 patch 拒绝
    Patch none;
    REQUIRE_FALSE(authorize_persona(none, kCreator, kCreator, true).allow);
}

TEST_CASE("配置：规范编码——同输入逐字节同输出 / 事件往返", "[unit][config]") {
    Patch p;
    p.tau_base = 2.0f;
    p.hard_cooldown = 5;
    Weights w;
    w.mention = 2.2f;
    w.topic = 0.9f;
    p.weights = w;
    std::array<float, kSlotCount> b{0.12f, 0.10f, 0.08f, 0.30f, 0.22f, 0.06f, 0.12f};
    p.budgets = b;

    const auto raw1 = encode_patch(p);
    const auto raw2 = encode_patch(p);
    REQUIRE(raw1 == raw2);

    const auto back = decode_patch(raw1);
    REQUIRE(back.tau_base == p.tau_base);
    REQUIRE(back.hard_cooldown == p.hard_cooldown);
    REQUIRE(back.weights.has_value());
    REQUIRE(*back.weights == w);
    REQUIRE(back.budgets == p.budgets);

    // 损坏载荷 → 空 patch（解码一次置错语义）
    auto bad = raw1;
    bad[1] = static_cast<std::byte>(0xFF);
    REQUIRE(decode_patch(bad).empty());

    // Values 规范编码 → ContentId 稳定（行为归因键）
    const auto eff = platform_defaults();
    const auto again = finalize(eff.values);
    REQUIRE(eff.content_id == again.content_id);
}

// ── 平台包络可注入（08 §2；L5 热调）────────────────────────────────────
// 包络此前是进程内常量：clamp/finalize/merge 内部一律写死 Envelope{}，
// 运营无法调整每拍决策上限、召回上限、权重地板，必须重编译。
// 现改为可注入，且**同一调用链必须用同一份**——否则预检放行、finalize
// 静默钳制，越界既不被拒也不被记录。
TEST_CASE("包络：finalize/merge 可注入自定义包络", "[unit][config]") {
    const Envelope def{};
    REQUIRE(def.k_max == 8);
    REQUIRE(def.recall_max == 16);

    Envelope tight;
    tight.k_max = 2;              // 运营收紧：每拍最多 2 条决策
    tight.recall_max = 4;
    tight.tau_floor = 0.20f;

    // 默认包络：越界值被钳到默认上限
    Values v{};
    v.max_decisions = 999;
    v.recall_topk = 999;
    v.tau_base = 0.0001f;
    const auto d = finalize(v);
    REQUIRE(d.values.max_decisions == 8);
    REQUIRE(d.values.recall_topk == 16);
    REQUIRE(d.values.tau_base == 0.05f);

    // 注入的紧包络：同一份输入被钳到更小的界
    const auto t = finalize(v, tight);
    REQUIRE(t.values.max_decisions == 2);
    REQUIRE(t.values.recall_topk == 4);
    REQUIRE(t.values.tau_base == 0.20f);
    // 归因键随之不同（参数值变了 → 内容 id 必须变）
    REQUIRE(d.content_id != t.content_id);

    // merge 同样接受注入（合并端兜底钳制用同一份包络）
    Patch wild;
    wild.max_decisions = 999;
    const Layer layers[] = {Layer{wild}};
    REQUIRE(merge(layers).values.max_decisions == 8);
    REQUIRE(merge(layers, tight).values.max_decisions == 2);

    // 括在包络内的值不受影响（注入不是"一律收紧"，而是"换了承诺边界"）
    Values ok{};
    ok.max_decisions = 2;
    ok.recall_topk = 4;
    ok.tau_base = 0.30f;
    const auto passthrough = finalize(ok, tight);
    REQUIRE(passthrough.values.max_decisions == 2);
    REQUIRE(passthrough.values.recall_topk == 4);
    REQUIRE(passthrough.values.tau_base == Catch::Approx(0.30f));
}

TEST_CASE("R4 包络校验：只拦自相矛盾，坏配置不静默放行", "[config][envelope]") {
    REQUIRE(config::validate_envelope(config::Envelope{}).has_value());

    auto bad = [](auto mutate) {
        config::Envelope e;
        mutate(e);
        return !config::validate_envelope(e).has_value();
    };
    REQUIRE(bad([](auto& e) { e.tau_floor = 0.0f; }));
    REQUIRE(bad([](auto& e) { e.tau_floor = 1.5f; }));
    REQUIRE(bad([](auto& e) { e.k_max = 0; }));
    REQUIRE(bad([](auto& e) { e.recall_max = 0; }));
    REQUIRE(bad([](auto& e) { e.budget_slot_max = 0.0f; }));
    REQUIRE(bad([](auto& e) { e.budget_slot_max = 1.5f; }));
    REQUIRE(bad([](auto& e) {
        e.budget_floor_identity = 0.7f;
        e.budget_floor_output = 0.7f;
    }));
    REQUIRE(bad([](auto& e) {
        e.budget_slot_max = 0.3f;
        e.budget_floor_identity = 0.4f;
    }));

    // 边界：地板之和恰好 1 合法（此时自由槽归零，见下一条用例）
    auto edge = config::Envelope{};
    edge.budget_floor_identity = 0.12f;
    edge.budget_floor_output = 0.88f;
    edge.budget_slot_max = 1.0f;
    REQUIRE(config::validate_envelope(edge).has_value());
}

TEST_CASE("R4 预算不变量：地板钉死时 Σbudgets 仍不超过 1", "[config][envelope]") {
    // 对抗包络：两块地板各 0.49，其余五槽各要 1.0（总需求远超 1）。
    // 旧实现"整体除以 sum 再抬地板"会让和回到 > 1；精确让出必须收敛到 ≤ 1。
    config::Envelope env;
    env.budget_slot_max = 1.0f;
    env.budget_floor_identity = 0.49f;
    env.budget_floor_output = 0.49f;
    REQUIRE(config::validate_envelope(env).has_value());

    Values v{};
    v.budgets = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    const auto eff = config::finalize(v, env);
    float sum = 0.0f;
    for (const auto b : eff.values.budgets) sum += b;
    REQUIRE(sum <= 1.0f + 1e-5f);
    // 地板是下限：压缩后每槽都不得低于地板，且高于地板的槽仍保留相对排序
    REQUIRE(eff.values.budgets[config::kIdentity] >= 0.49f);
    REQUIRE(eff.values.budgets[config::kOutput] >= 0.49f);
    REQUIRE(eff.values.budgets[config::kIdentity] > eff.values.budgets[config::kMemory]);

    // 同输入同输出（让出算法不得引入顺序依赖）
    Values v2{};
    v2.budgets = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    REQUIRE(config::finalize(v2, env).content_id == eff.content_id);

    // 地板真正“钉死”的形态：全部低于地板时地板原样生效（既有语义不变）
    config::Envelope pinned = config::Envelope{};
    Values low{};
    low.budgets = {0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f};
    const auto eff2 = config::finalize(low, pinned);
    REQUIRE(eff2.values.budgets[config::kIdentity] == pinned.budget_floor_identity);
    REQUIRE(eff2.values.budgets[config::kOutput] == pinned.budget_floor_output);
}
