# tool：工具调用闸口（P15）+ 只读结果缓存（P27）。依赖 Boost.JSON（与 api 同门控）。
find_package(Boost CONFIG QUIET COMPONENTS json)
if(NOT TARGET Boost::json)
    message(STATUS "Boost::json not found - tool module disabled (vcpkg provides boost-json)")
    return()
endif()

oly_define_module(tool DEPS Oly::core Oly::log Oly::sandbox Boost::json)
target_sources(oly_tool PRIVATE
    src/tool_gate.cpp
    src/builtin_tools.cpp
    src/tool_executor.cpp)
