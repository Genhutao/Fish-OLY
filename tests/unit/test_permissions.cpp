// 权限模型：所有权链超集 / 会话层级 / 可见性门控 / Owner 保护
#include <oly/domain/domain.hpp>
#include <oly/domain/permissions.hpp>

#include <catch2/catch_test_macros.hpp>

#include <oly/core/ulid.hpp>

#include <array>
#include <memory>

using namespace oly;
using namespace oly::domain;

namespace {

struct World {
    DomainRegistry reg;
    PrincipalId root;      // 链根用户
    PrincipalId persona;   // root 创建的角色 A
    PrincipalId stranger;  // 无关用户
    SessionId sid;

    World() {
        const auto rid = UlidId<TagPrincipal>::from_string("01ARZ3NDEKTSV4RRFFQ69G5FAV").value();
        const auto aid = UlidId<TagPrincipal>::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value();
        const auto sid3 = UlidId<TagPrincipal>::from_string("01ARZ3NDEKTSV4RRFFQ69G5FCX").value();
        root = rid;
        persona = aid;
        stranger = sid3;

        Principal r;
        r.id = rid;
        r.owner = rid;
        REQUIRE(reg.add_principal(r).has_value());

        Principal a;
        a.id = aid;
        a.kind = PrincipalKind::Persona;
        a.owner = root;
        REQUIRE(reg.add_principal(a).has_value());

        Principal s;
        s.id = sid3;
        REQUIRE(reg.add_principal(s).has_value());

        Session sess;
        sess.id = UlidId<TagSession>::from_string("01ARZ3NDEKTSV4RRFFQ69G5FDY").value();
        sess.owner = root;
        sess.canon = "测试世界观";
        sess.members.push_back(Member{root, SessionRole::Owner, 0});
        sess.members.push_back(Member{persona, SessionRole::Member, 0});
        sid = sess.id;
        REQUIRE(reg.create_session(sess).has_value());
    }
};

}   // namespace

TEST_CASE("会话成员可发言，非成员被拒", "[domain][perm]") {
    World w;
    const auto member = check(w.reg, Action::SendMessage, w.sid, w.persona);
    REQUIRE(member.allow);
    const auto stranger = check(w.reg, Action::SendMessage, w.sid, w.stranger);
    REQUIRE_FALSE(stranger.allow);
    REQUIRE(stranger.reason == "not a member");
}

TEST_CASE("所有权链超集：链根绕过会话层级", "[domain][perm]") {
    World w;
    // root 甚至不是 Admin（是 Owner），这里验证链根对任意动作放行
    REQUIRE(check(w.reg, Action::TransferSession, w.sid, w.root, w.stranger).allow);
    // 非 Owner 成员尝试转让 → 拒绝
    REQUIRE_FALSE(check(w.reg, Action::TransferSession, w.sid, w.persona, w.stranger).allow);
}

TEST_CASE("AddMember 需要 Admin+ 且目标可见", "[domain][perm]") {
    World w;
    // Member 角色邀请 → 层级拒绝
    REQUIRE_FALSE(check(w.reg, Action::AddMember, w.sid, w.persona, w.stranger).allow);
    // root（链上）邀请 stranger（Public 假设：默认 Private → 拒）
    w.reg.principal(w.stranger)->visibility = Visibility::Private;
    REQUIRE(check(w.reg, Action::AddMember, w.sid, w.root, w.stranger).allow == false);
    // 公开后放行
    w.reg.principal(w.stranger)->visibility = Visibility::Public;
    REQUIRE(check(w.reg, Action::AddMember, w.sid, w.root, w.stranger).allow);
}

TEST_CASE("角色由角色创建：链根拥有终控（Q4 裁决）", "[domain][perm]") {
    World w;
    // persona 不在所有权链上，无法编辑自己的卡片（除非显式授权，M1）
    REQUIRE_FALSE(check(w.reg, Action::EditCard, w.sid, w.persona, w.persona).allow);
    // 链根（root）拥有其下角色卡片的全部权限
    REQUIRE(check(w.reg, Action::EditCard, w.sid, w.root, w.persona).allow);
}

TEST_CASE("RemoveMember 不能移除 Owner；SetRole 不能降级 Owner", "[domain][perm]") {
    World w;
    REQUIRE_FALSE(check(w.reg, Action::RemoveMember, w.sid, w.root, w.root).allow);
    REQUIRE_FALSE(check(w.reg, Action::SetRole, w.sid, w.root, w.root, SessionRole::Member).allow);
    REQUIRE(check(w.reg, Action::RemoveMember, w.sid, w.root, w.persona).allow);
}

TEST_CASE("身份快照源与注册表源裁决等价（01 §1 只读内容路径）", "[domain][perm][snapshot]") {
    World w;
    const auto snap = std::make_shared<const IdentitySnapshot>(w.reg.identity_snapshot(1));
    const Session* sess = w.reg.session(w.sid);
    REQUIRE(snap->version == 1);
    REQUIRE(snap->principals.size() == 3);

    // 同一动作矩阵，两数据源逐项一致
    struct Probe {
        Action a;
        PrincipalId actor, target;
    };
    const std::array<Probe, 6> probes{{
        {Action::SendMessage, w.persona, {}},
        {Action::SendMessage, w.stranger, {}},
        {Action::TransferSession, w.root, w.stranger},
        {Action::TransferSession, w.persona, w.stranger},
        {Action::EditCard, w.root, w.persona},
        {Action::EditCard, w.persona, w.persona},
    }};
    for (const auto& p : probes) {
        CAPTURE(static_cast<int>(p.a));
        const auto via_reg = check(w.reg, p.a, w.sid, p.actor, p.target);
        const auto via_snap = check(*snap, *sess, p.a, p.actor, p.target);
        REQUIRE(via_reg.allow == via_snap.allow);
        REQUIRE(via_reg.reason == via_snap.reason);
    }

    // 链/可见性函数同样双源一致
    REQUIRE(in_ownership_chain(w.reg, w.root, w.persona) ==
            in_ownership_chain(*snap, w.root, w.persona));
    REQUIRE(can_interact(w.reg, w.stranger, w.persona) ==
            can_interact(*snap, w.stranger, w.persona));
}

// P1-2：发布不再逐版深拷贝成员表。未变会话共享同一不可变块；真正变更时
// 只复制该会话的成员向量，且旧快照仍看到旧成员——权限裁决新旧快照各按自身
// 版本语义，和改动前逐字一致。
TEST_CASE("P1-2：成员块跨发布共享，COW 分离后权限裁决不变", "[domain][perm][snapshot][p1-2]") {
    World w;
    const auto s1 = w.reg.identity_snapshot(1);
    const auto s2 = w.reg.identity_snapshot(2);

    const auto& b1 = static_cast<const std::vector<Member>&>(s1.session(w.sid)->members);
    const auto& b2 = static_cast<const std::vector<Member>&>(s2.session(w.sid)->members);
    REQUIRE(&b1 == &b2);   // 无成员变更：两版共享同一不可变块
    REQUIRE(b1.size() == 2);

    const auto d1_member = check(s1, *s1.session(w.sid), Action::SendMessage, w.persona);
    const auto d2_member = check(s2, *s2.session(w.sid), Action::SendMessage, w.persona);
    REQUIRE(d1_member.allow);
    REQUIRE(d2_member.allow == d1_member.allow);
    REQUIRE(d2_member.reason == d1_member.reason);

    REQUIRE(w.reg.shard_add_member(w.sid, w.stranger, SessionRole::Member).has_value());
    const auto s3 = w.reg.identity_snapshot(3);
    const auto& b3 = static_cast<const std::vector<Member>&>(s3.session(w.sid)->members);
    REQUIRE(&b3 != &b2);   // 仅该会话分离；旧块不被原地改写
    REQUIRE(b2.size() == 2);
    REQUIRE(b3.size() == 3);
    REQUIRE(s3.session(w.sid)->member(w.stranger) != nullptr);
    REQUIRE(s2.session(w.sid)->member(w.stranger) == nullptr);

    const auto old_decision = check(s2, *s2.session(w.sid), Action::SendMessage, w.stranger);
    const auto new_decision = check(s3, *s3.session(w.sid), Action::SendMessage, w.stranger);
    REQUIRE_FALSE(old_decision.allow);
    REQUIRE(old_decision.reason == "not a member");
    REQUIRE(new_decision.allow);

    // test_identity_live 使用的非 const 快照追加路径仍按 vector 语义 COW。
    auto mutable_snap = w.reg.identity_snapshot(4);
    auto& acc = mutable_snap.sessions[id_key(w.sid)];
    const auto& b4 = static_cast<const std::vector<Member>&>(acc.members);
    acc.members.push_back(Member{w.root, SessionRole::Owner, 7});
    const auto& b4_after = static_cast<const std::vector<Member>&>(acc.members);
    REQUIRE(&b4_after != &b4);
    REQUIRE(b4.size() == 3);
    REQUIRE(b4_after.size() == 4);
}

// ── F2（M2-3）：引导装配后身份主表只读 ─────────────────────────────────
// 运行时身份/成员/卡片变更必须经身份分片受理并以原子快照落权限（F3）；
// 主表静默直写路径关闭。会话投影（messages/head_seq/read_seq）不属主表，不受限。
TEST_CASE("F2：冻结后身份主表拒绝写入，会话投影仍可推进", "[domain][perm][f2]") {
    World w;
    REQUIRE_FALSE(w.reg.identity_frozen());

    w.reg.freeze_identity();
    REQUIRE(w.reg.identity_frozen());

    // 六类主表变更全部显式拒绝（不再静默写入）
    Principal extra;
    extra.id = UlidId<TagPrincipal>::from_string("01ARZ3NDEKTSV4RRFFQ69G5ZZZ").value();
    extra.owner = w.root;
    const auto added = w.reg.add_principal(extra);
    REQUIRE_FALSE(added.has_value());
    REQUIRE(added.error().code == "domain:frozen");

    REQUIRE_FALSE(w.reg.add_persona(w.stranger, w.root, CardBody{"x", "y", ""}).has_value());
    REQUIRE_FALSE(w.reg.publish_card(w.persona, CardBody{"x2", "y2", ""}).has_value());

    Session sess;
    sess.id = UlidId<TagSession>::from_string("01ARZ3NDEKTSV4RRFFQ69G5ZW0").value();
    sess.owner = w.root;
    sess.members.push_back(Member{w.root, SessionRole::Owner, 0});
    sess.members.push_back(Member{w.stranger, SessionRole::Member, 0});
    const auto created = w.reg.create_session(sess);
    REQUIRE_FALSE(created.has_value());
    REQUIRE(created.error().code == "domain:frozen");

    REQUIRE_FALSE(w.reg.add_member(w.sid, w.stranger, SessionRole::Member).has_value());
    REQUIRE_FALSE(w.reg.set_role(w.sid, w.persona, SessionRole::Admin).has_value());

    // 主表读数不变（冻结拒绝是原子的：不产生半截状态）
    REQUIRE(w.reg.principal_count() == 3);
    REQUIRE(w.reg.session(w.sid)->member(w.stranger) == nullptr);
    REQUIRE(w.reg.session(w.sid)->member(w.persona)->role == SessionRole::Member);

    // 会话投影仍可写（会话单写者域；不属身份主表）
    auto* s = w.reg.session(w.sid);
    s->head_seq += 1;
    s->messages.push_back(Msg{s->head_seq - 1, w.persona, "冻结后仍可发言"});
    REQUIRE(s->messages.size() == 1);
}
