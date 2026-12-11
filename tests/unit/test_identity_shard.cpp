// 身份分片（01 §1）：单写者执行器、有界通道背压、原子快照发布（无锁读）
#include <oly/exec/loop_pool.hpp>
#include <oly/identity/codec.hpp>
#include <oly/identity/shard.hpp>
#include "../../src/api/src/identity_snapshot.hpp"

#include <algorithm>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <oly/core/ulid.hpp>

#include <thread>

using namespace oly;
using namespace oly::identity;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}
SessionId sid_of(std::string_view s) {
    return SessionId::from_string(s).value();
}

}   // namespace

TEST_CASE("身份分片：变更受理 → 快照发布（同步直驱，不依赖 io 运行）", "[identity]") {
    exec::LoopPool pool = exec::LoopPool::create(1).take();   // 不 start：用 drain_once 直驱
    auto shard = Shard::create({pool.at(0), 64}).take();

    // 契约：快照从创建起恒非空（v1 空视图）——不是"存在但未初始化"。
    // 此前初值是空指针，API 侧 4 处 `snapshot()->xxx` 在首条 mutation 落地前
    // 会解引用空指针。空快照是可用的：表为空，version=1。
    REQUIRE(shard->snapshot_version() == 1);
    REQUIRE(shard->snapshot() != nullptr);
    REQUIRE(shard->snapshot()->principals.empty());

    domain::Principal r;
    r.id = r.owner = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    domain::Principal a;
    a.id = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    a.kind = domain::PrincipalKind::Persona;
    a.owner = r.id;

    REQUIRE(shard->post(AddPrincipalCmd{r}));
    REQUIRE(shard->post(AddPersonaCmd{a.id, r.id, domain::CardBody{"苍月千鹤", "锚", ""}}));
    REQUIRE(shard->post(AddPrincipalCmd{a}));   // 角色同时是主体（A1 同壳）

    shard->drain_once();   // 泵一批（run() 协程未运行，测试直驱等价）

    REQUIRE(shard->applied() == 3);
    REQUIRE(shard->snapshot_version() == 4);   // v1 空视图 + 3 次变更
    const auto snap = shard->snapshot();
    REQUIRE(snap->principals.size() == 2);
    REQUIRE(snap->personas.size() == 1);   // Persona 与 Principal 分表
    REQUIRE(snap->persona(a.id) != nullptr);
    REQUIRE(snap->persona(a.id)->head().name == "苍月千鹤");
    REQUIRE(snap->principal(a.id)->owner == r.id);
}

TEST_CASE("身份分片：通道满即拒（背压计数）+ 会话命令受理", "[identity]") {
    exec::LoopPool pool = exec::LoopPool::create(1).take();
    auto shard = Shard::create({pool.at(0), 2}).take();   // 容量 2

    domain::Principal r;
    r.id = r.owner = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    REQUIRE(shard->post(AddPrincipalCmd{r}));
    REQUIRE(shard->post(AddPrincipalCmd{r}));   // 重复主体：受理入队（应用时拒绝）
    REQUIRE_FALSE(shard->post(AddPrincipalCmd{r}));   // 第 3 条：满即拒
    REQUIRE(shard->rejected() == 1);

    domain::Session sess;
    sess.id = sid_of("01ARZ3NDEKTSV4RRFFQ69G5FDY");
    sess.owner = r.id;
    sess.members.push_back(domain::Member{r.id, domain::SessionRole::Owner, 0});
    sess.members.push_back(
        domain::Member{pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW"), domain::SessionRole::Member, 0});
    REQUIRE_FALSE(shard->post(CreateSessionCmd{sess}));   // 容量 2 已满 → 拒（背压）
    REQUIRE(shard->rejected() == 2);

    shard->drain_once();   // 第 2 条（重复主体）应用失败：applied 不计，但快照不发布无效版本
    shard->drain_once();
    REQUIRE(shard->applied() == 1);
    // 版本 = v1 空视图 + 1 次成功变更（重复主体应用失败，不发布无效版本）
    REQUIRE(shard->snapshot_version() == 2);
    REQUIRE(shard->snapshot() != nullptr);
    REQUIRE(shard->snapshot()->principals.size() == 1);
}

TEST_CASE("身份分片：真线程驱动（io 运行 → run() 协程消费）", "[identity]") {
    exec::LoopPool pool = exec::LoopPool::create(1).take();
    auto shard = Shard::create({pool.at(0), 256}).take();
    pool.start();

    domain::Principal r;
    r.id = r.owner = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    domain::Principal a;
    a.id = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    a.kind = domain::PrincipalKind::Persona;
    a.owner = r.id;
    REQUIRE(shard->post(AddPrincipalCmd{r}));
    REQUIRE(shard->post(AddPersonaCmd{a.id, r.id, domain::CardBody{"白昼·艾尔", "锚", ""}}));

    // 等 run() 协程消费（异步；超时 2s）
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (shard->applied() < 2 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    pool.stop();

    REQUIRE(shard->applied() == 2);
    REQUIRE(shard->snapshot()->personas.size() == 1);
    REQUIRE(shard->snapshot()->persona(a.id) != nullptr);
}

TEST_CASE("身份 mutation 编解码：逐条事件可独立恢复", "[identity]") {
    const auto root = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto persona = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto third = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FCX");
    const auto sid = sid_of("01ARZ3NDEKTSV4RRFFQ69G5FDY");
    const auto fork_sid = sid_of("01ARZ3NDEKTSV4RRFFQ69G5FEZ");

    domain::Principal r;
    r.id = r.owner = root;
    domain::Principal p;
    p.id = persona;
    p.kind = domain::PrincipalKind::Persona;
    p.owner = root;
    domain::Principal t;
    t.id = third;
    t.owner = root;

    domain::Session s;
    s.id = sid;
    s.owner = root;
    s.canon = "压测庭院";
    s.members.push_back({root, domain::SessionRole::Owner, 0});
    s.members.push_back({persona, domain::SessionRole::Member, 0});

    domain::Session fork = s;
    fork.id = fork_sid;
    fork.canon = "分叉庭院";

    std::vector<Mutation> mutations;
    mutations.emplace_back(AddPrincipalCmd{r});
    mutations.emplace_back(AddPrincipalCmd{p});
    mutations.emplace_back(AddPrincipalCmd{t});
    mutations.emplace_back(
        AddPersonaCmd{persona, root, domain::CardBody{"苍月千鹤", "锚", "描述"}});
    mutations.emplace_back(PublishCardCmd{persona, domain::CardBody{"苍月千鹤·二", "锚二", "描述二"}});
    mutations.emplace_back(CreateSessionCmd{s});
    mutations.emplace_back(AddMemberCmd{sid, third, domain::SessionRole::Member});
    mutations.emplace_back(SetRoleCmd{sid, third, domain::SessionRole::Admin});
    mutations.emplace_back(ForkSessionCmd{sid, 3, fork, false});
    mutations.emplace_back(DiscardBranchCmd{fork_sid});

    domain::DomainRegistry restored;
    std::vector<std::pair<domain::SessionId, bool>> locks;
    for (const auto& m : mutations) {
        const auto bytes = encode_mutation(m);
        REQUIRE_FALSE(bytes.empty());
        REQUIRE(apply_mutation(restored, bytes, &locks).has_value());
    }
    REQUIRE(restored.principal(root) != nullptr);
    REQUIRE(restored.persona(persona) != nullptr);
    REQUIRE(restored.persona(persona)->versions.size() == 2);
    REQUIRE(restored.persona(persona)->head().name == "苍月千鹤·二");
    REQUIRE(restored.session(sid) != nullptr);
    REQUIRE(restored.session(sid)->member(third) != nullptr);
    REQUIRE(restored.session(sid)->member(third)->role == domain::SessionRole::Admin);
    REQUIRE(restored.session(fork_sid) != nullptr);
    REQUIRE(restored.all_principals().size() == 3);
    REQUIRE(restored.all_sessions().size() == 2);
    REQUIRE(restored.session(fork_sid)->member(third) == nullptr);
    REQUIRE(locks.size() == 2);   // CreateSession + ForkSession

    // 截断/多余字节都必须拒绝，不能把半个 mutation 当成成功。
    const auto good = encode_mutation(CreateSessionCmd{s});
    REQUIRE_FALSE(apply_mutation(restored, std::span<const std::byte>(good).first(3)).has_value());
    std::vector<std::byte> trailing = good;
    trailing.push_back(std::byte{0});
    REQUIRE_FALSE(apply_mutation(restored, trailing).has_value());
}

TEST_CASE("身份检查点 v1/v2：完整身份和同前缀会话锁独立恢复", "[identity][snapshot]") {
    auto same_prefix = [](const std::uint8_t tail) {
        Ulid::Bytes bytes{};
        for (std::size_t i = 0; i < 8; ++i) bytes[i] = std::byte{0x2A};
        bytes[15] = static_cast<std::byte>(tail);
        return domain::PrincipalId::from_bytes(bytes);
    };
    const auto a = same_prefix(0xFA);
    const auto b = same_prefix(0xFB);
    REQUIRE(a != b);
    REQUIRE(std::equal(a.bytes().begin(), a.bytes().begin() + 8, b.bytes().begin()));
    domain::Principal pa, pb;
    pa.id = pa.owner = a;
    pb.id = pb.owner = b;
    codec::Encoder v1;
    v1.u32(1);
    v1.u32(2);
    identity::detail::encode_principal(v1, pa);
    identity::detail::encode_principal(v1, pb);
    v1.u32(0);   // personas
    v1.u32(0);   // sessions
    domain::DomainRegistry reg;
    REQUIRE(api::detail::restore_identity_state(reg, std::move(v1).take()).has_value());
    REQUIRE(reg.all_principals().size() == 2);
    REQUIRE(reg.principal(a)->owner == a);
    REQUIRE(reg.principal(b)->owner == b);

    domain::Session sa;
    sa.id = sid_of("01ARZ3NDEKTSV4RRFFQ69G5FDY");
    sa.owner = a;
    sa.members.push_back({a, domain::SessionRole::Owner, 0});
    sa.members.push_back({b, domain::SessionRole::Member, 0});
    domain::Session sb = sa;
    sb.id = sid_of("01ARZ3NDEKTSV4RRFFQ69G5FEZ");
    sb.canon_lock = true;
    REQUIRE(reg.create_session(sa).has_value());
    REQUIRE(reg.create_session(sb).has_value());
    const auto v2 = api::detail::encode_identity_state(reg);
    codec::Decoder header(v2);
    REQUIRE(header.u32() == 2);   // 线格式原本已写完整 ULID，保持旧格式可读。
    domain::DomainRegistry restored;
    std::vector<std::pair<domain::SessionId, bool>> locks;
    REQUIRE(api::detail::restore_identity_state(restored, v2, &locks).has_value());
    REQUIRE(restored.all_principals().size() == 2);
    REQUIRE(restored.principal(a)->owner == a);
    REQUIRE(restored.principal(b)->owner == b);
    REQUIRE(restored.all_sessions().empty());   // 会话仍由 genesis 权威恢复。
    REQUIRE(locks.size() == 2);
    const auto lock_a = std::find_if(locks.begin(), locks.end(), [&](const auto& lock) {
        return lock.first == sa.id;
    });
    const auto lock_b = std::find_if(locks.begin(), locks.end(), [&](const auto& lock) {
        return lock.first == sb.id;
    });
    REQUIRE(lock_a != locks.end());
    REQUIRE(lock_b != locks.end());
    CHECK_FALSE(lock_a->second);
    CHECK(lock_b->second);
}
