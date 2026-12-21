# OLY · scene：世界内场景、在场租约、访客能力与场景消息的纯领域类型。
oly_define_module(scene DEPS Oly::core Oly::cell Oly::world)
target_sources(oly_scene PRIVATE
    src/scene.cpp
    src/subscription.cpp)
