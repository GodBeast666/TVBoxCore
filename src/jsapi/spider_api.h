#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include <memory>

// 前向声明，避免头文件依赖链
namespace tvbox { class HttpClient; }

namespace tvbox {

// ----------------------------------------------------------------
// SpiderFetchOptions — 单次请求选项（对应 JS spider 的 header/timeout 参数）
// ----------------------------------------------------------------
struct SpiderFetchOptions {
    std::unordered_map<std::string, std::string> headers;
    int     timeout_ms  = 15000;
    bool    verify_ssl  = true;
    std::string proxy;          // 可选，格式 "http://host:port"
    std::string cookie;
};

// ----------------------------------------------------------------
// SpiderApi — 聚合 HTTP + HTML + JSON + 编解码 的高层接口
//
// 对应 TVBox JS spider 中 Spider 基类暴露给子类的工具方法集合：
//   fetch / post / pdfa / pdfh / pdfi / pdfj / base64 / md5 / urlEncode
//
// 一个实例持有一个 HttpClient，可在多次调用间复用 Cookie。
// 线程模型：单线程使用，多线程请各自构造实例。
// ----------------------------------------------------------------
class SpiderApi {
public:
    SpiderApi();
    ~SpiderApi();

    SpiderApi(const SpiderApi&) = delete;
    SpiderApi& operator=(const SpiderApi&) = delete;

    // ---- HTTP ----

    // GET 请求，返回响应体文本；失败返回空串（错误写入 error，若不为 nullptr）
    std::string fetch(const std::string& url,
                      const SpiderFetchOptions& opts = {},
                      std::string* error = nullptr);

    // POST 请求，body 为原始字符串
    std::string post(const std::string& url,
                     const std::string& body,
                     const SpiderFetchOptions& opts = {},
                     std::string* error = nullptr);

    // 最近一次响应的 HTTP 状态码（0 表示网络错误）
    int lastStatusCode() const { return last_status_; }

    // ---- HTML 提取（与 JS 端签名相同）----

    // 返回第一个匹配节点按规则提取的字符串
    // rule 格式: "css选择器" 或 "css选择器&&属性/Text/Html"
    static std::string pdfh(const std::string& html, const std::string& rule);

    // 返回所有匹配节点提取结果数组
    static std::vector<std::string> pdfa(const std::string& html, const std::string& rule);

    // 强制返回 innerHTML（忽略 && 后的属性段）
    static std::string pdfi(const std::string& html, const std::string& rule);

    // 从 HTML 中提取内嵌 JS 变量 JSON 片段
    // rule 示例: "var searchResult" / "const list" / 正则字符串
    static std::string pdfj(const std::string& html, const std::string& rule);

    // ---- 编解码 ----

    static std::string base64Encode(const std::string& data);
    static bool        base64Decode(const std::string& data, std::string& out);

    // MD5，返回 32 位小写十六进制
    static std::string md5(const std::string& data);

    static std::string urlEncode(const std::string& s);
    static std::string urlDecode(const std::string& s);

    // ---- JSON 便捷 ----
    // 解析 JSON 字符串，失败返回空对象；序列化 JsonValue 为字符串
    // （直接转发 JsonParser / JsonBuilder，避免调用方再 include json 头）
    static std::string jsonStringify(const std::string& json_text,
                                     bool pretty = false);

    // ---- 全局初始化（进程内一次，DLL 加载时已自动调用）----
    static void globalInit();
    static void globalCleanup();

private:
    std::unique_ptr<HttpClient> http_;
    int last_status_ = 0;
};

} // namespace tvbox


// ----------------------------------------------------------------
// C API — 供无法直接使用 C++ 的壳软件（Lua、Python、C#/P-Invoke）调用
// 所有字符串均为 UTF-8，调用方无需管理内存（返回值在下次同类调用前有效）
// ----------------------------------------------------------------
#ifdef __cplusplus
extern "C" {
#endif

// 创建 / 销毁 SpiderApi 实例
void* spider_api_create();
void  spider_api_destroy(void* handle);

// HTTP
// headers_json: JSON 对象字符串，如 {"Referer":"http://..."} 或 null/空
const char* spider_api_fetch(void* handle, const char* url,
                              const char* headers_json, int timeout_ms);
const char* spider_api_post(void* handle, const char* url, const char* body,
                             const char* headers_json, int timeout_ms);
int         spider_api_last_status(void* handle);

// HTML 提取
const char* spider_api_pdfh(const char* html, const char* rule);
const char* spider_api_pdfi(const char* html, const char* rule);
const char* spider_api_pdfj(const char* html, const char* rule);
// pdfa 返回 JSON 数组字符串 ["item1","item2",...]
const char* spider_api_pdfa(const char* html, const char* rule);

// 编解码
const char* spider_api_base64_encode(const char* data, int len);
const char* spider_api_base64_decode(const char* data);  // 返回原始字节的 base64 或空
const char* spider_api_md5(const char* data, int len);
const char* spider_api_url_encode(const char* s);
const char* spider_api_url_decode(const char* s);

#ifdef __cplusplus
}
#endif
