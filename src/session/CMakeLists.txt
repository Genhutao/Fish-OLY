oly_define_module(session DEPS Oly::domain Oly::events Oly::logdb Oly::exec Oly::gateway Oly::memory Oly::relation Oly::quota Oly::config Oly::tool Oly::skill Oly::log Oly::codec Oly::tier Oly::replica)
target_sources(oly_session PRIVATE
    src/toolhost.cpp)
if(MSVC)
    target_compile_definitions(oly_session PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_sources(oly_session PRIVATE
    src/admission.cpp
    src/session_runtime.cpp
    src/memory_reflection.cpp
    src/shard.cpp
    src/scoring.cpp
    src/prompt_board.cpp
    src/deliberation.cpp
    src/snapshot.cpp
    src/snapshot_writer.cpp
    src/replay.cpp
    src/explain.cpp
    src/migration.cpp
    src/handoff.cpp)
