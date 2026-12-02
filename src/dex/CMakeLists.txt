add_library(dex_obj OBJECT
    dex_bundle.cpp
    dex_bundle_cache.cpp
    dex_parser.cpp
    dex_utils.cpp
    guard_config.cpp
    jar_reader.cpp
)

target_include_directories(dex_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)
