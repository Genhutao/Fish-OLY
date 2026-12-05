// A-EX 项 3：拍在飞时**不重入**——tick 协程不堆叠（docs/04-engineering.md A-EX 项 3）。
//
// 审查原判：「Shard::on_beat 每拍到点就 co_spawn，异步驱动等网关（上界 8s）
// 而周期只有 100ms → 同一会话堆叠多个在飞 tick 协程，状态机被重入」。
//
// **本用例的取证结论修正了这个判断**：不堆叠的根因不在 co_spawn 本身，而在
// 自续登记的位置——`async_on_tick` 是在**尾部**（全部 co_await 结束后）才
// `wheel_->insert(key, now+period)`。在飞期间该 key 不在轮式索引里，`advance`
// 根本不会返回它，故物理上不可能对同一会话 spawn 第二拍。反向验证：把守卫
// 停用（`if (false && ...)`）后 ticks 仍恒等于 due，证明原实现已满足不重入。
//
// 那本用例守什么？守的是**这条不变量本身**——它此前只是自续登记位置带来的
// 副作用，没有任何断言钉住。任何「把自续登记提前到 spawn 之前」的优化（看似
// 无害，甚至更及时）都会立刻引入堆叠，而症状是 step 号乱序 / decision 重复 /
// EMA 多次推进，极难查。加上显式守卫后，该不变量变成代码里写明的契约，
// 且有一条断言随时可以证伪。
//
// 断言分三层：
//   ① 慢驱动 + 短周期下，ticks 受驱动力上界约束（不随墙钟增长）——否定堆叠；
//   ② **due == ticks**：到期次数恒等于拍数。这是"不重入"最直接的度量——
//      若发生堆叠，due 会跟墙钟一起走（≈70），ticks 也跟着走，两者一起发散；
//   ③ 拍仍在推进、消息照常落盘——守卫没有把会话卡死。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/session/autonomy.hpp>
#include <oly/session/shard.hpp>

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

// 慢驱动：每拍真的在飞 300ms（真异步等待，不阻塞 loop 线程——与生产
// DeliberationDriver 等网关的形态一致；同步驱动不会挂起，本缺陷也就无从暴露，
// 这也是它当初没被发现的原因）。
class SlowDriver final : public session::AutonomyDriver {
public:
    explicit SlowDriver(std::chrono::milliseconds d) : delay_(d) {}
    session::TickOutcome on_tick(const session::TickContext&) override {
        std::this_thread::sleep_for(delay_);
        session::TickOutcome oc;
        oc.speak = true;
        oc.text = "慢。";
        return oc;
    }
    boost::asio::awaitable<session::TickOutcome> async_tick(
        const session::TickContext&) override {
        boost::asio::steady_timer t(co_await boost::asio::this_coro::executor, delay_);
        try {
            co_await t.async_wait(boost::asio::use_awaitable);
        } catch (...) {
            // 取消/io 停止：收尾为不说话，让调用方按 cancelled 处理
        }
        session::TickOutcome oc;
        oc.speak = true;
        oc.text = "慢。";
        co_return oc;
    }

private:
    std::chrono::milliseconds delay_;
};

}   // namespace

TEST_CASE("A-EX：慢驱动下拍不堆叠——ticks 受驱动力上界约束", "[golden][session][aex]") {
    const auto root_dir = std::filesystem::temp_directory_path() /
                          ("oly-aex-" + UlidFactory{}.next().str());
    const auto store_root = root_dir / "seg";
    const auto snap_root = root_dir / "snap";
    constexpr uint64_t kPeriodMs = 50;    // 拍周期远小于驱动耗时
    constexpr uint64_t kDriveMs = 300;    // 每拍在飞 300ms
    constexpr uint64_t kWindowMs = 3600;  // 窗口 ≈ 72 个拍周期

    UlidFactory ulids([] {
        static uint64_t ms = 1'600'000'000'000ull;
        return ms++;
    });
    const auto sid = SessionId::from_bytes(ulids.next().bytes());
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto alice = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");

    domain::DomainRegistry reg;
    {
        domain::Principal r;
        r.id = r.owner = root;
        REQUIRE(reg.add_principal(r).has_value());
        domain::Principal a;
        a.id = alice;
        a.kind = domain::PrincipalKind::Persona;
        a.owner = root;
        REQUIRE(reg.add_principal(a).has_value());
        REQUIRE(reg.add_persona(alice, root, domain::CardBody{"苍月千鹤", "锚", ""}).has_value());
        domain::Session s;
        s.id = sid;
        s.owner = root;
        s.canon = "月下庭院。";
        s.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        s.members.push_back(domain::Member{alice, domain::SessionRole::Member, 0});
        REQUIRE(reg.create_session(s).has_value());
    }

    auto pool = exec::LoopPool::create(1);
    REQUIRE(pool.has_value());
    auto snap = std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1));
    session::IdentitySource id_src = [s = std::move(snap)] { return s; };

    session::Host::Deps hd{*pool, reg, std::move(id_src), kPeriodMs, store_root, snap_root};
    auto host = session::Host::create(hd);
    REQUIRE(host.has_value());

    auto rt = host->create_session(sid, 0);
    REQUIRE(rt.has_value());
    rt.value()->attach_autonomy(
        alice, std::make_unique<SlowDriver>(std::chrono::milliseconds{kDriveMs}));
    host->start();
    std::this_thread::sleep_for(std::chrono::milliseconds(kWindowMs));
    host->stop();

    const auto ticks = host->session(sid)->ticks();
    const auto due = host->shard(0).due_seen();

    WARN("probe ticks=" << ticks << " due=" << due);

    // ① 物理上界：窗口 3600ms，每拍在飞 300ms → 最多约 12 拍。
    //    若发生堆叠，ticks 会跟墙钟一起涨到 ~70（≈ 窗口/拍周期），本条即红。
    REQUIRE(ticks <= kWindowMs / kDriveMs + 4);
    // ② 但拍必须真的在推进（守卫不能把会话卡死）
    REQUIRE(ticks >= 3);
    // ③ 拍速率被驱动力约束，而非被拍周期约束——这是"不重入"的直接含义：
    //    一拍必须在飞完毕下一拍才会被登记，故"到期次数"必然等于"拍数"，
    //    而不是"墙钟/周期"。两者相等本身就是不重入的证据（堆叠时会发散）。
    //
    //    容差 1 是停机边界，不是宽放：on_beat 先 advance()（due++）再 co_spawn，
    //    而 ticks_ 递增在协程内的 open_turn 里。stop() 恰好落在"已摘到到期键、
    //    协程还没跑到 open_turn"这一瞬间时，due 会比 ticks 多 1。稳定态下二者恒等；
    //    若发生重入，due 会随墙钟涨到 ~窗口/周期（≈70），差远超 1，本条仍会红。
    REQUIRE((due == ticks || due == ticks + 1));
    // ④ 写路径完好：消息随拍落盘，链推进。
    //    容差 1 是语义性的：ticks_ 在 open_turn（拍首）递增，消息在拍尾
    //    apply_outcome 才产生——停机时恰有一个"已开 turn、未落地"的在飞拍，
    //    故 messages 最多比 ticks 少 1。差更多就是真的丢了（那是写路径缺陷）。
    REQUIRE(reg.session(sid)->messages.size() + 1 >= ticks);
    REQUIRE(host->session(sid)->committed_seq() > 0);

    std::error_code ec;
    std::filesystem::remove_all(root_dir, ec);
}