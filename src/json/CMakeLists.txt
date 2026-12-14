add_library(json_obj OBJECT
    json_parser.cpp
    json_builder.cpp
)

target_include_directories(json_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)
