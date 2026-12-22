# OLY · pg: shared libpq plumbing (result/parameter/deadline/pool) for the adapters.
# libpq is optional like cell_pg; without it this module is skipped and every
# PostgreSQL adapter is skipped with it.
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
    message(STATUS "Oly::pg skipped: PostgreSQL/libpq not found "
                   "(set PostgreSQL_ROOT or CMAKE_PREFIX_PATH to enable)")
    return()
endif()

oly_define_module(pg DEPS Oly::core Oly::cell)
target_sources(oly_pg PRIVATE
    src/libpq.cpp
    src/pool.cpp)
target_link_libraries(oly_pg PUBLIC PostgreSQL::PostgreSQL)
if(WIN32)
    target_link_libraries(oly_pg PUBLIC ws2_32)
endif()
if(MSVC)
    target_compile_definitions(oly_pg PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
