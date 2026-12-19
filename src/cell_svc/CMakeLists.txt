# OLY · cell_svc：N1 纵向切片（命令身份签发 + authority + append/history/receipt）。
# 依赖真实 PostgreSQL 适配器；cell_pg 被跳过时本模块同样跳过。
if(NOT TARGET Oly::cell_pg)
    message(STATUS "Oly::cell_svc skipped: Oly::cell_pg unavailable")
    return()
endif()

oly_define_module(cell_svc DEPS Oly::core Oly::cell Oly::cell_pg Oly::world Oly::scene Oly::memory Oly::budget Oly::timeline Oly::director Oly::entitlement)
target_sources(oly_cell_svc PRIVATE
    src/cell_service.cpp
    src/world_service.cpp
    src/scene_service.cpp
    src/memory_service.cpp
    src/budget_service.cpp
    src/timeline_service.cpp
    src/director_service.cpp
    src/entitlement_service.cpp
    src/task_runner.cpp
    src/task_result_codec.cpp
    src/task_handoff_codec.cpp
    src/task_handoff_reconciler.cpp
    src/text_task.cpp
    src/text_task_revalidator.cpp)
