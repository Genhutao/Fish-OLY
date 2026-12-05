// P01 准入管线对象化（docs/04-engineering.md M2-5 / 提案 §4.3 P01）。
// 三条结构性保证：
//   ① 固定顺序：乱序/跳阶段/重复注册一律失败（顺序不是装配方的自由）；
//   ② fail-closed：缺任一阶段 → 整条拒绝（不会"少一道闸"悄悄放行）；
//   ③ 拒绝恰一次：只有首个失败阶段写归因，下游不覆盖上游，后续阶段不执行。
#include <oly/session/admission.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace oly;
using namespace oly::session;

namespace {

StageFn ok_stage() {
    return [](AdmissionCtx&) { return true; };
}

StageFn deny_stage(const StageId self, const std::string& reason) {
    return [self, reason](AdmissionCtx& c) {
        c.denied = true;
        c.denied_at = self;
        c.denial_reason = reason;
        return false;
    };
}

void add_all_ok(AdmissionPipeline& p, std::vector<StageId>* seen = nullptr) {
    for (std::size_t i = 0; i < kStageCount; ++i) {
        const auto id = static_cast<StageId>(i);
        REQUIRE(p.add(id, [id, seen](AdmissionCtx&) {
            if (seen != nullptr) seen->push_back(id);
            return true;
        }));
    }
}

}   // namespace

TEST_CASE("P01 固定顺序：乱序、跳阶段、重复注册都失败", "[session][p01]") {
    AdmissionPipeline p;
    REQUIRE(p.add(StageId::Idempotency, ok_stage()));
    // 跳过 Permission 直接注册 Envelope → 拒绝（顺序是结构性的）
    REQUIRE_FALSE(p.add(StageId::Envelope, ok_stage()));
    REQUIRE(p.add(StageId::Permission, ok_stage()));
    // 重复注册同一阶段 → 拒绝
    REQUIRE_FALSE(p.add(StageId::Permission, ok_stage()));
    REQUIRE_FALSE(p.add(StageId::Idempotency, ok_stage()));
    REQUIRE(p.add(StageId::QuotaLease, ok_stage()));
}

TEST_CASE("P01 缺阶段 fail-closed：宁可全拒，也不少一道闸", "[session][p01]") {
    AdmissionPipeline p;
    REQUIRE(p.add(StageId::Idempotency, ok_stage()));
    REQUIRE(p.add(StageId::Permission, ok_stage()));
    REQUIRE_FALSE(p.complete());
    AdmissionCtx ctx;
    REQUIRE_FALSE(p.run(ctx));
    REQUIRE(ctx.denied);
    REQUIRE(ctx.denied_at == StageId::QuotaLease);   // 缺失点即归因
    REQUIRE(ctx.denial_reason == "admission:missing_stage");
    // 只跑到缺失点为止：缺失之后的阶段不执行
    REQUIRE(p.trail() == std::vector<StageId>{StageId::Idempotency, StageId::Permission});
}

TEST_CASE("P01 拒绝恰一次：首个失败阶段定归因，后续阶段不执行", "[session][p01]") {
    AdmissionPipeline p;
    std::vector<StageId> seen;
    REQUIRE(p.add(StageId::Idempotency, [&seen](AdmissionCtx&) {
        seen.push_back(StageId::Idempotency);
        return true;
    }));
    REQUIRE(p.add(StageId::Permission, deny_stage(StageId::Permission, "not a member")));
    for (std::size_t i = 2; i < kStageCount; ++i) {
        const auto id = static_cast<StageId>(i);
        REQUIRE(p.add(id, [&seen](AdmissionCtx&) {
            seen.push_back(StageId::Count);   // 走到这里就说明短路失效
            return true;
        }));
    }
    AdmissionCtx ctx;
    REQUIRE_FALSE(p.run(ctx));
    REQUIRE(ctx.denied_at == StageId::Permission);
    REQUIRE(ctx.denial_reason == "not a member");
    REQUIRE(p.trail() == std::vector<StageId>{StageId::Idempotency, StageId::Permission});
    REQUIRE(seen == std::vector<StageId>{StageId::Idempotency});   // 下游一次都没跑
}

TEST_CASE("P01 下游不覆盖上游：后到阶段写的归因被忽略", "[session][p01]") {
    AdmissionPipeline p;
    REQUIRE(p.add(StageId::Idempotency, ok_stage()));
    REQUIRE(p.add(StageId::Permission, [](AdmissionCtx& c) {
        c.denied = true;
        c.denied_at = StageId::Permission;
        c.denial_reason = "upstream";
        return false;
    }));
    // 补全其余阶段（即使它们会写归因，也轮不到执行）
    REQUIRE(p.add(StageId::QuotaLease, deny_stage(StageId::QuotaLease, "downstream")));
    for (std::size_t i = 3; i < kStageCount; ++i) {
        REQUIRE(p.add(static_cast<StageId>(i), ok_stage()));
    }
    AdmissionCtx ctx;
    REQUIRE_FALSE(p.run(ctx));
    REQUIRE(ctx.denied_at == StageId::Permission);
    REQUIRE(ctx.denial_reason == "upstream");
}

TEST_CASE("P01 全通过：七阶段各执行一次，产出透传", "[session][p01]") {
    AdmissionPipeline p;
    std::vector<StageId> seen;
    add_all_ok(p, &seen);
    REQUIRE(p.complete());

    // Apply 阶段写产出
    AdmissionPipeline p2;
    add_all_ok(p2);
    AdmissionCtx ctx;
    ctx.config_id = ContentId{};
    REQUIRE(p2.run(ctx));
    REQUIRE(p2.trail().size() == kStageCount);
    REQUIRE(ctx.denied_at == StageId::Count);
    REQUIRE_FALSE(ctx.denied);
}

TEST_CASE("P01 run 幂等：重复执行重算轨迹，不残留上次的归因", "[session][p01]") {
    AdmissionPipeline p;
    add_all_ok(p);
    AdmissionCtx ctx;
    ctx.denied = true;
    ctx.denied_at = StageId::Permission;   // 脏输入
    ctx.denial_reason = "stale";
    REQUIRE(p.run(ctx));
    REQUIRE_FALSE(ctx.denied);
    REQUIRE(ctx.denied_at == StageId::Count);
    REQUIRE(ctx.denial_reason.empty());
}
