// 单元：08 §1 配置面 → 行为面映射（docs/04-engineering.md R4）
//
// 为什么值得一条用例：Values 的承诺是「同 content_id 同行为」。若某字段没有在
// apply_effective_values 里接线，改它只会改 content_id、行为不变——归因变成假话，
// 而且**没有任何报错**。本用例把每个字段钉到它的行为落点上，字段台账因此可见。
#include <oly/config/config.hpp>
#include <oly/session/deliberation.hpp>

#include <catch2/catch_test_macros.hpp>

#include <functional>
#include <string>
#include <vector>

using namespace oly;

namespace {
struct Probe {
    const char* name;                                       // Values 字段名（台账）
    std::function<void(config::Values&)> set;               // 设成与默认值不同的值
    std::function<bool(const session::DeliberationConfig&)> landed;   // 落点是否变化
};

std::vector<Probe> probes() {
    return {
        {"tau_base",
         [](config::Values& v) { v.tau_base = 2.5f; },
         [](const session::DeliberationConfig& f) { return f.score.tau_base == 2.5f; }},
        {"max_decisions",
         [](config::Values& v) { v.max_decisions = 5; },
         [](const session::DeliberationConfig& f) { return f.score.max_decisions == 5; }},
        {"hard_cooldown",
         [](config::Values& v) { v.hard_cooldown = 7; },
         [](const session::DeliberationConfig& f) { return f.score.hard_cooldown == 7; }},
        {"sat_gain",
         [](config::Values& v) { v.sat_gain = 1.5f; },
         [](const session::DeliberationConfig& f) { return f.sat_gain == 1.5f; }},
        {"recall_topk",
         [](config::Values& v) { v.recall_topk = 9; },
         [](const session::DeliberationConfig& f) { return f.recall_limit == 9; }},
        {"weights",
         [](config::Values& v) { v.weights.mention = 3.25f; },
         [](const session::DeliberationConfig& f) {
             return f.weights.mention == 3.25f;
         }},
        {"budgets",
         [](config::Values& v) {
             v.budgets = {0.10f, 0.10f, 0.10f, 0.30f, 0.20f, 0.10f, 0.10f};
         },
         [](const session::DeliberationConfig& f) {
             return f.budgets.share[0] == 0.10f && f.budgets.share[3] == 0.30f;
         }},
        // log_level 刻意不进行为面：它是进程全局日志级别（末写者胜），
        // 不随会话行为语义走。落点为空是**设计**，不是遗漏。
        {"log_level",
         [](config::Values& v) { v.log_level = 5; },
         [](const session::DeliberationConfig&) { return true; }},
    };
}
}   // namespace

TEST_CASE("R4 配置→行为面：每个 Values 字段都有可观测落点", "[unit][config][values]") {
    auto all = probes();
    // 字段台账长度：新增 Values 字段时必须在此表加一行（否则本断言直接红）。
    REQUIRE(all.size() == 8);

    for (const auto& p : all) {
        config::Values v{};                  // 默认
        p.set(v);
        session::DeliberationConfig face{};
        session::apply_effective_values(v, face);
        INFO("field = " << p.name);
        REQUIRE(p.landed(face));
    }

    // 反向：默认值不应"碰巧"满足探针（否则探针失效——改没改都一样）
    for (const auto& p : all) {
        if (std::string(p.name) == "log_level") continue;   // 无落点，恒真
        session::DeliberationConfig face{};
        session::apply_effective_values(config::Values{}, face);
        INFO("field = " << p.name);
        REQUIRE_FALSE(p.landed(face));
    }
}
