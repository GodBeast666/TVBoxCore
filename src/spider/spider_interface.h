#pragma once

#include <chrono>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "interpreter/bytecode_interpreter.h"
#include "interpreter/object_heap.h"
#include "interpreter/value.h"
#include "json/json_parser.h"
#include "spider/spider_context.h"
#include "spider/public_playback.h"
#include "spider/playback_route.h"
#include "spider/same_file_preview.h"

namespace tvbox {

struct JarHostState;
std::string normalizeCatalogJson(std::string text);

struct ProxyResponse {
    int status_code = 0;
    std::string content_type;
    JsonValue headers = JsonValue::makeObject();
    std::string body;
};

// TVBox Spider 契约的方法名（与 Java 侧保持一致）
struct SpiderMethods {
    static constexpr const char* kInit = "init";
    static constexpr const char* kInitApi = "initApi";
    static constexpr const char* kHomeContent = "homeContent";
    static constexpr const char* kHomeVideoContent = "homeVideoContent";
    static constexpr const char* kLiveContent = "liveContent";
    static constexpr const char* kCategoryContent = "categoryContent";
    static constexpr const char* kDetailContent = "detailContent";
    static constexpr const char* kSearchContent = "searchContent";
    static constexpr const char* kPlayerContent = "playerContent";
    static constexpr const char* kIsVideoFormat = "isVideoFormat";
    static constexpr const char* kManualVideoCheck = "manualVideoCheck";
    static constexpr const char* kDestroy = "destroy";
};

// 单个 Spider 实例的封装
//
// 生命周期：create() 创建 Java 对象 -> init() 初始化 -> 各业务方法 -> destroy()
// 所有方法返回原始 JSON 文本（TVBox 的 Spider 契约就是返回 JSON 字符串），
// 同时提供 *Json() 变体返回解析后的 JsonValue 便于宿主直接取值。
class Spider {
public:
    Spider(SpiderContext& context, ObjectHeap& heap, BytecodeInterpreter& interpreter);
    ~Spider();

    Spider(const Spider&) = delete;
    Spider& operator=(const Spider&) = delete;

    // 按类描述符创建实例（例如 "Lcom/github/catvod/spider/XYQH;"）
    bool create(const std::string& class_descriptor);

    bool isReady() const { return !class_descriptor_.empty(); }
    const std::string& className() const { return class_descriptor_; }
    const std::string& lastError() const { return last_error_; }

    // 调用 Java 侧 init 与可选的 initApi(SpiderApi)
    bool init(const std::string& extend);
    void setResultCacheTtl(int milliseconds);
    void setSameFilePreview(bool enabled) {
        if (context_.same_file_preview != enabled) preview_ = {};
        context_.same_file_preview = enabled;
    }

    // ---------------- 业务方法（返回 JSON 文本） ----------------

    std::string homeContent(bool filter = true);
    std::string homeVideoContent();
    std::string liveContent(const std::string& url);
    std::string action(const std::string& input);
    bool manualVideoCheck();
    bool isVideoFormat(const std::string& url);
    std::string categoryContent(const std::string& tid, const std::string& page, bool filter,
                                const JsonValue& extend = JsonValue());
    std::string detailContent(const std::vector<std::string>& ids);
    std::string searchContent(const std::string& keyword, bool quick = false,
                              const std::string& page = "1");
    std::string playerContent(const std::string& flag, const std::string& id,
                              const std::vector<std::string>& vip_flags = {});
    bool proxy(const JsonValue& params, bool playback, ProxyResponse& response);

    // ---------------- 解析版本 ----------------

    JsonValue homeContentJson(bool filter = true);
    JsonValue categoryContentJson(const std::string& tid, const std::string& page, bool filter,
                                  const JsonValue& extend = JsonValue());
    JsonValue detailContentJson(const std::vector<std::string>& ids);
    JsonValue searchContentJson(const std::string& keyword, bool quick = false,
                                const std::string& page = "1");
    JsonValue playerContentJson(const std::string& flag, const std::string& id,
                                const std::vector<std::string>& vip_flags = {});

    // 释放 Java 侧资源（可选）
    void destroy();

    // 是否存在指定方法（用于能力探测）
    bool hasMethod(const std::string& method) const;

    BytecodeInterpreter& interpreter() { return interpreter_; }

private:
    struct CachedPage {
        std::vector<std::string> key;
        std::string text;
        std::chrono::steady_clock::time_point expires;
        size_t bytes;
    };
    PublicPlayback public_playback_;
    SameFilePreview preview_;
    MediaRange media_range_;
    std::deque<CachedPage> pages_;
    size_t page_bytes_ = 0;
    void clearPages();
    std::string cachedPage(std::vector<std::string> key, const std::function<std::string()>& load);
    std::string loadSearch(const std::string& keyword, bool quick, const std::string& page);
    std::string loadCategory(const std::string& tid, const std::string& page, bool filter, const JsonValue& extend);
    void initApi();
    bool initHost();
    void initShellContext(const Value& application);
    bool prepareHost();
    std::shared_ptr<JarHostState> jar_host_;

    // 调用 Spider 方法，返回 Java 侧结果转换后的字符串
    ResolvedMethod findMethod(const char* name, const char* descriptor) const;
    Value invokeMethod(ResolvedMethod method, const std::vector<Value>& args);
    bool callVideoCheck(const char* name, const char* descriptor, const std::vector<Value>& args);
    std::string callMethod(const char* method_name, const char* descriptor,
                           const std::vector<Value>& args);

    SpiderContext& context_;
    ObjectHeap& heap_;
    BytecodeInterpreter& interpreter_;

    std::string class_descriptor_;
    Value instance_;
    std::string last_error_;
};

} // namespace tvbox
