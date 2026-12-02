add_library(core_obj OBJECT
    engine.cpp
)

target_include_directories(core_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)
