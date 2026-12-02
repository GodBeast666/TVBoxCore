// HTTP 客户端 —— WinHTTP 后端（Windows 自带，无需 libcurl）
//
// 与 libcurl 后端实现同一套 HttpClient 接口，由 CMake 二选一编译。
#include "http/http_client.h"

#ifdef _WIN32

#include <windows.h>
#include <winhttp.h>
#include <shlwapi.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

#include "utils/inflate.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

const char* kLogTag = "http";

std::wstring toWide(const std::string& text) {
    if (text.empty()) return std::wstring();
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (length <= 0) return std::wstring();
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), length);
    if (!wide.empty() && wide.back() == L'\0') wide.pop_back();
    return wide;
}

std::string fromWide(const std::wstring& text) {
    if (text.empty()) return std::string();
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr,
                                           nullptr);
    if (length <= 0) return std::string();
    std::string utf8(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, utf8.data(), length, nullptr, nullptr);
    if (!utf8.empty() && utf8.back() == '\0') utf8.pop_back();
    return utf8;
}

// 拆解 URL：WinHTTP 需要分开传 host / port / path
struct UrlParts {
    bool valid = false;
    bool secure = false;
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = 0;
};

UrlParts crackUrl(const std::string& url) {
    UrlParts parts;

    const std::wstring wide = toWide(url);
    if (wide.empty()) return parts;

    URL_COMPONENTS components{};
    components.dwStructSize = sizeof(components);
    components.dwSchemeLength = static_cast<DWORD>(-1);
    components.dwHostNameLength = static_cast<DWORD>(-1);
    components.dwUrlPathLength = static_cast<DWORD>(-1);
    components.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &components)) return parts;

    parts.secure = (components.nScheme == INTERNET_SCHEME_HTTPS);
    parts.host.assign(components.lpszHostName, components.dwHostNameLength);
    parts.port = components.nPort;
    parts.path.assign(components.lpszUrlPath, components.dwUrlPathLength);

    if (components.lpszExtraInfo != nullptr && components.dwExtraInfoLength > 0) {
        parts.path.append(components.lpszExtraInfo, components.dwExtraInfoLength);
    }

    parts.valid = !parts.host.empty();
    return parts;
}

std::string upgradeHttpRedirectToHttps(std::string url, const UrlParts& parts) {
    constexpr char kHttpPrefix[] = "http://";
    if (parts.secure || url.compare(0, sizeof(kHttpPrefix) - 1, kHttpPrefix) != 0) return url;

    url.replace(0, sizeof(kHttpPrefix) - 1, "https://");
    if (parts.port == INTERNET_DEFAULT_HTTP_PORT) {
        const size_t authority_start = sizeof("https://") - 1;
        const size_t authority_end = url.find_first_of("/?#", authority_start);
        const size_t end = authority_end == std::string::npos ? url.size() : authority_end;
        if (end >= authority_start + 3 && url.compare(end - 3, 3, ":80") == 0) {
            url.erase(end - 3, 3);
        }
    }
    return url;
}

DWORD setResolutionHost(HINTERNET handle, const std::string& target) {
    if (target.empty()) return ERROR_SUCCESS;
    const auto wide = toWide(target);
    if (wide.empty()) return ERROR_INVALID_PARAMETER;
    // WinHTTP keeps the request hostname for the HTTP Host and TLS identity.
    if (!WinHttpSetOption(handle, WINHTTP_OPTION_RESOLUTION_HOSTNAME,
            const_cast<wchar_t*>(wide.c_str()), static_cast<DWORD>((wide.size() + 1) * sizeof(wchar_t)))) {
        return GetLastError();
    }
    return ERROR_SUCCESS;
}

DWORD setResolutionHost(HINTERNET handle, const DnsOverrides& overrides, const UrlParts& url) {
    const auto target = overrides.target(fromWide(url.host));
    TVBOX_LOGD(kLogTag, "WinHTTP DNS override matched=%d", !target.empty());
    return setResolutionHost(handle, target);
}

struct RedirectDns {
    const DnsOverrides& overrides;
    std::atomic<DWORD> error{ERROR_SUCCESS};
};

void CALLBACK updateResolutionHost(HINTERNET handle, DWORD_PTR context, DWORD status,
                                   void* info, DWORD) noexcept {
    if (status != WINHTTP_CALLBACK_STATUS_REDIRECT || !context || !info) return;
    auto& dns = *reinterpret_cast<RedirectDns*>(context);
    try {
        const auto* text = static_cast<const wchar_t*>(info);
        const auto parts = crackUrl(fromWide(text));
        const DWORD error = parts.valid ? setResolutionHost(handle, dns.overrides, parts) : ERROR_INVALID_PARAMETER;
        if (error != ERROR_SUCCESS) dns.error.store(error);
    } catch (...) {
        dns.error.store(ERROR_NOT_ENOUGH_MEMORY);
    }
}

// gzip 容器去掉头尾（尾部 CRC/ISIZE 由 inflateRaw 自行忽略）
bool inflateGzip(const std::string& input, std::string& output) {
    if (input.size() < 18) return false;
    const auto* data = reinterpret_cast<const uint8_t*>(input.data());

    if (data[0] != 0x1F || data[1] != 0x8B || data[2] != 0x08) return false;

    const uint8_t flags = data[3];
    if ((flags & 0xE0) != 0) return false;

    const size_t payload_end = input.size() - 8;
    size_t offset = 10;
    if (offset > payload_end) return false;

    if ((flags & 0x04) != 0) {                                 // FEXTRA
        if (payload_end - offset < 2) return false;
        const size_t extra = static_cast<size_t>(data[offset]) |
                             (static_cast<size_t>(data[offset + 1]) << 8);
        offset += 2;
        if (extra > payload_end - offset) return false;
        offset += extra;
    }
    if ((flags & 0x08) != 0) {                                  // FNAME
        while (offset < payload_end && data[offset] != 0) ++offset;
        if (offset == payload_end) return false;
        ++offset;
    }
    if ((flags & 0x10) != 0) {                                  // FCOMMENT
        while (offset < payload_end && data[offset] != 0) ++offset;
        if (offset == payload_end) return false;
        ++offset;
    }
    if ((flags & 0x02) != 0) {                                  // FHCRC
        if (payload_end - offset < 2) return false;
        offset += 2;
    }

    if (offset >= payload_end) return false;

    std::vector<uint8_t> raw;
    if (!inflateRaw(data + offset, payload_end - offset, raw)) return false;

    output.assign(raw.begin(), raw.end());
    return true;
}

// 解析响应头里的 Set-Cookie
std::vector<std::pair<std::string, std::string>> parseRawHeaders(const std::string& raw) {
    std::vector<std::pair<std::string, std::string>> headers;

    size_t pos = 0;
    bool first_line = true;

    while (pos < raw.size()) {
        size_t end = raw.find("\r\n", pos);
        if (end == std::string::npos) end = raw.size();

        const std::string line = raw.substr(pos, end - pos);
        pos = end + 2;

        if (line.empty() || first_line) {
            first_line = false;
            continue;
        }

        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;

        headers.emplace_back(str::trim(line.substr(0, colon)),
                             str::trim(line.substr(colon + 1)));
    }

    return headers;
}

} // namespace

// ============================================================================
// HttpClient
// ============================================================================

HttpClient::HttpClient() = default;

HttpClient::~HttpClient() = default;

void HttpClient::globalInit() {
    // WinHTTP 无需全局初始化
}

void HttpClient::globalCleanup() {}

std::string HttpClient::versionText() {
    return "WinHTTP";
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
    if (request.userAgent().empty()) request.setUserAgent(user_agent_);
    if (request.timeoutMs() <= 0) request.setTimeoutMs(timeout_ms_);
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

        const size_t semicolon = header.second.find(';');
        const std::string pair =
            (semicolon == std::string::npos) ? header.second : header.second.substr(0, semicolon);

        const size_t equals = pair.find('=');
        if (equals == std::string::npos) continue;

        const std::string name = str::trim(pair.substr(0, equals));
        const std::string value = str::trim(pair.substr(equals + 1));
        if (!name.empty()) setCookie(name, value);
    }
}

HttpResponse HttpClient::perform(const HttpRequest& input) {
    const auto parts = crackUrl(input.url());
    if (input.followRedirects() && (!input.followSslRedirects() || parts.secure)) {
        return performResolved(input, {}, [](const auto& operation) { operation(); });
    }
    return performOnce(input, {}, nullptr);
}

HttpResponse HttpClient::performResolved(const HttpRequest& input, const DnsLookup& lookup,
                                         const BlockingIo& block) {
    auto request = input;
    request.setFollowRedirects(false);
    if (lookup) request.setDnsOverrides({});
    HttpResponse response;
    for (unsigned redirects = 0; redirects <= 20; ++redirects) {
        const auto parts = crackUrl(request.url());
        if (!parts.valid) {
            response.setError("Invalid URL for custom DNS");
            return response;
        }
        auto hostname = fromWide(parts.host);
        if (hostname.size() > 2 && hostname.front() == '[' && hostname.back() == ']') {
            hostname = hostname.substr(1, hostname.size() - 2);
        }
        const auto addresses = lookup ? lookup(hostname) : std::vector<std::string>{std::string{}};
        if (addresses.empty()) {
            response.setError("DNS lookup returned no addresses");
            return response;
        }
        if (lookup) TVBOX_LOGD(kLogTag, "Custom DNS addresses=%zu redirect=%u", addresses.size(), redirects);
        for (const auto& address : addresses) {
            bool connection_failed = false;
            block([&] { response = performOnce(request, address, &connection_failed); });
            if (!connection_failed) break;
        }
        const auto code = response.statusCode();
        const auto& location = response.header("Location");
        if (response.hasError() || !input.followRedirects() || location.empty() ||
            (code != 300 && code != 301 && code != 302 && code != 303 && code != 307 && code != 308)) {
            return response;
        }
        std::wstring target(32768, L'\0');
        DWORD size = static_cast<DWORD>(target.size());
        if (FAILED(UrlCombineW(toWide(request.url()).c_str(), toWide(location).c_str(), target.data(),
                               &size, URL_DONT_ESCAPE_EXTRA_INFO | URL_NO_META))) {
            response.setError("Invalid HTTP redirect URL");
            return response;
        }
        target.resize(size);
        auto url = fromWide(target);
        if (const auto fragment = url.find('#'); fragment != url.npos) url.resize(fragment);
        auto redirected = crackUrl(url);
        if (!redirected.valid) {
            response.setError("Invalid HTTP redirect URL");
            return response;
        }
        if (input.followSslRedirects() && parts.secure && !redirected.secure) {
            url = upgradeHttpRedirectToHttps(std::move(url), redirected);
            redirected = crackUrl(url);
            if (!redirected.valid || !redirected.secure) {
                response.setError("Invalid HTTPS-upgraded redirect URL");
                return response;
            }
            TVBOX_LOGD(kLogTag, "Upgraded HTTPS redirect to HTTPS endpoint");
        }
        if (parts.secure != redirected.secure && !input.followSslRedirects()) return response;
        if (parts.host != redirected.host || parts.port != redirected.port || parts.secure != redirected.secure) {
            for (const char* name : {"Host", "Authorization", "Proxy-Authorization", "Cookie"}) {
                request.removeHeader(name);
            }
            request.setCookie("");
        }
        if (request.method() == HttpMethod::POST && code != 307 && code != 308) {
            request.setMethod(HttpMethod::GET).setBody("", "");
            for (const char* name : {"Content-Length", "Content-Type", "Transfer-Encoding"}) {
                request.removeHeader(name);
            }
        }
        request.setUrl(url);
    }
    response.setError("Too many HTTP redirects");
    return response;
}

HttpResponse HttpClient::performOnce(const HttpRequest& input, const std::string& address,
                                     bool* connection_failed) {
    HttpResponse response;

    HttpRequest request = input;
    applyDefaults(request);

    const std::string url = request.fullUrl();
    if (url.empty()) {
        response.setError("URL 为空");
        return response;
    }

    const UrlParts parts = crackUrl(url);
    if (!parts.valid) {
        response.setError("URL 解析失败");
        return response;
    }

    HINTERNET session = WinHttpOpen(toWide(request.userAgent()).c_str(),
                                    WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (session == nullptr) {
        response.setError("WinHttpOpen 失败：" + std::to_string(GetLastError()));
        return response;
    }

    const int timeout = request.timeoutMs() > 0 ? request.timeoutMs() : timeout_ms_;
    WinHttpSetTimeouts(session, timeout, timeout, timeout, timeout);

    HINTERNET connection = WinHttpConnect(session, parts.host.c_str(), parts.port, 0);
    if (connection == nullptr) {
        response.setError("WinHttpConnect 失败：" + std::to_string(GetLastError()));
        WinHttpCloseHandle(session);
        return response;
    }

    const wchar_t* method = L"GET";
    if (request.method() == HttpMethod::POST) method = L"POST";
    else if (request.method() == HttpMethod::HEAD) method = L"HEAD";

    HINTERNET handle = WinHttpOpenRequest(connection, method, parts.path.c_str(), nullptr,
                                          WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                          parts.secure ? WINHTTP_FLAG_SECURE : 0);
    if (handle == nullptr) {
        response.setError("WinHttpOpenRequest 失败：" + std::to_string(GetLastError()));
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return response;
    }

    RedirectDns redirect_dns{request.dnsOverrides()};
    if (!address.empty() || !redirect_dns.overrides.empty()) {
        DWORD error = address.empty() ? setResolutionHost(handle, redirect_dns.overrides, parts)
                                      : setResolutionHost(handle, address);
        if (error == ERROR_SUCCESS && address.empty() && request.followRedirects() &&
            WinHttpSetStatusCallback(handle, updateResolutionHost, WINHTTP_CALLBACK_FLAG_REDIRECT, 0)
                == WINHTTP_INVALID_STATUS_CALLBACK) {
            error = GetLastError();
        }
        if (error != ERROR_SUCCESS) {
            response.setError("WinHTTP DNS override failed: " + std::to_string(error));
            WinHttpCloseHandle(handle);
            WinHttpCloseHandle(connection);
            WinHttpCloseHandle(session);
            return response;
        }
    }

    // 证书校验
    if (!request.verifySsl()) {
        DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                      SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                      SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
        WinHttpSetOption(handle, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
    }

    // 重定向
    DWORD policy = request.followRedirects() ? WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS
                                             : WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(handle, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));

    // 请求头
    std::wstring headers;
    bool has_accept_encoding = false;
    for (const auto& header : request.headers()) {
        if (str::toLower(header.first) == "accept-encoding") has_accept_encoding = true;
        headers += toWide(header.first) + L": " + toWide(header.second) + L"\r\n";
    }
    if (!request.cookie().empty()) {
        headers += L"Cookie: " + toWide(request.cookie()) + L"\r\n";
    }
    if (request.method() == HttpMethod::POST && !request.contentType().empty()) {
        headers += L"Content-Type: " + toWide(request.contentType()) + L"\r\n";
    }
    if (!has_accept_encoding) headers += L"Accept-Encoding: gzip, deflate\r\n";

    const std::string& body = request.body();
    LPVOID body_ptr = body.empty() ? WINHTTP_NO_REQUEST_DATA
                                   : const_cast<char*>(body.data());
    const DWORD body_length = static_cast<DWORD>(body.size());

    BOOL ok = WinHttpSendRequest(handle,
                                 headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
                                 headers.empty() ? 0 : static_cast<DWORD>(-1L),
                                 body_ptr, body_length, body_length,
                                 reinterpret_cast<DWORD_PTR>(&redirect_dns));
    if (ok) ok = WinHttpReceiveResponse(handle, nullptr);

    const DWORD dns_error = redirect_dns.error.load();
    if (!ok || dns_error != ERROR_SUCCESS) {
        const DWORD code = dns_error != ERROR_SUCCESS ? dns_error : GetLastError();
        if (connection_failed) *connection_failed = code == ERROR_WINHTTP_CANNOT_CONNECT;
        const char* reason = dns_error != ERROR_SUCCESS ? "WinHTTP DNS override failed: " : "请求失败：";
        response.setError(reason + std::to_string(code));
        TVBOX_LOGD(kLogTag, "WinHTTP transport error=%lu", static_cast<unsigned long>(code));
        WinHttpCloseHandle(handle);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return response;
    }

    // 状态码
    DWORD status = 0;
    DWORD status_size = sizeof(status);
    WinHttpQueryHeaders(handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                        WINHTTP_NO_HEADER_INDEX);
    response.setStatusCode(static_cast<long>(status));

    // 响应头
    DWORD raw_size = 0;
    WinHttpQueryHeaders(handle, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                        WINHTTP_NO_OUTPUT_BUFFER, &raw_size, WINHTTP_NO_HEADER_INDEX);

    if (raw_size > 0) {
        std::wstring raw(raw_size / sizeof(wchar_t), L'\0');
        if (WinHttpQueryHeaders(handle, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                WINHTTP_HEADER_NAME_BY_INDEX, raw.data(), &raw_size,
                                WINHTTP_NO_HEADER_INDEX)) {
            while (!raw.empty() && raw.back() == L'\0') raw.pop_back();
            for (const auto& header : parseRawHeaders(fromWide(raw))) {
                response.addHeader(header.first, header.second);
            }
        }
    }

    // 响应体
    std::string raw_body;
    DWORD available = 0;

    DWORD body_read_error = ERROR_SUCCESS;
    while (true) {
        if (!WinHttpQueryDataAvailable(handle, &available)) {
            body_read_error = GetLastError();
            break;
        }
        if (available == 0) break;

        std::vector<char> buffer(available);
        DWORD read = 0;
        if (!WinHttpReadData(handle, buffer.data(), available, &read)) {
            body_read_error = GetLastError();
            break;
        }
        if (read == 0) {
            body_read_error = ERROR_HANDLE_EOF;
            break;
        }
        raw_body.append(buffer.data(), read);
    }

    WinHttpCloseHandle(handle);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);

    if (body_read_error != ERROR_SUCCESS) {
        response.setError("读取响应体失败：" + std::to_string(body_read_error));
        return response;
    }

    // 解压
    const std::string encoding = str::toLower(response.header("Content-Encoding"));
    if (!raw_body.empty() && encoding.find("gzip") != std::string::npos) {
        std::string decoded;
        if (inflateGzip(raw_body, decoded)) {
            response.setBody(std::move(decoded));
        } else {
            response.setBody(std::move(raw_body));
        }
    } else if (!raw_body.empty() && encoding.find("deflate") != std::string::npos) {
        std::vector<uint8_t> decoded;
        if (inflateZlib(reinterpret_cast<const uint8_t*>(raw_body.data()), raw_body.size(),
                        decoded)) {
            response.setBody(std::string(reinterpret_cast<const char*>(decoded.data()),
                                         decoded.size()));
        } else {
            response.setBody(std::move(raw_body));
        }
    } else {
        response.setBody(std::move(raw_body));
    }

    if (address.empty()) captureCookies(response);
    response.setEffectiveUrl(url);

    TVBOX_LOGD(kLogTag, "WinHTTP status=%ld bytes=%zu", static_cast<long>(status),
               response.body().size());
    return response;
}

HttpResponse HttpClient::get(const std::string& url) {
    HttpRequest request(url);
    request.setMethod(HttpMethod::GET);
    return perform(request);
}

HttpResponse HttpClient::post(const std::string& url, const std::string& body,
                              const std::string& content_type) {
    HttpRequest request(url);
    request.setMethod(HttpMethod::POST);
    request.setBody(body, content_type);
    return perform(request);
}

} // namespace tvbox

#endif // _WIN32
