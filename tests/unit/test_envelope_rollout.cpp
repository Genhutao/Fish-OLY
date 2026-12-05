// 运行期包络下发（R4）：包络是**钳制边界**，改了必须对既有会话立即重算。
//
// 这条用例防的是最坏的一种静默失效：下发只对"之后创建"的会话生效，老会话继续
// 按已被撤销的承诺运行，而运维读面显示"已下发成功"。世界于是同时存在两套边界，
// 且没有任何地方报错。
#include <oly/config/config.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/session_runtime.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <memory>
#include <string>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kAlice = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
constexpr const char* kSess = "01ARZ3NDEKTSV4RRFFQ69G5FDY";

void build_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    domain::Principal a;
    a.id = pid_of(kAlice);
    a.kind = domain::PrincipalKind::Persona;
    a.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(a).has_value());
    REQUIRE(reg.add_persona(pid_of(kAlice), pid_of(kRoot),
                            domain::CardBody{"苍月千鹤", "锚", ""})
                .has_value());
    domain::Session s;
    s.id = SessionId::from_string(kSess).value();
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院。";
    s.members.push_back(domain::Member{pid_of(kRoot), domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

session::Command config_cmd(const domain::PrincipalId actor, const config::Patch& patch) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = actor;
    c.action = session::CmdAction::ConfigSet;
    c.config_patch = config::encode_patch(patch);
    return c;
}

}   // namespace

TEST_CASE("包络下发：既有会话立即按新边界重钳制", "[unit][session][envelope]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-envelope-rollout-" + UlidFactory{}.next().str());
    domain::DomainRegistry reg;
    build_world(reg);
    const auto sid = SessionId::from_string(kSess).value();
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};
    auto rt = session::SessionRuntime::create(sid, deps, 0);
    REQUIRE(rt.has_value());

    // 基线：默认包络（k_max=8 / recall_max=16）下 Values 默认值不被钳制
    REQUIRE(rt->effective().values.max_decisions == 2);
    REQUIRE(rt->effective().values.recall_topk == 4);
    const auto base_id = rt->effective().content_id;

    // 会话层把自己的旋钮推到默认包络允许的上界（4 / 6）
    {
        config::Patch p;
        p.max_decisions = 4;
        p.recall_topk = 6;
        REQUIRE(rt->enqueue(config_cmd(pid_of(kRoot), p)) ==
                session::SessionRuntime::Enqueue::Ok);
        REQUIRE(rt->drain(64).has_value());
        REQUIRE(rt->effective().values.max_decisions == 4);
        REQUIRE(rt->effective().values.recall_topk == 6);
    }
    const auto raised_id = rt->effective().content_id;
    CHECK(raised_id != base_id);

    // ── 运营下发：收窄边界（k_max=2 / recall_max=4）──────────────────
    config::Envelope narrow;
    narrow.k_max = 2;
    narrow.recall_max = 4;
    REQUIRE(config::validate_envelope(narrow).has_value());
    rt->rebind_envelope(narrow);

    // 立即生效：不是"下一个会话才用新边界"
    CHECK(rt->effective().values.max_decisions == 2);
    CHECK(rt->effective().values.recall_topk == 4);
    // 边界变了 → 内容寻址 id 变（decision.recorded 的归因锚跟着变）
    CHECK(rt->effective().content_id != raised_id);

    // ── 再放宽：边界是钳制而不是"一次性下调"────────────────────────
    // 注意 session_values_ 已被收窄过一次（4→2 / 6→4）；放宽包络不会自动把
    // 会话旋钮抬回去——那是会话自己的配置，包络只管上限。这条断言防的是
    // "把 clamp 写成了双向赋值"（那会把会话配置偷换成包络值）。
    config::Envelope wide;
    wide.k_max = 8;
    wide.recall_max = 16;
    rt->rebind_envelope(wide);
    CHECK(rt->effective().values.max_decisions == 2);
    CHECK(rt->effective().values.recall_topk == 4);
}
