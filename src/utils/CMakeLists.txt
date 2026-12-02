add_library(utils_obj OBJECT
    string_utils.cpp
    file_utils.cpp
    logger.cpp
    memory_pool.cpp
    inflate.cpp
    crypto_utils.cpp
)

target_include_directories(utils_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)
