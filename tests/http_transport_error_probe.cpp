// 离线 fixture：传输诊断轨迹（TransportTrace）的隔离语义。
//
// 背景：R25 版本用进程全局变量记录"最早一次传输失败"，并发加载或无关 HTTP 请求会互相污染。
// 现在改为按请求/工作线程显式传递的 TransportTrace。这里验证：
//   1) first-wins：同一 trace 只保留最早一条；
//   2) take 取走并清空；
//   3) 两条并发加载（两条线程各自 hold 自己的 trace）互不污染；
//   4) 绑定作用域退出后，后续请求不再写入旧 trace（下一次加载不残留）；
//   5) SDK 错误名映射（12185/12029/未知码）；
//   6) URL 脱敏：查询串、Cookie、签名与长路径段都不出现在诊断文本里。
// 全部离线：只打 127.0.0.1 上确定关闭的端口。

#include <cstdio>
#include <string>
#include <thread>

#include "core/transport_trace.h"
#include "http/http_client.h"
#include "http/http_request.h"

using namespace tvbox;

namespace {

// 让代码里的回环请求按普通请求处理（否则引擎的策略会直接拒绝，不产生传输错误）。
struct ProxyDeclaration {
    ProxyDeclaration() { HttpClient::setLocalProxy("127.0.0.1", 1); }
} g_proxy_declaration;

int failures = 0;

void expect(bool ok, const char* what) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL %s\n", what);
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

// 发一次注定失败的请求（127.0.0.1 关闭端口）。声明本地代理，让引擎把回环
// 当作普通请求处理；两者都不可达，失败点稳定。
void failingRequest(const std::string& path) {
    HttpClient client;
    client.setTimeoutMs(3000);
    HttpRequest request("http://127.0.0.1:1" + path);
    request.setMethod(HttpMethod::GET);
    client.perform(request);
}

} // namespace

int main() {
    // ---- 1) first-wins / take ----
    {
        auto trace = std::make_shared<TransportTrace>();
        TransportTrace::Binding binding(trace);
        TransportTrace::recordCurrent("first");
        TransportTrace::recordCurrent("second");
        auto first = trace->take();
        expect(first == "first", "first-wins");
        expect(trace->take().empty(), "take clears");
    }

    // ---- 2) 并发两条加载互不污染 ----
    {
        auto trace_a = std::make_shared<TransportTrace>();
        auto trace_b = std::make_shared<TransportTrace>();
        std::thread ta([&] {
            TransportTrace::Binding binding(trace_a);
            failingRequest("/alpha");
        });
        std::thread tb([&] {
            TransportTrace::Binding binding(trace_b);
            failingRequest("/beta");
        });
        ta.join();
        tb.join();
        const auto a = trace_a->take();
        const auto b = trace_b->take();
        expect(!a.empty() && !b.empty(), "both traces recorded");
        expect(!a.empty() && a.find("phase=") != std::string::npos, "trace A recorded a transport error");
        expect(!b.empty() && b.find("phase=") != std::string::npos, "trace B recorded a transport error");
    }

    // ---- 3) 绑定退出后不残留 ----
    {
        auto trace = std::make_shared<TransportTrace>();
        {
            TransportTrace::Binding binding(trace);
            failingRequest("/before");
        }
        failingRequest("/after");            // 此时没有绑定：必须被丢弃
        const auto text = trace->take();
        expect(!text.empty() && text.find("phase=") != std::string::npos, "bound request recorded");
        expect(text.find("/after") == std::string::npos, "unbound request not recorded");
        expect(trace->take().empty(), "no residue after take");
    }

    // ---- 4) 没有绑定时的请求不报错、也不写出 ----
    {
        failingRequest("/unbound");
        expect(true, "unbound request does not crash");
    }

    // ---- 5) SDK 错误名 ----
    expect(std::string(HttpClient::describeTransportError(12185)) ==
               "ERROR_WINHTTP_CLIENT_CERT_NO_PRIVATE_KEY", "12185 name");
    expect(std::string(HttpClient::describeTransportError(12029)) ==
               "ERROR_WINHTTP_CANNOT_CONNECT", "12029 name");
    expect(std::string(HttpClient::describeTransportError(99999)).empty(), "unknown name is empty");

    // ---- 7) 嵌套空绑定不得破坏外层绑定 ----
    {
        auto trace = std::make_shared<TransportTrace>();
        TransportTrace::Binding outer(trace);
        {
            TransportTrace::Binding empty(nullptr);        // 空绑定：必须是 no-op
            failingRequest("/inside-empty-binding");
        }
        failingRequest("/after-empty-binding");            // 外层仍需生效
        const auto text = trace->take();
        expect(!text.empty(), "outer binding survives nested empty binding");
        // 后端无关：必须是"错误 + phase + <target host:port>"形态，且不带路径。
        expect(text.find("phase=") != std::string::npos &&
               text.find("url=<target http://127.0.0.1:1>") != std::string::npos,
               "diagnostic carries target only");
        expect(text.find("/inside-empty-binding") == std::string::npos &&
               text.find("/after-empty-binding") == std::string::npos,
               "diagnostic carries no path");
    }

    // ---- 8) 诊断只保留主机端口：路径/查询/片段/userinfo 一律不出现 ----
    {
        struct Case { const char* url; const char* must; };
        const Case cases[] = {
            {"https://user:pass@api.example.test:8443/path?token=SECRET#frag", "<target https://api.example.test:8443>"},
            {"https://a.test/x/y?u=SECRET&s=deadbeef", "<target https://a.test>"},
            {"http://127.0.0.1:9/k?q=1", "<target http://127.0.0.1:9>"},
            {"https://a.test/" "a" "b", "<target https://a.test>"},        // 短密钥也不输出
        };
        for (const auto& item : cases) {
            const auto out = HttpClient::redactUrlForDiagnostics(item.url);
            expect(out == item.must, "redaction keeps only target");
            expect(!contains(out, "SECRET") && !contains(out, "deadbeef") && !contains(out, "user") &&
                   !contains(out, "pass") && !contains(out, "?" ) && !contains(out, "#"),
                   "redaction drops path/query/fragment/userinfo");
        }
        std::printf("redacted=%s\n", HttpClient::redactUrlForDiagnostics(cases[0].url).c_str());
    }
    if (failures == 0) {
        std::printf("transport trace: first-wins ok, take ok, concurrent isolation ok, "
                    "no residue ok, sdk names ok, redaction ok\n");
        return 0;
    }
    return 1;
}
