#include "spider/spider_interface.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <tuple>
#include <string>
#include <string_view>
#include "core/transport_trace.h"
#include "http/transfer_audit.h"
#include "http/proxy_content_range.h"
#include "platform/common/platform.h"

#include "runtime/java_list.h"
#include "runtime/java_map.h"
#include "runtime/java_object.h"
#include "runtime/java_string.h"
#include "json/json_builder.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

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
constexpr char kPlaybackProxy[] = "Lcom/github/catvod/spider/Proxy;";

using WarmClock = std::chrono::steady_clock;
constexpr auto kNoWarmTiming = WarmClock::time_point{};

WarmClock::time_point warmStarted() {
    return Logger::instance().level() <= LogLevel::Debug ? WarmClock::now() : kNoWarmTiming;
}

void warmTiming(const char* stage, WarmClock::time_point started, bool ok) {
    if (started == kNoWarmTiming) return;
    const auto ms = std::chrono::duration<double, std::milli>(WarmClock::now() - started).count();
    TVBOX_LOG_DEBUG(kLogTag, "Spider warm stage=%s ok=%d elapsed_ms=%.3f", stage, ok ? 1 : 0, ms);
}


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

    const auto host_started = warmStarted();
    const bool host_ready = prepareHost();
    warmTiming("host", host_started, host_ready);
    if (!host_ready) {
        if (last_error_.empty()) last_error_ = "Spider host initialization failed";
        class_descriptor_.clear();
        return false;
    }
    interpreter_.clearError();
    const auto class_started = warmStarted();
    interpreter_.ensureClassInitialized(class_descriptor);
    warmTiming("class_init", class_started, !interpreter_.hasError());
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
        const auto ctor_started = warmStarted();
        interpreter_.invoke(ctor, {instance_});
        warmTiming("constructor", ctor_started, !interpreter_.hasError());
        if (interpreter_.hasError()) {
            last_error_ = interpreter_.lastError();
            instance_ = Value();
            class_descriptor_.clear();
            return false;
        }
    }
    interpreter_.bindSpiderSiteKey(*object);

    TVBOX_LOGD(kLogTag, "已创建 Spider 实例：%s", class_descriptor.c_str());
    return true;
}

bool Spider::hasMethod(const std::string& method) const {
    return static_cast<bool>(findMethod(method.c_str(), ""));
}

ResolvedMethod Spider::findMethod(const char* name, const char* descriptor) const {
    return interpreter_.resolveSpiderMethod(class_descriptor_, name, descriptor);
}

bool Spider::prepareHost() {
    const auto& bundle = interpreter_.dexBundle();
    if (context_.private_preference || (!bundle.findClass("Lcom/github/catvod/spider/Init;") &&
         !bundle.findClass("Lcom/github/catvod/spider/InitOrigin;")) ||
        (context_.dialogs && std::atomic_load(&context_.dialogs->handler))) {
        interpreter_.bindSpiderDialog(context_);
        return initHost();
    }
    jar_host_ = jarHost(bundle, context_);
    std::unique_lock<std::mutex> lock(jar_host_->mutex);
    if (jar_host_->image) {
        if (!jar_host_->image->interpreter.copyHostTo(interpreter_))
            throw std::runtime_error("Cannot restore initialized JAR host");
        interpreter_.bindSpiderDialog(context_);
        TVBOX_LOGD("loader", "JAR host restored");
        return true;
    }
    const bool independent = jar_host_->unsupported;
    if (independent) lock.unlock();
    interpreter_.bindSpiderDialog(context_);
    const bool initialized = initHost();
    if (!initialized || independent) return initialized;
    auto image = std::make_unique<JarHostState::Image>(bundle);
    if (interpreter_.copyHostTo(image->interpreter)) {
        jar_host_->image = std::move(image);
        TVBOX_LOGD("loader", "JAR host prepared");
    } else {
        jar_host_->unsupported = true;
        TVBOX_LOGD("loader", "JAR host retained per site");
    }
    return true;
}

bool Spider::initHost() {
    JavaObject* object = interpreter_.newObject("Landroid/app/Application;");
    if (object == nullptr) return false;
    bool complete = true;
    object->setField("packageName", Value::makeString(context_.package_name));
    object->setField("cacheDir", Value::makeString(context_.cache_dir));
    const auto& seed = context_.private_preference;
    if (seed && seed->site == context_.site_key) {
        const auto& guard = interpreter_.dexBundle().guardConfig();
        if (!guard) throw std::runtime_error("Missing preference codec");
        const auto encoded = guard->encrypt(seed->value);
        if (!encoded || guard->decrypt(*encoded) != seed->value)
            throw std::runtime_error("Preference encoding failed");
        auto* prefs = interpreter_.newObject("Landroid/content/SharedPreferences;");
        auto* values = interpreter_.newMap();
        values->put(seed->key, Value::makeString(*encoded));
        prefs->setField("values", Value::makeObject(values));
        object->setField("preferences/" + seed->store, Value::makeObject(prefs));
    }
    const auto app = Value::makeObject(object);
    interpreter_.setApplication(app);
    const std::pair<const char*, const char*> hooks[] = {
        {"Lcom/github/catvod/spider/Init;", "host_init"},
        {"Lcom/github/catvod/spider/InitOrigin;", "host_init_origin"},
    };
    const auto& bundle = interpreter_.dexBundle();
    const auto* primary = bundle.findDex(hooks[0].first);
    const auto* fallback = bundle.findDex(hooks[1].first);
    // In one archive the second hook is a fallback. An embedded payload
    // has its own lifecycle, separate from its carrier.
    const auto in_payload = [&](const DexFile* dex) {
        return bundle.entryName(*dex).rfind("payload/", 0) == 0;
    };
    const bool separate_archives = primary && fallback && in_payload(primary) != in_payload(fallback);
    for (const auto& [name, stage] : hooks) {
        const auto hook = interpreter_.dexBundle().declaredMethod(name, "init", "(Landroid/content/Context;)V");
        if (!hook || !hook.method->is_static || !hook.method->isPublic()) continue;
        interpreter_.clearError();
        interpreter_.resetInstructionCount();
        const auto hook_started = warmStarted();
        interpreter_.invokeSpiderInit(hook, {app}, true);
        warmTiming(stage, hook_started, !interpreter_.hasError());
        if (interpreter_.hasError()) {
            complete = false;
            last_error_ = std::string(name) + " init: " + interpreter_.lastError();
            TVBOX_LOGD(kLogTag, "%s", last_error_.c_str());
        } else if (!separate_archives) {
            complete = true;
            last_error_.clear();
            break;
        }
    }
    if (!complete) return false;
    interpreter_.clearError();
    const auto guard_started = warmStarted();
    interpreter_.initGuardHost();
    warmTiming("host_guard", guard_started, !interpreter_.hasError());
    if (interpreter_.hasError()) {
        complete = false;
        last_error_ = "Guard host initialization failed: " + interpreter_.lastError();
        TVBOX_LOGD(kLogTag, "%s", last_error_.c_str());
    }
    initShellContext(app);
    interpreter_.resetInstructionCount();
    return complete;
}

// 加固壳的内层 DEX 带一个 AwInit 引导类：真实宿主在壳的 Java 层调用
// AwInit.init(Context)，由它把 Application 写进静态字段，之后 AwInit.context()
// 才有值。两个 DEX 里都没有这个调用点（调用发生在原生桥之外）。
//
// 注意：默认**不启用**。启用后 AwInit 会进入配置解密路径，触发
// MyCrypto.extDe(String)[B —— 该 native 在 awenc-v8.so 里（只有 JNI_OnLoad，
// 需常驻 ARM64 guest 才能调用），本引擎尚无法执行。结果是 csp_DoubanAmns 这类
// 本来可用的入口从 homeContent 可用变成 init 失败，而只换来少数站点的首页。
// 因此保留本函数以便将来接上 awenc 后启用，当前不调用。
void Spider::initShellContext(const Value& application) {
    if (!context_.shell_context_compensation) return;
    const auto& bundle = interpreter_.dexBundle();
    const auto hook = bundle.declaredMethod("Lcom/github/catvod/spider/AwInit;", "init",
                                            "(Landroid/content/Context;)V");
    if (!hook || !hook.method->is_static) return;
    interpreter_.clearError();
    interpreter_.clearPendingException();
    interpreter_.resetInstructionCount();
    const auto started = warmStarted();
    interpreter_.invokeSpiderInit(hook, {application}, true);
    const bool ok = !interpreter_.hasError() && !interpreter_.hasPendingException();
    warmTiming("shell_context", started, ok);
    if (!ok) {
        TVBOX_LOGD(kLogTag, "AwInit.init 补偿调用未完成（不影响宿主初始化）：%s",
                   interpreter_.hasError() ? interpreter_.lastError().c_str() : "pending exception");
        interpreter_.clearError();
        interpreter_.clearPendingException();
    }
    interpreter_.resetInstructionCount();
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
        interpreter_.invokeSpiderInit(method, args);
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
    // No need to allocate an API object for the external base's no-op implementation.
    const auto method = interpreter_.dexBundle().findMethod(class_descriptor_, SpiderMethods::kInitApi, descriptor);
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

    // A Spider can catch an IOException and subsequently throw a different
    // exception or return an empty player URL. Never reuse the init trace.
    const bool player = std::string_view(method_name) == SpiderMethods::kPlayerContent;
    const bool detail = std::string_view(method_name) == SpiderMethods::kDetailContent;
    const auto trace = (player || detail) ? std::make_shared<TransportTrace>() : nullptr;
    if (player) {
        if (const auto* snapshot = TransferAudit::baseline()) {
            trace->transfer_audit = std::make_shared<TransferAudit>(snapshot);
        }
    }
    TransportTrace::Binding binding(trace);
    const Value result = invokeMethod(method, args);
    const auto text = last_error_.empty() ? javaStringOf(result) : std::string{};
    // An empty detail without an exception is a valid response. In contrast,
    // the player API already reports an empty string as an error.
    if (trace && text.empty() && (player || !last_error_.empty())) {
        const auto snapshot = trace->snapshot();
        if (player && context_.public_playback_fallback && last_error_.empty() && args.size() >= 2) {
            const auto resolved = public_playback_.resolve(snapshot, args[0].asString(), args[1].asString());
            if (!resolved.empty()) {
                TVBOX_LOGD(kLogTag, "playerContent resolver=bili_progressive original=loopback_connect_timeout");
                return resolved;
            }
        }
        if (!snapshot.root.empty()) {
            if (last_error_.empty()) last_error_ = "playerContent 返回空";
            last_error_ += "（本次调用传输上下文：" + snapshot.root + "）";
        }
    }
    if (last_error_.empty()) {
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
    } else if (interpreter_.sawUnpresentedChoiceDialog() && javaStringOf(result).empty()) {
        last_error_ = "当前宿主不支持频道要求的 Android 单选对话框，频道未返回结果";
    } else if (interpreter_.lastHttpErrorStatus() >= 400 && javaStringOf(result).empty()) {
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
    media_range_ = {};
    public_playback_ = {};
    preview_ = {};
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
    // A declared but empty video list may recover on the next call. Only
    // cache a class-only document when the Spider omitted the list entirely.
    const bool classes_only_home = !doc.has("list") && key.front() == SpiderMethods::kHomeContent &&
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

std::string normalizeCatalogJson(std::string text) {
    // Accept exactly one surplus closing brace after a complete class catalogue.
    // Do not consume a second document, comments, error payloads or arbitrary suffixes.
    const auto tail = text.find_last_not_of(" \r\n\t");
    if (tail == std::string::npos || text[tail] != '}' || text.size() > 2 * 1024 * 1024) return text;
    const auto prev = tail ? text.find_last_not_of(" \r\n\t", tail - 1) : std::string::npos;
    if (prev == std::string::npos || text[prev] != '}') return text;
    size_t end = 0;
    JsonValue doc;
    if (!JsonParser::parseNext(text, end, doc) || end != prev + 1 || !doc.isObject() ||
        doc.has("error") || doc.has("tvbox_catalog_repair")) return text;
    const auto& classes = doc.get("class");
    if (!classes.isArray() || classes.empty()) return text;
    for (const auto& item : classes.items()) {
        const auto& id = item.get("type_id");
        if ((!id.isNumber() && (!id.isString() || id.asString().empty())) ||
            item.get("type_name").asString().empty()) return text;
    }
    text.resize(prev);
    text += R"(,"tvbox_catalog_repair":"extra_closing_brace"})";
    return text;
}

std::string Spider::homeContent(bool filter) {
    return cachedPage({SpiderMethods::kHomeContent, filter ? "1" : "0"}, [&] {
        auto text = callMethod(SpiderMethods::kHomeContent, "(Z)Ljava/lang/String;", {Value::makeBool(filter)});
        if (context_.normalize_catalog_json) return normalizeCatalogJson(std::move(text));
        return text;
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
    constexpr char descriptor[] = "(Ljava/util/List;)Ljava/lang/String;";
    Value list = makeStringList(interpreter_, ids);
    auto text = callMethod(SpiderMethods::kDetailContent, descriptor, {list});
    if (context_.public_playback_fallback) public_playback_.observe(text);
    if (context_.same_file_preview) preview_.observe(text);
    else preview_ = {};
    return text;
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
    const auto play = [&](const std::string& line) {
        PlaybackRoute route;
        auto result = callMethod(SpiderMethods::kPlayerContent,
                          "(Ljava/lang/String;Ljava/lang/String;Ljava/util/List;)Ljava/lang/String;",
                          {Value::makeString(line), Value::makeString(id), makeStringList(interpreter_, vip_flags)});
        if (!last_error_.empty()) return result;
        if (route.resolve(result, &media_range_, context_.media_proxy_port)) {
            TVBOX_LOGD(kLogTag, "playerContent resolver=mutThread input=verified_https");
        } else {
            media_range_.retireIfReplaced(result);
        }
        return result;
    };
    auto original = play(flag);
    if (!context_.same_file_preview || interpreter_.sawHttpRejection()) return original;
    const auto reason = SameFilePreview::reason(original, last_error_);
    if (!reason) return original;
    const auto alternate = preview_.lookup(flag, id);
    if (alternate.empty()) return original;
    const auto error = last_error_;
    auto resolved = SameFilePreview::annotate(play(alternate), reason);
    if (!resolved.empty() && !interpreter_.sawHttpRejection()) {
        TVBOX_LOGD(kLogTag, "playerContent resolver=same_file_preview original=%s", reason);
        return resolved;
    }
    last_error_ = error;
    return original;
}

bool Spider::proxy(const JsonValue& params, bool playback, ProxyResponse& response) {
    last_error_.clear();
    response = {};
    if (playback && params.get("do").asString() == "__tvbox_media") {
        return media_range_.read(params, response, last_error_);
    }
    const auto& bundle = interpreter_.dexBundle();
    auto method = playback ? bundle.findMethod(kPlaybackProxy, "proxy", kProxySignature)
                           : findMethod("proxy", kProxySignature);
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
    ProxyContentRange upstream_range(playback ? params.get("Range").toStringValue() : std::string{});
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
    if (!isProxyNull(body) && !drainByteArrayInputStream(objectOf(body), response.body) &&
        !drainBufferedProxyPipe(objectOf(body), response.body)) {
        TVBOX_LOGD(kLogTag, "unsupported proxy body type=%s",
                   objectOf(body) ? objectOf(body)->class_name.c_str() : "<non-object>");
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
    if (response.status_code == 206) {
        bool content_range = false;
        for (const auto& [name, value] : response.headers.members()) {
            if (str::toLower(name) == "content-range" && !value.asString().empty()) content_range = true;
        }
        if (!content_range) {
            const auto verified = upstream_range.match(response.body);
            if (!verified.empty()) {
                response.headers.set("Content-Range", JsonValue::makeString(verified));
                content_range = true;
            }
        }
        TVBOX_LOGD(kLogTag, "proxy range headers tuple_size=%zu count=%zu content_range=%d",
                   tuple->length(), response.headers.size(), content_range);
    }
    return true;
}

void Spider::destroy() {
    clearPages();
    if (!isReady()) return;
    const auto method = findMethod(SpiderMethods::kDestroy, "()V");
    if (method) interpreter_.invoke(method, {instance_});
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
