add_library(dex_obj OBJECT
    arm64_elf.cpp
    jni_forwarder.cpp
    jni_cpu.cpp
    arm64_constructor.cpp
    dex_bundle.cpp
    dex_bundle_cache.cpp
    dex_parser.cpp
    dex_utils.cpp
    guard_config.cpp
    jar_reader.cpp
)

target_include_directories(dex_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)

if(TVBOX_UNICORN_ROOT)
    target_sources(dex_obj PRIVATE arm64_loader_io.cpp)
    target_include_directories(dex_obj PRIVATE "${TVBOX_UNICORN_INCLUDE}")
endif()
