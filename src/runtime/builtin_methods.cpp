#include "runtime/builtin_methods.h"
#include "http/http_client.h"

#include <algorithm>
#include <string_view>

#include "runtime/java_json.h"
#include "runtime/java_gzip.h"
#include "runtime/java_list.h"
#include "runtime/java_map.h"
#include "runtime/java_net_crypto.h"
#include "runtime/java_object.h"
#include "runtime/java_regex.h"
#include "runtime/java_string.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

void registerScriptBuiltins(BuiltinRegistry& registry);

namespace {

const char* kLogTag = "builtin";
// SpiderApi 暴露给 Java 的本地代理地址与端口全部来自宿主配置
// （tvbox_set_option("local_proxy_host"/"local_proxy_port")），不写死任何地址端口。
// 未配置时返回空串，调用方据此跳过代理相关逻辑。
std::string spiderHostAddress() {
    const std::string host = HttpClient::localProxyHost();
    const int port = HttpClient::localProxyPort();
    if (host.empty() || port <= 0) return std::string();
    return "http://" + host + ":" + std::to_string(port);
}

std::string spiderHostPort() {
    const int port = HttpClient::localProxyPort();
    return port > 0 ? std::to_string(port) : std::string();
}

std::string nullableString(const Value& value) {
    // DEX can pass a null reference as a zero-valued const instruction.
    if (value.type == ValueType::INT && value.asInt() == 0) return {};
    return javaStringOf(value);
}

void registerSpiderApiBuiltins(BuiltinRegistry& registry) {
    const std::string prefix = std::string(kSpiderApiClass) + "->";
    registry.registerMethod(prefix + "<init>()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
    registry.registerMethod(prefix + "get()Lcom/github/catvod/crawler/SpiderApi;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return host.spiderApi();
        });
    registry.registerMethod(prefix + "getAddress(Z)Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeString(spiderHostAddress());
        });
    registry.registerMethod(prefix + "getPort()Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeString(spiderHostPort());
        });
    registry.registerMethod(prefix + "getScreenOrientation()I",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeInt(0);
        });
    registry.registerMethod(prefix + "log(Ljava/lang/String;)V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            TVBOX_LOGD("spider", "SpiderApi.log called (message omitted)");
            return Value();
        });
    registry.registerMethod(prefix + "webParse(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (args.size() < 3) return Value::makeString("");
            const std::string url = nullableString(args[1]);
            if (url.empty()) return Value::makeString("");

            std::string encoded = str::base64Encode(url);
            while (!encoded.empty() && encoded.back() == '=') encoded.pop_back();
            for (char& character : encoded) {
                if (character == '+') character = '-';
                else if (character == '/') character = '_';
            }
            return Value::makeString("proxy://go=SuperParse&flag=" + nullableString(args[2]) +
                                     "&url=" + encoded);
        });
}

void registerSpiderHostBuiltins(BuiltinRegistry& registry) {
    const auto debugLog = [](InterpreterHost&, const std::vector<Value>& args,
                             const std::string&, const std::string&) {
        // Spider-controlled text can contain credentials and private source configuration.
        if (!args.empty()) TVBOX_LOGD("spider", "SpiderDebug.log called (message omitted)");
        return Value();
    };
    const std::string debug = std::string(kSpiderDebugClass) + "->log";
    registry.registerMethod(debug + "(Ljava/lang/String;)V", debugLog);
    registry.registerMethod(debug + "(Ljava/lang/Throwable;)V", debugLog);
    registry.registerMethod(debug + "(Ljava/lang/String;Ljava/lang/String;[Ljava/lang/Object;)V", debugLog);

    const auto proxyUrl = [](InterpreterHost& host, const std::vector<Value>& args,
                             const std::string&, const std::string&) {
        std::string url = spiderHostAddress() + "/proxy?" + kSpiderInstanceProxyParam + "=1";
        if (args.size() < 2 || args[1].isNull() ||
            (args[1].type == ValueType::INT && args[1].asInt() == 0)) {
            return Value::makeString(url);
        }
        const auto* map = dynamic_cast<JavaMap*>(static_cast<JavaObject*>(args[1].asObject()));
        if (!map) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "proxyUrl requires a parameter map");
            return Value();
        }
        auto keys = map->keySet();
        if (!map->insertion_ordered) std::sort(keys.begin(), keys.end());
        for (const auto& key : keys) {
            if (key != kSpiderInstanceProxyParam) {
                url += '&' + str::urlEncode(key) + '=' + str::urlEncode(nullableString(map->get(key)));
            }
        }
        return Value::makeString(url);
    };
    const std::string spider = std::string(kCatVodSpiderClass) + "->";
    registry.registerMethod(spider + "proxyUrl(Ljava/util/Map;)Ljava/lang/String;", proxyUrl);
    registry.registerMethod(spider + "proxyUrl(Ljava/util/Map;Z)Ljava/lang/String;", proxyUrl);
    const auto dialog = [](InterpreterHost& host, const std::vector<Value>& args,
                           const std::string&, const std::string&) {
        return host.spiderDialog(args.size() > 1 ? args[1] : Value(),
                                 args.size() > 2 ? args[2] : Value());
    };
    registry.registerMethod(spider + "dialog(Lorg/json/JSONObject;)Lorg/json/JSONObject;", dialog);
    registry.registerMethod(spider + "dialog(Lorg/json/JSONObject;Lcom/github/catvod/utils/Dialog$Callback;)Lorg/json/JSONObject;", dialog);
}

} // namespace

// ============================================================================
// BuiltinRegistry
// ============================================================================

BuiltinRegistry& BuiltinRegistry::instance() {
    static BuiltinRegistry registry;
    return registry;
}

void BuiltinRegistry::registerMethod(const std::string& signature, NativeHandler handler) {
    if (signature.empty() || !handler) return;
    methods_[signature] = std::move(handler);
}

void BuiltinRegistry::registerMethod(const std::string& class_name,
                                     const std::string& method_name, NativeHandler handler) {
    if (class_name.empty() || method_name.empty() || !handler) return;
    methods_[class_name + "->" + method_name] = std::move(handler);
}

const NativeHandler* BuiltinRegistry::find(const std::string& class_name,
                                           const std::string& method_name,
                                           const std::string& descriptor) const {
    // Per-thread direct-mapped memo. Entries keep their own copies of the strings and a hit
    // requires all three to compare equal, so the result is the same as the lookup below.
    struct Memo {
        std::string class_name;
        std::string method_name;
        std::string descriptor;
        const NativeHandler* handler = nullptr;
        bool valid = false;
    };
    thread_local Memo memo[512];
    const size_t slot = (std::hash<const void*>()(class_name.data()) ^
                         (std::hash<const void*>()(method_name.data()) * 31) ^
                         (std::hash<const void*>()(descriptor.data()) * 131)) % 512;
    Memo& cached = memo[slot];
    if (cached.valid && cached.method_name == method_name && cached.descriptor == descriptor &&
        cached.class_name == class_name) {
        return cached.handler;
    }
    const NativeHandler* found = findUncached(class_name, method_name, descriptor);
    cached.class_name = class_name;
    cached.method_name = method_name;
    cached.descriptor = descriptor;
    cached.handler = found;
    cached.valid = true;
    return found;
}

const NativeHandler* BuiltinRegistry::findUncached(const std::string& class_name,
                                                   const std::string& method_name,
                                                   const std::string& descriptor) const {
    // Reuse one key buffer per thread; this lookup runs on every builtin call.
    thread_local std::string key;
    key.assign(class_name);
    key += "->";
    key += method_name;
    const size_t name_end = key.size();
    key += descriptor;

    // 1) 精确签名
    auto it = methods_.find(key);
    if (it != methods_.end()) return &it->second;

    // 2) 类 + 方法名（忽略重载）
    key.resize(name_end);
    it = methods_.find(key);
    if (it != methods_.end()) return &it->second;

    return nullptr;
}

bool BuiltinRegistry::isBuiltinClass(const std::string& class_name) const {
    // Rhino must use the no-code fallback in runFrame so bundled implementations win.
    if (class_name == kSpiderApiClass || class_name == kSpiderDebugClass || class_name == kCatVodDnsClass) return true;
    // 数组类型（class_name 以 '[' 开头）在 DEX 里没有类定义，getMethodCode 必然拿不到代码，
    // 但数组的 clone() 等方法由内建表提供，必须在这里放行进 dispatchBuiltin。
    // 元素类型是框架类（Ljava/...）时整串不匹配下面的前缀，所以单独判断开头的 '['。
    if (class_name.size() > 1 && class_name.front() == '[') return true;
    // 以框架/标准库前缀判定，dex 中不会出现这些包的实现
    static constexpr std::string_view kPrefixes[] = {
        "Ljava/",     "Ljavax/",      "Lsun/",       "Ldalvik/",
        "Landroid/",  "Landroidx/",   "Lorg/json/",  "Lorg/apache/",
        "Lorg/w3c/",  "Lcom/google/", "Lokhttp3/",   "Lokio/",
        "Lkotlin/",   "Lkotlinx/",    "Lcom/squareup/",
    };

    const std::string_view name(class_name);
    for (const auto prefix : kPrefixes) {
        if (name.substr(0, prefix.size()) == prefix) return true;
    }
    return false;
}

BuiltinRegistry::BuiltinRegistry() {
    registerObjectBuiltins(*this);
    registerBigIntegerBuiltins(*this);
    registerQrCodeBuiltins(*this);
    registerSerializationBuiltins(*this);
    registerGzipBuiltins(*this);
    registerStringBuiltins(*this);
    registerListBuiltins(*this);
    registerMapBuiltins(*this);
    registerRegexBuiltins(*this);
    registerJsonBuiltins(*this);
    registerScriptBuiltins(*this);
    registerNetCryptoBuiltins(*this);
    registerAndroidContextBuiltins(*this);
    registerSpiderApiBuiltins(*this);
    registerSpiderHostBuiltins(*this);

    TVBOX_LOGD(kLogTag, "内置方法注册完成，共 %zu 项", methods_.size());
}

// ============================================================================
// 内置类实例工厂
// ============================================================================

bool createBuiltinObject(InterpreterHost& host, const std::string& class_name, Value& out) {
    if (createReader(host, class_name, out)) return true;
    if (createGzipStream(host, class_name, out)) return true;
    if (class_name == "Ljava/lang/String;") {
        out = Value::makeObject(host.heap().create<JavaString>(std::string()));
        return true;
    }
    // 字符串构建器
    if (class_name == "Ljava/lang/StringBuilder;" || class_name == "Ljava/lang/StringBuffer;") {
        out = Value::makeObject(host.newStringBuilder(std::string()));
        return true;
    }

    // 集合
    if (class_name == "Ljava/util/ArrayDeque;") {
        out = Value::makeObject(host.heap().create<JavaArrayDeque>());
        return true;
    }
    if (class_name == "Ljava/util/concurrent/CopyOnWriteArrayList;") {
        auto* list = host.newList();
        list->class_name = class_name;
        out = Value::makeObject(list);
        return true;
    }
    if (class_name == "Ljava/util/ArrayList;" || class_name == "Ljava/util/LinkedList;" ||
        class_name == "Ljava/util/Vector;" || class_name == "Ljava/util/Stack;" ||
        class_name == "Ljava/util/HashSet;" || class_name == "Ljava/util/LinkedHashSet;") {
        auto* list = host.newList();
        if (class_name == "Ljava/util/LinkedList;" || class_name == "Ljava/util/Stack;" ||
            class_name == "Ljava/util/HashSet;" ||
            class_name == "Ljava/util/LinkedHashSet;") list->class_name = class_name;
        out = Value::makeObject(list);
        return true;
    }

    if (class_name == "Ljava/util/HashMap;" || class_name == "Ljava/util/LinkedHashMap;" ||
        class_name == "Ljava/util/TreeMap;" || class_name == "Ljava/util/Hashtable;" ||
        class_name == "Ljava/util/Properties;" ||
        class_name == "Ljava/util/concurrent/ConcurrentHashMap;") {
        auto* map = host.newMap();
        map->class_name = class_name;
        map->insertion_ordered = class_name == "Ljava/util/LinkedHashMap;";
        out = Value::makeObject(map);
        return true;
    }

    // org.json
    if (class_name == "Lorg/json/JSONObject;") {
        out = Value::makeObject(host.heap().create<JavaJsonObject>());
        return true;
    }
    if (class_name == "Lorg/json/JSONArray;") {
        out = Value::makeObject(host.heap().create<JavaJsonArray>());
        return true;
    }
    if (createGsonObject(host, class_name, out)) return true;

    // 正则
    if (class_name == "Ljava/util/regex/Pattern;") {
        out = Value::makeObject(host.heap().create<JavaPattern>(std::string()));
        return true;
    }

    // javax.crypto / java.net / android.util 宿主对象
    if (createNetCryptoObject(host, class_name, out)) return true;

    return false;
}

// ============================================================================
// 统一注册入口
// ============================================================================

void registerAllBuiltins(BuiltinRegistry& registry) {
    registerAndroidContextBuiltins(registry);
    registerObjectBuiltins(registry);
    registerBigIntegerBuiltins(registry);
    registerQrCodeBuiltins(registry);
    registerSerializationBuiltins(registry);
    registerStringBuiltins(registry);
    registerListBuiltins(registry);
    registerMapBuiltins(registry);
    registerRegexBuiltins(registry);
    registerJsonBuiltins(registry);
    registerScriptBuiltins(registry);
}

} // namespace tvbox
