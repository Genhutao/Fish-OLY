# OLY · timeline_pg: PostgreSQL authority adapter for the F5 lineage/timeline ledger.
# libpq is optional like cell_pg; without it this module is skipped.
if(NOT TARGET Oly::cell_pg)
    message(STATUS "Oly::timeline_pg skipped: Oly::cell_pg unavailable")
    return()
endif()

oly_define_module(timeline_pg DEPS Oly::pg Oly::timeline Oly::cell_pg)
target_sources(oly_timeline_pg PRIVATE src/postgres_timeline_store.cpp)
if(MSVC)
    target_compile_definitions(oly_timeline_pg PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
