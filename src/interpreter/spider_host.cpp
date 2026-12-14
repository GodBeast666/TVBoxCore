#include "interpreter/bytecode_interpreter.h"

namespace tvbox {
namespace {

// Desktop CatVod ABI (analyzer-runtime/.../shims/stubs.jar). These are external
// declarations, not DEX overrides. Keep the metadata alive for cached call sites.
constexpr char kSpiderHttp[] = "Lcom/github/catvod/net/OkHttp;";
enum class Behavior { Void, Empty, Null, False, Context, Init, Search, Proxy, Client, Dns };
struct HostMember {
    MethodInfo info;
    Behavior behavior;

    HostMember(const char* name, MethodPrototype proto, Behavior action) : behavior(action) {
        info.class_name = kCatVodSpiderClass;
        info.name = name;
        info.method_idx = info.class_idx = info.proto_idx = NO_INDEX;
        info.access_flags = ACC_PUBLIC;
        info.is_static = action == Behavior::Client || action == Behavior::Dns;
        if (info.is_static) info.access_flags |= ACC_STATIC;
        info.is_direct = info.is_static || info.isConstructor();
        info.descriptor = proto.descriptor();
        info.parameter_types = std::move(proto.parameters);
        info.return_type = std::move(proto.return_type);
    }
};

const HostMember* hostMember(const std::string& name, const std::string& descriptor) {
    constexpr auto str = "Ljava/lang/String;";
    constexpr auto ctx = "Landroid/content/Context;";
    constexpr auto list = "Ljava/util/List;";
    constexpr auto map = "Ljava/util/Map;";
    constexpr auto objects = "[Ljava/lang/Object;";
    static const HostMember members[] = {
        {"<init>", {{}, "V"}, Behavior::Void},
        {"init", {{ctx}, "V"}, Behavior::Context},
        {"init", {{ctx, str}, "V"}, Behavior::Init},
        {"initApi", {{kSpiderApiClass}, "V"}, Behavior::Void},
        {"homeContent", {{"Z"}, str}, Behavior::Empty},
        {"homeVideoContent", {{}, str}, Behavior::Empty},
        {"categoryContent", {{str, str, "Z", "Ljava/util/HashMap;"}, str}, Behavior::Empty},
        {"detailContent", {{list}, str}, Behavior::Empty},
        {"searchContent", {{str, "Z"}, str}, Behavior::Empty},
        {"searchContent", {{str, "Z", str}, str}, Behavior::Search},
        {"playerContent", {{str, str, list}, str}, Behavior::Empty},
        {"liveContent", {{str}, str}, Behavior::Empty},
        {"isVideoFormat", {{str}, "Z"}, Behavior::False},
        {"manualVideoCheck", {{}, "Z"}, Behavior::False},
        {"safeDns", {{}, "Lokhttp3/Dns;"}, Behavior::Dns},
        {"client", {{}, "Lokhttp3/OkHttpClient;"}, Behavior::Client},
        {"cancelByTag", {{}, "V"}, Behavior::Void},
        {"destroy", {{}, "V"}, Behavior::Void},
        {"proxyLocal", {{map}, objects}, Behavior::Null},
        {"proxy", {{map}, objects}, Behavior::Proxy},
        {"action", {{str}, str}, Behavior::Null},
    };
    for (const auto& member : members) {
        if (member.info.name == name && member.info.descriptor == descriptor) return &member;
    }
    return nullptr;
}
} // namespace

ResolvedMethod BytecodeInterpreter::resolveSpiderMethod(const std::string& owner, const std::string& name,
                                                        const std::string& descriptor) const {
    if (auto method = dex_bundle_.findMethod(owner, name, descriptor)) return method;
    const auto* dex = dex_bundle_.findDex(owner);
    return dex ? externalSpiderMethod(*dex, owner, name, descriptor) : ResolvedMethod{};
}

ResolvedMethod BytecodeInterpreter::externalSpiderMethod(const DexFile& origin, const std::string& owner,
                                                         const std::string& name, const std::string& descriptor) const {
    if (descriptor.empty() || (name == "<init>" && owner != kCatVodSpiderClass)) return {};
    const auto* member = hostMember(name, descriptor);
    if (!member || dex_bundle_.findClass(kCatVodSpiderClass) ||
        !dex_bundle_.isAssignable(owner, kCatVodSpiderClass)) return {};
    // origin supplies loader/diagnostic context only. NO_INDEX never indexes its code table.
    return {&origin, &member->info};
}

Value BytecodeInterpreter::spiderHttpClient(JavaObject* defining_loader) {
    auto* loader = loaderForClassName(kSpiderHttp, defining_loader);
    if (execution().exception_pending) return {};
    auto& client = staticField(kSpiderHttp, "client", loader ? loader : defining_loader);
    if (client.type == ValueType::VOID || client.isNull()) {
        auto* instance = newObject("Lokhttp3/OkHttpClient;");
        instance->setField("dns", safeDns());
        client = Value::makeObject(instance);
    }
    return client;
}

Value BytecodeInterpreter::invokeSpiderBase(const MethodInfo& method, const std::vector<Value>& args,
                                           bool managed, JavaObject* defining_loader) {
    const auto* member = hostMember(method.name, method.descriptor);
    if (!member || args.size() != method.parameter_types.size() + (method.is_static ? 0 : 1)) {
        setError("Invalid Spider host invocation: " + method.name + method.descriptor);
        return {};
    }
    auto delegate = [&](const char* name, const char* descriptor, const std::vector<Value>& parameters) {
        // invokevirtual, even when the caller reached this method through invoke-super.
        const auto target = resolveSpiderMethod(classNameOf(args.front()), name, descriptor);
        if (!target || target.method->is_static || !target.method->isPublic()) {
            setError("Spider method not found: " + std::string(name) + descriptor);
            return Value();
        }
        return forwardCall(target, parameters, managed);
    };
    switch (member->behavior) {
        case Behavior::Void: return {};
        case Behavior::Empty: return Value::makeString("");
        case Behavior::Null: return Value::makeObject(nullptr);
        case Behavior::False: return Value::makeBool(false);
        case Behavior::Client:
        case Behavior::Dns: {
            const bool client = member->behavior == Behavior::Client;
            const auto target = dex_bundle_.declaredMethod(kSpiderHttp, client ? "client" : "dns", method.descriptor);
            if (target && target.method->is_static && target.method->hasCode()) return forwardCall(target, {}, managed);
            return client ? spiderHttpClient(defining_loader) : safeDns();
        }
        case Behavior::Context:
            staticField(kCatVodSpiderClass, "mContext") = args[1];
            return {};
        case Behavior::Init:
            return delegate("init", "(Landroid/content/Context;)V", {args[0], args[1]});
        case Behavior::Search:
            return delegate("searchContent", "(Ljava/lang/String;Z)Ljava/lang/String;", {args[0], args[1], args[2]});
        case Behavior::Proxy:
            return delegate("proxyLocal", "(Ljava/util/Map;)[Ljava/lang/Object;", args);
    }
    return {};
}

std::string BytecodeInterpreter::staticFieldOwner(const std::string& owner, const std::string& name,
                                                  const std::string& type) const {
    const auto declared = dex_bundle_.fieldOwner(owner, name, type, true);
    if (!declared.empty()) return declared;
    if (((name == "mContext" && type == "Landroid/content/Context;") ||
         (name == "empty" && type == "Lorg/json/JSONObject;")) &&
        !dex_bundle_.findClass(kCatVodSpiderClass) && dex_bundle_.isAssignable(owner, kCatVodSpiderClass)) {
        return kCatVodSpiderClass;
    }
    return owner;
}
} // namespace tvbox
