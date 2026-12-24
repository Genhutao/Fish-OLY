cmake_minimum_required(VERSION 3.25)
project(oly-engine VERSION 0.1.0 LANGUAGES CXX)

option(OLY_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
option(OLY_BUILD_TESTS "Build tests (requires Catch2 3)" ON)

# ── 公共编译纪律（01 §8）───────────────────────────────────────────────
add_library(oly_warnings INTERFACE)
add_library(Oly::warnings ALIAS oly_warnings)
if(MSVC)
    target_compile_options(oly_warnings INTERFACE /W4 /permissive- /EHsc /utf-8)
    if(OLY_WARNINGS_AS_ERRORS)
        target_compile_options(oly_warnings INTERFACE /WX)
    endif()
else()
    target_compile_options(oly_warnings INTERFACE -Wall -Wextra -Wpedantic)
    if(OLY_WARNINGS_AS_ERRORS)
        target_compile_options(oly_warnings INTERFACE -Werror)
    endif()
endif()

# 模块定义：include 公开、src 私有，物理隔离依赖方向（README 仓库布局）
function(oly_define_module NAME)
    cmake_parse_arguments(ARG "" "" "DEPS" ${ARGN})
    add_library(oly_${NAME} STATIC)
    add_library(Oly::${NAME} ALIAS oly_${NAME})
    target_include_directories(oly_${NAME}
        PUBLIC  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_features(oly_${NAME} PUBLIC cxx_std_20)
    target_link_libraries(oly_${NAME} PUBLIC oly_warnings)
    foreach(dep IN LISTS ARG_DEPS)
        target_link_libraries(oly_${NAME} PUBLIC ${dep})
    endforeach()
endfunction()

add_subdirectory(src/log)
add_subdirectory(src/core)
add_subdirectory(src/obs)
add_subdirectory(src/cell)
add_subdirectory(src/world)
add_subdirectory(src/scene)
add_subdirectory(src/pg)
add_subdirectory(src/cell_pg)
add_subdirectory(src/seam)
add_subdirectory(src/skill)
add_subdirectory(src/sandbox)
add_subdirectory(src/lineage)
add_subdirectory(src/codec)
add_subdirectory(src/events)
# F3 scoped memory depends on cell/events/lineage/world; memory_pg depends on memory +
# cell_pg; cell_svc composes the pure memory port and therefore follows both.
add_subdirectory(src/memory)
add_subdirectory(src/memory_pg)
# F4 tenant budget accounting: pure domain first, then its PostgreSQL adapter
# (optional like cell_pg); cell_svc composes both ports and follows them.
add_subdirectory(src/budget)
add_subdirectory(src/budget_pg)
# F5 persistent timeline/lineage branches: pure domain, then its PostgreSQL adapter;
# cell_svc composes the timeline port and memory ancestor recall on top of it.
add_subdirectory(src/timeline)
add_subdirectory(src/timeline_pg)
# Persistent director control plane over F5 timeline sessions: pure domain, then its
# PostgreSQL adapter; cell_svc composes the port with world permission checks.
add_subdirectory(src/director)
add_subdirectory(src/director_pg)
# F4+ subscription/entitlement intent ledger translating into budget root grants:
# pure domain, then its PostgreSQL adapter; cell_svc composes both ports.
add_subdirectory(src/entitlement)
add_subdirectory(src/entitlement_pg)
add_subdirectory(src/cell_svc)
add_subdirectory(src/logdb)
add_subdirectory(src/schedule)
add_subdirectory(src/quota)
add_subdirectory(src/remote)
add_subdirectory(src/config)
add_subdirectory(src/gateway)
add_subdirectory(src/app)

# ── exec：执行内核（boost-asio；依赖就绪时启用）─────────────────────────
find_package(Boost CONFIG QUIET)
if(Boost_FOUND)
    add_subdirectory(src/exec)
else()
    # gateway/session/api/tests 均硬依赖 Oly::exec（见各自 CMakeLists 的 DEPS）——
    # "Boost 缺失则禁用 exec" 是假的：配置会在解析这些依赖时失败，且报错点远离真因。
    # 改为在真因处 FAIL，避免把缺依赖误报成 "target Oly::exec not found"。
    message(FATAL_ERROR "Boost (asio/beast/json) is a hard dependency of Oly::exec, "
                        "Oly::gateway, Oly::session and Oly::api. "
                        "Install via vcpkg (see docs/00) before configuring.") 
endif()

add_subdirectory(src/domain)
add_subdirectory(src/identity)
add_subdirectory(src/relation)
add_subdirectory(src/reflection)
add_subdirectory(src/tier)
add_subdirectory(src/replica)
add_subdirectory(src/rpc)
add_subdirectory(src/net)
add_subdirectory(src/tool)
add_subdirectory(src/artifact)
add_subdirectory(src/session)
add_subdirectory(src/process)
add_subdirectory(src/visit)
add_subdirectory(src/billing)
add_subdirectory(src/api)

# ── 基准（P30 骨架：CI 小规格基线 + 基线曲线落盘）─────────────────────────
add_subdirectory(bench)

# ── 测试：显式启用就必须具备依赖；仅 OLY_BUILD_TESTS=OFF 允许无测试构建 ──
if(OLY_BUILD_TESTS)
    find_package(Catch2 3 CONFIG QUIET)
    if(NOT TARGET Catch2::Catch2WithMain)
        message(FATAL_ERROR
            "OLY_BUILD_TESTS=ON requires Catch2 3 (Catch2::Catch2WithMain). "
            "Install Catch2 via vcpkg or set Catch2_DIR/CMAKE_PREFIX_PATH. "
            "Use -DOLY_BUILD_TESTS=OFF only when intentionally building without tests.")
    endif()
    enable_testing()
    add_subdirectory(tests)
endif()
