add_library(jsapi_obj OBJECT
    html_parser.cpp
    spider_api.cpp
    crypto_api.cpp
)

target_include_directories(jsapi_obj PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${TVBOX_GUMBO_INCLUDE_DIR}
)

target_compile_options(jsapi_obj PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/utf-8 /W4>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra>
)
