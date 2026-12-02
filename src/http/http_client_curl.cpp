#include "http/http_client.h"

#include <curl/curl.h>

#include <mutex>

#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

const char* kLogTag = "http";

std::once_flag g_init_once;
bool g_initialized = false;

// curl_slist 的 RAII 包装
struct CurlListGuard {
    curl_slist* list = nullptr;

    ~CurlListGuard() {
        if (list != nullptr) curl_slist_free_all(list);
    }

    void append(const std::string& line) {
        list = curl_slist_append(list, line.c_str());
    }
};

size_t writeCallback(char* data, size_t size, size_t count, void* userdata) {
    auto* buffer = static_cast<std::string*>(userdata);
    const size_t total = size * count;
    if (buffer != nullptr && total > 0) {
        buffer->append(data, total);
    }
    return total;
}

size_t headerCallback(char* data, size_t size, size_t count, void* userdata) {
    auto* response = static_cast<HttpResponse*>(userdata);
    const size_t total = size * count;
    if (response == nullptr) return total;

    std::string line(data, total);

    // 新的一次响应（重定向时会连续出现多个状态行），清掉上一轮的头
    if (line.compare(0, 5, "HTTP/") == 0) {
        response->clearHeaders();
        return total;
    }

    size_t colon = line.find(':');
    if (colon != std::string::npos) {
        std::string name = str::trim(line.substr(0, colon));
        std::string value = str::trim(line.substr(colon + 1));
        if (!name.empty()) {
            response->addHeader(name, value);
        }
    }
    return total;
}

} // namespace

HttpClient::HttpClient() {
    globalInit();
    handle_ = curl_easy_init();
    if (handle_ == nullptr) {
        TVBOX_LOGE(kLogTag, "curl_easy_init 失败");
    }
}

HttpClient::~HttpClient() {
    if (handle_ != nullptr) {
        curl_easy_cleanup(static_cast<CURL*>(handle_));
        handle_ = nullptr;
    }
}

void HttpClient::globalInit() {
    std::call_once(g_init_once, []() {
        const CURLcode code = curl_global_init(CURL_GLOBAL_DEFAULT);
        g_initialized = (code == CURLE_OK);
        if (!g_initialized) {
            TVBOX_LOGE(kLogTag, "curl_global_init 失败：%d", static_cast<int>(code));
        }
    });
}

void HttpClient::globalCleanup() {
    // 进程退出前调用；不调用也不会泄漏（libcurl 会由系统回收）
    curl_global_cleanup();
}

std::string HttpClient::versionText() {
    return std::string(curl_version());
}

void HttpClient::setDefaultHeader(const std::string& name, const std::string& value) {
    for (auto& header : default_headers_) {
        if (str::toLower(header.first) == str::toLower(name)) {
            header.second = value;
            return;
        }
    }
    default_headers_.emplace_back(name, value);
}

void HttpClient::clearDefaultHeaders() {
    default_headers_.clear();
}

void HttpClient::setUserAgent(const std::string& agent) {
    user_agent_ = agent;
}

void HttpClient::setTimeoutMs(int timeout_ms) {
    timeout_ms_ = timeout_ms;
}

void HttpClient::setVerifySsl(bool verify) {
    verify_ssl_ = verify;
}

void HttpClient::setCookie(const std::string& name, const std::string& value) {
    for (auto& cookie : cookies_) {
        if (cookie.first == name) {
            cookie.second = value;
            return;
        }
    }
    cookies_.emplace_back(name, value);
}

void HttpClient::clearCookies() {
    cookies_.clear();
}

void HttpClient::applyDefaults(HttpRequest& request) const {
    if (request.userAgent().empty()) {
        request.setUserAgent(user_agent_);
    }
    if (request.timeoutMs() <= 0) {
        request.setTimeoutMs(timeout_ms_);
    }
    request.setVerifySsl(request.verifySsl() && verify_ssl_);

    for (const auto& header : default_headers_) {
        request.addHeader(header.first, header.second);
    }

    if (request.cookie().empty() && !cookies_.empty()) {
        std::string cookie;
        for (const auto& entry : cookies_) {
            if (!cookie.empty()) cookie += "; ";
            cookie += entry.first + "=" + entry.second;
        }
        request.setCookie(cookie);
    }
}

void HttpClient::captureCookies(const HttpResponse& response) {
    for (const auto& header : response.headers()) {
        if (str::toLower(header.first) != "set-cookie") continue;

        // Set-Cookie: name=value; Path=/; ...
        size_t semicolon = header.second.find(';');
        std::string pair = (semicolon == std::string::npos)
                               ? header.second
                               : header.second.substr(0, semicolon);
        size_t equals = pair.find('=');
        if (equals == std::string::npos) continue;

        std::string name = str::trim(pair.substr(0, equals));
        std::string value = str::trim(pair.substr(equals + 1));
        if (!name.empty()) {
            setCookie(name, value);
        }
    }
}

HttpResponse HttpClient::perform(const HttpRequest& input) {
    HttpResponse response;

    CURL* curl = static_cast<CURL*>(handle_);
    if (curl == nullptr) {
        response.setError("CURL 句柄未初始化");
        return response;
    }

    HttpRequest request = input;
    applyDefaults(request);

    std::string url = request.fullUrl();
    if (url.empty()) {
        response.setError("URL 为空");
        return response;
    }

    curl_easy_reset(curl);

    std::string body_buffer;
    char error_buffer[CURL_ERROR_SIZE] = {0};
    CurlListGuard header_list;

    for (const auto& header : request.headers()) {
        header_list.append(header.first + ": " + header.second);
    }

    const std::string& body = request.body();
    if (request.method() == HttpMethod::POST) {
        bool has_content_type = false;
        for (const auto& header : request.headers()) {
            if (str::toLower(header.first) == "content-type") {
                has_content_type = true;
                break;
            }
        }
        if (!has_content_type && !request.contentType().empty()) {
            header_list.append("Content-Type: " + request.contentType());
        } else if (!has_content_type) {
            // Suppress libcurl's automatic form Content-Type for untyped bodies.
            header_list.append("Content-Type:");
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error_buffer);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body_buffer);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerCallback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response);

    const long timeout = request.timeoutMs() > 0 ? request.timeoutMs() : timeout_ms_;
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, timeout < 5000 ? timeout : 5000L);

    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, request.followRedirects() ? 1L : 0L);
    if (!request.followSslRedirects()) {
        const bool secure = str::startsWith(str::toLower(url), "https://");
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, secure ? "https" : "http");
#else
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, secure ? CURLPROTO_HTTPS : CURLPROTO_HTTP);
#endif
    }
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);

    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, request.verifySsl() ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, request.verifySsl() ? 2L : 0L);

    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");    // 自动解压 gzip/deflate

    if (!request.userAgent().empty()) {
        curl_easy_setopt(curl, CURLOPT_USERAGENT, request.userAgent().c_str());
    }
    if (!request.cookie().empty()) {
        curl_easy_setopt(curl, CURLOPT_COOKIE, request.cookie().c_str());
    }
    if (!request.proxy().empty()) {
        curl_easy_setopt(curl, CURLOPT_PROXY, request.proxy().c_str());
    }
    if (header_list.list != nullptr) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list.list);
    }

    switch (request.method()) {
        case HttpMethod::GET:
            curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
            break;

        case HttpMethod::POST:
            curl_easy_setopt(curl, CURLOPT_POST, 1L);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
            break;

        case HttpMethod::HEAD:
            curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
            break;
    }

    const CURLcode code = curl_easy_perform(curl);

    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    const bool stopped_redirect = code == CURLE_UNSUPPORTED_PROTOCOL && !request.followSslRedirects() &&
        status >= 300 && status < 400 && !response.header("Location").empty();
    if (code != CURLE_OK && !stopped_redirect) {
        const char* detail = (error_buffer[0] != '\0') ? error_buffer : curl_easy_strerror(code);
        response.setError(std::string(detail != nullptr ? detail : "未知错误"));
        response.setStatusCode(0);
        TVBOX_LOGD(kLogTag, "curl transport error=%d", static_cast<int>(code));
        return response;
    }

    response.setStatusCode(status);

    char* effective = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective);
    if (effective != nullptr) {
        response.setEffectiveUrl(effective);
    }

    response.setBody(std::move(body_buffer));
    captureCookies(response);

    TVBOX_LOGD(kLogTag, "curl status=%ld bytes=%zu", status, response.body().size());
    return response;
}

HttpResponse HttpClient::get(const std::string& url) {
    HttpRequest request(url);
    request.setMethod(HttpMethod::GET);
    return perform(request);
}

HttpResponse HttpClient::performResolved(const HttpRequest&, const DnsLookup&, const BlockingIo&) {
    HttpResponse response;
    response.setError("Custom DNS transport requires the WinHTTP backend");
    return response;
}

HttpResponse HttpClient::post(const std::string& url, const std::string& body,
                              const std::string& content_type) {
    HttpRequest request(url);
    request.setMethod(HttpMethod::POST);
    request.setBody(body, content_type);
    return perform(request);
}

} // namespace tvbox
