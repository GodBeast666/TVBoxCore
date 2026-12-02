#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "http/http_request.h"
#include "http/http_response.h"

namespace tvbox {

using DnsLookup = std::function<std::vector<std::string>(const std::string& hostname)>;
using BlockingIo = std::function<void(const std::function<void()>&)>;

// HTTP 客户端（libcurl 后端）
//
// 线程模型：一个 HttpClient 实例持有一个 CURL easy handle，不可多线程并发使用；
//          不同线程请各自持有实例（libcurl 全局初始化是线程安全的）。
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

    // libcurl 全局初始化/清理，进程内只需一次（内部用 call_once 保证）
    static void globalInit();
    static void globalCleanup();

    // libcurl 版本信息，便于诊断
    static std::string versionText();

private:
    HttpResponse performOnce(const HttpRequest& request, const std::string& address,
                             bool* connection_failed);
    void applyDefaults(HttpRequest& request) const;
    void captureCookies(const HttpResponse& response);

    std::vector<std::pair<std::string, std::string>> default_headers_;
    std::vector<std::pair<std::string, std::string>> cookies_;
    std::string user_agent_ =
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
    int timeout_ms_ = 15000;
    bool verify_ssl_ = true;

    void* handle_ = nullptr;    // 后端私有句柄（CURL*），避免头文件引入第三方类型
};

} // namespace tvbox
