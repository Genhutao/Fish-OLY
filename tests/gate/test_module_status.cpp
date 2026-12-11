// 模块状态门禁（docs/04-engineering.md "9 个未接线模块：接线或标 experimental" 的机器化裁决）。
//
// 为什么需要：文档里写"未接线"会过期——有人接了线忘记改文档，或者有人让生产路径
// 依赖了一个被标 experimental 的模块。两种漂移都只能靠扫描源码发现。
//
// 三态（比"接了/没接"更诚实）：
//   Wired        — 生产路径确实 include 且功能生效；**必须**有生产引用。
//   Dormant      — 依赖可达（生产 include 存在），但功能未实例化；**必须**有引用，
//                  且注明缺什么（否则就是"接了没插电"，文档会撒谎）。
//   Experimental — 生产零引用；**必须**零引用（一旦有人引用，状态就该改）。
//
// 反向测试：构造迷你仓库，注入"experimental 被引用"与"wired 无引用"两类违规，
// 断言判定集合与预期一致（与既有 gate_scan 同纪律：不漏报、零误报）。
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

enum class Status { Wired, Dormant, Experimental };

struct Module {
    const char* name;
    Status status;
    const char* note;
};

// 唯一的裁决表。改状态 = 改这张表（并让门禁通过），不靠注释口头约定。
constexpr Module kModules[] = {
    {"sandbox", Status::Wired, "工具执行强制点：ToolExecutor 先过 Gate，后端缺席 fail-closed"},
    {"relation", Status::Wired, "关系路召回：Deliberation 第三路（View::recall + proposer）"},
    {"remote", Status::Dormant,
     "BYOM：Broker 就位、gateway.hpp 暴露 attach_remote 且 pump 会驱动回包；生产仍无 "
     "attach 调用、无客户端注册面与 RouteKind::Remote 生产者，缺客户端面装配（计费已按"
     "服务器预留结算，自报 token 仅作统计）"},
    {"skill", Status::Wired,
     "目录 → 提示板 Skills 槽：StaticProvider（OLY_SKILLS_FILE）+ ToolHost 目录门"},
    {"seam", Status::Experimental, "注册生命周期/撤销序：无热更入口，随制品热重载接线"},
    {"lineage", Status::Wired,
     "D2 fork/discard/lineage REST + 父链只读重放投影（记忆召回过滤仍无消费者）"},
    {"rpc", Status::Wired,
     "跨节点通道：Local/Loop/TCP 三种 Transport 共用同一 Handler/Channel；TCP 有并发/"
     "大载荷/坏帧测试。生产接线 = 复制数据面（OLY_REPLICA_PEER/LISTEN 存在时 TcpTransport/"
     "TcpServer 上线）；每节点连接槽装配期定容 + 陈旧重连 + rpc status 观测；"
     "未配置复制的单节点部署零往返"},
    {"replica", Status::Wired,
     "主备复制：发送侧只送 durable 前缀且不存本地游标（每轮向备份要游标）；收包侧验证"
     "而不重封链（append_replicated）；GET /v1/replica/status + POST /v1/replica/sync；"
     "接管 = 用 replica_root 当 store_root 起恢复（e2e 有 kill 演练）"},
    {"visit", Status::Wired,
     "串门协议：独立定容 RCU 访客注册表（令牌不进 Auth）+ 公开场景切片 + 确定性回归摘要 + "
     "进程流 visit.granted/returned 审计；owner-only 授予/台账 + e2e 覆盖跨会话与提权拒绝"},
    {"billing", Status::Wired,
     "商业面：订阅档位 → 计费树 quota.granted；授予事实落进程流并启动重放核对指纹；"
     "网关经 GrantMeter 做第二道预留-结算硬闸；owner-only REST 授予/撤销/水位读面"},
    {"schedule", Status::Experimental, "宿主级排程：缺 caller-driven 后台车道调用方"},
    {"artifact", Status::Experimental, "版本化制品：内置工具为纯函数，无热重载需求"},
    {"tier", Status::Wired,
     "归档层：文件 sink（PG/对象存储是换型点）+ 归档线（预算表 archive=1）+ GET /v1/tier/status；"
     "只镜像 durable 前缀，不在写/恢复路径；归档线每轮也驱动冷段上传（失败显式上报），"
     "但默认生产源未提供冷段字节，该路为空操作"},
    {"reflection", Status::Experimental,
     "LLM 批化抽取框架：确定性抽取已并入 session 反思（18 §5.6），本模块待真实 LLM"},
    // C1：配额册此前**从未被实例化**（网关/准入都有代码，生产却永远拿 nullptr）。
    // 现在装配面就位（OLY_QUOTA_* 定容 → 网关唯一写侧 + 准入读水位早退 + GET /v1/quota），
    // 但默认不配置 = 旁路，故记 Dormant 而非 Wired（"代码在跑"与"功能生效"不是一回事）。
    {"quota", Status::Dormant,
     "配额：OLY_QUOTA_* 未配置则不实例化（默认旁路）；网关预留-结算为唯一写侧"},
};

// 仓库根定位：自 cwd 逐级上寻（与 gate_scan 同法，避开非 ASCII 路径）。
const fs::path& repo_root() {
    static const fs::path p = [] {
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

// 生产引用 = src/ 下除该模块自身目录以外的 include `oly/<name>/`
std::vector<std::string> production_refs(const fs::path& src, const std::string_view name) {
    std::vector<std::string> out;
    const std::string needle = "oly/" + std::string(name) + "/";
    const fs::path own = src / std::string(name);
    std::error_code ec;
    if (!fs::exists(src, ec)) return out;
    for (auto it = fs::recursive_directory_iterator(src, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file()) continue;
        const auto& p = it->path();
        if (p.extension() != ".hpp" && p.extension() != ".cpp") continue;
        // 自身目录与 tests 目录不算生产引用
        if (p.native().rfind(own.native(), 0) == 0) continue;
        std::ifstream f(p, std::ios::binary);
        if (!f) continue;
        const std::string body((std::istreambuf_iterator<char>(f)),
                               std::istreambuf_iterator<char>());
        if (body.find(needle) != std::string::npos) out.push_back(p.string());
    }
    return out;
}

std::vector<std::string> audit(const fs::path& src, const Module* mods, const std::size_t n) {
    std::vector<std::string> bad;
    for (std::size_t i = 0; i < n; ++i) {
        const auto& m = mods[i];
        const auto refs = production_refs(src, m.name);
        const std::string where = std::string(m.name) + " (" + m.note + ")";
        if (m.status == Status::Experimental && !refs.empty()) {
            bad.push_back("experimental module referenced from production: " + where +
                          " <- " + refs.front());
        }
        if (m.status != Status::Experimental && refs.empty()) {
            bad.push_back("wired/dormant module has no production reference: " + where);
        }
        if (m.note == nullptr || *m.note == '\0') {
            bad.push_back("module status without rationale: " + std::string(m.name));
        }
    }
    return bad;
}

}   // namespace

TEST_CASE("模块状态门禁：现仓与裁决表一致", "[gate][module-status]") {
    const auto root = repo_root() / "src";
    REQUIRE_FALSE(root.empty());
    const auto bad = audit(root, kModules, std::size(kModules));
    if (!bad.empty()) {
        for (const auto& b : bad) UNSCOPED_INFO(b);
        FAIL("module status drift (see docs/04-engineering.md)");
    }
}

TEST_CASE("模块状态门禁：反向测试（违规必报、合规不误报）", "[gate][module-status]") {
    const fs::path dir = fs::temp_directory_path() / "oly-modstatus-rev";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "src" / "moda", ec);
    fs::create_directories(dir / "src" / "modb", ec);
    fs::create_directories(dir / "src" / "app", ec);
    { std::ofstream(dir / "src" / "moda" / "a.hpp") << "#pragma once\n"; }
    { std::ofstream(dir / "src" / "modb" / "b.hpp") << "#pragma once\n"; }
    // app 引用了 moda（experimental）与 modb（wired）
    {
        std::ofstream f(dir / "src" / "app" / "main.cpp");
        f << "#include \"oly/moda/a.hpp\"\n#include \"oly/modb/b.hpp\"\n";
    }

    const Module exp_ref[] = {
        {"moda", Status::Experimental, "不该被生产引用"},
        {"modb", Status::Wired, "被生产引用"},
    };
    auto bad = audit(dir / "src", exp_ref, 2);
    REQUIRE(bad.size() == 1);
    REQUIRE(bad.front().find("experimental module referenced") != std::string::npos);

    // wired 但无人引用 → 报"接了没插电"（modc 在生产里根本不存在）
    const Module wired_no_ref[] = {{"modc", Status::Wired, "被引用"}};
    bad = audit(dir / "src", wired_no_ref, 1);
    REQUIRE(bad.size() == 1);
    REQUIRE(bad.front().find("no production reference") != std::string::npos);

    // 合规形态：experimental 零引用 + wired 有引用 → 零误报
    const Module ok[] = {
        {"moda", Status::Wired, "有引用"},
        {"modb", Status::Wired, "有引用"},
    };
    REQUIRE(audit(dir / "src", ok, 2).empty());

    // 自身目录不算生产引用（模块内部互相 include 是正常的）
    const Module self_only[] = {{"moda", Status::Experimental, "自引用不算"}};
    REQUIRE(audit(dir / "src", self_only, 1).size() == 1);   // 被 app 引用，仍应报
    fs::remove_all(dir, ec);
}
