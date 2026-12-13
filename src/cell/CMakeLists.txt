# OLY · cell：事务内核契约（N0）。持久实现由适配器单独提供。
oly_define_module(cell DEPS Oly::core)
target_sources(oly_cell PRIVATE
    src/command_identity.cpp
    src/contract.cpp
    src/commit_batch_codec.cpp)
