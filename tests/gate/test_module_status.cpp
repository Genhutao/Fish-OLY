// 模块 include 清单：仅检查 src/ 下跨模块的字面量 #include 与登记是否一致。
// IncludeExpected 表示预期存在外部 include，NoExternalInclude 表示预期不存在。
// 注释中的功能说明仅为人工维护的背景，不是本扫描验证过的运行时状态。
// include 存在不证明目标已链接、对象已装配、条件编译启用或生产功能生效；
// 本门禁是静态提示，生产接线保证必须来自对应行为/集成测试。
#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

enum class Status { IncludeExpected, NoExternalInclude };

struct Module {
    const char* name;
    Status status;
    const char* note;
};

// include 预期清单；不在这里裁决生产运行状态。
constexpr Module kModules[] = {
    {"sandbox", Status::IncludeExpected, "工具执行强制点：ToolExecutor 先过 Gate，后端缺席 fail-closed"},
    {"relation", Status::IncludeExpected, "关系路召回：Deliberation 第三路（View::recall + proposer）"},
    {"remote", Status::IncludeExpected,
     "BYOM：Broker 就位、gateway.hpp 暴露 attach_remote 且 pump 会驱动回包；生产仍无 "
     "attach 调用、无客户端注册面与 RouteKind::Remote 生产者，缺客户端面装配（计费已按"
     "服务器预留结算，自报 token 仅作统计）"},
    {"skill", Status::IncludeExpected,
     "目录 → 提示板 Skills 槽：StaticProvider（OLY_SKILLS_FILE）+ ToolHost 目录门"},
    {"seam", Status::NoExternalInclude, "注册生命周期/撤销序：无热更入口，随制品热重载接线"},
    {"lineage", Status::IncludeExpected,
     "D2 fork/discard/lineage REST + 父链只读重放投影（记忆召回过滤仍无消费者）"},
    {"rpc", Status::IncludeExpected,
     "跨节点通道：Local/Loop/TCP 三种 Transport 共用同一 Handler/Channel；TCP 有并发/"
     "大载荷/坏帧测试。生产接线 = 复制数据面（OLY_REPLICA_PEER/LISTEN 存在时 TcpTransport/"
     "TcpServer 上线）；每节点连接槽装配期定容 + 陈旧重连 + rpc status 观测；"
     "未配置复制的单节点部署零往返"},
    {"replica", Status::IncludeExpected,
     "主备复制：发送侧只送 durable 前缀且不存本地游标（每轮向备份要游标）；收包侧验证"
     "而不重封链（append_replicated）；GET /v1/replica/status + POST /v1/replica/sync；"
     "接管 = 用 replica_root 当 store_root 起恢复（e2e 有 kill 演练）"},
    {"visit", Status::IncludeExpected,
     "串门协议：独立定容 RCU 访客注册表（令牌不进 Auth）+ 公开场景切片 + 确定性回归摘要 + "
     "进程流 visit.granted/returned 审计；owner-only 授予/台账 + e2e 覆盖跨会话与提权拒绝"},
    {"billing", Status::IncludeExpected,
     "商业面：订阅档位 → 计费树 quota.granted；授予事实落进程流并启动重放核对指纹；"
     "网关经 GrantMeter 做第二道预留-结算硬闸；owner-only REST 授予/撤销/水位读面"},
    {"schedule", Status::NoExternalInclude, "宿主级排程：缺 caller-driven 后台车道调用方"},
    {"artifact", Status::NoExternalInclude, "版本化制品：内置工具为纯函数，无热重载需求"},
    {"tier", Status::IncludeExpected,
     "归档层：文件 sink（PG/对象存储是换型点）+ 归档线（预算表 archive=1）+ GET /v1/tier/status；"
     "只镜像 durable 前缀，不在写/恢复路径；归档线每轮也驱动冷段上传（失败显式上报），"
     "但默认生产源未提供冷段字节，该路为空操作"},
    {"reflection", Status::NoExternalInclude,
     "LLM 批化抽取框架：确定性抽取已并入 session 反思（18 §5.6），本模块待真实 LLM"},
    // 配额默认可旁路；这里只要求跨模块 include，不能从它推断是否实例化。
    {"quota", Status::IncludeExpected,
     "配额：OLY_QUOTA_* 未配置则不实例化（默认旁路）；网关预留-结算为唯一写侧"},
};

std::string env_value(const char* name) {
#if defined(_MSC_VER)
    char* raw = nullptr;
    std::size_t length = 0;
    std::string value;
    if (_dupenv_s(&raw, &length, name) == 0 && raw != nullptr) value = raw;
    std::free(raw);
    return value;
#else
    if (const char* raw = std::getenv(name); raw != nullptr) return raw;
    return {};
#endif
}

// 仓库根定位：优先 CTest 注入的 OLY_SOURCE_ROOT（分片工作目录不在仓内）；
// 回退自 cwd 逐级上寻（避开非 ASCII 路径）。
const fs::path& repo_root() {
    static const fs::path p = [] {
        const std::string root = env_value("OLY_SOURCE_ROOT");
        if (!root.empty()) {
            std::error_code ec;
            fs::path candidate = fs::path{root};
            if (fs::exists(candidate / "src" / "log" / "CMakeLists.txt", ec)) return candidate;
        }
        auto cwd = fs::current_path();
        for (int i = 0; i < 8; ++i, cwd = cwd.parent_path()) {
            std::error_code ec;
            if (fs::exists(cwd / "src" / "log" / "CMakeLists.txt", ec)) return cwd;
            if (cwd == cwd.parent_path()) break;
        }
        return fs::path{};
    }();
    return p;
}

// 词法 include 引用：仅检查行首预处理指令，不把普通注释或字符串当依赖。
// 不展开宏、条件编译或多行注释，因此输出只代表源码 include 清单。
std::vector<std::string> include_refs(const fs::path& src, const std::string_view name) {
    std::vector<std::string> out;
    const std::string needle = "oly/" + std::string(name) + "/";
    static const std::regex include_line(R"(^\s*#\s*include\s*[<"]([^>"]+)[>"])");
    for (const auto& entry : fs::recursive_directory_iterator(src)) {
        if (!entry.is_regular_file()) continue;
        const auto& p = entry.path();
        if (p.extension() != ".hpp" && p.extension() != ".cpp") continue;
        // 按目录组件判定：moda_extra 不是 moda 自身目录。
        const auto relative = p.lexically_relative(src);
        if (relative.begin()->generic_string() == name) continue;
        std::ifstream f(p);
        REQUIRE(f.is_open());
        std::string line;
        while (std::getline(f, line)) {
            std::smatch match;
            if (std::regex_search(line, match, include_line) &&
                match[1].str().starts_with(needle)) {
                out.push_back(p.string());
                break;
            }
        }
    }
    return out;
}

std::vector<std::string> audit(const fs::path& src, const Module* mods, const std::size_t n) {
    std::vector<std::string> bad;
    for (std::size_t i = 0; i < n; ++i) {
        const auto& m = mods[i];
        if (m.note == nullptr || *m.note == '\0') {
            bad.push_back("include expectation without rationale: " + std::string(m.name));
            continue;
        }
        const auto refs = include_refs(src, m.name);
        const std::string where = std::string(m.name) + " (" + m.note + ")";
        if (m.status == Status::NoExternalInclude && !refs.empty()) {
            bad.push_back("unexpected external include: " + where + " <- " + refs.front());
        }
        if (m.status == Status::IncludeExpected && refs.empty()) {
            bad.push_back("expected external include missing: " + where);
        }
    }
    return bad;
}

}   // namespace

TEST_CASE("模块 include 静态提示：现仓与预期清单一致", "[gate][module-status]") {
    REQUIRE_FALSE(repo_root().empty());
    const auto root = repo_root() / "src";
    REQUIRE(fs::is_directory(root));
    const auto bad = audit(root, kModules, std::size(kModules));
    if (!bad.empty()) {
        for (const auto& b : bad) UNSCOPED_INFO(b);
        FAIL("module include expectation drift; this scan does not verify production wiring");
    }
}

TEST_CASE("模块 include 静态提示：反向测试", "[gate][module-status]") {
    const fs::path dir = fs::temp_directory_path() / "oly-modstatus-rev";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "src" / "moda", ec);
    fs::create_directories(dir / "src" / "modb", ec);
    fs::create_directories(dir / "src" / "app", ec);
    { std::ofstream(dir / "src" / "moda" / "a.hpp") << "#pragma once\n"; }
    { std::ofstream(dir / "src" / "modb" / "b.hpp") << "#pragma once\n"; }
    // app 引用了预期无外部 include 的 moda 与预期有外部 include 的 modb。
    {
        std::ofstream f(dir / "src" / "app" / "main.cpp");
        f << "#include \"oly/moda/a.hpp\"\n#include \"oly/modb/b.hpp\"\n";
    }

    const Module exp_ref[] = {
        {"moda", Status::NoExternalInclude, "不该被生产引用"},
        {"modb", Status::IncludeExpected, "被生产引用"},
    };
    auto bad = audit(dir / "src", exp_ref, 2);
    REQUIRE(bad.size() == 1);
    REQUIRE(bad.front().find("unexpected external include") != std::string::npos);

    // 缺少预期 include：只报告清单漂移，不判断是否生产接线。
    const Module missing_ref[] = {{"modc", Status::IncludeExpected, "预期外部 include"}};
    bad = audit(dir / "src", missing_ref, 1);
    REQUIRE(bad.size() == 1);
    REQUIRE(bad.front().find("expected external include missing") != std::string::npos);

    // 合规形态：所需 include 存在。
    const Module ok[] = {
        {"moda", Status::IncludeExpected, "有引用"},
        {"modb", Status::IncludeExpected, "有引用"},
    };
    REQUIRE(audit(dir / "src", ok, 2).empty());

    // 移除外部引用后，自身 include、行注释和字符串不计入外部依赖。
    {
        std::ofstream f(dir / "src" / "app" / "main.cpp");
        f << "// #include \"oly/moda/a.hpp\"\n"
             "const char* path = \"oly/moda/a.hpp\";\n";
        std::ofstream(dir / "src" / "moda" / "self.cpp")
            << "#include \"oly/moda/a.hpp\"\n";
    }
    const Module self_only[] = {{"moda", Status::NoExternalInclude, "自引用不算"}};
    REQUIRE(audit(dir / "src", self_only, 1).empty());

    // 共享名字前缀的兄弟目录仍是外部引用。
    fs::create_directories(dir / "src" / "moda_extra");
    std::ofstream(dir / "src" / "moda_extra" / "caller.cpp")
        << "  # include <oly/moda/a.hpp>\n";
    REQUIRE(audit(dir / "src", self_only, 1).size() == 1);

    // 缺少说明时给诊断，不解引用空指针。
    const Module no_note[] = {{"moda", Status::IncludeExpected, nullptr}};
    const auto no_note_bad = audit(dir / "src", no_note, 1);
    REQUIRE(no_note_bad.size() == 1);
    REQUIRE(no_note_bad.front().find("without rationale") != std::string::npos);
    fs::remove_all(dir, ec);
}
