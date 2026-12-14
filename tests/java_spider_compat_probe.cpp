#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <thread>
#include <string>

#include "dex/dex_bundle.h"
#include "http/http_client.h"
#include "exception_probe_host.h"
#include "runtime/java_json.h"
#include "runtime/java_object.h"
#include "runtime/java_string.h"
#include "utils/string_utils.h"

int main(int argc, char** argv) {
    using namespace tvbox;
    auto html = NativeHtmlTree::parse(R"HTML(<script>  const data = {"title":"A & B < C"};  </script>
        <div id="fixture"><b>x</b> &amp; y</div>)HTML", "");
    if (!html) return 1;
    const auto scripts = html->select(html->root(), "script");
    const auto contents = html->select(html->root(), "#fixture");
    if (scripts.size() != 1 || contents.size() != 1 ||
        html->innerHtml(scripts.front()) != R"HTML(const data = {"title":"A & B < C"};)HTML" ||
        html->innerHtml(contents.front()) != "<b>x</b> &amp; y") {
        std::fputs("Native HTML did not preserve script data and serialize child markup\n", stderr);
        return 1;
    }

    DexBundle bundle;
    ObjectHeap heap;
    BytecodeInterpreter host(bundle, heap);
    {
        const auto leadingZeros = [&](int32_t input) {
            return host.callMethod("Ljava/lang/Integer;", "numberOfLeadingZeros", "(I)I",
                                   {Value::makeInt(input)}).asInt();
        };
        if (leadingZeros(0) != 32 || leadingZeros(1) != 31 || leadingZeros(256) != 23 ||
            leadingZeros(INT32_MAX) != 1 || leadingZeros(INT32_MIN) != 0 || leadingZeros(-1) != 0 ||
            host.callFailed()) {
            std::fputs("Integer.numberOfLeadingZeros failed for 32-bit inputs\n", stderr);
            return 1;
        }
    }
    {
        constexpr auto weak = "Ljava/lang/ref/WeakReference;";
        constexpr auto ref = "Ljava/lang/ref/Reference;";
        const auto wrapper = Value::makeObject(host.newObject(weak));
        const auto target = Value::makeObject(host.newObject("Ljava/lang/Object;"));
        const auto get = [&] { return host.callMethod(ref, "get", "()Ljava/lang/Object;", {wrapper}); };
        host.callMethod(weak, "<init>", "(Ljava/lang/Object;)V", {wrapper, target});
        if (!bundle.isAssignable(weak, ref) || get().asObject() != target.asObject() || host.callFailed()) return 111;
        host.callMethod(weak, "clear", "()V", {wrapper});
        if (!get().isNull() || host.callFailed()) return 112;
        host.callMethod(weak, "<init>", "(Ljava/lang/Object;)V", {wrapper, target});
        struct Marker : HeapTracer {
            explicit Marker(ObjectHeap& objects) : objects(objects) {}
            ObjectHeap& objects;
            void visit(const JavaObject* obj) override {
                if (objects.mark(obj)) obj->traceReferences(*this);
            }
        } marker(heap);
        heap.beginMark();
        marker.visit(static_cast<JavaObject*>(wrapper.asObject()));
        marker.visit(static_cast<JavaObject*>(target.asObject()));
        heap.sweep();
        if (get().asObject() != target.asObject()) return 113;
        heap.beginMark();
        marker.visit(static_cast<JavaObject*>(wrapper.asObject()));
        heap.sweep();
        if (!get().isNull() || host.callFailed()) return 114;
    }
    {
        const auto equal = [&](const Value& left, const Value& right) {
            return host.callMethod("Ljava/util/Objects;", "equals", "(Ljava/lang/Object;Ljava/lang/Object;)Z",
                                   {left, right}).asBool();
        };
        const auto sample = Value::makeString("sample");
        const auto object = Value::makeObject(host.newObject("Ljava/lang/Object;"));
        if (!equal(Value(), Value::makeObject(nullptr)) || !equal(Value::makeInt(0), Value()) ||
            equal(Value(), sample) || equal(sample, Value()) || !equal(sample, Value::makeString("sample")) ||
            equal(sample, Value::makeString("other")) || !equal(object, object) ||
            equal(object, Value::makeObject(host.newObject("Ljava/lang/Object;"))) || host.callFailed()) return 110;
    }
    {
        constexpr auto thread = "Ljava/lang/Thread;";
        const auto current = host.callMethod(thread, "currentThread", "()Ljava/lang/Thread;", {});
        const auto again = host.callMethod(thread, "currentThread", "()Ljava/lang/Thread;", {});
        if (!current.asObject() || current.asObject() != again.asObject() || host.callFailed()) return 105;
        if (!host.callMethod(thread, "isAlive", "()Z", {current}).asBool() || host.callFailed()) return 106;
        const auto nameOf = [&](const Value& value) {
            return host.callMethod(thread, "getName", "()Ljava/lang/String;", {value}).asString();
        };
        if (nameOf(current) != "main") return 107;
        const auto other = Value::makeObject(host.newObject(thread));
        host.callMethod(thread, "<init>", "()V", {other});
        const auto initial = nameOf(other);
        if (initial.find("Thread-") != 0 || nameOf(other) != initial) return 108;
        host.callMethod(thread, "setName", "(Ljava/lang/String;)V", {other, Value::makeString("worker")});
        if (nameOf(other) != "worker" || nameOf(current) != "main" || host.callFailed()) return 109;
    }
    for (int mask : {0x0601, 0x0401, 0x0001}) {
        const auto test = host.callMethod("Ljava/lang/reflect/Modifier;", "isInterface", "(I)Z", {Value::makeInt(mask)});
        if (host.callFailed() || test.asBool() != ((mask & 0x0200) != 0)) return 104;
    }
    {
        constexpr auto kMap = "Ljava/util/Map;";
        auto* raw = host.newMap();
        const auto backing = Value::makeObject(raw);
        const auto wrapper = host.callMethod("Ljava/util/Collections;", "synchronizedMap",
                                              "(Ljava/util/Map;)Ljava/util/Map;", {backing});
        if (!wrapper.asObject() || host.callFailed() || wrapper.asObject() == backing.asObject()) {
            std::fputs("Collections.synchronizedMap did not create a view\n", stderr);
            return 60;
        }
        raw->put("from-backing", Value::makeString("visible"));
        const auto get = [&](const char* key) {
            return host.callInterfaceMethod(kMap, "get", "(Ljava/lang/Object;)Ljava/lang/Object;",
                                            {wrapper, Value::makeString(key)});
        };
        if (get("from-backing").asString() != "visible" || !get("missing").isNull() || host.callFailed()) return 61;
        host.callInterfaceMethod(kMap, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;",
                                 {wrapper, Value::makeString("from-wrapper"), Value::makeInt(42)});
        if (host.callFailed() || raw->get("from-wrapper").asInt() != 42) return 62;
        host.callInterfaceMethod(kMap, "clear", "()V", {wrapper});
        if (host.callFailed() || !raw->isEmpty()) return 63;
        BytecodeInterpreter null_check(bundle, heap);
        null_check.callMethod("Ljava/util/Collections;", "synchronizedMap", "(Ljava/util/Map;)Ljava/util/Map;",
                              {Value::makeObject(nullptr)});
        if (!null_check.callFailed()) return 64;
    }
    {
        constexpr auto kMap = "Ljava/util/Map;";
        constexpr auto kSet = "Ljava/util/Set;";
        constexpr auto kIterator = "Ljava/util/Iterator;";
        constexpr auto kEntry = "Ljava/util/Map$Entry;";
        const auto wrap = [&](BytecodeInterpreter& runtime, Value backing) {
            return runtime.callMethod("Ljava/util/Collections;", "unmodifiableMap",
                                      "(Ljava/util/Map;)Ljava/util/Map;", {backing});
        };
        auto* raw = host.newMap();
        const auto backing = Value::makeObject(raw);
        const auto view = wrap(host, backing);
        if (!view.asObject() || host.callFailed() || view.asObject() == backing.asObject()) {
            std::fputs("Collections.unmodifiableMap did not return a view\n", stderr);
            return 82;
        }
        const auto key = Value::makeString("site");
        raw->put("site", Value::makeInt(42));
        const auto current = host.callInterfaceMethod(kMap, "get", "(Ljava/lang/Object;)Ljava/lang/Object;", {view, key});
        if (host.callFailed() || current.asInt() != 42) return 83;
        const auto entries = host.callInterfaceMethod(kMap, "entrySet", "()Ljava/util/Set;", {view});
        const auto iterator = host.callInterfaceMethod(kSet, "iterator", "()Ljava/util/Iterator;", {entries});
        const auto entry = host.callInterfaceMethod(kIterator, "next", "()Ljava/lang/Object;", {iterator});
        if (host.callFailed() || host.callInterfaceMethod(kEntry, "getValue", "()Ljava/lang/Object;", {entry}).asInt() != 42) return 84;
        BytecodeInterpreter entry_write(bundle, heap);
        entry_write.callInterfaceMethod(kEntry, "setValue", "(Ljava/lang/Object;)Ljava/lang/Object;", {entry, Value::makeInt(99)});
        if (!entry_write.callFailed() || raw->get("site").asInt() != 42) return 85;
        BytecodeInterpreter write(bundle, heap);
        write.callInterfaceMethod(kMap, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", {view, key, Value::makeInt(99)});
        if (!write.callFailed() || raw->get("site").asInt() != 42) return 86;
        BytecodeInterpreter null_map(bundle, heap);
        wrap(null_map, Value::makeObject(nullptr));
        if (!null_map.callFailed()) return 87;
    }
    {
        const auto reverse = [](BytecodeInterpreter& vm, const Value& list) {
            vm.callMethod("Ljava/util/Collections;", "reverse", "(Ljava/util/List;)V", {list});
        };
        auto* list = host.newList();
        for (int value : {1, 2, 3}) list->add(Value::makeInt(value));
        auto input = Value::makeObject(list);
        auto view = host.callMethod("Ljava/util/Collections;", "unmodifiableList",
                                    "(Ljava/util/List;)Ljava/util/List;", {input});
        reverse(host, input);
        if (host.callFailed() || list->get(0).asInt() != 3 || list->get(1).asInt() != 2 ||
            list->get(2).asInt() != 1) return 65;
        BytecodeInterpreter read_only(bundle, heap);
        reverse(read_only, view);
        if (!read_only.callFailed() || list->get(0).asInt() != 3) return 66;
        BytecodeInterpreter null_list(bundle, heap);
        reverse(null_list, Value::makeObject(nullptr));
        if (!null_list.callFailed()) return 67;
    }
    const std::string element = "Lcom/google/gson/JsonElement;";
    const std::string parser = "Lcom/google/gson/JsonParser;";
    const std::string array = "Lcom/google/gson/JsonArray;";
    const auto call = [&](const std::string& owner, const std::string& name, const std::string& signature,
                          const std::vector<Value>& args) { return host.callMethod(owner, name, signature, args); };
    const auto str = [](const std::string& value) { return Value::makeString(value); };
    {
        for (const auto* type : {"Ljava/lang/Exception;", "Lorg/json/JSONException;", "Ljava/io/EOFException;",
                                 "Landroid/content/pm/PackageManager$NameNotFoundException;", "Lcom/google/zxing/WriterException;"}) {
            if (!bundle.isAssignable(type, "Ljava/lang/Throwable;")) return 125;
            const auto ex = Value::makeObject(host.newObject(type));
            call(type, "printStackTrace", "()V", {ex});
            if (host.callFailed()) return 126;
        }
        if (bundle.isAssignable("Ljava/lang/UnsatisfiedLinkError;", "Ljava/lang/Exception;")) return 127;
        for (auto path : {Value::makeObject(nullptr), str("relative.so"), str("/fixture/unavailable.so")}) {
            ExceptionProbeHost loader(bundle, heap);
            loader.callMethod("Ljava/lang/System;", "load", "(Ljava/lang/String;)V", {path});
            if (loader.exception != (path.isNull() ? "Ljava/lang/NullPointerException;" : "Ljava/lang/UnsatisfiedLinkError;")) return 133;
        }
        const std::string process = "Ljava/lang/Process;", output = "()Ljava/io/OutputStream;";
        const auto proc = Value::makeObject(host.newObject(process));
        const auto sink = call(process, "getOutputStream", output, {proc});
        if (!sink.asObject() || sink.asObject() != call(process, "getOutputStream", output, {proc}).asObject()) return 128;
        ExceptionProbeHost closed(bundle, heap);
        closed.callMethod(static_cast<JavaObject*>(sink.asObject())->class_name, "write", "(I)V", {sink, Value::makeInt(1)});
        if (!closed.hasPendingException() || closed.exception != "Ljava/io/IOException;") return 129;
    }
    {
        const std::string intent = "Landroid/content/Intent;", component = "Landroid/content/ComponentName;";
        const std::string uri = "Landroid/net/Uri;", activity = "Landroid/app/Activity;";
        const std::string app = "Landroid/app/Application;", cb = "Landroid/app/Application$ActivityLifecycleCallbacks;";
        auto* application = host.newObject(app);
        const auto listener = Value::makeObject(host.newObject(cb));
        const auto registration = [&](const char* name) {
            call(app, name, "(" + cb + ")V", {Value::makeObject(application), listener});
        };
        registration("registerActivityLifecycleCallbacks");
        auto* callbacks = dynamic_cast<JavaList*>(static_cast<JavaObject*>(application->getField("@activityCallbacks").asObject()));
        if (!callbacks || callbacks->size() != 1 || callbacks->get(0).asObject() != listener.asObject()) return 111;
        registration("unregisterActivityLifecycleCallbacks");
        auto* permissions = host.newTypedArray("[Ljava/lang/String;", 1);
        if (!permissions) return 112;
        permissions->set(0, str("android.permission.READ_EXTERNAL_STORAGE"));
        call(activity, "requestPermissions", "([Ljava/lang/String;I)V",
             {Value::makeObject(host.newObject(activity)), Value::makeArray(permissions), Value::makeInt(1)});
        if (!callbacks->isEmpty() || host.callFailed()) return 113;
        const auto request = Value::makeObject(host.newObject(intent));
        call(intent, "<init>", "(Ljava/lang/String;)V", {request, str("test.view")});
        const auto data = call(uri, "parse", "(Ljava/lang/String;)" + uri, {str("content://fixture")});
        if (call(intent, "getAction", "()Ljava/lang/String;", {request}).asString() != "test.view" ||
            !call(intent, "getData", "()" + uri, {request}).isNull() ||
            call(intent, "setData", "(" + uri + ")" + intent, {request, data}).asObject() != request.asObject() ||
            call(intent, "getData", "()" + uri, {request}).asObject() != data.asObject()) return 130;
        call(intent, "setClassName", "(Ljava/lang/String;Ljava/lang/String;)" + intent, {request, str("fixture"), str("fixture.Page")});
        const auto target = call(intent, "getComponent", "()" + component, {request});
        if (!target.asObject() || call(component, "getPackageName", "()Ljava/lang/String;", {target}).asString() != "fixture" ||
            call(component, "getClassName", "()Ljava/lang/String;", {target}).asString() != "fixture.Page" || host.callFailed()) return 131;
        ExceptionProbeHost desktop(bundle, heap);
        desktop.callMethod(activity, "startActivity", "(" + intent + ")V", {Value::makeObject(desktop.newObject(activity)), request});
        if (desktop.exception != "Landroid/content/ActivityNotFoundException;" ||
            !bundle.isAssignable(desktop.exception, "Ljava/lang/RuntimeException;")) return 132;
    }
    {
        const std::string cls = "Ljava/lang/Long;", linked = "Ljava/util/LinkedList;";
        const auto lo = call(cls, "valueOf", "(J)" + cls, {Value::makeLong(INT64_MIN)});
        const auto hi = call(cls, "valueOf", "(J)" + cls, {Value::makeLong(INT64_MAX)});
        if (call(cls, "compareTo", "(" + cls + ")I", {lo, hi}).asInt() != -1 ||
            call(cls, "compareTo", "(Ljava/lang/Object;)I", {hi, lo}).asInt() != 1) return 120;
        const auto list = Value::makeObject(host.newList());
        static_cast<JavaObject*>(list.asObject())->class_name = linked;
        call(linked, "offer", "(Ljava/lang/Object;)Z", {list, hi});
        call(linked, "push", "(Ljava/lang/Object;)V", {list, lo});
        if (call(linked, "peek", "()Ljava/lang/Object;", {list}).asObject() != lo.asObject() ||
            call(linked, "poll", "()Ljava/lang/Object;", {list}).asObject() != lo.asObject() ||
            call(linked, "pollLast", "()Ljava/lang/Object;", {list}).asObject() != hi.asObject() ||
            !call(linked, "poll", "()Ljava/lang/Object;", {list}).isNull() || host.callFailed()) return 121;
    }
    for (const auto& [code, expected] : {std::pair{0x39, 9}, std::pair{0x61, 10}, std::pair{0xff3a, 35},
             std::pair{0x216b, 12}, std::pair{0xbd, -2}, std::pair{0x1d7d7, 9}, std::pair{0x110000, -1},
             std::pair{-1, -1}, std::pair{0x20, -1}}) {
        for (const auto* signature : {"(C)I", "(I)I"}) {
            if (signature[1] == 'C' && (code < 0 || code > 0xffff)) continue;
            if (call("Ljava/lang/Character;", "getNumericValue", signature, {Value::makeInt(code)}).asInt() != expected ||
                host.callFailed()) return 101;
        }
    }
    {
        const std::string system = "Ljava/lang/System;", props = "Ljava/util/Properties;", string = "Ljava/lang/String;";
        const auto key = str("probe.key");
        const auto properties = call(system, "getProperties", "()" + props, {});
        if (!call(system, "getProperty", "(" + string + ")" + string, {key}).isNull() ||
            call(system, "getProperty", "(" + string + string + ")" + string, {key, str("default")}).asString() != "default") return 102;
        call(props, "setProperty", "(" + string + string + ")Ljava/lang/Object;", {properties, key, str("old")});
        if (call(system, "setProperty", "(" + string + string + ")" + string, {key, str("new")}).asString() != "old" ||
            call(props, "getProperty", "(" + string + ")" + string, {properties, key}).asString() != "new" ||
            call(system, "clearProperty", "(" + string + ")" + string, {key}).asString() != "new" || host.callFailed()) return 103;
        if (call(string, "compareToIgnoreCase", "(" + string + ")I", {str("Abc"), str("aBC")}).asInt() ||
            call(string, "compareTo", "(" + string + ")I", {str("\xef\xbc\x91"), str("1")}).asInt() != 0xff11 - 49 || host.callFailed()) return 104;
    }
    {
        const std::string stream = "Ljava/io/ByteArrayOutputStream;", error = "Ljava/io/IOException;";
        const auto out = Value::makeObject(host.newObject(stream));
        call(stream, "<init>", "()V", {out});
        call(stream, "flush", "()V", {out});
        call(stream, "close", "()V", {out});
        call(stream, "write", "(I)V", {out, Value::makeInt(42)});
        if (call(stream, "size", "()I", {out}).asInt() != 1) return 105;
        call(stream, "reset", "()V", {out});
        const std::string buffered = "Ljava/io/BufferedOutputStream;", data = "Ljava/io/DataOutputStream;";
        const auto buf = Value::makeObject(host.newObject(buffered)), writer = Value::makeObject(host.newObject(data));
        call(buffered, "<init>", "(Ljava/io/OutputStream;I)V", {buf, out, Value::makeInt(4)});
        call(data, "<init>", "(Ljava/io/OutputStream;)V", {writer, buf});
        call(data, "writeBytes", "(Ljava/lang/String;)V", {writer, str("A\u0142")});
        if (call(stream, "size", "()I", {out}).asInt() != 0 || call(data, "size", "()I", {writer}).asInt() != 2) return 122;
        call(buffered, "write", "(I)V", {buf, Value::makeInt(67)});
        call(data, "flush", "()V", {writer});
        call(data, "close", "()V", {writer});
        const auto bytes = call(stream, "toByteArray", "()[B", {out});
        const auto* array = static_cast<JavaArray*>(bytes.asObject());
        if (!array || array->length() != 3 || array->get(0).asInt() != 65 || array->get(1).asInt() != 66 ||
            array->get(2).asInt() != 67 || host.callFailed()) return 123;
        call(stream, "reset", "()V", {out});
        const auto ex = Value::makeObject(host.newObject(error));
        call(error, "<init>", "(Ljava/lang/String;)V", {ex, str("io")});
        if (call(stream, "size", "()I", {out}).asInt() ||
            call(error, "getMessage", "()Ljava/lang/String;", {ex}).asString() != "io" || host.callFailed()) return 106;
    }
    {
        const auto items = call(parser, "parseString", "(Ljava/lang/String;)" + element, {str("[]")});
        call(array, "<init>", "(I)V", {items, Value::makeInt(3)});
        if (!call(array, "isEmpty", "()Z", {items}).asBool()) return 107;
        const auto number = call("Ljava/lang/Integer;", "valueOf", "(I)Ljava/lang/Integer;", {Value::makeInt(42)});
        call(array, "add", "(Ljava/lang/Number;)V", {items, number});
        call(array, "add", "(Ljava/lang/String;)V", {items, str("42")});
        call(array, "add", "(Ljava/lang/Boolean;)V", {items, Value::makeObject(nullptr)});
        if (call(array, "isEmpty", "()Z", {items}).asBool() ||
            call(array, "toString", "()Ljava/lang/String;", {items}).asString() != R"([42,"42",null])" || host.callFailed()) return 108;
    }
    {
        const std::string layout = "Landroid/widget/LinearLayout;", text = "Landroid/widget/TextView;";
        const std::string view = "Landroid/view/View;", gradient = "Landroid/graphics/drawable/GradientDrawable;";
        const auto parent = Value::makeObject(host.newObject(layout)), child = Value::makeObject(host.newObject(text));
        const auto bg = Value::makeObject(host.newObject(gradient));
        call(layout, "<init>", "(Landroid/content/Context;)V", {parent, host.application()});
        call(text, "<init>", "(Landroid/content/Context;)V", {child, host.application()});
        call(layout, "setOrientation", "(I)V", {parent, Value::makeInt(1)});
        call(view, "setPadding", "(IIII)V", {parent, Value::makeInt(1), Value::makeInt(2), Value::makeInt(3), Value::makeInt(4)});
        call(gradient, "<init>", "()V", {bg});
        call(gradient, "setColor", "(I)V", {bg, Value::makeInt(-1)});
        call(gradient, "setCornerRadius", "(F)V", {bg, Value::makeFloat(3.5f)});
        call(view, "setBackground", "(Landroid/graphics/drawable/Drawable;)V", {parent, bg});
        call(text, "setText", "(Ljava/lang/CharSequence;)V", {child, str("Label")});
        call(text, "setTextSize", "(IF)V", {child, Value::makeInt(0), Value::makeFloat(12)});
        const std::string params = "Landroid/widget/LinearLayout$LayoutParams;";
        auto* weighted = host.newObject(params);
        call(params, "<init>", "(IIF)V", {Value::makeObject(weighted), Value::makeInt(0), Value::makeInt(-1), Value::makeFloat(2.5f)});
        call(layout, "addView", "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V",
             {parent, child, Value::makeObject(weighted)});
        call(text, "setMinWidth", "(I)V", {child, Value::makeInt(42)});
        call(view, "setFocusable", "(Z)V", {child, Value::makeBool(true)});
        call(view, "setOnClickListener", "(Landroid/view/View$OnClickListener;)V", {child, Value::makeObject(nullptr)});
        if (!call(view, "requestFocus", "()Z", {child}).asBool() || !call(view, "isFocused", "()Z", {child}).asBool() ||
            !call(view, "isClickable", "()Z", {child}).asBool() || call(view, "performClick", "()Z", {child}).asBool() ||
            call(text, "getMinWidth", "()I", {child}).asInt() != 42 ||
            weighted->getField("Landroid/widget/LinearLayout$LayoutParams;->weight:F").asFloat() != 2.5f ||
            call(view, "getLayoutParams", "()Landroid/view/ViewGroup$LayoutParams;", {child}).asObject() != weighted) return 115;
        call(view, "clearFocus", "()V", {child});
        if (call(view, "isFocused", "()Z", {child}).asBool() || call("Landroid/os/Process;", "myPid", "()I", {}).asInt() <= 0) return 116;
        const std::string selector = "Landroid/graphics/drawable/StateListDrawable;";
        const auto drawable = Value::makeObject(host.newObject(selector));
        auto* negative = host.newArray(ValueType::INT, 1);
        negative->set(0, Value::makeInt(-42));
        auto* active = host.newArray(ValueType::INT, 1);
        active->set(0, Value::makeInt(42));
        call(selector, "<init>", "()V", {drawable});
        call(selector, "addState", "([ILandroid/graphics/drawable/Drawable;)V", {drawable, Value::makeArray(negative), bg});
        const auto fallback = Value::makeObject(host.newObject(gradient));
        call(selector, "addState", "([ILandroid/graphics/drawable/Drawable;)V",
             {drawable, Value::makeArray(host.newArray(ValueType::INT, 0)), fallback});
        auto current = [&] { return call(selector, "getCurrent", "()Landroid/graphics/drawable/Drawable;", {drawable}).asObject(); };
        if (current() != bg.asObject() || !call(selector, "setState", "([I)Z", {drawable, Value::makeArray(active)}).asBool() ||
            current() != fallback.asObject() || !bundle.isAssignable(selector, "Landroid/graphics/drawable/Drawable;")) return 117;
        if (call(layout, "getChildAt", "(I)" + view, {parent, Value::makeInt(0)}).asObject() != child.asObject() ||
            call(layout, "getChildCount", "()I", {parent}).asInt() != 1 ||
            call(layout, "getOrientation", "()I", {parent}).asInt() != 1 ||
            call(layout, "getPaddingRight", "()I", {parent}).asInt() != 3 ||
            call(layout, "getBackground", "()Landroid/graphics/drawable/Drawable;", {parent}).asObject() != bg.asObject() ||
            call(gradient, "getCornerRadius", "()F", {bg}).asFloat() != 3.5f ||
            call(text, "getText", "()Ljava/lang/CharSequence;", {child}).asString() != "Label" ||
            call(text, "getTextSize", "()F", {child}).asFloat() != 12 || host.callFailed()) return 109;
    }
    {
        const std::string colors = "Landroid/content/res/ColorStateList;", bar = "Landroid/widget/ProgressBar;";
        auto* states = host.newArray(ValueType::OBJECT, 2);
        states->set(0, Value::makeArray(host.newArray(ValueType::INT, 1)));
        states->set(1, Value::makeArray(host.newArray(ValueType::INT, 0)));
        auto* palette = host.newArray(ValueType::INT, 2);
        palette->set(0, Value::makeInt(1));
        palette->set(1, Value::makeInt(42));
        const auto state = Value::makeObject(host.newObject(colors)), progress = Value::makeObject(host.newObject(bar));
        call(colors, "<init>", "([[I[I)V", {state, Value::makeArray(states), Value::makeArray(palette)});
        call(bar, "<init>", "(Landroid/content/Context;Landroid/util/AttributeSet;I)V",
             {progress, host.application(), Value::makeObject(nullptr), Value::makeInt(0)});
        call(bar, "setProgress", "(I)V", {progress, Value::makeInt(50)});
        call(bar, "setMax", "(I)V", {progress, Value::makeInt(42)});
        call(bar, "setIndeterminate", "(Z)V", {progress, Value::makeBool(true)});
        call(bar, "setProgress", "(I)V", {progress, Value::makeInt(1)});
        if (call(bar, "getProgress", "()I", {progress}).asInt() || !call(bar, "isIndeterminate", "()Z", {progress}).asBool()) return 124;
        call(bar, "setIndeterminate", "(Z)V", {progress, Value::makeBool(false)});
        const std::string enumClass = "Ljava/lang/Enum;";
        const auto token = Value::makeObject(host.newObject(enumClass));
        if (call(colors, "getDefaultColor", "()I", {state}).asInt() != 42 ||
            call(bar, "getProgress", "()I", {progress}).asInt() != 42 ||
            call("Ljava/lang/reflect/Array;", "getLength", "(Ljava/lang/Object;)I", {Value::makeArray(states)}).asInt() != 2 ||
            !call(enumClass, "equals", "(Ljava/lang/Object;)Z", {token, token}).asBool() ||
            call(enumClass, "equals", "(Ljava/lang/Object;)Z", {token, state}).asBool() || host.callFailed()) return 110;
    }
    const std::string big = "Ljava/math/BigInteger;";
    const std::string random = "Ljava/util/Random;";
    const auto rng = Value::makeObject(host.newObject(random));
    const auto sample = Value::makeObject(host.newObject(big));
    const auto limit = Value::makeObject(host.newObject(big));
    call(random, "<init>", "(J)V", {rng, Value::makeLong(12345)});
    call(big, "<init>", "(Ljava/lang/String;I)V", {limit, str("+2000"), Value::makeInt(16)});
    for (const auto& [bits, expected] : {std::pair{13, "5664"}, std::pair{37, "76023956258"}, std::pair{0, "0"}}) {
        call(big, "<init>", "(ILjava/util/Random;)V", {sample, Value::makeInt(bits), rng});
        const auto text = call(big, "toString", "()Ljava/lang/String;", {sample});
        const auto order = call(big, "compareTo", "(" + big + ")I", {sample, limit});
        if (host.callFailed() || text.asString() != expected || order.asInt() != (bits == 37 ? 1 : -1)) {
            std::fputs("BigInteger random constructor, radix parsing or comparison differs\n", stderr);
            return 53;
        }
    }

    const std::string decimal = "Ljava/math/BigDecimal;";
    const std::string rounding = "Ljava/math/RoundingMode;";
    auto* mode_object = host.newObject(rounding);
    const auto mode = Value::makeObject(mode_object);
    const auto integer_decimal = [&](int64_t number) {
        return call(decimal, "valueOf", "(J)" + decimal, {Value::makeLong(number)});
    };
    const auto divide = [&](int64_t number, int64_t divisor, int scale, int ordinal) {
        mode_object->setField("ordinal", Value::makeInt(ordinal));
        return call(decimal, "divide", "(" + decimal + "I" + rounding + ")" + decimal,
                    {integer_decimal(number), integer_decimal(divisor), Value::makeInt(scale), mode});
    };
    const auto as_double = [&](const Value& number) {
        return call(decimal, "doubleValue", "()D", {number}).asDouble();
    };
    const auto fraction = divide(-13, 8, 2, 4);
    const auto sameScale = call(decimal, "divide", "(" + decimal + rounding + ")" + decimal,
                                {fraction, integer_decimal(2), mode});
    const auto hundreds = call(decimal, "stripTrailingZeros", "()" + decimal, {integer_decimal(300)});
    const auto rounded = call(decimal, "divide", "(" + decimal + rounding + ")" + decimal,
                              {hundreds, integer_decimal(2), mode});
    if (as_double(sameScale) != -0.82 || call(decimal, "scale", "()I", {sameScale}).asInt() != 2 ||
        as_double(rounded) != 200 || call(decimal, "scale", "()I", {rounded}).asInt() != -2 || host.callFailed()) return 118;
    const auto remainder = call(decimal, "remainder", "(" + decimal + ")" + decimal,
                                {fraction, integer_decimal(1)});
    const auto trailing = call(decimal, "stripTrailingZeros", "()" + decimal, {divide(15, 10, 3, 4)});
    if (as_double(fraction) != -1.63 || as_double(remainder) != -0.63 ||
        as_double(trailing) != 1.5 || as_double(divide(25, 10, 0, 6)) != 2 ||
        as_double(divide(35, 10, 0, 6)) != 4 || host.callFailed()) return 54;

    const auto literal = Value::makeObject(host.newObject(decimal));
    const auto formatted = [&](const char* input, const char* canonical, const char* plain) {
        call(decimal, "<init>", "(Ljava/lang/String;)V", {literal, str(input)});
        return call(decimal, "toString", "()Ljava/lang/String;", {literal}).asString() == canonical &&
               call(decimal, "toPlainString", "()Ljava/lang/String;", {literal}).asString() == plain && !host.callFailed();
    };
    if (!formatted("0.00", "0.00", "0.00") || !formatted("1.2300", "1.2300", "1.2300") ||
        !formatted("-1e-6", "-0.000001", "-0.000001") || !formatted("1e-7", "1E-7", "0.0000001") ||
        !formatted("-1.20e+4", "-1.20E+4", "-12000") || !formatted("0E+2", "0E+2", "0")) return 119;
    for (const auto& [text, expected] : {std::pair{"+1.250e2", 125.0}, std::pair{"-.125", -0.125},
        std::pair{"2.E-1", 0.2}, std::pair{"\xef\xbc\x91.\xef\xbc\x92", 1.2}}) {
        call(decimal, "<init>", "(Ljava/lang/String;)V", {literal, str(text)});
        if (host.callFailed() || as_double(literal) != expected) return 55;
    }
    call(decimal, "<init>", "(I)V", {literal, Value::makeInt(0)});
    if (host.callFailed() || as_double(literal) != 0) return 55;
    call(decimal, "<init>", "(J)V", {literal, Value::makeLong(-4000000000LL)});
    if (host.callFailed() || as_double(literal) != -4000000000.0) return 55;
    for (const auto* text : {"", " 1", "1e+", "1.2.3", "NaN"}) {
        BytecodeInterpreter invalid_decimal(bundle, heap);
        const auto target = Value::makeObject(invalid_decimal.newObject(decimal));
        invalid_decimal.callMethod(decimal, "<init>", "(Ljava/lang/String;)V", {target, str(text)});
        if (!invalid_decimal.callFailed()) return 56;
    }

    const std::string map_class = "Ljava/util/HashMap;";
    const std::string integer_class = "Ljava/lang/Integer;";
    const std::string entry_class = "Ljava/util/Map$Entry;";
    const auto map = Value::makeObject(host.newMap());
    const auto int_key = call(integer_class, "valueOf", "(I)" + integer_class, {Value::makeInt(-7)});
    call(map_class, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", {map, int_key, str("boxed")});
    call(map_class, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", {map, str("-7"), str("string")});
    const auto get_map = [&](const Value& key) {
        return call(map_class, "get", "(Ljava/lang/Object;)Ljava/lang/Object;", {map, key});
    };
    if (javaStringOf(get_map(int_key)) != "boxed" || javaStringOf(get_map(str("-7"))) != "string") return 57;
    for (const std::string method : {"keySet", "entrySet"}) {
        const auto set = call(map_class, method, "()Ljava/util/Set;", {map});
        const auto iter = call("Ljava/util/Set;", "iterator", "()Ljava/util/Iterator;", {set});
        bool found_integer = false;
        for (int i = 0; i < 2; ++i) {
            auto key = call("Ljava/util/Iterator;", "next", "()Ljava/lang/Object;", {iter});
            if (method == "entrySet") key = call(entry_class, "getKey", "()Ljava/lang/Object;", {key});
            const auto* boxed = static_cast<const JavaObject*>(key.asObject());
            if (boxed && boxed->class_name == integer_class && boxed->getField("value").asInt() == -7) {
                found_integer = true;
            }
        }
        if (!found_integer || host.callFailed()) return 58;
    }

    const std::string queue_class = "Ljava/util/concurrent/LinkedBlockingQueue;";
    const std::string queue_iface = "Ljava/util/concurrent/BlockingQueue;";
    const auto queue = Value::makeObject(host.newObject(queue_class));
    call(queue_class, "<init>", "(I)V", {queue, Value::makeInt(2)});
    const auto offer = [&](const std::string& name, const char* text) {
        return call(queue_iface, name, "(Ljava/lang/Object;)Z", {queue, str(text)}).asBool();
    };
    const auto unit = Value::makeObject(host.newObject("Ljava/util/concurrent/TimeUnit;"));
    static_cast<JavaObject*>(unit.asObject())->setField("nanosecondsPerUnit", Value::makeLong(1000000));
    const auto poll = [&] {
        return call(queue_class, "poll", "(JLjava/util/concurrent/TimeUnit;)Ljava/lang/Object;",
                    {queue, Value::makeLong(0), unit});
    };
    if (!offer("add", "first") || !offer("offer", "second") || offer("offer", "overflow") ||
        poll().asString() != "first" || poll().asString() != "second" || !poll().isNull() || host.callFailed()) {
        std::fputs("LinkedBlockingQueue capacity or FIFO ordering differs\n", stderr);
        return 59;
    }

    const std::string pipe_input = "Ljava/io/PipedInputStream;";
    const std::string pipe_output = "Ljava/io/PipedOutputStream;";
    Value pipe;
    if (!createReader(host, pipe_input, pipe)) return 60;
    const auto writer = Value::makeObject(host.newObject(pipe_output));
    call(pipe_input, "<init>", "()V", {pipe});
    call(pipe_output, "<init>", "(" + pipe_input + ")V", {writer, pipe});
    auto* pipe_bytes = host.newArray(ValueType::BYTE, 3);
    pipe_bytes->bytes = {42, -1, 0};
    call(pipe_output, "write", "([BII)V",
         {writer, Value::makeArray(pipe_bytes), Value::makeInt(1), Value::makeInt(2)});
    std::string drained;
    auto* pipe_object = static_cast<JavaObject*>(pipe.asObject());
    if (host.callFailed() || drainBufferedProxyPipe(pipe_object, drained)) {
        std::fprintf(stderr, "Pipe write failed: %s\n", host.lastError().c_str());
        return 61;
    }
    call(pipe_output, "close", "()V", {writer});
    if (host.callFailed() || !drainBufferedProxyPipe(pipe_object, drained) || drained != std::string("\xff\0", 2)) {
        std::fputs("Buffered pipe byte slice, close or drain differs\n", stderr);
        return 62;
    }

    const std::string atomic = "Ljava/util/concurrent/atomic/AtomicReference;";
    const auto holder = Value::makeObject(host.newObject(atomic));
    const auto null_ref = Value::makeObject(nullptr);
    const auto first = str("same text");
    const auto distinct = str("same text");
    const auto replacement = Value::makeObject(host.newObject("Ljava/lang/Object;"));
    const auto cas = [&](const Value& expected, const Value& update) {
        return call(atomic, "compareAndSet", "(Ljava/lang/Object;Ljava/lang/Object;)Z",
                    {holder, expected, update}).asBool();
    };
    call(atomic, "<init>", "()V", {holder});
    if (!call(atomic, "get", "()Ljava/lang/Object;", {holder}).isNull() ||
        !cas(null_ref, first) || cas(distinct, replacement) || !cas(first, replacement) ||
        cas(null_ref, first) || !cas(replacement, null_ref) || host.callFailed()) return 41;

    const std::string atomic_bool = "Ljava/util/concurrent/atomic/AtomicBoolean;";
    const auto boolean = Value::makeObject(host.newObject(atomic_bool));
    call(atomic_bool, "<init>", "()V", {boolean});
    if (call(atomic_bool, "getAndSet", "(Z)Z", {boolean, Value::makeBool(true)}).asBool() ||
        !call(atomic_bool, "getAndSet", "(Z)Z", {boolean, Value::makeBool(false)}).asBool() ||
        call(atomic_bool, "get", "()Z", {boolean}).asBool() || host.callFailed()) return 42;

    const std::string cow = "Ljava/util/concurrent/CopyOnWriteArrayList;";
    const std::string iter = "Ljava/util/Iterator;";
    Value cow_list;
    createBuiltinObject(host, cow, cow_list);
    call(cow, "<init>", "()V", {cow_list});
    const auto add_once = [&](const std::string& text) {
        return call(cow, "addIfAbsent", "(Ljava/lang/Object;)Z", {cow_list, str(text)}).asBool();
    };
    if (!add_once("before") || add_once("before")) return 50;
    const auto snapshot = call(cow, "iterator", "()" + iter, {cow_list});
    if (!add_once("after") || call(cow, "size", "()I", {cow_list}).asInt() != 2 ||
        !host.callInterfaceMethod(iter, "hasNext", "()Z", {snapshot}).asBool() ||
        host.callInterfaceMethod(iter, "next", "()Ljava/lang/Object;", {snapshot}).asString() != "before" ||
        host.callInterfaceMethod(iter, "hasNext", "()Z", {snapshot}).asBool() || host.callFailed()) return 51;

    // Two gzip members. Small source reads split both headers and trailers.
    const unsigned char zipped[] = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x0a, 0xfb, 0xcf, 0xe0, 0x08, 0x00, 0xf9, 0x9c, 0x02, 0x40, 0x03, 0x00, 0x00, 0x00, 0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x0a, 0xed, 0xc1, 0x01, 0x0d, 0x00, 0x00, 0x00, 0xc2, 0xa0, 0x6e, 0xef, 0x1f, 0xca, 0x1e, 0x0e, 0x28, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf8, 0x37, 0x69, 0x5a, 0x37, 0x9a, 0x28, 0x23, 0x00, 0x00};
    const std::string gzip_input = "Ljava/util/zip/GZIPInputStream;";
    const std::string byte_input = "Ljava/io/ByteArrayInputStream;";
    const auto intv = [](int val) { return Value::makeInt(val); };
    {
        // Directory, stored file and deflated file. Moving to the next entry skips unread data.
        std::string archive;
        if (!tvbox::str::base64Decode(
            "UEsDBBQAAAAAAAAAIQAAAAAAAAAAAAAAAAACAAAAZC9QSwMEFAAAAAAAAAAhAEgDg6MDAAAAAwAAAAMAAABkLzFBQkNQSwME"
            "FAAAAAgAAAAhABL4KX0GAAAABAAAAAMAAABkLzL7HxEZBQBQSwECFAAUAAAAAAAAACEAAAAAAAAAAAAAAAAAAgAAAAAAAAAAAAAA"
            "gAEAAAAAZC9QSwECFAAUAAAAAAAAACEASAODowMAAAADAAAAAwAAAAAAAAAAAAAAgAEgAAAAZC8xUEsBAhQAFAAAAAgAAAAhABL4"
            "KX0GAAAABAAAAAMAAAAAAAAAAAAAAIABRAAAAGQvMlBLBQYAAAAAAwADAJIAAABrAAAAAAA=", archive)) return 101;
        const std::string zip = "Ljava/util/zip/ZipInputStream;", entry = "Ljava/util/zip/ZipEntry;";
        Value stream;
        if (!createBuiltinObject(host, zip, stream)) return 102;
        call(zip, "<init>", "(Ljava/io/InputStream;)V", {stream, makeBufferedInputStream(host, archive)});
        auto next = [&] { return call(zip, "getNextEntry", "()" + entry, {stream}); };
        if (!call(entry, "isDirectory", "()Z", {next()}).asBool()) return 103;
        const auto first = next();
        if (call(entry, "getSize", "()J", {first}).asLong() != 3 ||
            call(zip, "read", "()I", {stream}).asInt() != 'A') return 104;
        if (call(entry, "getName", "()Ljava/lang/String;", {next()}).asString() != "d/2" ||
            call(zip, "read", "()I", {stream}).asInt() != 255) return 105;
        auto* dest = host.newArray(ValueType::BYTE, 5);
        if (call(zip, "read", "([BII)I", {stream, Value::makeArray(dest), intv(1), intv(4)}).asInt() != 3 ||
            dest->get(1).asInt() != 'X' || dest->get(3).asInt() != 'Z' ||
            call(zip, "read", "()I", {stream}).asInt() != -1) return 106;
        call(zip, "closeEntry", "()V", {stream});
        if (!next().isNull()) return 107;
        call(zip, "close", "()V", {stream});
        if (host.callFailed()) return 108;
        BytecodeInterpreter closed(bundle, heap);
        closed.callMethod(zip, "read", "()I", {stream});
        if (!closed.callFailed()) return 109;
    }
    const auto make_gzip = [&](BytecodeInterpreter& runtime, size_t size, int buffer_size) {
        auto* bytes = runtime.newArray(ValueType::BYTE, size);
        for (size_t i = 0; i < size; ++i) bytes->set(i, intv(zipped[i]));
        const auto input = Value::makeObject(runtime.newObject(byte_input));
        runtime.callMethod(byte_input, "<init>", "([B)V", {input, Value::makeArray(bytes)});
        Value stream;
        createBuiltinObject(runtime, gzip_input, stream);
        runtime.callMethod(gzip_input, "<init>", "(Ljava/io/InputStream;I)V", {stream, input, intv(buffer_size)});
        return stream;
    };
    const auto stream = make_gzip(host, sizeof(zipped), 7);
    const auto first_byte = call(gzip_input, "read", "()I", {stream}).asInt();
    if (host.callFailed() || first_byte != 255) {
        std::fprintf(stderr, "GZIP first byte returned %d: %s\n", first_byte, host.lastError().c_str());
        return 43;
    }
    auto* block = host.newArray(ValueType::BYTE, 512);
    const auto gzip_buffer = Value::makeArray(block);
    size_t decoded = 1;
    for (int iteration = 0; iteration < 9003; ++iteration) {
        const auto size = call(gzip_input, "read", "([BII)I", {stream, gzip_buffer, intv(3), intv(509)}).asInt();
        if (host.callFailed() || size < -1 || size == 0 || size > 509) return 44;
        if (size == -1) break;
        for (int i = 0; i < size; ++i, ++decoded) {
            if (block->get(i + 3).asInt() != (decoded == 1 ? 0 : decoded == 2 ? 'A' : 'B')) return 45;
        }
    }
    if (decoded != 9003 || call(gzip_input, "available", "()I", {stream}).asInt() != 0 ||
        call(gzip_input, "read", "([BII)I", {stream, gzip_buffer, intv(0), intv(0)}).asInt() != 0) return 46;
    call(gzip_input, "close", "()V", {stream});
    if (host.callFailed()) return 47;
    BytecodeInterpreter truncated(bundle, heap);
    const auto short_stream = make_gzip(truncated, sizeof(zipped) - 2, 9);
    if (truncated.callFailed()) return 48;
    for (int i = 0; i < 9004 && !truncated.callFailed(); ++i)
        truncated.callMethod(gzip_input, "read", "()I", {short_stream});
    if (!truncated.callFailed()) return 49;

    {
        constexpr auto clock = "Landroid/os/SystemClock;";
        const auto before = call(clock, "elapsedRealtime", "()J", {});
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        const auto after = call(clock, "elapsedRealtime", "()J", {});
        if (host.callFailed() || before.type != ValueType::LONG || after.type != ValueType::LONG ||
            before.asLong() < 0 || after.asLong() - before.asLong() < 20) return 99;
    }
    const std::string json = R"(["a\"<&",true,null,{"episode":1}])";
    const auto parsed = call(parser, "parseString", "(Ljava/lang/String;)" + element, {str(json)});
    if (call(element, "toString", "()Ljava/lang/String;", {parsed}).asString() != json) return 1;
    const auto legacy_parser = Value::makeObject(host.newObject(parser));
    call(parser, "<init>", "()V", {legacy_parser});
    const auto legacy = call(parser, "parse", "(Ljava/lang/String;)" + element, {legacy_parser, str(json)});
    if (host.callFailed() || call(element, "toString", "()Ljava/lang/String;", {legacy}).asString() != json) return 25;
    const auto blank = call(parser, "parse", "(Ljava/lang/String;)" + element, {legacy_parser, str("  ")});
    if (host.callFailed() || !call(element, "isJsonNull", "()Z", {blank}).asBool()) return 26;
    const auto empty = call(parser, "parseString", "(Ljava/lang/String;)" + element, {str("[]")});
    call(array, "add", "(" + element + ")V", {empty, parsed});
    if (call(array, "toString", "()Ljava/lang/String;", {empty}).asString() != "[" + json + "]") return 2;

    struct GsonKind { const char* input; const char* owner; int kind; };
    const char* predicates[] = {"isJsonArray", "isJsonObject", "isJsonPrimitive", "isJsonNull"};
    for (const auto& sample : {GsonKind{"[]", "JsonArray", 0}, GsonKind{"{}", "JsonObject", 1},
                               GsonKind{"true", "JsonPrimitive", 2}, GsonKind{"42", "JsonPrimitive", 2},
                               GsonKind{R"("text")", "JsonPrimitive", 2}, GsonKind{"null", "JsonNull", 3}}) {
        const auto input = call(parser, "parseString", "(Ljava/lang/String;)" + element, {str(sample.input)});
        for (const auto& owner : {element, std::string("Lcom/google/gson/") + sample.owner + ";"}) {
            for (int i = 0; i < 4; ++i) {
                const bool matches = call(owner, predicates[i], "()Z", {input}).asBool();
                if (host.callFailed() || matches != (i == sample.kind)) return 18;
            }
        }
    }

    const std::string iterator = "Ljava/util/Iterator;";
    const auto iterator_input = call(parser, "parseString", "(Ljava/lang/String;)" + element, {str("[42]")});
    call(array, "add", "(" + element + ")V", {iterator_input, parsed});
    call(array, "add", "(" + element + ")V", {iterator_input, Value::makeObject(nullptr)});
    const auto gson_iterator = call(array, "iterator", "()" + iterator, {iterator_input});
    for (const auto& expected : {std::string("42"), json, std::string("null")}) {
        if (!call(iterator, "hasNext", "()Z", {gson_iterator}).asBool()) return 19;
        const auto item = call(iterator, "next", "()Ljava/lang/Object;", {gson_iterator});
        if (call(element, "toString", "()Ljava/lang/String;", {item}).asString() != expected) return 20;
    }
    if (call(iterator, "hasNext", "()Z", {gson_iterator}).asBool() || host.callFailed()) return 21;
    BytecodeInterpreter exhausted_host(bundle, heap);
    exhausted_host.callMethod(iterator, "next", "()Ljava/lang/Object;", {gson_iterator});
    if (!exhausted_host.callFailed()) return 22;

    BytecodeInterpreter modified_host(bundle, heap);
    const auto modified_iterator = call(array, "iterator", "()" + iterator, {iterator_input});
    call(array, "add", "(" + element + ")V", {iterator_input, parsed});
    modified_host.callMethod(iterator, "next", "()Ljava/lang/Object;", {modified_iterator});
    if (!modified_host.callFailed()) return 27;

    const std::string json_object = "Lorg/json/JSONObject;", json_array = "Lorg/json/JSONArray;";
    const auto parent = Value::makeObject(heap.create<JavaJsonObject>());
    const auto child_array = Value::makeObject(heap.create<JavaJsonArray>());
    const auto child_object = Value::makeObject(heap.create<JavaJsonObject>());
    const auto put_object = "(Ljava/lang/String;Ljava/lang/Object;)" + json_object;
    call(json_object, "put", put_object, {parent, str("list"), child_array});
    call(json_array, "put", "(Ljava/lang/Object;)" + json_array, {child_array, child_object});
    call(json_object, "put", put_object, {child_object, str("episode"), str("one")});
    if (call(json_object, "toString", "()Ljava/lang/String;", {parent}).asString() !=
            R"({"list":[{"episode":"one"}]})") return 13;
    if (call(json_object, "optJSONArray", "(Ljava/lang/String;)" + json_array,
             {parent, str("list")}).asObject() != child_array.asObject() ||
        call(json_array, "optJSONObject", "(I)" + json_object,
             {child_array, Value::makeInt(0)}).asObject() != child_object.asObject()) return 14;
    call(json_object, "put", "(Ljava/lang/String;Z)" + json_object, {parent, str("list"), Value::makeBool(false)});
    if (call(json_object, "toString", "()Ljava/lang/String;", {parent}).asString() != R"({"list":false})") return 15;

    const std::string object_get = "(Ljava/lang/String;)Ljava/lang/Object;";
    {
        constexpr auto tokener = "Lorg/json/JSONTokener;";
        constexpr auto next = "()Ljava/lang/Object;";
        const auto reader = Value::makeObject(host.newObject(tokener));
        call(tokener, "<init>", "(Ljava/lang/String;)V",
             {reader, str("\xef\xbb\xbf" R"( {"title":"fixture"} [1] null "next" 2147483648 true 1.5)")});
        auto read = [&] { return call(tokener, "nextValue", next, {reader}); };
        if (!dynamic_cast<JavaJsonObject*>(static_cast<JavaObject*>(read().asObject()))) return 94;
        if (!dynamic_cast<JavaJsonArray*>(static_cast<JavaObject*>(read().asObject()))) return 95;
        if (read().asObject() != host.jsonNull().asObject() || read().asString() != "next") return 96;
        const auto* integer = static_cast<JavaObject*>(read().asObject());
        const auto* boolean = static_cast<JavaObject*>(read().asObject());
        const auto* decimal = static_cast<JavaObject*>(read().asObject());
        if (!integer || integer->class_name != "Ljava/lang/Long;" || integer->getField("value").asLong() != 2147483648LL ||
            !boolean || boolean->class_name != "Ljava/lang/Boolean;" || !boolean->getField("value").asBool() ||
            !decimal || decimal->class_name != "Ljava/lang/Double;" || decimal->getField("value").asDouble() != 1.5 ||
            host.callFailed()) return 97;
        BytecodeInterpreter malformed(bundle, heap);
        malformed.callMethod(tokener, "<init>", "(Ljava/lang/String;)V", {reader, str("[{")});
        malformed.callMethod(tokener, "nextValue", next, {reader});
        if (!malformed.callFailed()) return 98;
    }
    const auto json_input = Value::makeObject(heap.create<JavaJsonObject>());
    call(json_object, "<init>", "(Ljava/lang/String;)V", {json_input, str(R"({"lines":[],"value":null})")});
    const auto lines = call(json_object, "get", object_get, {json_input, str("lines")});
    if (!lines.asObject() || call(json_object, "opt", object_get, {json_input, str("lines")}).asObject() != lines.asObject()) return 28;
    if (call(json_object, "get", object_get, {json_input, str("value")}).asObject() != host.jsonNull().asObject() || host.callFailed()) return 29;
    if (!call(json_object, "opt", object_get, {json_input, str("missing")}).isNull() || host.callFailed()) return 30;
    BytecodeInterpreter missing_member_host(bundle, heap);
    missing_member_host.callMethod(json_object, "get", object_get, {json_input, str("missing")});
    if (!missing_member_host.callFailed()) return 31;

    const auto parsed_array = Value::makeObject(heap.create<JavaJsonArray>());
    call(json_array, "<init>", "(Ljava/lang/String;)V",
         {parsed_array, str(R"([{"id":1},["nested"],null,42])")});
    const auto opt_item = [&](int32_t index) {
        return call(json_array, "opt", "(I)Ljava/lang/Object;", {parsed_array, Value::makeInt(index)});
    };
    const auto nested_object = opt_item(0);
    const auto nested_array = opt_item(1);
    const auto* boxed_int = static_cast<JavaObject*>(opt_item(3).asObject());
    if (!dynamic_cast<JavaJsonObject*>(static_cast<JavaObject*>(nested_object.asObject())) ||
        !dynamic_cast<JavaJsonArray*>(static_cast<JavaObject*>(nested_array.asObject())) ||
        opt_item(0).asObject() != nested_object.asObject() ||
        call(json_array, "optJSONArray", "(I)" + json_array,
             {parsed_array, Value::makeInt(1)}).asObject() != nested_array.asObject() ||
        opt_item(2).asObject() != host.jsonNull().asObject() ||
        !boxed_int || boxed_int->getField("value").asInt() != 42 ||
        !opt_item(-1).isNull() || !opt_item(4).isNull() || host.callFailed()) return 90;
    const auto get_item = [&](int32_t index) {
        return call(json_array, "get", "(I)Ljava/lang/Object;", {parsed_array, Value::makeInt(index)});
    };
    if (get_item(0).asObject() != nested_object.asObject() || get_item(2).asObject() != host.jsonNull().asObject() ||
        !call(json_array, "optJSONArray", "(I)" + json_array, {parsed_array, Value::makeInt(0)}).isNull() ||
        host.callFailed()) return 137;
    BytecodeInterpreter invalid_index(bundle, heap);
    invalid_index.callMethod(json_array, "get", "(I)Ljava/lang/Object;", {parsed_array, Value::makeInt(-1)});
    if (!invalid_index.callFailed()) return 138;

    auto* list = host.newList();
    list->items = {str("third"), str("first"), str("second")};
    call("Ljava/util/ArrayList;", "sort", "(Ljava/util/Comparator;)V",
         {Value::makeObject(list), Value::makeObject(nullptr)});
    if (host.callFailed() || list->items[0].asString() != "first" || list->items[2].asString() != "third") return 32;

    const std::string deque = "Ljava/util/ArrayDeque;";
    const std::string deque_add_all = "(Ljava/util/Collection;)Z";
    Value deque_value;
    if (!createBuiltinObject(host, deque, deque_value)) return 91;
    const auto list_value = Value::makeObject(list);
    const auto empty_list = Value::makeObject(host.newList());
    call(deque, "<init>", "()V", {deque_value});
    call(deque, "addLast", "(Ljava/lang/Object;)V", {deque_value, str("first")});
    list->items = {str("second"), str("third")};
    if (call(deque, "addAll", deque_add_all, {deque_value, empty_list}).asBool() ||
        !call(deque, "addAll", deque_add_all, {deque_value, list_value}).asBool()) return 91;
    for (const auto* expected : {"first", "second", "third"}) {
        if (call(deque, "pollFirst", "()Ljava/lang/Object;", {deque_value}).asString() != expected) return 92;
    }
    if (!call(deque, "pollFirst", "()Ljava/lang/Object;", {deque_value}).isNull() || host.callFailed()) return 92;
    list->items = {str("before-null"), Value::makeObject(nullptr), str("after-null")};
    BytecodeInterpreter deque_null_host(bundle, heap);
    deque_null_host.callMethod(deque, "addAll", deque_add_all, {deque_value, list_value});
    if (!deque_null_host.callFailed() ||
        call(deque, "pollFirst", "()Ljava/lang/Object;", {deque_value}).asString() != "before-null" ||
        !call(deque, "pollFirst", "()Ljava/lang/Object;", {deque_value}).isNull()) return 93;
    list->items = {str("first"), str("second"), str("third")};

    const std::string collections = "Ljava/util/Collections;", comparator = "Ljava/util/Comparator;";
    const auto reverse = call(collections, "reverseOrder", "()" + comparator, {});
    call(collections, "sort", "(Ljava/util/List;" + comparator + ")V", {Value::makeObject(list), reverse});
    if (host.callFailed() || list->items[0].asString() != "third" || list->items[2].asString() != "first") return 33;
    auto* two = host.newObject("Ljava/lang/Integer;");
    auto* ten = host.newObject("Ljava/lang/Integer;");
    two->setField("value", Value::makeInt(2));
    ten->setField("value", Value::makeInt(10));
    list->items = {Value::makeObject(ten), Value::makeObject(two)};
    call(collections, "sort", "(Ljava/util/List;)V", {Value::makeObject(list)});
    if (host.callFailed() || list->items[0].asObject() != two || list->items[1].asObject() != ten) return 34;
    list->items = {str("first"), Value::makeObject(nullptr), str("third")};
    BytecodeInterpreter invalid_sort_host(bundle, heap);
    invalid_sort_host.callMethod(collections, "sort", "(Ljava/util/List;" + comparator + ")V",
                                {Value::makeObject(list), reverse});
    if (!invalid_sort_host.callFailed() || !list->items[1].isNull()) return 35;

    {
        constexpr auto arrays = "Ljava/util/Arrays;";
        const std::string sort_sig = "([Ljava/lang/Object;";
        auto* values = host.newArray(ValueType::OBJECT, 4);
        const auto array = Value::makeArray(values);
        auto* equal_two = host.newObject("Ljava/lang/Integer;");
        equal_two->setField("value", Value::makeInt(2));
        values->elements = {str("left"), Value::makeObject(ten), Value::makeObject(two), str("right")};
        const auto one = Value::makeInt(1), three = Value::makeInt(3);
        call(arrays, "sort", sort_sig + "II)V", {array, one, three});
        if (host.callFailed() || values->get(1).asObject() != two || values->get(2).asObject() != ten) return 130;
        call(arrays, "sort", sort_sig + "II" + comparator + ")V", {array, one, three, reverse});
        if (host.callFailed() || values->get(1).asObject() != ten || values->get(2).asObject() != two ||
            values->get(0).asString() != "left" || values->get(3).asString() != "right") return 131;
        values->set(0, Value::makeObject(equal_two));
        values->set(3, Value::makeObject(ten));
        call(arrays, "sort", sort_sig + ")V", {array});
        if (host.callFailed() || values->get(0).asObject() != equal_two || values->get(1).asObject() != two) return 132;
        call(arrays, "sort", sort_sig + comparator + ")V", {array, reverse});
        if (host.callFailed() || values->get(2).asObject() != equal_two || values->get(3).asObject() != two) return 133;
        call(arrays, "sort", sort_sig + comparator + ")V", {array, Value::makeObject(nullptr)});
        if (host.callFailed() || values->get(0).asObject() != equal_two) return 134;
        const auto range_error = [&](int first, int last) {
            ExceptionProbeHost bad(bundle, heap);
            bad.callMethod(arrays, "sort", sort_sig + "II)V", {array, Value::makeInt(first), Value::makeInt(last)});
            return bad.exception;
        };
        if (range_error(3, 1) != "Ljava/lang/IllegalArgumentException;" ||
            range_error(-1, 2) != "Ljava/lang/ArrayIndexOutOfBoundsException;" ||
            range_error(0, 5) != "Ljava/lang/ArrayIndexOutOfBoundsException;") return 135;
        ExceptionProbeHost bad(bundle, heap);
        values->set(2, Value::makeObject(nullptr));
        bad.callMethod(arrays, "sort", sort_sig + comparator + ")V", {array, reverse});
        if (bad.exception != "Ljava/lang/NullPointerException;" || !values->get(2).isNull()) return 136;
    }

    const std::string pattern = "Ljava/util/regex/Pattern;", matcher = "Ljava/util/regex/Matcher;";
    const std::string buffer = "Ljava/lang/StringBuffer;";
    const std::string java_string = "Ljava/lang/String;";
    const auto replace_all = "(" + java_string + java_string + ")" + java_string;
    if (call(java_string, "replaceAll", replace_all,
             {str("before<SCRIPT>one\ntwo</SCRIPT>after"), str(R"((?is)<script[^>]*>.*?</script>)"), str("")})
            .asString() != "beforeafter" || host.callFailed()) return 23;
    const auto matches = "(" + java_string + ")Z";
    if (!call(java_string, "matches", matches, {str(".\r\n.A"), str(R"((?s)(?i)\...[.]a)")}).asBool() ||
        host.callFailed()) return 24;
    const auto compiled = call(pattern, "compile", "(Ljava/lang/String;)" + pattern, {str("(\\d+)")});
    const auto match = call(pattern, "matcher", "(Ljava/lang/CharSequence;)" + matcher, {compiled, str("a12b34c")});
    {
        const auto optional = call(pattern, "compile", "(Ljava/lang/String;)" + pattern, {str("(a)?(b)")});
        const auto m = call(pattern, "matcher", "(Ljava/lang/CharSequence;)" + matcher, {optional, str("中🎬bab")});
        if (call(matcher, "groupCount", "()I", {m}).asInt() != 2 || !call(matcher, "find", "()Z", {m}).asBool() ||
            call(matcher, "start", "()I", {m}).asInt() != 3 || call(matcher, "end", "()I", {m}).asInt() != 4 ||
            call(matcher, "start", "(I)I", {m, Value::makeInt(1)}).asInt() != -1 ||
            !call(matcher, "group", "(I)Ljava/lang/String;", {m, Value::makeInt(1)}).isNull() ||
            !call(matcher, "find", "()Z", {m}).asBool() || call(matcher, "end", "(I)I", {m, Value::makeInt(2)}).asInt() != 6)
            return 110;
    }
    auto* string_buffer = heap.create<JavaStringBuilder>();
    string_buffer->class_name = buffer;
    const auto output = Value::makeObject(string_buffer);
    for (int i = 0; i < 2; ++i) {
        if (!call(matcher, "find", "()Z", {match}).asBool()) return 3;
        if (call(matcher, "appendReplacement", "(" + buffer + "Ljava/lang/String;)" + matcher,
                 {match, output, str("[$1]")}).asObject() != match.asObject()) return 4;
    }
    if (call(matcher, "find", "()Z", {match}).asBool()) return 5;
    if (call(matcher, "appendTail", "(" + buffer + ")" + buffer, {match, output}).asObject() != output.asObject() ||
        javaStringOf(output) != "a[12]b[34]c") return 6;

    if (call(buffer, "deleteCharAt", "(I)" + buffer, {output, Value::makeInt(2)}).asObject() != output.asObject() ||
        javaStringOf(output) != "a[2]b[34]c") return 11;
    auto* objects = host.newArray(ValueType::OBJECT, 2);
    objects->set(0, str("alpha"));
    objects->set(1, Value::makeObject(nullptr));
    if (call("Ljava/util/Arrays;", "toString", "([Ljava/lang/Object;)Ljava/lang/String;",
             {Value::makeArray(objects)}).asString() != "[alpha, null]") return 12;

    auto* ints = host.newArray(ValueType::INT, 2);
    ints->set(0, Value::makeInt(INT32_MIN));
    ints->set(1, Value::makeInt(INT32_MAX));
    if (call("Ljava/util/Arrays;", "binarySearch", "([II)I", {Value::makeArray(ints), Value::makeInt(INT32_MAX)}).asInt() != 1 ||
        call("Ljava/util/Arrays;", "binarySearch", "([II)I", {Value::makeArray(ints), Value::makeInt(0)}).asInt() != -2) return 16;
    const auto chars = call("Ljava/lang/Character;", "toChars", "(I)[C", {Value::makeInt(0x1f642)});
    const auto* units = static_cast<JavaArray*>(chars.asObject());
    if (!units || units->length() != 2 || units->get(0).asInt() != 0xd83d || units->get(1).asInt() != 0xde42) return 17;

    const std::string media = "Lokhttp3/MediaType;", body = "Lokhttp3/RequestBody;";
    const std::string builder = "Lokhttp3/Request$Builder;", request = "Lokhttp3/Request;";
    const auto mime = call(media, "get", "(Ljava/lang/String;)" + media, {str("application/json; charset=utf-8")});
    const auto payload = call(body, "create", "(" + media + "Ljava/lang/String;)" + body, {mime, str("{}")});
    const auto req = Value::makeObject(host.newObject(builder));
    call(builder, "<init>", "()V", {req});
    if (argc == 2) {
        const std::string client_class = "Lokhttp3/OkHttpClient;";
        const std::string client_builder_class = "Lokhttp3/OkHttpClient$Builder;";
        const auto client_builder = Value::makeObject(host.newObject(client_builder_class));
        call(client_builder_class, "<init>", "()V", {client_builder});
        const auto client = call(client_builder_class, "build", "()" + client_class, {client_builder});
        const std::string origin = argv[1];
        HttpClient::setLocalProxy("127.0.0.1", std::stoi(origin.substr(origin.rfind(':') + 1)));
        call(builder, "url", "(Ljava/lang/String;)" + builder, {req, str(origin + "/start")});
        const auto initial = call(builder, "build", "()" + request, {req});
        const auto exchange = call(client_class, "newCall", "(" + request + ")Lokhttp3/Call;", {client, initial});
        const auto response = call("Lokhttp3/Call;", "execute", "()Lokhttp3/Response;", {exchange});
        if (host.callFailed() || !response.asObject()) {
            std::fprintf(stderr, "%s\n", host.lastError().c_str());
            return 80;
        }
        const auto response_request = call("Lokhttp3/Response;", "request", "()" + request, {response});
        const auto read_url = [&](const Value& value) {
            const auto url = call(request, "url", "()Lokhttp3/HttpUrl;", {value});
            return call("Lokhttp3/HttpUrl;", "toString", "()Ljava/lang/String;", {url}).asString();
        };
        const auto status = call("Lokhttp3/Response;", "code", "()I", {response});
        if (status.asInt() != 200 || read_url(response_request) != origin + "/final?q=1" ||
            read_url(initial) != origin + "/start" || host.callFailed()) {
            std::fputs("Response.request().url() did not report the final GET URL independently\n", stderr);
            return 81;
        }
        const auto response_cookies = call("Lokhttp3/Response;", "headers",
            "(Ljava/lang/String;)Ljava/util/List;", {response, str("Set-Cookie")});
        if (!response_cookies.asObject() || host.callFailed() ||
            host.callInterfaceMethod("Ljava/util/List;", "size", "()I", {response_cookies}).asInt() != 1 ||
            host.callInterfaceMethod("Ljava/util/List;", "get", "(I)Ljava/lang/Object;",
                {response_cookies, Value::makeInt(0)}).asString() != "loopback_fixture=one; Path=/" ||
            host.callFailed()) return 94;
        const auto another_client = call(client_builder_class, "build", "()" + client_class, {client_builder});
        const auto check_cookie = [&](const char* path) {
            call(builder, "url", "(Ljava/lang/String;)" + builder, {req, str(origin + path)});
            const auto probe_request = call(builder, "build", "()" + request, {req});
            const auto probe_call = call(client_class, "newCall", "(" + request + ")Lokhttp3/Call;",
                                         {another_client, probe_request});
            const auto probe_response = call("Lokhttp3/Call;", "execute", "()Lokhttp3/Response;", {probe_call});
            return !host.callFailed() && probe_response.asObject() &&
                call("Lokhttp3/Response;", "code", "()I", {probe_response}).asInt() == 200;
        };
        if (!check_cookie("/cookie-check")) {
            std::fputs("A default OkHttp client received another client's response cookie\n", stderr);
            return 93;
        }
        call(builder, "header", "(Ljava/lang/String;Ljava/lang/String;)" + builder,
             {req, str("Cookie"), str("explicit_fixture=two")});
        if (!check_cookie("/explicit-cookie-check")) return 95;

        const std::string form_builder = "Lokhttp3/FormBody$Builder;", form = "Lokhttp3/FormBody;";
        const auto form_fields = Value::makeObject(host.newObject(form_builder));
        call(form_builder, "<init>", "()V", {form_fields});
        const auto add_field = "(Ljava/lang/String;Ljava/lang/String;)" + form_builder;
        call(form_builder, "add", add_field, {form_fields, str("q"), str("\xe4\xb8\xad\xe6\x96\x87 +&*~")});
        call(form_builder, "addEncoded", add_field, {form_fields, str("q"), str("x+y%2B")});
        call(form_builder, "add", add_field, {form_fields, str("empty"), str("")});
        const auto form_body = call(form_builder, "build", "()" + form, {form_fields});
        const auto post = Value::makeObject(host.newObject(builder));
        call(builder, "<init>", "()V", {post});
        call(builder, "url", "(Ljava/lang/String;)" + builder,
             {post, str(origin + "/form?q=\xe4\xb8\xad +%2B#local")});
        call(builder, "post", "(" + body + ")" + builder, {post, form_body});
        const auto form_request = call(builder, "build", "()" + request, {post});
        const auto form_call = call(client_class, "newCall", "(" + request + ")Lokhttp3/Call;",
                                    {client, form_request});
        const auto form_response = call("Lokhttp3/Call;", "execute", "()Lokhttp3/Response;", {form_call});
        if (host.callFailed() || !form_response.asObject() ||
            call("Lokhttp3/Response;", "code", "()I", {form_response}).asInt() != 200) {
            std::fputs("OkHttp form request did not match the loopback wire contract\n", stderr);
            return 97;
        }
        const auto form_result = call("Lokhttp3/Response;", "body", "()Lokhttp3/ResponseBody;", {form_response});
        if (call("Lokhttp3/ResponseBody;", "string", "()Ljava/lang/String;", {form_result}).asString() != "form-ok") {
            return 98;
        }
        if (!call("Lokhttp3/Response;", "header", "(Ljava/lang/String;)Ljava/lang/String;",
                  {form_response, str("Content-Length")}).isNull() ||
            call("Lokhttp3/ResponseBody;", "contentLength", "()J", {form_result}).asLong() != -1) {
            std::fputs("OkHttp transparent gzip exposed the wire Content-Length\n", stderr);
            return 101;
        }
        const auto form_cookies = call("Lokhttp3/Response;", "headers",
            "(Ljava/lang/String;)Ljava/util/List;", {form_response, str("set-cookie")});
        if (host.callInterfaceMethod("Ljava/util/List;", "size", "()I", {form_cookies}).asInt() != 2 ||
            host.callInterfaceMethod("Ljava/util/List;", "get", "(I)Ljava/lang/Object;",
                {form_cookies, Value::makeInt(0)}).asString() != "form_first=one; Path=/" ||
            host.callInterfaceMethod("Ljava/util/List;", "get", "(I)Ljava/lang/Object;",
                {form_cookies, Value::makeInt(1)}).asString() != "form_second=two; Path=/" ||
            call("Lokhttp3/Response;", "header", "(Ljava/lang/String;)Ljava/lang/String;",
                {form_response, str("Set-Cookie")}).asString() != "form_second=two; Path=/" ||
            host.callFailed()) return 99;

        call(builder, "header", "(Ljava/lang/String;Ljava/lang/String;)" + builder,
             {req, str("Range"), str("bytes=0-0")});
        if (!check_cookie("/range")) return 100;

        call(client_builder_class, "followSslRedirects", "(Z)" + client_builder_class,
             {client_builder, Value::makeBool(false)});
        const auto redirect_client = call(client_builder_class, "build", "()" + client_class, {client_builder});
        const auto redirect_builder = Value::makeObject(host.newObject(builder));
        call(builder, "<init>", "()V", {redirect_builder});
        call(builder, "url", "(Ljava/lang/String;)" + builder, {redirect_builder, str(origin + "/start-cookie")});
        const auto redirect_req = call(builder, "build", "()" + request, {redirect_builder});
        const auto redirect_call = call(client_class, "newCall", "(" + request + ")Lokhttp3/Call;",
                                         {redirect_client, redirect_req});
        const auto redirect_response = call("Lokhttp3/Call;", "execute", "()Lokhttp3/Response;", {redirect_call});
        if (host.callFailed() || !redirect_response.asObject() ||
            call("Lokhttp3/Response;", "code", "()I", {redirect_response}).asInt() != 200) {
            std::fputs("Stateless OkHttp sent an intermediate response cookie on a manual redirect\n", stderr);
            return 96;
        }

        const auto relative_path = origin + "/catalog/start-relative";
        call(builder, "url", "(Ljava/lang/String;)" + builder, {redirect_builder, str(relative_path)});
        const auto relative_request = call(builder, "build", "()" + request, {redirect_builder});
        const auto relative_call = call(client_class, "newCall", "(" + request + ")Lokhttp3/Call;",
                                         {redirect_client, relative_request});
        const auto relative_response = call("Lokhttp3/Call;", "execute", "()Lokhttp3/Response;", {relative_call});
        if (host.callFailed() || !relative_response.asObject()) return 102;
        const auto observed_request = call("Lokhttp3/Response;", "request", "()" + request, {relative_response});
        const auto final_url = read_url(observed_request);
        if (call("Lokhttp3/Response;", "code", "()I", {relative_response}).asInt() != 200 ||
            final_url != origin + "/media/detail?name=a%2Fb&value=%2E%2E#local" ||
            read_url(relative_request) != relative_path || host.callFailed()) {
            std::fprintf(stderr, "Relative redirect produced an incorrect target: %s\n", final_url.c_str());
            return 103;
        }
        return 0;
    }
    const auto method = "(Ljava/lang/String;" + body + ")" + builder;
    if (call(builder, "method", method, {req, str("POST"), payload}).asObject() != req.asObject()) return 7;
    const auto built = call(builder, "build", "()" + request, {req});
    auto* request_object = static_cast<JavaObject*>(built.asObject());
    if (!request_object || request_object->getField("method").asString() != "POST" ||
        request_object->getField("body").asObject() != payload.asObject()) return 8;
    call(builder, "method", method, {req, str("GET"), payload});
    if (!host.callFailed()) return 9;
    DexBundle invalid_bundle;
    ObjectHeap invalid_heap;
    BytecodeInterpreter invalid_host(invalid_bundle, invalid_heap);
    invalid_host.callMethod(media, "get", "(Ljava/lang/String;)" + media, {str("application/json; invalid")});
    if (!invalid_host.callFailed()) return 10;

    return 0;
}

