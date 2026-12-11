// 权限模型：所有权链超集 / 会话层级 / 可见性门控 / Owner 保护
#include <oly/domain/domain.hpp>
#include <oly/domain/permissions.hpp>

#include <catch2/catch_test_macros.hpp>

#include <oly/core/ulid.hpp>

#include <array>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <utility>

using namespace oly;
using namespace oly::domain;

namespace {

// 所有样本仅最后一个字节不同，故 ULID 前 8 字节完全相同。
template <typename Id>
Id same_prefix_id(const unsigned char suffix) {
    Ulid::Bytes bytes{};
    bytes[0] = std::byte{1};
    bytes[7] = std::byte{0x42};
    bytes[15] = static_cast<std::byte>(suffix);
    return Id::from_bytes(bytes);
}

struct World {
    DomainRegistry reg;
    PrincipalId root;      // 链根用户
    PrincipalId persona;   // root 创建的角色 A
    PrincipalId stranger;  // 无关用户
    SessionId sid;

    World() {
        // 固定字节构造独立于字符串编解码，明确覆盖同前缀身份。
        const auto rid = same_prefix_id<PrincipalId>(1);
        const auto aid = same_prefix_id<PrincipalId>(2);
        const auto sid3 = same_prefix_id<PrincipalId>(3);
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

struct ConstantIdentityHash {
    template <typename Id>
    std::size_t operator()(const Id&) const noexcept { return 0; }
};

template <typename Map>
void verify_identity_bucket_collision(const Map& source) {
    using Key = typename Map::key_type;
    // 与权威表相同的键/相等判据，强制所有完整 ID 落入同一桶。
    std::unordered_map<Key, typename Map::mapped_type, ConstantIdentityHash,
                       typename Map::key_equal> collided;
    collided.insert(source.begin(), source.end());
    REQUIRE(collided.size() == source.size());
    for (const auto& [id, value] : source) {
        const auto it = collided.find(id);
        REQUIRE(it != collided.end());
        REQUIRE(it->second.id == value.id);
    }
    REQUIRE(collided.find(same_prefix_id<Key>(99)) == collided.end());
}

}   // namespace

TEST_CASE("身份权威表保留完整强类型 ID，hash 同桶仍区分实体", "[domain][identity][c-id]") {
    using PrincipalMap = std::remove_cvref_t<decltype(
        std::declval<const DomainRegistry&>().all_principals())>;
    using PersonaMap = std::remove_cvref_t<decltype(
        std::declval<const DomainRegistry&>().all_personas())>;
    using SessionMap = std::remove_cvref_t<decltype(
        std::declval<const DomainRegistry&>().all_sessions())>;
    static_assert(std::is_same_v<PrincipalMap::key_type, PrincipalId>);
    static_assert(std::is_same_v<PersonaMap::key_type, PrincipalId>);
    static_assert(std::is_same_v<SessionMap::key_type, SessionId>);
    static_assert(std::is_same_v<decltype(IdentitySnapshot::principals)::key_type, PrincipalId>);
    static_assert(std::is_same_v<decltype(IdentitySnapshot::personas)::key_type, PrincipalId>);
    static_assert(std::is_same_v<decltype(IdentitySnapshot::sessions)::key_type, SessionId>);
    static_assert(std::is_same_v<PresenceMap::Map::value_type::first_type, PrincipalId>);
    static_assert(!std::is_convertible_v<uint64_t, PrincipalId>);

    DomainRegistry reg;
    const auto a = same_prefix_id<PrincipalId>(1);
    const auto b = same_prefix_id<PrincipalId>(2);
    const auto absent = same_prefix_id<PrincipalId>(99);
    const auto sa = same_prefix_id<SessionId>(3);
    const auto sb = same_prefix_id<SessionId>(4);
    REQUIRE(a != b);
    REQUIRE(ulid_key(a) == ulid_key(b));
    REQUIRE(ulid_key(sa) == ulid_key(sb));
    REQUIRE(reg.add_principal(Principal{a, PrincipalKind::User, a}).has_value());
    REQUIRE(reg.add_principal(Principal{b, PrincipalKind::Persona, b}).has_value());
    REQUIRE(reg.add_persona(a, a, CardBody{"A", "anchor A", ""}).has_value());
    REQUIRE(reg.add_persona(b, b, CardBody{"B", "anchor B", ""}).has_value());
    Session first;
    first.id = sa;
    first.owner = a;
    first.members = {{a, SessionRole::Owner, 0}, {b, SessionRole::Member, 0}};
    Session second = first;
    second.id = sb;
    second.owner = b;
    second.members = {{b, SessionRole::Owner, 0}, {a, SessionRole::Admin, 0}};
    REQUIRE(reg.create_session(first).has_value());
    REQUIRE(reg.create_session(second).has_value());
    REQUIRE_FALSE(reg.add_principal(Principal{a}).has_value());
    REQUIRE_FALSE(reg.add_persona(a, a, CardBody{}).has_value());
    REQUIRE_FALSE(reg.create_session(first).has_value());
    REQUIRE(reg.principal_count() == 2);
    REQUIRE(reg.session_count() == 2);
    REQUIRE(reg.principal(a)->owner == a);
    REQUIRE(reg.principal(b)->owner == b);
    REQUIRE(reg.persona(a)->head().name == "A");
    REQUIRE(reg.persona(b)->head().name == "B");
    REQUIRE(reg.publish_card(b, CardBody{"B2", "anchor B2", ""}).has_value());
    REQUIRE(reg.persona(a)->versions.size() == 1);
    REQUIRE(reg.persona(b)->versions.size() == 2);
    REQUIRE(reg.principal(absent) == nullptr);
    REQUIRE(reg.persona(absent) == nullptr);
    REQUIRE(reg.session(same_prefix_id<SessionId>(99)) == nullptr);
    REQUIRE_FALSE(reg.set_role(sa, absent, SessionRole::Admin).has_value());
    REQUIRE_FALSE(reg.add_member(same_prefix_id<SessionId>(99), a, SessionRole::Admin).has_value());

    const auto old = reg.identity_snapshot(1);
    const auto again = reg.identity_snapshot(2);
    REQUIRE(old.principal(a)->owner == a);
    REQUIRE(old.principal(b)->owner == b);
    REQUIRE(old.persona(a)->head().name == "A");
    REQUIRE(old.persona(b)->head().name == "B2");
    REQUIRE(old.principal(absent) == nullptr);
    REQUIRE(old.persona(absent) == nullptr);
    REQUIRE(old.session(same_prefix_id<SessionId>(99)) == nullptr);
    REQUIRE(old.session(sa)->owner == a);
    REQUIRE(old.session(sb)->owner == b);
    REQUIRE(old.session(sa)->members.data() != old.session(sb)->members.data());
    REQUIRE(old.session(sa)->members.data() == again.session(sa)->members.data());
    REQUIRE(old.session(sb)->members.data() == again.session(sb)->members.data());
    REQUIRE(reg.set_role(sa, b, SessionRole::Admin).has_value());
    const auto changed = reg.identity_snapshot(3);
    REQUIRE(old.session(sa)->member(b)->role == SessionRole::Member);
    REQUIRE(changed.session(sa)->member(b)->role == SessionRole::Admin);
    REQUIRE(changed.session(sb)->member(b)->role == SessionRole::Owner);
    REQUIRE(old.session(sb)->members.data() == changed.session(sb)->members.data());

    verify_identity_bucket_collision(reg.all_principals());
    verify_identity_bucket_collision(reg.all_personas());
    verify_identity_bucket_collision(reg.all_sessions());
    verify_identity_bucket_collision(old.principals);
    verify_identity_bucket_collision(old.personas);
    verify_identity_bucket_collision(old.sessions);
}

TEST_CASE("同前缀身份不能继承成员、属主或共享授权", "[domain][identity][perm][snapshot][c-id]") {
    World w;
    REQUIRE(ulid_key(w.root) == ulid_key(w.persona));
    REQUIRE(ulid_key(w.root) == ulid_key(w.stranger));
    const auto snap = w.reg.identity_snapshot(1);
    const auto* session = w.reg.session(w.sid);
    const auto* access = snap.session(w.sid);
    REQUIRE(session != nullptr);
    REQUIRE(access != nullptr);
    REQUIRE(session->member(w.root)->role == SessionRole::Owner);
    REQUIRE(session->member(w.persona)->role == SessionRole::Member);
    REQUIRE(session->member(w.stranger) == nullptr);
    REQUIRE(access->member(w.root)->role == SessionRole::Owner);
    REQUIRE(access->member(w.persona)->role == SessionRole::Member);
    REQUIRE(access->member(w.stranger) == nullptr);
    REQUIRE_FALSE(in_ownership_chain(w.reg, w.stranger, w.persona));
    REQUIRE_FALSE(in_ownership_chain(snap, w.stranger, w.persona));

    const std::array actions{
        Action::SendMessage, Action::ToolInvoke, Action::ReadSession,
        Action::AddMember, Action::RemoveMember, Action::SetRole,
        Action::TransferSession, Action::DirectorControl, Action::ClockControl,
        Action::Rollback, Action::CompactBoard, Action::ConfigSet,
        Action::RecallMessage, Action::ReviewMemory, Action::EditCard};
    for (const auto action : actions) {
        CAPTURE(static_cast<int>(action));
        const auto direct = check(w.reg, action, w.sid, w.stranger, w.persona);
        const auto via_session = check(snap, *session, action, w.stranger, w.persona);
        const auto via_access = check(snap, *access, action, w.stranger, w.persona);
        REQUIRE_FALSE(direct.allow);
        REQUIRE_FALSE(via_session.allow);
        REQUIRE_FALSE(via_access.allow);
        REQUIRE(via_access.reason == direct.reason);
    }
    REQUIRE(check(snap, *access, Action::SendMessage, w.persona).allow);
    REQUIRE_FALSE(check(snap, *access, Action::DirectorControl, w.persona).allow);
    REQUIRE(check(snap, *access, Action::TransferSession, w.root, w.stranger).allow);
    REQUIRE_FALSE(check(snap, *access, Action::TransferSession, w.persona, w.stranger).allow);
    REQUIRE_FALSE(check(w.reg, Action::SendMessage, same_prefix_id<SessionId>(99), w.root).allow);

    // 仅明确列入 shared_with 的完整身份获准；同前缀的第三人不继承。
    auto* target = w.reg.principal(w.stranger);
    target->visibility = Visibility::Shared;
    target->shared_with = {w.persona};
    const auto shared = w.reg.identity_snapshot(2);
    REQUIRE(can_interact(w.reg, w.persona, w.stranger));
    REQUIRE(can_interact(shared, w.persona, w.stranger));
    REQUIRE_FALSE(can_interact(w.reg, w.root, w.stranger));
    REQUIRE_FALSE(can_interact(shared, w.root, w.stranger));
}

TEST_CASE("同前缀成员的 presence 独立且快照不串改", "[domain][identity][presence][snapshot][c-id]") {
    World w;
    auto* session = w.reg.session(w.sid);
    session->presence_slot(w.root) = Presence{PresenceMode::Solo, 7};
    session->presence_slot(w.persona) = Presence{PresenceMode::Dormant, 9};
    REQUIRE(session->presence.size() == 2);
    REQUIRE(session->presence_of(w.root).mode == PresenceMode::Solo);
    REQUIRE(session->presence_of(w.root).since_tick == 7);
    REQUIRE(session->presence_of(w.persona).mode == PresenceMode::Dormant);
    REQUIRE(session->presence_of(w.persona).since_tick == 9);
    REQUIRE(session->presence_of(w.stranger).mode == PresenceMode::Social);
    REQUIRE(session->presence_of(w.stranger).since_tick == 0);
    const auto old = w.reg.identity_snapshot(1);
    REQUIRE(old.session(w.sid)->mode_of(w.root) == PresenceMode::Solo);
    REQUIRE(old.session(w.sid)->mode_of(w.persona) == PresenceMode::Dormant);
    REQUIRE(old.session(w.sid)->mode_of(w.stranger) == PresenceMode::Social);
    session->presence_slot(w.root) = Presence{PresenceMode::Social, 11};
    const auto next = w.reg.identity_snapshot(2);
    REQUIRE(next.session(w.sid)->mode_of(w.root) == PresenceMode::Social);
    REQUIRE(next.session(w.sid)->mode_of(w.persona) == PresenceMode::Dormant);
    REQUIRE(old.session(w.sid)->mode_of(w.root) == PresenceMode::Solo);
    REQUIRE(old.session(w.sid)->mode_of(w.persona) == PresenceMode::Dormant);
    REQUIRE(session->presence.find(w.stranger) == session->presence.end());
}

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
    auto& acc = mutable_snap.sessions[w.sid];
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
