add_library(runtime_obj OBJECT
    java_string.cpp
    java_list.cpp
    java_big_integer.cpp
    java_map.cpp
    java_object.cpp
    android_context.cpp
    java_serialization.cpp
    java_gzip.cpp
    java_qrcode.cpp
    java_regex.cpp
    java_script.cpp
    java_json.cpp
    java_socket_io.cpp
    java_net_crypto.cpp
    builtin_methods.cpp
)

target_include_directories(runtime_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(runtime_obj PRIVATE ZLIB::ZLIBSTATIC tvbox_tommath tvbox_qrcode)
