# app 模块：装配面（线程预算表 P25 等）——header-only；可执行文件在此目录构建。
add_library(oly_app INTERFACE)
add_library(Oly::app ALIAS oly_app)
target_include_directories(oly_app
    INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_features(oly_app INTERFACE cxx_std_20)
target_link_libraries(oly_app INTERFACE Oly::log oly_warnings)

add_executable(oly src/main.cpp)
target_compile_features(oly PRIVATE cxx_std_20)
target_compile_definitions(oly PRIVATE OLY_VERSION_STRING="${PROJECT_VERSION}")
target_link_libraries(oly PRIVATE Oly::core Oly::config Oly::warnings)

# oly-server：REST + WS 入口（api 模块就绪时启用；Boost::json 由 vcpkg 提供）
find_package(Boost CONFIG QUIET COMPONENTS json)
if(TARGET Boost::json)
    add_executable(oly-server src/server_main.cpp)
    target_compile_features(oly-server PRIVATE cxx_std_20)
    if(MSVC)
        # getenv 安全性告警不适用（日志级别/路径环境读取，进程生命周期只读）
        target_compile_definitions(oly-server PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    target_link_libraries(oly-server PRIVATE Oly::api Oly::app Oly::warnings)
    if(MSVC)
        target_compile_definitions(oly-server PRIVATE _WIN32_WINNT=0x0601)
    endif()
endif()
