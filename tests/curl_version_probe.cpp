// R30 验收探针：打印静态 libcurl 的功能位（zlib / TLS 后端 / HTTP2 等）。
//
// 目的：确认 B1（-DCURL_ZLIB=ON）真的进了最终链接的 libcurl.a，而不是只在构建日志里。
// 全静态链接，与 TVBoxCore.dll 使用同一份 libcurl.a + libssl.a + libcrypto.a + libzs.a。
//
// 用法：tvbox_curl_version_probe.exe
#include <cstdio>
#include <string>

#include <curl/curl.h>

int main() {
    const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
    if (info == nullptr) {
        std::printf("RESULT=FAIL\n");
        return 1;
    }
    std::printf("curl_version=%s\n", info->version ? info->version : "?");
    std::printf("ssl_backend=%s\n", info->ssl_version ? info->ssl_version : "?");
    std::printf("libz_version=%s\n", info->libz_version ? info->libz_version : "(none)");
    std::printf("CURL_VERSION_LIBZ=%d\n", (info->features & CURL_VERSION_LIBZ) ? 1 : 0);
    std::printf("CURL_VERSION_SSL=%d\n", (info->features & CURL_VERSION_SSL) ? 1 : 0);
    std::printf("CURL_VERSION_THREADSAFE=%d\n", (info->features & CURL_VERSION_THREADSAFE) ? 1 : 0);
    std::printf("CURL_VERSION_ASYNCHDNS=%d\n", (info->features & CURL_VERSION_ASYNCHDNS) ? 1 : 0);
    std::printf("CURL_VERSION_IPV6=%d\n", (info->features & CURL_VERSION_IPV6) ? 1 : 0);
    std::printf("CURL_VERSION_HTTP2=%d\n", (info->features & CURL_VERSION_HTTP2) ? 1 : 0);
    std::printf("protocols=");
    for (int i = 0; info->protocols && info->protocols[i] != nullptr; ++i) {
        std::printf("%s%s", i == 0 ? "" : ",", info->protocols[i]);
    }
    std::printf("\n");
    const bool ok = (info->features & CURL_VERSION_LIBZ) != 0 &&
                    (info->features & CURL_VERSION_SSL) != 0 &&
                    info->ssl_version != nullptr && std::string(info->ssl_version).find("OpenSSL") != std::string::npos;
    std::printf("RESULT=%s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}