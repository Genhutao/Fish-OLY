// P15 工具三道闸口（docs/04-engineering.md M2-5 / 提案 §4.3 P15）——A–F 六类场景 + 散文回归。
//   ① 声明闸  ② 格式闸（```tool 围栏内的单个 JSON）  ③ 轮末闸（纯文本即合法结束）
// 验收要点：坏调用零进入命令队列；正文里的"调用样式"永不裁决（逃生口）；
//           连续相同调用第 3 次起丢弃并升级提示；流式切分不改变裁决结果。
#include <oly/tool/tool_gate.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace oly::tool;

namespace {

std::vector<ToolDecl> decls_two() {
    return {ToolDecl{"search", 1, true}, ToolDecl{"write_note", 2, false}};
}

GateResult run(std::vector<ToolDecl> decls, const std::string& text) {
    ToolGate gate(std::move(decls));
    gate.feed(text);
    return gate.finish_turn();
}

GateResult run_chunked(std::vector<ToolDecl> decls, const std::string& text,
                       const std::size_t step) {
    ToolGate gate(std::move(decls));
    for (std::size_t i = 0; i < text.size(); i += step) {
        gate.feed(std::string_view{text}.substr(i, step));
    }
    return gate.finish_turn();
}

}   // namespace

TEST_CASE("P15 A 正常调用：围栏内单个 JSON → 接受", "[tool][p15]") {
    const auto r = run(decls_two(),
                       "我查一下。\n```tool\n{\"name\":\"search\",\"args\":{\"q\":\"月光\"}}\n```\n");
    REQUIRE(r.accepted.size() == 1);
    REQUIRE(r.accepted[0].name == "search");
    REQUIRE(r.accepted[0].args_json == "{\"q\":\"月光\"}");
    REQUIRE(r.dropped.empty());
    REQUIRE_FALSE(r.finished);   // 有待执行调用 → 不是结束
}

TEST_CASE("P15 B 声明闸：未声明的工具名一律拒绝", "[tool][p15]") {
    const auto r = run(decls_two(),
                       "```tool\n{\"name\":\"delete_all\",\"args\":{}}\n```\n");
    REQUIRE(r.accepted.empty());
    REQUIRE(r.dropped.size() == 1);
    REQUIRE(r.dropped[0].reason == DropReason::Undeclared);
    REQUIRE(r.finished);   // 全部被拒 → 视作没有待执行调用
}

TEST_CASE("P15 C 格式闸：非 JSON / 缺 name → BadFormat", "[tool][p15]") {
    for (const std::string body : {"not json at all", "[1,2,3]", "{\"args\":{}}",
                                   "{\"name\":123}"}) {
        const auto r = run(decls_two(), "```tool\n" + body + "\n```\n");
        REQUIRE(r.accepted.empty());
        REQUIRE(r.dropped.size() == 1);
        REQUIRE(r.dropped[0].reason == DropReason::BadFormat);
    }
}

TEST_CASE("P15 D 正文逃生口：非 tool 围栏与散文里的调用样式都不裁决", "[tool][p15]") {
    // ```json 块 = 正文（模型在演示格式）
    {
        const auto r = run(decls_two(), "示例如下：\n```json\n{\"name\":\"search\"}\n```\n");
        REQUIRE(r.accepted.empty());
        REQUIRE(r.dropped.empty());   // 不产生调用，也不算坏调用
        REQUIRE(r.finished);
    }
    // 裸 JSON 与函数式散文调用
    {
        const auto r = run(decls_two(),
                           "我本想 search({\"q\":\"月\"})，但算了。{\"name\":\"search\"}\n");
        REQUIRE(r.accepted.empty());
        REQUIRE(r.dropped.empty());
        REQUIRE(r.finished);
    }
    // 多个非 tool 围栏 + 一个真调用：只裁决真调用
    {
        const auto r = run(decls_two(),
                           "```cpp\nint x = 0;\n```\n中间。\n```tool\n{\"name\":\"search\","
                           "\"args\":{\"q\":\"a\"}}\n```\n```text\n结尾\n```\n");
        REQUIRE(r.accepted.size() == 1);
        REQUIRE(r.dropped.empty());
    }
}

TEST_CASE("P15 E 重复闸：连续相同调用第 3 次起丢弃并升级提示", "[tool][p15]") {
    const std::string one = "```tool\n{\"name\":\"search\",\"args\":{\"q\":\"a\"}}\n```\n";
    const auto r = run(decls_two(), one + one + one);
    REQUIRE(r.accepted.size() == 2);           // 前两次照常执行
    REQUIRE(r.dropped.size() == 1);
    REQUIRE(r.dropped[0].reason == DropReason::Duplicate);
    REQUIRE(r.dropped[0].call.name == "search");
    REQUIRE(r.escalate);                       // 触发纠偏提示（由调用方注入）

    // 间隔出现（非连续）→ 不触发：偶发重试是正常行为
    const std::string other = "```tool\n{\"name\":\"write_note\",\"args\":{\"t\":\"b\"}}\n```\n";
    const auto r2 = run(decls_two(), one + other + one + other + one);
    REQUIRE(r2.dropped.empty());
    REQUIRE_FALSE(r2.escalate);
    REQUIRE(r2.accepted.size() == 5);
}

TEST_CASE("P15 F 轮末闸：未闭合判 Incomplete，纯文本即合法结束", "[tool][p15]") {
    {
        const auto r = run(decls_two(), "```tool\n{\"name\":\"search\",\"args\":{\"q\":\"a\"}}\n");
        REQUIRE(r.accepted.empty());
        REQUIRE(r.dropped.size() == 1);
        REQUIRE(r.dropped[0].reason == DropReason::Incomplete);
        REQUIRE(r.finished);
    }
    {
        const auto r = run(decls_two(), "只是说说话，没有任何工具。");
        REQUIRE(r.accepted.empty());
        REQUIRE(r.dropped.empty());
        REQUIRE(r.finished);   // 纯文本 = 合法结束，不存在 done 伪工具
    }
}

TEST_CASE("P15 流式切分不改变裁决（chunk 边界不是语义边界）", "[tool][p15]") {
    const std::string text =
        "先说一句。\n```tool\n{\"name\":\"search\",\"args\":{\"q\":\"月光\",\"limit\":3}}\n```\n"
        "```tool\n{\"name\":\"nope\"}\n```\n收尾。\n";
    const auto whole = run(decls_two(), text);
    for (const std::size_t step : {std::size_t{1}, std::size_t{2}, std::size_t{3},
                                   std::size_t{7}, std::size_t{16}}) {
        const auto cut = run_chunked(decls_two(), text, step);
        REQUIRE(cut.accepted == whole.accepted);
        REQUIRE(cut.dropped.size() == whole.dropped.size());
        REQUIRE(cut.finished == whole.finished);
        for (std::size_t i = 0; i < cut.dropped.size(); ++i) {
            REQUIRE(cut.dropped[i].reason == whole.dropped[i].reason);
        }
    }
}

TEST_CASE("P15 参数规范化：键序不同视为同一调用（去重与缓存键的前提）", "[tool][p15]") {
    const auto r = run(decls_two(),
                       "```tool\n{\"name\":\"search\",\"args\":{\"b\":2,\"a\":1}}\n```\n");
    REQUIRE(r.accepted.size() == 1);
    REQUIRE(r.accepted[0].args_json == "{\"a\":1,\"b\":2}");   // 键序规范化
}
