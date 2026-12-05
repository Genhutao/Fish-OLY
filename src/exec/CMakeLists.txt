oly_define_module(exec DEPS Oly::core Oly::log Oly::logdb Boost::headers)
target_sources(oly_exec PRIVATE
    src/compute_pool.cpp
    src/loop_pool.cpp
    src/tick_wheel.cpp
    src/session_router.cpp
    src/rcu_key_set.cpp
    src/writer_lane.cpp)
