// L1 迁移前置：可交接状态显式化（docs/03 §4）——零丢失、零重复的可证伪测试。
//
// 迁移协议本体的"正确性"取决于一件事：**事件流与快照都不含的纯内存态**
// 能不能被完整搬过去，且搬过去之后不会被执行两遍。本文件只验这一件事：
//   · 零丢失：源侧入队未落盘的命令 → export → 同 store 恢复的目标实例 → import
//             → drain 后这些命令确实被执行（消息出现在投影里）。
//   · 零重复：import 之后再用同一个 CommandId 入队，必须被判为 Duplicate
//             （幂等集随状态搬运，保登记序 → FIFO 淘汰语义一致）。
//   · 拒绝半态：目标已有未落盘态时 import 必须失败，且失败后目标不被改动
//             （先全量校验、后一次提交；半搬比不搬更糟）。
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/lane_queue.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/session_runtime.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

session::Command send_cmd(const domain::PrincipalId actor, std::string text) {
    session::Command c;
    c.id = CommandId::from_bytes(UlidFactory{}.next().bytes());
    c.actor = actor;
    c.action = session::CmdAction::SendMessage;
    c.text = std::move(text);
    return c;
}

// 最小世界：1 用户 + 1 角色，单会话。
struct World {
    domain::DomainRegistry reg;
    domain::PrincipalId root;
    domain::PrincipalId persona;
    domain::SessionId sess;
};

World make_world() {
    World w;
    w.root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    w.persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAW");
    w.sess = SessionId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();
    {
        domain::Principal r;
        r.id = r.owner = w.root;
        REQUIRE(w.reg.add_principal(r).has_value());
    }
    {
        domain::Principal p;
        p.id = w.persona;
        p.kind = domain::PrincipalKind::Persona;
        p.owner = w.root;
        REQUIRE(w.reg.add_principal(p).has_value());
        REQUIRE(w.reg.add_persona(w.persona, w.root, domain::CardBody{"甲", "锚", ""}).has_value());
    }
    {
        domain::Session s;
        s.id = w.sess;
        s.owner = w.root;
        s.canon = "月下庭院。";
        s.members.push_back(domain::Member{w.root, domain::SessionRole::Owner, 0});
        s.members.push_back(domain::Member{w.persona, domain::SessionRole::Member, 0});
        REQUIRE(w.reg.create_session(s).has_value());
    }
    return w;
}

}   // namespace

TEST_CASE("迁移：可交接状态零丢失零重复", "[unit][session][migrate]") {
    auto w = make_world();
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-migrate-" + UlidFactory{}.next().str());
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, w.sess.bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;

    session::SessionRuntime::Deps deps{w.reg, *store, wheel, 1000, {}};
    auto src = session::SessionRuntime::create(w.sess, deps, 0);
    REQUIRE(src.has_value());

    // ── 源侧：两条交互 + 一条背景，全部**未 drain**（只存在队列里）──
    std::vector<CommandId> ids;
    for (int i = 0; i < 2; ++i) {
        auto c = send_cmd(w.root, "迁移前" + std::to_string(i));
        ids.push_back(c.id);
        REQUIRE(src->enqueue(std::move(c)) == session::SessionRuntime::Enqueue::Ok);
    }
    {
        auto c = send_cmd(w.root, "背景件");
        ids.push_back(c.id);
        REQUIRE(src->enqueue_background(std::move(c)) ==
                session::SessionRuntime::Enqueue::Ok);
    }

    // ── 导出 ────────────────────────────────────────────────────────
    auto st = src->export_migratable();
    REQUIRE(st.has_value());
    CHECK(st->seen.size() == 3);            // 入队即登记（含未落盘）
    CHECK(st->queued_interactive.size() == 2);
    CHECK(st->queued_background.size() == 1);   // 分道搬运：降级语义不混并
    CHECK(st->perceived_seq == 0);           // created 是 seq 0，尚无新消息

    // ── 目标：同一事件流恢复（此时流里只有 created，不含队列命令）──
    session::SessionRuntime::Deps deps2{w.reg, *store, wheel, 1000, {}};
    auto dst = session::SessionRuntime::recover(w.sess, deps2, 0);
    REQUIRE(dst.has_value());
    // 事件流确实不含那三条命令：目标侧排空一空队列，受理 0 条
    const auto empty_drain = dst->drain(16);
    REQUIRE(empty_drain.has_value());
    CHECK(*empty_drain == 0);

    // ── 导入 ────────────────────────────────────────────────────────
    REQUIRE(dst->import_migratable(std::move(*st)).has_value());

    // 零重复：同一个 CommandId 再入队必须被幂等集挡下（窗口随状态搬运）
    for (const auto& id : ids) {
        auto dup = send_cmd(w.root, "重投");
        dup.id = id;
        CHECK(dst->enqueue(std::move(dup)) == session::SessionRuntime::Enqueue::Duplicate);
    }

    // 零丢失：排空后三条命令都被执行，消息按"先交互后背景"的原序入投影
    const auto drained = dst->drain(16);
    REQUIRE(drained.has_value());
    CHECK(*drained >= 3);
    const auto& msgs = w.reg.session(w.sess)->messages;
    REQUIRE(msgs.size() == 3);
    CHECK(msgs[0].text == "迁移前0");
    CHECK(msgs[1].text == "迁移前1");
    CHECK(msgs[2].text == "背景件");

    // 幂等集在目标侧仍然有界且保序：再入队一条新命令应成功
    CHECK(dst->enqueue(send_cmd(w.root, "迁移后")) ==
          session::SessionRuntime::Enqueue::Ok);
}

TEST_CASE("迁移：目标非干净态拒绝导入（不半搬）", "[unit][session][migrate]") {
    auto w = make_world();
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-migrate-dirty-" + UlidFactory{}.next().str());
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, w.sess.bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;

    session::SessionRuntime::Deps deps{w.reg, *store, wheel, 1000, {}};
    auto src = session::SessionRuntime::create(w.sess, deps, 0);
    REQUIRE(src.has_value());
    auto st = src->export_migratable();
    REQUIRE(st.has_value());

    // 目标：已有自己的未落盘命令（队列非空）
    session::SessionRuntime::Deps deps2{w.reg, *store, wheel, 1000, {}};
    auto dst = session::SessionRuntime::recover(w.sess, deps2, 0);
    REQUIRE(dst.has_value());
    REQUIRE(dst->enqueue(send_cmd(w.root, "目标自己的命令")) ==
            session::SessionRuntime::Enqueue::Ok);

    const auto r = dst->import_migratable(std::move(*st));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code == "session:migrate-target-dirty");
    // 失败后目标不被改动：那条自己的命令还在，能被排空执行
    const auto drained = dst->drain(16);
    REQUIRE(drained.has_value());
    CHECK(*drained >= 1);
}

TEST_CASE("迁移：非法状态在提交前被拒", "[unit][session][migrate]") {
    auto w = make_world();
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-migrate-bad-" + UlidFactory{}.next().str());
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, w.sess.bytes()}, 0);
    REQUIRE(store.has_value());
    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{w.reg, *store, wheel, 1000, {}};
    auto rt = session::SessionRuntime::create(w.sess, deps, 0);
    REQUIRE(rt.has_value());

    SECTION("幂等集含重复 id") {
        session::MigratableState bad;
        const auto id = CommandId::from_bytes(UlidFactory{}.next().bytes());
        bad.seen = {id, id};
        const auto r = rt->import_migratable(std::move(bad));
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == "session:migrate-bad-id");
    }
    SECTION("幂等集含 nil id") {
        session::MigratableState bad;
        bad.seen = {CommandId{}};
        const auto r = rt->import_migratable(std::move(bad));
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == "session:migrate-bad-id");
    }
    SECTION("队列超容量") {
        session::MigratableState bad;
        const auto cap = exec::LaneQueue<session::Command>{}.interactive_capacity();
        bad.queued_interactive.resize(cap + 1);
        const auto r = rt->import_migratable(std::move(bad));
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().code == "session:migrate-overflow");
    }
}

TEST_CASE("LaneQueue 迁移导入：非空目标与超容量都拒绝", "[unit][exec][migrate]") {
    exec::LaneQueue<int> q{2, 2};
    auto lanes = q.export_lanes();
    CHECK(lanes.first.empty());
    CHECK(lanes.second.empty());

    REQUIRE(q.import_lanes({1, 2}, {3}));
    CHECK(q.interactive_size() == 2);
    CHECK(q.background_size() == 1);
    // 非空目标：拒绝（合并会破坏顺序自证）
    CHECK_FALSE(q.import_lanes({4}, {}));
    // 超容量：拒绝而不是静默截断
    exec::LaneQueue<int> q2{2, 2};
    CHECK_FALSE(q2.import_lanes({1, 2, 3}, {}));
    CHECK(q2.empty());

    // 导出保序、非破坏
    const auto back = q.export_lanes();
    CHECK(back.first == std::vector<int>{1, 2});
    CHECK(back.second == std::vector<int>{3});
    CHECK(q.interactive_size() == 2);
}
