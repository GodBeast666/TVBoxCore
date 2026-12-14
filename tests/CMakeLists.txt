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

add_executable(tvbox_stream_foreach_probe stream_foreach_probe.cpp)
target_link_libraries(tvbox_stream_foreach_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_stream_foreach COMMAND tvbox_stream_foreach_probe)

add_executable(tvbox_arm64_reference_probe arm64_reference_probe.cpp)
target_link_libraries(tvbox_arm64_reference_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_arm64_reference COMMAND tvbox_arm64_reference_probe)

# Build a freestanding guest only when the cross tools are available.
find_program(TVBOX_FIXTURE_CLANG clang)
find_program(TVBOX_FIXTURE_LLD ld.lld)
if(TVBOX_FIXTURE_CLANG AND TVBOX_FIXTURE_LLD)
    set(guest "${CMAKE_CURRENT_BINARY_DIR}/arm64_bridge.so")
    add_custom_command(OUTPUT "${guest}" BYPRODUCTS arm64_bridge.o
        COMMAND "${TVBOX_FIXTURE_CLANG}" --target=aarch64-linux-android -ffreestanding -fPIC -O1
                -c "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/Arm64Bridge.c" -o arm64_bridge.o
        COMMAND "${TVBOX_FIXTURE_LLD}" -m aarch64elf -shared --hash-style=sysv arm64_bridge.o -o "${guest}"
        DEPENDS fixtures/Arm64Bridge.c VERBATIM)
    add_executable(tvbox_arm64_bridge_probe arm64_bridge_probe.cpp "${guest}")
    target_link_libraries(tvbox_arm64_bridge_probe PRIVATE TVBoxCoreStatic)
    add_test(NAME tvbox_arm64_bridge COMMAND tvbox_arm64_bridge_probe "${guest}")
endif()

add_executable(tvbox_dex_stream_probe dex_stream_probe.cpp)
target_link_libraries(tvbox_dex_stream_probe PRIVATE TVBoxCoreStatic)

add_executable(tvbox_dex_inventory dex_inventory.cpp)
target_link_libraries(tvbox_dex_inventory PRIVATE TVBoxCoreStatic)

add_executable(tvbox_dns_message_probe dns_message_probe.cpp)
target_link_libraries(tvbox_dns_message_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_dns_message COMMAND tvbox_dns_message_probe)

add_executable(tvbox_cloud_cookie_probe cloud_cookie_probe.cpp)
target_include_directories(tvbox_cloud_cookie_probe PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(tvbox_cloud_cookie_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_cloud_cookie COMMAND tvbox_cloud_cookie_probe)

add_executable(tvbox_pow_challenge_probe pow_challenge_probe.cpp)
target_include_directories(tvbox_pow_challenge_probe PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(tvbox_pow_challenge_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_pow_challenge COMMAND tvbox_pow_challenge_probe)
set_tests_properties(tvbox_pow_challenge PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")

add_executable(tvbox_sha_prefix_probe sha_prefix_probe.cpp)
target_include_directories(tvbox_sha_prefix_probe PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(tvbox_sha_prefix_probe PRIVATE TVBoxCoreStatic)

add_executable(tvbox_pow_rsw_probe pow_rsw_probe.cpp)
target_include_directories(tvbox_pow_rsw_probe PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(tvbox_pow_rsw_probe PRIVATE TVBoxCoreStatic)

add_executable(tvbox_java_string_probe java_string_probe.cpp)
target_link_libraries(tvbox_java_string_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_java_string COMMAND tvbox_java_string_probe)
set_tests_properties(tvbox_java_string PROPERTIES TIMEOUT 15)

# Runtime.exec 的访客命令参数、流、退出码和宿主隔离。
add_executable(tvbox_public_playback_probe public_playback_probe.cpp)
target_link_libraries(tvbox_public_playback_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_public_playback COMMAND tvbox_public_playback_probe)

add_executable(tvbox_runtime_exec_probe runtime_exec_probe.cpp)
target_link_libraries(tvbox_runtime_exec_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_runtime_exec COMMAND tvbox_runtime_exec_probe)
set_tests_properties(tvbox_runtime_exec PROPERTIES TIMEOUT 30)

add_executable(tvbox_java_http_url_probe java_http_url_probe.cpp)
target_link_libraries(tvbox_java_http_url_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_java_http_url COMMAND tvbox_java_http_url_probe)

add_executable(tvbox_response_body_probe response_body_probe.cpp)
target_link_libraries(tvbox_response_body_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_response_body COMMAND tvbox_response_body_probe)

add_executable(tvbox_java_file_probe java_file_probe.cpp)
target_link_libraries(tvbox_java_file_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_java_file COMMAND tvbox_java_file_probe)

add_executable(tvbox_java_zip_probe java_zip_probe.cpp)
target_link_libraries(tvbox_java_zip_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_java_zip COMMAND tvbox_java_zip_probe "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/zip_entry_contract.zip")

add_executable(tvbox_java_headers_probe java_headers_probe.cpp)
target_link_libraries(tvbox_java_headers_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_java_headers COMMAND tvbox_java_headers_probe)

add_executable(tvbox_java_qrcode_probe java_qrcode_probe.cpp)
target_link_libraries(tvbox_java_qrcode_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_java_qrcode COMMAND tvbox_java_qrcode_probe)

add_executable(tvbox_java_spider_compat_probe java_spider_compat_probe.cpp)
target_link_libraries(tvbox_java_spider_compat_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_java_spider_compat COMMAND tvbox_java_spider_compat_probe)

# ByteArrayOutputStream / OutputStream write([B)V、write([BII)V 的离线契约：
# 离线 fixture，不需要 DEX 或网络，用来钉住 R24 报告里有争议的注册与分派语义。
add_executable(tvbox_java_outputstream_probe java_outputstream_probe.cpp)
target_link_libraries(tvbox_java_outputstream_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_java_outputstream COMMAND tvbox_java_outputstream_probe)

# HTTP 层"最早一次传输失败"记录器：离线（只打 127.0.0.1 的关闭端口），
# 用来保证引擎补的根因那句话说的是最早那次失败。
add_executable(tvbox_http_transport_error_probe http_transport_error_probe.cpp)
target_include_directories(tvbox_http_transport_error_probe PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(tvbox_http_transport_error_probe PRIVATE TVBoxCoreStatic)
add_test(NAME tvbox_http_transport_error COMMAND tvbox_http_transport_error_probe)

# 固定本地 fixture：真实 DLL 的 JAR Spider 初始化路径（IOException 被包装）+ 脱敏 + 隔离
# R28 定向回归：归因必须"同一逻辑操作"，无关成功不抹掉真实失败（回环 + 临时端口）
add_executable(tvbox_transport_attribution_probe transport_attribution_probe.cpp)
target_include_directories(tvbox_transport_attribution_probe PRIVATE "${PROJECT_SOURCE_DIR}/src")
if(WIN32)
    target_link_libraries(tvbox_transport_attribution_probe PRIVATE TVBoxCoreStatic ws2_32)
else()
    target_link_libraries(tvbox_transport_attribution_probe PRIVATE TVBoxCoreStatic)
endif()
add_test(NAME tvbox_transport_attribution COMMAND tvbox_transport_attribution_probe)
set_tests_properties(tvbox_transport_attribution PROPERTIES TIMEOUT 60)

add_executable(tvbox_transport_init_error_probe transport_init_error_probe.cpp)
if(WIN32)
    target_link_libraries(tvbox_transport_init_error_probe PRIVATE TVBoxCore ws2_32)
else()
    target_link_libraries(tvbox_transport_init_error_probe PRIVATE TVBoxCore)
endif()
add_test(NAME tvbox_transport_init_error
         COMMAND tvbox_transport_init_error_probe "${PROJECT_SOURCE_DIR}")
set_tests_properties(tvbox_transport_init_error PROPERTIES TIMEOUT 120)

# Keep direct CTest runs independent of write access to the user's Temp folder.
if(WIN32)
    set(probe_temp "${CMAKE_BINARY_DIR}/test-temp")
    file(MAKE_DIRECTORY "${probe_temp}")
    set_tests_properties(tvbox_java_file tvbox_transport_init_error PROPERTIES
        ENVIRONMENT "TEMP=${probe_temp};TMP=${probe_temp};TEST_TEMP_DIR=${probe_temp}")
endif()

if(WIN32 AND TVBOX_HTTP_BACKEND STREQUAL "winhttp")
    add_executable(tvbox_winhttp_pool_probe winhttp_session_pool_probe.cpp)
    target_include_directories(tvbox_winhttp_pool_probe PRIVATE "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(tvbox_winhttp_pool_probe PRIVATE winhttp)
    add_test(NAME tvbox_winhttp_pool COMMAND tvbox_winhttp_pool_probe)
    set_tests_properties(tvbox_winhttp_pool PROPERTIES TIMEOUT 15)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME tvbox_okhttp_redirect
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/probe_okhttp_redirect.py"
                    $<TARGET_FILE:tvbox_java_spider_compat_probe>)
        set_tests_properties(tvbox_okhttp_redirect PROPERTIES TIMEOUT 15)
        # Java only assembles the offline smali fixture. All calls run in the native DLL.
        set(TVBOX_TEST_D2J_RUNTIME "${PROJECT_SOURCE_DIR}/analyzer-runtime/misatv/jvm/portable"
            CACHE PATH "Optional test runtime containing jre/bin/java.exe and d2j/")
        if(EXISTS "${TVBOX_TEST_D2J_RUNTIME}/jre/bin/java.exe" AND IS_DIRECTORY "${TVBOX_TEST_D2J_RUNTIME}/d2j")
            add_test(NAME tvbox_spider_base
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/probe_spider_detail_default.py"
                        "${TVBOX_TEST_D2J_RUNTIME}" $<TARGET_FILE:TVBoxCore>)
            set_tests_properties(tvbox_spider_base PROPERTIES TIMEOUT 45)
            add_test(NAME tvbox_loader_resources
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/probe_loader_resources.py"
                        "${TVBOX_TEST_D2J_RUNTIME}" $<TARGET_FILE:TVBoxCore>)
            set_tests_properties(tvbox_loader_resources PROPERTIES TIMEOUT 45)
            add_test(NAME tvbox_call_transport
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/probe_call_transport.py"
                        "${TVBOX_TEST_D2J_RUNTIME}" $<TARGET_FILE:TVBoxCore>)
            set_tests_properties(tvbox_call_transport PROPERTIES TIMEOUT 45)
            add_test(NAME tvbox_okhttp_phase_timeout
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/probe_okhttp_phase_timeout.py"
                        "${TVBOX_TEST_D2J_RUNTIME}" $<TARGET_FILE:TVBoxCore>)
            set_tests_properties(tvbox_okhttp_phase_timeout PROPERTIES TIMEOUT 45)
            add_test(NAME tvbox_worker_startup_download
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/probe_worker_url_parallel.py"
                        "${TVBOX_TEST_D2J_RUNTIME}" $<TARGET_FILE:TVBoxCore> --slow-init)
            add_test(NAME tvbox_worker_startup_delay
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/probe_android_startup_delay.py"
                        "${TVBOX_TEST_D2J_RUNTIME}" $<TARGET_FILE:TVBoxCore>)
            set_tests_properties(tvbox_worker_startup_download tvbox_worker_startup_delay PROPERTIES TIMEOUT 45)
        endif()
    endif()
endif()

if(WIN32)
    add_executable(tvbox_java_rsa_probe java_rsa_probe.cpp)
    target_link_libraries(tvbox_java_rsa_probe PRIVATE TVBoxCoreStatic)
    add_test(NAME tvbox_java_rsa COMMAND tvbox_java_rsa_probe)
endif()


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

add_executable(tvbox_native_linkage_probe native_linkage_probe.cpp)
target_link_libraries(tvbox_native_linkage_probe PRIVATE TVBoxCoreStatic)
set(TVBOX_TEST_NATIVE_LINKAGE_JAR "" CACHE FILEPATH "JAR containing assembled NativeLinkageProbe.smali fixture")
if(TVBOX_TEST_NATIVE_LINKAGE_JAR)
    add_test(NAME tvbox_native_linkage COMMAND tvbox_native_linkage_probe "${TVBOX_TEST_NATIVE_LINKAGE_JAR}")
endif()

add_executable(tvbox_executor_batch_probe executor_batch_probe.cpp)
target_link_libraries(tvbox_executor_batch_probe PRIVATE TVBoxCoreStatic)
set(TVBOX_TEST_EXECUTOR_BATCH_JAR "" CACHE FILEPATH "JAR containing assembled ExecutorBatchProbe.smali fixture")
if(TVBOX_TEST_EXECUTOR_BATCH_JAR)
    add_test(NAME tvbox_executor_batch COMMAND tvbox_executor_batch_probe "${TVBOX_TEST_EXECUTOR_BATCH_JAR}")
    set_tests_properties(tvbox_executor_batch PROPERTIES TIMEOUT 20)
elseif(Python3_Interpreter_FOUND AND EXISTS "${TVBOX_TEST_D2J_RUNTIME}/jre/bin/java.exe" AND IS_DIRECTORY "${TVBOX_TEST_D2J_RUNTIME}/d2j")
    add_test(NAME tvbox_executor_batch
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/probe_executor_batch.py"
                "${TVBOX_TEST_D2J_RUNTIME}" $<TARGET_FILE:tvbox_executor_batch_probe>)
    set_tests_properties(tvbox_executor_batch PROPERTIES TIMEOUT 45)
endif()

if(Python3_Interpreter_FOUND AND EXISTS "${TVBOX_TEST_D2J_RUNTIME}/jre/bin/java.exe" AND IS_DIRECTORY "${TVBOX_TEST_D2J_RUNTIME}/d2j")
    add_executable(tvbox_class_init_probe class_init_probe.cpp)
    target_link_libraries(tvbox_class_init_probe PRIVATE TVBoxCoreStatic)
    add_test(NAME tvbox_class_init
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/probe_executor_batch.py"
                "${TVBOX_TEST_D2J_RUNTIME}" $<TARGET_FILE:tvbox_class_init_probe>
                "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/class_init")
    set_tests_properties(tvbox_class_init PROPERTIES TIMEOUT 45)
    add_executable(tvbox_runtime_methods_probe runtime_methods_probe.cpp)
    target_link_libraries(tvbox_runtime_methods_probe PRIVATE TVBoxCore)
    add_test(NAME tvbox_runtime_methods
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/probe_executor_batch.py"
                "${TVBOX_TEST_D2J_RUNTIME}" $<TARGET_FILE:tvbox_runtime_methods_probe>
                "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/RuntimeMethods.smali")
    set_tests_properties(tvbox_runtime_methods PROPERTIES TIMEOUT 45)
    # The synthetic ELF is metadata only. Never pass it to the emulator build.
    if(NOT TVBOX_UNICORN_ROOT)
        find_program(TVBOX_FIXTURE_CLANG clang)
        find_program(TVBOX_FIXTURE_LLD ld.lld)
        if(TVBOX_FIXTURE_CLANG AND TVBOX_FIXTURE_LLD)
            add_test(NAME tvbox_jni_forwarder
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/probe_jni_forwarder.py"
                        "${TVBOX_TEST_D2J_RUNTIME}" $<TARGET_FILE:TVBoxCore>
                        "${TVBOX_FIXTURE_CLANG}" "${TVBOX_FIXTURE_LLD}")
            set_tests_properties(tvbox_jni_forwarder PROPERTIES TIMEOUT 45)
        endif()
    endif()
    add_test(NAME tvbox_payload_proxy
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/probe_payload_proxy.py"
                "${TVBOX_TEST_D2J_RUNTIME}" $<TARGET_FILE:TVBoxCore>)
    set_tests_properties(tvbox_payload_proxy PROPERTIES TIMEOUT 45)
endif()

# R30：curl 后端的真实 HTTPS 验收探针（不在 CTest 里自动跑，需要联网）。
if(WIN32 AND TVBOX_HTTP_BACKEND STREQUAL "curl")
    add_executable(tvbox_http_curl_probe http_curl_probe.cpp)
    target_include_directories(tvbox_http_curl_probe PRIVATE
        "${PROJECT_SOURCE_DIR}/src" "${TVBOX_HTTP_DEPS_ROOT}/curl/include" "${TVBOX_HTTP_DEPS_ROOT}/openssl/include")
    target_compile_definitions(tvbox_http_curl_probe PRIVATE CURL_STATICLIB)
    # TVBoxCoreStatic 已带全部依赖（包括静态 libcurl/OpenSSL），直接链接它即可；
    # 再显式带 curl/openssl 头目录是为了拿 OpenSSL SSL_get_version。
    target_link_libraries(tvbox_http_curl_probe PRIVATE TVBoxCoreStatic)

    # 本地验收探针（B1 gzip / 中间跳 Set-Cookie / B4 网盘 Cookie 匹配），配合 tests/local_gzip_server.py。
    add_executable(tvbox_curl_acceptance_probe curl_acceptance_probe.cpp)
    target_include_directories(tvbox_curl_acceptance_probe PRIVATE "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(tvbox_curl_acceptance_probe PRIVATE TVBoxCoreStatic)

    # 链路里的 libcurl 版本/功能位（B1：CURL_VERSION_LIBZ 必须为 1）。
    # 与 TVBoxCore 使用同一组静态库（libcurl.a + libssl.a + libcrypto.a + zlib）。
    add_executable(tvbox_curl_version_probe curl_version_probe.cpp)
    target_include_directories(tvbox_curl_version_probe PRIVATE "${TVBOX_HTTP_DEPS_ROOT}/curl/include")
    target_compile_definitions(tvbox_curl_version_probe PRIVATE CURL_STATICLIB)
    target_link_libraries(tvbox_curl_version_probe PRIVATE ${tvbox_dependencies})
endif()
