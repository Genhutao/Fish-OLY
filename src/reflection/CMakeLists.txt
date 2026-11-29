oly_define_module(reflection DEPS Oly::core Oly::memory Oly::relation)
target_sources(oly_reflection PRIVATE
    src/reflection.cpp)
