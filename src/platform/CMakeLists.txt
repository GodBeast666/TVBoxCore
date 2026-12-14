add_library(platform_obj OBJECT
    windows/win_utils.cpp
    common/platform.cpp
)

target_include_directories(platform_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)
