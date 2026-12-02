#include "spider/spider_interface.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <tuple>
#include <string>
#include "platform/common/platform.h"

#include "runtime/java_list.h"
#include "runtime/java_map.h"
#include "runtime/java_object.h"
#include "runtime/java_string.h"
#include "json/json_builder.h"
#include "utils/logger.h"

namespace tvbox {

struct JarHostState {
    struct Image {
        explicit Image(const DexBundle& bundle) : interpreter(bundle, heap) {}
        ObjectHeap heap;
        BytecodeInterpreter interpreter;
    };
    std::mutex mutex;
    std::unique_ptr<Image> image;
    bool unsupported = false;
};

namespace {
const char* kLogTag = "spider";
constexpr char kProxySignature[] = "(Ljava/util/Map;)[Ljava/lang/Object;";
constexpr char kSpiderBase[] = "Lcom/github/catvod/crawler/Spider;";
constexpr char kPlaybackProxy[] = "Lcom/github/catvod/spider/Proxy;";

std::shared_ptr<JarHostState> jarHost(const DexBundle& bundle, const SpiderContext& context) {
    const auto key = std::make_tuple(reinterpret_cast<uintptr_t>(&bundle), context.cache_dir,
        context.package_name, context.doh_url, context.user_agent, context.verify_ssl,
        context.timeout_ms, context.instruction_limit, context.cpu_time_limit_ms);
    static std::map<std::decay_t<decltype(key)>, std::weak_ptr<JarHostState>> states;
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    for (auto it = states.begin(); it != states.end();) {
        if (it->second.expired()) it = states.erase(it);
        else ++it;
    }
    auto& entry = states[key];
    if (auto live = entry.lock()) return live;
    auto fresh = std::make_shared<JarHostState>();
    entry = fresh;
    return fresh;
}

JavaObject* objectOf(const Value& value) {
    return static_cast<JavaObject*>(value.asObject());
}

bool isProxyNull(const Value& value) {
    return value.isNull() || value.type == ValueType::VOID ||
           (value.type == ValueType::INT && value.asInt() == 0);
}

bool isString(const Value& value) {
    return value.type == ValueType::STRING || dynamic_cast<JavaString*>(objectOf(value)) != nullptr;
}

Value makeStringList(InterpreterHost& host, const std::vector<std::string>& items) {
    JavaList* list = host.newList();
    if (list == nullptr) return Value::makeObject(nullptr);
    for (const auto& item : items) {
        list->items.push_back(Value::makeString(item));
    }
    return Value::makeObject(list);
}

} // namespace

Spider::Spider(SpiderContext& context, ObjectHeap& heap, BytecodeInterpreter& interpreter)
    : context_(context), heap_(heap), interpreter_(interpreter) {
    interpreter_.addRoot(&instance_);
}

Spider::~Spider() {
    interpreter_.removeRoot(&instance_);
}

bool Spider::create(const std::string& class_descriptor) {
    clearPages();
    if (class_descriptor.empty()) {
        last_error_ = "类描述符为空";
        return false;
    }

    class_descriptor_ = class_descriptor;

    const DexBundle& bundle = interpreter_.dexBundle();
    if (bundle.findClass(class_descriptor) == nullptr) {
        last_error_ = "dex 中不存在类：" + class_descriptor;
        class_descriptor_.clear();
        return false;
    }

    prepareHost();
    interpreter_.clearError();
    interpreter_.ensureClassInitialized(class_descriptor);
    if (interpreter_.hasError()) {
        last_error_ = interpreter_.lastError();
        class_descriptor_.clear();
        return false;
    }
    JavaObject* object = interpreter_.newObject(class_descriptor);
    if (object == nullptr) {
        last_error_ = "创建实例失败：" + class_descriptor;
        class_descriptor_.clear();
        return false;
    }
    instance_ = Value::makeObject(object);

    // 调用无参构造方法（带参构造在 Spider 中很少见）
    if (const auto ctor = bundle.declaredMethod(class_descriptor, "<init>", "()V")) {
        interpreter_.invoke(ctor, {instance_});
        if (interpreter_.hasError()) {
            last_error_ = interpreter_.lastError();
            instance_ = Value();
            class_descriptor_.clear();
            return false;
        }
    }
    if (bundle.isAssignable(class_descriptor, kCatVodSpiderClass)) {
        const auto site_key = Value::makeString(context_.site_key);
        object->setField("siteKey", site_key);
        object->setField(std::string(kCatVodSpiderClass) + "->siteKey:Ljava/lang/String;", site_key);
    }

    TVBOX_LOGD(kLogTag, "已创建 Spider 实例：%s", class_descriptor.c_str());
    return true;
}

bool Spider::hasMethod(const std::string& method) const {
    return static_cast<bool>(findMethod(method.c_str(), ""));
}

ResolvedMethod Spider::findMethod(const char* name, const char* descriptor) const {
    return interpreter_.dexBundle().findMethod(class_descriptor_, name, descriptor);
}

void Spider::prepareHost() {
    const auto& bundle = interpreter_.dexBundle();
    if ((!bundle.findClass("Lcom/github/catvod/spider/Init;") &&
         !bundle.findClass("Lcom/github/catvod/spider/InitOrigin;")) ||
        (context_.dialogs && std::atomic_load(&context_.dialogs->handler))) {
        interpreter_.bindSpiderDialog(context_);
        initHost();
        return;
    }
    jar_host_ = jarHost(bundle, context_);
    std::unique_lock<std::mutex> lock(jar_host_->mutex);
    if (jar_host_->image) {
        if (!jar_host_->image->interpreter.copyHostTo(interpreter_))
            throw std::runtime_error("Cannot restore initialized JAR host");
        interpreter_.bindSpiderDialog(context_);
        TVBOX_LOGD("loader", "JAR host restored");
        return;
    }
    const bool independent = jar_host_->unsupported;
    if (independent) lock.unlock();
    interpreter_.bindSpiderDialog(context_);
    if (!initHost() || independent) return;
    auto image = std::make_unique<JarHostState::Image>(bundle);
    if (interpreter_.copyHostTo(image->interpreter)) {
        jar_host_->image = std::move(image);
        TVBOX_LOGD("loader", "JAR host prepared");
    } else {
        jar_host_->unsupported = true;
        TVBOX_LOGD("loader", "JAR host retained per site");
    }
}

bool Spider::initHost() {
    JavaObject* object = interpreter_.newObject("Landroid/app/Application;");
    if (object == nullptr) return false;
    bool complete = true;
    object->setField("packageName", Value::makeString(context_.package_name));
    object->setField("cacheDir", Value::makeString(context_.cache_dir));
    const auto app = Value::makeObject(object);
    interpreter_.setApplication(app);
    for (const char* name : {"Lcom/github/catvod/spider/Init;", "Lcom/github/catvod/spider/InitOrigin;"}) {
        const auto hook = interpreter_.dexBundle().declaredMethod(name, "init", "(Landroid/content/Context;)V");
        if (!hook || !hook.method->is_static || !hook.method->isPublic()) continue;
        interpreter_.clearError();
        interpreter_.resetInstructionCount();
        interpreter_.invoke(hook, {app});
        if (interpreter_.hasError()) {
            complete = false;
            TVBOX_LOGD(kLogTag, "宿主初始化钩子失败：%s：%s", name, interpreter_.lastError().c_str());
        }
    }
    interpreter_.clearError();
    interpreter_.initGuardHost();
    if (interpreter_.hasError()) {
        complete = false;
        TVBOX_LOGD(kLogTag, "Guard host initialization failed: %s", interpreter_.lastError().c_str());
    }
    interpreter_.resetInstructionCount();
    return complete;
}

bool Spider::init(const std::string& extend) {
    clearPages();
    if (!isReady()) {
        last_error_ = "Spider 未创建";
        return false;
    }

    const std::string final_extend = extend.empty() ? context_.extend : extend;

    auto method = findMethod(SpiderMethods::kInit, "(Landroid/content/Context;Ljava/lang/String;)V");
    std::vector<Value> args{instance_};
    if (method) {
        args.push_back(interpreter_.application());
        args.push_back(Value::makeString(final_extend));
    } else {
        method = findMethod(SpiderMethods::kInit, "(Landroid/content/Context;)V");
        if (method) args.push_back(interpreter_.application());
    }

    if (method) {
        interpreter_.clearError();
        interpreter_.invoke(method, args);
        if (interpreter_.hasError()) {
            last_error_ = interpreter_.lastError();
            TVBOX_LOGW(kLogTag, "init 失败：%s", last_error_.c_str());
            return false;
        }
    }

    initApi();
    return true;
}

void Spider::initApi() {
    const std::string descriptor = std::string("(") + kSpiderApiClass + ")V";
    const auto method = findMethod(SpiderMethods::kInitApi, descriptor.c_str());
    if (!method || !method.method->isPublic()) return;

    const Value api = interpreter_.spiderApi();
    if (api.asObject() == nullptr) {
        TVBOX_LOGW(kLogTag, "initApi host object allocation failed: class=%s", class_descriptor_.c_str());
        return;
    }

    std::vector<Value> args;
    if (!method.method->is_static) args.push_back(instance_);
    args.push_back(api);

    interpreter_.clearError();
    interpreter_.resetInstructionCount();
    TVBOX_LOGD(kLogTag, "initApi: class=%s method=%s%s", class_descriptor_.c_str(),
               method.method->name.c_str(), method.method->descriptor.c_str());
    interpreter_.invoke(method, args);
    if (interpreter_.hasError()) {
        TVBOX_LOGW(kLogTag, "optional initApi failed: class=%s", class_descriptor_.c_str());
        interpreter_.clearError();
    }
    interpreter_.resetInstructionCount();
}

std::string Spider::callMethod(const char* method_name, const char* descriptor,
                               const std::vector<Value>& args) {
    last_error_.clear();
    if (!isReady()) {
        last_error_ = "Spider 未创建";
        return std::string();
    }
    const auto method = findMethod(method_name, descriptor);
    if (!method) {
        last_error_ = "Spider method not found: " + std::string(method_name) + descriptor;
        return std::string();
    }

    const Value result = invokeMethod(method, args);
    if (last_error_.empty()) {
        const auto text = javaStringOf(result);
        if (std::string(method_name) == SpiderMethods::kCategoryContent ||
            std::string(method_name) == SpiderMethods::kSearchContent) {
            TVBOX_LOGD(kLogTag, "%s response_bytes=%zu", method_name, text.size());
        }
        return text;
    }
    return std::string();
}

Value Spider::invokeMethod(ResolvedMethod method, const std::vector<Value>& args) {
    std::vector<Value> full_args;
    full_args.reserve(args.size() + 1);
    if (!method.method->is_static) full_args.push_back(instance_);
    full_args.insert(full_args.end(), args.begin(), args.end());

    interpreter_.clearError();
    interpreter_.resetInstructionCount();
    const auto started = std::chrono::steady_clock::now();
    const auto cpu_start = platform::threadCpuTicks();
    Value result = interpreter_.invoke(method, full_args);
    const auto cpu_end = platform::threadCpuTicks();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();

    TVBOX_LOGD(kLogTag, "%s: %s->%s%s result_type=%d failed=%d elapsed_ms=%lld instructions=%zu thread_cpu_ms=%lld",
               interpreter_.dexBundle().entryName(*method.dex).c_str(), method.method->class_name.c_str(),
               method.method->name.c_str(), method.method->descriptor.c_str(),
               static_cast<int>(result.type), interpreter_.hasError() ? 1 : 0,
               static_cast<long long>(elapsed), interpreter_.instructionCount(),
               static_cast<long long>(cpu_start >= 0 && cpu_end >= cpu_start ? (cpu_end - cpu_start) / 10000 : -1));

    if (interpreter_.hasError()) {
        last_error_ = interpreter_.lastError();
        TVBOX_LOGW(kLogTag, "%s 调用失败", method.method->name.c_str());
    } else if (javaStringOf(result).empty() && interpreter_.lastHttpErrorStatus() >= 400) {
        last_error_ = "Spider 返回空结果，期间收到 HTTP " +
                      std::to_string(interpreter_.lastHttpErrorStatus());
        TVBOX_LOGW(kLogTag, "%s returned empty after HTTP status %ld", method.method->name.c_str(),
                   interpreter_.lastHttpErrorStatus());
    }

    return result;
}

// ============================================================================
// 业务方法
// ============================================================================

void Spider::clearPages() {
    pages_.clear();
    page_bytes_ = 0;
}

void Spider::setResultCacheTtl(int milliseconds) {
    clearPages();
    context_.result_cache_ttl_ms = milliseconds;
}

std::string Spider::cachedPage(std::vector<std::string> key, const std::function<std::string()>& load) {
    if (context_.result_cache_ttl_ms <= 0) return load();
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    // Expiry order is insertion order. Changing the TTL clears all entries.
    while (!pages_.empty() && pages_.front().expires <= now) {
        page_bytes_ -= pages_.front().bytes;
        pages_.pop_front();
    }
    for (const auto& entry : pages_) {
        if (entry.key == key) {
            last_error_.clear();
            TVBOX_LOGD(kLogTag, "%s result cache hit", key.front().c_str());
            return entry.text;
        }
    }
    const auto dialogs_before = interpreter_.dialogGeneration();
    auto text = load();
    if (interpreter_.dialogGeneration() != dialogs_before) return text;
    size_t bytes = text.size();
    for (const auto& part : key) bytes += part.size();
    constexpr size_t budget = 2 * 1024 * 1024;
    if (!last_error_.empty() || text.empty() || bytes > budget) return text;
    JsonValue doc;
    if (!JsonParser::parse(text, doc) || !doc.isObject() || doc.has("error")) return text;
    const auto& items = doc.get("list");
    const bool videos = items.isArray() && std::any_of(items.items().begin(), items.items().end(), [](const auto& item) {
        const auto& id = item.get("vod_id");
        return id.isNumber() || (id.isString() && !id.asString().empty());
    });
    const auto& classes = doc.get("class");
    const bool classes_only_home = key.front() == SpiderMethods::kHomeContent &&
        !interpreter_.sawEmptyHttpResponse() && classes.isArray() && !classes.empty() &&
        std::all_of(classes.items().begin(), classes.items().end(), [](const auto& item) {
            const auto& id = item.get("type_id");
            return (id.isNumber() || (id.isString() && !id.asString().empty())) &&
                   !item.get("type_name").asString().empty();
        });
    if (!videos && !classes_only_home) return text;
    while (!pages_.empty() && (pages_.size() >= 64 || page_bytes_ + bytes > budget)) {
        page_bytes_ -= pages_.front().bytes;
        pages_.pop_front();
    }
    pages_.push_back({std::move(key), text, Clock::now() + std::chrono::milliseconds(context_.result_cache_ttl_ms), bytes});
    page_bytes_ += bytes;
    return text;
}

std::string Spider::homeContent(bool filter) {
    return cachedPage({SpiderMethods::kHomeContent, filter ? "1" : "0"}, [&] {
        return callMethod(SpiderMethods::kHomeContent, "(Z)Ljava/lang/String;", {Value::makeBool(filter)});
    });
}

std::string Spider::homeVideoContent() {
    return cachedPage({SpiderMethods::kHomeVideoContent}, [&] {
        return callMethod(SpiderMethods::kHomeVideoContent, "()Ljava/lang/String;", {});
    });
}

std::string Spider::liveContent(const std::string& url) {
    return callMethod(SpiderMethods::kLiveContent, "(Ljava/lang/String;)Ljava/lang/String;",
                      {Value::makeString(url)});
}

std::string Spider::action(const std::string& input) {
    clearPages();
    constexpr char descriptor[] = "(Ljava/lang/String;)Ljava/lang/String;";
    last_error_.clear();
    if (!findMethod("action", descriptor)) return {};
    return callMethod("action", descriptor, {Value::makeString(input)});
}

bool Spider::callVideoCheck(const char* name, const char* descriptor, const std::vector<Value>& args) {
    last_error_.clear();
    const auto method = findMethod(name, descriptor);
    if (!method) return false;
    const auto result = invokeMethod(method, args);
    return last_error_.empty() && result.asInt() != 0;
}

bool Spider::manualVideoCheck() {
    return callVideoCheck(SpiderMethods::kManualVideoCheck, "()Z", {});
}

bool Spider::isVideoFormat(const std::string& url) {
    return callVideoCheck(SpiderMethods::kIsVideoFormat, "(Ljava/lang/String;)Z", {Value::makeString(url)});
}

std::string Spider::categoryContent(const std::string& tid, const std::string& page, bool filter,
                                    const JsonValue& extend) {
    return cachedPage({SpiderMethods::kCategoryContent, tid, page, filter ? "1" : "0", toJson(extend)}, [&] {
        const auto dialogs_before = interpreter_.dialogGeneration();
        auto result = loadCategory(tid, page, filter, extend);
        if (result.empty() && interpreter_.sawEmptyHttpResponse() &&
            interpreter_.dialogGeneration() == dialogs_before &&
            last_error_ == u8"未捕获 Java 异常：Ljava/lang/Exception;: 空响应") {
            TVBOX_LOGD(kLogTag, "Retrying category once after an empty HTTP 200 response");
            result = loadCategory(tid, page, filter, extend);
        }
        return result;
    });
}

std::string Spider::loadCategory(const std::string& tid, const std::string& page, bool filter,
                                 const JsonValue& extend) {
    // extend 以 HashMap 形式传递
    JavaMap* extend_map = interpreter_.newMap();
    if (extend_map != nullptr && extend.isObject()) {
        for (const auto& key : extend.keys()) {
            const JsonValue& value = extend.get(key);
            if (value.isNull()) continue;

            const std::string text = value.isString() ? value.asString() : toJson(value);
            extend_map->put(key, Value::makeString(text));
        }
    }

    return callMethod(SpiderMethods::kCategoryContent,
                      "(Ljava/lang/String;Ljava/lang/String;ZLjava/util/HashMap;)Ljava/lang/String;",
                      {Value::makeString(tid), Value::makeString(page), Value::makeBool(filter),
                       Value::makeObject(extend_map)});
}

std::string Spider::detailContent(const std::vector<std::string>& ids) {
    Value list = makeStringList(interpreter_, ids);
    return callMethod(SpiderMethods::kDetailContent, "(Ljava/util/List;)Ljava/lang/String;", {list});
}

std::string Spider::searchContent(const std::string& keyword, bool quick, const std::string& page) {
    return cachedPage({SpiderMethods::kSearchContent, keyword, quick ? "1" : "0", page}, [&] {
        return loadSearch(keyword, quick, page);
    });
}

std::string Spider::loadSearch(const std::string& keyword, bool quick, const std::string& page) {
    constexpr auto paged = "(Ljava/lang/String;ZLjava/lang/String;)Ljava/lang/String;";
    if (findMethod(SpiderMethods::kSearchContent, paged)) {
        return callMethod(SpiderMethods::kSearchContent, paged,
                          {Value::makeString(keyword), Value::makeBool(quick), Value::makeString(page)});
    }
    return callMethod(SpiderMethods::kSearchContent,
                      "(Ljava/lang/String;Z)Ljava/lang/String;",
                      {Value::makeString(keyword), Value::makeBool(quick)});
}

std::string Spider::playerContent(const std::string& flag, const std::string& id,
                                  const std::vector<std::string>& vip_flags) {
    Value list = makeStringList(interpreter_, vip_flags);
    return callMethod(SpiderMethods::kPlayerContent,
                      "(Ljava/lang/String;Ljava/lang/String;Ljava/util/List;)Ljava/lang/String;",
                      {Value::makeString(flag), Value::makeString(id), list});
}

bool Spider::proxy(const JsonValue& params, bool playback, ProxyResponse& response) {
    last_error_.clear();
    response = {};
    const auto& bundle = interpreter_.dexBundle();
    auto method = playback ? bundle.findMethod(kPlaybackProxy, "proxy", kProxySignature)
                           : findMethod("proxy", kProxySignature);
    // The desktop Spider stub delegates to proxyLocal when proxy isn't overridden.
    if (!method && !playback && !bundle.findClass(kSpiderBase) &&
        bundle.isAssignable(class_descriptor_, kSpiderBase)) {
        method = findMethod("proxyLocal", kProxySignature);
        if (!method) return true; // base proxyLocal returns null
    }
    if (!method || !method.method->isPublic() || method.method->is_static != playback) {
        last_error_ = "Spider method not found: " +
                      std::string(playback ? kPlaybackProxy : class_descriptor_) +
                      "->proxy" + kProxySignature;
        return false;
    }

    JavaMap* map = interpreter_.newMap();
    if (map == nullptr) {
        last_error_ = "could not allocate proxy parameter map";
        return false;
    }
    for (const auto& [key, value] : params.members()) {
        map->put(key, value.isNull() ? Value::makeObject(nullptr)
                                    : Value::makeString(value.toStringValue()));
    }
    const Value result = invokeMethod(method, {Value::makeObject(map)});
    if (!last_error_.empty()) return false;
    if (isProxyNull(result)) return true;

    const auto* tuple = dynamic_cast<JavaArray*>(objectOf(result));
    if (tuple == nullptr || tuple->element_type != ValueType::OBJECT || tuple->length() == 0) {
        last_error_ = "proxy response must be a nonempty Object[]";
        return false;
    }
    Value status = tuple->get(0);
    const JavaObject* boxed = objectOf(status);
    if (boxed != nullptr && boxed->class_name == "Ljava/lang/Integer;") {
        status = boxed->getField("value");
    }
    if (status.type != ValueType::INT || status.asInt() < 100 || status.asInt() > 599) {
        last_error_ = "proxy response has an invalid HTTP status";
        return false;
    }
    if (tuple->length() < 3) {
        last_error_ = "proxy response must contain status, MIME type, and body";
        return false;
    }
    response.status_code = status.asInt();

    const Value mime = tuple->get(1);
    if (!isProxyNull(mime) && !isString(mime)) {
        last_error_ = "proxy response MIME type must be a String";
        return false;
    }
    response.content_type = isProxyNull(mime) ? "application/octet-stream" : javaStringOf(mime);

    const Value body = tuple->get(2);
    if (!isProxyNull(body) && !drainByteArrayInputStream(objectOf(body), response.body)) {
        last_error_ = "unsupported proxy body: expected ByteArrayInputStream or null";
        return false;
    }

    const Value headers = tuple->get(3);
    if (!isProxyNull(headers)) {
        const auto* header_map = dynamic_cast<JavaMap*>(objectOf(headers));
        if (header_map == nullptr) {
            last_error_ = "proxy response headers must be a Map";
            return false;
        }
        for (const auto& [name, value] : header_map->entries) {
            if (!isString(value)) {
                last_error_ = "proxy response header values must be Strings";
                return false;
            }
            response.headers.set(name, JsonValue::makeString(javaStringOf(value)));
        }
    }
    return true;
}

void Spider::destroy() {
    clearPages();
    if (!isReady()) return;
    if (!hasMethod(SpiderMethods::kDestroy)) return;

    interpreter_.invokeByName(class_descriptor_, SpiderMethods::kDestroy, std::string(),
                              {instance_});
    instance_ = Value();
}

// ============================================================================
// 解析版本
// ============================================================================

JsonValue Spider::homeContentJson(bool filter) {
    const std::string text = homeContent(filter);
    if (text.empty()) return JsonValue();
    return JsonParser::parse(text);
}

JsonValue Spider::categoryContentJson(const std::string& tid, const std::string& page,
                                      bool filter, const JsonValue& extend) {
    const std::string text = categoryContent(tid, page, filter, extend);
    if (text.empty()) return JsonValue();
    return JsonParser::parse(text);
}

JsonValue Spider::detailContentJson(const std::vector<std::string>& ids) {
    const std::string text = detailContent(ids);
    if (text.empty()) return JsonValue();
    return JsonParser::parse(text);
}

JsonValue Spider::searchContentJson(const std::string& keyword, bool quick, const std::string& page) {
    const std::string text = searchContent(keyword, quick, page);
    if (text.empty()) return JsonValue();
    return JsonParser::parse(text);
}

JsonValue Spider::playerContentJson(const std::string& flag, const std::string& id,
                                    const std::vector<std::string>& vip_flags) {
    const std::string text = playerContent(flag, id, vip_flags);
    if (text.empty()) return JsonValue();
    return JsonParser::parse(text);
}

} // namespace tvbox
