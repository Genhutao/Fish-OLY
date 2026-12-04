oly_define_module(identity DEPS Oly::domain Oly::exec Oly::log Oly::lineage)
target_sources(oly_identity PRIVATE
    src/shard.cpp)
