# oly_bench：五层基准骨架（P30）——CI 小规格基线工作负载。
find_package(Boost CONFIG QUIET COMPONENTS headers)
add_executable(oly_bench bench_main.cpp)
target_compile_features(oly_bench PRIVATE cxx_std_20)
target_link_libraries(oly_bench PRIVATE
    Oly::core
    Oly::codec
    Oly::events
    Oly::log
    Oly::logdb
    Oly::exec
    Oly::memory
    Oly::domain
    Oly::warnings)
if(TARGET Boost::headers)
    target_link_libraries(oly_bench PRIVATE Boost::headers)
endif()

# oly_scale：分梯度规模压测（M3 规模）。依赖 REST 全链，api 未就绪/缺 boost-json 时不构建。
find_package(Boost CONFIG QUIET COMPONENTS json)
if(TARGET Oly::api AND TARGET Boost::json)
    add_executable(oly_scale scale_main.cpp)
    target_compile_features(oly_scale PRIVATE cxx_std_20)
    target_link_libraries(oly_scale PRIVATE Oly::api Oly::core Oly::domain Oly::warnings Boost::json)
    if(MSVC)
        target_compile_definitions(oly_scale PRIVATE _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0601)
        target_compile_options(oly_scale PRIVATE /bigobj)
    endif()
endif()

# oly-cell-bench：真实 CellService -> PostgreSQL 同语义基准（libpq 专用回环测试库）。
# cell_pg 因缺少 libpq 被跳过时 cell_svc 也会被跳过，本目标随之不构建。
if(TARGET Oly::cell_svc AND TARGET Oly::cell_pg)
    find_package(Threads QUIET)
    add_executable(oly-cell-bench cell_pg_bench.cpp)
    target_compile_features(oly-cell-bench PRIVATE cxx_std_20)
    target_link_libraries(oly-cell-bench PRIVATE
        Oly::cell_svc
        Oly::cell_pg
        Oly::core
        Oly::warnings)
    if(TARGET Threads::Threads)
        target_link_libraries(oly-cell-bench PRIVATE Threads::Threads)
    endif()
    if(MSVC)
        target_compile_definitions(oly-cell-bench PRIVATE _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0601)
        target_compile_options(oly-cell-bench PRIVATE /bigobj)
    endif()
endif()
