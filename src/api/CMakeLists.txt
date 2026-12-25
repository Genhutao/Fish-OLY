# api 模块：REST + WS（10）。依赖 Boost.Beast（头文件库）与 Boost.JSON（编译库）；
# Boost::json 就绪时启用，否则跳过（主构建不受影响）。
find_package(Boost CONFIG QUIET COMPONENTS json)
find_package(OpenSSL REQUIRED)
if(NOT TARGET Boost::json)
    message(STATUS "Boost::json not found - api module disabled (vcpkg provides boost-json)")
    return()
endif()

oly_define_module(api DEPS Oly::core Oly::exec Oly::domain Oly::identity Oly::events Oly::logdb Oly::session Oly::process Oly::billing Oly::tier Oly::replica Oly::rpc Oly::net Oly::log Oly::obs Oly::cell Oly::world Oly::scene Oly::budget Oly::timeline Oly::director Oly::entitlement Boost::json OpenSSL::Crypto)
target_sources(oly_api PRIVATE
    src/server.cpp
    src/api_guard.cpp
    src/credential_store.cpp
    src/external_identity.cpp
    src/external_login.cpp
    src/oidc_discovery.cpp)
if(MSVC)
    target_compile_definitions(oly_api PRIVATE _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0601)
    # server.cpp 是单编译单元的整条装配链（REST 全路由 + 宿主装配 + 记忆/工具面），
    # 模板实例化节数已超 COFF 上限（C1128）。/bigobj 是 MSVC 的对应开关，
    # 不拆分文件是因为拆开会让"装配顺序"分散到多处，反而更难审计。
    target_compile_options(oly_api PRIVATE /bigobj)
endif()
