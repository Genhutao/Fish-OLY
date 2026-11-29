// P02 可逆注册与能力 seam 的验收测试。
// 提案验收：装载→卸载→再装载 N 次，条目数与钩子调用次数回到基线；
// 失败插件不影响兄弟注册。另覆盖 scope 合并/restrict 语义/三通道分发/
// 跨 loop 撤销投递/幂等撤销。
#include <oly/seam/seam.hpp>

#include <catch2/catch_test_macros.hpp>

#include <thread>
#include <vector>

using namespace oly;
using namespace oly::seam;

namespace {

struct QueuedPoster {
    // 记录投递任务，测试里手动在 owner 线程上排空（模拟 loop 消费队列）
    std::vector<std::unique_ptr<UndoTask>> queue;
    PostFn fn() {
        return [this](std::unique_ptr<UndoTask> t) { queue.push_back(std::move(t)); };
    }
    std::size_t drain() {
        const std::size_t n = queue.size();
        for (std::size_t i = 0; i < n; ++i) {
            auto t = std::move(queue[i]);
            t->run();
        }
        queue.clear();
        return n;
    }
};

ToolEntry tool(std::string name, std::string desc = {}) {
    return ToolEntry{std::move(name), std::move(desc), true, true};
}

// RAII 语义：Registration 析构 = 卸载。测试里"注册后整个用例存活"的条目
// 统一 hold 住；用例结束统一撤销，顺带验证析构路径。
Registration hold(Result<Registration> r) {
    REQUIRE(r.has_value());
    return std::move(*r);
}

}   // namespace

TEST_CASE("P02 装载-卸载-再装载 N 次回到基线", "[p02]") {
    QueuedPoster poster;
    OlyContext ctx(poster.fn());
    Scope& global = ctx.root();
    auto world_res = ctx.make_scope(global, "world:w1");
    REQUIRE(world_res.has_value());
    Scope& world = **world_res;

    // 基线：global 上有一个兄弟插件
    auto sibling = ctx.install(global, OlyContext::PluginSpec{
                                              .tools = {tool("builtin.search")},
                                              .hooks = {},
                                              .llms = {}});
    REQUIRE(sibling.has_value());
    const std::size_t baseline_entries = ctx.live_entries();

    int calls = 0;

    // 装载→分发→卸载 ×5：每轮条目数与钩子调用增量必须一致（回到基线）
    for (int cycle = 0; cycle < 5; ++cycle) {
        const int before_calls = calls;
        auto reg = ctx.install(world, OlyContext::PluginSpec{
                                          .tools = {tool("world.fetch"), tool("world.parse")},
                                          .hooks = {{"pre_step", HookKind::Observe,
                                                     [&calls](std::string_view) {
                                                         ++calls;
                                                         return HookOutcome{};
                                                     }}},
                                          .llms = {}});
        REQUIRE(reg.has_value());
        REQUIRE(ctx.live_entries() == baseline_entries + 3);

        ctx.dispatch_observe(world, "pre_step", "tick");
        REQUIRE(calls == before_calls + 1);

        *reg = Registration{};   // 显式卸载（RAII 令牌清空 = 逆序撤销）
        REQUIRE(ctx.live_entries() == baseline_entries);
        REQUIRE(poster.queue.empty());   // owner 线程内联撤销，不投递
    }

    // 卸载后再分发：钩子不再被调用
    const int calls_before_final = calls;
    ctx.dispatch_observe(world, "pre_step", "tick");
    CHECK(calls == calls_before_final);
}

TEST_CASE("P02 失败插件不影响兄弟注册", "[p02]") {
    OlyContext ctx;
    Scope& global = ctx.root();

    auto sibling = ctx.install(global, OlyContext::PluginSpec{
                                              .tools = {tool("a.one"), tool("a.two")},
                                              .hooks = {},
                                              .llms = {}});
    REQUIRE(sibling.has_value());
    const std::size_t baseline = ctx.live_entries();

    // 插件 B：前两条成功，第三条与兄弟条目撞名 → 整体回滚
    auto bad = ctx.install(global, OlyContext::PluginSpec{
                                       .tools = {tool("b.one"), tool("b.two"), tool("a.one")},
                                       .hooks = {},
                                       .llms = {}});
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().code == "seam:duplicate");
    CHECK(ctx.live_entries() == baseline);            // B 的两条已回滚
    CHECK_FALSE(ctx.find_tool(global, "b.one").has_value());
    CHECK_FALSE(ctx.find_tool(global, "b.two").has_value());
    CHECK(ctx.find_tool(global, "a.one").has_value());   // 兄弟安然无恙
    CHECK(ctx.find_tool(global, "a.two").has_value());

    // 修好再装：成功，且兄弟不受影响
    auto fixed = ctx.install(global, OlyContext::PluginSpec{
                                         .tools = {tool("b.one")},
                                         .hooks = {},
                                         .llms = {}});
    REQUIRE(fixed.has_value());
    CHECK(ctx.live_entries() == baseline + 1);
}

TEST_CASE("P02 scope 合并：近层遮蔽 + restrict 只过滤继承项", "[p02]") {
    OlyContext ctx;
    Scope& global = ctx.root();
    auto world_res = ctx.make_scope(global, "world:w1");
    REQUIRE(world_res.has_value());
    Scope& world = **world_res;
    auto sess_res = ctx.make_scope(world, "session:s1");
    REQUIRE(sess_res.has_value());
    Scope& sess = **sess_res;

    auto search_g = hold(ctx.register_tool(global, tool("search", "global 内置")));
    auto echo_g = hold(ctx.register_tool(global, tool("core.echo")));
    auto fetch_w = hold(ctx.register_tool(world, tool("world.fetch")));

    // 近层遮蔽同名：self 的 search 覆盖 global 的
    auto search_s = hold(ctx.register_tool(sess, tool("search", "session 定制")));
    auto found = ctx.find_tool(sess, "search");
    REQUIRE(found.has_value());
    CHECK(found->description == "session 定制");
    // world 层看到的还是 global 的
    auto at_world = ctx.find_tool(world, "search");
    REQUIRE(at_world.has_value());
    CHECK(at_world->description == "global 内置");

    // restrict 只过滤继承项：world restrict search 掐断"更上层的继承"，
    // 但 session 自己注册的 search 在更近层叠加，不受影响；
    // core.echo / world.fetch 也不受影响
    auto restr_search = hold(ctx.restrict_tool(world, "search"));
    auto after = ctx.find_tool(sess, "search");
    REQUIRE(after.has_value());
    CHECK(after->description == "session 定制");
    CHECK(ctx.find_tool(sess, "core.echo").has_value());
    CHECK(ctx.find_tool(sess, "world.fetch").has_value());

    // world 自己没注册 search，restrict 后 world 层也看不到
    CHECK_FALSE(ctx.find_tool(world, "search").has_value());

    // 本层注册不受本层 restrict 影响：world 注册并 restrict 同名。
    // restrict 只过滤继承项（world 从 global 继承的东西），world 自己注册的
    // guarded 照常对 world 可见，也照常向下继承——本层注册不是继承项。
    auto guarded_w = hold(ctx.register_tool(world, tool("guarded")));
    auto restr_guarded = hold(ctx.restrict_tool(world, "guarded"));
    CHECK(ctx.find_tool(world, "guarded").has_value());          // 本层自己的
    CHECK(ctx.find_tool(sess, "guarded").has_value());           // 本层注册向下继承
    // 若 global 也注册 guarded，world 会在 restrict 处把它掐掉（用 global 层验证）
    auto guarded_g = hold(ctx.register_tool(global, tool("guarded", "global 版")));
    CHECK(ctx.find_tool(world, "guarded").value().description.empty());   // world 版遮蔽（本层注册在 restrict 之后叠加）
    CHECK(ctx.find_tool(sess, "guarded").value().description.empty());    // 更近层依旧胜出

    // 更近层重新注册即可覆盖上层 restrict
    auto guarded_s = hold(ctx.register_tool(sess, tool("guarded")));
    CHECK(ctx.find_tool(sess, "guarded").has_value());
}

TEST_CASE("P02 钩子沿链不遮蔽 + 三通道分发", "[p02]") {
    OlyContext ctx;
    Scope& global = ctx.root();
    auto sess_res = ctx.make_scope(global, "session:s1");
    REQUIRE(sess_res.has_value());
    Scope& sess = **sess_res;

    std::vector<std::string> trace;
    auto obs_g = hold(ctx.register_hook(global, {"pre_step", HookKind::Observe,
                                                 [&](std::string_view ev) {
                                                     trace.push_back(std::string("g:") + std::string(ev));
                                                     return HookOutcome{};
                                                 }}));
    auto obs_s = hold(ctx.register_hook(sess, {"pre_step", HookKind::Observe,
                                               [&](std::string_view ev) {
                                                   trace.push_back(std::string("s:") + std::string(ev));
                                                   return HookOutcome{};
                                               }}));

    // observe：沿链全跑，root→leaf（global 观察者能看到子域事件）
    ctx.dispatch_observe(sess, "pre_step", "tick");
    REQUIRE(trace.size() == 2);
    CHECK(trace[0] == "g:tick");
    CHECK(trace[1] == "s:tick");

    // waterfall：逐钩子改写；stop 短路（短路返回当前值，非错误）
    auto wf_g = hold(ctx.register_hook(global, {"policy", HookKind::Waterfall,
                                                [](std::string_view v) {
                                                    HookOutcome o;
                                                    o.modified = true;
                                                    o.value = std::string(v) + "+g";
                                                    return o;
                                                }}));
    auto wf_s = hold(ctx.register_hook(sess, {"policy", HookKind::Waterfall,
                                              [](std::string_view) {
                                                  HookOutcome o;
                                                  o.stop = true;   // session 层短路
                                                  return o;
                                              }}));
    auto v = ctx.dispatch_waterfall(sess, "policy", std::string("x"));
    REQUIRE(v.has_value());
    CHECK(v.value() == "x+g");   // g 改写后 s 短路，无更深的钩子
    auto v2 = ctx.dispatch_waterfall(global, "policy", std::string("y"));
    REQUIRE(v2.has_value());
    CHECK(v2.value() == "y+g");

    // serial：导演停止点
    std::vector<std::string> serial_trace;
    auto ser_g = hold(ctx.register_hook(global, {"director", HookKind::Serial,
                                                 [&](std::string_view ev) {
                                                     serial_trace.push_back(std::string("g:") + std::string(ev));
                                                     HookOutcome o;
                                                     o.stop = true;   // 导演叫停
                                                     return o;
                                                 }}));
    auto ser_s = hold(ctx.register_hook(sess, {"director", HookKind::Serial,
                                               [&](std::string_view ev) {
                                                   serial_trace.push_back(std::string("s:") + std::string(ev));
                                                   return HookOutcome{};
                                               }}));
    CHECK(ctx.dispatch_serial(sess, "director", "tick"));   // 链被截断
    REQUIRE(serial_trace.size() == 1);
    CHECK(serial_trace[0] == "g:tick");

    CHECK(ctx.dispatch_serial(global, "director", "tick"));  // global 层自身也停
    REQUIRE(serial_trace.size() == 2);
}

TEST_CASE("P02 跨 loop 撤销：move-only 任务投递回 owner loop", "[p02]") {
    QueuedPoster poster;
    OlyContext ctx(poster.fn());
    Scope& global = ctx.root();
    auto keep = hold(ctx.register_tool(global, tool("cross.one")));
    REQUIRE(ctx.live_entries() == 1);

    {
        auto reg = ctx.register_tool(global, tool("cross.two"));
        REQUIRE(reg.has_value());
        // 在另一个线程析构：撤销不得在非 owner 线程执行，只能投递
        std::thread mover([&reg] { Registration moved = std::move(*reg); });
        mover.join();
    }
    REQUIRE(poster.queue.size() == 1);
    CHECK(ctx.live_entries() == 2);   // 未排空前条目还在

    poster.drain();                   // owner loop 消费队列
    CHECK(ctx.live_entries() == 1);
    CHECK_FALSE(ctx.find_tool(global, "cross.two").has_value());
    CHECK(ctx.find_tool(global, "cross.one").has_value());
}

TEST_CASE("P02 幂等撤销 + detach + 外部 scope 拒绝", "[p02]") {
    OlyContext ctx;
    Scope& global = ctx.root();

    auto reg = ctx.register_tool(global, tool("idem.one"));
    REQUIRE(reg.has_value());
    REQUIRE(reg->pending_undos() == 1);

    // detach：条目保留（宿主接管生命周期）
    reg->detach();
    CHECK(reg->pending_undos() == 0);
    CHECK(ctx.find_tool(global, "idem.one").has_value());

    // 空 Registration 析构安全；moved-from 往返后 undo 只挂一处、只执行一次
    Registration empty;
    auto llm_reg = ctx.register_llm(global, {"gpt", "gpt-x"});
    REQUIRE(llm_reg.has_value());
    Registration a = std::move(*llm_reg);
    Registration b = std::move(a);
    a = std::move(b);
    REQUIRE(ctx.live_entries() == 2);
    a = Registration{};   // move-assign 清空 = 逆序撤销
    CHECK(ctx.live_entries() == 1);   // 只撤销一次

    // 跨 context scope 拒绝：别的 context 不能往这里注册（"卸载别人的东西"不合法）
    OlyContext other;
    auto foreign = other.register_tool(global, tool("evil"));
    REQUIRE_FALSE(foreign.has_value());
    CHECK(foreign.error().code == "seam:foreign-scope");
    CHECK(ctx.live_entries() == 1);
}
