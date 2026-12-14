#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "http/http_response.h"
#include "http/pow_challenge.h"
#include "utils/crypto_utils.h"

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) {
        ++g_failures;
    }
}

std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::string();
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

void checkPage(const std::string& path, const std::string& label, unsigned long long expected_nonce,
               const std::string& expected_sig, const std::string& expected_ts) {
    const std::string body = readFile(path);
    check(!body.empty(), label + ": fixture readable");
    if (body.empty()) {
        return;
    }

    tvbox::HttpResponse response;
    response.setStatusCode(403);
    response.addHeader("x-cdn-challenge", "js-pow");
    response.setBody(body);
    check(tvbox::http::looksLikePowChallenge(response), label + ": detected as PoW challenge");

    tvbox::http::PowChallenge challenge;
    const bool parsed = tvbox::http::parsePowChallenge(body, challenge);
    check(parsed, label + ": challenge parsed");
    if (!parsed) {
        return;
    }
    check(challenge.ts == expected_ts, label + ": ts=" + challenge.ts + " expected " + expected_ts);
    check(challenge.sig.size() >= expected_sig.size() &&
              challenge.sig.compare(0, expected_sig.size(), expected_sig) == 0,
          label + ": sig=" + challenge.sig.substr(0, 8) + " expected " + expected_sig.substr(0, 8));
    check(challenge.diff == "0000", label + ": diff=" + challenge.diff);
    check(challenge.cookie_name == "__cdn_pow", label + ": cookie_name=" + challenge.cookie_name);

    unsigned long long nonce = 0;
    const bool solved = tvbox::http::solvePowChallenge(challenge, 0, nonce);
    check(solved, label + ": solved");
    if (!solved) {
        return;
    }
    check(nonce == expected_nonce,
          label + ": nonce=" + std::to_string(nonce) + " expected " + std::to_string(expected_nonce));

    const std::string digest = tvbox::crypto::sha256Hex(challenge.sig + std::to_string(nonce));
    check(digest.compare(0, challenge.diff.size(), challenge.diff) == 0,
          label + ": sha256(sig+nonce) starts with diff -> " + digest.substr(0, 8));

    const std::string cookie = tvbox::http::buildPowCookieValue(challenge, nonce);
    const std::string expected_cookie =
        challenge.ts + "_" + challenge.mode + "_" + std::to_string(nonce) + "_" + challenge.sig;
    check(cookie == expected_cookie, label + ": cookie value shape");
}

void checkEdgeCases(const std::string& challenge_page) {
    // 站点对不像浏览器的请求只回 44 字节提示，正文没有求解参数。
    tvbox::HttpResponse short_forbidden;
    short_forbidden.setStatusCode(403);
    short_forbidden.addHeader("x-cdn-challenge", "required");
    short_forbidden.setBody("403 Forbidden: browser verification required");
    tvbox::http::PowChallenge unused;
    check(!tvbox::http::parsePowChallenge(short_forbidden.body(), unused),
          "short 403 body: not parsed as challenge");
    check(tvbox::http::looksLikePowChallenge(short_forbidden),
          "short 403 body: still flagged by header");

    tvbox::HttpResponse ok_response;
    ok_response.setStatusCode(200);
    ok_response.setBody(challenge_page);
    check(!tvbox::http::looksLikePowChallenge(ok_response), "200 response: not a challenge");

    tvbox::http::PowChallenge bad_diff;
    bad_diff.sig = "sig";
    bad_diff.diff = "zz";
    unsigned long long ignored = 0;
    check(!tvbox::http::solvePowChallenge(bad_diff, 1, ignored), "non-hex diff rejected");

    check(tvbox::http::powCookieHost("https://www.libvio.pw/vodshow/1--------1---.html") == "www.libvio.pw",
          "powCookieHost strips path");
    check(tvbox::http::powCookieHost("http://127.0.0.1:9978/proxy?do=ck") == "127.0.0.1:9978",
          "powCookieHost keeps port");
    check(tvbox::http::powCookieHost("not a url").empty(), "powCookieHost rejects relative");

    check(tvbox::http::loadCachedPowCookie("pow-probe-host").empty(), "cookie cache starts empty");
    tvbox::http::storeCachedPowCookie("pow-probe-host", "__cdn_pow=probe");
    check(tvbox::http::loadCachedPowCookie("pow-probe-host") == "__cdn_pow=probe", "cookie cache round trip");

    // 通过挑战后 CDN 还会下发会话 cookie：只留挑战 cookie 时后续请求仍算未验证。
    tvbox::http::storeCachedPowCookie("pow-probe-host", "__cdn_verified=probe2");
    check(tvbox::http::loadCachedPowCookie("pow-probe-host") == "__cdn_pow=probe; __cdn_verified=probe2",
          "cookie cache merges session cookie");

    check(tvbox::http::mergeCookieHeader("a=1; b=2", "b=3") == "a=1; b=3", "merge overrides same name");
    check(tvbox::http::mergeCookieHeader("", "a=1") == "a=1", "merge with empty base");

    tvbox::HttpResponse with_cookies;
    with_cookies.addHeader("Set-Cookie", "__cdn_verified=abc; path=/; samesite=lax");
    with_cookies.addHeader("set-cookie", "__cdn_pow=def; path=/; secure");
    with_cookies.addHeader("Content-Type", "text/html");
    check(tvbox::http::responseCookies(with_cookies) == "__cdn_verified=abc; __cdn_pow=def",
          "responseCookies keeps pairs and drops attributes");

    check(&tvbox::http::powSolveMutex("a.example") == &tvbox::http::powSolveMutex("a.example"),
          "powSolveMutex is stable per host");
    check(&tvbox::http::powSolveMutex("a.example") != &tvbox::http::powSolveMutex("b.example"),
          "powSolveMutex differs per host");
}

}  // namespace

int main() {
    checkPage("tests/fixtures/pow_challenge_page.html", "captured 2026-12-02 page", 12703ULL,
              "f30d9eb7fbee54ee7a7a74b3d215417b192b589e8e5fc4468c6f21030006e10a", "1796027600");
    checkPage("tests/fixtures/pow_challenge_live.html", "live capture", 40774ULL,
              "f67f7653", "1796192102");
    checkEdgeCases(readFile("tests/fixtures/pow_challenge_page.html"));

    if (g_failures != 0) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
