oly_define_module(tier DEPS Oly::core Oly::events Oly::codec)
target_sources(oly_tier PRIVATE
    src/tier.cpp
    src/file_sink.cpp
    src/service.cpp)
if(MSVC)
    # 文件 sink 与段存储同形态使用 C stdio（批次追加 + fflush 收口）；CRT 安全性告警不适用
    target_compile_definitions(oly_tier PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
