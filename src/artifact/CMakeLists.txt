oly_define_module(artifact DEPS Oly::core Oly::codec Oly::log)
target_sources(oly_artifact PRIVATE
    src/artifact.cpp)
