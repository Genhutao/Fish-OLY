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
