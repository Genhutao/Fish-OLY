// P24 Gate A / Gate B 双层门禁（docs/04-engineering.md M2-4）。
//   Gate A（本文件）= 确定性重放闸：同一输入两次独立运行（不同目录、不同 Store 实例），
//     事件流必须逐字节一致（seq / type / command / payload / 链哈希），且折叠出的
//     投影（消息序列 + 拍计数）逐项相同。任何浮点累加序、容器遍历序、时间戳泄漏
//     都会在这里红——这正是 P06 定点化与 P08 prepared 落盘的风险面。
//   Gate B（tests/golden/test_snapshot_replay.cpp）= 旧格式经相邻 upcaster 读入等价，
//     M2-1 起已作为"形态首验"执行；本文件不重复，只做分层登记。
//   artifact_set_hash：P22 落地后种子扩全（规划 §3 注 ④）——两次独立运行
//     各构造同一份制品集（内容寻址同哈希），decision.recorded 携带真实哈希，
//     逐字节一致验收覆盖到"决策用的哪套代码"维度。
#include <oly/artifact/artifact.hpp>
#include <oly/codec/codec.hpp>
#include <oly/core/id.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/deliberation.hpp>
#include <oly/session/replay.hpp>
#include <oly/session/session_runtime.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

using namespace oly;

namespace {

// P22 已落地：种子扩全（规划 §3 注 ④）——Gate A 的两次独立运行各自构造
// **同一份**制品集（内容寻址 → 同哈希），decision.recorded 尾部携带真实
// artifact_set_hash。逐字节一致验收现在覆盖到"决策用的哪套代码"这一维度。
ContentId fixed_cid(unsigned char seed) {
    std::array<std::byte, 32> b{};
    for (std::size_t i = 0; i < b.size(); ++i) {
        b[i] = static_cast<std::byte>(seed + static_cast<unsigned char>(i));
    }
    return ContentId::from_bytes(b);
}

artifact::ArtifactSet prod_set() {
    artifact::Artifact tool;
    tool.id = fixed_cid(0xA0);
    tool.kind = artifact::ArtifactKind::Tool;
    tool.version = artifact::Version{1, 0, 0};
    tool.signature = "sig:gate-a-tool";
    artifact::ArtifactSet s;
    s.generation = 1;
    s.items.push_back(std::move(tool));
    (void)artifact::compute_set_hash(s);
    return s;
}

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}
SessionId sid_of(std::string_view s) {
    return SessionId::from_string(s).value();
}

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kAlice = "01ARZ3NDEKTSV4RRFFQ69G5FBW";
constexpr const char* kSess = "01ARZ3NDEKTSV4RRFFQ69G5FDY";

// 确定性命令 ID（Gate A 的关键）：ULID 工厂带时钟，两次运行必然不同——
// 门禁必须用"输入决定"的 ID，否则比较的是时钟而不是行为。
CommandId fixed_cmd(const uint8_t n) {
    Ulid::Bytes b{};
    b[15] = static_cast<std::byte>(n);
    return CommandId::from_bytes(b);
}

struct RunResult {
    std::vector<events::EventEnvelope> events;
    std::vector<domain::Msg> messages;
    uint64_t ticks = 0;
};

RunResult run_once(domain::DomainRegistry& reg, const std::filesystem::path& dir) {
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid_of(kSess).bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, 1000, {}};
    // P22 后种子扩全：真实制品集哈希源（两次独立运行同集合同哈希）
    artifact::ArtifactHost host(prod_set(), /*enabled=*/true);
    deps.artifact_set_hash = [&host] { return host.current_hash(); };
    auto rt = session::SessionRuntime::create(sid_of(kSess), deps, 0);
    REQUIRE(rt.has_value());

    gateway::FakeProvider prov({"【千鹤】锚点未忘。"});
    gateway::Gateway gw(prov);
    session::DeliberationConfig cfg;
    session::AttentionWeights w{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    w.mention = 2.0f;
    cfg.weights = w;
    cfg.score.tau_base = 0.5f;
    cfg.score.hard_cooldown = 0;
    cfg.effective = &rt->effective();
    rt->attach_autonomy(pid_of(kAlice),
                        std::make_unique<session::DeliberationDriver>(
                            pid_of(kAlice), gw, std::vector<std::string>{}, cfg));

    // 三轮点名：用户消息 → 拍（决策）→ 排空（角色应声）
    uint8_t n = 1;
    for (int i = 0; i < 3; ++i) {
        session::Command c;
        c.id = fixed_cmd(n++);
        c.actor = pid_of(kRoot);
        c.action = session::CmdAction::SendMessage;
        c.text = "苍月千鹤，第" + std::to_string(i + 1) + "次点名。";
        REQUIRE(rt->enqueue(c) == session::SessionRuntime::Enqueue::Ok);
        (void)rt->drain(64);
        (void)rt->on_tick(static_cast<uint64_t>(1000 * (i + 1)));
        (void)rt->drain(64);
    }

    const auto all = store->read_range(0, 100000);
    REQUIRE(all.has_value());
    const auto rec = session::recover(*store, std::nullopt);
    REQUIRE(rec.has_value());

    RunResult out;
    out.events = all.value();
    out.messages = rec->messages;
    out.ticks = rec->ticks;
    return out;
}

}   // namespace

TEST_CASE("P24 Gate A：同一输入两次独立运行事件流逐字节一致", "[golden][gate][p24]") {
    const auto base = std::filesystem::temp_directory_path() /
                      ("oly-gate-a-" + UlidFactory{}.next().str());

    domain::DomainRegistry reg_a;
    domain::DomainRegistry reg_b;
    for (auto* r : {&reg_a, &reg_b}) {
        domain::Principal owner;
        owner.id = owner.owner = pid_of(kRoot);
        REQUIRE(r->add_principal(owner).has_value());
        domain::Principal p;
        p.id = pid_of(kAlice);
        p.kind = domain::PrincipalKind::Persona;
        p.owner = pid_of(kRoot);
        REQUIRE(r->add_principal(p).has_value());
        REQUIRE(r->add_persona(p.id, pid_of(kRoot), domain::CardBody{"苍月千鹤", "锚", ""})
                    .has_value());
        domain::Session s;
        s.id = sid_of(kSess);
        s.owner = pid_of(kRoot);
        s.canon = "月下庭院。";
        s.members.push_back(domain::Member{s.owner, domain::SessionRole::Owner, 0});
        s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
        REQUIRE(r->create_session(s).has_value());
    }

    const auto a = run_once(reg_a, base / "a" / "seg");
    const auto b = run_once(reg_b, base / "b" / "seg");

    REQUIRE(a.events.size() == b.events.size());
    REQUIRE(a.events.size() > 5);   // 真有决策与消息，不是空跑
    for (std::size_t i = 0; i < a.events.size(); ++i) {
        INFO("event #" << i);
        REQUIRE(a.events[i].seq == b.events[i].seq);
        REQUIRE(a.events[i].type == b.events[i].type);
        REQUIRE(a.events[i].tick == b.events[i].tick);
        REQUIRE(a.events[i].command.bytes() == b.events[i].command.bytes());
        REQUIRE(a.events[i].payload_bin == b.events[i].payload_bin);   // 载荷逐字节
        REQUIRE(a.events[i].hash.bytes == b.events[i].hash.bytes);     // 链哈希逐字节
    }

    // 折叠面同样一致（投影 / 拍计数）：重放不是"日志相同但解读不同"
    REQUIRE(a.messages.size() == b.messages.size());
    for (std::size_t i = 0; i < a.messages.size(); ++i) {
        REQUIRE(a.messages[i].seq == b.messages[i].seq);
        REQUIRE(a.messages[i].text == b.messages[i].text);
        REQUIRE(a.messages[i].actor == b.messages[i].actor);
    }
    REQUIRE(a.ticks == b.ticks);

    // 事件里确实有 P08 的 prepared（门禁覆盖到本轮新增的观测面）
    bool has_prepared = false;
    for (const auto& e : a.events) has_prepared = has_prepared || e.type == "decision.prepared";
    REQUIRE(has_prepared);

    std::error_code ec;
    std::filesystem::remove_all(base, ec);
}
