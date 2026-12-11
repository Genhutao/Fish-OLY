// 跨节点交接载荷：规范编解码 + 指纹核对（篡改即拒）。
#include <catch2/catch_test_macros.hpp>

#include "oly/session/handoff.hpp"
#include "oly/session/migration.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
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

TEST_CASE("跨节点交接：v1/v2 保留同前缀的完整身份", "[session][handoff][identity]") {
    handoff::State h;
    h.plan.state = sample();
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
    auto& command = h.plan.state.queued_interactive.front();
    command.actor = a;
    command.on_behalf_of = b;
    Command second = command;
    second.actor = b;
    second.on_behalf_of = a;
    h.plan.state.queued_background.push_back(second);
    ReflectionCursor ra, rb;
    ra.persona = a;
    rb.persona = b;
    h.plan.state.reflection = {ra, rb};
    h.drivers = {{a, true}, {b, false}};
    for (const bool legacy : {false, true}) {
        auto raw = handoff::encode(h);
        if (legacy) raw.resize(raw.size() - handoff::kFormatSuffixSize);
        const auto back = handoff::decode(raw);
        REQUIRE(back.has_value());
        REQUIRE(back->plan.state.queued_interactive.size() == 1);
        REQUIRE(back->plan.state.queued_background.size() == 1);
        CHECK(back->plan.state.queued_interactive.front().actor == a);
        CHECK(back->plan.state.queued_interactive.front().on_behalf_of == b);
        CHECK(back->plan.state.queued_background.front().actor == b);
        CHECK(back->plan.state.queued_background.front().on_behalf_of == a);
        REQUIRE(back->plan.state.reflection.size() == 2);
        CHECK(back->plan.state.reflection[0].persona == a);
        CHECK(back->plan.state.reflection[1].persona == b);
        REQUIRE(back->drivers.size() == 2);
        CHECK(back->drivers[0].persona == a);
        CHECK(back->drivers[0].mounted);
        CHECK(back->drivers[1].persona == b);
        CHECK_FALSE(back->drivers[1].mounted);
    }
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

TEST_CASE("跨节点交接：epoch 随 v2 后缀往返", "[session][handoff]") {
    handoff::State h;
    h.plan.state = sample();
    h.epoch = 0x0123456789ABCDEFull;

    const auto back = handoff::decode(handoff::encode(h));
    REQUIRE(back.has_value());
    CHECK(back->epoch == h.epoch);

    // 默认 0（未启用 fencing）也逐字往返
    handoff::State zero;
    zero.plan.state = sample();
    const auto back0 = handoff::decode(handoff::encode(zero));
    REQUIRE(back0.has_value());
    CHECK(back0->epoch == 0);
}

TEST_CASE("跨节点交接：旧格式（无 epoch 后缀）解码得到 0", "[session][handoff]") {
    handoff::State h;
    h.plan.state = sample();
    h.epoch = 0;

    // v2 正文与 v1 逐字一致（epoch 只在后缀里）：去掉后缀即旧载荷。
    auto legacy = handoff::encode(h);
    REQUIRE(legacy.size() > handoff::kFormatSuffixSize);
    legacy.resize(legacy.size() - handoff::kFormatSuffixSize);

    const auto back = handoff::decode(legacy);
    REQUIRE(back.has_value());
    CHECK(back->epoch == 0);
}

TEST_CASE("跨节点交接：后缀截断/损坏一律拒绝", "[session][handoff]") {
    handoff::State h;
    h.plan.state = sample();
    h.epoch = 9;
    const auto full = handoff::encode(h);

    // 后缀内任意截断点：剩余长度既不是 0（v1）也不是 kFormatSuffixSize → 拒绝
    for (std::size_t cut = 1; cut < handoff::kFormatSuffixSize; ++cut) {
        auto raw = full;
        raw.resize(raw.size() - cut);
        CHECK_FALSE(handoff::decode(raw).has_value());
    }
    // 正文截断（在完整后缀之外再切掉一个字节）：同样拒绝
    auto body_cut = full;
    body_cut.resize(body_cut.size() - handoff::kFormatSuffixSize - 1);
    CHECK_FALSE(handoff::decode(body_cut).has_value());

    // 后缀内容损坏：magic/version/epoch/suffix_digest 任一被改都必须拒绝
    const auto suffix_at = full.size() - handoff::kFormatSuffixSize;
    auto bad_version = full;
    bad_version[suffix_at + 4] ^= std::byte{0x01};
    CHECK_FALSE(handoff::decode(bad_version).has_value());
    auto bad_epoch = full;
    bad_epoch[suffix_at + 5] ^= std::byte{0x01};
    CHECK_FALSE(handoff::decode(bad_epoch).has_value());
    auto bad_digest = full;
    bad_digest.back() ^= std::byte{0x01};
    CHECK_FALSE(handoff::decode(bad_digest).has_value());
}

TEST_CASE("跨节点交接：目标 epoch 必须不低于载荷 epoch", "[session][handoff]") {
    using handoff::check_epoch;
    CHECK(check_epoch(0, 0).has_value());
    CHECK(check_epoch(0, 7).has_value());   // 旧载荷：放行，但不提供 fencing 证明
    CHECK(check_epoch(5, 5).has_value());   // 同代交接
    CHECK(check_epoch(5, 6).has_value());   // 目标已进入更高代次
    CHECK(check_epoch(UINT64_MAX, UINT64_MAX).has_value());
    CHECK_FALSE(check_epoch(1, 0).has_value());
    CHECK_FALSE(check_epoch(6, 5).has_value());

    const auto low = check_epoch(9, 8);
    REQUIRE_FALSE(low.has_value());
    CHECK(low.error().code == "session:handoff-epoch");
}
