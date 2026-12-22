# OLY · director_pg: PostgreSQL authority adapter for the persistent director control
# plane. libpq is optional like cell_pg; without it this module is skipped.
if(NOT TARGET Oly::cell_pg)
    message(STATUS "Oly::director_pg skipped: Oly::cell_pg unavailable")
    return()
endif()

oly_define_module(director_pg DEPS Oly::pg Oly::director Oly::cell_pg)
target_sources(oly_director_pg PRIVATE src/postgres_director_store.cpp)
if(MSVC)
    target_compile_definitions(oly_director_pg PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
