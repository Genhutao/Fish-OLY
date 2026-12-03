// P17 技能目录 → 提示板 Skills 槽（生产链路的可证伪验证）。
// 关键断言不是"目录有东西"，而是**模型真的看到了技能清单**——目录 API 与提示板
// 之间的那段胶水（DeliberationDriver::assemble）此前是零覆盖。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/deliberation.hpp>
#include <oly/session/session_runtime.hpp>
#include <oly/skill/skill.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}
SessionId sid_of(std::string_view s) {
    return SessionId::from_string(s).value();
}
constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kAlice = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
constexpr const char* kSess = "01ARZ3NDEKTSV4RRFFQ69G5FDY";

// 捕获型供应商：把模型真正收到的 prompt 留下来（FakeProvider 不暴露请求）。
class CaptureProvider final : public gateway::LLMProvider {
public:
    std::string name() const override { return "capture"; }
    gateway::Completion complete(const gateway::CompletionRequest& req) override {
        last_prompt = req.prompt;
        gateway::Completion c;
        c.text = "【千鹤】嗯。";
        return c;
    }
    std::string last_prompt;
};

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
    domain::Session s;
    s.id = sid_of(kSess);
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院。";
    s.members.push_back(domain::Member{s.owner, domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

}   // namespace

TEST_CASE("P17 静态目录：空表也完整（没配技能不是目录损坏）", "[skill][catalog]") {
    skill::Catalog cat;
    cat.attach(skill::Layer::Builtin, 0, "deployment",
               std::make_shared<skill::StaticProvider>(std::vector<skill::Skill>{}));
    const auto snap = cat.refresh();
    REQUIRE(snap.complete);       // 无发现动作 → 恒完整
    REQUIRE(snap.visible.empty());   // 但没有技能，不是"假装有"
}

TEST_CASE("P17 技能清单真的进提示板（目录 → 驱动 → prompt）", "[skill][catalog][prompt]") {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("oly-skill-prompt-" + UlidFactory{}.next().str());
    domain::DomainRegistry reg;
    build_world(reg);
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = pid_of(kRoot);
    c.action = session::CmdAction::SendMessage;
    c.text = "苍月千鹤，帚在哪？";
    REQUIRE(rt->enqueue(c) == session::SessionRuntime::Enqueue::Ok);
    (void)rt->drain(64);

    // 目录：一条模型可见技能 + 一条模型不可见（必须被 model_view 过滤）
    skill::Catalog cat;
    std::vector<skill::Skill> table;
    table.push_back(skill::Skill{.name = "courtyard.sweep",
                                 .description = "清扫庭院",
                                 .when_to_use = "有人问起帚或落叶",
                                 .layer = skill::Layer::Builtin});
    table.push_back(skill::Skill{.name = "ops.only",
                                 .description = "运维专用",
                                 .when_to_use = "",
                                 .model_invocable = false,
                                 .layer = skill::Layer::Builtin});
    cat.attach(skill::Layer::Builtin, 0, "deployment",
               std::make_shared<skill::StaticProvider>(std::move(table)));
    REQUIRE(cat.refresh().complete);

    CaptureProvider prov;
    gateway::Gateway gw(prov);
    session::DeliberationConfig cfg;
    session::AttentionWeights w{};
    w.mention = 2.0f;
    cfg.weights = w;
    cfg.score.tau_base = 0.5f;
    cfg.score.hard_cooldown = 0;
    cfg.skill_catalog = &cat;
    auto drv = std::make_unique<session::DeliberationDriver>(
        pid_of(kAlice), gw, std::vector<std::string>{"……"}, cfg);
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    uint64_t now = 0;
    for (int t = 0; t < 3; ++t) {
        now += 1000;
        (void)rt->advance_clock(now);
        (void)rt->drain(64);
    }

    REQUIRE_FALSE(prov.last_prompt.empty());
    REQUIRE(prov.last_prompt.find("courtyard.sweep") != std::string::npos);
    REQUIRE(prov.last_prompt.find("清扫庭院") != std::string::npos);
    // model_invocable=false 的技能不得出现在模型可见面（泄露面收窄）
    REQUIRE(prov.last_prompt.find("ops.only") == std::string::npos);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
