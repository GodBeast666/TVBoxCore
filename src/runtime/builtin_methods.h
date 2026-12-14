#pragma once

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "interpreter/object_heap.h"
#include "interpreter/value.h"

namespace tvbox {

inline constexpr char kSpiderApiClass[] = "Lcom/github/catvod/crawler/SpiderApi;";
inline constexpr char kSpiderDebugClass[] = "Lcom/github/catvod/crawler/SpiderDebug;";
inline constexpr char kCatVodSpiderClass[] = "Lcom/github/catvod/crawler/Spider;";
inline constexpr char kCatVodDnsClass[] = "Lcom/github/catvod/net/OkDns;";
inline constexpr char kSpiderInstanceProxyParam[] = "__tvbox_spider_proxy";
inline constexpr char kJsonNullClass[] = "Lorg/json/JSONObject$Null;";

struct JavaJsonField {
    std::string name;
    std::string key;
    std::string descriptor;
    std::string generic_signature;
};

// 解释器向内置方法暴露的能力（由 BytecodeInterpreter 实现）
class InterpreterHost {
public:
    virtual ~InterpreterHost() = default;

    // ---- 对象创建 ----
    virtual JavaObject* newObject(const std::string& class_name) = 0;
    // DEX constructors can re-enter the VM while parent objects are still being populated.
    virtual void addRoot(const Value* root) = 0;
    virtual void removeRoot(const Value* root) = 0;
    virtual JavaObject* newJsonObject(const std::string& descriptor) = 0;
    virtual JavaArray* newTypedArray(const std::string& descriptor, size_t size) = 0;
    virtual JavaList* newList() = 0;
    virtual JavaMap* newMap() = 0;
    virtual JavaArray* newArray(ValueType type, size_t size) = 0;
    virtual JavaStringBuilder* newStringBuilder(const std::string& initial) = 0;
    virtual Value internString(const Value& value) = 0;
    virtual Value classObject(const std::string& descriptor) = 0;
    virtual Value classObject(const std::string& descriptor, JavaObject* defining_loader) {
        return classObject(descriptor);
    }
    virtual Value systemClassLoader() = 0;
    virtual std::vector<Value> resourceLoaders(const Value& loader, const std::string& name) = 0;
    virtual Value openLoaderResource(const Value& loader, const std::string& name, bool local = false) = 0;
    virtual void resolveClass(const Value& klass) = 0;

    // ---- 方法调用（会自动分派到内置实现或解释执行） ----
    virtual Value callMethod(const std::string& class_name, const std::string& method_name,
                             const std::string& descriptor,
                             const std::vector<Value>& args) = 0;
    virtual Value callInterfaceMethod(const std::string& owner, const std::string& name,
                                      const std::string& descriptor, const std::vector<Value>& args) = 0;
    // Optional DEX override of a java.lang.Object virtual method; null and builtins
    // are handled by the Java object helpers.
    virtual bool callObjectOverride(const char*, const char*, const std::vector<Value>&, Value&) { return false; }
    virtual bool hasGuestCallback(JavaObject*, const char*, const char*, const char*) const { return false; }
    virtual bool callFailed() const = 0;
    virtual void closeResource(const Value& resource) = 0;
    virtual void recordEmptyHttpResponse() {}
    virtual void recordHttpStatus(long status) { (void)status; }
    virtual void recordUnpresentedChoiceDialog() {}
    virtual Value loadClass(const Value& loader, const Value& name, bool resolve) = 0;
    virtual Value findLoadedClass(const Value& loader, const Value& name) = 0;
    virtual Value findClass(const Value& loader, const Value& name) = 0;

    // ---- 异常 ----
    virtual void throwException(const std::string& class_name, const std::string& message) = 0;
    virtual bool removeEldestMapEntry(JavaMap&, const Value&) { return false; }
    virtual Value withMonitor(JavaObject* object, const std::function<Value()>& operation) = 0;
    virtual void runBlockingIo(const std::function<void()>& operation, bool /*transport*/ = false) { operation(); }
    virtual void runListenerAccept(const std::function<void()>& wait) { runBlockingIo(wait); }
    virtual Value serializedLambda(const Value&) { return {}; }
    virtual Value restoreSerializedLambda(const Value&) { return {}; }
    virtual Value application() const { return {}; }
    virtual Value spiderApi() { return {}; }
    virtual Value systemDns() { return {}; }
    virtual Value safeDns() { return systemDns(); }
    virtual Value spiderDialog(const Value& spec, const Value& callback) {
        throwException("Ljava/lang/IllegalStateException;", "Spider dialog host is unavailable");
        return {};
    }
    virtual Value defaultCharset() = 0;
    virtual Value jsonNull() = 0;
    virtual Value emptyList() = 0;
    virtual Value emptyMap() = 0;
    virtual std::vector<JavaJsonField> jsonFields(const std::string&) const { return {}; }
    virtual std::string genericSuperclass(const std::string&) const { return {}; }
    // Gson 目标类型解析：Type 参数可能是自定义 ParameterizedType/TypeToken 包装对象，
    // 没有名为 name 的字段；此时回退读取它持有的 java.lang.Class 成员。
    virtual bool jsonTargetDescriptor(const Value& type, std::string& descriptor) { return false; }

    // Byte.valueOf: java.lang.Byte caches every value, so hosts may return a shared box.
    virtual Value boxedByte(int8_t value) {
        auto* boxed = newObject("Ljava/lang/Byte;");
        boxed->setField("value", Value::makeInt(value));
        return Value::makeObject(boxed);
    }

    // ---- 底层访问 ----
    virtual ObjectHeap& heap() = 0;
};

// 原生方法处理函数：args 已包含 receiver（非静态方法时为首个元素）
using NativeHandler = std::function<Value(InterpreterHost& host,
                                          const std::vector<Value>& args,
                                          const std::string& class_name,
                                          const std::string& method_name)>;

// 内置 Java 方法注册表
//
// 查找顺序：
//   1. 精确签名 "Lcls;->name(desc)ret"
//   2. 类 + 方法名 "Lcls;->name"（忽略参数，用于容忍重载差异）
//   3. 未命中则按未实现处理，返回默认值并记录日志
class BuiltinRegistry {
public:
    static BuiltinRegistry& instance();

    void registerMethod(const std::string& signature, NativeHandler handler);
    void registerMethod(const std::string& class_name, const std::string& method_name,
                        NativeHandler handler);

    const NativeHandler* find(const std::string& class_name, const std::string& method_name,
                              const std::string& descriptor) const;

    // 是否为 JDK/Android/第三方库等"内置"类（不会在 dex 中查找实现）
    bool isBuiltinClass(const std::string& class_name) const;
private:
    const NativeHandler* findUncached(const std::string& class_name, const std::string& method_name,
                                      const std::string& descriptor) const;
public:

private:
    BuiltinRegistry();

    std::unordered_map<std::string, NativeHandler> methods_;
};

// 由 runtime 模块实现：为内置类创建宿主对象。
// 返回 false 表示该类没有特殊宿主类型，调用方应使用通用 JavaObject。
bool createBuiltinObject(InterpreterHost& host, const std::string& class_name, Value& out);

// 注册全部内置方法（由 builtin_methods.cpp 内部调用）
void registerAllBuiltins(BuiltinRegistry& registry);
void registerSerializationBuiltins(BuiltinRegistry& registry);
void registerAndroidContextBuiltins(BuiltinRegistry& registry);
Value zxingConstant(InterpreterHost& host, const std::string& owner, const std::string& name);
void registerQrCodeBuiltins(BuiltinRegistry& registry);
void registerBigIntegerBuiltins(BuiltinRegistry& registry);

} // namespace tvbox
