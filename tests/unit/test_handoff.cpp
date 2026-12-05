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

namespace {
events::EventEnvelope handoff_event(uint64_t seq, ContentId prev, const std::string_view type) {
    events::EventEnvelope e;
    e.stream = events::StreamRef{events::StreamKind::Session,
                                 pid("01ARZ3NDEKTSV4RRFFQ69G5FAV").bytes()};
    e.seq = seq;
    e.type = type;
    e.prev_hash = prev;
    codec::Encoder p;
    p.u64(seq);
    e.payload_bin = std::move(p).take();
    events::seal(e);
    return e;
}
}   // namespace

TEST_CASE("跨节点交接：事件流副本随载荷往返 + cutoff 锚点核对", "[session][handoff]") {
    handoff::State h;
    h.plan.state = sample();
    auto e0 = handoff_event(0, events::genesis_prev_hash, "session.created");
    auto e1 = handoff_event(1, e0.hash, "session.migrate.out");
    h.events = {e0, e1};
    h.plan.cutoff_seq = 1;   // = out 事实自身的 seq

    const auto raw = handoff::encode(h);
    const auto text = handoff::to_text(raw);
    const auto from = handoff::from_text(text);
    REQUIRE(from.has_value());
    CHECK(*from == raw);

    const auto back = handoff::decode(*from);
    REQUIRE(back.has_value());
    REQUIRE(back->events.size() == 2);
    CHECK(back->events[0].seq == 0);
    CHECK(back->events[1].seq == 1);
    CHECK(back->events[1].prev_hash == e0.hash);
    CHECK(back->events[1].hash == e1.hash);

    // cutoff 漂移（锚点不指向流尾）必须拒绝
    h.plan.cutoff_seq = 0;
    CHECK_FALSE(handoff::decode(handoff::encode(h)).has_value());
}

TEST_CASE("跨节点交接：hex 文本拒绝奇数长度与非 hex 字符", "[session][handoff]") {
    CHECK_FALSE(handoff::from_text("abc").has_value());
    CHECK_FALSE(handoff::from_text("zz").has_value());
    CHECK(handoff::from_text("").has_value());
}
