# process 模块：进程流基础设施（config.patched 等进程级事实）。
# 复用 logdb 段存储 + events 哈希链，不引入新线程/新进程。
oly_define_module(process DEPS Oly::core Oly::codec Oly::events Oly::logdb Oly::domain Oly::visit Oly::billing Oly::log)
target_sources(oly_process PRIVATE
    src/process.cpp)
