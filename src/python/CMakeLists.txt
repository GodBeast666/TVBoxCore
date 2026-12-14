add_library(python_obj OBJECT
    python_loader.cpp
    python_bridge.cpp
)

target_include_directories(python_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)

if(TVBOX_ENABLE_PYTHON)
    target_compile_definitions(python_obj PRIVATE TVBOX_ENABLE_PYTHON)
    target_link_libraries(python_obj PRIVATE Python3::Python)
endif()
