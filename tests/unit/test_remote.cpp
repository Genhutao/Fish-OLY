// OLY · remote —— BYOM（用户自带模型）转发层测试。
//   核心命题只有三条，其余都是它们的分支：
//     ① 网关 loop 永不在客户端回包上等待——poll 拿不到结果就返回空；
//     ② 回包必须来自发起请求的**同一个客户端实例**（另一终端不能代答）；
//     ③ 隐私边界：转发包里不存在任何密钥/上游地址字段。
#include <catch2/catch_test_macros.hpp>

#include <oly/remote/remote.hpp>

#include <string>
#include <vector>

using namespace oly;
using namespace oly::remote;

namespace {

SessionId sid_of(const std::string_view s) {
    return *SessionId::from_string(s);
}
PrincipalId pid_of(const std::string_view s) {
    return *PrincipalId::from_string(s);
}

const SessionId kSess = sid_of("01ARZ3NDEKTSV4RRFFQ69G5FDY");
const PrincipalId kUser = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");

Route route_of(const std::string& client) {
    Route r;
    r.session = kSess;
    r.principal = kUser;
    r.client_id = client;
    return r;
}

Reply ok_reply(const std::string& text, const uint32_t tin = 10, const uint32_t tout = 20) {
    Reply r;
    r.ok = true;
    r.text = text;
    r.tokens_in = tin;
    r.tokens_out = tout;
    return r;
}

Caps caps_of(const bool tools, const bool json, const bool vision, const uint32_t ctx) {
    Caps c;
    c.tools = tools;
    c.json = json;
    c.vision = vision;
    c.max_context = ctx;
    return c;
}

}   // namespace

TEST_CASE("BYOM 完整往返：投递 → 领取 → 回包", "[byom][byom1]") {
    Registry reg;
    auto box = std::make_shared<Outbox>();
    reg.bind("cli-1", box, caps_of(true, true, false, 8192));
    Broker broker(reg);

    const auto rc = broker.open(7, route_of("cli-1"), "gpt-4o-mini", "（用户）你好。", 128,
                                /*deadline=*/5000, /*now=*/0);
    CHECK(rc == Broker::Open::Ok);
    CHECK(broker.pending() == 1);

    // ── 客户端侧：领取转发包 ──────────────────────────────────────────
    auto got = broker.take_outbound("cli-1", 8);
    REQUIRE(got.size() == 1);
    CHECK(got[0].request_ref == 7);
    CHECK(got[0].model_id == "gpt-4o-mini");
    CHECK(got[0].prompt == "（用户）你好。");
    CHECK(got[0].protocol == kProtocol);
    CHECK(got[0].deadline_ms == 5000);
    CHECK(broker.take_outbound("cli-1", 8).empty());   // 已被领走

    // ── 未到货前 poll 不返回（也绝不等）：网关每拍问一次就是空手而归 ──
    CHECK_FALSE(broker.poll(100).has_value());
    CHECK_FALSE(broker.poll(200).has_value());
    CHECK(broker.pending() == 1);   // 仍在途

    // ── 客户端回包 ──────────────────────────────────────────────────
    CHECK(broker.deliver(7, "cli-1", ok_reply("（角色）我听见了。")) ==
          Broker::Deliver::Accepted);

    auto settled = broker.poll(300);
    REQUIRE(settled.has_value());
    CHECK(settled->ref == 7);
    CHECK_FALSE(settled->timed_out);
    CHECK(settled->reply.ok);
    CHECK(settled->reply.text == "（角色）我听见了。");
    CHECK(settled->reply.tokens_in == 10);
    CHECK(settled->waited_ms == 300);
    CHECK(broker.pending() == 0);
    CHECK(broker.counters().opened == 1);
    CHECK(broker.counters().replied == 1);
    CHECK(broker.counters().settled == 1);
}

TEST_CASE("BYOM 越权代答：另一客户端实例不能替本件回包", "[byom][byom2]") {
    Registry reg;
    auto a = std::make_shared<Outbox>();
    auto b = std::make_shared<Outbox>();
    reg.bind("cli-a", a, caps_of(false, false, false, 0));
    reg.bind("cli-b", b, caps_of(false, false, false, 0));
    Broker broker(reg);

    REQUIRE(broker.open(11, route_of("cli-a"), "m", "p", 32, 5000, 0) == Broker::Open::Ok);

    // 同用户的另一个终端（cli-b）拿到 ref 也不能代答：那是另一份密钥与另一份上下文，
    // 代为应答等于伪造作者。
    CHECK(broker.deliver(11, "cli-b", ok_reply("伪造的")) == Broker::Deliver::WrongClient);
    CHECK(broker.counters().wrong_client == 1);
    CHECK_FALSE(broker.poll(10).has_value());   // 未被采纳

    // 正主回包照常
    CHECK(broker.deliver(11, "cli-a", ok_reply("真的")) == Broker::Deliver::Accepted);
    auto s = broker.poll(10);
    REQUIRE(s.has_value());
    CHECK(s->reply.text == "真的");
}

TEST_CASE("BYOM 超时回收：迟到回包不得落入新件", "[byom][byom3]") {
    Registry reg;
    auto box = std::make_shared<Outbox>();
    reg.bind("cli", box, caps_of(false, false, false, 0));
    // 信箱 64 槽：ref 差 = 槽数即落在同一槽（构造下限档）
    Broker broker(reg, 64);

    const uint64_t first = 1;
    const uint64_t second = first + 64;   // 与 first 同槽

    REQUIRE(broker.open(first, route_of("cli"), "m", "p1", 8, /*deadline=*/1000, 0) ==
            Broker::Open::Ok);
    (void)broker.take_outbound("cli", 4);

    // 到期：poll 回收为超时件
    auto s = broker.poll(1000);
    REQUIRE(s.has_value());
    CHECK(s->timed_out);
    CHECK(s->ref == first);
    CHECK(broker.counters().timed_out == 1);

    // 新件占用同一槽
    REQUIRE(broker.open(second, route_of("cli"), "m", "p2", 8, 9000, 1000) ==
            Broker::Open::Ok);
    (void)broker.take_outbound("cli", 4);

    // 迟到的第一件回包：ref 不符 → Stale（正常竞态，不污染第二件）
    CHECK(broker.deliver(first, "cli", ok_reply("迟到的")) == Broker::Deliver::Stale);
    CHECK(broker.counters().stale == 1);
    CHECK_FALSE(broker.poll(1100).has_value());

    // 第二件正常完成，拿到的是它自己的结果
    CHECK(broker.deliver(second, "cli", ok_reply("第二件的")) == Broker::Deliver::Accepted);
    auto s2 = broker.poll(1200);
    REQUIRE(s2.has_value());
    CHECK(s2->ref == second);
    CHECK(s2->reply.text == "第二件的");
}

TEST_CASE("BYOM 重复回包：只采纳第一次", "[byom][byom4]") {
    Registry reg;
    auto box = std::make_shared<Outbox>();
    reg.bind("cli", box, caps_of(false, false, false, 0));
    Broker broker(reg);

    REQUIRE(broker.open(3, route_of("cli"), "m", "p", 8, 5000, 0) == Broker::Open::Ok);
    (void)broker.take_outbound("cli", 4);

    CHECK(broker.deliver(3, "cli", ok_reply("第一次")) == Broker::Deliver::Accepted);
    CHECK(broker.deliver(3, "cli", ok_reply("第二次")) == Broker::Deliver::Duplicate);
    CHECK(broker.counters().duplicate == 1);

    auto s = broker.poll(10);
    REQUIRE(s.has_value());
    CHECK(s->reply.text == "第一次");   // 恰一次
}

TEST_CASE("BYOM 受理拒绝：未连/坏请求/队列满均不留残留", "[byom][byom5]") {
    Registry reg;
    Broker broker(reg);   // 空注册表

    // 未连：拒（绝不悄悄改走服务器模型）
    CHECK(broker.open(1, route_of("ghost"), "m", "p", 8, 5000, 0) ==
          Broker::Open::NoClient);
    CHECK(broker.counters().rejected_no_client == 1);
    CHECK(broker.pending() == 0);

    // 坏请求：空 prompt / 空 client_id
    auto box = std::make_shared<Outbox>();
    reg.bind("cli", box, caps_of(false, false, false, 0));
    CHECK(broker.open(2, route_of("cli"), "m", "", 8, 5000, 0) ==
          Broker::Open::BadRequest);
    CHECK(broker.open(3, route_of(""), "m", "p", 8, 5000, 0) == Broker::Open::BadRequest);
    CHECK(broker.pending() == 0);

    // 出队满：客户端拉得比产生的慢 → 拒（不无界堆积）
    for (uint64_t i = 0; i < kOutboxCapacity; ++i) {
        REQUIRE(broker.open(100 + i, route_of("cli"), "m", "p", 8, 5000, 0) ==
                Broker::Open::Ok);
    }
    CHECK(broker.open(999, route_of("cli"), "m", "p", 8, 5000, 0) ==
          Broker::Open::OutboxFull);
    CHECK(broker.counters().rejected_outbox_full == 1);
}

TEST_CASE("BYOM 回包上限：客户端可撒谎，服务器不因此分配无界内存", "[byom][byom6]") {
    Registry reg;
    auto box = std::make_shared<Outbox>();
    reg.bind("cli", box, caps_of(false, false, false, 0));
    Broker broker(reg);

    REQUIRE(broker.open(5, route_of("cli"), "m", "p", 8, 5000, 0) == Broker::Open::Ok);
    (void)broker.take_outbound("cli", 4);

    Reply huge;
    huge.ok = true;
    huge.text.assign(kMaxReplyBytes + 1, 'x');
    CHECK(broker.deliver(5, "cli", std::move(huge)) == Broker::Deliver::TooLarge);
    CHECK(broker.counters().reply_too_large == 1);

    // error 与 text 同为不可信文本：单靠 text 限额会留下无界 error 的攻击面
    Reply huge_error;
    huge_error.ok = false;
    huge_error.error.assign(kMaxReplyBytes + 1, 'e');
    CHECK(broker.deliver(5, "cli", std::move(huge_error)) == Broker::Deliver::TooLarge);
    CHECK(broker.counters().reply_too_large == 2);
    CHECK_FALSE(broker.poll(10).has_value());   // 未被采纳，仍等合法回包

    CHECK(broker.deliver(5, "cli", ok_reply("正常长度")) == Broker::Deliver::Accepted);
    CHECK(broker.poll(10)->reply.text == "正常长度");
}

TEST_CASE("BYOM 多件在途：FIFO 交付，超时件不阻塞后到件", "[byom][byom7]") {
    Registry reg;
    auto box = std::make_shared<Outbox>();
    reg.bind("cli", box, caps_of(false, false, false, 0));
    Broker broker(reg);

    REQUIRE(broker.open(21, route_of("cli"), "m", "a", 8, 1000, 0) == Broker::Open::Ok);
    REQUIRE(broker.open(22, route_of("cli"), "m", "b", 8, 9000, 0) == Broker::Open::Ok);
    REQUIRE(broker.open(23, route_of("cli"), "m", "c", 8, 9000, 0) == Broker::Open::Ok);
    CHECK(broker.take_outbound("cli", 8).size() == 3);

    // 后两件先回包，但队头（21）未到 → 不插队（FIFO 保序）
    CHECK(broker.deliver(22, "cli", ok_reply("B")) == Broker::Deliver::Accepted);
    CHECK_FALSE(broker.poll(10).has_value());

    // 队头超时 → 先交付超时件
    auto s1 = broker.poll(1000);
    REQUIRE(s1.has_value());
    CHECK(s1->ref == 21);
    CHECK(s1->timed_out);

    // 然后才轮到已到货的 22
    auto s2 = broker.poll(1001);
    REQUIRE(s2.has_value());
    CHECK(s2->ref == 22);
    CHECK(s2->reply.text == "B");

    // 23 仍在途
    CHECK_FALSE(broker.poll(1002).has_value());
    CHECK(broker.pending() == 1);
}

TEST_CASE("BYOM 注册表：换表后能力与 outbox 不混搭", "[byom][byom8]") {
    Registry reg;
    auto b1 = std::make_shared<Outbox>();
    reg.bind("cli", b1, caps_of(false, false, false, 100));
    CHECK(reg.client_count() == 1);

    const auto caps1 = reg.caps_of("cli");
    REQUIRE(caps1.has_value());
    CHECK_FALSE(caps1->tools);
    CHECK(caps1->max_context == 100);

    // 重连：新声明 + 新 outbox 一起生效（同一份快照里换）
    auto b2 = std::make_shared<Outbox>();
    reg.bind("cli", b2, caps_of(true, true, true, 32000));
    const auto caps2 = reg.caps_of("cli");
    REQUIRE(caps2.has_value());
    CHECK(caps2->tools);
    CHECK(caps2->max_context == 32000);
    CHECK(reg.find("cli") == b2);   // 旧 outbox 已被替换

    // 未知客户端
    CHECK_FALSE(reg.caps_of("nobody").has_value());
    CHECK(reg.find("nobody") == nullptr);

    reg.unbind("cli");
    CHECK(reg.client_count() == 0);
    CHECK(reg.find("cli") == nullptr);
}

TEST_CASE("BYOM 隐私边界：转发包结构上不含密钥", "[byom][byom9]") {
    // 运行期证据：Outbound 的全部字段都只是"要什么"，没有任何"怎么连"。
    Registry reg;
    auto box = std::make_shared<Outbox>();
    reg.bind("cli", box, caps_of(false, false, false, 0));
    Broker broker(reg);
    REQUIRE(broker.open(31, route_of("cli"), "claude-x", "（用户）在吗", 64, 5000, 0) ==
            Broker::Open::Ok);

    auto got = broker.take_outbound("cli", 1);
    REQUIRE(got.size() == 1);
    CHECK(got[0].request_ref == 31);
    CHECK(got[0].model_id == "claude-x");
    CHECK(got[0].prompt == "（用户）在吗");
    CHECK(got[0].max_tokens == 64);
}

TEST_CASE("BYOM 回归：反复 bind 不丢条目（CAS 循环内 move 的防线）", "[byom][byom10]") {
    // FIX-1 回归：bind 曾在 CAS 循环内 move 实参，并发重试时会插入空 key/空 outbox。
    // 现在参数是按值传入、循环内从原值复制——反复 bind 每一轮都必须是完整条目。
    Registry reg;
    for (int i = 0; i < 200; ++i) {
        const std::string id = "cli-" + std::to_string(i);
        reg.bind(id, std::make_shared<Outbox>(), caps_of(false, false, false, 4096));
    }
    CHECK(reg.client_count() == 200);
    for (int i = 0; i < 200; ++i) {
        const std::string id = "cli-" + std::to_string(i);
        CHECK(reg.find(id) != nullptr);
        CHECK(reg.caps_of(id).has_value());
    }
    // 同名重连（insert_or_assign）仍只占一个条目
    reg.bind("cli-0", std::make_shared<Outbox>(), caps_of(true, false, false, 8192));
    CHECK(reg.client_count() == 200);
    CHECK(reg.caps_of("cli-0")->max_context == 8192);
}
