add_library(spider_obj OBJECT
    spider_interface.cpp
    playback_route.cpp
    public_playback.cpp
    same_file_preview.cpp
    spider_loader.cpp
    cms_source.cpp
)

target_include_directories(spider_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)
