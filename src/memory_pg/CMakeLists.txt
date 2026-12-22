# OLY · memory_pg: PostgreSQL authority/projection adapter for F3 scoped memory.
# libpq is optional like cell_pg; without it this module is skipped.
if(NOT TARGET Oly::cell_pg)
    message(STATUS "Oly::memory_pg skipped: Oly::cell_pg unavailable")
    return()
endif()

oly_define_module(memory_pg DEPS Oly::pg Oly::memory Oly::cell_pg)
target_sources(oly_memory_pg PRIVATE src/postgres_memory_store.cpp)
if(MSVC)
    target_compile_definitions(oly_memory_pg PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
