if(TVBOX_HTTP_BACKEND STREQUAL "winhttp")
    set(TVBOX_HTTP_IMPL http_client_winhttp.cpp)
else()
    set(TVBOX_HTTP_IMPL http_client_curl.cpp)
endif()

message(STATUS "TVBoxCore: HTTP 后端 = ${TVBOX_HTTP_BACKEND}")

add_library(http_obj OBJECT
    cloud_cookies.cpp
    transfer_audit.cpp
    dns_message.cpp
    maccms_search.cpp
    pow_challenge.cpp
    pow_rsw.cpp
    ${TVBOX_HTTP_IMPL}
    # Backend-independent HttpClient statics (local-proxy configuration), shared so a
    # curl-backend build links without duplicating them in both transports.
    http_locals.cpp
    http_request.cpp
    http_response.cpp
)

target_include_directories(http_obj PUBLIC ${CMAKE_SOURCE_DIR}/src)
# RSW 站点校验要在原生侧算 x^(2^t) mod N，复用 java.math.BigInteger 已在用的 LibTomMath。
target_link_libraries(http_obj PRIVATE tvbox_tommath)

if(TVBOX_HTTP_BACKEND STREQUAL "curl")
    # Static libcurl + static OpenSSL (both built by scripts/, no system packages, no
    # Schannel) + zlib.  Build notes: build/source-analysis/iyouhun-goal/handoff/
    # R30-CURL-BACKEND.md; third-party licences: THIRD-PARTY-NOTICES.md.
    target_include_directories(http_obj PRIVATE "${TVBOX_HTTP_DEPS_ROOT}/curl/include")
    target_compile_definitions(http_obj PRIVATE CURL_STATICLIB)
    # Embedded Mozilla CA bundle (generated at configure time by scripts/embed_ca_bundle.py):
    # keeps certificate verification on without a data file next to the DLL and without
    # touching the (unreadable here) Windows certificate store.  CURLSSLOPT_NATIVE_CA is
    # NOT used: the system store cannot be opened on the target host.
    if(_tvbox_ca_inc)
        add_dependencies(http_obj tvbox_ca_bundle_embed)
        target_include_directories(http_obj PRIVATE "${CMAKE_BINARY_DIR}/generated")
        target_compile_definitions(http_obj PRIVATE TVBOX_EMBEDDED_CA_BUNDLE=1)
    endif()
endif()
