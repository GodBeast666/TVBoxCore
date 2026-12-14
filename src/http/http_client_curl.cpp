// HTTP 客户端 —— libcurl 后端
//
// 与 WinHTTP 后端实现同一套 HttpClient 接口，由 CMake 按 TVBOX_HTTP_BACKEND 二选一编译。
// 本后端把 TLS 交给 libcurl 编译进来的 OpenSSL（而不是 Schannel），因此在
// WinHTTP/Schannel 因 SSPI 凭据不可用而恒失败的环境里仍能完成 HTTPS。
//
// 对等性要点（与 http_client_winhttp.cpp 同口径）：
//   * 传输诊断文本：`请求失败：<CURLE 文本> phase=<connect|send|headers|body> url=<脱敏目标>`，
//     写入请求自带的 TransportTrace（recordFor/recordRecovery），字段与 WinHTTP 一致脱敏；
//   * 重定向自己跟（20 跳上限、同目标连续 3 跳判死循环），跨主机剥离
//     Host/Authorization/Proxy-Authorization/Cookie，http→https 升级，POST 非 307/308 转 GET；
//   * 中间跳的 Set-Cookie 会被捕捉（挑战类站点靠它推进验证状态）；
//   * 网盘 Cookie（CloudCookieScope）按主机/路径/端口匹配注入，且强制证书校验（与 WinHTTP 一致）；
//   * 证书校验：VERIFYPEER=1/VERIFYHOST=2，最低 TLS1.2；信任源是**随包内嵌的 Mozilla CA
//     bundle**（build-time 数据，CMake 的 tvbox_ca_bundle_embed 编译进 DLL），不是 Windows
//     系统证书库——本机系统根证书库不可读，CURLSSLOPT_NATIVE_CA 不可用（见 THIRD-PARTY-NOTICES.md）。
//     内嵌 bundle 与系统/企业根库不等价，`verify_ssl=1` 时企业私有 CA 签发的站点会被拒；
//   * custom DNS：performResolved 用 CURLOPT_RESOLVE 把 host:port 固定到给定地址
//     （IPv6 按 `[addr]` 形式），并在连接失败时依次尝试其余地址；
//   * worker 停止事件：libcurl 进度回调轮询，停止后中止请求；
//   * 本机回环探测：未声明 local_proxy 时直接本地失败（不发 socket），声明后 500ms 上限。
#include "http/http_client.h"

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "core/transport_trace.h"
#include "http/cloud_cookies.h"
#include "http/worker_transport_stop.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

#if defined(TVBOX_EMBEDDED_CA_BUNDLE)
#include "tvbox_ca_bundle.inc"
#endif

namespace tvbox {

// 网盘 Cookie 能力：performResolved 已按 WinHTTP 同口径注入 CloudCookieScope::current()
// 的 cookie（HTTPS 默认端口、无自定义 DNS/代理、单跳请求），并强制证书校验。
bool HttpClient::supportsCloudCookies() { return true; }

namespace {

const char* kLogTag = "http";

std::once_flag g_init_once;
bool g_initialized = false;

constexpr long kMaxRedirects = 20;
constexpr int kMaxDnsAddresses = 8;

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

// URL 的最小解析（不依赖 WinHTTP）：scheme/host/port/path/是否 TLS。
struct ParsedUrl {
    bool valid = false;
    bool secure = false;
    std::string host;
    unsigned port = 0;
    std::string path = "/";
};

std::string lowerAscii(std::string text) {
    for (auto& ch : text) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return text;
}

ParsedUrl parseUrl(const std::string& url) {
    ParsedUrl parts;
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return parts;
    const std::string scheme = lowerAscii(url.substr(0, scheme_end));
    if (scheme != "http" && scheme != "https") return parts;
    parts.secure = scheme == "https";
    const size_t authority_start = scheme_end + 3;
    size_t authority_end = url.find_first_of("/?#", authority_start);
    if (authority_end == std::string::npos) authority_end = url.size();
    std::string authority = url.substr(authority_start, authority_end - authority_start);
    if (const auto at = authority.rfind('@'); at != std::string::npos) authority = authority.substr(at + 1);
    if (authority.empty()) return parts;

    parts.port = parts.secure ? 443 : 80;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string::npos) return parts;
        parts.host = authority.substr(1, close - 1);
        if (close + 1 < authority.size() && authority[close + 1] == ':') {
            const auto port_text = authority.substr(close + 2);
            if (!port_text.empty() && port_text.find_first_not_of("0123456789") == std::string::npos) {
                parts.port = static_cast<unsigned>(std::stoul(port_text));
            }
        }
    } else if (const auto colon = authority.rfind(':'); colon != std::string::npos) {
        parts.host = authority.substr(0, colon);
        const auto port_text = authority.substr(colon + 1);
        if (!port_text.empty() && port_text.find_first_not_of("0123456789") == std::string::npos) {
            parts.port = static_cast<unsigned>(std::stoul(port_text));
        } else if (!port_text.empty()) {
            return parts;
        }
    } else {
        parts.host = authority;
    }
    if (parts.host.empty() || parts.port == 0 || parts.port > 65535) return parts;

    size_t path_end = url.find('#', authority_end);
    if (path_end == std::string::npos) path_end = url.size();
    parts.path = (authority_end < path_end) ? url.substr(authority_end, path_end - authority_end) : std::string("/");
    if (parts.path.empty()) parts.path = "/";
    if (parts.path.front() != '/') parts.path.insert(parts.path.begin(), '/');
    parts.valid = true;
    return parts;
}

// 把相对 Location 解析成绝对 URL（够用的子集：绝对/协议相对/绝对路径/相对路径/仅查询串）。
std::string resolveRedirect(const std::string& base, const std::string& location) {
    const auto scheme_pos = location.find("://");
    if (scheme_pos != std::string::npos) return location;
    const auto parts = parseUrl(base);
    if (!parts.valid) return {};
    const std::string origin = (parts.secure ? "https://" : "http://") + parts.host +
        ((parts.secure && parts.port == 443) || (!parts.secure && parts.port == 80)
             ? std::string()
             : ":" + std::to_string(parts.port));
    if (location.rfind("//", 0) == 0) return (parts.secure ? "https:" : "http:") + location;
    if (!location.empty() && location.front() == '/') return origin + location;
    if (!location.empty() && location.front() == '?') {
        const auto query = parts.path.find('?');
        return origin + (query == std::string::npos ? parts.path : parts.path.substr(0, query)) + location;
    }
    auto directory = parts.path;
    if (const auto query = directory.find('?'); query != std::string::npos) directory.resize(query);
    const auto slash = directory.rfind('/');
    directory = slash == std::string::npos ? std::string("/") : directory.substr(0, slash + 1);
    return origin + directory + location;
}

// 仅把 "http://host[:80]" 升到 https（用于 followSslRedirects 的防降级语义）。
std::string upgradeToHttps(const std::string& url) {
    const auto parts = parseUrl(url);
    if (!parts.valid || parts.secure) return url;
    std::string upgraded = "https://" + parts.host + (parts.port == 80 ? "" : ":" + std::to_string(parts.port)) +
                           parts.path;
    return upgraded;
}

bool isLoopbackHost(const std::string& host) {
    const auto folded = lowerAscii(host);
    return folded == "127.0.0.1" || folded == "localhost" || folded == "::1" || folded == "[::1]";
}

bool isIpLiteral(const std::string& host) {
    if (host.empty() || host.find(':') != std::string::npos) return true;
    return host.find('.') != std::string::npos &&
           host.find_first_not_of("0123456789.") == std::string::npos;
}

// IPv6 地址必须用方括号包起来才能进 CURLOPT_RESOLVE（`host:port:[addr]`）；
// 不带括号时 libcurl 会把地址里的冒号当端口分隔符解析坏。
std::string resolveAddress(const std::string& address) {
    if (address.find(':') != std::string::npos && address.find_first_of("[]") == std::string::npos) {
        return "[" + address + "]";
    }
    return address;
}

// 自适应 IPv4 优先：本机无 IPv6 路由时，先解析 A 再连，避免 AAAA 白等 connect 超时。
std::string preferredIpv4Address(const std::string& host) {
    if (host.empty() || isIpLiteral(host)) return {};
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || result == nullptr) return {};
    char text[INET_ADDRSTRLEN] = {0};
    std::string address;
    if (result->ai_family == AF_INET) {
        const auto* address4 = reinterpret_cast<const sockaddr_in*>(result->ai_addr);
        if (inet_ntop(AF_INET, &address4->sin_addr, text, sizeof(text)) != nullptr) address = text;
    }
    freeaddrinfo(result);
    return address;
}

// 阶段判定：connect → 未连上；send → 已连但没发出/没收到响应头；headers → 收到头之前；
// body → 已收到响应头但正文读失败。
enum class FailurePhase { Connect, Send, Headers, Body };

FailurePhase classifyFailure(CURLcode code) {
    switch (code) {
        case CURLE_COULDNT_RESOLVE_PROXY:
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_CONNECT:
        case CURLE_OPERATION_TIMEDOUT:
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_SSL_ISSUER_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:
            return FailurePhase::Connect;
        case CURLE_RECV_ERROR:
            // 传输中断：只有已经收到响应头且开始读正文时才算 body 阶段。
            return FailurePhase::Headers;
        case CURLE_PARTIAL_FILE:
        case CURLE_HTTP_RETURNED_ERROR:
            return FailurePhase::Body;
        case CURLE_SEND_ERROR:
        case CURLE_GOT_NOTHING:
        case CURLE_HTTP2:
        case CURLE_HTTP2_STREAM:
        case CURLE_ABORTED_BY_CALLBACK:
            return FailurePhase::Send;
        default:
            return FailurePhase::Headers;
    }
}

const char* phaseName(FailurePhase phase) {
    switch (phase) {
        case FailurePhase::Connect: return "connect";
        case FailurePhase::Send: return "send";
        case FailurePhase::Headers: return "headers";
        case FailurePhase::Body: return "body";
    }
    return "headers";
}

bool connectionFailed(CURLcode code) {
    return code == CURLE_COULDNT_CONNECT || code == CURLE_COULDNT_RESOLVE_HOST ||
           code == CURLE_COULDNT_RESOLVE_PROXY;
}

struct TransferState {
    // 当前跳的响应头（新状态行会清空上一跳）
    bool header_block_seen = false;
    long status = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    // 本次发送里所有状态行出现过的 Set-Cookie（含 1xx/中间跳；由调用方按
    // 传输 Cookie 开关决定捕捉）。libcurl 在一次 perform 里只跟 0 跳，所以这里
    // 实际只覆盖同一跳的多个头块，中间跳由 performResolved 每跳结束后 capture。
    std::vector<std::string> set_cookie_lines;
    // 跳数上限判定：非 2xx/3xx 视为"最终结果"
    bool stop_header_capture = false;
    // 已出现的状态行数（含重定向中间跳）
    long status_lines = 0;
    // 正文
    bool writing_body = false;
    size_t max_response_bytes = 0;
    std::string body;
    // 取消
    std::chrono::steady_clock::time_point started;
    long timeout_ms = 0;
    // 第一次收到响应字节（含部分头）的时刻：用于区分"连接期失败"与"读响应期失败"。
    std::chrono::steady_clock::time_point first_read_at{};
};

size_t writeCallback(char* data, size_t size, size_t count, void* userdata) {
    auto* state = static_cast<TransferState*>(userdata);
    const size_t total = size * count;
    if (state == nullptr || total == 0) return total;
    if (state->first_read_at == std::chrono::steady_clock::time_point{}) {
        state->first_read_at = std::chrono::steady_clock::now();
    }
    if (!state->writing_body) return total;
    if (state->max_response_bytes && total > state->max_response_bytes - state->body.size()) return 0;
    state->body.append(data, total);
    return total;
}

size_t headerCallback(char* data, size_t size, size_t count, void* userdata) {
    auto* state = static_cast<TransferState*>(userdata);
    const size_t total = size * count;
    if (state == nullptr) return total;
    std::string line(data, total);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    if (line.empty()) return total;                        // 头块结束
    if (line.compare(0, 5, "HTTP/") == 0) {
        state->header_block_seen = true;
        state->headers.clear();
        ++state->status_lines;
        const auto space = line.find(' ');
        if (space != std::string::npos) {
            long status = 0;
            try {
                status = std::stol(line.substr(space + 1, 3));
            } catch (...) {
                status = 0;
            }
            state->status = status;
        }
        return total;
    }
    const auto colon = line.find(':');
    if (colon == std::string::npos) return total;
    std::string name = str::trim(line.substr(0, colon));
    std::string value = str::trim(line.substr(colon + 1));
    if (str::toLower(name) == "set-cookie") state->set_cookie_lines.push_back(value);
    if (!name.empty()) state->headers.emplace_back(std::move(name), std::move(value));
    return total;
}

// 每跳结束（不再跟随重定向）时打开正文写入。
void beginBody(TransferState* state) { state->writing_body = true; }

int xferInfoCallback(void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* state = static_cast<TransferState*>(userdata);
    if (state == nullptr) return 0;
#ifdef _WIN32
    if (worker_transport_stop_event != nullptr &&
        WaitForSingleObject(worker_transport_stop_event, 0) == WAIT_OBJECT_0) {
        return 1;   // 中止：libcurl 返回 CURLE_ABORTED_BY_CALLBACK
    }
#endif
    if (worker_transport_progress != nullptr) {
        worker_transport_progress->store(
            WorkerTransportClock::now().time_since_epoch().count(), std::memory_order_relaxed);
    }
    return 0;
}

void resetTransferState(TransferState* state, long timeout_ms) {
    state->header_block_seen = false;
    state->status = 0;
    state->headers.clear();
    state->set_cookie_lines.clear();
    state->stop_header_capture = false;
    state->status_lines = 0;
    state->writing_body = false;
    state->body.clear();
    state->started = std::chrono::steady_clock::now();
    state->timeout_ms = timeout_ms;
    state->first_read_at = std::chrono::steady_clock::time_point{};
}

void applyEmbeddedCaBundle(CURL* curl) {
#if defined(TVBOX_EMBEDDED_CA_BUNDLE)
    // 累积到静态缓冲，生命周期覆盖进程（CURLOPT_CAINFO_BLOB 不复制内容）。
    static std::string* bundle = [] {
        auto* text = new std::string();
        for (int i = 0; i < detail::kCaBundleCertificateCount; ++i) {
            text->append(detail::kCaBundleCertificates[i]);
        }
        return text;
    }();
    if (bundle->empty()) return;
    curl_blob blob{};
    blob.data = const_cast<char*>(bundle->data());
    blob.len = bundle->size();
    blob.flags = CURL_BLOB_NOCOPY;
    curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob);
#endif
}

void recordTransportFailure(const HttpRequest& request, CURLcode code, const char* detail,
                            FailurePhase phase, const std::string& operation_key,
                            const std::string& verify_detail = std::string()) {
    const char* text = (detail != nullptr && *detail != '\0') ? detail : curl_easy_strerror(code);
    std::string error = std::string("请求失败：") + (text != nullptr ? text : "未知错误");
    // 证书校验失败时补一句 TLS 校验结论（数值 + 内嵌 CA bundle 来源），便于区分
    // "证书链不在随包 Mozilla bundle 里"与"网络不通"。
    if (!verify_detail.empty() && error.find("verify result") == std::string::npos) {
        error += "；" + verify_detail;
    }
    const std::string diagnostic = error + " phase=" + phaseName(phase) + " url=" +
                                   HttpClient::redactUrlForDiagnostics(request.fullUrl());
    const auto operation = operation_key.empty()
        ? HttpClient::operationKeyForDiagnostics(request.fullUrl()) : operation_key;
    if (const auto& trace = request.transportTrace()) trace->recordFor(operation, diagnostic);
    else TransportTrace::recordCurrent(operation, diagnostic);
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
    // 版本串里带上 TLS 后端（OpenSSL/3.5.10），一眼能看出不是 Schannel。
    const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
    std::string text = info != nullptr && info->version != nullptr ? info->version : "libcurl";
    if (info != nullptr && info->ssl_version != nullptr) text += " " + std::string(info->ssl_version);
    else text += " (no TLS backend)";
    return text;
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
        if (str::toLower(header.first) == "set-cookie") captureSetCookieLine(header.second);
    }
}

// Set-Cookie: name=value; Path=/; ...
// 只取第一段 name=value：属性（Path/Domain/Expires/Secure…）不进入会话池。
void HttpClient::captureSetCookieLine(const std::string& line) {
    size_t semicolon = line.find(';');
    std::string pair = (semicolon == std::string::npos) ? line : line.substr(0, semicolon);
    size_t equals = pair.find('=');
    if (equals == std::string::npos) return;

    std::string name = str::trim(pair.substr(0, equals));
    std::string value = str::trim(pair.substr(equals + 1));
    if (!name.empty()) {
        setCookie(name, value);
    }
}

HttpResponse HttpClient::perform(const HttpRequest& input) {
    // WinHTTP 侧同样把"跟随重定向 / 有云 Cookie / 有 DNS 规则"都交给 performResolved；
    // 这里默认也走同一条链：重定向由本文件自己跟（跨主机剥离凭据、中间跳 cookie、
    // 死循环检测），DNS 规则用 CURLOPT_RESOLVE 固定到目标地址。
    return performResolved(input, {}, [](const std::function<void()>& operation) { operation(); });
}

HttpResponse HttpClient::performResolved(const HttpRequest& input, const DnsLookup& lookup,
                                         const BlockingIo& block) {
    HttpResponse response;
    auto request = input;
    applyDefaults(request);
    // limit == 0 表示"按 request 的策略跟随"；> 0 时是显式上限。
    const unsigned limit = request.followRedirects() ? kMaxRedirects : 0;
    // 与 WinHTTP 的 performResolved 一致：重定向由本函数逐跳处理，所以进入循环后
    // "当前这一跳"是单跳请求。网盘 Cookie 注入只在单跳请求上做（见下），如果继续
    // 保留 followRedirects=true，注入条件 !followRedirects() 永远不成立 →
    // 宿主配置的网盘 Cookie 会被静默丢弃（R30-TLS-REVIEW B4 的原始缺陷）。
    request.setFollowRedirects(false);

    // 整个重定向链属于同一个"逻辑操作"：失败/恢复都归到最初那次请求的 key。
    const std::string operation_key = operationKeyForDiagnostics(input.fullUrl());
    const auto limits = request.phaseLimits();
    int timeout_ms = request.timeoutMs() > 0 ? request.timeoutMs() : timeout_ms_;
    const auto deadline_base = std::chrono::steady_clock::now();

    // 网盘 Cookie（CloudCookieScope）注入 —— 与 WinHTTP 的 performOnce 同口径：
    //   * 只在"单跳 HTTPS 请求"上注入（request.followRedirects() 已在上面设为 false，
    //     重定向由本函数逐跳处理），避免 Cookie 跟着重定向跑到别的主机；
    //   * 只有 HTTPS 默认端口、无自定义 DNS、无显式代理时注入；
    //   * 请求头含非法字符（CR/LF/NUL、伪头部）时不注入；
    //   * 注入后强制要求证书校验（云盘凭据只在已认证的通道上发送）。
    // 原先 supportsCloudCookies() 返回 true 却没有实现，网盘 Cookie 被静默丢弃。
    std::string cookie = request.cookie();
    // 请求头里的 Cookie（JAR 常用这种写法）必须并进最终的 Cookie 头。
    {
        bool merged = false;
        for (const auto& header : request.headers()) {
            if (str::toLower(header.first) != "cookie" || header.second.empty()) continue;
            if (!cookie.empty()) cookie += "; ";
            cookie += header.second;
            merged = true;
        }
        if (merged) request.removeHeader("Cookie");
    }
    {
        const auto cloud_jar = CloudCookieScope::current();
        const ParsedUrl original = parseUrl(request.fullUrl());
        if (cloud_jar && original.valid && original.secure && original.port == 443 && !lookup &&
            request.dnsOverrides().empty() && request.proxy().empty() && !request.followRedirects()) {
            bool unsafe_headers = cookie.find_first_of("\r\n\0", 0, 3) != cookie.npos;
            for (const auto& header : request.headers()) {
                const auto key = str::toLower(header.first);
                if (key == "host" || key.find_first_of(": \t\r\n\0", 0, 6) != key.npos ||
                    header.second.find_first_of("\r\n\0", 0, 3) != header.second.npos) {
                    unsafe_headers = true;
                }
            }
            if (!unsafe_headers) {
                const std::string cloud =
                    mergeCloudCookies(cloud_jar, original.host, original.path, cookie);
                if (!cloud.empty()) {
                    cookie = cloud;
                    request.setVerifySsl(true);
                }
            }
        }
    }

    // limit == 0（不跟随重定向）：只发一次；否则最多 limit 跳。
    for (unsigned redirects = 0; limit == 0 ? redirects == 0 : redirects <= limit; ++redirects) {
        const ParsedUrl parts = parseUrl(request.fullUrl());
        if (!parts.valid) {
            response.setError("URL 解析失败");
            return response;
        }

        // 回环探测策略：宿主声明的本地代理端口（local_proxy_port 或 local_proxy_probe_ports）
        // 按普通请求处理并封顶超时；未声明的回环端口不再直接判"没有服务"，而是真实发起连接，
        // 让 ECONNREFUSED 自然发生 —— JAR 常靠这个异常判定"端口没开"再走回退路径，
        // 宿主提前返回会打断它的控制流（频道 495 的播放阶段就是这样被打断的）。
        if (isLoopbackHost(parts.host)) {
            const std::string configured_host = localProxyHost();
            const int configured_port = localProxyPort();
            const bool same_host = !configured_host.empty() &&
                                   lowerAscii(configured_host) == lowerAscii(parts.host);
            bool declared = same_host && configured_port > 0 &&
                            static_cast<int>(parts.port) == configured_port;
            if (!declared && same_host) {
                for (const int port : localProxyProbePorts()) {
                    if (port == static_cast<int>(parts.port)) { declared = true; break; }
                }
            }
            if (declared && timeout_ms > 500) timeout_ms = 500;
        }

        // 自定义 DNS：把 host:port 固定到给定地址（TLS SNI/证书校验仍用原主机名）。
        std::vector<std::string> addresses;
        std::string pinned;
        if (lookup) {
            addresses = lookup(parts.host);
            if (addresses.empty()) {
                response.setError("DNS lookup returned no addresses");
                return response;
            }
            if (addresses.size() > kMaxDnsAddresses) addresses.resize(kMaxDnsAddresses);
        } else {
            pinned = request.dnsOverrides().target(parts.host);
            if (pinned.empty() && !isLoopbackHost(parts.host) && request.proxy().empty()) {
                pinned = preferredIpv4Address(parts.host);   // 自适应 IPv4 优先
            }
        }

        const auto remaining = [&]() -> long {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - deadline_base).count();
            return static_cast<long>(std::max<long long>(100, static_cast<long long>(timeout_ms) - elapsed));
        };

        CURLcode code = CURLE_OK;
        char error_buffer[CURL_ERROR_SIZE] = {0};
        TransferState state;
        state.max_response_bytes = request.maxResponseBytes();
        const size_t attempts = !addresses.empty() ? addresses.size() : 1;
        std::string used_error;
        std::chrono::steady_clock::time_point first_read_at{};
        // 多地址回退：一次 perform 只在一个 lambda 里，`return` 只能退出 lambda，
        // 所以"是否换下一个地址"必须由外层循环判断 —— 原实现里外层看到 addresses
        // 非空就无条件 break，多地址回退从来没有真正生效过。
        bool retry_next_address = false;
        long verified_status = -1;
        std::string verified_detail;
        for (size_t attempt = 0; attempt < attempts; ++attempt) {
            error_buffer[0] = '\0';
            state.first_read_at = std::chrono::steady_clock::time_point{};
            retry_next_address = false;
            // TLS 握手上的 X509 校验结果（多地址重试时只保留最后一次）。
            verified_status = -1;
            verified_detail.clear();
            block([&] {
                CURL* curl = static_cast<CURL*>(handle_);
                curl_easy_reset(curl);
                resetTransferState(&state, timeout_ms);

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

                const std::string url = request.fullUrl();
                curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
                curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error_buffer);
                curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCallback);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &state);
                curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, headerCallback);
                curl_easy_setopt(curl, CURLOPT_HEADERDATA, &state);
                curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
                curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferInfoCallback);
                curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &state);

                const long budget = remaining();
                curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, budget);
                long connect_ms = budget < 5000 ? budget : 5000L;
                if (limits.connect > 0) connect_ms = std::min<long>(connect_ms, limits.connect);
                curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, connect_ms);

                // 重定向由本函数自己跟（跨主机剥离凭据、中间跳 cookie、死循环检测）。
                curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
                curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 0L);

                // 证书校验：默认开启；verify 关闭时与 WinHTTP 的 IGNORE_* 等价。
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, request.verifySsl() ? 1L : 0L);
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, request.verifySsl() ? 2L : 0L);
                // 显式固定最低 TLS 1.2（与 WinHTTP 的强度对齐，不依赖库默认值）。
                // 只设下限：TLS1.3 仍会被协商。
                curl_easy_setopt(curl, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
                applyEmbeddedCaBundle(curl);

                curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
                if (!request.defaultAcceptEncodingEnabled()) {
                    // Suppress libcurl's generated header without changing response decoding.
                    header_list.append("Accept-Encoding:");
                }
                curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);

                if (!request.userAgent().empty()) {
                    curl_easy_setopt(curl, CURLOPT_USERAGENT, request.userAgent().c_str());
                }
                if (!cookie.empty()) {
                    curl_easy_setopt(curl, CURLOPT_COOKIE, cookie.c_str());
                }
                if (!request.proxy().empty()) {
                    curl_easy_setopt(curl, CURLOPT_PROXY, request.proxy().c_str());
                } else {
                    // 不要使用环境变量里的代理：请求的代理只来自宿主配置。
                    curl_easy_setopt(curl, CURLOPT_PROXY, "");
                }

                std::string resolve_line;
                if (!addresses.empty()) {
                    // IPv6 地址要加方括号（host:port:[addr]），否则冒号会被当成端口分隔符。
                    resolve_line = parts.host + ":" + std::to_string(parts.port) + ":" +
                                   resolveAddress(addresses[attempt]);
                } else if (!pinned.empty()) {
                    resolve_line = parts.host + ":" + std::to_string(parts.port) + ":" + resolveAddress(pinned);
                }
                CurlListGuard resolve_list;
                if (!resolve_line.empty()) {
                    resolve_list.append(resolve_line);
                    curl_easy_setopt(curl, CURLOPT_RESOLVE, resolve_list.list);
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
                beginBody(&state);

                code = curl_easy_perform(curl);
                used_error = error_buffer;
                first_read_at = state.first_read_at;
                // 证书校验结果用于诊断（只输出数值与标准短句，不透传证书主体）。
                char* verify_result = nullptr;
                if (curl_easy_getinfo(curl, CURLINFO_TLS_SSL_PTR, &verify_result) == CURLE_OK &&
                    verify_result != nullptr && sizeof(verify_result) == sizeof(int)) {
                    verified_status = *reinterpret_cast<int*>(verify_result);
                }
                if (verified_status >= 0 &&
                    (static_cast<unsigned long>(verified_status) & 0x1u) == 0) {
                    verified_detail = "openSSL verify result rejected the certificate (" +
                                      std::to_string(verified_status) + ")";
                    if (used_error.empty()) used_error = verified_detail;
                }
                if (code != CURLE_OK && addresses.size() > 1 && attempt + 1 < addresses.size() &&
                    connectionFailed(code)) {
                    retry_next_address = true;   // 交给外层循环换下一个解析出的地址
                }
            });
            if (code == CURLE_OK || !retry_next_address) break;
            TVBOX_LOGD(kLogTag, "resolved address %u/%u failed (%d), trying next",
                       static_cast<unsigned>(attempt + 1), static_cast<unsigned>(attempts),
                       static_cast<int>(code));
        }

        if (code == CURLE_OK) {
            // libcurl 已按 Accept-Encoding 自动解压，并把 Content-Encoding 头去掉；
            // 这里按头（若仍存在）补标记，与 WinHTTP 的 markGzipDecoded 对齐。
            long status = state.status;
            response.setStatusCode(status);
            char* effective = nullptr;
            curl_easy_getinfo(static_cast<CURL*>(handle_), CURLINFO_EFFECTIVE_URL, &effective);
            response.setEffectiveUrl(effective != nullptr ? effective : request.fullUrl());
            response.clearHeaders();
            long reported_status = 0;
            curl_easy_getinfo(static_cast<CURL*>(handle_), CURLINFO_RESPONSE_CODE, &reported_status);
            response.setStatusCode(reported_status > 0 ? reported_status : status);
            for (const auto& header : state.headers) {
                response.addHeader(header.first, header.second);
            }
            const auto encoding = str::toLower(response.header("Content-Encoding"));
            if (encoding == "gzip") response.markGzipDecoded();
            if (encoding.find("gzip") != std::string::npos || encoding.find("deflate") != std::string::npos) {
                response.removeHeader("Content-Encoding");
            }
            response.setBody(std::move(state.body));
            // Set-Cookie 捕捉：每跳（含重定向中间跳）都捕捉 —— 挑战类 CDN 靠 302
            // 下发的验证 cookie 推进状态，只在最终响应上捕捉会一路空转。
            if (request.transportCookiesEnabled()) {
                for (const auto& line : state.set_cookie_lines) {
                    captureSetCookieLine(line);
                }
                captureCookies(response);
            }
            TVBOX_LOGD(kLogTag, "curl status=%ld bytes=%zu redirects=%u", response.statusCode(),
                       response.body().size(), redirects);
        } else {
            std::string detail = used_error;
            const bool cancelled = code == CURLE_ABORTED_BY_CALLBACK;
            if (detail.empty() && cancelled) detail = "HTTP transfer cancelled";
            // 阶段判定与 WinHTTP 对齐：已经读到响应字节（哪怕只是部分头）之后的中断属于
            // headers/body，纯连接期失败（从未收到任何字节）才是 connect。
            FailurePhase phase = classifyFailure(code);
            if (first_read_at != std::chrono::steady_clock::time_point{}) {
                if (phase == FailurePhase::Connect || phase == FailurePhase::Send) phase = FailurePhase::Headers;
            }
            recordTransportFailure(request, code, detail.c_str(), phase, operation_key, verified_detail);
            response.setError(cancelled ? "HTTP transfer cancelled"
                                        : std::string("请求失败：") +
                                              (detail.empty() ? curl_easy_strerror(code) : detail.c_str()));
            response.setStatusCode(0);
            TVBOX_LOGD(kLogTag, "curl transport error=%d phase=%s redirects=%u",
                       static_cast<int>(code), phaseName(phase), redirects);
            return response;
        }

        const long status = response.statusCode();
        const std::string location = response.header("Location");
        const bool redirect_status = status == 300 || status == 301 || status == 302 || status == 303 ||
                                     status == 307 || status == 308;
        if (limit == 0 || location.empty() || !redirect_status) {
            const auto operation = operation_key.empty()
                ? operationKeyForDiagnostics(request.fullUrl()) : operation_key;
            if (const auto& trace = input.transportTrace()) trace->recordRecovery(operation);
            else TransportTrace::recoveryCurrent(operation);
            return response;
        }

        std::string target = resolveRedirect(request.fullUrl(), location);
        if (target.empty()) {
            response.setError("Invalid HTTP redirect URL");
            return response;
        }
        const ParsedUrl redirected = parseUrl(target);
        if (!redirected.valid) {
            response.setError("Invalid HTTP redirect URL");
            return response;
        }
        if (parts.secure && !redirected.secure) {
            if (request.followSslRedirects()) {
                target = upgradeToHttps(target);
                TVBOX_LOGD(kLogTag, "upgraded HTTPS redirect to HTTPS endpoint");
            } else {
                // 策略拒绝跨方案跳转：链在这里结束，但不是"传输恢复"。
                return response;
            }
        } else if (!parts.secure && redirected.secure) {
            // http→https 是允许的升级方向（与 WinHTTP 一致）：无论 followSslRedirects
            // 都继续，因为这不构成降级。
        }
        // 到达重定向上限：返回最后一次 3xx 响应，但**不**记成恢复（链没有走完）。
        if (redirects + 1 > limit) {
            TVBOX_LOGD(kLogTag, "redirect limit reached after %u hops", redirects);
            return response;
        }
        const bool cross_origin = lowerAscii(parts.host) != lowerAscii(redirected.host) ||
                                  parts.port != redirected.port || parts.secure != redirected.secure;
        if (cross_origin) {
            TVBOX_LOGD(kLogTag, "redirect %u cross-origin cookie=%d", redirects,
                       request.cookie().empty() ? 0 : 1);
            for (const char* name : {"Host", "Authorization", "Proxy-Authorization", "Cookie"}) {
                request.removeHeader(name);
            }
            request.setCookie("");
        }
        if (request.method() == HttpMethod::POST && status != 307 && status != 308) {
            request.setMethod(HttpMethod::GET).setBody("", "");
            for (const char* name : {"Content-Length", "Content-Type", "Transfer-Encoding"}) {
                request.removeHeader(name);
            }
        }
        request.setUrl(target);
    }

    response.setError("Too many HTTP redirects");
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
