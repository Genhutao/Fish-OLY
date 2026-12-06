// 商业硬闸接线单测：全局 Ledger 与订阅 GrantMeter 两道账同进同退。
#include <oly/billing/billing.hpp>
#include <oly/core/id.hpp>
#include <oly/gateway/gateway.hpp>
#include <oly/quota/quota.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <vector>

using namespace oly;
using namespace oly::gateway;

namespace {

domain::PrincipalId pid(const std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

CompletionRequest req_for(const domain::PrincipalId who, const uint64_t tokens) {
    CompletionRequest r;
    r.priority = Priority::P0_Interactive;
    r.prompt = "内容";
    r.max_tokens = static_cast<uint32_t>(tokens);
    r.on_behalf_of = who;
    return r;
}

}   // namespace

TEST_CASE("网关：订阅授予耗尽即拒，未订阅主体 Bypass", "[gateway][billing]") {
    const auto owner = pid("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    const auto payer = pid("01ARZ3NDEKTSV4RRFFQ69G5FBW");
    const auto member = pid("01ARZ3NDEKTSV4RRFFQ69G5FBX");
    const auto stranger = pid("01ARZ3NDEKTSV4RRFFQ69G5FBY");

    auto cat = billing::TierCatalog::create({{"tiny", 20, 86400000}});
    REQUIRE(cat.has_value());
    billing::Service::Options o;
    o.capacity = 4;
    auto bs = billing::Service::create(std::move(*cat), o);
    REQUIRE(bs.has_value());
    std::vector<billing::SubscriptionFact> facts;
    const auto sink = [&facts](const billing::SubscriptionFact& f) -> Result<void> {
        facts.push_back(f);
        return {};
    };
    REQUIRE(bs.value().get()->subscribe(payer, member, "tiny", owner, 0, sink).has_value());

    quota::Limits limits;
    limits.burst.burst = 1000000;
    limits.volume.cap = 1000000;
    limits.volume.window_ms = 86400000;
    quota::Ledger ledger(limits);
    FakeProvider prov;
    Gateway gw(prov, {}, &ledger, nullptr, bs.value().get());

    CHECK(gw.counters().quota_rejected == 0);
    // 估算 = rough_tokens("内容") + 8 = 9（授权限额 10，只够一件在途）。
    REQUIRE(gw.submit(req_for(member, 8), 0) != 0);
    CHECK(bs.value().get()->seat(member)->quota.reserved == 11);
    CHECK(gw.counters().quota_rejected == 0);

    // 第二件被订阅闸拒绝；全局册已预留必须同步退回。
    CHECK(gw.submit(req_for(member, 8), 0) == 0);
    CHECK(gw.counters().quota_rejected == 1);
    CHECK(bs.value().get()->seat(member)->quota.reserved == 11);
    CHECK(ledger.levels(0, member.key(), 0).volume_available ==
          Catch::Approx(1000000 - 11));   // 只有第一件在占

    // 无订阅主体：只有全局册，不被商业面误伤。
    REQUIRE(gw.submit(req_for(stranger, 8), 0) != 0);
    CHECK(bs.value().get()->seat(stranger).has_value() == false);

    // 结算后预留归零、消费入账；再到期路径不再二次结算。
    REQUIRE(gw.pump(0).has_value());
    CHECK(bs.value().get()->seat(member)->quota.reserved == 0);
    CHECK(bs.value().get()->seat(member)->quota.consumed > 0);
}
