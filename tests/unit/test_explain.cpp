// 单元：命令解释折叠器（C2）——按 command_id 聚合事件并解码归因。
//
// 判据（可证伪）：
//   ① 三类事件都能解出（decision / presence / denial），数值逐字段对齐编码顺序；
//   ② 追加字段缺失的旧事件必须标 has_outcome_fields=false，**不得**把缺失读成
//      "error_class=0 成功"（那是编造）；
//   ③ 同一批里其它命令的事件不得混入（解释的单位是命令，不是流）。
#include <oly/codec/codec.hpp>
#include <oly/core/id.hpp>
#include <oly/core/ulid.hpp>
#include <oly/session/explain.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace oly;

namespace {

events::EventEnvelope mk(const CommandId& cid, const uint64_t seq, std::string type,
                         std::vector<std::byte> payload) {
    events::EventEnvelope e;
    e.stream = events::StreamRef{events::StreamKind::Session, cid.bytes()};
    e.seq = seq;
    e.tick = seq * 2;
    e.kind = events::EventKind::Fact;
    e.command = cid;
    e.type = std::move(type);
    e.payload_bin = std::move(payload);
    return e;
}

CommandId cid_of(const char* s) {
    return CommandId::from_string(s).value();
}

uint32_t q4(const float v) { return static_cast<uint32_t>(v * 10000.0f); }

// 与写端 session_runtime.cpp 的编码顺序严格一致（前 9 字段 + 追加 5 字段 + 来源 3 字段）。
// with_source_fields 默认关闭：保留"只有五态字段的旧事件"这一形态用于反向验证。
std::vector<std::byte> decision_payload(const bool with_outcome_fields,
                                        const bool with_source_fields = false) {
    codec::Encoder p;
    p.ulid(PrincipalId::from_string("01ARZ3NDEKTSV4RRFFQ69G5FBW").value().bytes());
    p.text("fake-model-7b");
    p.u8(1);       // speak
    p.u8(0);       // fallback
    p.u32(321);    // tokens_in
    p.u32(64);     // tokens_out
    p.u32(q4(0.75f));
    p.u32(q4(1.25f));
    ContentId cfg;
    cfg.bytes[0] = std::byte{0x2a};
    p.content(cfg.bytes);
    if (with_outcome_fields) {
        p.u8(2);   // error_class（数值透传，不在此处解释枚举）
        p.text("rate_limited");
        p.u32(3);   // switch_count
        p.u64(4242);
        p.content(ContentId{}.bytes);   // artifact_set_hash: nil
    }
    if (with_source_fields) {
        p.u64(998877);   // request_ref
        p.u8(1);         // remote: true = BYOM 客户端执行
        p.u64(42);       // credential_id
    }
    return std::move(p).take();
}

}   // namespace

TEST_CASE("C2 解释：三类事件按 command_id 聚合解码", "[unit][session][explain]") {
    const auto cid = cid_of("01ARZ3NDEKTSV4RRFFQ69G5FAA");
    const auto other = cid_of("01ARZ3NDEKTSV4RRFFQ69G5FBB");

    codec::Encoder pp;
    pp.u8(2);   // solo
    pp.text("被点名");
    pp.u64(99);

    codec::Encoder pd;
    pd.text("quota:lease-denied");

    std::vector<events::EventEnvelope> evs{
        mk(other, 1, "message.appended", {}),   // 别的命令：必须被忽略
        mk(cid, 2, "presence.mode_changed", std::move(pp).take()),
        mk(cid, 3, "cmd.denied", std::move(pd).take()),
        mk(cid, 4, "decision.recorded", decision_payload(true, true)),
    };

    const auto exp = session::explain_command(std::span{evs}, cid);
    REQUIRE(exp.found);
    REQUIRE(exp.timeline.size() == 3);   // 不含 other 的那条
    CHECK(exp.timeline[0].seq == 2);
    CHECK(exp.timeline[0].type == "presence.mode_changed");
    CHECK(exp.timeline[2].seq == 4);

    REQUIRE(exp.has_presence);
    CHECK(exp.presence.mode == 2);
    CHECK(exp.presence.mode_name == "solo");
    CHECK(exp.presence.reason == "被点名");
    CHECK(exp.presence.virtual_tick == 99);

    REQUIRE(exp.has_denial);
    CHECK(exp.denial.reason == "quota:lease-denied");

    REQUIRE(exp.has_decision);
    CHECK(exp.decision.model == "fake-model-7b");
    CHECK(exp.decision.speak);
    CHECK_FALSE(exp.decision.fallback);
    CHECK(exp.decision.tokens_in == 321);
    CHECK(exp.decision.tokens_out == 64);
    CHECK(exp.decision.attention == Catch::Approx(0.75f));
    CHECK(exp.decision.tau == Catch::Approx(1.25f));
    CHECK_FALSE(exp.decision.config_id.is_nil());
    CHECK(exp.decision.has_outcome_fields);
    CHECK(exp.decision.error_class == 2);
    CHECK(exp.decision.error_type == "rate_limited");
    CHECK(exp.decision.switch_count == 3);
    CHECK(exp.decision.virtual_tick == 4242);
    CHECK(exp.decision.artifact_set_hash.is_nil());
    // BYOM / 网关来源归因（第四批尾字段）逐字段解出
    CHECK(exp.decision.has_source_fields);
    CHECK(exp.decision.request_ref == 998877);
    CHECK(exp.decision.remote);
    CHECK(exp.decision.credential_id == 42);
}

TEST_CASE("C2 解释：追加字段缺失的旧事件不得伪造成功态", "[unit][session][explain]") {
    const auto cid = cid_of("01ARZ3NDEKTSV4RRFFQ69G5FAA");
    std::vector<events::EventEnvelope> evs{
        mk(cid, 1, "decision.recorded", decision_payload(false)),
    };
    const auto exp = session::explain_command(std::span{evs}, cid);
    REQUIRE(exp.has_decision);
    // 首版 9 字段仍然可用
    CHECK(exp.decision.tokens_in == 321);
    CHECK(exp.decision.attention == Catch::Approx(0.75f));
    // 追加字段缺失必须显式标注；否则读端会把 error_class=0 当成"成功"
    CHECK_FALSE(exp.decision.has_outcome_fields);
    CHECK(exp.decision.error_type.empty());
    CHECK(exp.decision.switch_count == 0);
}

TEST_CASE("C2 解释：来源尾字段缺失不污染五态、不编造 BYOM 归因", "[unit][session][explain]") {
    const auto cid = cid_of("01ARZ3NDEKTSV4RRFFQ69G5FAA");
    // 形态一：五态齐全、但没有来源尾字段（较早的事件）。
    std::vector<events::EventEnvelope> old_evs{
        mk(cid, 1, "decision.recorded", decision_payload(true, false)),
    };
    const auto old_exp = session::explain_command(std::span{old_evs}, cid);
    REQUIRE(old_exp.has_decision);
    CHECK(old_exp.decision.has_outcome_fields);     // 五态完好
    CHECK_FALSE(old_exp.decision.has_source_fields); // 来源缺失，独立标记
    CHECK(old_exp.decision.request_ref == 0);         // 缺失 = 默认，不编造
    CHECK_FALSE(old_exp.decision.remote);
    CHECK(old_exp.decision.credential_id == 0);
    // 关键回归点：若解码器读完来源字段后才统一判 has_outcome_fields，
    // 来源字段缺失会把本例的五态标记一并带成 false——上面那条断言即证伪。
}

TEST_CASE("C2 解释：损坏载荷宁可缺失，不猜", "[unit][session][explain]") {
    const auto cid = cid_of("01ARZ3NDEKTSV4RRFFQ69G5FAA");
    std::vector<std::byte> broken{std::byte{0x01}, std::byte{0x02}};
    std::vector<events::EventEnvelope> evs{mk(cid, 1, "decision.recorded", std::move(broken))};

    const auto exp = session::explain_command(std::span{evs}, cid);
    CHECK(exp.found);            // 事件确实属于这条命令
    CHECK(exp.timeline.size() == 1);
    CHECK_FALSE(exp.has_decision);   // 但归因解不出来就是没有，不编造
}

TEST_CASE("C2 解释：无匹配命令时 found=false", "[unit][session][explain]") {
    const auto cid = cid_of("01ARZ3NDEKTSV4RRFFQ69G5FAA");
    const auto other = cid_of("01ARZ3NDEKTSV4RRFFQ69G5FBB");
    std::vector<events::EventEnvelope> evs{
        mk(other, 1, "decision.recorded", decision_payload(true)),
    };
    const auto exp = session::explain_command(std::span{evs}, cid);
    CHECK_FALSE(exp.found);
    CHECK(exp.timeline.empty());
    CHECK_FALSE(exp.has_decision);
}
