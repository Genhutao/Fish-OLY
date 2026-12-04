// 网关能力热调（L6）：车道深度可配 + COW 不重置未改字段。
//
// 修的是一个**旧实现引入的静默回滚**：`apply_gateway_caps` 每次 `make_shared<
// CompiledConfig>()` 只填 max_inflight/max_switch，lane_depth 与 breaker 回落默认值。
// 装配期若用了非默认车道深度，一次 PATCH 就把它悄悄打回 64/32/128/256——
// 运维改了一个旋钮，另一个被改了。
//
// 判据（可证伪）：
//   ① 装配期非默认 lane_depth 能读回（配置真的生效）；
//   ② 只改 max_inflight → lane_depth 逐位不变（旧实现在此必红）；
//   ③ 改车道 → 其它字段不变；
//   ④ 越界（0 车道 / 超上界 / inflight=0 / switch>64）整体拒绝，且 revision 不动、
//      所有值不变（"坏补丁整体拒绝"是既有纪律，不能只在文档里）。
#include <oly/api/server.hpp>
#include <oly/core/ulid.hpp>
#include <oly/domain/domain.hpp>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <filesystem>
#include <string>
#include <vector>

using namespace oly;

namespace {

domain::PrincipalId pid_of(std::string_view s) {
    return domain::PrincipalId::from_string(s).value();
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
        : path(std::filesystem::temp_directory_path() /
               ("oly-gwcaps-" + tag + "-" + UlidFactory{}.next().str())) {}
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}   // namespace

TEST_CASE("网关能力热调：COW 保留未改字段，越界整体拒绝", "[unit][api][config]") {
    const TempDir dir("cow");

    api::ServerConfig cfg;
    cfg.port = 0;
    cfg.store_root = dir.path / "seg";
    cfg.snapshot_root = dir.path / "snap";
    cfg.session_loops = 1;
    cfg.tick_period_ms = 50;
    cfg.platform_owner = pid_of("01ARZ3NDEKTSV4RRFFQ69G5FAV");
    // 装配期用**非默认**车道深度：默认值 64/32/128/256 会让"被重置"看不出来
    // （重置成同一个值 = 仍是绿的）。这是本用例能证伪的前提。
    cfg.gw_lane_depth = {7, 8, 9, 10};
    cfg.gw_max_inflight = 100;
    cfg.gw_max_switch = 3;
    // 熔断阈值也用非默认值（默认 16/0.5/30000 同样会让"被重置"看不出来）
    cfg.gw_breaker_window = 24;
    cfg.gw_breaker_fail_ratio = 0.25;
    cfg.gw_breaker_cooldown_ms = 5000;

    auto srv = api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    const std::array<std::size_t, 4> kLanes{7, 8, 9, 10};
    // ① 装配期配置真的生效
    REQUIRE(s.gw_lane_depth() == kLanes);
    REQUIRE(s.gw_max_inflight() == 100);
    REQUIRE(s.gw_max_switch() == 3);
    REQUIRE(s.gw_breaker().window == 24);
    REQUIRE(s.gw_breaker().fail_ratio == Catch::Approx(0.25));
    REQUIRE(s.gw_breaker().cooldown_ms == 5000);

    const auto rev0 = s.config_revision();
    // ② 只改在途上限：车道深度与熔断阈值必须逐位不变
    //    （旧实现在此红：被重置成 64/32/128/256 + 16/0.5/30000）
    REQUIRE(s.apply_gateway_caps(200, 3).has_value());
    REQUIRE(s.gw_max_inflight() == 200);
    REQUIRE(s.gw_lane_depth() == kLanes);
    REQUIRE(s.gw_breaker().window == 24);
    REQUIRE(s.gw_breaker().fail_ratio == Catch::Approx(0.25));
    REQUIRE(s.gw_breaker().cooldown_ms == 5000);
    REQUIRE(s.config_revision() == rev0 + 1);

    // ③ 熔断补丁：只改出现的字段（其余保持当前值）
    {
        api::Server::GatewayCapsPatch p;
        p.breaker_window = 32;
        REQUIRE(s.apply_gateway_caps(p).has_value());
        REQUIRE(s.gw_breaker().window == 32);
        REQUIRE(s.gw_breaker().fail_ratio == Catch::Approx(0.25));   // 未提及 → 不变
        REQUIRE(s.gw_breaker().cooldown_ms == 5000);
        REQUIRE(s.gw_max_inflight() == 200);
        REQUIRE(s.gw_lane_depth() == kLanes);
    }

    // ④ 改车道：其它字段不动
    REQUIRE(s.apply_gateway_caps(200, 3, std::array<std::size_t, 4>{1, 2, 3, 4}).has_value());
    REQUIRE(s.gw_lane_depth() == std::array<std::size_t, 4>{1, 2, 3, 4});
    REQUIRE(s.gw_max_inflight() == 200);
    REQUIRE(s.gw_max_switch() == 3);
    REQUIRE(s.gw_breaker().window == 32);

    // ⑤ 边界值合法：fail_ratio = 0（永不熔断）与 1（全失败才熔断）
    for (const double r : {0.0, 1.0}) {
        api::Server::GatewayCapsPatch p;
        p.breaker_fail_ratio = r;
        REQUIRE(s.apply_gateway_caps(p).has_value());
        REQUIRE(s.gw_breaker().fail_ratio == Catch::Approx(r));
    }
    {   // 恢复一个中间值，供后续越界断言对比"没被改动"
        api::Server::GatewayCapsPatch p;
        p.breaker_fail_ratio = 0.5;
        REQUIRE(s.apply_gateway_caps(p).has_value());
    }

    // ⑥ 坏补丁整体拒绝：值不变、revision 不动
    const auto rev1 = s.config_revision();
    REQUIRE_FALSE(s.apply_gateway_caps(200, 3, std::array<std::size_t, 4>{0, 2, 3, 4}).has_value());
    REQUIRE_FALSE(s.apply_gateway_caps(200, 3,
                                       std::array<std::size_t, 4>{1, 2, 3, (1u << 20) + 1})
                      .has_value());
    REQUIRE_FALSE(s.apply_gateway_caps(0, 3).has_value());
    REQUIRE_FALSE(s.apply_gateway_caps(200, 65).has_value());
    {
        api::Server::GatewayCapsPatch p;
        p.breaker_window = 0;   // 0 样本 = 无法判定失败率
        REQUIRE_FALSE(s.apply_gateway_caps(p).has_value());
        p = {};
        p.breaker_window = 4097;
        REQUIRE_FALSE(s.apply_gateway_caps(p).has_value());
        p = {};
        p.breaker_fail_ratio = -0.01;
        REQUIRE_FALSE(s.apply_gateway_caps(p).has_value());
        p = {};
        p.breaker_fail_ratio = 1.01;
        REQUIRE_FALSE(s.apply_gateway_caps(p).has_value());
        p = {};
        p.breaker_cooldown_ms = 600'001;
        REQUIRE_FALSE(s.apply_gateway_caps(p).has_value());
    }
    REQUIRE(s.config_revision() == rev1);
    REQUIRE(s.gw_lane_depth() == std::array<std::size_t, 4>{1, 2, 3, 4});
    REQUIRE(s.gw_max_inflight() == 200);
    REQUIRE(s.gw_max_switch() == 3);
    REQUIRE(s.gw_breaker().window == 32);
    REQUIRE(s.gw_breaker().fail_ratio == Catch::Approx(0.5));
    REQUIRE(s.gw_breaker().cooldown_ms == 5000);
}
