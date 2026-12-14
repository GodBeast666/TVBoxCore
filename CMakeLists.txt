cmake_minimum_required(VERSION 3.15)
project(TVBoxCore VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

if(MSVC)
    add_compile_options(/utf-8)
elseif(MINGW)
    # 配合链接期 --gc-sections 裁剪未引用代码；同样作用于 FetchContent 引入的依赖
    add_compile_options(-ffunction-sections -fdata-sections)
endif()

option(TVBOX_TRACE_SPIDER_RECEIVERS "Log Spider catalog method receivers in diagnostic builds" OFF)
if(TVBOX_TRACE_SPIDER_RECEIVERS)
    add_compile_definitions(TVBOX_TRACE_SPIDER_RECEIVERS=1)
endif()

option(TVBOX_BUILD_TESTS "Build C API regression probes" ON)
option(TVBOX_ENABLE_JSAPI "Build optional JS helper functions with Gumbo" OFF)
option(TVBOX_ENABLE_PYTHON "Build optional Python bridge" OFF)
set(TVBOX_TEST_JAR "" CACHE FILEPATH "DEX JAR containing the ContractSpider and LegacySearchSpider fixtures")
set(TVBOX_TEST_HOST_JAR "" CACHE FILEPATH "DEX JAR containing the HostExtensionSpider fixture")

set(TVBOX_HTTP_BACKEND "" CACHE STRING "HTTP backend (winhttp or curl)")
set_property(CACHE TVBOX_HTTP_BACKEND PROPERTY STRINGS winhttp curl)
if(TVBOX_HTTP_BACKEND STREQUAL "")
    if(WIN32)
        set(TVBOX_HTTP_BACKEND winhttp)
    else()
        set(TVBOX_HTTP_BACKEND curl)
    endif()
endif()

# curl 后端使用本地静态构建的 libcurl + OpenSSL（scripts/build_openssl_static.ps1、
# scripts/build_curl_static.ps1 产出），不依赖 find_package(CURL) / 系统 libcurl。
# TLS 后端必须是 OpenSSL：本机 WinHTTP/Schannel 的 ACL 调用恒失败，而 Schannel 版
# libcurl 走的是同一套 SSPI 路径。
set(TVBOX_HTTP_DEPS_ROOT "" CACHE PATH "Directory with curl/{include,lib} and openssl/{include,lib} for TVBOX_HTTP_BACKEND=curl")
if(TVBOX_HTTP_DEPS_ROOT)
    set(_tvbox_http_deps_root "${TVBOX_HTTP_DEPS_ROOT}")
else()
    set(_tvbox_http_deps_root "${CMAKE_CURRENT_SOURCE_DIR}/build/third-party")
endif()

if(TVBOX_HTTP_BACKEND STREQUAL "winhttp" AND WIN32)
    list(APPEND tvbox_dependencies winhttp shlwapi)
elseif(TVBOX_HTTP_BACKEND STREQUAL "curl")
    set(_tvbox_curl_lib "${_tvbox_http_deps_root}/curl/lib/libcurl.a")
    set(_tvbox_ssl_lib "${_tvbox_http_deps_root}/openssl/lib/libssl.a")
    set(_tvbox_crypto_lib "${_tvbox_http_deps_root}/openssl/lib/libcrypto.a")
    foreach(_dep IN ITEMS
            "${_tvbox_http_deps_root}/curl/include/curl/curl.h"
            "${_tvbox_curl_lib}" "${_tvbox_ssl_lib}" "${_tvbox_crypto_lib}")
        if(NOT EXISTS "${_dep}")
            message(FATAL_ERROR
                "TVBOX_HTTP_BACKEND=curl requires the static libcurl+OpenSSL build; missing:\n  ${_dep}\n"
                "Run (no system packages needed):\n"
                "  python scripts/fetch_http_backend_deps.py\n"
                "  powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build_openssl_static.ps1\n"
                "  powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build_curl_static.ps1\n"
                "or point TVBOX_HTTP_DEPS_ROOT at an existing dependency root.")
        endif()
    endforeach()
    set(TVBOX_HTTP_DEPS_ROOT "${_tvbox_http_deps_root}" CACHE PATH "curl/openssl dependency root" FORCE)
    add_compile_definitions(TVBOX_HTTP_BACKEND_CURL=1)
    list(APPEND tvbox_dependencies
        "${_tvbox_curl_lib}" "${_tvbox_ssl_lib}" "${_tvbox_crypto_lib}")

    # 系统根证书库在本机不可用（CertOpenSystemStoreW 失败，GLE 5 → CURLSSLOPT_NATIVE_CA
    # 导入零锚点、握手 60），因此随包内嵌 Mozilla CA bundle（仅数据，只读字符串表编译进 DLL），
    # 证书校验保持开启。与系统/企业根库不等价，见 THIRD-PARTY-NOTICES.md。
    set(_tvbox_ca_bundle "${_tvbox_http_deps_root}/ca/cacert.pem")
    set(_tvbox_ca_inc "${CMAKE_BINARY_DIR}/generated/tvbox_ca_bundle.inc")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND AND EXISTS "${_tvbox_ca_bundle}")
        set(_tvbox_ca_command "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_ca_bundle.py"
            --bundle "${_tvbox_ca_bundle}" --output "${_tvbox_ca_inc}")
    elseif(EXISTS "${_tvbox_ca_inc}")
        set(_tvbox_ca_command "${CMAKE_COMMAND}" -E echo "${_tvbox_ca_inc} is pre-generated")
    else()
        message(FATAL_ERROR
            "TVBOX_HTTP_BACKEND=curl needs an embedded CA bundle: run\n"
            "  python scripts/fetch_ca_bundle.py\n"
            "then either install Python for CMake or commit ${_tvbox_ca_inc}.")
    endif()
    add_custom_command(OUTPUT "${_tvbox_ca_inc}"
        COMMAND ${_tvbox_ca_command}
        DEPENDS "${_tvbox_ca_bundle}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_ca_bundle.py"
        COMMENT "Embedding Mozilla CA bundle for the curl backend"
        VERBATIM)
    add_custom_target(tvbox_ca_bundle_embed DEPENDS "${_tvbox_ca_inc}")
    set_source_files_properties("${_tvbox_ca_inc}" PROPERTIES GENERATED TRUE)
else()
    message(FATAL_ERROR "Unsupported HTTP backend: ${TVBOX_HTTP_BACKEND}")
endif()
if(WIN32)
    list(APPEND tvbox_dependencies ws2_32 crypt32 bcrypt shell32 normaliz)
    if(TVBOX_HTTP_BACKEND STREQUAL "curl")
        # libcurl (USE_WIN32_CRYPTO: Advapi32 hashing, Crypt32 native-CA store) and
        # OpenSSL (ws2_32 in BIO_sock, crypt32 in the RNG/entropy providers), plus
        # iphlpapi for if_nametoindex() used by libcurl's fastopen path.
        list(APPEND tvbox_dependencies advapi32 iphlpapi)
    endif()
endif()

set(TVBOX_UNICORN_ROOT "" CACHE PATH "Installed Unicorn 2.1.4 native SDK for ARM64 JNI execution")
if(TVBOX_UNICORN_ROOT)
    find_path(TVBOX_UNICORN_INCLUDE unicorn/unicorn.h PATHS "${TVBOX_UNICORN_ROOT}/include" NO_DEFAULT_PATH REQUIRED)
    if(MINGW)
        find_file(TVBOX_UNICORN_LIBRARY unicorn.dll PATHS "${TVBOX_UNICORN_ROOT}/lib" NO_DEFAULT_PATH REQUIRED)
    else()
        find_library(TVBOX_UNICORN_LIBRARY unicorn PATHS "${TVBOX_UNICORN_ROOT}/lib" NO_DEFAULT_PATH REQUIRED)
    endif()
    if(WIN32)
        find_file(TVBOX_UNICORN_RUNTIME unicorn.dll PATHS "${TVBOX_UNICORN_ROOT}/lib" "${TVBOX_UNICORN_ROOT}/bin" NO_DEFAULT_PATH REQUIRED)
        set(runtime_dir "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
        if(CMAKE_CONFIGURATION_TYPES)
            string(APPEND runtime_dir "/$<CONFIG>")
        endif()
        add_custom_target(tvbox_unicorn_runtime
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${runtime_dir}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${TVBOX_UNICORN_RUNTIME}" "${runtime_dir}/unicorn.dll"
            VERBATIM)
        install(FILES "${TVBOX_UNICORN_RUNTIME}" DESTINATION bin)
    endif()
    list(APPEND tvbox_dependencies "${TVBOX_UNICORN_LIBRARY}")
    add_compile_definitions(TVBOX_ARM64_JNI=1)
endif()

include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
set(ZLIB_BUILD_TESTING OFF CACHE INTERNAL "Disable bundled zlib tests")
set(ZLIB_BUILD_SHARED OFF CACHE INTERNAL "Build zlib into TVBoxCore")
set(ZLIB_BUILD_STATIC ON CACHE INTERNAL "Build the zlib static library")
set(ZLIB_INSTALL OFF CACHE INTERNAL "Install TVBoxCore only")
FetchContent_Declare(zlib
    URL https://zlib.net/fossils/zlib-1.3.2.tar.gz
        https://github.com/madler/zlib/releases/download/v1.3.2/zlib-1.3.2.tar.gz
    URL_HASH SHA256=bb329a0a2cd0274d05519d61c667c062e06990d72e125ee2dfa8de64f0119d16
)
FetchContent_MakeAvailable(zlib)
list(APPEND tvbox_dependencies ZLIB::ZLIBSTATIC)

# LibTomMath 1.3.0 (Unlicense), linked statically for java.math.BigInteger.
FetchContent_Declare(libtommath
    URL https://codeload.github.com/libtom/libtommath/tar.gz/refs/tags/v1.3.0
    URL_HASH SHA256=6d099e93ff00fa9b18346f4bcd97dcc48c3e91286f7e16c4ac5515a7171c3149
    SOURCE_SUBDIR tvbox-static-only
)
FetchContent_MakeAvailable(libtommath)
function(tvbox_add_libtommath)
    include("${libtommath_SOURCE_DIR}/sources.cmake")
    list(TRANSFORM SOURCES PREPEND "${libtommath_SOURCE_DIR}/")
    add_library(tvbox_tommath STATIC ${SOURCES})
    target_include_directories(tvbox_tommath PUBLIC "${libtommath_SOURCE_DIR}")
endfunction()
tvbox_add_libtommath()
list(APPEND tvbox_dependencies tvbox_tommath)

# Nayuki QR-Code-generator 1.8.0 (MIT), C++ encoder only.
FetchContent_Declare(qrcodegen
    URL https://codeload.github.com/nayuki/QR-Code-generator/tar.gz/refs/tags/v1.8.0
    URL_HASH SHA256=2ec0a4d33d6f521c942eeaf473d42d5fe139abcfa57d2beffe10c5cf7d34ae60
    SOURCE_SUBDIR tvbox-static-only
)
FetchContent_MakeAvailable(qrcodegen)
add_library(tvbox_qrcode STATIC "${qrcodegen_SOURCE_DIR}/cpp/qrcodegen.cpp")
target_include_directories(tvbox_qrcode PUBLIC "${qrcodegen_SOURCE_DIR}/cpp")
list(APPEND tvbox_dependencies tvbox_qrcode)

# Lexbor 2.6.0 provides the native HTML5 tree builder and CSS selector engine.
set(LEXBOR_BUILD_SHARED OFF CACHE BOOL "Build Lexbor shared library" FORCE)
set(LEXBOR_BUILD_STATIC ON CACHE BOOL "Build Lexbor static library" FORCE)
set(LEXBOR_BUILD_TESTS OFF CACHE BOOL "Build Lexbor tests" FORCE)
set(LEXBOR_BUILD_EXAMPLES OFF CACHE BOOL "Build Lexbor examples" FORCE)
set(LEXBOR_BUILD_UTILS OFF CACHE BOOL "Build Lexbor utilities" FORCE)
FetchContent_Declare(lexbor
    URL https://codeload.github.com/lexbor/lexbor/tar.gz/refs/tags/v2.6.0
    URL_HASH SHA256=E9BB1AA8027AB92F11D5E8E6E7DC9B7BD632248C11A288EEC95ADE97BB7951A3
)
FetchContent_MakeAvailable(lexbor)
list(APPEND tvbox_dependencies lexbor_static)
if(TVBOX_ENABLE_PYTHON)
    find_package(Python3 REQUIRED COMPONENTS Development)
    list(APPEND tvbox_dependencies Python3::Python)
endif()
if(TVBOX_ENABLE_JSAPI)
    find_path(TVBOX_GUMBO_INCLUDE_DIR NAMES gumbo.h)
    find_library(TVBOX_GUMBO_LIBRARY NAMES gumbo)
    if(NOT TVBOX_GUMBO_INCLUDE_DIR OR NOT TVBOX_GUMBO_LIBRARY)
        message(FATAL_ERROR "TVBOX_ENABLE_JSAPI requires a Gumbo header and library")
    endif()
    list(APPEND tvbox_dependencies "${TVBOX_GUMBO_LIBRARY}")
endif()

set(tvbox_components core dex interpreter html runtime spider python http json utils platform)
if(TVBOX_ENABLE_JSAPI)
    list(APPEND tvbox_components jsapi)
endif()
foreach(component IN LISTS tvbox_components)
    add_subdirectory(src/${component})
    list(APPEND tvbox_objects $<TARGET_OBJECTS:${component}_obj>)
endforeach()

if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # Also applies to the standalone native probes added below.
    add_link_options(-static -Wl,--gc-sections)
    # 仅发布配置去除符号表：Debug 保留符号，便于调试
    add_link_options($<$<NOT:$<CONFIG:Debug>>:-s>)
endif()

add_library(TVBoxCore SHARED src/core/tvbox_api.cpp ${tvbox_objects})
target_compile_definitions(TVBoxCore PRIVATE TVBOX_EXPORTS)
set_target_properties(TVBoxCore PROPERTIES DEBUG_POSTFIX d)
if(WIN32)
    set_target_properties(TVBoxCore PROPERTIES PREFIX "")

endif()

add_library(TVBoxCoreStatic STATIC src/core/tvbox_api.cpp ${tvbox_objects})
target_compile_definitions(TVBoxCoreStatic PUBLIC TVBOX_STATIC)
if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    include(CheckIPOSupported)
    check_ipo_supported(RESULT tvbox_has_ipo LANGUAGES CXX)
    if(tvbox_has_ipo)
        set_property(TARGET interpreter_obj runtime_obj TVBoxCore TVBoxCoreStatic
            PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    endif()
endif()
target_include_directories(TVBoxCoreStatic PUBLIC "${PROJECT_SOURCE_DIR}/src")

foreach(target IN ITEMS TVBoxCore TVBoxCoreStatic)
    target_include_directories(${target}
        PUBLIC "${PROJECT_SOURCE_DIR}/include"
        PRIVATE "${PROJECT_SOURCE_DIR}/src"
    )
    if(TARGET tvbox_unicorn_runtime)
        add_dependencies(${target} tvbox_unicorn_runtime)
    endif()
    target_link_libraries(${target} PRIVATE ${tvbox_dependencies})
endforeach()

install(TARGETS TVBoxCore RUNTIME DESTINATION bin LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)
install(FILES include/tvbox_core.h DESTINATION include)
if(MSVC)
    install(FILES "$<TARGET_PDB_FILE:TVBoxCore>" DESTINATION bin CONFIGURATIONS Debug OPTIONAL)
elseif(WIN32)
    install(FILES "$<TARGET_FILE_DIR:TVBoxCore>/TVBoxCored.pdb"
            DESTINATION bin CONFIGURATIONS Debug OPTIONAL)
endif()

if(TVBOX_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
