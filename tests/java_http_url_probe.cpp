#ifdef _WIN32
#include "java_server_socket_contract.h"
#endif
#include <cstdio>
#include <string>

#include "core/engine.h"
#include "dex/dex_bundle.h"
#include "interpreter/bytecode_interpreter.h"
#include "runtime/java_string.h"

namespace {
using namespace tvbox;

// Stand in for the transport only; builder, chains and interceptor dispatch are real.
class InterceptorProbeHost : public BytecodeInterpreter {
public:
    using BytecodeInterpreter::BytecodeInterpreter;
    int requests = 0;
    Value callMethod(const std::string& owner, const std::string& name, const std::string& descriptor,
                     const std::vector<Value>& args) override {
        if (owner == "Lokhttp3/Call;" && name == "execute" && !args.empty()) {
            auto* call = static_cast<JavaObject*>(args[0].asObject());
            if (call->getField("interceptorsActive").asBool()) {
                ++requests;
                return Value::makeObject(newObject("Lokhttp3/Response;"));
            }
        }
        return BytecodeInterpreter::callMethod(owner, name, descriptor, args);
    }
};

bool interceptorContract(DexBundle& bundle, ObjectHeap& heap) {
    const std::string chain = "Lokhttp3/Interceptor$Chain;";
    BuiltinRegistry::instance().registerMethod("Lprobe/Interceptor;", "intercept",
        [chain](InterpreterHost& h, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto request = h.callMethod(chain, "request", "()Lokhttp3/Request;", {args[1]});
            if (!request.asObject() || h.callFailed()) return Value();
            const auto* interceptor = static_cast<JavaObject*>(args[0].asObject());
            const auto calls = interceptor->getField("calls").asInt();
            Value response;
            for (int i = 0; i < calls; ++i) {
                response = h.callMethod(chain, "proceed", "(Lokhttp3/Request;)Lokhttp3/Response;",
                                        {args[1], request});
                if (h.callFailed()) return Value();
                if (i + 1 < calls) h.callMethod("Lokhttp3/Response;", "close", "()V", {response});
            }
            return calls ? response : Value::makeObject(h.newObject("Lokhttp3/Response;"));
        });
    for (const int calls : {2, 1, 0}) {
        for (const bool network : {false, true}) {
            InterceptorProbeHost vm(bundle, heap);
            const std::string builder = "Lokhttp3/OkHttpClient$Builder;";
            const auto builder_value = Value::makeObject(vm.newObject(builder));
            auto* interceptor = vm.newObject("Lprobe/Interceptor;");
            interceptor->setField("calls", Value::makeInt(calls));
            vm.callMethod(builder, network ? "addNetworkInterceptor" : "addInterceptor",
                          "(Lokhttp3/Interceptor;)" + builder, {builder_value, Value::makeObject(interceptor)});
            const auto client = vm.callMethod(builder, "build", "()Lokhttp3/OkHttpClient;", {builder_value});
            const auto request = Value::makeObject(vm.newObject("Lokhttp3/Request;"));
            const auto call = vm.callMethod("Lokhttp3/OkHttpClient;", "newCall", "(Lokhttp3/Request;)Lokhttp3/Call;",
                                            {client, request});
            if (vm.callFailed() || !call.asObject()) return false;
            const auto result = vm.callMethod("Lokhttp3/Call;", "execute", "()Lokhttp3/Response;", {call});
            const bool rejected = network && calls != 1;
            if (vm.callFailed() != rejected || (result.asObject() != nullptr) == rejected ||
                vm.requests != (network && calls == 2 ? 1 : calls)) {
                std::fprintf(stderr, "Interceptor contract: network=%d calls=%d requests=%d error=%s\n",
                             network, calls, vm.requests, vm.lastError().c_str());
                return false;
            }
        }
    }
    return true;
}
bool proxyProbeContract(DexBundle& bundle, ObjectHeap& heap) {
    Engine engine;
    engine.setOption("local_proxy_host", "127.0.0.1");
    engine.setOption("local_proxy_port", "20000");
    engine.setOption("local_proxy_probe_ports", "9978,8964");
    const auto probe = [&](const char* endpoint, bool expected, const char* method = "GET") {
        BytecodeInterpreter host(bundle, heap);
        const std::string client_class = "Lokhttp3/OkHttpClient;";
        auto* request = host.newObject("Lokhttp3/Request;");
        request->setField("url", Value::makeString(endpoint));
        request->setField("method", Value::makeString(method));
        const auto client = Value::makeObject(host.newObject(client_class));
        const auto call = host.callMethod(client_class, "newCall", "(Lokhttp3/Request;)Lokhttp3/Call;",
                                          {client, Value::makeObject(request)});
        const auto response = host.callMethod("Lokhttp3/Call;", "execute", "()Lokhttp3/Response;", {call});
        if (!expected) return host.callFailed() && !response.asObject();
        if (host.callFailed() || !response.asObject()) return false;
        const auto status = host.callMethod("Lokhttp3/Response;", "code", "()I", {response});
        const auto body = host.callMethod("Lokhttp3/Response;", "body", "()Lokhttp3/ResponseBody;", {response});
        return status.asInt() == 200 &&
               host.callMethod("Lokhttp3/ResponseBody;", "string", "()Ljava/lang/String;", {body}).asString() == "ok" &&
               !host.callFailed();
    };
    const bool aliases = probe("http://localhost:9978/proxy?do=ck", true) &&
        probe("http://127.0.0.1:8964/proxy?do=ck", true) &&
        probe("http://127.0.0.1:8965/proxy?do=ck", false) &&
        probe("http://127.0.0.1:8964/proxy?do=other", false) &&
        probe("http://127.0.0.1:8964/proxy?do=ck", false, "HEAD");
    engine.setOption("local_proxy_probe_port", "9978");
    return aliases && probe("http://127.0.0.1:8964/proxy?do=ck", false) &&
           probe("http://127.0.0.1:9978/proxy?do=ck", true);
}
} // namespace

int main() {
    using namespace tvbox;
    DexBundle bundle;
    ObjectHeap heap;
    BytecodeInterpreter host(bundle, heap);
    const std::string urlClass = "Lokhttp3/HttpUrl;";
    const std::string requestClass = "Lokhttp3/Request;";
    const std::string builderClass = "Lokhttp3/Request$Builder;";
    const auto get = [&](const char* text) {
        return host.callMethod(urlClass, "get", "(Ljava/lang/String;)" + urlClass,
                               {Value::makeString(text)});
    };
    const auto https = get("https://example.invalid:8443/a b?q=one%20two");
    const auto http = get("http://[::1]:8080/path");
    const auto read = [&](const Value& value, const std::string& method) {
        return host.callMethod(urlClass, method, "()Ljava/lang/String;", {value}).asString();
    };
    const auto tls = [&](const Value& value) {
        return host.callMethod(urlClass, "isHttps", "()Z", {value}).asBool();
    };
    const std::string canonical = "https://example.invalid:8443/a%20b?q=one%20two";
    if (host.callFailed() || !https.asObject() || !http.asObject() || !tls(https) || tls(http) ||
        read(https, "host") != "example.invalid" || read(http, "host") != "::1" ||
        read(https, "scheme") != "https" || read(https, "toString") != canonical ||
        javaStringOf(https) != canonical) {
        std::fputs("HttpUrl metadata or string conversion differs\n", stderr);
        return 1;
    }
    const auto port = [&](const Value& value) {
        return host.callMethod(urlClass, "port", "()I", {value}).asInt();
    };
    if (port(https) != 8443 || port(http) != 8080 ||
        port(get("http://example.invalid/path")) != 80 ||
        port(get("https://user:password@[::1]/path")) != 443 || host.callFailed()) {
        std::fputs("HttpUrl.port lost explicit, default or IPv6 authority semantics\n", stderr);
        return 8;
    }
    {
        const auto source = get("https://example.invalid/a+b//c%2Fd/?%71=a+b&q=b%2Bc&empty=&flag#top?ignored");
        const auto query = [&](const Value& value, const std::string& key) {
            return host.callMethod(urlClass, "queryParameter", "(Ljava/lang/String;)Ljava/lang/String;", {value, Value::makeString(key)});
        };
        const auto item = [&](const Value& list, int index) {
            return host.callInterfaceMethod("Ljava/util/List;", "get", "(I)Ljava/lang/Object;", {list, Value::makeInt(index)});
        };
        const auto segments = host.callMethod(urlClass, "pathSegments", "()Ljava/util/List;", {source});
        const auto values = host.callMethod(urlClass, "queryParameterValues", "(Ljava/lang/String;)Ljava/util/List;",
                                            {source, Value::makeString("q")});
        if (query(source, "q").asString() != "a b" || item(values, 1).asString() != "b+c" ||
            !query(source, "flag").isNull() || query(source, "empty").isNull() || !query(source, "ignored").isNull() ||
            item(segments, 0).asString() != "a+b" || item(segments, 1).asString() != "" ||
            item(segments, 2).asString() != "c/d" || item(segments, 3).asString() != "" || host.callFailed()) return 41;
        const std::string urlBuilder = "Lokhttp3/HttpUrl$Builder;";
        const auto copy = host.callMethod(urlClass, "newBuilder", "()" + urlBuilder, {source});
        const auto set = host.callMethod(urlBuilder, "setQueryParameter", "(Ljava/lang/String;Ljava/lang/String;)" + urlBuilder,
                                         {copy, Value::makeString("q"), Value::makeString("+&=")});
        host.callMethod(urlBuilder, "removeAllQueryParameters", "(Ljava/lang/String;)" + urlBuilder, {set, Value::makeString("empty")});
        host.callMethod(urlBuilder, "addQueryParameter", "(Ljava/lang/String;Ljava/lang/String;)" + urlBuilder,
                        {copy, Value::makeString("z"), Value::makeObject(nullptr)});
        const auto append = [&](const char* part, bool encoded = false) {
            host.callMethod(urlBuilder, encoded ? "addEncodedPathSegment" : "addPathSegment",
                            "(Ljava/lang/String;)" + urlBuilder, {copy, Value::makeString(part)});
        };
        append("drop");
        append("%2e.", true);
        append("x+y /?%#");
        append("%2F", true);
        const auto changed = host.callMethod(urlBuilder, "build", "()" + urlClass, {copy});
        if (read(changed, "encodedPath") != read(source, "encodedPath") + "x+y%20%2F%3F%25%23/%2F") return 43;
        if (query(changed, "q").asString() != "+&=" || read(changed, "encodedQuery") != "flag&q=%2B%26%3D&z" ||
            read(changed, "fragment") != "top?ignored" || query(source, "q").asString() != "a b" ||
            read(get("https://example.invalid"), "encodedPath") != "/" || host.callFailed()) return 42;
    }
    {
        const std::string url = "Ljava/net/URL;", socket = "Ljava/net/InetSocketAddress;", proxy = "Ljava/net/Proxy;";
        const auto target = Value::makeObject(host.newObject(url));
        host.callMethod(url, "<init>", "(Ljava/lang/String;)V", {target, Value::makeString("https://example.invalid/")});
        const auto part = [&](const char* name) {
            return host.callMethod(url, name, "()Ljava/lang/String;", {target});
        };
        if (!part("getQuery").isNull() || !part("getRef").isNull() || part("getFile").asString() != "/" ||
            host.callMethod(url, "getPort", "()I", {target}).asInt() != -1) return 45;
        const auto linked = Value::makeObject(host.newObject(url));
        host.callMethod(url, "<init>", "(Ljava/lang/String;)V",
                        {linked, Value::makeString("https://[::1]:8443?q=+%20/abc#ref?x")});
        const auto linkedPart = [&](const char* name) {
            return host.callMethod(url, name, "()Ljava/lang/String;", {linked});
        };
        if (linkedPart("getPath").isNull() || !linkedPart("getPath").asString().empty() ||
            linkedPart("getFile").asString() != "?q=+%20/abc" || linkedPart("getQuery").asString() != "q=+%20/abc" ||
            linkedPart("getRef").asString() != "ref?x" || host.callMethod(url, "getPort", "()I", {linked}).asInt() != 8443 ||
            host.callFailed()) return 46;
        const auto addr = host.callMethod(socket, "createUnresolved", "(Ljava/lang/String;I)" + socket,
                                          {Value::makeString("proxy.invalid"), Value::makeInt(8080)});
        auto* type = host.newObject("Ljava/net/Proxy$Type;");
        type->setField("name", Value::makeString("HTTP"));
        const auto choice = Value::makeObject(host.newObject(proxy));
        host.callMethod(proxy, "<init>", "(Ljava/net/Proxy$Type;Ljava/net/SocketAddress;)V", {choice, Value::makeObject(type), addr});
        const auto conn = host.callMethod(url, "openConnection", "(Ljava/net/Proxy;)Ljava/net/URLConnection;", {target, choice});
        if (host.callFailed() || !conn.asObject() || static_cast<JavaObject*>(conn.asObject())->getField("httpProxy").asString() != "proxy.invalid:8080") return 44;
    }
    const std::string idn = "Ljava/net/IDN;";
    const auto ascii = [&](const char* name) {
        return host.callMethod(idn, "toASCII", "(Ljava/lang/String;)Ljava/lang/String;", {Value::makeString(name)});
    };
    if (ascii("Movie.Example.").asString() != "Movie.Example." || ascii("local_name").asString() != "local_name" ||
        ascii(".").asString() != "." || host.callFailed()) return 9;
#ifdef _WIN32
    if (ascii(u8"b\u00fccher\u3002example.").asString() != "xn--bcher-kva.example." || host.callFailed()) return 10;
#endif
    BytecodeInterpreter strict_dns(bundle, heap);
    strict_dns.callMethod(idn, "toASCII", "(Ljava/lang/String;I)Ljava/lang/String;",
                          {Value::makeString("local_name"), Value::makeInt(2)});
    if (!strict_dns.callFailed()) return 11;
    const auto builder = Value::makeObject(host.newObject(builderClass));
    host.callMethod(builderClass, "<init>", "()V", {builder});
    host.callMethod(builderClass, "url", "(" + urlClass + ")" + builderClass, {builder, https});
    const auto request = host.callMethod(builderClass, "build", "()" + requestClass, {builder});
    const auto roundTrip = host.callMethod(requestClass, "url", "()" + urlClass, {request});
    if (host.callFailed() || roundTrip.asObject() != https.asObject() || javaStringOf(roundTrip) != canonical) {
        std::fputs("Request.Builder.url(HttpUrl) lost the URL object or target\n", stderr);
        return 1;
    }
    const auto invalid = host.callMethod(urlClass, "parse", "(Ljava/lang/String;)" + urlClass,
                                         {Value::makeString("not-a-url")});
    if (invalid.asObject() || host.callFailed()) return 1;
    const std::string uriClass = "Ljava/net/URI;";
    const std::string uriFactory = "(Ljava/lang/String;)" + uriClass;
    const auto uri = host.callMethod(uriClass, "create", uriFactory, {Value::makeString(canonical)});
    if (!uri.asObject() || host.callFailed() ||
        host.callMethod(uriClass, "getRawQuery", "()Ljava/lang/String;", {uri}).asString() != "q=one%20two" ||
        host.callMethod(uriClass, "toString", "()Ljava/lang/String;", {uri}).asString() != canonical) return 2;
    const auto uriPath = [&](const Value& object, const std::string& method) {
        return host.callMethod(uriClass, method, "()Ljava/lang/String;", {object});
    };
    const auto encoded = host.callMethod(uriClass, "create", uriFactory,
        {Value::makeString("https://example.invalid/a+b%2Fc?query#fragment")});
    const auto opaque = host.callMethod(uriClass, "create", uriFactory,
        {Value::makeString("mailto:user@example.invalid")});
    const auto authority = host.callMethod(uriClass, "create", uriFactory,
        {Value::makeString("//example.invalid?q")});
    const auto emptyPath = uriPath(authority, "getPath");
    if (uriPath(uri, "getRawPath").asString() != "/a%20b" || uriPath(uri, "getPath").asString() != "/a b" ||
        uriPath(encoded, "getPath").asString() != "/a+b/c" || !uriPath(opaque, "getPath").isNull() ||
        emptyPath.type != ValueType::STRING || !emptyPath.stringValue().empty() || host.callFailed()) return 4;
    const auto base = host.callMethod(uriClass, "create", uriFactory,
        {Value::makeString("https://example.invalid/a/b.m3u8?old#frag")});
    // Expected values recorded with java.net.URI.resolve on the reference JVM.
    const struct { const char* reference; const char* expected; } references[] = {
        {"../c%2Fd.ts?x=%23#f", "https://example.invalid/c%2Fd.ts?x=%23#f"},
        {"?new", "https://example.invalid/a/?new"},
        {"", "https://example.invalid/a/"},
        {"#new", "https://example.invalid/a/b.m3u8?old#new"},
        {"//other.invalid/x/../y", "https://other.invalid/x/../y"},
        {"/x/../y", "https://example.invalid/x/../y"},
        {"http://other.invalid/a", "http://other.invalid/a"},
    };
    for (const auto& [text, expected] : references) {
        const auto input = Value::makeString(text);
        const auto parsed = host.callMethod(uriClass, "create", uriFactory, {input});
        const auto from_string = host.callMethod(uriClass, "resolve", uriFactory, {base, input});
        const auto from_uri = host.callMethod(uriClass, "resolve", "(" + uriClass + ")" + uriClass,
                                             {base, parsed});
        if (host.callFailed() || uriPath(from_string, "toString").asString() != expected ||
            uriPath(from_uri, "toString").asString() != expected) {
            std::fprintf(stderr, "URI.resolve differs for reference '%s'\n", text);
            return 5;
        }
    }
    const auto opaque_resolution = host.callMethod(uriClass, "resolve", uriFactory,
        {opaque, Value::makeString("#new")});
    if (host.callFailed() || uriPath(opaque_resolution, "toString").asString() != "#new") return 6;
    const std::string android_uri = "Landroid/net/Uri;";
    const std::string one = "(Ljava/lang/String;)Ljava/lang/String;";
    const std::string two = "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;";
    auto encode = [&](const std::string& value) {
        return host.callMethod(android_uri, "encode", one, {Value::makeString(value)}).asString();
    };
    if (encode("x=1&y=+ /中文!") != "x%3D1%26y%3D%2B%20%2F%E4%B8%AD%E6%96%87!") return 81;
    if (encode("_-!.~'()*") != "_-!.~'()*" || encode("%20") != "%2520") return 82;
    if (host.callMethod(android_uri, "encode", two,
        {Value::makeString("%2F/中+ 文"), Value::makeString("%/中")}).asString() != "%2F/中%2B%20%E6%96%87") return 83;
    if (host.callMethod(android_uri, "decode", one,
        {Value::makeString("+%2B%20%E4%B8%AD")}).asString() != "++ 中") return 84;
    for (const char* method : {"encode", "decode"}) {
        if (!host.callMethod(android_uri, method, one, {Value::makeObject(nullptr)}).isNull()) return 85;
    }
    if (host.callFailed()) return 86;
    const std::string builder_type = "Landroid/net/Uri$Builder;";
    const auto android_builder = Value::makeObject(host.newObject(builder_type));
    host.callMethod(builder_type, "<init>", "()V", {android_builder});
    host.callMethod(builder_type, "appendQueryParameter", "(Ljava/lang/String;Ljava/lang/String;)" + builder_type,
                    {android_builder, Value::makeString("a+b"), Value::makeString("x y&z=中")});
    const auto android_built = host.callMethod(builder_type, "build", "()" + android_uri, {android_builder});
    const auto android_param = host.callMethod(android_uri, "getQueryParameter", one, {android_built, Value::makeString("a+b")});
    if (host.callFailed() || android_param.asString() != "x y&z=中") return 87;
    const struct { const char* input; const char* expected; } android_hosts[] = {
        {"https://user:pass@Example.invalid:8080/path", "Example.invalid"},
        {"//[2001:db8::1]:80/path", "[2001:db8::1]"},
        {"https://a%2Bb.invalid?q", "a+b.invalid"},
        {"https://example.invalid\\path", "example.invalid"},
        {"file:///path", ""},
        {"mailto:user@example.invalid", nullptr},
        {"relative/path?x=y:z", nullptr},
    };
    for (const auto& [input, expected] : android_hosts) {
        const auto parsed = host.callMethod(android_uri, "parse", "(Ljava/lang/String;)" + android_uri,
                                            {Value::makeString(input)});
        const auto actual = host.callMethod(android_uri, "getHost", "()Ljava/lang/String;", {parsed});
        if (host.callFailed() || (expected ? actual.type != ValueType::STRING || actual.asString() != expected
                                          : !actual.isNull())) return 11;
    }
    const std::string response_class = "Lokhttp3/Response;";
    const auto response = Value::makeObject(host.newObject(response_class));
    for (const auto& [status, expected] : {std::pair{200, false}, std::pair{300, true},
        std::pair{301, true}, std::pair{302, true}, std::pair{303, true}, std::pair{304, false},
        std::pair{305, false}, std::pair{307, true}, std::pair{308, true}}) {
        static_cast<JavaObject*>(response.asObject())->setField("code", Value::makeInt(status));
        if (host.callMethod(response_class, "isRedirect", "()Z", {response}).asBool() != expected ||
            host.callFailed()) return 7;
    }
    BytecodeInterpreter invalid_uri_host(bundle, heap);
    const auto bad_uri = invalid_uri_host.callMethod(uriClass, "create", uriFactory, {Value::makeString("bad%2z")});
    if (bad_uri.asObject() || !invalid_uri_host.callFailed()) return 3;
    for (const auto& [subtype, base] : {
        std::pair{"Ljava/io/StringReader;", "Ljava/io/Reader;"},
        std::pair{"Ljavax/net/ssl/X509TrustManager;", "Ljavax/net/ssl/TrustManager;"},
        std::pair{"Ljava/net/InetSocketAddress;", "Ljava/net/SocketAddress;"},
        std::pair{"Ljavax/net/ssl/SSLSocketFactory;", "Ljavax/net/SocketFactory;"},
        std::pair{"Ljavax/net/ssl/SSLSocket;", "Ljava/net/Socket;"},
    }) {
        if (!bundle.isAssignable(subtype, base) || bundle.isAssignable(base, subtype)) return 9;
    }
    const std::string linked_list_type = "Ljava/util/LinkedList;";
    Value allocated_list;
    if (!createBuiltinObject(host, linked_list_type, allocated_list)) return 10;
    const auto* linked_list = static_cast<JavaObject*>(allocated_list.asObject());
    if (!linked_list || linked_list->class_name != linked_list_type ||
        dynamic_cast<const JavaList*>(linked_list) == nullptr) return 10;
#ifdef _WIN32
    if (!serverSocketContract(bundle, heap)) return 8;
#else
    const std::string server_class = "Ljava/net/ServerSocket;";
    for (const bool constructor : {true, false}) {
        BytecodeInterpreter socket_host(bundle, heap);
        const auto socket = Value::makeObject(socket_host.newObject(server_class));
        if (constructor) {
            socket_host.callMethod(server_class, "<init>", "(I)V", {socket, Value::makeInt(0)});
        } else {
            const auto address = Value::makeObject(socket_host.newObject("Ljava/net/InetSocketAddress;"));
            socket_host.callMethod(server_class, "bind", "(Ljava/net/SocketAddress;)V", {socket, address});
        }
        if (!socket_host.callFailed()) return 8;
    }
#endif
    if (!interceptorContract(bundle, heap)) return 11;
    if (!proxyProbeContract(bundle, heap)) return 12;
    return 0;
}
