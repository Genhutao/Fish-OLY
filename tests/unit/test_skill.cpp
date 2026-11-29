// P17 技能目录分层与调用策略的验收测试。
// 提案验收：provider 超时→恢复，目录从不完整到完整；同名技能按层胜出；无路径泄露。
#include <oly/skill/skill.hpp>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace oly;
using namespace oly::skill;

namespace {

// 可编程 provider：失败注入（模拟超时）+ 技能表
class FakeProvider final : public SkillProvider {
public:
    explicit FakeProvider(std::vector<Skill> skills) : skills_(std::move(skills)) {}

    void set_fail(bool on) { fail_ = on; }

    Result<std::vector<Skill>> list() override {
        if (fail_) return unexpected(err("skill:timeout", "provider 发现超时"));
        return skills_;
    }
    Result<Skill> get(const std::string_view name) override {
        if (fail_) return unexpected(err("skill:timeout", "provider 取用超时"));
        for (const Skill& s : skills_) {
            if (s.name == name) return s;
        }
        return unexpected(err("skill:not-found", "not found"));
    }

private:
    std::vector<Skill> skills_;
    bool fail_ = false;
};

Skill make_skill(std::string name, std::string desc, std::string when = "",
                 bool model_inv = true, bool user_inv = true) {
    return Skill{.name = std::move(name),
                 .description = std::move(desc),
                 .when_to_use = std::move(when),
                 .model_invocable = model_inv,
                 .user_invocable = user_inv,
                 .layer = Layer::Builtin,
                 .provider_id = {},
                 .rank = 0};
}

const Skill* find(const std::vector<Skill>& v, const std::string& name) {
    for (const auto& s : v) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

}   // namespace

TEST_CASE("P17 同名技能按层胜出 + 层内 rank 决胜", "[p17]") {
    Catalog cat;
    auto builtin = std::make_shared<FakeProvider>(
        std::vector<Skill>{make_skill("search", "内置搜索", "找信息"),
                           make_skill("compose", "内置作曲")});
    auto role = std::make_shared<FakeProvider>(
        std::vector<Skill>{make_skill("search", "角色定制搜索", "角色语境找信息")});
    auto mcp_a = std::make_shared<FakeProvider>(
        std::vector<Skill>{make_skill("weather", "MCP-A 天气")});
    auto mcp_b = std::make_shared<FakeProvider>(
        std::vector<Skill>{make_skill("weather", "MCP-B 天气")});

    cat.attach(Layer::Builtin, 0, "builtin", builtin);
    cat.attach(Layer::RolePack, 0, "role", role);
    cat.attach(Layer::Mcp, 1, "mcp-b", mcp_b);   // rank 1 > rank 0
    cat.attach(Layer::Mcp, 0, "mcp-a", mcp_a);

    const auto snap = cat.refresh();
    REQUIRE(snap.complete);
    // RolePack 遮蔽 Builtin
    const auto* s = find(snap.visible, "search");
    REQUIRE(s != nullptr);
    CHECK(s->description == "角色定制搜索");
    CHECK(s->layer == Layer::RolePack);
    // 同层 rank 决胜：mcp-b rank=1 胜出
    const auto* w = find(snap.visible, "weather");
    REQUIRE(w != nullptr);
    CHECK(w->description == "MCP-B 天气");
    CHECK(w->provider_id == "mcp-b");
    // 近层遮蔽 MCP：MCP 天气让位于（不存在的）世界包——此处无遮蔽，MCP 直接可见
    CHECK(cat.provider_count() == 4);
}

TEST_CASE("P17 provider 超时→恢复：目录从不完整到完整，不完整不缓存", "[p17]") {
    Catalog cat;
    auto builtin = std::make_shared<FakeProvider>(
        std::vector<Skill>{make_skill("search", "内置搜索")});
    auto role = std::make_shared<FakeProvider>(
        std::vector<Skill>{make_skill("search", "角色定制搜索"),
                           make_skill("role_dance", "角色舞蹈")});
    cat.attach(Layer::Builtin, 0, "builtin", builtin);
    cat.attach(Layer::RolePack, 0, "role", role);
    REQUIRE(cat.refresh().complete);
    REQUIRE(cat.cached().complete);

    // role provider 超时：refresh 返回可用候选（builtin 层）但 complete=false
    role->set_fail(true);
    auto partial = cat.refresh();
    CHECK_FALSE(partial.complete);
    const auto* s = find(partial.visible, "search");
    REQUIRE(s != nullptr);
    CHECK(s->layer == Layer::Builtin);   // 近层缺席 → 候选退到 builtin
    CHECK(find(partial.visible, "role_dance") == nullptr);
    // 缓存不动：仍是上次完整快照
    CHECK(cat.cached().complete);
    CHECK(find(cat.cached().visible, "role_dance") != nullptr);

    // 取用走缓存：不完整期间按上次完整目录应答（显式来源可审计）
    auto got = cat.get("role_dance");
    REQUIRE(got.has_value());
    CHECK(got->description == "角色舞蹈");
    // 从未完整过的目录：取用显式失败不猜
    Catalog empty_cat;
    empty_cat.attach(Layer::Builtin, 0, "builtin", builtin);
    builtin->set_fail(true);
    (void)empty_cat.refresh();
    auto refused = empty_cat.get("search");
    CHECK_FALSE(refused.has_value());
    CHECK(refused.error().code == "skill:incomplete");

    // 恢复：complete=true，缓存更新，role 层重新遮蔽
    // （builtin 失败态是上一段为"从未完整目录"注入的，须复位）
    builtin->set_fail(false);
    role->set_fail(false);
    auto healed = cat.refresh();
    REQUIRE(healed.complete);
    CHECK(find(healed.visible, "search")->description == "角色定制搜索");
    CHECK(cat.cached().complete);
}

TEST_CASE("P17 无路径泄露：模型面只暴露 name+description+when_to_use", "[p17]") {
    Catalog cat;
    auto builtin = std::make_shared<FakeProvider>(std::vector<Skill>{
        make_skill("search", "desc 搜 /data/workspace", "用于 /etc/oly 查询"),
        make_skill("secret_tool", "内部脚本", "仅用户", /*model_inv=*/false, /*user_inv=*/true),
        make_skill("user_only", "用户手触发", "用户手动", /*model_inv=*/true, /*user_inv=*/true)});
    cat.attach(Layer::Builtin, 0, "builtin", builtin);
    const auto snap = cat.refresh();
    REQUIRE(snap.complete);

    // 验证 provider 层确实带路径信息（前提成立，泄露才有意义）
    const auto* raw = find(snap.visible, "search");
    REQUIRE(raw != nullptr);
    CHECK(raw->provider_id == "builtin");

    const auto mv = Catalog::model_view(snap);
    bool saw_secret = false, saw_user_only = false;
    for (const auto& s : mv) {
        // 来源信息必须剥除：layer 恒置 Builtin、provider_id/rank 清空
        CHECK(s.provider_id.empty());
        CHECK(s.rank == 0);
        if (s.name == "secret_tool") saw_secret = true;
        if (s.name == "user_only") saw_user_only = true;
    }
    CHECK_FALSE(saw_secret);          // model_invocable=false 不进模型面
    CHECK(saw_user_only);
    CHECK(find(mv, "search") != nullptr);
    // 模型面技能三字段保留
    const auto* s = find(mv, "search");
    REQUIRE(s != nullptr);
    CHECK(s->description == "desc 搜 /data/workspace");
    CHECK(s->when_to_use == "用于 /etc/oly 查询");
}

TEST_CASE("P17 ToolRestriction 联动 + 用户面视图", "[p17]") {
    Catalog cat;
    auto builtin = std::make_shared<FakeProvider>(std::vector<Skill>{
        make_skill("search", "搜索"),
        make_skill("erase", "擦除", "", /*model_inv=*/true, /*user_inv=*/false)});
    cat.attach(Layer::Builtin, 0, "builtin", builtin);
    const auto snap = cat.refresh();

    // P02 restrict：erase 被限制 → 模型面剔除
    const auto mv = Catalog::model_view(snap, {"erase"});
    CHECK(find(mv, "search") != nullptr);
    CHECK(find(mv, "erase") == nullptr);
    // 未限制时模型面有 erase
    CHECK(find(Catalog::model_view(snap), "erase") != nullptr);

    // 用户面：user_invocable=false 剔除，layer 保留（审计）
    const auto uv = Catalog::user_view(snap);
    CHECK(find(uv, "search") != nullptr);
    CHECK(find(uv, "erase") == nullptr);
    const auto* s = find(uv, "search");
    REQUIRE(s != nullptr);
    CHECK(s->layer == Layer::Builtin);
    CHECK(s->provider_id == "builtin");
}
