// 提示板（06 §3.0）：槽位预算、地板锁死、降级顺序 Memory → Recent → Skills、manifest
#include <oly/session/prompt_board.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>

using namespace oly::session;

namespace {

std::string repeated(const std::string& s, const int n) {
    std::string out;
    for (int i = 0; i < n; ++i) out += s;
    return out;
}

}   // namespace

TEST_CASE("提示板：token 估算启发式", "[session][board]") {
    REQUIRE(estimate_tokens_heuristic("abcd") == 1);       // 4 ASCII → 1
    REQUIRE(estimate_tokens_heuristic("abcdefgh") == 2);
    REQUIRE(estimate_tokens_heuristic("月色未变。") == 8);  // 4 CJK + 句号 → (5*3+1)/2 = 8
    REQUIRE(estimate_tokens_heuristic("") == 0);
}

TEST_CASE("提示板：Identity/Output 地板锁死，超预算不截断", "[session][board]") {
    SlotInput in;
    in.identity = repeated("锚", 100);            // 远超 Identity 槽位预算
    in.output = repeated("约", 100);
    in.canon = "规则。";
    const auto b = assemble_board(100, in);       // 总预算 80，Identity 槽仅 ~9

    const auto est = estimate_tokens_heuristic(in.identity);
    REQUIRE(b.slots[static_cast<std::size_t>(Slot::Identity)] == in.identity);   // 逐字节完整
    REQUIRE(b.manifest.used[static_cast<std::size_t>(Slot::Identity)] == est);
    REQUIRE_FALSE(b.manifest.truncated[static_cast<std::size_t>(Slot::Identity)]);
    REQUIRE_FALSE(b.manifest.truncated[static_cast<std::size_t>(Slot::Output)]);
    REQUIRE(b.manifest.total > b.manifest.budget);   // 地板不可截 → 总量如实超支
}

TEST_CASE("提示板：降级顺序 Memory → Recent → Skills", "[session][board]") {
    // 记账（含 join 的每条一个 '\n'：f(n) = (3n+1)/2 + (n+3)/4 个 token）
    // 固定槽 52 tok（A=1 + 规×20=30 + 态×13=20 + O=1）
    SlotInput in;
    in.identity = "A";
    in.canon = repeated("规", 20);   // 超槽位预算：M0 只标记不截（地板/高优不动）
    in.state = repeated("态", 13);
    in.output = "O";
    for (int i = 0; i < 10; ++i) in.memory.emplace_back(1.0f - i * 0.1f, "记");
    for (int i = 0; i < 10; ++i) in.recent.push_back("话");
    for (int i = 0; i < 10; ++i) in.skills.emplace_back(1, "技");

    const auto count_lines = [](const std::string& s) {
        return static_cast<std::size_t>(std::count(s.begin(), s.end(), '\n'));
    };

    // ctx=100 → 预算 80：初始贪心 mem10/rec8/skl3（52+18+14+6=90）
    // → 逐条丢 Memory 至 n=4（52+7+14+6=79 ≤ 80）→ Recent/Skills 未动
    const auto b = assemble_board(100, in);
    REQUIRE(count_lines(b.slots[static_cast<std::size_t>(Slot::Memory)]) == 4);
    REQUIRE(count_lines(b.slots[static_cast<std::size_t>(Slot::Recent)]) == 8);
    REQUIRE(count_lines(b.slots[static_cast<std::size_t>(Slot::Skills)]) == 3);
    REQUIRE(b.manifest.truncated[static_cast<std::size_t>(Slot::Memory)]);
    REQUIRE_FALSE(b.manifest.truncated[static_cast<std::size_t>(Slot::Recent)]);
    REQUIRE_FALSE(b.manifest.truncated[static_cast<std::size_t>(Slot::Skills)]);
    REQUIRE(b.manifest.truncated[static_cast<std::size_t>(Slot::Canon)]);   // 超支仅标记
    REQUIRE(b.manifest.total == 79);
    REQUIRE(b.manifest.budget == 80);

    // ctx=40 → 预算 32：Memory 清空 → Recent 清空 → Skills 清空 → 只剩固定槽
    const auto b2 = assemble_board(40, in);
    REQUIRE(b2.slots[static_cast<std::size_t>(Slot::Memory)].empty());
    REQUIRE(b2.slots[static_cast<std::size_t>(Slot::Recent)].empty());
    REQUIRE(b2.slots[static_cast<std::size_t>(Slot::Skills)].empty());
    REQUIRE(b2.manifest.truncated[static_cast<std::size_t>(Slot::Skills)]);

    // 大上下文：什么都不丢
    const auto b3 = assemble_board(100000, in);
    REQUIRE(count_lines(b3.slots[static_cast<std::size_t>(Slot::Memory)]) == 10);
    REQUIRE_FALSE(b3.manifest.truncated[static_cast<std::size_t>(Slot::Memory)]);
}

TEST_CASE("提示板：槽内预算按分数/优先级取舍", "[session][board]") {
    SlotInput in;
    in.output = "O";
    // 分数降序：预算只装 2 条时留下的是高分的两条
    in.memory.emplace_back(0.1f, "低分条目xxxxxxxxxxxxxxxxxxxx");
    in.memory.emplace_back(0.9f, "高分一");
    in.memory.emplace_back(0.5f, "高分二");
    const auto b = assemble_board(1000, in);   // Memory 槽 ≈ 0.25×0.8×1000 = 200 tok，绰绰有余
    REQUIRE_FALSE(b.slots[static_cast<std::size_t>(Slot::Memory)].empty());

    // 用极小预算逼出分数序截断：低分条目先出局
    SlotInput in2;
    in2.output = "O";
    in2.memory.emplace_back(0.1f, repeated("长", 200));
    in2.memory.emplace_back(0.9f, repeated("短", 4));
    const auto b2 = assemble_board(30, in2);
    const auto& mem = b2.slots[static_cast<std::size_t>(Slot::Memory)];
    REQUIRE(mem.find("短") != std::string::npos);      // 高分保留
    REQUIRE(mem.find("长长长长长长") == std::string::npos);   // 低分被截
}

TEST_CASE("提示板：确定性 + 渲染槽序", "[session][board]") {
    SlotInput in;
    in.identity = "名字：千鹤";
    in.canon = "月下庭院。";
    in.recent.push_back("先前一句。");
    in.output = "一句中文。";
    const auto a = assemble_board(512, in);
    const auto b = assemble_board(512, in);
    REQUIRE(a.manifest.total == b.manifest.total);
    for (std::size_t i = 0; i < kSlotCount; ++i) REQUIRE(a.slots[i] == b.slots[i]);

    const auto text = render_prompt(a);
    const auto pos_id = text.find("[Identity]");
    const auto pos_canon = text.find("[Canon]");
    const auto pos_out = text.find("[Output]");
    REQUIRE(pos_id != std::string::npos);
    REQUIRE(pos_canon != std::string::npos);
    REQUIRE(pos_out != std::string::npos);
    REQUIRE(pos_id < pos_canon);
    REQUIRE(pos_canon < pos_out);
}

// ── P04 轮级装配（docs/04-engineering.md M2-4）：三不变量 ──────────────────────────
TEST_CASE("P04 ① 地板槽 token 不降：任何预算下 used 恒等输入全量", "[session][board][p04]") {
    SlotInput in;
    in.identity = repeated("锚", 120);
    in.output = repeated("约", 90);
    in.canon = "规则。";

    // 预算从"远不够"到"充裕"：地板槽的用量与截断标记都不随预算变化
    const auto full_id = estimate_tokens_heuristic(in.identity);
    const auto full_out = estimate_tokens_heuristic(in.output);
    for (const std::size_t ctx : {std::size_t{10}, std::size_t{100}, std::size_t{100000}}) {
        const auto b = assemble_board(ctx, in);
        REQUIRE(b.manifest.used[static_cast<std::size_t>(Slot::Identity)] == full_id);
        REQUIRE(b.manifest.used[static_cast<std::size_t>(Slot::Output)] == full_out);
        REQUIRE_FALSE(b.manifest.truncated[static_cast<std::size_t>(Slot::Identity)]);
        REQUIRE_FALSE(b.manifest.truncated[static_cast<std::size_t>(Slot::Output)]);
    }
    // 超小预算：地板不可截 → 总量如实超支（"降级不许动地板"的可证伪形态）
    const auto tiny = assemble_board(10, in);
    REQUIRE(tiny.manifest.total > tiny.manifest.budget);
}

TEST_CASE("P04 ②③ 工具成对 + 当前轮保留（超预算也不丢）", "[session][board][p04]") {
    SlotInput in;
    in.identity = "A";
    in.output = "O";
    // 轮 0：普通历史；轮 1：工具调用/结果对；轮 2：当前轮
    RecentRound r0;
    r0.index = 0;
    r0.items.push_back({.text = "旧问"});
    r0.items.push_back({.text = "旧答"});
    RecentRound r1;
    r1.index = 1;
    r1.items.push_back({.text = "查询天气", .tool_call = true});
    r1.items.push_back({.text = "晴", .tool_result = true});
    RecentRound r2;
    r2.index = 2;   // 当前轮
    r2.items.push_back({.text = "当前问"});
    in.rounds = {r0, r1, r2};

    const auto b = assemble_board(40, in);   // 总预算 32；Recent 槽 ≈ 7 token
    const auto& rec = b.slots[static_cast<std::size_t>(Slot::Recent)];

    // ③ 当前轮保留：用户刚说的话不许因降级消失
    REQUIRE(rec.find("当前问") != std::string::npos);
    // ② 工具成对：结果装得下、调用装不下时，调用被闭包一起带入（不留孤儿结果）
    REQUIRE(rec.find("查询天气") != std::string::npos);
    REQUIRE(rec.find("晴") != std::string::npos);
    // 最旧的历史轮先出局（"丢最旧"）
    REQUIRE(rec.find("旧问") == std::string::npos);
    REQUIRE(rec.find("旧答") == std::string::npos);
    // 不变量优先于软预算：超支如实标记，而不是悄悄丢当前轮
    REQUIRE(b.manifest.truncated[static_cast<std::size_t>(Slot::Recent)]);
    // 时间正序：调用在结果之前、结果在当前轮之前
    REQUIRE(rec.find("查询天气") < rec.find("晴"));
    REQUIRE(rec.find("晴") < rec.find("当前问"));
}

TEST_CASE("P04 ② 负向：整对装不下则整对一起丢（不得只留调用）", "[session][board][p04]") {
    SlotInput in;
    in.output = "O";
    RecentRound r0;
    r0.index = 0;
    r0.items.push_back({.text = std::string{"调用"} + std::string(40, 'x'), .tool_call = true});
    r0.items.push_back({.text = "结果一", .tool_result = true});
    RecentRound r1;
    r1.index = 1;   // 当前轮
    r1.items.push_back({.text = "当前问"});
    in.rounds = {r0, r1};

    const auto b = assemble_board(40, in);
    const auto& rec = b.slots[static_cast<std::size_t>(Slot::Recent)];
    REQUIRE(rec.find("当前问") != std::string::npos);
    // 调用本身超出预算 → 对与结果一并出局（不存在"调用留着、结果没了"的形态）
    REQUIRE(rec.find("xxxx") == std::string::npos);
    REQUIRE(rec.find("结果一") == std::string::npos);
}

TEST_CASE("P04 平铺兼容路径：超预算丢最旧、保留最新后缀", "[session][board][p04]") {
    SlotInput in;
    in.output = "O";
    for (int i = 0; i < 12; ++i) in.recent.push_back("第" + std::to_string(i) + "句");
    const auto b = assemble_board(40, in);   // Recent 槽 ≈ 7 token
    const auto& rec = b.slots[static_cast<std::size_t>(Slot::Recent)];
    REQUIRE(rec.find("第11句") != std::string::npos);   // 最新一句必在
    REQUIRE(rec.find("第0句") == std::string::npos);    // 最旧先出局
}

// ── P34 pre_turn（docs/04-engineering.md M2-4）────────────────────────────────────
// Memory 槽从 system 段移入消息流：紧贴**最后一条用户发言**之前。
// 三断言：① 位置正确（在 [Recent] 之后、最后一条用户发言之前）；
//         ② 预算记账不变（仍记在 Memory 槽上，不是白送）；
//         ③ 无用户发言可挂 → 退化到 Recent 之后并如实标记 degraded。

TEST_CASE("P34 pre_turn：Memory 紧贴最后一条用户发言之前", "[session][board][p34]") {
    SlotInput in;
    in.identity = "你是阿绫。";
    in.output = "只输出对白。";
    in.memory = {{0.9f, "你喜欢安静的地方"}, {0.5f, "你在雨天容易低落"}};
    RecentRound r0;
    r0.index = 0;
    r0.items.push_back({.text = "昨天去哪了", .user_turn = true});
    r0.items.push_back({.text = "在湖边坐了一下午"});
    RecentRound r1;
    r1.index = 1;
    r1.items.push_back({.text = "今天呢", .user_turn = true});
    in.rounds = {r0, r1};
    in.memory_pre_turn = true;

    const auto b = assemble_board(4000, in);
    REQUIRE(b.manifest.memory_pre_turn);
    REQUIRE_FALSE(b.manifest.pre_turn_degraded);
    // ② 预算仍记在 Memory 槽（不是移出 system 段就不算成本）
    REQUIRE(b.manifest.used[static_cast<std::size_t>(Slot::Memory)] > 0);
    REQUIRE(b.slots[static_cast<std::size_t>(Slot::Memory)].empty());

    const auto text = render_prompt(b);
    // ① 位置：最后一条用户发言之前，且在 [Recent] 之内（不是 system 段）
    const auto mem = text.find("[Memory]");
    const auto recent_hdr = text.find("[Recent]");
    const auto last_user = text.rfind("今天呢");
    REQUIRE(mem != std::string::npos);
    REQUIRE(recent_hdr != std::string::npos);
    REQUIRE(recent_hdr < mem);
    REQUIRE(mem < last_user);
    REQUIRE(text.find("在湖边坐了一下午") < mem);   // 更早的轮仍在 Memory 之前
}

TEST_CASE("P34 pre_turn：无用户发言 → 退化到 Recent 之后并标记", "[session][board][p34]") {
    SlotInput in;
    in.output = "O";
    in.memory = {{0.9f, "你喜欢安静的地方"}};
    RecentRound r0;
    r0.index = 0;
    r0.items.push_back({.text = "角色自述一"});
    in.rounds = {r0};
    in.memory_pre_turn = true;

    const auto b = assemble_board(4000, in);
    REQUIRE(b.manifest.memory_pre_turn);
    REQUIRE(b.manifest.pre_turn_degraded);
    const auto text = render_prompt(b);
    REQUIRE(text.find("[Memory]") != std::string::npos);
    REQUIRE(text.find("角色自述一") < text.find("[Memory]"));
}

TEST_CASE("P34 pre_turn 默认关闭：渲染与旧形态逐字节一致", "[session][board][p34]") {
    SlotInput in;
    in.identity = "你是阿绫。";
    in.output = "O";
    in.memory = {{0.9f, "你喜欢安静的地方"}};
    RecentRound r0;
    r0.index = 0;
    r0.items.push_back({.text = "今天呢", .user_turn = true});
    in.rounds = {r0};

    const auto b = assemble_board(4000, in);   // memory_pre_turn 默认 false
    REQUIRE_FALSE(b.manifest.memory_pre_turn);
    const auto text = render_prompt(b);
    REQUIRE(text ==
            "[Identity]\n你是阿绫。\n[Memory]\n你喜欢安静的地方\n\n[Recent]\n今天呢\n\n[Output]\nO\n");
}
