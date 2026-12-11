// D0（docs/03-decisions.md 决策）：身份主表唯一权威 + 冻结纪律。
//
// 三件事必须同时成立：
//   ① Server::registry_ 是唯一表，身份分片持引用而非副本；
//   ② 分片写通路在引导后仍合法（否则运行期建会话永远 domain:frozen）；
//   ③ 直写在引导后仍被拒（否则"忘了走分片"会静默通过 → 第二真相源）。
#include <oly/api/server.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/permissions.hpp>
#include <oly/identity/shard.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>

using namespace oly;

namespace {

constexpr const char* kRoot = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kPersona = "01ARZ3NDEKTSV4RRFFQ69G5FBW";

domain::Session make_session(const SessionId& sid, const PrincipalId& root,
                             const PrincipalId& persona) {
    domain::Session s;
    s.id = sid;
    s.owner = root;
    s.canon = "月下。";
    s.members.push_back(domain::Member{root, domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{persona, domain::SessionRole::Member, 0});
    return s;
}

}   // namespace

TEST_CASE("D0：分片持权威表引用，快照随写入更新；直写冻结仍在", "[golden][identity][d0]") {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("oly-d0-" + UlidFactory{}.next().str());
    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir / "seg";
    cfg.snapshot_root = dir / "snap";
    auto srv = api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    const auto root = PrincipalId::from_string(kRoot).value();
    const auto persona = PrincipalId::from_string(kPersona).value();
    domain::Principal r; r.id = r.owner = root;
    domain::Principal a; a.id = persona; a.kind = domain::PrincipalKind::Persona; a.owner = root;
    REQUIRE(s.registry().add_principal(r).has_value());
    REQUIRE(s.registry().add_principal(a).has_value());
    s.identity_shard().publish_now();

    const auto sid = SessionId::from_bytes(UlidFactory{}.next().bytes());
    const auto sess = make_session(sid, root, persona);
    REQUIRE(s.registry().create_session(sess).has_value());
    s.identity_shard().publish_now();

    // ① 快照含会话（分片读的就是 Server 的权威表，不是自己的副本）
    const std::vector<domain::Member>* shared_block = nullptr;
    {
        const auto snap = s.identity_shard().snapshot();
        REQUIRE(snap->session(sid) != nullptr);
        REQUIRE(snap->session(sid)->members.size() == 2);
        shared_block = &static_cast<const std::vector<domain::Member>&>(
            snap->session(sid)->members);

        // P1-2：无成员变更的再发布共享同一不可变块（不复制 100k 成员表）。
        s.identity_shard().publish_now();
        const auto republished = s.identity_shard().snapshot();
        REQUIRE(&static_cast<const std::vector<domain::Member>&>(
                    republished->session(sid)->members) == shared_block);
        REQUIRE(snap->version < republished->version);
    }

    // ② 冻结后分片写通路仍合法（运行期建会话）
    s.registry().freeze_identity();
    const auto sid2 = SessionId::from_bytes(UlidFactory{}.next().bytes());
    REQUIRE(s.identity_shard().post(identity::CreateSessionCmd{make_session(sid2, root, persona)}));
    s.identity_shard().drain_once();
    {
        const auto snap = s.identity_shard().snapshot();
        REQUIRE(snap->session(sid2) != nullptr);
        REQUIRE(s.registry().session(sid2) != nullptr);   // 同一张表
        // P1-2：新增无关会话不复制已有会话的成员块。
        REQUIRE(&static_cast<const std::vector<domain::Member>&>(
                    snap->session(sid)->members) == shared_block);
    }

    // ③ 冻结后直写仍被拒（反向：防止"忘了走分片"静默通过）
    const auto sid3 = SessionId::from_bytes(UlidFactory{}.next().bytes());
    const auto direct = s.registry().create_session(make_session(sid3, root, persona));
    REQUIRE_FALSE(direct.has_value());
    REQUIRE(direct.error().code == "domain:frozen");
    REQUIRE(s.registry().session(sid3) == nullptr);

    // P1-2：成员变更只分离该会话的块；旧快照不回写，权限仍按各自版本裁决。
    const auto before_member = s.identity_shard().snapshot();
    const auto newcomer = PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5GB1").value();
    REQUIRE(s.identity_shard().post(
        identity::AddMemberCmd{sid, newcomer, domain::SessionRole::Member}));
    s.identity_shard().drain_once();
    const auto after_member = s.identity_shard().snapshot();
    REQUIRE(before_member->session(sid)->member(newcomer) == nullptr);
    REQUIRE(after_member->session(sid)->member(newcomer) != nullptr);
    REQUIRE(&static_cast<const std::vector<domain::Member>&>(
                before_member->session(sid)->members) == shared_block);
    REQUIRE(&static_cast<const std::vector<domain::Member>&>(
                after_member->session(sid)->members) != shared_block);
}
