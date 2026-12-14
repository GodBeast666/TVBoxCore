add_library(core_obj OBJECT
    engine.cpp
    transport_trace.cpp
)

target_include_directories(core_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)
