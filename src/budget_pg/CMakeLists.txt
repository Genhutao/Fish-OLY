# OLY · budget_pg: PostgreSQL authority adapter for the F4 tenant budget ledger.
# libpq is optional like cell_pg; without it this module is skipped.
if(NOT TARGET Oly::cell_pg)
    message(STATUS "Oly::budget_pg skipped: Oly::cell_pg unavailable")
    return()
endif()

oly_define_module(budget_pg DEPS Oly::pg Oly::budget Oly::cell_pg)
target_sources(oly_budget_pg PRIVATE src/postgres_budget_store.cpp)
if(MSVC)
    target_compile_definitions(oly_budget_pg PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
