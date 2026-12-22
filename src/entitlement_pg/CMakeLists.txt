# OLY · entitlement_pg: PostgreSQL authority adapter for the F4+ entitlement ledger.
# libpq is optional like cell_pg; without it this module is skipped.
if(NOT TARGET Oly::cell_pg)
    message(STATUS "Oly::entitlement_pg skipped: Oly::cell_pg unavailable")
    return()
endif()

oly_define_module(entitlement_pg DEPS Oly::pg Oly::entitlement Oly::cell_pg)
target_sources(oly_entitlement_pg PRIVATE src/postgres_entitlement_store.cpp)
if(MSVC)
    target_compile_definitions(oly_entitlement_pg PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
