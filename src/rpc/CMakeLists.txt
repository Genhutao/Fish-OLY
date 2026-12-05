find_package(OpenSSL REQUIRED)
oly_define_module(rpc DEPS Oly::core Boost::headers OpenSSL::SSL OpenSSL::Crypto)
target_sources(oly_rpc PRIVATE
    src/rpc.cpp
    src/tcp.cpp
    src/tls.cpp)
