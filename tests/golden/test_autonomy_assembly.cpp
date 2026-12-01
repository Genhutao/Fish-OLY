// 自治装配（06 §1 生产入口）：Host::attach_autonomy 把决策驱动挂到会话角色上。
//
// 这条用例盯的不是决策算法（已在 test_deliberation_e2e 覆盖），而是**装配面**：
// 此前 attach_autonomy 全库只有测试直连 SessionRuntime 调用，Host/Server 侧没有入口，
// 于是生产进程里会话只落用户消息、角色从不发言——整条决策链在部署形态下不存在。
//
// 断言用「成员校验 + 真实发言落投影」两件事钉住：
//   ① 非会话成员被拒（挂上去会产生无权限发言事实）；
//   ② 挂上后一拍即经网关产出角色消息，文本来自供应商（证明不是本地捏造）。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/session/deliberation.hpp>
#include <oly/session/shard.hpp>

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
SessionId sid_of(std::string_view s) {
    return SessionId::from_string(s).value();
}

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kAlice = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
constexpr const char* kBob = "01ARZ3NDEKTSV4RRFFQ69G5FCX";   // 非会话成员
constexpr const char* kSess = "01ARZ3NDEKTSV4RRFFQ69G5FDY";

struct SilentDriver final : session::AutonomyDriver {
    session::TickOutcome on_tick(const session::TickContext&) override { return {}; }
};

void build_world(domain::DomainRegistry& reg) {
    domain::Principal r;
    r.id = r.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(r).has_value());
    for (const auto [id, name] : {std::pair{pid_of(kAlice), "苍月千鹤"},
                                  std::pair{pid_of(kBob), "白昼·艾尔"}}) {
        domain::Principal p;
        p.id = id;
        p.kind = domain::PrincipalKind::Persona;
        p.owner = pid_of(kRoot);
        REQUIRE(reg.add_principal(p).has_value());
        // 卡片名是 mention 特征的唯一来源：缺了它"被点名"永不命中（沉默到底）
        REQUIRE(reg.add_persona(id, pid_of(kRoot), domain::CardBody{name, "锚", ""}).has_value());
    }
    domain::Session s;
    s.id = sid_of(kSess);
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院。";
    s.members.push_back(domain::Member{pid_of(kRoot), domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

// 点名驱动：只留 mention 权重 → 拍内沉默，被点名则必发言（事件流可控）
session::DeliberationConfig mention_only() {
    session::DeliberationConfig cfg;
    session::AttentionWeights w{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    w.mention = 2.0f;
    cfg.weights = w;
    cfg.score.tau_base = 0.5f;
    cfg.score.hard_cooldown = 0;
    return cfg;
}

}   // namespace

TEST_CASE("自治装配：Host 入口挂驱动 → 一拍即自主发言", "[golden][autonomy]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-autonomy-" + UlidFactory{}.next().str());

    domain::DomainRegistry reg;
    build_world(reg);

    auto pool = exec::LoopPool::create(1);
    REQUIRE(pool.has_value());
    auto snap = std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1));
    session::IdentitySource id_src = [s = snap] { return s; };
    session::Host::Deps hd{*pool, reg, std::move(id_src), 50, dir / "seg", dir / "snap"};
    auto host = session::Host::create(hd);
    REQUIRE(host.has_value());

    const auto sid = sid_of(kSess);
    // 时钟域：拍泵的 now_ms 是「相对泵启动的毫秒」（beat_pump.hpp 用 now - t0），
    // 不是 epoch。给 create 传 epoch 会把首拍登记到轮式窗口外的遥远未来——
    // 表现是轮里有键（wheel=1）但一拍都不到期（due_seen=0）。传 0 即与泵同域。
    REQUIRE(host->create_session(sid, 0).has_value());

    // ① 非成员被拒：给"不在会话里的人"挂驱动会产出无权限发言
    REQUIRE_FALSE(host->attach_autonomy(sid, pid_of(kBob),
                                        std::make_unique<SilentDriver>()));
    // 未创建的会话同样拒绝（不静默成功）
    REQUIRE_FALSE(host->attach_autonomy(SessionId::from_bytes(UlidFactory{}.next().bytes()),
                                        pid_of(kAlice), std::make_unique<SilentDriver>()));

    // ② 成员挂上真驱动：文本必须来自供应商（证明走了网关，而非本地兜底）
    gateway::FakeProvider prov({"【千鹤】花开一瞬。"});
    gateway::Gateway gw(prov);
    auto drv = std::make_unique<session::DeliberationDriver>(
        pid_of(kAlice), gw, std::vector<std::string>{"（沉默）"}, mention_only());
    auto* const drv_raw = drv.get();   // 装配后仍可读 trace（诊断用；运行时持有所有权）
    REQUIRE(host->attach_autonomy(sid, pid_of(kAlice), std::move(drv)));

    auto* rt = host->session(sid);
    REQUIRE(rt != nullptr);

    session::Command user_cmd;
    user_cmd.id = CommandId::from_string("01ARZ3NDEKTSV4RRFFQ69G5G2Z").value();
    user_cmd.actor = pid_of(kRoot);
    user_cmd.action = session::CmdAction::SendMessage;
    user_cmd.text = "苍月千鹤。";
    REQUIRE(rt->enqueue(user_cmd) == session::SessionRuntime::Enqueue::Ok);

    // 真拍泵驱动（分片托管形态：拍由 Shard::on_beat 摘槽，runtime 自管路径不适用）。
    // 50ms 周期 × 8 拍窗口——只等多不少；停机后再读投影，杜绝与 loop 线程竞争。
    host->start();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    host->stop();

    const auto* sess = reg.session(sid);
    REQUIRE(sess != nullptr);
    REQUIRE(sess->messages.size() >= 2);   // 用户一条 + 角色一条
    REQUIRE(sess->messages.front().actor == pid_of(kRoot));
    const auto& spoken = sess->messages.back();
    REQUIRE(spoken.actor == pid_of(kAlice));
    REQUIRE(spoken.text == "【千鹤】花开一瞬。");

    // 感知游标回归闸：被点名必须真的进感知窗口（new_messages）。
    // 曾经的缺陷是游标取 head_seq（下一个 seq）而非已消费位置，导致「赶在拍前
    // 落地的那条消息」seq 恰等于游标 → 永远不算新到 → 角色对刚说的话无反应。
    // 这里同时钉住 mention 与 speak，游标再错位就会红在这两行。
    const auto tr = drv_raw->last_trace();
    REQUIRE(tr.has_value());
    REQUIRE(tr->mention == 1.0f);
    REQUIRE(tr->speak);
}
