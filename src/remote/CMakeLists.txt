oly_define_module(remote DEPS Oly::core Oly::log)
target_sources(oly_remote PRIVATE
    src/remote.cpp)
