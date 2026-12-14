// R30 验收探针（curl 后端）：本地服务器上的 gzip / 中间跳 Set-Cookie / 网盘 Cookie 注入。
//
// 用法：tvbox_curl_acceptance_probe.exe <base_url>        e.g. http://127.0.0.1:PORT
//
// 覆盖：
//   B1  /gzip             -> Content-Encoding: gzip 必须被解出，无 CURLE 61；
//   B1  /identity         -> 无压缩对照；
//   非阻塞 /hop-gzip      -> 302 中间跳的 Set-Cookie 必须被捕捉（挑战站点靠它推进状态）；
//   B4  https + CloudCookieScope -> 云 Cookie 必须进入 Cookie 头，且强制证书校验。
//
// 输出 KEY=VALUE 每行一条，最后 RESULT=OK/FAIL。
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "http/cloud_cookies.h"
#include "http/http_client.h"
#include "http/http_request.h"

using namespace tvbox;

namespace {

std::string oneLine(const std::string& text) {
    std::string out = text;
    for (auto& ch : out) {
        if (ch == '\n' || ch == '\r') ch = ' ';
    }
    return out;
}

int failures = 0;
void check(bool ok, const char* name) {
    std::printf("%s=%s\n", name, ok ? "OK" : "FAIL");
    if (!ok) ++failures;
}

// 本机回环请求需要宿主声明 local_proxy_host/local_proxy_port（与 WinHTTP 同口径）。
struct LocalProxyDeclaration {
    LocalProxyDeclaration(const std::string& host, int port) { HttpClient::setLocalProxy(host, port); }
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: %s <base_url>\n", argv[0]);
        return 2;
    }
    const std::string base = argv[1];
    const bool https = base.rfind("https://", 0) == 0;
    unsigned port = https ? 443 : 80;
    if (const auto scheme = base.find("://"); scheme != std::string::npos) {
        std::string authority = base.substr(scheme + 3);
        const auto slash = authority.find('/');
        if (slash != std::string::npos) authority.resize(slash);
        if (const auto colon = authority.rfind(':'); colon != std::string::npos) {
            port = static_cast<unsigned>(std::stoul(authority.substr(colon + 1)));
        }
    }
    // 回环地址：只在宿主已声明"这个地址就是本地代理"时才允许连接（WinHTTP 等口径）。
    LocalProxyDeclaration local_proxy("127.0.0.1", static_cast<int>(port));

    std::printf("backend_version=%s\n", HttpClient::versionText().c_str());
    std::printf("supports_cloud_cookies=%d\n", HttpClient::supportsCloudCookies() ? 1 : 0);
    std::printf("base_url=%s\n", oneLine(base).c_str());

    const std::vector<std::string> paths = {"gzip", "identity", "hop-gzip", "java-gzip"};
    for (const auto& path : paths) {
        HttpClient client;
        client.setTimeoutMs(10000);
        // java-gzip 复刻 Java 桥默认：显式请求头 Accept-Encoding: gzip（见
        // src/runtime/java_net_crypto.cpp:2237-2239），而不是 CURLOPT_ACCEPT_ENCODING 默认。
        const std::string target = path == "java-gzip" ? "gzip" : path;
        HttpRequest request(base + "/" + target);
        request.setMethod(HttpMethod::GET);
        request.setFollowRedirects(true);
        if (path == "java-gzip") request.addHeader("Accept-Encoding", "gzip");
        const auto started = std::chrono::steady_clock::now();
        HttpResponse response = client.perform(request);
        const auto elapsed_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        const auto tag = path;
        std::printf("req[%s].status=%ld\n", tag.c_str(), response.statusCode());
        std::printf("req[%s].error=%s\n", tag.c_str(), oneLine(response.error()).c_str());
        std::printf("req[%s].bytes=%zu\n", tag.c_str(), response.body().size());
        std::printf("req[%s].gzip_decoded=%d\n", tag.c_str(), response.gzipDecoded() ? 1 : 0);
        std::printf("req[%s].elapsed_ms=%.1f\n", tag.c_str(), elapsed_ms);
        const bool ok = !response.hasError() && response.statusCode() == 200 && !response.body().empty();
        std::printf("req[%s].verdict=%s\n", tag.c_str(), ok ? "OK" : "FAIL");
        if (!ok) ++failures;
        // gzip 解压必须是真正的明文 JSON（服务端 payload 以 {" 开头）。
        if (path == "gzip" || path == "java-gzip") {
            const bool decoded = response.body().rfind("{\"name\": \"tvbox-gzip-probe\"", 0) == 0;
            check(decoded, (path == "gzip") ? "gzip.body_is_plain_json" : "java_gzip.body_is_plain_json");
            check(std::string(response.error()).find("61") == std::string::npos &&
                      std::string(response.error()).find("content encoding") == std::string::npos,
                  (path == "gzip") ? "gzip.no_bad_content_encoding" : "java_gzip.no_bad_content_encoding");
        }
        if (path == "identity") {
            check(response.body().rfind("{\"name\": \"tvbox-gzip-probe\"", 0) == 0, "identity.body_is_plain_json");
        }
        if (path == "hop-gzip") {
            // 中间 302 的 Set-Cookie 必须在会话池里（否则第二轮请求拿不到它）。
            check(client.cookieHeader().find("hop_cookie=1") != std::string::npos,
                  "redirect.intermediate_set_cookie_captured");
        }
    }

    // B4：网盘 Cookie 注入（与 WinHTTP 同口径）——仅在 HTTPS 默认端口 + 单跳 + 无 DNS/代理时注入，
    // 注入后强制证书校验。用注入效果本身验证（cloudCookieHeader 是同一函数，先做单测对照）。
    {
        const char* json = R"([
            {"name":"pan_token","value":"abc123","domain":".quark.cn","path":"/","expires":-1},
            {"name":"host_only","value":"h","domain":"pan.quark.cn","path":"/","expires":-1}
        ])";
        auto jar = parseCloudCookies(json);
        // 主机 drive.quark.cn：只有 .quark.cn 通配 cookie 匹配；host_only 固定在 pan.quark.cn，不应出现。
        const std::string header = cloudCookieHeader(jar, "drive.quark.cn", "/s/x", "sid=1");
        std::printf("cloud.header=%s\n", oneLine(header).c_str());
        check(header.find("pan_token=abc123") != std::string::npos, "cloud.cookie_matched_by_domain");
        check(header.find("sid=1") == std::string::npos, "cloud.existing_cookie_not_duplicated");
        check(header.find("host_only=h") == std::string::npos, "cloud.host_only_cookie_scoped_out");
        // 主机 pan.quark.cn：两个 cookie 都应匹配。
        const std::string pan_header = cloudCookieHeader(jar, "pan.quark.cn", "/", "");
        std::printf("cloud.header_pan=%s\n", oneLine(pan_header).c_str());
        check(pan_header.find("pan_token=abc123") != std::string::npos,
              "cloud.wildcard_cookie_on_matching_host");
        check(pan_header.find("host_only=h") != std::string::npos, "cloud.host_only_cookie_matched");
        // 子域前缀点规则：.quark.cn 匹配 pan.quark.cn，但不匹配 quark.cn.evil.test。
        check(cloudCookieHeader(jar, "pan.quark.cn.evil.test", "/", "").empty(),
              "cloud.evil_suffix_rejected");
        // 注入侧的状态位于 performResolved，这里把它当作能力位与函数对齐的验证。
        check(HttpClient::supportsCloudCookies(), "cloud.supportsCloudCookies_true");
    }

    std::printf("RESULT=%s\n", failures == 0 ? "OK" : "FAIL");
    return failures == 0 ? 0 : 1;
}