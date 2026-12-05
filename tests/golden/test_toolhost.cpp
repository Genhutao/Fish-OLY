// 黄金场景：工具宿主接线（P17 接线点；P15/P27 在此接，docs/04-engineering.md M2-5/M2-7）。
//   验收：模型回文经三道闸——声明内调用入队（tool_call.invoked）、未声明/坏格式
//   零入队（tool_call.dropped shadow 事实恰一次）；未接宿主 = 既有黄金流不变
//   （闸不启用，围栏块不裁决）；P17 目录未就绪 → 工具面整体退避；P27 缓存面。
//
// 约定：ToolInvoke 载荷 text = 工具名、director_kind = 规范化 args JSON；
// oc.text 保持完整回文（围栏块是消息的一部分——message.appended 不变）。
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/deliberation.hpp>
#include <oly/session/session_runtime.hpp>
#include <oly/session/toolhost.hpp>
#include <oly/skill/skill.hpp>
#include <oly/tool/tool_gate.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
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
constexpr uint64_t kTickMs = 1000;

// 点名驱动（同 test_deliberation_e2e）：只留 mention 权重——静默拍事件流完全可控
session::DeliberationConfig mention_only() {
    session::DeliberationConfig cfg;
    session::AttentionWeights w{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    w.mention = 2.0f;
    cfg.weights = w;
    cfg.score.tau_base = 0.5f;
    cfg.score.hard_cooldown = 0;
    return cfg;
}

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
    s.canon = "工具庭院。";
    s.members.push_back(domain::Member{s.owner, domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

struct Fixture {
    std::filesystem::path dir;
    domain::DomainRegistry reg;
    std::optional<logdb::SegmentStore> store;
    exec::TickWheel wheel;
    gateway::FakeProvider prov;
    gateway::Gateway gw;
    session::ToolHost host;

    explicit Fixture(std::vector<std::string> scripted)
        : dir(std::filesystem::temp_directory_path() /
              ("oly-golden-toolhost-" + UlidFactory{}.next().str())),
          prov(std::move(scripted)),
          gw(prov) {
        build_world(reg);
        auto s = logdb::SegmentStore::open(
            dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
        REQUIRE(s.has_value());
        store = std::move(s.value());

        host.declare(tool::ToolDecl{"weather.lookup", 1, /*pure_readonly=*/true});
        host.declare(tool::ToolDecl{"note.write", 1, /*pure_readonly=*/false});
    }

    ~Fixture() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    session::SessionRuntime::Deps deps() { return {reg, *store, wheel, kTickMs, {}}; }
};

session::Command cmd_of(const domain::PrincipalId actor, std::string text) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = actor;
    c.action = session::CmdAction::SendMessage;
    c.text = std::move(text);
    return c;
}

std::vector<events::EventEnvelope> dump(logdb::SegmentStore& store) {
    auto all = store.read_range(0, 4096);
    REQUIRE(all.has_value());
    return all.value();
}

std::size_t count_type(const std::vector<events::EventEnvelope>& all, std::string_view type) {
    std::size_t n = 0;
    for (const auto& e : all) {
        if (e.type == type) ++n;
    }
    return n;
}

std::string payload_of(const std::vector<events::EventEnvelope>& all, std::string_view type) {
    for (const auto& e : all) {
        if (e.type == type) {
            return std::string(reinterpret_cast<const char*>(e.payload_bin.data()),
                               e.payload_bin.size());
        }
    }
    return {};
}

// 一整轮：点名 → turn 打开 → 驱动应答（闸裁决）→ 事件落账
void run_round(session::SessionRuntime& rt, logdb::SegmentStore& store) {
    REQUIRE(rt.enqueue(cmd_of(pid_of(kRoot), "苍月千鹤，查一下。")) ==
            session::SessionRuntime::Enqueue::Ok);
    (void)rt.drain(64);
    uint64_t now = 0;
    for (int t = 0; t < 3; ++t) {
        now += kTickMs;
        (void)rt.advance_clock(now);
        (void)rt.drain(64);
    }
    (void)store;
}

}   // namespace

TEST_CASE("P17 工具宿主：声明内调用入队 + 未声明零入队", "[toolhost]") {
    Fixture fx({"【千鹤】查一下。\n```tool\n{\"name\":\"weather.lookup\",\"args\":{\"city\":\"杭州\"}}\n```\n"
                "再看这个。\n```tool\n{\"name\":\"hacker.root\",\"args\":{}}\n```"});
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());
    auto drv = std::make_unique<session::DeliberationDriver>(
        pid_of(kAlice), fx.gw, std::vector<std::string>{}, mention_only());
    drv->attach_tool_host(&fx.host);
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    run_round(*rt, *fx.store);

    const auto all = dump(*fx.store);
    CHECK(count_type(all, "message.appended") >= 2);      // 用户点名 + 角色回文（含围栏块原文）
    CHECK(count_type(all, "tool_call.invoked") == 1);     // 声明内的调用恰一次
    CHECK(count_type(all, "tool_call.dropped") == 1);     // 未声明的零入队（shadow 事实）
    CHECK(payload_of(all, "tool_call.invoked").find("weather.lookup") != std::string::npos);
    CHECK(payload_of(all, "tool_call.dropped").find("hacker.root") != std::string::npos);
}

TEST_CASE("P17 未接宿主：回文零裁决，围栏块不产生调用事实", "[toolhost]") {
    Fixture fx({"【千鹤】好。\n```tool\n{\"name\":\"weather.lookup\",\"args\":{}}\n```"});
    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());
    auto drv = std::make_unique<session::DeliberationDriver>(
        pid_of(kAlice), fx.gw, std::vector<std::string>{}, mention_only());
    // 不 attach_tool_host —— 闸不启用（既有装配形态）
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    run_round(*rt, *fx.store);

    const auto all = dump(*fx.store);
    CHECK(count_type(all, "tool_call.invoked") == 0);
    CHECK(count_type(all, "tool_call.dropped") == 0);
    CHECK(count_type(all, "message.appended") >= 2);   // 回文照常落流
}

TEST_CASE("P17 目录未就绪：工具面整体退避", "[toolhost]") {
    // provider 失败 → refresh 返回 complete=false 且缓存不动（P17 语义）
    class FailingProvider final : public skill::SkillProvider {
    public:
        Result<std::vector<skill::Skill>> list() override {
            return unexpected(err("skill:timeout", "注入失败"));
        }
        Result<skill::Skill> get(std::string_view) override {
            return unexpected(err("skill:timeout", "注入失败"));
        }
    };
    Fixture fx({"【千鹤】好。\n```tool\n{\"name\":\"weather.lookup\",\"args\":{}}\n```"});
    skill::Catalog catalog;
    catalog.attach(skill::Layer::Builtin, 0, "builtin", std::make_shared<FailingProvider>());
    (void)catalog.refresh();
    CHECK_FALSE(catalog.cached().complete);
    fx.host.attach_catalog(&catalog);

    auto rt = session::SessionRuntime::create(sid_of(kSess), fx.deps(), 0);
    REQUIRE(rt.has_value());
    auto drv = std::make_unique<session::DeliberationDriver>(
        pid_of(kAlice), fx.gw, std::vector<std::string>{}, mention_only());
    drv->attach_tool_host(&fx.host);
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    run_round(*rt, *fx.store);

    const auto all = dump(*fx.store);
    CHECK(count_type(all, "tool_call.invoked") == 0);   // 未就绪 → 零裁决零入队
    CHECK(count_type(all, "message.appended") >= 2);    // 回文照常
}

TEST_CASE("P27 缓存面：readonly 可缓存 + 写类永不 + 失效联动", "[toolhost]") {
    session::ToolHost host;
    const tool::ToolDecl weather{"weather.lookup", 1, true};
    const tool::ToolDecl note{"note.write", 1, false};
    host.declare(weather);
    host.declare(note);

    tool::CacheKey k;
    k.tool_id = "weather.lookup";
    k.version = 1;
    k.scope = "sess";
    std::array<std::byte, 32> hb{};
    hb[0] = std::byte{1};
    k.args_hash = ContentId::from_bytes(hb);

    // 写类经宿主写入口直接拒绝（契约：写类永不缓存，宁可不中不可脏读）
    tool::CacheKey wk = k;
    wk.tool_id = "note.write";
    CHECK_FALSE(host.cache_put(note, wk, tool::CacheEntry{"{}", 0, 0}, 1000));
    CHECK(host.cache().size() == 0);

    CHECK(host.cache_put(weather, k, tool::CacheEntry{"{\"t\":\"晴\"}", 1000, 7}, 1000));
    REQUIRE(host.cache().get(k, 1100).has_value());
    CHECK(host.cache().get(k, 1100)->result_json == "{\"t\":\"晴\"}");

    // 失效事件（canon.switch）后不命中
    host.cache().invalidate(tool::InvalidateReason::CanonSwitch);
    CHECK_FALSE(host.cache().get(k, 1100).has_value());
}
