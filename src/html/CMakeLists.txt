add_library(html_obj OBJECT native_html_dom.cpp)
target_link_libraries(html_obj PRIVATE lexbor_static)
target_include_directories(html_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)
