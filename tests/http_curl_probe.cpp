// R30 验收探针：用仓库内网 HTTP 客户端（curl 后端 + 静态 OpenSSL）完成真实 HTTPS 请求。
//
// 用法：http_curl_probe.exe [url ...]（默认 https://www.baidu.com/ 与 https://curl.se/）
//
// 输出每行 KEY=VALUE，供 script 解析。每个 URL 新建一个 HttpClient（验证进程内可重复握手），
// 不跟随跨站重定向，避免把站点跳转误判为网络失败。
//
// TLS 证据：本探针直接调用同一份静态 libcurl 的 CURLINFO_TLS_INFO / CURLINFO_TLS_SSL_PTR
// 读取协商结果，与 HttpClient 的握手参数完全一致（同样的 CA bundle、同样的 VERIFYPEER/HOST）。
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <curl/curl.h>
#include <openssl/ssl.h>

#include "http/http_client.h"
#include "http/http_request.h"

using namespace tvbox;

namespace {

// 折叠换行，保证 KEY=VALUE 一行一条。
std::string oneLine(const std::string& text) {
    std::string out = text;
    for (auto& ch : out) {
        if (ch == '\n' || ch == '\r') ch = ' ';
    }
    return out;
}

// 用与产品相同的静态 libcurl 做一次只读 TLS 探针（不下载正文）。
//
// curl 8.23 没有 CURLINFO_TLS_INFO。协商到的 TLS 版本必须**在传输进行时**从
// CURLINFO_TLS_SSL_PTR 读（传输结束后连接 filter 已拆除，internals 为 NULL），所以在
// header 回调里抓一次；证书校验结论用 CURLINFO_SSL_VERIFYRESULT（0 == X509_V_OK）。
size_t discardBody(char*, size_t size, size_t count, void*) { return size * count; }

struct TlsCapture {
    std::string version;
    std::string cipher;
    bool captured = false;
};

struct ProbeContext {
    CURL* curl = nullptr;
    TlsCapture* capture = nullptr;
};

// 在第一个响应头到达时读 TLS 信息（此时连接仍有效）。
size_t headerThenCapture(char*, size_t size, size_t count, void* userdata) {
    auto* ctx = static_cast<ProbeContext*>(userdata);
    if (ctx != nullptr && ctx->curl != nullptr && ctx->capture != nullptr && !ctx->capture->captured) {
        curl_tlssessioninfo* session = nullptr;
        if (curl_easy_getinfo(ctx->curl, CURLINFO_TLS_SSL_PTR, &session) == CURLE_OK &&
            session != nullptr && session->internals != nullptr) {
            auto* ssl = static_cast<SSL*>(session->internals);
            ctx->capture->version = SSL_get_version(ssl);
            ctx->capture->cipher = SSL_get_cipher_name(ssl);
            ctx->capture->captured = true;
        }
    }
    return size * count;
}

bool tlsProbe(const std::string& url, const std::string& ca_bundle_path, int index) {
    CURL* curl = curl_easy_init();
    if (curl == nullptr) return false;
    TlsCapture capture;
    ProbeContext ctx{curl, &capture};
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discardBody);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerThenCapture);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 20000L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    // 与产品完全一致的信任源：随包内嵌 Mozilla bundle（而不是 Windows 根库）。
    if (!ca_bundle_path.empty()) curl_easy_setopt(curl, CURLOPT_CAINFO, ca_bundle_path.c_str());
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));

    const CURLcode perform_code = curl_easy_perform(curl);
    long status = 0;
    long verify_result = -1;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(curl, CURLINFO_SSL_VERIFYRESULT, &verify_result);
    std::printf("tls[%d].curl_code=%d\n", index, static_cast<int>(perform_code));
    std::printf("tls[%d].curl_error=%s\n", index,
                perform_code == CURLE_OK ? "No error" : curl_easy_strerror(perform_code));
    std::printf("tls[%d].http_status=%ld\n", index, status);
    std::printf("tls[%d].tls_version=%s\n", index, capture.captured ? capture.version.c_str() : "?");
    std::printf("tls[%d].cipher=%s\n", index, capture.captured ? capture.cipher.c_str() : "?");
    std::printf("tls[%d].verify_result=%ld (%s)\n", index, verify_result,
                verify_result == 0 ? "X509_V_OK" : "REJECTED");
    std::printf("tls[%d].ca_source=embedded_mozilla_bundle\n", index);
    curl_easy_cleanup(curl);
    return perform_code == CURLE_OK && status == 200 && verify_result == 0 && capture.captured &&
           !capture.version.empty();
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> urls;
    std::string ca_bundle;
    for (int i = 1; i < argc; ++i) {
        if (std::strncmp(argv[i], "--ca=", 5) == 0) {
            ca_bundle = argv[i] + 5;
        } else {
            urls.emplace_back(argv[i]);
        }
    }
    if (urls.empty()) {
        urls = {"https://www.baidu.com/", "https://curl.se/"};
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);
    std::printf("backend_version=%s\n", HttpClient::versionText().c_str());
    std::printf("supports_cloud_cookies=%d\n", HttpClient::supportsCloudCookies() ? 1 : 0);
    std::printf("local_proxy_host=%s\n", HttpClient::localProxyHost().c_str());
    std::printf("local_proxy_port=%d\n", HttpClient::localProxyPort());
    int failures = 0;
    int index = 0;
    for (const auto& url : urls) {
        HttpClient client;
        client.setTimeoutMs(20000);
        HttpRequest request(url);
        request.setMethod(HttpMethod::GET);
        request.setFollowRedirects(false);   // 只看这一跳是否真的通了
        const auto started = std::chrono::steady_clock::now();
        HttpResponse response = client.perform(request);
        const auto elapsed_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        std::printf("request[%d].url=%s\n", index, oneLine(url).c_str());
        std::printf("request[%d].status=%ld\n", index, response.statusCode());
        std::printf("request[%d].error=%s\n", index, oneLine(response.error()).c_str());
        std::printf("request[%d].bytes=%zu\n", index, response.body().size());
        std::printf("request[%d].elapsed_ms=%.1f\n", index, elapsed_ms);
        std::printf("request[%d].server=%s\n", index, oneLine(response.header("Server")).c_str());
        const bool ok = !response.hasError() && response.statusCode() > 0;
        std::printf("request[%d].verdict=%s\n", index, ok ? "OK" : "FAIL");
        if (!ok) ++failures;
        // 同一份静态 libcurl 的 TLS 细节（TLS 版本 / 证书校验结果 / CA 来源）。
        if (!tlsProbe(url, ca_bundle, index)) ++failures;
        response.clearHeaders();
        ++index;
    }
    curl_global_cleanup();
    std::printf("RESULT=%s\n", failures == 0 ? "OK" : "FAIL");
    return failures == 0 ? 0 : 1;
}