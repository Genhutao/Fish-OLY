oly_define_module(replica DEPS Oly::core Oly::events Oly::codec Oly::logdb)
target_sources(oly_replica PRIVATE
    src/batch.cpp
    src/receiver.cpp
    src/service.cpp)
if(MSVC)
    # epoch fence uses stdio + _commit for a durable atomic rename.
    target_compile_definitions(oly_replica PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
