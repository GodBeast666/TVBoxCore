#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tvbox {

class TransportTrace;

class DnsOverrides {
public:
    void add(const std::string& rule);
    void clear() { targets_.clear(); }
    bool empty() const { return targets_.empty(); }
    std::string target(const std::string& hostname) const;

private:
    std::unordered_map<std::string, std::string> targets_;
};

enum class HttpMethod {
    GET,
    POST,
    HEAD
};

// HTTP 请求描述（不含连接状态，可复用于多次发送）
class HttpRequest {
public:
    HttpRequest() = default;
    explicit HttpRequest(const std::string& url) : url_(url) {}
    explicit HttpRequest(const char* url) : url_(url != nullptr ? url : "") {}

    // ---------------- 基本设置 ----------------

    HttpRequest& setUrl(const std::string& url) { url_ = url; return *this; }
    const std::string& url() const { return url_; }

    HttpRequest& setMethod(HttpMethod method) { method_ = method; return *this; }
    HttpMethod method() const { return method_; }

    // ---------------- 参数与头 ----------------

    // 查询参数（GET 拼到 URL，POST 仍拼到 URL）
    HttpRequest& addParam(const std::string& name, const std::string& value);
    const std::vector<std::pair<std::string, std::string>>& params() const { return params_; }

    HttpRequest& addHeader(const std::string& name, const std::string& value);
    void removeHeader(const std::string& name);
    const std::vector<std::pair<std::string, std::string>>& headers() const { return headers_; }

    // ---------------- 请求体 ----------------

    HttpRequest& setBody(const std::string& body,
                         const std::string& content_type = "application/json;charset=UTF-8");
    const std::string& body() const { return body_; }
    const std::string& contentType() const { return content_type_; }

    // ---------------- 选项 ----------------

    HttpRequest& setTimeoutMs(int timeout_ms) { timeout_ms_ = timeout_ms; return *this; }
    // Optional per-response byte budget. Zero preserves the normal unbounded behavior.
    HttpRequest& setMaxResponseBytes(size_t limit) { max_response_bytes_ = limit; return *this; }
    size_t maxResponseBytes() const { return max_response_bytes_; }
    int timeoutMs() const { return timeout_ms_; }
    struct PhaseLimits { int connect = 0, write = 0, read = 0; };
    void setPhaseLimits(PhaseLimits limits) { phase_limits_ = limits; }
    PhaseLimits phaseLimits() const { return phase_limits_; }

    HttpRequest& setFollowRedirects(bool follow) { follow_redirects_ = follow; return *this; }
    bool followRedirects() const { return follow_redirects_; }
    HttpRequest& setFollowSslRedirects(bool follow) { follow_ssl_redirects_ = follow; return *this; }
    bool followSslRedirects() const { return follow_ssl_redirects_; }

    HttpRequest& setVerifySsl(bool verify) { verify_ssl_ = verify; return *this; }
    bool verifySsl() const { return verify_ssl_; }

    HttpRequest& setUserAgent(const std::string& agent) { user_agent_ = agent; return *this; }
    const std::string& userAgent() const { return user_agent_; }

    void disableDefaultAcceptEncoding() { default_accept_encoding_ = false; }
    bool defaultAcceptEncodingEnabled() const { return default_accept_encoding_; }

    HttpRequest& setProxy(const std::string& proxy) { proxy_ = proxy; direct_ = false; return *this; }
    void useDirectConnection() { proxy_.clear(); direct_ = true; }
    bool directConnection() const { return direct_; }
    const std::string& proxy() const { return proxy_; }

    // A pooled native transport must not keep its own cookies for a stateless client.
    void disableTransportCookies() { transport_cookies_ = false; }
    bool transportCookiesEnabled() const { return transport_cookies_; }

    HttpRequest& setCookie(const std::string& cookie) { cookie_ = cookie; return *this; }
    const std::string& cookie() const { return cookie_; }

    void setDnsOverrides(const DnsOverrides& dns) { dns_overrides_ = dns; }
    const DnsOverrides& dnsOverrides() const { return dns_overrides_; }

    // 传输诊断轨迹：显式挂在请求上，随请求进入工作线程，不再依赖进程全局状态。
    // 未显式携带时，WinHTTP 使用当前调用绑定的轨迹（加载、详情或播放）。
    void setTransportTrace(std::shared_ptr<TransportTrace> trace) { transport_trace_ = std::move(trace); }
    const std::shared_ptr<TransportTrace>& transportTrace() const { return transport_trace_; }

    // ---------------- 辅助 ----------------

    // 返回拼接了查询参数的完整 URL
    std::string fullUrl() const;

private:
    std::string url_;
    HttpMethod method_ = HttpMethod::GET;
    std::vector<std::pair<std::string, std::string>> params_;
    std::vector<std::pair<std::string, std::string>> headers_;
    std::string body_;
    std::string content_type_;
    std::string user_agent_;
    std::string proxy_;
    bool direct_ = false;
    std::string cookie_;
    DnsOverrides dns_overrides_;
    std::shared_ptr<TransportTrace> transport_trace_;

    PhaseLimits phase_limits_;
    int timeout_ms_ = 15000;
    size_t max_response_bytes_ = 0;
    bool transport_cookies_ = true;
    bool default_accept_encoding_ = true;
    bool follow_redirects_ = true;
    bool follow_ssl_redirects_ = true;

    // 默认校验证书；TVBox 源站常用自签证书，调用方需显式关闭
    bool verify_ssl_ = true;
};

} // namespace tvbox
