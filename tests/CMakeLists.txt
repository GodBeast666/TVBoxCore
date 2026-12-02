add_executable(tvbox_c_api_smoke c_api_smoke.c)
target_link_libraries(tvbox_c_api_smoke PRIVATE TVBoxCore)
add_test(NAME tvbox_c_api_smoke COMMAND tvbox_c_api_smoke)
set_tests_properties(tvbox_c_api_smoke PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")

add_executable(spider_contract_probe
    spider_contract_probe.cpp
    ${PROJECT_SOURCE_DIR}/src/utils/string_utils.cpp
    $<TARGET_OBJECTS:json_obj>
)
target_include_directories(spider_contract_probe PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(spider_contract_probe PRIVATE TVBoxCore)

add_executable(tvbox_dex_inventory dex_inventory.cpp)
target_link_libraries(tvbox_dex_inventory PRIVATE TVBoxCoreStatic)

add_executable(tvbox_dns_message_probe dns_message_probe.cpp)
target_link_libraries(tvbox_dns_message_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_dns_message COMMAND tvbox_dns_message_probe)

if(TVBOX_TEST_JAR)
    add_test(NAME spider_contract COMMAND spider_contract_probe "${TVBOX_TEST_JAR}")
    set_tests_properties(spider_contract PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
endif()

if(TVBOX_TEST_HOST_JAR)
    add_test(NAME spider_host_extensions
        COMMAND spider_contract_probe --host-extensions "${TVBOX_TEST_HOST_JAR}")
    set_tests_properties(spider_host_extensions PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
    if(WIN32 AND TVBOX_HTTP_BACKEND STREQUAL "winhttp")
        find_package(Python3 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME spider_dns_http
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/probe_spider_dns.py"
                    "$<TARGET_FILE:TVBoxCore>" "${TVBOX_TEST_HOST_JAR}")
            set_tests_properties(spider_dns_http PROPERTIES TIMEOUT 30)
        endif()
    endif()
endif()
