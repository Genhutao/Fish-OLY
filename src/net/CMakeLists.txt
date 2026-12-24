find_package(OpenSSL REQUIRED)
oly_define_module(net DEPS Oly::core Oly::rpc Boost::headers OpenSSL::SSL OpenSSL::Crypto)
target_sources(oly_net PRIVATE
    src/outbound_http.cpp)
if(MSVC)
    target_compile_definitions(oly_net PRIVATE _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0601)
endif()
