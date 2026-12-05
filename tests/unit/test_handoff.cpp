// 跨节点交接载荷：规范编解码 + 指纹核对（篡改即拒）。
#include <catch2/catch_test_macros.hpp>

#include "oly/session/handoff.hpp"
#include "oly/session/migration.hpp"

#include <vector>

using namespace oly;
using namespace oly::session;

namespace {

domain::PrincipalId pid(const std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

MigratableState sample() {
    MigratableState st;
    st.seen.push_back(CommandId::from_bytes(pid("01ARZ3NDEKTSV4RRFFQ69G5FAV").bytes()));
    st.turn = 7;
    st.step = 3;
    st.context_only = 2;
    st.now_ms = 12345;
    st.perceived_seq = 42;
    st.clock.restore(99, 2000, 5, ClockScope::Session);
    Command c;
    c.id = CommandId::from_bytes(pid("01ARZ3NDEKTSV4RRFFQ69G5FBW").bytes());
    c.actor = pid("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    c.on_behalf_of = c.actor;
    c.action = CmdAction::SendMessage;
    c.text = "hello";
    st.queued_interactive.push_back(c);
    return st;
}

}   // namespace

TEST_CASE("跨节点交接：状态往返逐字一致 + 指纹核对", "[session][handoff]") {
    handoff::State h;
    h.plan.state = sample();
    h.plan.cutoff_seq = 11;
    h.drivers = handoff::driver_identities(h.plan.state);
    h.pre_step = false;

    const auto raw = handoff::encode(h);
    const auto back = handoff::decode(raw);
    REQUIRE(back.has_value());
    CHECK(back->plan.cutoff_seq == 11);
    CHECK(back->plan.state.seen == h.plan.state.seen);
    CHECK(back->plan.state.queued_interactive.size() == 1);
    CHECK(back->plan.state.queued_interactive[0].text == "hello");
    CHECK(back->plan.state.turn == 7);
    CHECK(back->plan.state.clock.virtual_tick() == 99);
    CHECK(back->plan.state.clock.rate_milli() == 2000);
    CHECK(back->plan.state.perceived_seq == 42);
    CHECK(back->plan.cutoff_seq == 11);
}

TEST_CASE("跨节点交接：篡改载荷 → 解码拒绝（不静默接受搬错状态）", "[session][handoff]") {
    handoff::State h;
    h.plan.state = sample();
    auto raw = handoff::encode(h);
    REQUIRE(handoff::decode(raw).has_value());

    // 改一个字节（turn 附近）——指纹不再匹配，必须拒绝
    raw[raw.size() / 2] ^= std::byte{0x01};
    CHECK_FALSE(handoff::decode(raw).has_value());

    // 尾随垃圾 = 版本不一致 → 拒绝
    auto extra = handoff::encode(h);
    extra.push_back(std::byte{0x00});
    CHECK_FALSE(handoff::decode(extra).has_value());
}
