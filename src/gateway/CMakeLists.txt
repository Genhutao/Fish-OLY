oly_define_module(gateway DEPS Oly::core Oly::exec Oly::quota Oly::log)
target_sources(oly_gateway PRIVATE
    src/gateway.cpp
    src/credential_pool.cpp)
