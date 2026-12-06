// 商业面单测（M3）：订阅档位 → 计费树 quota.granted，事实/重放/计量三段各自可证伪。
#include <oly/billing/billing.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid(const std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

billing::TierCatalog catalog() {
    auto c = billing::TierCatalog::create(
        {{"free", 100, 86400000}, {"pro", 1000, 86400000}});
    REQUIRE(c.has_value());
    return std::move(*c);
}

std::unique_ptr<billing::Service> service(std::size_t capacity = 16) {
    billing::Service::Options o;
    o.capacity = capacity;
    o.headroom_bps = 1000;
    auto s = billing::Service::create(catalog(), o);
    REQUIRE(s.has_value());
    return std::move(*s);
}

const auto kOwner = [] { return pid("01ARZ3NDEKTSV4RRFFQ69G5FAV"); }();
const auto kPayer = [] { return pid("01ARZ3NDEKTSV4RRFFQ69G5FBW"); }();
const auto kMember = [] { return pid("01ARZ3NDEKTSV4RRFFQ69G5FBX"); }();

billing::Service::FactSink accept(std::vector<billing::SubscriptionFact>& out) {
    return [&out](const billing::SubscriptionFact& f) -> Result<void> {
        out.push_back(f);
        return {};
    };
}

}   // namespace

TEST_CASE("商业：档位目录坏值整体拒绝，规范载荷坏尾不猜", "[billing]") {
    REQUIRE_FALSE(billing::TierCatalog::create({{"a", 1, 1}, {"a", 2, 2}}).has_value());
    REQUIRE_FALSE(billing::TierCatalog::create({{"a", 0, 1}}).has_value());
    REQUIRE_FALSE(billing::TierCatalog::create({{"a", 1, 0}}).has_value());
    auto empty = billing::TierCatalog::create({});
    REQUIRE(empty.has_value());
    CHECK(empty->find("a") == nullptr);

    billing::SubscriptionFact f;
    f.revision = 7;
    f.payer = kPayer;
    f.member = kMember;
    f.actor = kOwner;
    f.tier_id = "pro";
    f.grant = 1000;
    const auto bytes = billing::encode_subscription(f);
    const auto back = billing::decode_subscription(bytes);
    REQUIRE(back.has_value());
    CHECK(back->revision == 7);
    CHECK(back->member == kMember);
    CHECK(back->tier_id == "pro");
    CHECK(back->grant == 1000);
    CHECK_FALSE(billing::decode_subscription(std::span<const std::byte>(bytes).first(3))
                    .has_value());
}

TEST_CASE("商业：订阅落事实 → 计费树授予 → 账本指纹可重放", "[billing]") {
    auto s = service();
    std::vector<billing::SubscriptionFact> facts;
    const auto f = s->subscribe(kPayer, kMember, "pro", kOwner, 1000, accept(facts));
    REQUIRE(f.has_value());
    CHECK(f->revision == 1);
    CHECK(facts.size() == 1);
    CHECK(f->digest == facts[0].digest);   // 落盘的就是账册指纹那一份

    const auto seat = s->seat(kMember);
    REQUIRE(seat.has_value());
    CHECK(seat->payer == kPayer);
    CHECK(seat->tier_id == "pro");
    CHECK(seat->quota.limit == 1000);
    CHECK(s->status().seats == 1);
    CHECK(s->status().granted == 1000);
    CHECK(s->digest() == f->digest);

    // 同成员换档不是再加一个席位：revision +1、席位仍 1。
    const auto up = s->subscribe(kPayer, kMember, "free", kOwner, 2000, accept(facts));
    REQUIRE(up.has_value());
    CHECK(up->revision == 2);
    CHECK(s->status().seats == 1);
    CHECK(s->seat(kMember)->quota.limit == 100);

    auto replayed = service();
    for (const auto& item : facts) REQUIRE(replayed->replay_apply(item).has_value());
    CHECK(replayed->digest() == s->digest());
    CHECK(replayed->status().granted == s->status().granted);
    CHECK(replayed->seat(kMember)->quota.limit == 100);

    // 指纹被改：整条拒绝（宁可 fail-fast，也不静默信一份错账）。
    auto bad = facts[0];
    bad.digest ^= 1ULL;
    CHECK_FALSE(replayed->replay_apply(bad).has_value());
}

TEST_CASE("商业：事实落盘失败不留半笔；容量满即拒", "[billing]") {
    auto s = service(1);
    const billing::Service::FactSink fail =
        [](const billing::SubscriptionFact&) -> Result<void> {
        return unexpected(err("process:io", "append failed"));
    };
    const auto r = s->subscribe(kPayer, kMember, "pro", kOwner, 1, fail);
    REQUIRE_FALSE(r.has_value());
    CHECK(s->status().revision == 0);
    CHECK_FALSE(s->seat(kMember).has_value());

    std::vector<billing::SubscriptionFact> facts;
    REQUIRE(s->subscribe(kPayer, kMember, "pro", kOwner, 1, accept(facts)).has_value());
    const auto other = pid("01ARZ3NDEKTSV4RRFFQ69G5FBY");
    const auto full = s->subscribe(kPayer, other, "free", kOwner, 2, accept(facts));
    REQUIRE_FALSE(full.has_value());
    CHECK(full.error().code == "billing:table-full");
    CHECK(facts.size() == 1);
}

TEST_CASE("商业：GrantMeter 单次 CAS 硬闸 + 结算多退少补", "[billing]") {
    auto s = service();
    std::vector<billing::SubscriptionFact> facts;
    REQUIRE(s->subscribe(kPayer, kMember, "free", kOwner, 0, accept(facts)).has_value());
    const auto key = kMember.key();

    // 无订阅主体 Bypass：商业面不能凭空给陌生人加闸。
    CHECK(s->reserve(pid("01ARZ3NDEKTSV4RRFFQ69G5FBY").key(), 50).code ==
          quota::GrantVerdict::Code::Bypass);

    auto v = s->reserve(key, 60);
    REQUIRE(v.code == quota::GrantVerdict::Code::Ok);
    CHECK(v.granted == 60);
    CHECK(s->reserve(key, 50).code == quota::GrantVerdict::Code::Exhausted);

    s->settle(key, 60, 40);   // 多退 20
    auto seat = s->seat(kMember);
    REQUIRE(seat.has_value());
    CHECK(seat->quota.consumed == 40);
    CHECK(seat->quota.reserved == 0);
    CHECK(seat->quota.limit - seat->quota.consumed == 60);

    REQUIRE(s->reserve(key, 50).code == quota::GrantVerdict::Code::Ok);
    s->release(key, 20);      // 在途取消：只退预留，不抹已消费
    seat = s->seat(kMember);
    REQUIRE(seat.has_value());
    CHECK(seat->quota.consumed == 40);
    CHECK(seat->quota.reserved == 30);
}

TEST_CASE("商业：降档不得低于已消费+在途；撤销回零", "[billing]") {
    auto s = service();
    billing::Service::FactSink sink = [](const billing::SubscriptionFact&) -> Result<void> {
        return {};
    };
    REQUIRE(s->subscribe(kPayer, kMember, "pro", kOwner, 0, sink).has_value());
    const auto key = kMember.key();
    REQUIRE(s->reserve(key, 800).code == quota::GrantVerdict::Code::Ok);
    s->settle(key, 800, 800);
    const auto bad = s->subscribe(kPayer, kMember, "free", kOwner, 1, sink);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().code == "billing:downgrade-below-used");
    CHECK(s->seat(kMember)->quota.limit == 1000);   // 整批拒绝，旧账完好

    const auto gone = s->revoke(kMember, kOwner, 2, sink);
    REQUIRE(gone.has_value());
    CHECK_FALSE(s->seat(kMember).has_value());
    CHECK(s->status().seats == 0);
    CHECK(s->status().revision == 2);
}
