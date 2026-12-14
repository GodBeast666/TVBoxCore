#include "runtime/builtin_methods.h"
#include "runtime/java_string.h"
#include "utils/string_utils.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace tvbox {
namespace {
// Windows JsRT is optional. Resolve its C ABI from System32 only; the DLL can
// still load on systems without Chakra. No browser, COM or filesystem objects.
using Ref = void*;
using Native = Ref (WINAPI*)(Ref, bool, Ref*, unsigned short, void*);
struct Jsrt {
    HMODULE module = LoadLibraryExW(L"Chakra.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    template<class T> T load(const char* name) const {
        return module ? reinterpret_cast<T>(GetProcAddress(module, name)) : nullptr;
    }
#define JS_API(name, ...) using name##Fn = int (WINAPI*)(__VA_ARGS__); name##Fn name = load<name##Fn>("Js" #name)
    JS_API(CreateRuntime, unsigned, void*, Ref*);
    JS_API(SetRuntimeMemoryLimit, Ref, size_t);
    JS_API(DisableRuntimeExecution, Ref);
    JS_API(DisposeRuntime, Ref);
    JS_API(CreateContext, Ref, Ref*);
    JS_API(GetCurrentContext, Ref*);
    JS_API(SetCurrentContext, Ref);
    JS_API(AddRef, Ref, unsigned*);
    JS_API(Release, Ref, unsigned*);
    JS_API(GetGlobalObject, Ref*);
    JS_API(GetPropertyIdFromName, const wchar_t*, Ref*);
    JS_API(SetProperty, Ref, Ref, Ref, bool);
    JS_API(CreateFunction, Native, void*, Ref*);
    JS_API(PointerToString, const wchar_t*, size_t, Ref*);
    JS_API(ConvertValueToString, Ref, Ref*);
    JS_API(StringToPointer, Ref, const wchar_t**, size_t*);
    JS_API(RunScript, const wchar_t*, uintptr_t, const wchar_t*, Ref*);
    JS_API(GetAndClearException, Ref*);
#undef JS_API
    bool ready() const {
        return CreateRuntime && SetRuntimeMemoryLimit && DisableRuntimeExecution && DisposeRuntime &&
            CreateContext && GetCurrentContext && SetCurrentContext && AddRef && Release &&
            GetGlobalObject && GetPropertyIdFromName && SetProperty && CreateFunction &&
            PointerToString && ConvertValueToString && StringToPointer && RunScript && GetAndClearException;
    }
};
const Jsrt& js() { static const Jsrt api; return api; }
struct ScriptError {};
void check(int error) { if (error) throw ScriptError{}; }
constexpr auto contextType = "Lorg/mozilla/javascript/Context;";
constexpr auto scopeType = "Lorg/mozilla/javascript/ScriptableObject;";
constexpr auto slot = "<rhino-context>";
constexpr auto callSignature = "(Lorg/mozilla/javascript/Context;Lorg/mozilla/javascript/Scriptable;"
                               "Lorg/mozilla/javascript/Scriptable;[Ljava/lang/Object;)Ljava/lang/Object;";

std::wstring wide(const std::string& text) {
    if (text.size() > 1024 * 1024) throw ScriptError{};
    const auto units = str::utf8ToUtf16(text);
    return {units.begin(), units.end()};
}
std::string stringify(Ref value) {
    Ref str = nullptr;
    check(js().ConvertValueToString(value, &str));
    const wchar_t* ptr = nullptr;
    size_t size = 0;
    check(js().StringToPointer(str, &ptr, &size));
    if (size > 1024 * 1024) throw ScriptError{};
    return str::utf16ToUtf8(std::u16string(ptr, ptr + size));
}
Ref stringRef(const std::string& text) {
    Ref value = nullptr;
    const auto units = wide(text);
    check(js().PointerToString(units.data(), units.size(), &value));
    return value;
}

struct Binding {
    InterpreterHost* host;
    Value context, scope, function;
    unsigned calls = 0;
    bool active = false;
};

// Only explicitly supplied guest functions can be called. Keep arguments and
// results textual, with no raw guest pointer exposed to the script.
Ref WINAPI callback(Ref, bool construct, Ref* args, unsigned short count, void* data) {
    auto& binding = *static_cast<Binding*>(data);
    auto& host = *binding.host;
    if (construct || binding.active || count > 33 || ++binding.calls > 1024 || host.callFailed()) return nullptr;
    binding.active = true;
    struct Reset { bool& flag; ~Reset() { flag = false; } } reset{binding.active};
    try {
        std::vector<Value> strings;
        for (unsigned i = 1; i < count; ++i) strings.push_back(Value::makeString(stringify(args[i])));
        auto* array = host.newTypedArray("[Ljava/lang/Object;", strings.size());
        if (!array) return nullptr;
        for (size_t i = 0; i < strings.size(); ++i) array->set(i, strings[i]);
        auto* target = static_cast<JavaObject*>(binding.function.asObject());
        auto result = host.callMethod(target->class_name, "call", callSignature,
            {binding.function, binding.context, binding.scope, binding.scope, Value::makeArray(array)});
        if (host.callFailed()) return nullptr;
        return stringRef(javaStringOf(result));
    } catch (...) { return nullptr; }
}

struct Scope final : JavaObject {
    Ref runtime = nullptr, context = nullptr;
    std::deque<Binding> bindings;
    uintptr_t sequence = 0;
    bool running = false;
    Scope() : JavaObject(scopeType) {}
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        for (const auto& item : bindings) {
            tracer.visit(item.function);
            tracer.visit(item.scope);
            tracer.visit(item.context);
        }
        return true;
    }
    void open() {
        if (!js().ready()) throw ScriptError{};
        // AllowScriptInterrupt | DisableNativeCodeGeneration
        check(js().CreateRuntime(0x2 | 0x8, nullptr, &runtime));
        check(js().SetRuntimeMemoryLimit(runtime, 32u << 20));
        Ref created = nullptr;
        check(js().CreateContext(runtime, &created));
        check(js().AddRef(created, nullptr));
        context = created;
    }
    void close() {
        if (context) js().Release(context, nullptr);
        if (runtime) js().DisposeRuntime(runtime);
        context = runtime = nullptr;
        bindings.clear();
    }
    ~Scope() override { close(); }
};

// User code can also run inside setters and conversion to string.
struct Execution {
    Scope& scope;
    Ref previous = nullptr;
    std::mutex mutex;
    std::condition_variable signal;
    bool finished = false;
    std::thread timer;
    explicit Execution(Scope& scope) : scope(scope) {
        if (scope.running || !scope.context) throw ScriptError{};
        check(js().GetCurrentContext(&previous));
        check(js().SetCurrentContext(scope.context));
        scope.running = true;
        try {
            timer = std::thread([this] {
                std::unique_lock<std::mutex> lock(mutex);
                if (!signal.wait_for(lock, std::chrono::milliseconds(1500), [this] { return finished; }))
                    js().DisableRuntimeExecution(this->scope.runtime);
            });
        } catch (...) {
            scope.running = false;
            js().SetCurrentContext(previous);
            throw;
        }
    }
    ~Execution() {
        { std::lock_guard<std::mutex> lock(mutex); finished = true; }
        signal.notify_one();
        timer.join();
        Ref ignored = nullptr;
        js().GetAndClearException(&ignored);
        js().SetCurrentContext(previous);
        scope.running = false;
    }
};

struct Context final : JavaObject {
    unsigned depth = 1;
    std::vector<Scope*> scopes;
    Context() : JavaObject(contextType) {}
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        for (auto* scope : scopes) tracer.visit(scope);
        return true;
    }
};

Value dispatch(InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& method) {
    try {
        if (method == "toString" && args.size() == 1) return Value::makeString(javaStringOf(args[0]));
        auto* thread = static_cast<JavaObject*>(host.callMethod("Ljava/lang/Thread;", "currentThread",
                                                               "()Ljava/lang/Thread;", {}).asObject());
        if (!thread) throw ScriptError{};
        auto current = thread->getField(slot);
        auto* cx = dynamic_cast<Context*>(static_cast<JavaObject*>(current.asObject()));
        if (method == "enter") {
            if (cx) ++cx->depth;
            else {
                cx = host.heap().create<Context>();
                if (!cx) throw ScriptError{};
                current = Value::makeObject(cx);
                thread->setField(slot, current);
            }
            return current;
        }
        if (!cx) throw ScriptError{};
        if (method == "exit") {
            for (const auto* scope : cx->scopes) if (scope->running && cx->depth == 1) throw ScriptError{};
            if (--cx->depth == 0) {
                for (auto* scope : cx->scopes) scope->close();
                cx->scopes.clear();
                thread->setField(slot, Value::makeObject(nullptr));
            }
            return {};
        }
        const bool put = method == "putProperty";
        if (args.empty() || (!put && args.front().asObject() != cx)) throw ScriptError{};
        if (method == "setOptimizationLevel") return {};
        if (method == "initStandardObjects") {
            if (cx->scopes.size() >= 4) throw ScriptError{};
            auto* scope = host.heap().create<Scope>();
            if (!scope) throw ScriptError{};
            scope->open();
            cx->scopes.push_back(scope);
            return Value::makeObject(scope);
        }
        if (args.size() < 3) throw ScriptError{};
        auto* scope = dynamic_cast<Scope*>(static_cast<JavaObject*>(args[put ? 0 : 1].asObject()));
        if (!scope || std::find(cx->scopes.begin(), cx->scopes.end(), scope) == cx->scopes.end())
            throw ScriptError{};
        Execution execution(*scope);
        if (put) {
            const auto name = wide(javaStringOf(args[1]));
            if (name.size() > 1024 || name.find(L'\0') != std::wstring::npos) throw ScriptError{};
            Ref global = nullptr, key = nullptr, value = nullptr;
            check(js().GetGlobalObject(&global));
            check(js().GetPropertyIdFromName(name.c_str(), &key));
            if (args[2].asObject() && !dynamic_cast<JavaString*>(static_cast<JavaObject*>(args[2].asObject()))) {
                auto* target = static_cast<JavaObject*>(args[2].asObject());
                if (scope->bindings.size() >= 64 ||
                    !(host.hasGuestCallback(target, "Lorg/mozilla/javascript/BaseFunction;", "call", callSignature) ||
                      host.hasGuestCallback(target, "Lorg/mozilla/javascript/Function;", "call", callSignature)))
                    throw ScriptError{};

                scope->bindings.push_back({&host, current, args[0], args[2]});
                check(js().CreateFunction(callback, &scope->bindings.back(), &value));
            } else value = stringRef(javaStringOf(args[2]));
            check(js().SetProperty(global, key, value, true));
            return {};
        }
        const auto script = wide(javaStringOf(args[2]));
        if (script.find(L'\0') != std::wstring::npos) throw ScriptError{};
        Ref result = nullptr;
        check(js().RunScript(script.c_str(), ++scope->sequence, L"guest.js", &result));
        return Value::makeString(stringify(result));
    } catch (...) {
        if (!host.callFailed()) host.throwException("Ljava/lang/RuntimeException;", "JavaScript execution failed");
        return {};
    }
}
} // namespace

void registerScriptBuiltins(BuiltinRegistry& registry) {
    const std::string context = std::string(contextType) + "->";
    for (auto* signature : {"enter()Lorg/mozilla/javascript/Context;", "exit()V", "setOptimizationLevel(I)V",
                            "initStandardObjects()Lorg/mozilla/javascript/ScriptableObject;",
                            "toString(Ljava/lang/Object;)Ljava/lang/String;",
                            "evaluateString(Lorg/mozilla/javascript/Scriptable;Ljava/lang/String;"
                            "Ljava/lang/String;ILjava/lang/Object;)Ljava/lang/Object;"})
        registry.registerMethod(context + signature, dispatch);
    registry.registerMethod(std::string(scopeType) + "->putProperty(Lorg/mozilla/javascript/Scriptable;"
                            "Ljava/lang/String;Ljava/lang/Object;)V", dispatch);
    registry.registerMethod("Lorg/mozilla/javascript/BaseFunction;-><init>()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
}
} // namespace tvbox
#else
namespace tvbox { void registerScriptBuiltins(BuiltinRegistry&) {} }
#endif
