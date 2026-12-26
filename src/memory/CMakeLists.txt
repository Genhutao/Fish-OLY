# memory 模块：长期记忆管线（02 §5、03 §6）——候选 × 覆盖 × 召回 × 重建。
find_package(Boost CONFIG QUIET COMPONENTS json)
oly_define_module(memory DEPS Oly::core Oly::codec Oly::log Oly::cell Oly::events
                          Oly::world Oly::lineage Oly::net Boost::json)
target_sources(oly_memory PRIVATE
    src/identity_registry.cpp
    src/versioned_review.cpp
    src/scoped_memory.cpp
    src/scoped_memory_store.cpp
    src/embedding.cpp
    src/memory_context.cpp
    src/memory.cpp
    src/fact_shape.cpp
    src/memory_writer.cpp
    src/memory_persist.cpp
    src/summarizer.cpp)

if(MSVC)
    target_compile_definitions(oly_memory PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
