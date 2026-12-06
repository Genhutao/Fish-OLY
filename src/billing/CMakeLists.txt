# 商业面（M3 生态）：订阅档位 → quota.granted 计费树 + 进程流事实 + 定容原子计量槽。
# 读侧 RCU 无锁，写侧一把订阅锁；不建线程，容量装配期定容。
oly_define_module(billing DEPS Oly::core Oly::codec Oly::domain Oly::quota)
target_sources(oly_billing PRIVATE
    src/billing.cpp)
