# app 模块：装配面（线程预算表 P25 等）——header-only；可执行文件在此目录构建。
add_library(oly_app INTERFACE)
add_library(Oly::app ALIAS oly_app)
target_include_directories(oly_app
    INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(oly_app INTERFACE cxx_std_20)
target_link_libraries(oly_app INTERFACE Oly::log oly_warnings)

# Shared Cell HTTP assembly. Keep the adapter in one library so server and tests
# exercise the same object code. api headers are sufficient; no API runtime dependency.
if(TARGET Oly::cell_svc)
    add_library(oly_cell_gateway STATIC src/cell_service_gateway.cpp)
    add_library(Oly::cell_gateway ALIAS oly_cell_gateway)
    target_compile_features(oly_cell_gateway PUBLIC cxx_std_20)
    target_include_directories(oly_cell_gateway PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src/api/include>)
    target_link_libraries(oly_cell_gateway PUBLIC Oly::app Oly::cell_svc Oly::scene)
    target_link_libraries(oly_cell_gateway PRIVATE Oly::warnings)

    find_package(Threads REQUIRED)
    add_library(oly_budget_expiry_worker STATIC src/budget_expiry_worker.cpp)
    add_library(Oly::budget_expiry_worker ALIAS oly_budget_expiry_worker)
    target_compile_features(oly_budget_expiry_worker PUBLIC cxx_std_20)
    target_link_libraries(oly_budget_expiry_worker PUBLIC Oly::app Oly::budget Oly::cell_svc Threads::Threads)
    target_link_libraries(oly_budget_expiry_worker PRIVATE Oly::warnings)

    add_library(oly_entitlement_reconcile_worker STATIC src/entitlement_reconcile_worker.cpp)
    add_library(Oly::entitlement_reconcile_worker ALIAS oly_entitlement_reconcile_worker)
    target_compile_features(oly_entitlement_reconcile_worker PUBLIC cxx_std_20)
    target_link_libraries(oly_entitlement_reconcile_worker PUBLIC Oly::app Oly::entitlement Oly::cell_svc Threads::Threads)
    target_link_libraries(oly_entitlement_reconcile_worker PRIVATE Oly::warnings)

    # F5++++ director injection -> memory translation reconciliation worker.
    add_library(oly_director_memory_reconcile_worker STATIC src/director_memory_reconcile_worker.cpp)
    add_library(Oly::director_memory_reconcile_worker ALIAS oly_director_memory_reconcile_worker)
    target_compile_features(oly_director_memory_reconcile_worker PUBLIC cxx_std_20)
    target_link_libraries(oly_director_memory_reconcile_worker PUBLIC Oly::app Oly::director Oly::cell_svc Threads::Threads)
    target_link_libraries(oly_director_memory_reconcile_worker PRIVATE Oly::warnings)

    # Dense memory embedding derivation worker (out-of-transaction model inference).
    add_library(oly_memory_embedding_worker STATIC src/memory_embedding_worker.cpp)
    add_library(Oly::memory_embedding_worker ALIAS oly_memory_embedding_worker)
    target_compile_features(oly_memory_embedding_worker PUBLIC cxx_std_20)
    target_link_libraries(oly_memory_embedding_worker PUBLIC Oly::app Oly::memory Threads::Threads)
    target_link_libraries(oly_memory_embedding_worker PRIVATE Oly::warnings)

    # F5++++++ autonomy executor: consumes director turns through durable pure-text tasks.
    add_library(oly_autonomy_worker STATIC src/autonomy_worker.cpp)
    add_library(Oly::autonomy_worker ALIAS oly_autonomy_worker)
    target_compile_features(oly_autonomy_worker PUBLIC cxx_std_20)
    target_link_libraries(oly_autonomy_worker PUBLIC Oly::app Oly::director Oly::cell_svc Threads::Threads)
    target_link_libraries(oly_autonomy_worker PRIVATE Oly::warnings)

    add_library(oly_task_storage_worker STATIC src/task_storage_worker.cpp)
    add_library(Oly::task_storage_worker ALIAS oly_task_storage_worker)
    target_compile_features(oly_task_storage_worker PUBLIC cxx_std_20)
    target_link_libraries(oly_task_storage_worker PUBLIC Oly::app Oly::cell_svc Threads::Threads)
    target_link_libraries(oly_task_storage_worker PRIVATE Oly::warnings)

    add_library(oly_task_handoff_spool STATIC src/task_handoff_spool.cpp)
    add_library(Oly::task_handoff_spool ALIAS oly_task_handoff_spool)
    target_compile_features(oly_task_handoff_spool PUBLIC cxx_std_20)
    target_link_libraries(oly_task_handoff_spool PUBLIC Oly::app Oly::cell_svc)
    target_link_libraries(oly_task_handoff_spool PRIVATE Oly::warnings)

    add_library(oly_task_storage_host STATIC src/task_storage_host.cpp)
    add_library(Oly::task_storage_host ALIAS oly_task_storage_host)
    target_compile_features(oly_task_storage_host PUBLIC cxx_std_20)
    target_link_libraries(oly_task_storage_host PUBLIC
        Oly::task_storage_worker Oly::task_handoff_spool)
    target_link_libraries(oly_task_storage_host PRIVATE Oly::warnings)

    # Bounded operations HTTP surface for the standalone task worker (liveness,
    # readiness, Prometheus text metrics). Boost.Asio/Beast are header-only here.
    find_package(Boost CONFIG QUIET)
    if(TARGET Boost::headers)
        add_library(oly_task_worker_ops STATIC src/task_worker_ops.cpp)
        add_library(Oly::task_worker_ops ALIAS oly_task_worker_ops)
        target_compile_features(oly_task_worker_ops PUBLIC cxx_std_20)
        target_link_libraries(oly_task_worker_ops PUBLIC
            Oly::app Oly::task_storage_worker Oly::obs Boost::headers)
        target_link_libraries(oly_task_worker_ops PRIVATE Oly::warnings)
        if(MSVC)
            target_compile_definitions(oly_task_worker_ops PRIVATE _WIN32_WINNT=0x0601)
        endif()
    endif()

    if(TARGET Oly::gateway)
        add_library(oly_text_task_executor STATIC src/text_task_executor.cpp)
        add_library(Oly::text_task_executor ALIAS oly_text_task_executor)
        target_compile_features(oly_text_task_executor PUBLIC cxx_std_20)
        target_link_libraries(oly_text_task_executor PUBLIC
            Oly::app Oly::cell_svc Oly::gateway)
        target_link_libraries(oly_text_task_executor PRIVATE Oly::warnings)

        if(TARGET Oly::task_storage_worker)
            find_package(Boost CONFIG QUIET COMPONENTS json)
            if(TARGET Boost::json)
                add_executable(oly-task-worker src/task_worker_main.cpp)
                target_compile_features(oly-task-worker PRIVATE cxx_std_20)
                target_link_libraries(oly-task-worker PRIVATE
                    Oly::app
                    Oly::task_storage_host
                    Oly::text_task_executor
                    Oly::cell_pg
                    Oly::cell_svc
                    Oly::gateway
                    Oly::obs
                    Boost::json
                    Oly::warnings)
                if(TARGET Oly::task_worker_ops)
                    target_link_libraries(oly-task-worker PRIVATE Oly::task_worker_ops)
                endif()
                if(MSVC)
                    target_compile_definitions(oly-task-worker PRIVATE
                        _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0601)
                endif()
            endif()
        endif()
    endif()
endif()

add_executable(oly src/main.cpp)
target_compile_features(oly PRIVATE cxx_std_20)
target_compile_definitions(oly PRIVATE OLY_VERSION_STRING="${PROJECT_VERSION}")
target_link_libraries(oly PRIVATE Oly::core Oly::config Oly::warnings)

# oly-supervisor：单节点双进程（任务 worker + API 服务）生命周期编排入口
add_executable(oly-supervisor src/supervisor_main.cpp)
target_compile_features(oly-supervisor PRIVATE cxx_std_20)
target_link_libraries(oly-supervisor PRIVATE Oly::app Oly::warnings)
if(MSVC)
    target_compile_definitions(oly-supervisor PRIVATE _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0601)
endif()

# oly-server：REST + WS 入口（api 模块就绪时启用；Boost::json 由 vcpkg 提供）
find_package(Boost CONFIG QUIET COMPONENTS json)
if(TARGET Boost::json)
    if(TARGET Oly::cell_pg)
        add_executable(oly-provision src/provision_main.cpp)
        target_compile_features(oly-provision PRIVATE cxx_std_20)
        target_link_libraries(oly-provision PRIVATE Oly::app Oly::cell_pg Boost::json Oly::warnings)
    endif()
    add_executable(oly-server src/server_main.cpp)
    target_compile_features(oly-server PRIVATE cxx_std_20)
    if(MSVC)
        # getenv 安全性告警不适用（日志级别/路径环境读取，进程生命周期只读）
        target_compile_definitions(oly-server PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    target_link_libraries(oly-server PRIVATE Oly::api Oly::app Oly::warnings)
    # Optional Cell N1 HTTP assembly: only when the PostgreSQL-backed service is built.
    if(TARGET Oly::cell_gateway)
        target_link_libraries(oly-server PRIVATE Oly::cell_gateway)
        target_compile_definitions(oly-server PRIVATE OLY_HAS_CELL_SVC=1)
    endif()
    if(TARGET Oly::budget_expiry_worker AND TARGET Oly::cell_gateway)
        target_link_libraries(oly-server PRIVATE Oly::budget_expiry_worker)
        target_compile_definitions(oly-server PRIVATE OLY_HAS_BUDGET_WORKER=1)
    endif()
    if(TARGET Oly::entitlement_reconcile_worker AND TARGET Oly::cell_gateway)
        target_link_libraries(oly-server PRIVATE Oly::entitlement_reconcile_worker)
        target_compile_definitions(oly-server PRIVATE OLY_HAS_ENTITLEMENT_WORKER=1)
    endif()
    if(TARGET Oly::director_memory_reconcile_worker AND TARGET Oly::cell_gateway)
        target_link_libraries(oly-server PRIVATE Oly::director_memory_reconcile_worker)
        target_compile_definitions(oly-server PRIVATE OLY_HAS_DIRECTOR_MEMORY_WORKER=1)
    endif()
    if(TARGET Oly::autonomy_worker AND TARGET Oly::cell_gateway)
        target_link_libraries(oly-server PRIVATE Oly::autonomy_worker)
        target_compile_definitions(oly-server PRIVATE OLY_HAS_AUTONOMY_WORKER=1)
    endif()
    if(TARGET Oly::memory_embedding_worker)
        target_link_libraries(oly-server PRIVATE Oly::memory_embedding_worker)
        target_compile_definitions(oly-server PRIVATE OLY_HAS_MEMORY_EMBEDDING_WORKER=1)
    endif()
    if(TARGET Oly::memory_pg AND TARGET Oly::cell_gateway)
        target_link_libraries(oly-server PRIVATE Oly::memory_pg)
        target_compile_definitions(oly-server PRIVATE OLY_HAS_MEMORY_PG=1)
    endif()
    if(TARGET Oly::budget_pg AND TARGET Oly::cell_gateway)
        target_link_libraries(oly-server PRIVATE Oly::budget_pg)
        target_compile_definitions(oly-server PRIVATE OLY_HAS_BUDGET_PG=1)
    endif()
    if(TARGET Oly::timeline_pg AND TARGET Oly::cell_gateway)
        target_link_libraries(oly-server PRIVATE Oly::timeline_pg)
        target_compile_definitions(oly-server PRIVATE OLY_HAS_TIMELINE_PG=1)
    endif()
    if(TARGET Oly::director_pg AND TARGET Oly::cell_gateway)
        target_link_libraries(oly-server PRIVATE Oly::director_pg)
        target_compile_definitions(oly-server PRIVATE OLY_HAS_DIRECTOR_PG=1)
    endif()
    if(TARGET Oly::entitlement_pg AND TARGET Oly::cell_gateway)
        target_link_libraries(oly-server PRIVATE Oly::entitlement_pg)
        target_compile_definitions(oly-server PRIVATE OLY_HAS_ENTITLEMENT_PG=1)
    endif()
    if(MSVC)
        target_compile_definitions(oly-server PRIVATE _WIN32_WINNT=0x0601)
    endif()
endif()
