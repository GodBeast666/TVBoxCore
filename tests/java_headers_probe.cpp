#include <cstdio>
#include <string>

#include "http/proxy_content_range.h"
#include "dex/dex_bundle.h"
#include "interpreter/bytecode_interpreter.h"
#include "runtime/java_list.h"
#include "runtime/java_map.h"

int main() {
    using namespace tvbox;
    DexBundle bundle;
    ObjectHeap heap;
    BytecodeInterpreter host(bundle, heap);
    const std::string owner = "Lokhttp3/Headers;";
    auto* headers = host.newObject(owner);
    auto* fields = host.newMap();
    auto* values = host.newList();
    values->add(Value::makeString("one=1; Path=/"));
    values->add(Value::makeString("two=2; Path=/"));
    fields->put("set-cookie", Value::makeObject(values));
    headers->setField("toMultimap", Value::makeObject(fields));
    const auto lookup = [&](const std::string& key) {
        return host.callMethod(owner, "values", "(Ljava/lang/String;)Ljava/util/List;",
                               {Value::makeObject(headers), Value::makeString(key)});
    };
    const auto all = lookup("Set-Cookie");
    const auto missing = lookup("X-Missing");
    const auto listOwner = [](const Value& list) { return static_cast<JavaObject*>(list.asObject())->class_name; };
    const auto size = [&](const Value& list) { return host.callMethod(listOwner(list), "size", "()I", {list}).asInt(); };
    const auto get = [&](int i) {
        return host.callMethod(listOwner(all), "get", "(I)Ljava/lang/Object;", {all, Value::makeInt(i)}).asString();
    };
    if (host.callFailed() || !all.asObject() || !missing.asObject() || size(missing) != 0 || size(all) != 2 ||
        get(0) != "one=1; Path=/" || get(1) != "two=2; Path=/") {
        std::fputs("Headers.values lost header order, duplicates, case folding or empty-list semantics\n", stderr);
        return 1;
    }
    const auto response_owner = "Lokhttp3/Response;";
    auto* response = host.newObject(response_owner);
    response->setField("headers", Value::makeObject(headers));
    auto* names = host.newList();
    names->add(Value::makeString("Set-Cookie"));
    names->add(Value::makeString("SET-COOKIE"));
    names->add(Value::makeString("Content-Type"));
    headers->setField("names", Value::makeObject(names));
    const auto distinct = host.callMethod(owner, "names", "()Ljava/util/Set;", {Value::makeObject(headers)});
    if (!distinct.asObject() || host.callFailed()) {
        std::fprintf(stderr, "Headers.names did not return a Set: %s (%s)\n", host.lastError().c_str(), distinct.toString().c_str());
        return 6;
    }
    const auto it = host.callInterfaceMethod("Ljava/util/Set;", "iterator", "()Ljava/util/Iterator;", {distinct});
    const auto next = [&]() {
        return host.callInterfaceMethod("Ljava/util/Iterator;", "next", "()Ljava/lang/Object;", {it}).asString();
    };
    if (!it.asObject() || size(distinct) != 2 || next() != "Content-Type" || next() != "Set-Cookie" ||
        !host.callInterfaceMethod("Ljava/util/Set;", "contains", "(Ljava/lang/Object;)Z",
                                  {distinct, Value::makeString("set-cookie")}).asBool()) return 7;
    const auto header_or = [&](const char* key) {
        return host.callMethod(response_owner, "header", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
                               {Value::makeObject(response), Value::makeString(key), Value::makeString("fallback")});
    };
    if (header_or("SET-COOKIE").asString() != "two=2; Path=/" || header_or("X-Missing").asString() != "fallback" ||
        host.callFailed()) return 9;
    auto* empty = host.newObject(owner);
    const auto empty_names = host.callMethod(owner, "names", "()Ljava/util/Set;", {Value::makeObject(empty)});
    if (!empty_names.asObject() || size(empty_names) != 0 || host.callFailed()) return 10;
    host.callInterfaceMethod("Ljava/util/Iterator;", "remove", "()V", {it});
    if (!host.callFailed() || size(distinct) != 2) return 8;
    BytecodeInterpreter immutable_check(bundle, heap);
    immutable_check.callMethod(listOwner(all), "add", "(Ljava/lang/Object;)Z", {all, Value::makeString("unexpected")});
    if (!immutable_check.callFailed() || size(all) != 2) {
        std::fputs("Headers.values returned a mutable list\n", stderr);
        return 1;
    }
    HttpResponse ranged;
    ranged.setStatusCode(206);
    ranged.setBody("last");
    ranged.addHeader("Content-Range", "bytes 6-9/10");
    {
        ProxyContentRange scope("bytes=6-15");
        ProxyContentRange::observe(ranged);
        if (scope.match("last") != "bytes 6-9/10" || !scope.match("lost").empty()) return 2;
        ranged.addHeader("Content-Range", "bytes 6-9/20");
        ProxyContentRange::observe(ranged);
        if (scope.match("last") != "bytes 6-9/10") return 3;
        ranged.removeHeader("Content-Range");
        ranged.addHeader("Content-Range", "bytes 6-9/10");
        ranged.setBody("next");
        ProxyContentRange::observe(ranged);
        if (!scope.match("last").empty() || !scope.match("next").empty()) return 4;
    }
    for (const auto* request : {"bytes=6-", "bytes=7-9", "bytes=6-8", "bytes=6-9,12-14"}) {
        ProxyContentRange scope(request);
        ProxyContentRange::observe(ranged);
        if (!scope.match("next").empty()) return 5;
    }
    return 0;
}

