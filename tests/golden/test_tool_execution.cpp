// P17 工具执行闭环（docs/04-engineering.md）：过闸调用 → sandbox 强制点 → 执行 → tool.result 事实回填。
// 纪律：失败也事件化（不留孤儿调用）；沙箱无后端 fail-closed 绝不裸跑；结果可归因。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/logdb/store.hpp>
#include <oly/sandbox/sandbox.hpp>
#include <oly/session/deliberation.hpp>
#include <oly/session/session_runtime.hpp>
#include <oly/session/toolhost.hpp>
#include <oly/tool/builtin_tools.hpp>
#include <oly/tool/tool_executor.hpp>
#include <oly/tool/tool_gate.hpp>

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
constexpr uint64_t kTickMs = 1000;

class FullBackend final : public sandbox::Backend {
public:
    sandbox::Enforcement enforcement() const override { return sandbox::Enforcement::Full; }
    bool available() const override { return true; }
};

session::DeliberationConfig mention_only() {
    session::DeliberationConfig cfg;
    session::AttentionWeights w{};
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
    bool executed = false;

    explicit Fixture(std::string scripted)
        : dir(std::filesystem::temp_directory_path() /
              ("oly-tool-exec-" + UlidFactory{}.next().str())),
          prov({std::move(scripted)}), gw(prov) {
        build_world(reg);
        auto s = logdb::SegmentStore::open(
            dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
        REQUIRE(s.has_value());
        store = std::move(s.value());
        host.declare(tool::ToolDecl{"weather.lookup", 1, true});
    }
    ~Fixture() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    session::SessionRuntime::Deps deps() { return {reg, *store, wheel, kTickMs, {}}; }
};

std::size_t count_type(const std::vector<events::EventEnvelope>& all, std::string_view type) {
    std::size_t n = 0;
    for (const auto& e : all) if (e.type == type) ++n;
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
void run_round(session::SessionRuntime& rt) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = pid_of(kRoot);
    c.action = session::CmdAction::SendMessage;
    c.text = "苍月千鹤，查一下。";
    REQUIRE(rt.enqueue(c) == session::SessionRuntime::Enqueue::Ok);
    const auto drained = rt.drain(64);
    if (!drained) FAIL("drain failed: " << drained.error().code << " / " << drained.error().message);
    uint64_t now = 0;
    for (int t = 0; t < 3; ++t) {
        now += kTickMs;
        (void)rt.advance_clock(now);
        (void)rt.drain(64);
    }
}
auto dump(logdb::SegmentStore& store) {
    auto all = store.read_range(0, 4096);
    if (!all) FAIL("read_range failed: " << all.error().code << " / " << all.error().message);
    return all.value();
}

}   // namespace

TEST_CASE("执行闭环：Full 后端 + 已注册工具 → tool.result 回填", "[toolhost][executor]") {
    Fixture fx({"【千鹤】\n```tool\n{\"name\":\"weather.lookup\",\"args\":{\"city\":\"杭州\"}}\n```"});
    tool::ToolRegistry reg;
    REQUIRE(reg.add(tool::ToolDecl{"weather.lookup", 1, true},
                    [](const tool::ToolCall&, const tool::ExecContext&) {
                        return tool::ExecOutcome{true, "晴 23C", {}};
                    }));
    sandbox::Gate gate;
    tool::ToolExecutor exec(reg, gate);

    auto deps = fx.deps();
    deps.tool_executor = &exec;
    deps.tool_backend = std::make_shared<FullBackend>();
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());
    auto drv = std::make_unique<session::DeliberationDriver>(
        pid_of(kAlice), fx.gw, std::vector<std::string>{}, mention_only());
    drv->attach_tool_host(&fx.host);
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    run_round(*rt);

    const auto all = dump(*fx.store);
    CHECK(count_type(all, "tool_call.invoked") == 1);
    CHECK(count_type(all, "tool.result") == 1);
    const auto payload = payload_of(all, "tool.result");
    CHECK(payload.find("weather.lookup") != std::string::npos);
    CHECK(payload.find("晴 23C") != std::string::npos);
}

TEST_CASE("执行闭环：沙箱无后端 → fail-closed 失败事件，绝不裸跑", "[toolhost][executor]") {
    Fixture fx({"【千鹤】\n```tool\n{\"name\":\"weather.lookup\",\"args\":{}}\n```"});
    tool::ToolRegistry reg;
    bool ran = false;
    REQUIRE(reg.add(tool::ToolDecl{"weather.lookup", 1, true},
                    [&](const tool::ToolCall&, const tool::ExecContext&) {
                        ran = true;
                        return tool::ExecOutcome{true, "不该执行", {}};
                    }));
    sandbox::Gate gate;
    tool::ToolExecutor exec(reg, gate);

    auto deps = fx.deps();
    deps.tool_executor = &exec;   // tool_backend 空 → fail-closed
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());
    auto drv = std::make_unique<session::DeliberationDriver>(
        pid_of(kAlice), fx.gw, std::vector<std::string>{}, mention_only());
    drv->attach_tool_host(&fx.host);
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    run_round(*rt);

    CHECK_FALSE(ran);
    const auto all = dump(*fx.store);
    CHECK(count_type(all, "tool.result") == 1);
    CHECK(payload_of(all, "tool.result").find("sandbox:unavailable") != std::string::npos);
}

TEST_CASE("生产形态：内置工具 + 无沙箱后端 → 仍可执行并回填结果", "[toolhost][executor][builtin]") {
    // 这条钉的是"生产默认工具面"：内置工具是代码注册的 InProcess 纯函数，
    // 没有沙箱后端（当前生产事实）也必须能跑；否则工具面"接好了"却全是死的。
    Fixture fx({"【千鹤】\n```tool\n{\"name\":\"text.echo\",\"args\":{\"text\":\"青石\"}}\n```"});
    tool::ToolRegistry reg;
    for (auto& d : tool::register_builtin_tools(reg)) fx.host.declare(std::move(d));
    sandbox::Gate gate;
    tool::ToolExecutor exec(reg, gate);

    auto deps = fx.deps();
    deps.tool_executor = &exec;
    deps.tool_backend = nullptr;   // 生产现状：沙箱后端尚未接入
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());
    auto drv = std::make_unique<session::DeliberationDriver>(
        pid_of(kAlice), fx.gw, std::vector<std::string>{}, mention_only());
    drv->attach_tool_host(&fx.host);
    rt->attach_autonomy(pid_of(kAlice), std::move(drv));

    run_round(*rt);

    const auto all = dump(*fx.store);
    CHECK(count_type(all, "tool_call.invoked") == 1);
    CHECK(count_type(all, "tool.result") == 1);
    const auto payload = payload_of(all, "tool.result");
    CHECK(payload.find("text.echo") != std::string::npos);
    CHECK(payload.find("青石") != std::string::npos);   // 回显内容真的回来了
}
