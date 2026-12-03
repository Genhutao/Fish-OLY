#include "oly/tool/builtin_tools.hpp"

#include <boost/json.hpp>

#include <optional>
#include <string>

namespace oly::tool {

namespace {

// args 解析：坏 JSON / 缺字段一律显式失败（不猜默认值——猜出来的参数会变成
// "看起来成功"的脏结果）。
std::optional<boost::json::object> parse_object(const std::string& text) {
    boost::system::error_code ec;
    const auto v = boost::json::parse(text, ec);
    if (ec || !v.is_object()) return std::nullopt;
    return v.as_object();
}

ExecOutcome echo(const ToolCall& call, const ExecContext&) {
    const auto obj = parse_object(call.args_json);
    if (!obj.has_value()) return {false, {}, "tool:bad-args"};
    const auto it = obj->find("text");
    if (it == obj->end() || !it->value().is_string()) return {false, {}, "tool:bad-args"};
    return {true, std::string(it->value().as_string()), {}};
}

ExecOutcome clock(const ToolCall& call, const ExecContext& ctx) {
    if (!parse_object(call.args_json).has_value()) return {false, {}, "tool:bad-args"};
    return {true, std::to_string(ctx.now_ms), {}};
}

}   // namespace

std::vector<ToolDecl> register_builtin_tools(ToolRegistry& registry) {
    std::vector<ToolDecl> out;

    auto reg = [&](ToolDecl d, ExecFn fn) {
        if (!registry.add(d, std::move(fn))) return;
        out.push_back(std::move(d));
    };

    reg(ToolDecl{"text.echo", 1, true, Isolation::InProcess}, echo);
    reg(ToolDecl{"world.clock", 1, true, Isolation::InProcess}, clock);
    // tool.list 需要 registry 自身：捕获指针（registry 生命周期由装配方保证，
    // 与 ToolExecutor 持引用的约束一致）。
    reg(ToolDecl{"tool.list", 1, true, Isolation::InProcess},
        [&registry](const ToolCall& call, const ExecContext&) -> ExecOutcome {
            if (!parse_object(call.args_json).has_value()) return {false, {}, "tool:bad-args"};
            std::string text = "[";
            const auto decls = registry.decls();
            for (std::size_t i = 0; i < decls.size(); ++i) {
                if (i != 0) text += ",";
                text += "\"" + decls[i].name + "\"";
            }
            text += "]";
            return {true, std::move(text), {}};
        });

    return out;
}

}   // namespace oly::tool
