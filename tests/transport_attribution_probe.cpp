// R28 定向回归：传输诊断的归因必须是"同一逻辑操作"，无关成功不得抹掉真实失败。
//
// 全部离线；本地服务使用**临时端口**（运行期申请，不写死）。
//
// WinHTTP 后端对 127.0.0.1 有策略：只有 local_proxy_host/port 与请求目标一致时才按普通
// 请求处理（否则提前返回 "local proxy not configured"，没有真实传输语义）。因此本探针把
// "需要真实成功的用例"放在声明端口上，"真实失败"用另一个被声明为本地代理的已关闭端口。
//
// 覆盖：
//   1) 同一逻辑操作失败后真成功 → 撤销该失败；
//   2) 无关的兄弟请求成功 → 不撤销更早的真实失败；
//   3) 重定向（302→200）完整响应 → 不撤销发起请求的失败；
//   4) HTTP 500 也是"完整响应" → 不撤销别的操作的失败；
//   5) 无关联失败只作为上下文，不冒充根因；
//   6) 空绑定嵌套不影响外层绑定（R27 回归保留）。
//
// 期望退出码 0。

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "core/transport_trace.h"
#include "http/http_client.h"
#include "http/http_request.h"

using namespace tvbox;

namespace {

int failures = 0;

void expect(bool ok, const char* what) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL %s\n", what);
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

#ifdef _WIN32

class Server {
public:
    // router: 路径 → (状态码, Location)；未命中时默认 200
    Server(int status, const char* location = nullptr)
        : status_(status), location_(location ? location : "") {
        listen_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_ == INVALID_SOCKET) return;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = 0;                     // 临时端口
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(listen_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) return;
        int size = sizeof(address);
        if (::getsockname(listen_, reinterpret_cast<sockaddr*>(&address), &size) != 0) return;
        port_ = ntohs(address.sin_port);
        if (::listen(listen_, 8) != 0) return;
        ready_ = true;
        thread_ = std::thread([this] { serve(); });
    }
    ~Server() {
        stop_ = true;
        if (listen_ != INVALID_SOCKET) { ::shutdown(listen_, SD_BOTH); ::closesocket(listen_); }
        if (thread_.joinable()) thread_.join();
    }
    bool ready() const { return ready_; }
    int port() const { return port_; }
    std::string url(const std::string& path) const {
        return "http://127.0.0.1:" + std::to_string(port_) + path;
    }
    // 两步重定向链：<path> →(302)→ /final（200）或 /hop-to-500（500）
    std::string chain_url(const std::string& path) const { return url(path); }

private:
    void serve() {
        while (!stop_) {
            const auto client = ::accept(listen_, nullptr, nullptr);
            if (client == SOCKET_ERROR) return;
            // 读完整请求头（直到空行）再响应：对称于真实服务器，避免请求体未读完就关闭。
            std::string request_line;
            std::string received_all;
            char buffer[2048];
            while (received_all.find("\r\n\r\n") == std::string::npos) {
                const int received = static_cast<int>(::recv(client, buffer, sizeof(buffer) - 1, 0));
                if (received <= 0) break;
                received_all.append(buffer, static_cast<size_t>(received));
                if (received_all.size() > 65536) break;
            }
            request_line = received_all;
            if (const auto line_end = request_line.find("\r\n"); line_end != std::string::npos) {
                request_line.resize(line_end);
            }
            const bool want_500 = request_line.find(" /hop-to-500") != std::string::npos;
            const bool want_rst = request_line.find(" /hop-to-rst") != std::string::npos;
            // 重定向终点必须是 200：早期版本这里对所有路径都回 302，`/final` 也是 302，
            // 形成"Location 指回自身"的自我跳转，WinHTTP 在 10 跳上限后报 12156。
            // 这不是 Windows 限制，而是夹具缺陷——R29 复核点名的 6b SKIP 就来源于此。
            const bool is_final = request_line.find(" /final") != std::string::npos;
            if (want_rst) {
                // 直接 RST 关闭：制造"中间跳之后的传输层失败"（同一已声明端口，绕开回环策略）。
                linger reset{1, 0};
                ::setsockopt(client, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&reset), sizeof(reset));
                ::closesocket(client);
                continue;
            }
            std::string response;
            if (is_final) {
                // 302 → /final 的终点分支；`/hop-to-rst` 会先被上面的 RST 分支拦下，
                // 这里只用于 6b 的"最终成功"，不参与 6a。
                const char* body = "{\"ok\":true}";
                response = std::string("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") +
                           std::to_string(std::strlen(body)) + "\r\nConnection: close\r\n\r\n" + body;
            } else if (want_500) {
                const char* body = "{\"error\":true}";
                response = std::string("HTTP/1.1 500 Internal Server Error\r\nContent-Type: application/json\r\nContent-Length: ") +
                           std::to_string(std::strlen(body)) + "\r\nConnection: close\r\n\r\n" + body;
            } else if (status_ == 302) {
                std::string target_location = location_;
                if (request_line.find(" /hop-to-500") != std::string::npos) target_location = "/hop-to-500";
                if (request_line.find(" /hop-to-ok") != std::string::npos) target_location = "/final";
                if (request_line.find(" /chain-rst") != std::string::npos) target_location = "/hop-to-rst";
                response = "HTTP/1.1 302 Found\r\nLocation: " + target_location +
                           "\r\nContent-Type: text/plain\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            } else if (status_ == 500) {
                const char* body = "{\"error\":true}";
                response = std::string("HTTP/1.1 500 Internal Server Error\r\nContent-Type: application/json\r\nContent-Length: ") +
                           std::to_string(std::strlen(body)) + "\r\nConnection: close\r\n\r\n" + body;
            } else {
                const char* body = "{\"ok\":true}";
                response = std::string("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") +
                           std::to_string(std::strlen(body)) + "\r\nConnection: close\r\n\r\n" + body;
            }
            (void)::send(client, response.data(), static_cast<int>(response.size()), 0);
            ::closesocket(client);
        }
    }
    SOCKET listen_ = INVALID_SOCKET;
    int port_ = 0;
    int status_ = 200;
    std::string location_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    bool ready_ = false;
};

int closedLoopbackPort() {
    const SOCKET probe = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int port = 0;
    if (::bind(probe, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
        int size = sizeof(address);
        if (::getsockname(probe, reinterpret_cast<sockaddr*>(&address), &size) == 0) {
            port = ntohs(address.sin_port);
        }
    }
    ::closesocket(probe);
    return port;
}

// 在"已声明为本地代理"的端口上发请求；成功/失败都是真实传输结果。
HttpResponse get(const std::string& url, const TransportTraceRef& trace, int timeout_ms = 3000) {
    HttpClient client;
    client.setTimeoutMs(timeout_ms);
    HttpRequest request(url);
    request.setMethod(HttpMethod::GET);
    request.setTransportTrace(trace);
    return client.perform(request);
}

#endif

} // namespace

int main() {
#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 2;

    Server ok(200);
    Server error500(500);
    Server redirect(302, "/final");
    if (!ok.ready() || !error500.ready() || !redirect.ready()) {
        std::fprintf(stderr, "local servers failed to start\n");
        return 2;
    }
    const int dead_port = closedLoopbackPort();

    // ---- 1) 同一逻辑操作失败后真成功 → 撤销 ----
    {
        HttpClient::setLocalProxy("127.0.0.1", ok.port());
        auto trace = std::make_shared<TransportTrace>();
        TransportTrace::Binding binding(trace);
        const auto url = ok.url("/same/op");
        const auto key = HttpClient::operationKeyForDiagnostics(url);
        expect(!key.empty(), "1 operation key established");
        trace->recordFor(key, "请求失败：12029 phase=send");
        expect(trace->hasError(), "1 failure recorded");
        const auto response = get(url, trace);
        expect(!response.hasError(), "1 same-op request succeeds");
        expect(!trace->hasError(), "1 same-op success clears that failure");
    }

    // ---- 2) 无关兄弟请求成功 → 不撤销更早的真实失败 ----
    {
        // 先在已声明端口上制造一次真实失败：用一个"已关闭"端口，并把它声明为本地代理
        HttpClient::setLocalProxy("127.0.0.1", dead_port);
        auto trace = std::make_shared<TransportTrace>();
        TransportTrace::Binding binding(trace);
        const auto failing = "http://127.0.0.1:" + std::to_string(dead_port) + "/real/failure";
        const auto failed = get(failing, trace);
        expect(failed.hasError(), "2 real failing request reports error");
        expect(failed.failure() == HttpResponse::Failure::Timeout || failed.failure() == HttpResponse::Failure::Connect,
               "2 a closed local port reports a typed timeout or connection failure");
        expect(trace->hasError(), "2 failure recorded");

        // 换成成功服务端口，发一个**不同路径**的兄弟请求
        HttpClient::setLocalProxy("127.0.0.1", ok.port());
        const auto sibling = get(ok.url("/unrelated/sibling"), trace);
        expect(!sibling.hasError(), "2 sibling succeeds");
        expect(trace->hasError(), "2 unrelated success must NOT clear the failure");
        const auto snapshot = trace->snapshot();
        expect(snapshot.root_operation_linked, "2 root stays linked");
        expect(contains(snapshot.root, "phase="), "2 root kept intact");
    }

    // ---- 3) 重定向（302→200）路径上的响应不撤销发起请求的失败 ----
    {
        HttpClient::setLocalProxy("127.0.0.1", redirect.port());
        auto trace = std::make_shared<TransportTrace>();
        TransportTrace::Binding binding(trace);
        const auto start = "http://127.0.0.1:" + std::to_string(redirect.port()) + "/upstream/start";
        trace->recordFor(HttpClient::operationKeyForDiagnostics(start), "请求失败：12029 phase=send");
        // 夹具自建 302 服务端在 WinHTTP 下可用（见 R29-REDIRECT-FIXTURE-ROOT-CAUSE.md）；
        // 关键断言是：任何来自其它目标的响应/结果都不会撤销已记录的根因。
        const auto response = get(redirect.url("/hop"), trace);
        expect(trace->hasError(), "3 redirect hop must NOT clear unrelated failure");
    }

    // ---- 4) HTTP 500 也是完整响应，不撤销别的操作 ----
    {
        HttpClient::setLocalProxy("127.0.0.1", error500.port());
        auto trace = std::make_shared<TransportTrace>();
        TransportTrace::Binding binding(trace);
        const auto other = "http://127.0.0.1:" + std::to_string(dead_port) + "/other";
        trace->recordFor(HttpClient::operationKeyForDiagnostics(other), "请求失败：12029 phase=send");
        const auto err = get(error500.url("/boom"), trace);
        expect(err.statusCode() == 500, "4 500 response arrives");
        expect(!err.hasError() && err.failure() == HttpResponse::Failure::Generic,
               "4 an HTTP status is not a transport failure");
        expect(trace->hasError(), "4 HTTP 500 from another op must NOT clear failure");
    }

    // ---- 5) 无关联失败只作上下文，不冒充根因 ----
    {
        HttpClient::setLocalProxy("127.0.0.1", dead_port);
        auto trace = std::make_shared<TransportTrace>();
        TransportTrace::Binding binding(trace);
        get("http://127.0.0.1:" + std::to_string(dead_port) + "/first", trace);
        get("http://127.0.0.1:" + std::to_string(dead_port) + "/second", trace);
        const auto snapshot = trace->snapshot();
        expect(!snapshot.root.empty(), "5 root present");
        expect(snapshot.root_operation_linked, "5 root linked to an operation");
        expect(snapshot.context.size() == 1, "5 unrelated failure kept as context only");
    }

    // ---- 6) 重定向中间跳成功不得被当作"恢复" ----
    //   a) 302 成功 → 目标连接被 RST：整链最终传输失败。
    //      中间跳的 302 是"响应"，但不得被记成恢复；根因必须保留。
    {
        HttpClient::setLocalProxy("127.0.0.1", redirect.port());
        auto trace = std::make_shared<TransportTrace>();
        TransportTrace::Binding binding(trace);
        const auto original = redirect.chain_url("/chain-rst");
        const auto response = get(original, trace);
        const auto snapshot = trace->snapshot();
        expect(response.hasError(), "6a redirect chain finally fails at transport");
        expect(response.statusCode() == 0, "6a transport failure has no HTTP status");
        // 后端无关：必须是真实传输失败，且不能是"夹具被误判成非法响应"（WinHTTP 12156）。
        expect(response.error().find("12156") == std::string::npos,
               "6a failure is a real transport error, not a fixture misjudgement");
        expect(!snapshot.root.empty(), "6a transport failure of the chain is recorded");
        expect(!snapshot.later_success, "6a middle-hop 302 is NOT treated as recovery");
        std::printf("6a: err=%s root_kept=%d later_success=%d\n",
                    response.error().c_str(), !snapshot.root.empty(), snapshot.later_success);
    }

    //   b) 302 → 目标 200：整链最终成功，同一 operation_key 恢复，应撤销先前错误。
    //      无条件断言：不再有 SKIP 分支（R29 复核缺口）。
    {
        HttpClient::setLocalProxy("127.0.0.1", redirect.port());
        auto trace = std::make_shared<TransportTrace>();
        TransportTrace::Binding binding(trace);
        const auto original = redirect.chain_url("/hop-to-ok");
        const auto operation = HttpClient::operationKeyForDiagnostics(original);
        trace->recordFor(operation, "请求失败：12029 phase=send");
        expect(trace->hasError(), "6b earlier failure recorded");
        const auto response = get(original, trace);
        expect(!response.hasError(), "6b redirect chain finally gets 200");
        expect(response.statusCode() == 200, "6b final status is 200");
        expect(response.effectiveUrl().find("/final") != std::string::npos,
               "6b redirect actually followed to /final");
        expect(!trace->hasError(), "6b same-op final success clears the earlier failure");
        std::printf("6b: status=%ld effective=%s cleared=%d\n", response.statusCode(),
                    response.effectiveUrl().c_str(), !trace->hasError());
    }
    // ---- 7) 空绑定嵌套不影响外层（R27 回归） ----
    {
        HttpClient::setLocalProxy("127.0.0.1", dead_port);
        auto trace = std::make_shared<TransportTrace>();
        TransportTrace::Binding outer(trace);
        {
            TransportTrace::Binding empty(nullptr);
        }
        const auto response = get("http://127.0.0.1:" + std::to_string(dead_port) + "/after-empty", trace);
        expect(response.hasError(), "6 failure reported");
        expect(trace->hasError(), "6 outer binding still records");
    }

    WSACleanup();
#else
    std::printf("windows-only probe\n");
    return 77;
#endif

    if (failures == 0) {
        std::printf("attribution: same-op recovery ok, unrelated success preserved, "
                    "redirect/500 isolated, context-only failures, nested empty binding ok\n");
        return 0;
    }
    std::fprintf(stderr, "failures=%d\n", failures);
    return 1;
}
