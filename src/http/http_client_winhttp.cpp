// HTTP 客户端 —— WinHTTP 后端（Windows 自带，无需 libcurl）
//
// 与 libcurl 后端实现同一套 HttpClient 接口，由 CMake 二选一编译。
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include "http/http_client.h"
#include "core/transport_trace.h"
#include "http/cloud_cookies.h"
#include "http/worker_transport_stop.h"

#ifdef _WIN32

#include <windows.h>
#include <winhttp.h>
#include <shlwapi.h>
#include "http/winhttp_session_pool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "utils/inflate.h"
#include "utils/crypto_utils.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

const char* kLogTag = "http";

HttpResponse::Failure transportFailure(DWORD code) {
    switch (code) {
        case ERROR_WINHTTP_NAME_NOT_RESOLVED: return HttpResponse::Failure::NameResolution;
        case ERROR_WINHTTP_CANNOT_CONNECT: return HttpResponse::Failure::Connect;
        case ERROR_WINHTTP_TIMEOUT: return HttpResponse::Failure::Timeout;
        default: return HttpResponse::Failure::Generic;
    }
}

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

    // A fragment belongs to the client-visible URL, never the HTTP request target.
    if (const auto fragment = parts.path.find(L'#'); fragment != parts.path.npos) {
        parts.path.resize(fragment);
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

// 本机若没有可用的 IPv6 路由，WinHTTP 仍会按 DNS 返回顺序尝试 AAAA 地址，
// 并一直等到 connect 超时（12002/12030）才回退，导致同一请求因 DNS 顺序不同而时快时慢。
// 这里把主机名预解析成 IPv4 并交给 WinHTTP（Host 与 TLS 身份仍用原主机名）；
// 只有在拿不到 IPv4 地址时才回退到 WinHTTP 自带解析（IPv6-only 主机行为不变）。
bool isIpLiteralHost(const std::string& host) {
    if (host.empty()) return true;
    if (host.find(':') != std::string::npos) return true;
    return host.find('.') != std::string::npos &&
           host.find_first_not_of("0123456789.") == std::string::npos;
}

std::string preferredIpv4Address(const std::string& host) {
    if (host.empty() || host == "localhost" || isIpLiteralHost(host)) return {};
    static std::once_flag winsock_once;
    static bool winsock_ready = false;
    std::call_once(winsock_once, [] {
        WSADATA data{};
        winsock_ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    });
    if (!winsock_ready) return {};
    const auto wide = toWide(host);
    if (wide.empty()) return {};
    ADDRINFOW hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    ADDRINFOW* output = nullptr;
    if (GetAddrInfoW(wide.c_str(), nullptr, &hints, &output) != 0) return {};
    const std::unique_ptr<ADDRINFOW, decltype(&FreeAddrInfoW)> guard(output, FreeAddrInfoW);
    for (auto* entry = output; entry != nullptr; entry = entry->ai_next) {
        if (entry->ai_family != AF_INET || entry->ai_addr == nullptr) continue;
        char text[INET_ADDRSTRLEN]{};
        const auto* sock = reinterpret_cast<const sockaddr_in*>(entry->ai_addr);
        if (inet_ntop(AF_INET, &sock->sin_addr, text, sizeof(text)) != nullptr) return text;
    }
    return {};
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

std::string resolutionTarget(const DnsOverrides& overrides, bool prefer_ipv4, const UrlParts& url) {
    auto target = overrides.target(fromWide(url.host));
    if (!target.empty() || !prefer_ipv4) return target;
    return preferredIpv4Address(fromWide(url.host));
}

struct RedirectDns {
    const DnsOverrides& overrides;
    bool prefer_ipv4 = false;
    std::atomic<DWORD> error{ERROR_SUCCESS};
};

void CALLBACK updateResolutionHost(HINTERNET handle, DWORD_PTR context, DWORD status,
                                   void* info, DWORD) noexcept {
    if (status != WINHTTP_CALLBACK_STATUS_REDIRECT || !context || !info) return;
    auto& dns = *reinterpret_cast<RedirectDns*>(context);
    try {
        const auto* text = static_cast<const wchar_t*>(info);
        const auto parts = crackUrl(fromWide(text));
        const DWORD error = parts.valid
            ? setResolutionHost(handle, resolutionTarget(dns.overrides, dns.prefer_ipv4, parts))
            : ERROR_INVALID_PARAMETER;
        if (error != ERROR_SUCCESS) dns.error.store(error);
    } catch (...) {
        dns.error.store(ERROR_NOT_ENOUGH_MEMORY);
    }
}

// Debug only. A failed request may have only a subset of timestamp pairs.
// Missing pairs mean "not observed", not a zero-duration DNS lookup or handshake.
void logRequestTimes(HINTERNET handle, const UrlParts& parts, double preResolveMs,
                     DWORD error, DWORD status) {
    std::string metrics;
    if (preResolveMs >= 0) metrics += " pre_resolve_ms=" + std::to_string(preResolveMs);
#ifdef WINHTTP_OPTION_REQUEST_TIMES
    WINHTTP_REQUEST_TIMES times{};
    times.cTimes = WinHttpRequestTimeLast;
    DWORD size = sizeof(times);
    LARGE_INTEGER frequency{};
    if (WinHttpQueryOption(handle, WINHTTP_OPTION_REQUEST_TIMES, &times, &size) &&
        QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0) {
        auto interval = [&](const char* label, ULONG first, ULONG last) {
            if (first >= times.cTimes || last >= times.cTimes) return;
            const auto start = times.rgullTimes[first];
            const auto end = times.rgullTimes[last];
            if (!start || end < start) return;
            metrics += label;
            metrics += std::to_string((end - start) * 1000.0 / frequency.QuadPart);
        };
        interval(" proxy_ms=", WinHttpProxyDetectionStart, WinHttpProxyDetectionEnd);
        interval(" dns_ms=", WinHttpNameResolutionStart, WinHttpNameResolutionEnd);
        interval(" tcp_ms=", WinHttpConnectionEstablishmentStart, WinHttpConnectionEstablishmentEnd);
        interval(" tunnel_ms=", WinHttpProxyTunnelStart, WinHttpProxyTunnelEnd);
        interval(" tls1_ms=", WinHttpTlsHandshakeClientLeg1Start, WinHttpTlsHandshakeClientLeg1End);
        interval(" tls2_ms=", WinHttpTlsHandshakeClientLeg2Start, WinHttpTlsHandshakeClientLeg2End);
        interval(" tls3_ms=", WinHttpTlsHandshakeClientLeg3Start, WinHttpTlsHandshakeClientLeg3End);
        interval(" send_ms=", WinHttpSendRequestStart, WinHttpSendRequestEnd);
        interval(" headers_ms=", WinHttpReceiveResponseStart, WinHttpReceiveResponseHeadersEnd);
    }
#endif
    TVBOX_LOG_DEBUG(kLogTag, "WinHTTP timing host_sha256=%s secure=%d error=%lu status=%lu%s",
                    crypto::sha256Hex(fromWide(parts.host)).c_str(), parts.secure ? 1 : 0,
                    static_cast<unsigned long>(error), static_cast<unsigned long>(status), metrics.c_str());
}

// One outstanding operation per request. Keep callback state and read buffers alive
// until HANDLE_CLOSING confirms cancellation/completion has drained.
struct AsyncReadState {
    RedirectDns& dns;
    HANDLE ready = nullptr;
    HANDLE closed = nullptr;
    HANDLE sent = nullptr;
    HANDLE connected = nullptr;
    DWORD error = ERROR_SUCCESS;
    DWORD count = 0;

    ~AsyncReadState() {
        if (ready) CloseHandle(ready);
        if (closed) CloseHandle(closed);
        if (sent) CloseHandle(sent);
        if (connected) CloseHandle(connected);
    }

    BOOL wait(BOOL submitted, DWORD budget) {
        if (!submitted) return FALSE;
        HANDLE signals[]{ready, worker_transport_stop_event};
        DWORD result = WaitForMultipleObjects(worker_transport_stop_event ? 2 : 1, signals, FALSE, budget);
        if (result == WAIT_OBJECT_0 + 1) {
            SetLastError(ERROR_WINHTTP_OPERATION_CANCELLED);
            return FALSE;
        }
        if (result == WAIT_OBJECT_0 && error == ERROR_SUCCESS) return TRUE;
        if (result != WAIT_FAILED) SetLastError(result == WAIT_TIMEOUT ? ERROR_WINHTTP_TIMEOUT : error);
        return FALSE;
    }
};

void CALLBACK onAsyncStatus(HINTERNET handle, DWORD_PTR context, DWORD status,
                            void* info, DWORD length) noexcept {
    if (!context) return;
    auto& state = *reinterpret_cast<AsyncReadState*>(context);
    // A reused connection may skip CONNECTED_TO_SERVER. On failure the normal
    // completion still carries the actual error, so release this gate too.
    if (state.connected && (status == WINHTTP_CALLBACK_STATUS_CONNECTED_TO_SERVER ||
                            status == WINHTTP_CALLBACK_STATUS_SENDING_REQUEST ||
                            status == WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE ||
                            status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR))
        SetEvent(state.connected);
    switch (status) {
    case WINHTTP_CALLBACK_STATUS_REQUEST_SENT:
        SetEvent(state.sent);
        return;
    case WINHTTP_CALLBACK_STATUS_REDIRECT:
        updateResolutionHost(handle, reinterpret_cast<DWORD_PTR>(&state.dns), status, info, length);
        return;
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        SetEvent(state.closed);
        return;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
        state.error = static_cast<WINHTTP_ASYNC_RESULT*>(info)->dwError;
        break;
    case WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE:
        state.count = *static_cast<DWORD*>(info);
        break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        state.count = length;
        break;
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
        break;
    default:
        return;
    }
    SetEvent(state.ready);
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
    // 原始头里可能有零个或多个状态行（100 Continue、多段代理响应），
    // 凡是 "HTTP/" 开头的行都当作状态行跳过，其余按 name: value 解析。
    while (pos < raw.size()) {
        size_t end = raw.find("\r\n", pos);
        if (end == std::string::npos) end = raw.size();

        const std::string line = raw.substr(pos, end - pos);
        pos = end + 2;

        if (line.empty()) continue;
        if (line.size() >= 5 && line.compare(0, 5, "HTTP/") == 0) continue;
        // 旧的续行写法（以空格或制表符开头）并入上一条头。
        if (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
            if (!headers.empty()) headers.back().second += " " + str::trim(line);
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

HttpClient::HttpClient() : sessions_(winhttp::SessionPool::shared()) {}

HttpClient::~HttpClient() = default;

void HttpClient::globalInit() {
    // WinHTTP 无需全局初始化
}

void HttpClient::globalCleanup() { winhttp::SessionPool::shared()->clear(); }

std::string HttpClient::versionText() {
    return "WinHTTP";
}

bool HttpClient::supportsCloudCookies() { return true; }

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

    // 请求自带的 Cookie 优先，会话池里的 cookie 追加在其后（同名保留请求里的）。
    // 旧实现只要请求带 Cookie 就整段跳过会话池：CDN 挑战通过后的 302 链上
    // capture 到的新 cookie 永远发不出去，重定向会一路空转到 20 跳上限。
    std::string cookie = request.cookie();
    for (const auto& entry : cookies_) {
        const std::string prefix = entry.first + "=";
        const bool present = !cookie.empty() &&
            (cookie.compare(0, prefix.size(), prefix) == 0 ||
             cookie.find("; " + prefix) != std::string::npos);
        if (present) continue;
        if (!cookie.empty()) cookie += "; ";
        cookie += entry.first + "=" + entry.second;
    }
    if (!cookie.empty()) request.setCookie(cookie);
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
    if (input.followRedirects() && (CloudCookieScope::current() || !input.followSslRedirects() || parts.secure)) {
        return performResolved(input, {}, [](const auto& operation) { operation(); });
    }
    return performOnce(input, {}, nullptr,
                       HttpClient::operationKeyForDiagnostics(input.fullUrl()), true);
}

HttpResponse HttpClient::performResolved(const HttpRequest& input, const DnsLookup& lookup,
                                         const BlockingIo& block) {
    auto request = input;
    // 整个重定向链属于同一个"逻辑操作"：失败/恢复都归到最初那次请求的 key。
    const std::string operation_key = HttpClient::operationKeyForDiagnostics(input.fullUrl());
    request.setFollowRedirects(false);
    if (lookup) request.setDnsOverrides({});
    HttpResponse response;
    // 循环重定向检测：部分 CDN（浏览器验证类）在验证未通过时会 302 到同一个 URL，
    // 每一跳都会捕捉 Set-Cookie 并推进验证状态，不能因为 URL 相同就提前中断；
    // 只有「连续 3 跳目标与起始 URL 完全一致」才判定为死循环，避免空转 21 次。
    unsigned same_target_streak = 0;
    std::string previous_target;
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
            response.setError("DNS lookup returned no addresses", HttpResponse::Failure::NameResolution);
            return response;
        }
        if (lookup) TVBOX_LOGD(kLogTag, "Custom DNS addresses=%zu redirect=%u", addresses.size(), redirects);
        for (const auto& address : addresses) {
            bool connection_failed = false;
            // 中间跳不记录"恢复"：只有不再跟随重定向的最终结果才是恢复。
            const bool final_hop = (redirects >= 20);
            block([&] {
                response = performOnce(request, address, &connection_failed, operation_key, final_hop);
            });
            if (!connection_failed) break;
        }
        const auto code = response.statusCode();
        const auto& location = response.header("Location");
        if (response.hasError() || !input.followRedirects() || location.empty() ||
            (code != 300 && code != 301 && code != 302 && code != 303 && code != 307 && code != 308)) {
            // 最终结果（不再跟随重定向）才算恢复；操作键用最初那次请求的 key。
            if (!response.hasError()) {
                if (const auto& trace = input.transportTrace()) trace->recordRecovery(operation_key);
                else TransportTrace::recoveryCurrent(operation_key);
            }
            return response;
        }
        std::wstring target(32768, L'\0');
        DWORD size = static_cast<DWORD>(target.size());
        if (FAILED(UrlCombineW(toWide(request.url()).c_str(), toWide(location).c_str(), target.data(),
                               &size, URL_DONT_ESCAPE_EXTRA_INFO))) {
            response.setError("Invalid HTTP redirect URL");
            return response;
        }
        target.resize(size);
        auto url = fromWide(target);
        auto redirected = crackUrl(url);
        if (!redirected.valid) {
            response.setError("Invalid HTTP redirect URL");
            return response;
        }
        const std::size_t location_end = location.find_first_of("?#");
        const std::string redirect_target = location.substr(0, location_end);
        const std::string redirect_hash = crypto::sha256Hex(redirect_target);
        const bool dot_segments = redirect_target == "." || redirect_target == ".." ||
            str::startsWith(redirect_target, "./") || str::startsWith(redirect_target, "../") ||
            str::endsWith(redirect_target, "/.") || str::endsWith(redirect_target, "/..") ||
            redirect_target.find("/./") != std::string::npos ||
            redirect_target.find("/../") != std::string::npos;
        TVBOX_LOGD(kLogTag, "Redirect %u status=%lu target_host=%ls target_path_sha256=%.12s dot_segments=%d",
                   redirects, code, redirected.host.c_str(), redirect_hash.c_str(), dot_segments ? 1 : 0);
        if (input.followSslRedirects() && parts.secure && !redirected.secure) {
            url = upgradeHttpRedirectToHttps(std::move(url), redirected);
            redirected = crackUrl(url);
            if (!redirected.valid || !redirected.secure) {
                response.setError("Invalid HTTPS-upgraded redirect URL");
                return response;
            }
            TVBOX_LOGD(kLogTag, "Upgraded HTTPS redirect to HTTPS endpoint");
        }
        if (parts.secure != redirected.secure && !input.followSslRedirects()) {
            // 策略拒绝跨方案跳转：链在这里结束，但不是"传输恢复"。
            return response;
        }
        if (parts.host != redirected.host || parts.port != redirected.port || parts.secure != redirected.secure) {
            TVBOX_LOGD(kLogTag, "Redirect %u %s -> %s secure=%d->%d cookie=%d",
                       redirects, parts.host.c_str(), redirected.host.c_str(),
                       parts.secure ? 1 : 0, redirected.secure ? 1 : 0,
                       request.cookie().empty() ? 0 : 1);
            for (const char* name : {"Host", "Authorization", "Proxy-Authorization", "Cookie"}) {
                request.removeHeader(name);
            }
            request.setCookie("");
        } else {
            TVBOX_LOGD(kLogTag, "Redirect %u same-host secure=%d cookie=%d", redirects,
                       parts.secure ? 1 : 0, request.cookie().empty() ? 0 : 1);
        }
        if (request.method() == HttpMethod::POST && code != 307 && code != 308) {
            request.setMethod(HttpMethod::GET).setBody("", "");
            for (const char* name : {"Content-Length", "Content-Type", "Transfer-Encoding"}) {
                request.removeHeader(name);
            }
        }
        // 同一个目标连续跳太多次说明服务端在反复 302 回自身（验证态没有推进），
        // 继续跟下去只是空转，按「重定向过多」返回最后一次响应。
        if (url == previous_target) {
            if (++same_target_streak > 3) {
                TVBOX_LOGD(kLogTag, "Redirect loop on %s after %u hops", url.c_str(), redirects);
                if (!response.hasError() && redirects >= 20) {
                    if (const auto& trace = input.transportTrace()) trace->recordRecovery(operation_key);
                    else TransportTrace::recoveryCurrent(operation_key);
                }
                return response;
            }
        } else {
            same_target_streak = 0;
            previous_target = url;
        }
        request.setUrl(url);
    }
    response.setError("Too many HTTP redirects");
    return response;
}

HttpResponse HttpClient::performOnce(const HttpRequest& input, const std::string& address,
                                     bool* connection_failed, const std::string& operation_key,
                                     bool record_recovery) {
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

    std::string cookies = request.cookie();
    // 请求头里的 Cookie（JAR 常用这种写法）必须并进最终的 Cookie 头：
    // 原先只在 cloud_jar 分支里合并，普通请求会把它整段丢掉，
    // 站点看不到登录态就回 403 挑战或 302 空转。
    {
        bool merged = false;
        for (const auto& header : request.headers()) {
            if (str::toLower(header.first) != "cookie" || header.second.empty()) continue;
            if (!cookies.empty()) cookies += "; ";
            cookies += header.second;
            merged = true;
        }
        if (merged) {
            request.removeHeader("Cookie");
            request.setCookie(cookies);
        }
    }
    std::string cloud;
    const auto cloud_jar = CloudCookieScope::current();
    if (cloud_jar && parts.secure && parts.port == INTERNET_DEFAULT_HTTPS_PORT && address.empty() &&
        request.dnsOverrides().empty() && request.proxy().empty() && !request.followRedirects()) {
        bool unsafe_headers = cookies.find_first_of("\r\n\0", 0, 3) != cookies.npos;
        for (const auto& header : request.headers()) {
            const auto key = str::toLower(header.first);
            if (key == "host" || key.find_first_of(": \t\r\n\0", 0, 6) != key.npos ||
                header.second.find_first_of("\r\n\0", 0, 3) != header.second.npos) unsafe_headers = true;
            if (key == "cookie") {
                if (!cookies.empty()) cookies += "; ";
                cookies += header.second;
            }
        }
        if (!unsafe_headers) cloud = mergeCloudCookies(cloud_jar, fromWide(parts.host), fromWide(parts.path), cookies);
        if (!cloud.empty()) {
            request.removeHeader("Cookie");
            request.setCookie(cloud).setVerifySsl(true);
        }
    }

    int timeout = request.timeoutMs() > 0 ? request.timeoutMs() : timeout_ms_;
    // 服务不存在时 WinHTTP 可能反复重试本机连接。只限制建连等待，
    // 不把这个预算应用于已连接服务的响应头和媒体数据。
    const bool loopback = parts.host == L"127.0.0.1" || parts.host == L"localhost" ||
                          parts.host == L"::1" || parts.host == L"[::1]";
    bool declared = false;
    if (loopback) {
        const std::string configured_host = HttpClient::localProxyHost();
        const int configured_port = HttpClient::localProxyPort();
        const std::string requested_host = fromWide(parts.host);
        const bool same_host = !configured_host.empty() && requested_host == configured_host;
        declared = same_host && configured_port > 0 && static_cast<int>(parts.port) == configured_port;
        // 宿主可通过 local_proxy_probe_ports 声明额外回环端口（源自己起的本地转发/回调）。
        // 未声明的回环端口不在此拦截：真实连接、让 ECONNREFUSED 自然发生，
        // JAR 常靠这个异常判断"端口没开"再走回退路径。
        if (!declared && same_host) {
            for (const int port : HttpClient::localProxyProbePorts()) {
                if (port == static_cast<int>(parts.port)) { declared = true; break; }
            }
        }
        if (Logger::instance().level() <= LogLevel::Debug) {
            auto path = fromWide(parts.path);
            if (const auto query = path.find_first_of("?#"); query != std::string::npos) path.resize(query);
            TVBOX_LOGD(kLogTag, "loopback request port=%u path_sha256=%s configured=%d",
                       static_cast<unsigned>(parts.port), crypto::sha256Hex(path).c_str(), declared ? 1 : 0);
        }
    }
    const auto limits = request.phaseLimits();
    const bool asynchronous = loopback || limits.read > 0 || worker_transport_stop_event;
    if (worker_transport_stop_event && WaitForSingleObject(worker_transport_stop_event, 0) == WAIT_OBJECT_0) {
        response.setError("WinHTTP worker stopped");
        return response;
    }
    const bool direct = loopback || request.directConnection() || winhttp::SessionPool::directRequested();
    const auto session = sessions_->acquire(timeout, direct, asynchronous,
                                            request.transportCookiesEnabled() && cloud.empty());
    if (session == nullptr) {
        response.setError("WinHttpOpen 失败：" + std::to_string(GetLastError()));
        return response;
    }

    HINTERNET connection = WinHttpConnect(session.get(), parts.host.c_str(), parts.port, 0);
    if (connection == nullptr) {
        response.setError("WinHttpConnect 失败：" + std::to_string(GetLastError()));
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
        return response;
    }

    // Bind an explicit HTTP proxy to this request only. Never fall back to the system route.
    if (!request.proxy().empty()) {
        auto proxy = toWide(request.proxy());
        WINHTTP_PROXY_INFO info{WINHTTP_ACCESS_TYPE_NAMED_PROXY, proxy.data(), WINHTTP_NO_PROXY_BYPASS};
        if (proxy.empty() || !WinHttpSetOption(handle, WINHTTP_OPTION_PROXY, &info, sizeof(info))) {
            WinHttpCloseHandle(handle);
            WinHttpCloseHandle(connection);
            response.setError("WinHTTP proxy configuration failed");
            return response;
        }
    }
    // Per-request only: never mutate a shared WinHTTP session's timeouts.
    {
        const auto cap = [timeout](int phase) { return phase > 0 ? std::min(timeout, phase) : timeout; };
        DWORD header_ms = static_cast<DWORD>(cap(limits.read));
        if (!WinHttpSetTimeouts(handle, timeout, cap(limits.connect), cap(limits.write), cap(limits.read)) ||
            (limits.read && !WinHttpSetOption(handle, WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &header_ms, sizeof(header_ms)))) {
            const auto code = GetLastError();
            WinHttpCloseHandle(handle);
            WinHttpCloseHandle(connection);
            response.setError("WinHTTP request timeout configuration failed: " + std::to_string(code));
            return response;
        }
        if (limits.connect || limits.write || limits.read) {
            TVBOX_LOGD(kLogTag, "WinHTTP phase limits connect_ms=%d write_ms=%d read_ms=%d",
                       cap(limits.connect), cap(limits.write), cap(limits.read));
        }
    }
    using Clock = std::chrono::steady_clock;
    const bool debug = Logger::instance().level() <= LogLevel::Debug;
    double preResolveMs = -1;
    RedirectDns redirect_dns{request.dnsOverrides()};
    // 自适应 IPv4 优先：请求没有显式 DNS 规则、没有指定解析地址、不是回环/代理时，
    // 先解析 IPv4 再交给 WinHTTP，避免无 IPv6 路由的机器在 AAAA 上白等 connect 超时
    // （同一请求因 DNS 返回顺序不同而时快时慢的根因）。
    redirect_dns.prefer_ipv4 = address.empty() && redirect_dns.overrides.empty() && !loopback &&
                               request.proxy().empty();
    if (!address.empty() || !redirect_dns.overrides.empty() || redirect_dns.prefer_ipv4) {
        const auto before = debug ? Clock::now() : Clock::time_point{};
        const auto target = address.empty()
            ? resolutionTarget(redirect_dns.overrides, redirect_dns.prefer_ipv4, parts) : address;
        if (debug && redirect_dns.prefer_ipv4)
            preResolveMs = std::chrono::duration<double, std::milli>(Clock::now() - before).count();
        DWORD error = target.empty() ? ERROR_SUCCESS : setResolutionHost(handle, target);
        if (!target.empty() && address.empty() && redirect_dns.overrides.empty()) {
            TVBOX_LOGD(kLogTag, "WinHTTP prefer IPv4 resolution matched=%d", !target.empty());
        }
        if (error == ERROR_SUCCESS && !asynchronous && address.empty() && request.followRedirects() &&
            WinHttpSetStatusCallback(handle, updateResolutionHost, WINHTTP_CALLBACK_FLAG_REDIRECT, 0)
                == WINHTTP_INVALID_STATUS_CALLBACK) {
            error = GetLastError();
        }
        if (error != ERROR_SUCCESS) {
            response.setError("WinHTTP DNS override failed: " + std::to_string(error));
            WinHttpCloseHandle(handle);
            WinHttpCloseHandle(connection);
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
    const bool redirect_policy_set = WinHttpSetOption(handle, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
    const bool managed_cloud_cookies = !cloud.empty();
    DWORD disabled = WINHTTP_DISABLE_COOKIES;
    if (managed_cloud_cookies) disabled |= WINHTTP_DISABLE_REDIRECTS;
    if ((managed_cloud_cookies && !redirect_policy_set) ||
        ((managed_cloud_cookies || !request.transportCookiesEnabled()) &&
         !WinHttpSetOption(handle, WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)))) {
        response.setError("WinHTTP could not isolate transport cookies");
        WinHttpCloseHandle(handle);
        WinHttpCloseHandle(connection);
        return response;
    }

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
    if (!has_accept_encoding && request.defaultAcceptEncodingEnabled()) {
        headers += L"Accept-Encoding: gzip, deflate\r\n";
    }
    bool has_user_agent = false;
    for (const auto& header : request.headers()) {
        if (str::toLower(header.first) == "user-agent") has_user_agent = true;
    }
    if (!has_user_agent && !request.userAgent().empty()) {
        headers += L"User-Agent: " + toWide(request.userAgent()) + L"\r\n";
    }

    const std::string& body = request.body();
    LPVOID body_ptr = body.empty() ? WINHTTP_NO_REQUEST_DATA
                                   : const_cast<char*>(body.data());
    const DWORD body_length = static_cast<DWORD>(body.size());

    AsyncReadState state{redirect_dns};
    DWORD_PTR context = reinterpret_cast<DWORD_PTR>(&redirect_dns);
    const DWORD read_budget = limits.read > 0 ? static_cast<DWORD>(std::min(timeout, limits.read)) : INFINITE;
    if (asynchronous) {
        state.ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        state.closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        state.sent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        context = reinterpret_cast<DWORD_PTR>(&state);
        DWORD flags = WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES | WINHTTP_CALLBACK_FLAG_SEND_REQUEST;
        if (loopback) {
            state.connected = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            flags |= WINHTTP_CALLBACK_FLAG_CONNECT_TO_SERVER;
        }
        if (address.empty() && request.followRedirects() &&
            (!redirect_dns.overrides.empty() || redirect_dns.prefer_ipv4))
            flags |= WINHTTP_CALLBACK_FLAG_REDIRECT;
        if (!state.ready || !state.closed || !state.sent || (loopback && !state.connected) ||
            !WinHttpSetOption(handle, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)) ||
            WinHttpSetStatusCallback(handle, onAsyncStatus, flags, 0) == WINHTTP_INVALID_STATUS_CALLBACK) {
            response.setError("WinHTTP async setup failed: " + std::to_string(GetLastError()));
            WinHttpCloseHandle(handle);
            WinHttpCloseHandle(connection);
            return response;
        }
    }
    auto close_request = [&] {
        WinHttpCloseHandle(handle);
        if (asynchronous) WaitForSingleObject(state.closed, INFINITE);
        WinHttpCloseHandle(connection);
    };
    const auto started = debug ? Clock::now() : Clock::time_point{};
    BOOL ok = WinHttpSendRequest(handle,
                                 headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
                                 headers.empty() ? 0 : static_cast<DWORD>(-1L),
                                 body_ptr, body_length, body_length,
                                 context);
    bool awaiting_headers = false;
    bool connect_timeout = false;
    const int connect_ms = limits.connect > 0 ? std::min(timeout, limits.connect) : timeout;
    const int connect_budget = loopback ? std::min(500, connect_ms) : connect_ms;
    if (ok && state.connected) {
        HANDLE signals[]{state.connected, worker_transport_stop_event};
        const DWORD gate = WaitForMultipleObjects(worker_transport_stop_event ? 2 : 1, signals, FALSE,
                                                   static_cast<DWORD>(connect_budget));
        if (gate != WAIT_OBJECT_0) {
            connect_timeout = gate == WAIT_TIMEOUT;
            if (connect_timeout) SetLastError(ERROR_WINHTTP_TIMEOUT);
            else if (gate == WAIT_OBJECT_0 + 1) SetLastError(ERROR_WINHTTP_OPERATION_CANCELLED);
            ok = FALSE;
        }
    }
    auto header_deadline = Clock::time_point::max();
    if (asynchronous && ok && body.empty()) {
        HANDLE signals[]{state.ready, state.sent, worker_transport_stop_event};
        DWORD signalled = WaitForMultipleObjects(worker_transport_stop_event ? 3 : 2, signals, FALSE, INFINITE);
        if (signalled == WAIT_OBJECT_0 + 1) {
            awaiting_headers = true;
            header_deadline = Clock::now() + std::chrono::milliseconds(read_budget);
            ok = state.wait(TRUE, read_budget);
        } else if (signalled == WAIT_OBJECT_0) {
            if (state.error) { SetLastError(state.error); ok = FALSE; }
        } else {
            if (signalled == WAIT_OBJECT_0 + 2) SetLastError(ERROR_WINHTTP_OPERATION_CANCELLED);
            ok = FALSE;
        }
    } else if (asynchronous) ok = state.wait(ok, INFINITE);
    if (ok && asynchronous && started != Clock::time_point{}) TVBOX_LOGD(kLogTag, "WinHTTP send completed elapsed_ms=%.3f", std::chrono::duration<double, std::milli>(Clock::now() - started).count());
    const bool sent = ok != FALSE;
    if (sent) {
        ok = WinHttpReceiveResponse(handle, nullptr);
        if (asynchronous) {
            DWORD remaining = read_budget;
            if (awaiting_headers) remaining = static_cast<DWORD>(std::max<int64_t>(0,
                std::chrono::duration_cast<std::chrono::milliseconds>(header_deadline - Clock::now()).count()));
            ok = state.wait(ok, remaining);
        }
    }

    const DWORD dns_error = redirect_dns.error.load();
    if (!ok || dns_error != ERROR_SUCCESS) {
        const DWORD code = dns_error != ERROR_SUCCESS ? dns_error : GetLastError();
        if (worker_transport_stop_event && loopback && !declared && dns_error == ERROR_SUCCESS &&
            (connect_timeout || code == ERROR_WINHTTP_CANNOT_CONNECT))
            worker_loopback_connect_failed = true;
        if (connection_failed) *connection_failed = connect_timeout || code == ERROR_WINHTTP_CANNOT_CONNECT;
        const char* phase = connect_timeout ? "connect" : (sent || awaiting_headers) ? "headers" : "send";
        const char* reason = dns_error != ERROR_SUCCESS ? "WinHTTP DNS override failed: " : "请求失败：";
        response.setError(reason + std::to_string(code), transportFailure(code));
        // 记录"最早一次传输失败"：业务层（Spider init 等）常把异常吞成 JSON/空指针错误，
        // 上层需要这一句才能区分"网络/证书"与"Java 语义"。
        // 只写请求自带的 trace（显式传递，随请求进入工作线程），不碰任何进程全局状态；
        // 字段全部脱敏：路径不带查询串，疑似密钥的路径段替换为长度占位。
        {
            const char* sdk = HttpClient::describeTransportError(static_cast<long>(code));
            const std::string diagnostic =
                std::string(reason) + std::to_string(code) +
                (sdk[0] ? std::string("(") + sdk + ")" : "") +
                " phase=" + phase + " url=" +
                HttpClient::redactUrlForDiagnostics(request.fullUrl());
            // 只按"这一个逻辑操作"记账：兄弟请求/重定向中间响应不会抹掉它。
            const auto operation = operation_key.empty()
                ? HttpClient::operationKeyForDiagnostics(request.fullUrl()) : operation_key;
            const auto trace = request.transportTrace() ? request.transportTrace() : TransportTrace::current();
            if (trace) trace->recordFor(operation, diagnostic,
                loopback && connect_timeout && code == ERROR_WINHTTP_TIMEOUT && dns_error == ERROR_SUCCESS);
        }
        if (started != Clock::time_point{}) {
            const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            TVBOX_LOG_DEBUG(kLogTag, "WinHTTP transport error=%lu phase=%s elapsed_ms=%.3f resolve_ms=%d connect_ms=%d write_ms=%d read_ms=%d",
                            static_cast<unsigned long>(code), phase, ms, timeout, connect_budget,
                            limits.write ? std::min(timeout, limits.write) : timeout,
                            limits.read ? std::min(timeout, limits.read) : timeout);
        }
        if (debug) logRequestTimes(handle, parts, preResolveMs, code, 0);
        close_request();
        return response;
    }

    // 状态码
    DWORD status = 0;
    DWORD status_size = sizeof(status);
    WinHttpQueryHeaders(handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                        WINHTTP_NO_HEADER_INDEX);
    response.setStatusCode(static_cast<long>(status));
    response.setEffectiveUrl(url);
    if (request.followRedirects()) {
        DWORD url_size = 0;
        WinHttpQueryOption(handle, WINHTTP_OPTION_URL, nullptr, &url_size);
        if (url_size >= sizeof(wchar_t)) {
            std::wstring effective_url(url_size / sizeof(wchar_t), L'\0');
            if (WinHttpQueryOption(handle, WINHTTP_OPTION_URL, effective_url.data(), &url_size) &&
                effective_url.front() != L'\0') {
                response.setEffectiveUrl(fromWide(effective_url.c_str()));
            }
        }
    }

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

    if (worker_transport_progress && started != Clock::time_point{}) {
        auto length = response.header("Content-Length");
        if (length.empty() || length.find_first_not_of("0123456789") != std::string::npos)
            length = "-";
        TVBOX_LOG_DEBUG(kLogTag, "WinHTTP worker headers status=%lu length=%s request_sha256=%s",
                        static_cast<unsigned long>(status), length.c_str(),
                        crypto::sha256Hex(url).c_str());
    }

    if (!worker_transport_progress && started != Clock::time_point{}) {
        auto length = response.header("Content-Length");
        if (length.empty() || length.find_first_not_of("0123456789") != std::string::npos) length = "-";
        TVBOX_LOG_DEBUG(kLogTag, "WinHTTP response headers status=%lu length=%s content_range=%d",
                        static_cast<unsigned long>(status), length.c_str(),
                        !response.header("Content-Range").empty());
    }

    // 响应体
    std::string raw_body;
    DWORD available = 0;

    DWORD body_read_error = ERROR_SUCCESS;
    std::vector<char> buffer;
    while (true) {
        BOOL queried = WinHttpQueryDataAvailable(handle, asynchronous ? nullptr : &available);
        if (asynchronous && (queried = state.wait(queried, read_budget))) available = state.count;
        if (!queried) {
            body_read_error = GetLastError();
            break;
        }
        if (available == 0) break;

        if (request.maxResponseBytes() && available > request.maxResponseBytes() - raw_body.size()) {
            body_read_error = ERROR_FILE_TOO_LARGE;
            break;
        }
        buffer.resize(available);
        DWORD read = 0;
        BOOL received = WinHttpReadData(handle, buffer.data(), available, asynchronous ? nullptr : &read);
        if (asynchronous && (received = state.wait(received, read_budget))) read = state.count;
        if (!received) {
            body_read_error = GetLastError();
            break;
        }
        if (read == 0) {
            body_read_error = ERROR_HANDLE_EOF;
            break;
        }
        raw_body.append(buffer.data(), read);
        if (worker_transport_progress && status >= 200 && status < 300) {
            worker_transport_progress->store(WorkerTransportClock::now().time_since_epoch().count(),
                                             std::memory_order_relaxed);
        }
    }

    if (debug) logRequestTimes(handle, parts, preResolveMs, body_read_error, status);
    close_request();

    if (body_read_error != ERROR_SUCCESS) {
        if (started != Clock::time_point{}) {
            const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
            TVBOX_LOG_DEBUG(kLogTag,
                            "WinHTTP transport error=%lu phase=body elapsed_ms=%.3f status=%lu bytes=%zu",
                            static_cast<unsigned long>(body_read_error), ms,
                            static_cast<unsigned long>(status), raw_body.size());
        }
        response.setError("读取响应体失败：" + std::to_string(body_read_error), transportFailure(body_read_error));
        {
            const char* sdk = HttpClient::describeTransportError(static_cast<long>(body_read_error));
            const std::string diagnostic =
                "读取响应体失败：" + std::to_string(body_read_error) +
                (sdk[0] ? std::string("(") + sdk + ")" : "") + " phase=body url=" +
                HttpClient::redactUrlForDiagnostics(request.fullUrl());
            const auto operation = operation_key.empty()
                ? HttpClient::operationKeyForDiagnostics(request.fullUrl()) : operation_key;
            if (const auto& trace = request.transportTrace()) trace->recordFor(operation, diagnostic);
            else TransportTrace::recordCurrent(operation, diagnostic);
        }
        return response;
    }

    // 解压
    const std::string encoding = str::toLower(response.header("Content-Encoding"));
    // A bounded caller requests identity. Never expand a compressed response beyond its budget.
    if (request.maxResponseBytes() && !encoding.empty() && encoding != "identity") {
        response.setError("Unexpected encoding for bounded response");
        return response;
    }
    if (!raw_body.empty() && encoding.find("gzip") != std::string::npos) {
        std::string decoded;
        if (inflateGzip(raw_body, decoded)) {
            response.setBody(std::move(decoded));
            if (encoding == "gzip") response.markGzipDecoded();
            response.removeHeader("Content-Encoding");
        } else {
            response.setBody(std::move(raw_body));
        }
    } else if (!raw_body.empty() && encoding.find("deflate") != std::string::npos) {
        std::vector<uint8_t> decoded;
        if (inflateZlib(reinterpret_cast<const uint8_t*>(raw_body.data()), raw_body.size(),
                        decoded)) {
            response.setBody(std::string(reinterpret_cast<const char*>(decoded.data()),
                                         decoded.size()));
            response.removeHeader("Content-Encoding");
        } else {
            response.setBody(std::move(raw_body));
        }
    } else {
        response.setBody(std::move(raw_body));
    }

    if (status == 206 && started != Clock::time_point{}) {
        const auto& data = response.body();
        const auto prefix_end = data.begin() + std::min<size_t>(8192, data.size());
        TVBOX_LOGD(kLogTag, "range body bytes=%zu prefix_nonzero=%d",
                   data.size(), std::any_of(data.begin(), prefix_end, [](char byte) { return byte != 0; }));
    }

    // 挑战/验证类站点在 302 跳转的中间响应上下发验证 cookie（__cdn_verified 之类），
    // 这些响应不带正文，但仍必须捕捉，否则验证状态永远建立不起来。
    if (request.transportCookiesEnabled() && address.empty() && cloud.empty()) {
        for (const auto& header : response.headers()) {
            if (str::toLower(header.first) != "set-cookie") continue;
            TVBOX_LOGD(kLogTag, "WinHTTP Set-Cookie on status=%ld name=%.48s", static_cast<long>(status),
                       header.second.substr(0, header.second.find('=')).c_str());
            break;
        }
        captureCookies(response);
    }

    TVBOX_LOGD(kLogTag, "WinHTTP status=%ld bytes=%zu", static_cast<long>(status),
               response.body().size());
    // R28：只有"同一逻辑操作"（同一主机+端口+路径）在失败后真成功，才撤销那条失败。
    if (record_recovery) {
        // 只有"最终结果"才算恢复；重定向中间跳的成功不撤销任何失败。
        const auto operation = operation_key.empty()
            ? HttpClient::operationKeyForDiagnostics(request.fullUrl()) : operation_key;
        if (const auto& trace = request.transportTrace()) trace->recordRecovery(operation);
        else TransportTrace::recoveryCurrent(operation);
    }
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
