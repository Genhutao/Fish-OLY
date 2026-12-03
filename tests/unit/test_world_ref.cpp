// 世界键（09 §2）：世界 = 同 canon 会话族。判据（可证伪）：
//   ① 同 canon 的两个会话 → 同一世界键（会话族共享预算）；
//   ② 换 canon → 世界键变（新预算周期）；
//   ③ 空 canon → nil（无世界 = 旁路，不把"没写世界观"的会话全算成一个世界）；
//   ④ 显式注入 cfg.world_ref → 优先于派生（测试/直连可钉死）。
//
// 观测面 = DecisionTrace::world_ref。它同时是归因原料（"这次花的是哪个世界的预算"），
// 所以断言 trace 而不是内部成员——内部成员怎么缓存都不影响契约。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/session/deliberation.hpp>

#include <catch2/catch_test_macros.hpp>

#include <span>
#include <string>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}
domain::SessionId sid_of(std::string_view s) {
    return SessionId::from_string(s).value();
}

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kAlice = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
constexpr const char* kSessA = "01ARZ3NDEKTSV4RRFFQ69G5FDY";
constexpr const char* kSessB = "01ARZ3NDEKTSV4RRFFQ69G5FDZ";
constexpr const char* kSessC = "01ARZ3NDEKTSV4RRFFQ69G5FE0";

void build_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    domain::Principal p;
    p.id = pid_of(kAlice);
    p.kind = domain::PrincipalKind::Persona;
    p.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(p).has_value());
    REQUIRE(reg.add_persona(p.id, pid_of(kRoot), domain::CardBody{"苍月千鹤", "锚", ""})
                .has_value());

    auto add = [&](const char* sid, const std::string& canon) {
        domain::Session s;
        s.id = sid_of(sid);
        s.owner = pid_of(kRoot);
        s.canon = canon;
        s.members.push_back(domain::Member{s.owner, domain::SessionRole::Owner, 0});
        s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
        REQUIRE(reg.create_session(s).has_value());
    };
    add(kSessA, "月下庭院。");   // A、B 同 canon
    add(kSessB, "月下庭院。");
    add(kSessC, "");             // C 无世界观
}

session::DeliberationConfig base_cfg() {
    session::DeliberationConfig cfg;
    session::AttentionWeights w{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    w.mention = 2.0f;
    cfg.weights = w;
    cfg.score.tau_base = 0.5f;
    cfg.score.hard_cooldown = 0;
    cfg.window_size = 8;
    return cfg;
}

// 一次 tick 并取 trace 的世界键。消息带角色名 → mention 抬高 attention → 必然发言，
// trace 必被写（否则断言的是"没发生"，而不是"发生了什么"）。
ContentId world_of(domain::DomainRegistry& reg, const char* sid, std::vector<domain::Msg>& msgs,
                   gateway::Gateway& gw) {
    session::TickContext ctx;
    ctx.tick = 1;
    ctx.now_ms = 1000;
    ctx.registry = &reg;
    ctx.session = reg.session(sid_of(sid));
    ctx.window = std::span(msgs);
    ctx.new_messages = std::span(msgs);

    session::DeliberationDriver drv(pid_of(kAlice), gw, std::vector<std::string>{"……"},
                                    base_cfg());
    (void)drv.on_tick(ctx);
    REQUIRE(drv.last_trace().has_value());
    return drv.last_trace()->world_ref;
}

}   // namespace

TEST_CASE("世界键：同 canon 会话族共享、换 canon 换世界、空 canon 旁路", "[unit][session][world]") {
    domain::DomainRegistry reg;
    build_world(reg);

    gateway::FakeProvider prov({"【千鹤】还在。"});
    gateway::Gateway gw(prov);

    std::vector<domain::Msg> msgs{domain::Msg{1, pid_of(kRoot), "苍月千鹤，古井还在吗？"}};

    const auto wa = world_of(reg, kSessA, msgs, gw);
    const auto wb = world_of(reg, kSessB, msgs, gw);
    REQUIRE_FALSE(wa.is_nil());
    REQUIRE(wa == wb);   // ① 同 canon = 同一世界（会话族）

    // ② 换 canon → 另一个世界（预算周期重置）
    reg.session(sid_of(kSessB))->canon = "秋日庭院。落叶满阶。";
    const auto wb2 = world_of(reg, kSessB, msgs, gw);
    REQUIRE_FALSE(wb2.is_nil());
    REQUIRE(wb2 != wa);

    // ③ 空 canon → nil（旁路；否则所有"没写世界观"的会话会被合并成一个假世界）
    const auto wc = world_of(reg, kSessC, msgs, gw);
    REQUIRE(wc.is_nil());
}

TEST_CASE("世界键：显式注入优先于 canon 派生", "[unit][session][world]") {
    domain::DomainRegistry reg;
    build_world(reg);

    gateway::FakeProvider prov({"【千鹤】还在。"});
    gateway::Gateway gw(prov);

    std::vector<domain::Msg> msgs{domain::Msg{1, pid_of(kRoot), "苍月千鹤，古井还在吗？"}};

    // 直接构造 driver：显式世界键非 nil 时不得被 canon 覆盖
    const auto pinned = ContentId::from_bytes([] {
        std::array<std::byte, 32> b{};
        b[0] = std::byte{0x7f};
        return b;
    }());

    session::DeliberationConfig cfg = base_cfg();
    cfg.world_ref = pinned;
    session::DeliberationDriver drv(pid_of(kAlice), gw, std::vector<std::string>{"……"}, cfg);

    session::TickContext ctx;
    ctx.tick = 1;
    ctx.now_ms = 1000;
    ctx.registry = &reg;
    ctx.session = reg.session(sid_of(kSessA));   // canon = 月下庭院。
    ctx.window = std::span(msgs);
    ctx.new_messages = std::span(msgs);
    (void)drv.on_tick(ctx);

    REQUIRE(drv.last_trace().has_value());
    REQUIRE(drv.last_trace()->world_ref == pinned);

    // 反向对照：同 canon 下不注入 → 派生值必然不同于 pinned（证明注入真的在起作用，
    // 而不是"恰好算出来一样"）
    const auto derived = world_of(reg, kSessA, msgs, gw);
    REQUIRE(derived != pinned);
}
