oly_define_module(gateway DEPS Oly::core Oly::exec Oly::quota Oly::log Oly::remote)
target_sources(oly_gateway PRIVATE
    src/gateway.cpp
    src/credential_pool.cpp
    src/http_provider.cpp)
