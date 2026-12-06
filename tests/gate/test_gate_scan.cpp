// E4 门禁 + P21 反向测试（docs/04-engineering.md）：违规注入必红、合规形态零误报、
// 现仓自扫全豁免（硬禁令 CI 形态 = 随套件运行；新锁不登记即红）。
#include "gate_scan.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace {

// 仓库根定位：自 cwd 逐级上寻标记文件（避开非 ASCII 路径经窄字面量时的
// 代码页歧义——Windows 窄路径按 ACP 解释，UTF-8 字面量会失配）。
const fs::path& src_root() {
    static const fs::path p = [] {
        auto cwd = fs::current_path();
        for (int i = 0; i < 8; ++i, cwd = cwd.parent_path()) {
            std::error_code ec;
            if (fs::exists(cwd / "src" / "log" / "CMakeLists.txt", ec)) return cwd / "src";
            if (cwd == cwd.parent_path()) break;
        }
        return fs::path{};
    }();
    return p;
}

struct Fixture {
    fs::path dir;
    explicit Fixture(const std::string& tag) {
        dir = fs::temp_directory_path() / ("oly-gate-" + tag);
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    void write(const std::string& name, const std::string& body) const {
        std::ofstream f(dir / name);
        f << body;
    }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

}   // namespace

TEST_CASE("E2.3 静态检查：命令索引互斥限定在 API 内部", "[gate][cmd-index]") {
    // API 可有多个 I/O 线程，持久确认也来自会话执行器。索引与发布水位的
    // 内存临界区只在 server.cpp 使用，不把锁传进会话、存储或后台读任务。
    const auto boundary = src_root() / "api" / "src" / "server.cpp";
    int declarations = 0;
    for (const auto& e : fs::recursive_directory_iterator(src_root())) {
        if (!e.is_regular_file()) continue;
        const auto ext = e.path().extension().string();
        if (ext != ".hpp" && ext != ".cpp") continue;
        std::ifstream f(e.path());
        std::string line;
        while (std::getline(f, line)) {
            if (line.find("cmd_mu") == std::string::npos) continue;
            INFO(e.path().generic_string() << ": " << line);
            CHECK(e.path() == boundary);
            const bool declaration = line.find("mutable std::mutex cmd_mu_;") != std::string::npos;
            const bool scoped = line.find("std::scoped_lock lock(cmd_mu_);") != std::string::npos ||
                                line.find("std::scoped_lock lock(impl.cmd_mu_);") != std::string::npos;
            CHECK((declaration || scoped));
            if (declaration) ++declarations;
        }
    }
    REQUIRE(declarations == 1);
}

TEST_CASE("E4 硬禁令：现仓自扫全豁免（登记制零漏网）", "[gate][self-scan]") {
    // 相对化到 "src/..."：与白名单登记路径同构（剥仓库根前缀）
    const auto hits =
        oly::gate::scan_tree(src_root(), src_root().parent_path().generic_string());
    std::vector<oly::gate::Hit> stray;
    for (const auto& h : hits) {
        if (!oly::gate::whitelisted(h)) stray.push_back(h);
    }
    // 违例即红：给出可定位输出（文件/行/令牌）以便登记或整改
    for (const auto& h : stray) {
        UNSCOPED_INFO("stray " << h.token << " at " << h.path << ":" << h.line);
    }
    REQUIRE(stray.empty());
}

TEST_CASE("P21 反向测试：违规注入必红", "[gate][reverse]") {
    SECTION("std::thread") {
        Fixture fx{"thr"};
        fx.write("a.cpp", "int main() { std::thread t([]{}); t.join(); }\n");
        const auto hits = oly::gate::scan_tree(fx.dir, fx.dir.generic_string());
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].token == "std::thread");
        REQUIRE_FALSE(oly::gate::whitelisted(hits[0]));
    }
    SECTION("捕获型协程 lambda（Release 悬垂根因）") {
        Fixture fx{"coro"};
        fx.write("a.cpp", "auto c = [&]() -> awaitable<void> { co_return; };\n");
        const auto hits = oly::gate::scan_tree(fx.dir, fx.dir.generic_string());
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].token == "]() -> awaitable");
        REQUIRE_FALSE(oly::gate::whitelisted(hits[0]));
    }
    SECTION("std::jthread 同样禁止（换类型不算合规）") {
        Fixture fx{"jthr"};
        fx.write("a.cpp", "std::jthread worker([]{});\n");
        const auto hits = oly::gate::scan_tree(fx.dir, fx.dir.generic_string());
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].token == "std::jthread");
        REQUIRE_FALSE(oly::gate::whitelisted(hits[0]));
    }
    SECTION("std::async 与阻塞等待") {
        Fixture fx{"async"};
        fx.write("a.cpp", "auto f = std::async([]{ return 1; });\nblock_on(f);\n");
        const auto hits = oly::gate::scan_tree(fx.dir, fx.dir.generic_string());
        REQUIRE(hits.size() == 2);
        bool saw_async = false, saw_block = false;
        for (const auto& h : hits) {
            saw_async |= h.token == "std::async";
            saw_block |= h.token == "block_on";
        }
        REQUIRE(saw_async);
        REQUIRE(saw_block);
    }
    SECTION("sleep_for") {
        Fixture fx{"sleep"};
        fx.write("a.cpp", "std::this_thread::sleep_for(std::chrono::seconds(1));\n");
        const auto hits = oly::gate::scan_tree(fx.dir, fx.dir.generic_string());
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].token == "sleep_for");
    }
    SECTION("新锁不登记即红") {
        Fixture fx{"lock"};
        fx.write("a.hpp", "struct C { std::mutex m; };\n");
        const auto hits = oly::gate::scan_tree(fx.dir, fx.dir.generic_string());
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].token == "std::mutex");
        REQUIRE_FALSE(oly::gate::whitelisted(hits[0]));
    }
    SECTION("P9 同步 IO：loop 上 fopen/fwrite/fsync 必红") {
        // 段存储之外任何人直接碰 C 文件 API，都绕过 writer 车道的组提交与背压。
        Fixture fx{"sync-io"};
        fx.write("a.cpp",
                 "void f() {\n"
                 "    std::FILE* p = std::fopen(\"x\", \"wb\");\n"
                 "    std::fwrite(\"a\", 1, 1, p);\n"
                 "    ::fsync(3);\n"
                 "}\n");
        const auto hits = oly::gate::scan_tree(fx.dir, fx.dir.generic_string());
        REQUIRE(hits.size() == 3);
        bool saw_open = false, saw_write = false, saw_sync = false;
        for (const auto& h : hits) {
            saw_open |= h.token == "std::fopen(";
            saw_write |= h.token == "std::fwrite(";
            saw_sync |= h.token == "fsync(";
            REQUIRE_FALSE(oly::gate::whitelisted(h));
        }
        REQUIRE(saw_open);
        REQUIRE(saw_write);
        REQUIRE(saw_sync);
    }
}

TEST_CASE("P21 反向测试：合规形态零误报", "[gate][reverse]") {
    Fixture fx{"ok"};
    fx.write("ok.hpp",
             "// jthread 由 LoopPool/Server 管理（预算表内）；协程经 channel 受理。\n"
             "#include <atomic>\n"
             "#include <memory>\n"
             "#include <thread>\n"   // 头依赖不构成自起线程
             "struct Ok {\n"
             "    std::atomic<uint64_t> v{0};\n"
             // RCU 读侧无锁快照是本仓的正当模式（14 处）：不是违规，不该被门禁误伤
             "    std::atomic<std::shared_ptr<const int>> snap{};\n"
             "};\n");
    const auto hits = oly::gate::scan_tree(fx.dir, fx.dir.generic_string());
    REQUIRE(hits.empty());
}
