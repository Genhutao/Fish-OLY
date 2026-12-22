# OLY · cell_pg：真实 PostgreSQL/libpq CellStore 适配器（N1 第一生产候选）。
# libpq 是可选外部依赖：找不到时本模块整体跳过，不阻断无 PostgreSQL 的构建。
# 不依赖 vcpkg：优先使用系统/PostgreSQL_ROOT 提供的 FindPostgreSQL 结果。

# 仅作提示（不是硬编码依赖）：常见 Windows 安装布局与 PostgreSQL_ROOT 环境变量。
# 找不到候选时 FindPostgreSQL 照常搜索；仍找不到则本模块跳过。
if(NOT PostgreSQL_ROOT AND DEFINED ENV{PostgreSQL_ROOT})
    set(PostgreSQL_ROOT "$ENV{PostgreSQL_ROOT}" CACHE PATH "PostgreSQL install root")
endif()
if(NOT PostgreSQL_ROOT AND WIN32)
    foreach(_pg_version 18 17 16)
        set(_pg_candidate "C:/Program Files/PostgreSQL/${_pg_version}")
        if(EXISTS "${_pg_candidate}/include/libpq-fe.h")
            set(PostgreSQL_ROOT "${_pg_candidate}" CACHE PATH "PostgreSQL install root")
            break()
        endif()
    endforeach()
endif()

find_package(PostgreSQL QUIET)
if(NOT PostgreSQL_FOUND OR NOT TARGET PostgreSQL::PostgreSQL)
    message(STATUS "Oly::cell_pg skipped: PostgreSQL/libpq not found "
                   "(set PostgreSQL_ROOT or CMAKE_PREFIX_PATH to enable)")
    return()
endif()

oly_define_module(cell_pg DEPS Oly::core Oly::cell Oly::world Oly::scene Oly::pg)
target_sources(oly_cell_pg PRIVATE
    src/postgres_store.cpp)
# PUBLIC：测试/消费者需要 libpq 头（集成测试直接 seed 权威表）；同时让导入目标
# 自带 include/link 要求，避免调用方手工猜 PostgreSQL 安装路径。
target_link_libraries(oly_cell_pg PUBLIC PostgreSQL::PostgreSQL)
if(WIN32)
    target_link_libraries(oly_cell_pg PUBLIC ws2_32)
endif()
if(MSVC)
    target_compile_definitions(oly_cell_pg PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
