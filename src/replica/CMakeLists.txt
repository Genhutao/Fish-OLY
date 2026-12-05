oly_define_module(replica DEPS Oly::core Oly::events Oly::codec Oly::logdb)
target_sources(oly_replica PRIVATE
    src/batch.cpp
    src/receiver.cpp
    src/service.cpp)
