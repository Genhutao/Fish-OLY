// Wave 1：召回投计算池（18 §5）。判据（可证伪）：
//   ① 异步路径**真的走了池**——pool->submitted() > 0（否则 offload 是假的）；
//   ② 与内联路径**结果一致**——同一输入下 cited_seqs / speak 相同。
//
// 测试写法纪律（曾经踩坑）：
//   · 不额外起线程、不用 `run_for(5s)` 固定等待——用 work_guard 让 `run()` 在
//     协程完成时自然返回，既快又确定；
//   · 任何"占住 worker 等外部信号"的夹具都会在断言失败时死锁（release 先析构、
//     pool 析构 join 死等），故池满回退只测 `await_compute` 层面（见 compute_pool 用例）。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/compute_pool.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/memory/memory.hpp>
#include <oly/session/deliberation.hpp>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <future>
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

session::DeliberationConfig cfg_with(memory::Store* mem) {
    session::DeliberationConfig cfg;
    session::AttentionWeights w{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    w.mention = 2.0f;
    cfg.weights = w;
    cfg.score.tau_base = 0.5f;
    cfg.score.hard_cooldown = 0;
    cfg.memory = mem;
    cfg.recall_limit = 4;
    cfg.window_size = 8;
    return cfg;
}

void seed_memory(memory::Store& mem) {
    memory::LongTermEntry e;
    e.owner = pid_of(kRoot);
    e.persona = pid_of(kAlice);
    e.session = sid_of(kSess);
    e.kind = memory::EntryKind::Fact;
    e.content = "古井还在庭院的东侧";
    e.importance = 0.9;
    e.source_seqs = {1};
    e.valid = memory::TimeRange{1, ~0ull};
    e.observed_seq = 1;
    REQUIRE(mem.submit_candidates({&e, 1}) == 1);
    mem.publish();
}

// 自由函数协程（按值收参）：捕获型协程 lambda 的临时对象会在 co_spawn 后销毁，
// 协程帧的 this 悬垂（Release O2 踩内存）。见 gateway-async 测试头注释。
using Guard = boost::asio::executor_work_guard<boost::asio::io_context::executor_type>;

boost::asio::awaitable<void> run_async_tick(
    session::DeliberationDriver& drv, session::TickContext ctx,
    std::shared_ptr<std::optional<session::TickOutcome>> out,
    std::shared_ptr<Guard> guard, std::shared_ptr<std::promise<void>> done) {
    *out = co_await drv.async_tick(ctx);
    guard->reset();   // 无更多工作 → run() 返回
    done->set_value();
}

session::TickContext make_ctx(domain::DomainRegistry& reg, std::vector<domain::Msg>& msgs) {
    session::TickContext ctx;
    ctx.tick = 1;
    ctx.now_ms = 1000;
    ctx.registry = &reg;
    ctx.session = reg.session(sid_of(kSess));
    ctx.window = std::span(msgs);
    ctx.new_messages = std::span(msgs);
    ctx.stream_key = 0;   // 权重只留 mention → 抖动项不参与，键值无关
    return ctx;
}

}   // namespace

TEST_CASE("召回 offload：异步路径走计算池且结果与内联一致", "[unit][session][offload]") {
    domain::DomainRegistry reg;
    build_world(reg);
    memory::Store mem;
    seed_memory(mem);

    std::vector<domain::Msg> msgs{domain::Msg{1, pid_of(kRoot), "苍月千鹤，古井还在吗？"}};
    const auto tctx = make_ctx(reg, msgs);

    gateway::FakeProvider prov({"【千鹤】还在。"});
    gateway::Gateway gw(prov);
    auto pool = exec::ComputePool::create({/*threads=*/2, /*capacity=*/16});

    session::DeliberationDriver drv(pid_of(kAlice), gw, std::vector<std::string>{"……"},
                                    cfg_with(&mem));

    // 单线程、单 io_context：会话 loop 与网关 loop 同一条（协程不跨线程）。
    // work_guard 让 run() 在协程完成前不返回；协程结束时 reset → run() 自然退出。
    boost::asio::io_context ctx;
    auto guard = std::make_shared<boost::asio::executor_work_guard<
        boost::asio::io_context::executor_type>>(boost::asio::make_work_guard(ctx));
    drv.bind_gateway_executor(ctx.get_executor());
    drv.attach_compute_pool(pool.get());

    auto done = std::make_shared<std::promise<void>>();
    auto fut = done->get_future();
    auto out = std::make_shared<std::optional<session::TickOutcome>>();
    boost::asio::co_spawn(
        ctx,
        run_async_tick(drv, tctx, out, guard, done),   // 自由函数，按值收参
        boost::asio::detached);

    ctx.run();   // 不设超时：协程完成即返回（若真挂住，是缺陷，测试会超时失败）

    REQUIRE(fut.wait_for(std::chrono::milliseconds{0}) == std::future_status::ready);
    REQUIRE(out->has_value());
    REQUIRE((*out)->speak);
    REQUIRE(pool->submitted() > 0);   // ① 真的走了池
    REQUIRE(drv.last_trace().has_value());
    REQUIRE(drv.last_trace()->cited_seqs == std::vector<uint64_t>{1});   // ② 召回命中

    // ── 内联路径（无池）：同一输入必须得同一条引用 ──
    session::DeliberationDriver inline_drv(pid_of(kAlice), gw,
                                           std::vector<std::string>{"……"}, cfg_with(&mem));
    const auto out2 = inline_drv.on_tick(tctx);
    REQUIRE(out2.speak);
    REQUIRE(inline_drv.last_trace().has_value());
    REQUIRE(inline_drv.last_trace()->cited_seqs == drv.last_trace()->cited_seqs);

    pool->shutdown();
}

namespace {

std::size_t used_of(const session::BoardManifest& m, const session::Slot s) {
    return m.used[static_cast<std::size_t>(s)];
}

}   // namespace

TEST_CASE("R7 配置面预算：Values::budgets 真的决定提示板分配", "[unit][session][trace]") {
    // 可证伪判据：改 budgets 必须改变板的实际分配。
    // 此前 assemble 没把 budgets 传进 assemble_board → 配置面预算对行为零影响，
    // 而 content_id 仍然会变（"同 id 同行为"于是变成假话）。
    domain::DomainRegistry reg;
    build_world(reg);
    memory::Store mem;
    seed_memory(mem);

    std::vector<domain::Msg> msgs{domain::Msg{1, pid_of(kRoot), "苍月千鹤，古井还在吗？"}};
    const auto tctx = make_ctx(reg, msgs);

    gateway::FakeProvider prov({"【千鹤】还在。"});
    gateway::Gateway gw(prov);

    // 基线：默认预算 → Recent / Memory 都有落位
    std::size_t base_recent = 0;
    {
        auto cfg = cfg_with(&mem);
        session::DeliberationDriver drv(pid_of(kAlice), gw, {"……"}, cfg);
        (void)drv.on_tick(tctx);
        const auto& m = drv.last_manifest();
        base_recent = used_of(m, session::Slot::Recent);
        REQUIRE(base_recent > 0);
        REQUIRE(used_of(m, session::Slot::Memory) > 0);
        REQUIRE(used_of(m, session::Slot::Identity) > 0);
    }

    // 把 Recent / Memory 的份额压到 0 → 两槽装不进任何内容（地板槽不受影响）
    {
        auto cfg = cfg_with(&mem);
        cfg.budgets.share[static_cast<std::size_t>(session::Slot::Recent)] = 0.0f;
        cfg.budgets.share[static_cast<std::size_t>(session::Slot::Memory)] = 0.0f;
        session::DeliberationDriver drv(pid_of(kAlice), gw, {"……"}, cfg);
        (void)drv.on_tick(tctx);
        const auto& m = drv.last_manifest();
        CHECK(used_of(m, session::Slot::Recent) == 0);
        CHECK(used_of(m, session::Slot::Memory) == 0);
        CHECK(used_of(m, session::Slot::Recent) < base_recent);   // 真的变小，不是巧合归零
        // 地板槽由 clamp_budgets 保底：配置不得击穿（否则身份/输出会被挤掉）
        CHECK(used_of(m, session::Slot::Identity) > 0);
    }
}
