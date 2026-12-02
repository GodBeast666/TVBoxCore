if(TVBOX_HTTP_BACKEND STREQUAL "winhttp")
    set(TVBOX_HTTP_IMPL http_client_winhttp.cpp)
else()
    set(TVBOX_HTTP_IMPL http_client_curl.cpp)
endif()

message(STATUS "TVBoxCore: HTTP 后端 = ${TVBOX_HTTP_BACKEND}")

add_library(http_obj OBJECT
    dns_message.cpp
    ${TVBOX_HTTP_IMPL}
    http_request.cpp
    http_response.cpp
)

target_include_directories(http_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)

if(TVBOX_HTTP_BACKEND STREQUAL "curl")
    target_link_libraries(http_obj PRIVATE CURL::libcurl)
endif()
