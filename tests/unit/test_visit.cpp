// 串门协议单测：访客注册表（定容/过期/会话绑定）+ 公开切片去敏 + 回归摘要确定性。
#include <catch2/catch_test_macros.hpp>

#include "oly/visit/visit.hpp"
#include "oly/domain/domain.hpp"

#include <cstddef>
#include <vector>

using namespace oly;
using namespace oly::visit;

namespace {

domain::PrincipalId pid(const std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}
SessionId sid(const std::string_view s) {
    return SessionId::from_string(s).value();
}

constexpr const char* kSid = "01ARZ3NDEKTSV4RRFFQ69G5FDY";
constexpr const char* kHost = "01ARZ3NDEKTSV4RRFFQ69G5FAV";
constexpr const char* kVisitor = "01ARZ3NDEKTSV4RRFFQ69G5FBW";

Grant grant(uint64_t fp, uint64_t expires, SessionId s = sid(kSid)) {
    return Grant{fp, s, pid(kVisitor), pid(kHost), 100, expires, 16};
}

}   // namespace

TEST_CASE("串门注册表：定容、重复指纹拒绝、跨会话与过期隔离", "[visit][registry]") {
    VisitRegistry reg(2);
    REQUIRE(reg.issue(grant(1, 0)).has_value());
    REQUIRE(reg.issue(grant(2, 500)).has_value());
    // 满容：不扩容，显式拒绝
    const auto full = reg.issue(grant(3, 0));
    REQUIRE_FALSE(full.has_value());
    CHECK(full.error().code == "visit:table-full");
    // 重复指纹：不静默覆盖
    CHECK_FALSE(reg.issue(grant(1, 999)).has_value());

    // 会话绑定：同一 token 换会话 → 拒
    CHECK_FALSE(reg.resolve(1, sid("01ARZ3NDEKTSV4RRFFQ69G5FZZ"), 200).has_value());
    CHECK(reg.resolve(1, sid(kSid), 200).has_value());
    // 过期：到点即拒（注入时钟，确定性）
    CHECK_FALSE(reg.resolve(2, sid(kSid), 500).has_value());
    CHECK(reg.resolve(2, sid(kSid), 499).has_value());

    // 状态可观测：issued=2, active=1, expired=1
    const auto st = reg.status(500);
    CHECK(st.issued == 2);
    CHECK(st.capacity == 2);
    CHECK(st.active == 1);
    CHECK(st.expired == 1);

    // 撤销后不可再解析；重复撤销 false
    CHECK(reg.revoke(1));
    CHECK_FALSE(reg.revoke(1));
    CHECK_FALSE(reg.resolve(1, sid(kSid), 200).has_value());
    CHECK(reg.status(200).revoked == 1);
}

TEST_CASE("串门公开切片：只投影 canon + 有界消息，不含内部态", "[visit][scene]") {
    domain::Session s;
    s.id = sid(kSid);
    s.canon = "月下庭院。";
    // 内部态：成员/在场/presence 都在，但切片不得投影它们
    s.members.push_back(domain::Member{pid(kHost), domain::SessionRole::Owner, 0});
    s.members.push_back(domain::Member{pid(kVisitor), domain::SessionRole::Member, 0});
    s.presence[domain::ulid_key(pid(kVisitor))].mode = domain::PresenceMode::Solo;
    for (uint64_t i = 1; i <= 5; ++i) {
        s.messages.push_back(domain::Msg{i, pid(kHost), "line " + std::to_string(i)});
    }

    const auto slice = public_scene(s, 2);
    CHECK(slice.session == s.id);
    CHECK(slice.canon == "月下庭院。");
    REQUIRE(slice.rows.size() == 2);   // 有界
    CHECK(slice.rows[0].seq == 4);     // 最近窗口
    CHECK(slice.rows[1].seq == 5);
    CHECK(slice.rows[0].text == "line 4");
    CHECK(slice.digest != 0);

    // 同输入同指纹；不同 canon → 不同指纹
    CHECK(public_scene(s, 2).digest == slice.digest);
    auto s2 = s;
    s2.canon = "另一个世界。";
    CHECK(public_scene(s2, 2).digest != slice.digest);

    // seed_seq 只取之后的新消息（回归场景）
    const auto newer = public_scene(s, 4, 3);
    REQUIRE(newer.rows.size() == 2);
    CHECK(newer.rows[0].seq == 4);
}

TEST_CASE("串门回归摘要：访问顺序无关、逐字确定", "[visit][return]") {
    const auto a = return_digest(sid(kSid), pid(kVisitor), {3, 1, 2});
    const auto b = return_digest(sid(kSid), pid(kVisitor), {1, 2, 3});
    const auto c = return_digest(sid(kSid), pid(kVisitor), {1, 2, 2, 3});   // 去重
    CHECK(a == b);
    CHECK(a == c);
    CHECK(a != return_digest(sid(kSid), pid(kVisitor), {1, 2}));
    CHECK(a != return_digest(sid(kSid), pid(kHost), {1, 2, 3}));
}

TEST_CASE("串门审计事实：编解码往返逐字一致 + 坏载荷拒绝", "[visit][fact]") {
    GrantedFact g;
    g.session = sid(kSid);
    g.visitor = pid(kVisitor);
    g.host = pid(kHost);
    g.fingerprint = 42;
    g.issued_ms = 100;
    g.expires_ms = 500;
    g.scene_limit = 16;
    const auto gb = encode_granted(g);
    const auto gd = decode_granted(gb);
    REQUIRE(gd.has_value());
    CHECK(gd->fingerprint == 42);
    CHECK(gd->session == g.session);
    CHECK(gd->visitor == g.visitor);
    CHECK(gd->expires_ms == 500);
    CHECK_FALSE(decode_granted(std::span<const std::byte>{}).has_value());

    ReturnedFact r;
    r.session = sid(kSid);
    r.visitor = pid(kVisitor);
    r.digest = 12345;
    r.rows = 3;
    r.returned_ms = 600;
    const auto rb = encode_returned(r);
    const auto rd = decode_returned(rb);
    REQUIRE(rd.has_value());
    CHECK(rd->digest == 12345);
    CHECK(rd->rows == 3);
    CHECK_FALSE(decode_returned(std::span<const std::byte>{}).has_value());
}
