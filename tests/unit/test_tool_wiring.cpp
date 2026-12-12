// 工具面生产装配（docs/04-engineering.md "ToolHost 生产 attach 为 0" 的回归闸）。
// 只断言"装配完成后工具面是活的"——不重复测执行语义（见 test_builtin_tools）。
// 有人删掉 Server::create 里的注册/声明，这条会红。
#include <oly/api/server.hpp>

#include <catch2/catch_test_macros.hpp>

using namespace oly;

TEST_CASE("Server rejects unbounded Cell storage threads before resource creation", "[api][cell][bounds]") {
    api::ServerConfig cfg;
    cfg.cell.io_threads = 65;
    const auto result = api::Server::create(cfg);
    REQUIRE_FALSE(result);
    REQUIRE(result.error().code == "api:invalid-config");
    REQUIRE(result.error().message.find("cell.io_threads") != std::string::npos);
    cfg.cell.io_threads = 0;
    REQUIRE(cfg.cell.effective_io_threads() == 2);
    cfg.cell.io_threads = 64;
    REQUIRE(cfg.cell.effective_io_threads() == 64);
}

TEST_CASE("Server 装配：工具面默认启用且声明就绪", "[api][tool][wiring]") {
    api::ServerConfig cfg;
    cfg.store_root = std::filesystem::temp_directory_path() / "oly-toolwiring-seg";
    cfg.snapshot_root = std::filesystem::temp_directory_path() / "oly-toolwiring-snap";
    cfg.snapshot_period_ms = 0;
    auto srv = api::Server::create(cfg);
    REQUIRE(srv.has_value());
    auto& s = **srv;

    // 声明非空 + 目录未挂（直接注册形态）→ 闸可用。若为空，模型永远拿到空工具面。
    REQUIRE(s.tool_host().has_decls());
    REQUIRE(s.tool_host().tools_ready());
    REQUIRE(s.tool_host().decls().size() >= 3);

    // 注册表与声明一致：每个声明都能找到实现（声明了却执行不了是最坏的形态）。
    for (const auto& d : s.tool_host().decls()) {
        REQUIRE(s.tool_registry().find(d.name) != nullptr);
    }

    std::error_code ec;
    std::filesystem::remove_all(cfg.store_root, ec);
    std::filesystem::remove_all(cfg.snapshot_root, ec);
}
