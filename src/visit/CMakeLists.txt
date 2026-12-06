# 串门协议（M3 生态）：访客令牌注册表 + 公开场景切片 + 回归摘要。
# 复用 core/codec/events/domain，不引入新线程；RCU 读侧无锁。
oly_define_module(visit DEPS Oly::core Oly::codec Oly::events Oly::domain)
target_sources(oly_visit PRIVATE
    src/visit.cpp)
