// 会话恢复（05 §6）：Host 级"活过重启"——同目录新 Host 恢复后，消息、序号、事实流
// 都必须与停机前连续，且不得重复写 session.created。
//
// 这条用例盯的是**装配面**：`recover_session` 早就存在，但生产从未调用（server_main
// 每次启动都新建 + 新 ULID），等于每次重启都把历史会话变成孤儿。恢复路径一旦漏接
// writer/post_to_loop，写路径还会退到默认车道——那类缺陷只有真跑一遍才看得见。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/loop_pool.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/shard.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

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
    domain::Principal a;
    a.id = pid_of(kAlice);
    a.kind = domain::PrincipalKind::Persona;
    a.owner = pid_of(kRoot);
    REQUIRE(reg.add_principal(a).has_value());
    REQUIRE(reg.add_persona(pid_of(kAlice), pid_of(kRoot),
                            domain::CardBody{"苍月千鹤", "锚", ""})
                .has_value());
    domain::Session s;
    s.id = sid_of(kSess);
    s.owner = pid_of(kRoot);
    s.canon = "月下庭院。";
    s.members.push_back(domain::Member{pid_of(kRoot), domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid_of(kAlice), domain::SessionRole::Member, 0});
    REQUIRE(reg.create_session(s).has_value());
}

session::IdentitySource snapshot_of(domain::DomainRegistry& reg) {
    auto snap = std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1));
    return [s = std::move(snap)] { return s; };
}

session::Command say(std::string text, std::string_view cmd_id) {
    session::Command c;
    c.id = CommandId::from_string(cmd_id).value();
    c.actor = pid_of(kRoot);
    c.action = session::CmdAction::SendMessage;
    c.text = std::move(text);
    return c;
}

}   // namespace

TEST_CASE("会话恢复：同目录重启后消息与事实流连续", "[golden][recover]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-recover-" + UlidFactory{}.next().str());
    const auto seg = dir / "seg";
    const auto snaps = dir / "snap";
    const auto sid = sid_of(kSess);

    domain::DomainRegistry reg;
    build_world(reg);

    // ── 第一段：新建会话 + 一条用户消息 ──────────────────────────────
    std::size_t committed_before = 0;
    {
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        REQUIRE(host->create_session(sid, 0).has_value());
        host->start();
        REQUIRE(host->post(sid, say("第一句。", "01ARZ3NDEKTSV4RRFFQ69G5G2Z")));
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        host->stop();
        REQUIRE(reg.session(sid)->messages.size() == 1);
        committed_before = host->session(sid)->committed_seq();
        REQUIRE(committed_before > 0);
    }

    // ── 第二段：同目录新 Host 恢复 ───────────────────────────────────
    {
        auto pool = exec::LoopPool::create(1);
        REQUIRE(pool.has_value());
        session::Host::Deps hd{*pool, reg, snapshot_of(reg), 50, seg, snaps};
        auto host = session::Host::create(hd);
        REQUIRE(host.has_value());
        auto rr = host->recover_session(sid, 0);
        REQUIRE(rr.has_value());
        REQUIRE(*rr != nullptr);

        // 历史消息回来了，且持久游标对齐（恢复读的就是这段日志）
        REQUIRE(reg.session(sid)->messages.size() == 1);
        REQUIRE(reg.session(sid)->messages.front().text == "第一句。");
        REQUIRE(host->session(sid)->committed_seq() == committed_before);

        // 续写：恢复后的会话必须还能正常受理并落地（写路径没退到默认车道）
        host->start();
        REQUIRE(host->post(sid, say("第二句。", "01ARZ3NDEKTSV4RRFFQ69G5G3A")));
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        host->stop();

        const auto& msgs = reg.session(sid)->messages;
        REQUIRE(msgs.size() == 2);
        REQUIRE(msgs[0].text == "第一句。");
        REQUIRE(msgs[1].text == "第二句。");
        REQUIRE(msgs[1].seq > msgs[0].seq);   // 序号连续，不是重新开流
    }

    // ── 第三段：事实流只能有一个 session.created（重复创建会错位 seq）──
    {
        auto store = logdb::SegmentStore::open(
            seg / sid.str(), events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
        REQUIRE(store.has_value());
        const auto all = store->read_range(0, 10000);
        REQUIRE(all.has_value());
        REQUIRE(all->front().type == "session.created");
        std::size_t created = 0;
        for (const auto& e : *all) {
            if (e.type == "session.created") ++created;
        }
        REQUIRE(created == 1);
    }
}
