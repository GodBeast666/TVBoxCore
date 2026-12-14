#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "http/http_request.h"
#include "http/http_response.h"

namespace tvbox {

namespace winhttp { class SessionPool; }

using DnsLookup = std::function<std::vector<std::string>(const std::string& hostname)>;
using BlockingIo = std::function<void(const std::function<void()>&)>;

// HTTP 客户端（后端由 CMake 的 TVBOX_HTTP_BACKEND 选择：默认 WinHTTP，可选 libcurl）
//
// 线程模型：一个 HttpClient 实例持有一个后端句柄（WinHTTP 会话/连接或 CURL easy
// handle），不可多线程并发使用；不同线程请各自持有实例（两者的全局初始化都是线程安全的）。
class HttpClient {
public:
    HttpClient();
    ~HttpClient();

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    // 发送请求
    HttpResponse perform(const HttpRequest& request);
    HttpResponse performResolved(const HttpRequest& request, const DnsLookup& lookup,
                                 const BlockingIo& block);

    // 便捷方法
    HttpResponse get(const std::string& url);
    HttpResponse post(const std::string& url, const std::string& body,
                      const std::string& content_type = "application/json;charset=UTF-8");

    // ---------------- 默认设置 ----------------

    void setDefaultHeader(const std::string& name, const std::string& value);
    void clearDefaultHeaders();

    void setUserAgent(const std::string& agent);
    void setTimeoutMs(int timeout_ms);
    void setVerifySsl(bool verify);

    // 会话级 Cookie（简化实现：按 name=value; 形式保存，随请求发送）
    void setCookie(const std::string& name, const std::string& value);
    void clearCookies();

    // 当前会话 Cookie 拼成的请求头形式（"a=b; c=d"）。
    std::string cookieHeader() const {
        std::string cookie;
        for (const auto& entry : cookies_) {
            if (!cookie.empty()) cookie += "; ";
            cookie += entry.first;
            cookie += '=';
            cookie += entry.second;
        }
        return cookie;
    }

    // 进程级传输初始化/清理（WinHTTP 会话池 / libcurl 全局初始化），内部用 call_once 保证只做一次
    // 宿主通过 tvbox_set_option("local_proxy_host"/"local_proxy_port") 声明本地代理。
    // 完全由配置决定，不写死地址与端口；未声明时视为没有本地代理。
    static void setLocalProxy(const std::string& host, int port);
    static const std::string& localProxyHost();
    static int localProxyPort();
    static void setLocalProxyProbePorts(std::vector<int> ports);
    static std::vector<int> localProxyProbePorts();
    static bool supportsCloudCookies();

    // SDK 错误码的可读名（WinHTTP/系统错误），仅用于诊断文本。
    static const char* describeTransportError(long code);

    // 脱敏：诊断里只保留字段名/结构，绝不带查询串、token、Cookie、签名 URL。
    // 规则：丢弃 query 与 fragment；路径段若像密钥（长 token、base64、hex、
    // JWT/签名样式）替换为 <redacted>。
    static std::string redactUrlForDiagnostics(const std::string& url);
    // 逻辑操作键（主机+端口+路径，不含查询/userinfo）：只用于判断"同一操作的失败后成功"，
    // 不进入任何错误文本。无法解析时返回空串（此时按"关系不可建立"保守处理）。
    static std::string operationKeyForDiagnostics(const std::string& url);

    static void globalInit();
    static void globalCleanup();

    // 后端版本信息（WinHTTP / libcurl + TLS 后端），便于诊断
    static std::string versionText();

private:
    // operation_key：本次"逻辑操作"的键（= 最初请求的 主机+端口+路径）。
    // 重定向的中间跳也共用同一个 key，这样失败归到同一个操作、且恢复只在最终结果记录。
    // record_recovery：仅在拿到"最终结果"（不再跟随重定向）时为 true。
    HttpResponse performOnce(const HttpRequest& request, const std::string& address,
                             bool* connection_failed, const std::string& operation_key,
                             bool record_recovery);
    void applyDefaults(HttpRequest& request) const;
    void captureCookies(const HttpResponse& response);
    // 单条 Set-Cookie 头 -> 会话池（curl 后端用它捕捉重定向中间跳的 cookie）。
    void captureSetCookieLine(const std::string& line);

    std::vector<std::pair<std::string, std::string>> default_headers_;
    std::vector<std::pair<std::string, std::string>> cookies_;
    std::string user_agent_ =
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
    int timeout_ms_ = 15000;
    bool verify_ssl_ = true;

#if defined(_WIN32) && !defined(TVBOX_HTTP_BACKEND_CURL)
    std::shared_ptr<winhttp::SessionPool> sessions_;
#else
    void* handle_ = nullptr;
#endif
};

} // namespace tvbox
