#include "jsapi/spider_api.h"
#include "jsapi/html_parser.h"
#include "http/http_client.h"
#include "http/http_request.h"
#include "http/http_response.h"
#include "json/json_parser.h"
#include "json/json_builder.h"
#include "utils/crypto_utils.h"
#include "utils/string_utils.h"


#include <cstring>
#include <cstdio>
#include <string>
#include <vector>

namespace tvbox {

// ================================================================
// MD5 —— 使用项目自带的 crypto_utils（无第三方依赖）
// ================================================================
static std::string computeMd5(const std::string& input) {
    return crypto::md5Hex(input);
}

// ================================================================
// SpiderApi
// ================================================================

SpiderApi::SpiderApi() : http_(std::make_unique<HttpClient>()) {
    HttpClient::globalInit();
}
SpiderApi::~SpiderApi() = default;

void SpiderApi::globalInit()    { HttpClient::globalInit(); }
void SpiderApi::globalCleanup() { HttpClient::globalCleanup(); }

// 将 SpiderFetchOptions 的 headers 应用到请求
static void applyOptions(HttpRequest& req, const SpiderFetchOptions& opts) {
    for (auto& [k, v] : opts.headers) req.addHeader(k, v);
    req.setTimeoutMs(opts.timeout_ms);
    req.setVerifySsl(opts.verify_ssl);
    if (!opts.proxy.empty())  req.setProxy(opts.proxy);
    if (!opts.cookie.empty()) req.setCookie(opts.cookie);
}

std::string SpiderApi::fetch(const std::string& url,
                              const SpiderFetchOptions& opts,
                              std::string* error) {
    HttpRequest req(url);
    req.setMethod(HttpMethod::GET);
    applyOptions(req, opts);
    auto resp = http_->perform(req);
    last_status_ = (int)resp.statusCode();
    if (!resp.ok()) {
        if (error) *error = resp.error();
        return {};
    }
    return resp.body();
}

std::string SpiderApi::post(const std::string& url,
                             const std::string& body,
                             const SpiderFetchOptions& opts,
                             std::string* error) {
    HttpRequest req(url);
    req.setMethod(HttpMethod::POST);
    req.setBody(body, "application/x-www-form-urlencoded");
    applyOptions(req, opts);
    auto resp = http_->perform(req);
    last_status_ = (int)resp.statusCode();
    if (!resp.ok()) {
        if (error) *error = resp.error();
        return {};
    }
    return resp.body();
}

// ---- HTML 提取 （转发 SpiderRule） ----

std::string SpiderApi::pdfh(const std::string& html, const std::string& rule) {
    return SpiderRule::pdfh(html, rule);
}
std::vector<std::string> SpiderApi::pdfa(const std::string& html, const std::string& rule) {
    return SpiderRule::pdfa(html, rule);
}
std::string SpiderApi::pdfi(const std::string& html, const std::string& rule) {
    return SpiderRule::pdfi(html, rule);
}
std::string SpiderApi::pdfj(const std::string& html, const std::string& rule) {
    return SpiderRule::pdfj(html, rule);
}

// ---- 编解码（转发 str:: / 内置 MD5）----

std::string SpiderApi::base64Encode(const std::string& data) {
    return str::base64Encode(data);
}
bool SpiderApi::base64Decode(const std::string& data, std::string& out) {
    return str::base64Decode(data, out);
}
std::string SpiderApi::md5(const std::string& data) {
    return computeMd5(data);
}
std::string SpiderApi::urlEncode(const std::string& s) {
    return str::urlEncode(s);
}
std::string SpiderApi::urlDecode(const std::string& s) {
    return str::urlDecode(s);
}

std::string SpiderApi::jsonStringify(const std::string& json_text, bool pretty) {
    auto val = JsonParser::parse(json_text);
    return toJson(val, pretty);
}

} // namespace tvbox

// ================================================================
// C API 实现
// ================================================================

// 线程局部缓冲区，避免 caller 管理内存
static thread_local std::string tl_result;

static const char* tl_cstr(const std::string& s) {
    tl_result = s;
    return tl_result.c_str();
}

// 解析简单 JSON 对象 {"k":"v",...} 为 headers map
static tvbox::SpiderFetchOptions parseOpts(const char* headers_json, int timeout_ms) {
    tvbox::SpiderFetchOptions opts;
    opts.timeout_ms = timeout_ms > 0 ? timeout_ms : 15000;
    if (!headers_json || headers_json[0] == '\0') return opts;
    auto val = tvbox::JsonParser::parse(headers_json);
    if (val.isObject()) {
        for (auto& k : val.keys())
            opts.headers[k] = val.get(k).asString();
    }
    return opts;
}

void* spider_api_create() {
    return new tvbox::SpiderApi();
}
void spider_api_destroy(void* handle) {
    delete static_cast<tvbox::SpiderApi*>(handle);
}

const char* spider_api_fetch(void* handle, const char* url,
                              const char* headers_json, int timeout_ms) {
    auto* api = static_cast<tvbox::SpiderApi*>(handle);
    std::string err;
    auto result = api->fetch(url ? url : "", parseOpts(headers_json, timeout_ms), &err);
    return tl_cstr(result.empty() ? err : result);
}

const char* spider_api_post(void* handle, const char* url, const char* body,
                             const char* headers_json, int timeout_ms) {
    auto* api = static_cast<tvbox::SpiderApi*>(handle);
    std::string err;
    auto result = api->post(url ? url : "", body ? body : "",
                            parseOpts(headers_json, timeout_ms), &err);
    return tl_cstr(result.empty() ? err : result);
}

int spider_api_last_status(void* handle) {
    return static_cast<tvbox::SpiderApi*>(handle)->lastStatusCode();
}

const char* spider_api_pdfh(const char* html, const char* rule) {
    return tl_cstr(tvbox::SpiderRule::pdfh(html ? html : "", rule ? rule : ""));
}
const char* spider_api_pdfi(const char* html, const char* rule) {
    return tl_cstr(tvbox::SpiderRule::pdfi(html ? html : "", rule ? rule : ""));
}
const char* spider_api_pdfj(const char* html, const char* rule) {
    return tl_cstr(tvbox::SpiderRule::pdfj(html ? html : "", rule ? rule : ""));
}
const char* spider_api_pdfa(const char* html, const char* rule) {
    auto items = tvbox::SpiderRule::pdfa(html ? html : "", rule ? rule : "");
    // 序列化为 JSON 数组
    tvbox::JsonValue arr = tvbox::JsonValue::makeArray();
    for (auto& s : items) arr.push(tvbox::JsonValue::makeString(s));
    return tl_cstr(tvbox::toJson(arr));
}

const char* spider_api_base64_encode(const char* data, int len) {
    std::string s(data, len > 0 ? (size_t)len : (data ? strlen(data) : 0));
    return tl_cstr(tvbox::SpiderApi::base64Encode(s));
}
const char* spider_api_base64_decode(const char* data) {
    std::string out;
    tvbox::SpiderApi::base64Decode(data ? data : "", out);
    return tl_cstr(out);
}
const char* spider_api_md5(const char* data, int len) {
    std::string s(data, len > 0 ? (size_t)len : (data ? strlen(data) : 0));
    return tl_cstr(tvbox::SpiderApi::md5(s));
}
const char* spider_api_url_encode(const char* s) {
    return tl_cstr(tvbox::SpiderApi::urlEncode(s ? s : ""));
}
const char* spider_api_url_decode(const char* s) {
    return tl_cstr(tvbox::SpiderApi::urlDecode(s ? s : ""));
}
