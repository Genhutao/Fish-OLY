oly_define_module(tier DEPS Oly::core Oly::events Oly::codec)
target_sources(oly_tier PRIVATE
    src/tier.cpp)
