oly_define_module(rpc DEPS Oly::core Boost::headers)
target_sources(oly_rpc PRIVATE
    src/rpc.cpp
    src/tcp.cpp)
