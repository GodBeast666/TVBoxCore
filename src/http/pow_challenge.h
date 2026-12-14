#pragma once

#include <cstdint>
#include <mutex>
#include <string>

#include "http/http_response.h"

namespace tvbox {
namespace http {

// CDN 边缘节点的「工作量证明」挑战。
//
// 命中防护时源站返回 403 与一个自解挑战页（带 x-cdn-challenge: required），
// 页面内联一段 JS：nonce 取最小的 i 使 SHA-256(SIG + i) 的十六进制串以 DIFF 开头，
// 通过后把 TS_MODE_nonce_SIG 写进名为 POW 的 cookie，浏览器带该 cookie 重放原请求。
// 这里把同一算法放到原生侧，用多线程一次算完，避免解释器逐条执行 JS/Java 求解。
struct PowChallenge {
    std::string ts;
    std::string sig;
    std::string diff;
    std::string mode = "auto";
    std::string cookie_name = "__cdn_pow";
    unsigned long long expect = 0;      // 0 = 页面未声明
    unsigned long long max_iter = 0;    // 0 = 页面未声明，按 expect * 32 推导
};

// 响应是否像 PoW 挑战：状态码 403，且正文带挑战变量或响应头声明 x-cdn-challenge。
bool looksLikePowChallenge(const HttpResponse& response);

// 从挑战页正文解析参数；缺少 SIG/DIFF 时返回 false。
bool parsePowChallenge(const std::string& body, PowChallenge& out);

// 求解 nonce。workers <= 0 时按硬件线程数。解不出返回 false。
bool solvePowChallenge(const PowChallenge& challenge, int workers, unsigned long long& nonce_out);

// 通过验证后应写回的 cookie 值：TS_MODE_nonce_SIG。
std::string buildPowCookieValue(const PowChallenge& challenge, unsigned long long nonce);

// 解出的 cookie 只活在当次 HttpClient 会话里，而 Java 侧每个请求都会新建客户端，
// 于是下一个请求（比如搜索）又会被 CDN 拦成 403。这里按 host 记住一份给后续请求复用。
std::string powCookieHost(const std::string& url);
std::string loadCachedPowCookie(const std::string& host);
void storeCachedPowCookie(const std::string& host, const std::string& cookie);

// 按 cookie 名合并两组 "a=b; c=d"，同名以 extra 为准，其余保留顺序。
// CDN 放行后还会下发会话 cookie（例如 __cdn_verified），必须与解出的挑战 cookie 并存。
std::string mergeCookieHeader(const std::string& base, const std::string& extra);

// 提取响应里全部 Set-Cookie 的 name=value（去属性、去重、按名覆盖）。
std::string responseCookies(const HttpResponse& response);

// 同一 host 的并发请求会同时撞上同一个挑战；用它保证一个 host 只解一次，
// 后到的线程拿已解出的 cookie 直接重放。锁按 host 常驻，容量有界。
std::mutex& powSolveMutex(const std::string& host);

}  // namespace http
}  // namespace tvbox
