// E4 门禁 + P21 反向测试（docs/04-engineering.md）：违规注入必红、合规形态零误报、
// 现仓自扫全豁免（硬禁令 CI 形态 = 随套件运行；新锁不登记即红）。
#include "gate_scan.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace {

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

// 仓库根定位：优先读取 CTest 注入的 OLY_SOURCE_ROOT（各分片有独立工作目录，
// 不能依赖 cwd 上溯）；否则自 cwd 逐级上寻标记文件（避开非 ASCII 路径经窄
// 字面量时的代码页歧义——Windows 窄路径按 ACP 解释，UTF-8 字面量会失配）。
const fs::path& src_root() {
    static const fs::path p = [] {
        const std::string root = env_value("OLY_SOURCE_ROOT");
        if (!root.empty()) {
            std::error_code ec;
            fs::path candidate = fs::path{root} / "src";
            if (fs::exists(candidate / "log" / "CMakeLists.txt", ec)) return candidate;
        }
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

// 命令索引的锁名、所属翻译单元和锁类型属于 API 实现细节，不在这里断言。
// 本文件仅检查已登记令牌，不证明临界区范围、依赖方向或生产并发行为；
// 命令受理/确认顺序必须由行为测试覆盖。

TEST_CASE("E4 硬禁令：现仓自扫全豁免（登记制零漏网）", "[gate][self-scan]") {
    REQUIRE_FALSE(src_root().empty());
    REQUIRE(fs::is_directory(src_root()));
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
    SECTION("标识符边界：world_commit 不误报为 CRT _commit") {
        Fixture fx{"bounds"};
        fx.write("a.cpp", "int world_commit(int x);\nvoid f() { ::_commit(3); }\n");
        const auto hits = oly::gate::scan_tree(fx.dir, fx.dir.generic_string());
        REQUIRE(hits.size() == 1);
        REQUIRE(hits[0].token == "_commit(");
        REQUIRE_FALSE(oly::gate::whitelisted(hits[0]));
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

TEST_CASE("Host handoff IO registration is exact and does not allow adjacent lanes", "[gate][reverse]") {
    for (const auto* token : {"std::mutex", "std::lock_guard", "fsync("}) {
        CHECK(oly::gate::whitelisted({"src/app/src/task_handoff_spool.cpp", 1, token}));
        CHECK_FALSE(oly::gate::whitelisted({"src/api/src/task_handoff_spool.cpp", 1, token}));
        CHECK_FALSE(oly::gate::whitelisted({"src/app/src/task_handoff_spool_other.cpp", 1, token}));
    }
    CHECK_FALSE(oly::gate::whitelisted({"src/app/src/task_handoff_spool.cpp", 1, "std::thread"}));
    CHECK_FALSE(oly::gate::whitelisted({"src/app/src/task_handoff_spool.cpp", 1, "sleep_for"}));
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
