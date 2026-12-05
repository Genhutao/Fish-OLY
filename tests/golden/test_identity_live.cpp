// F3 黄金（docs/04-engineering.md / M2-3）：identity 快照消费链修复。
// 旧形态：bootstrap 取一次 snapshot() → Shard move → Runtime 再拷，运行期 publish
// 的新快照永远到不了已运行会话（权限检查只用固定副本）。
// 现形态：会话侧持「源」，每次准入按需读最新版本；快照内含 SessionAccess
// （成员/角色），运行期 add_member/set_role 经身份分片发布后对既有会话立即可见。
//
// 可证伪构造：运行期成员变更**只写进快照 v2**，会话自身注册表副本保持旧态
// （正是 registry 冻结后 F2 的正常形态）——旧实现读注册表成员 → 必拒；新实现读快照 → 必过。
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>
#include <oly/events/envelope.hpp>
#include <oly/exec/tick_wheel.hpp>
#include <oly/logdb/store.hpp>
#include <oly/session/session_runtime.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <filesystem>
#include <memory>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}
SessionId sid_of(std::string_view s) { return SessionId::from_string(s).value(); }

}   // namespace

TEST_CASE("F3：运行期加成员后既有会话权限可见", "[golden][identity][f3]") {
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5HAV");
    const auto alice = pid_of("01ARZ3NDEKTSV4RRFFQ69G5HBW");
    const auto newbie = pid_of("01ARZ3NDEKTSV4RRFFQ69G5HCX");   // 运行期新建角色
    const auto sid = sid_of("01ARZ3NDEKTSV4RRFFQ69G5HDY");
    constexpr uint64_t kPeriod = 1000;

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

        // 会话 owner = U；成员仅 U（Owner）+ A（Member）——NB 尚不是成员
        domain::Session sess;
        sess.id = sid;
        sess.owner = root;
        sess.canon = "月下庭院。";
        sess.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
        sess.members.push_back(domain::Member{alice, domain::SessionRole::Member, 0});
        REQUIRE(reg.create_session(sess).has_value());
    }

    // 身份快照源：与 identity::Shard::publish 同契约（atomic 无锁读）
    std::atomic<std::shared_ptr<const domain::IdentitySnapshot>> live{
        std::make_shared<const domain::IdentitySnapshot>(reg.identity_snapshot(1))};
    const session::IdentitySource src = [&live] { return live.load(std::memory_order_acquire); };

    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-f3-identity-" + UlidFactory{}.next().str());
    auto store = logdb::SegmentStore::open(
        dir, events::StreamRef{events::StreamKind::Session, sid.bytes()}, 0);
    REQUIRE(store.has_value());

    exec::TickWheel wheel;
    session::SessionRuntime::Deps deps{reg, *store, wheel, kPeriod};
    deps.identity = src;
    auto rt = session::SessionRuntime::create(sid, std::move(deps), 0);
    REQUIRE(rt.has_value());

    session::Command speak;
    speak.id = CommandId::from_string("01ARZ3NDEKTSV4RRFFQ69G5HE0").value_or(CommandId{});
    speak.actor = newbie;
    speak.action = session::CmdAction::SendMessage;
    speak.text = "（新角色的第一句）";

    // ── ① 快照 v1（NB 未入会话）：拒绝，且写 denial 事实 ─────────────
    REQUIRE(rt->enqueue(speak) == session::SessionRuntime::Enqueue::Ok);
    REQUIRE(rt->drain(64).value() == 0);   // 未产生消息事实
    REQUIRE(reg.session(sid)->messages.size() == 0);

    // ── ② 运行期发布 v2：POST /v1/personas + add_member 经身份分片落地 ──
    // 注意：只改快照，会话自身注册表副本保持旧态（registry 冻结形态）
    auto v2 = std::make_shared<domain::IdentitySnapshot>(reg.identity_snapshot(2));
    domain::Principal nb;
    nb.id = newbie;
    nb.kind = domain::PrincipalKind::Persona;
    nb.owner = root;
    v2->principals.emplace(domain::ulid_key(newbie), nb);
    v2->personas.emplace(domain::ulid_key(newbie),
                         domain::Persona{newbie, root, {}, {domain::CardBody{"新角色", "锚", ""}}});
    REQUIRE(v2->sessions.contains(domain::ulid_key(sid)));
    v2->sessions[domain::ulid_key(sid)].members.push_back(
        domain::Member{newbie, domain::SessionRole::Member, 0});
    live.store(std::move(v2), std::memory_order_release);
    // 会话注册表侧确实仍是旧成员（可证伪前提）
    REQUIRE(reg.session(sid)->member(newbie) == nullptr);

    // ── ③ 同一既有会话、同一命令：快照可见成员 → 受理 ────────────────
    speak.id = CommandId::from_string("01ARZ3NDEKTSV4RRFFQ69G5HF1").value_or(CommandId{});
    REQUIRE(rt->enqueue(speak) == session::SessionRuntime::Enqueue::Ok);
    REQUIRE(rt->drain(64).value() == 1);
    REQUIRE(reg.session(sid)->messages.size() == 1);
    REQUIRE(reg.session(sid)->messages[0].text == "（新角色的第一句）");

    // 清理：段目录随会话生命周期移除
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
