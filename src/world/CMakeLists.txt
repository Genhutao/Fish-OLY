# OLY · world：世界聚合的纯领域类型、权限代数与委托规则。
oly_define_module(world DEPS Oly::core Oly::cell)
target_include_directories(oly_world PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../scene/include")
target_sources(oly_world PRIVATE
    src/world.cpp
    src/codec.cpp)
