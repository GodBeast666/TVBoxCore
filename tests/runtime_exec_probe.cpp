// Guest Runtime.exec: no host shell, real InputStreams, and catchable failures.
#include <cstdio>
#include <string>
#include <vector>

#include "exception_probe_host.h"
#include "runtime/java_object.h"

using namespace tvbox;

int main() {
    DexBundle bundle;
    ObjectHeap heap;
    ExceptionProbeHost vm(bundle, heap);
    constexpr auto owner = "Ljava/lang/Runtime;";
    constexpr auto proc = "Ljava/lang/Process;";
    const auto runtime = vm.callMethod(owner, "getRuntime", "()Ljava/lang/Runtime;", {});
    if (!runtime.asObject() || runtime.asObject() !=
        vm.callMethod(owner, "getRuntime", "()Ljava/lang/Runtime;", {}).asObject()) {
        std::fputs("Runtime is not a per-VM singleton\n", stderr);
        return 1;
    }
    const auto text = [](const std::string& v) { return Value::makeString(v); };
    const auto nil = Value::makeObject(nullptr);
    const auto array = [&](std::vector<Value> items) {
        auto* a = vm.newArray(ValueType::OBJECT, items.size());
        a->class_name = "[Ljava/lang/String;";
        for (size_t i = 0; i < items.size(); ++i) a->set(i, items[i]);
        return Value::makeArray(a);
    };
    const auto exec = [&](bool vector, Value command, int arity = 1) {
        std::string types = vector ? "[Ljava/lang/String;" : "Ljava/lang/String;";
        if (arity > 1) types += "[Ljava/lang/String;";
        if (arity > 2) types += "Ljava/io/File;";
        std::vector<Value> args{runtime, command};
        args.resize(arity + 1, nil);
        vm.clearPendingException();
        vm.exception.clear();
        return vm.callMethod(owner, "exec", "(" + types + ")Ljava/lang/Process;", args);
    };
    for (bool vector : {false, true}) {
        for (int arity : {1, 2, 3}) {
            const auto p = exec(vector, vector ? array({text("echo"), text("a  b"), text("&")})
                                               : text("  echo\ta  b &\n"), arity);
            if (!p.asObject() || vm.callFailed()) return 2;
            const auto out = vm.callMethod(proc, "getInputStream", "()Ljava/io/InputStream;", {p});
            if (!out.asObject() || out.asObject() != vm.callMethod(proc, "getInputStream",
                    "()Ljava/io/InputStream;", {p}).asObject()) return 3;
            const auto err = vm.callMethod(proc, "getErrorStream", "()Ljava/io/InputStream;", {p});
            if (!err.asObject() || vm.callMethod("Ljava/io/InputStream;", "read", "()I", {err}).asInt() != -1) return 4;
            std::string bytes;
            if (!drainByteArrayInputStream(static_cast<JavaObject*>(out.asObject()), bytes) ||
                bytes != (vector ? "a  b &\n" : "a b &\n")) return 5;
            if (vm.callMethod("Ljava/io/InputStream;", "read", "()I", {out}).asInt() != -1) return 6;
            vm.callMethod(proc, "destroy", "()V", {p});
            if (vm.callMethod(proc, "waitFor", "()I", {p}).asInt() != 0 ||
                vm.callMethod(proc, "isAlive", "()Z", {p}).asInt() || vm.callFailed()) return 7;
        }
    }
    const auto failed = exec(false, text("/system/bin/false"));
    if (vm.callMethod(proc, "exitValue", "()I", {failed}).asInt() != 1 ||
        vm.callMethod(proc, "waitFor", "()I", {failed}).asInt() != 1 || vm.callFailed()) return 8;
    const auto fails = [&](bool vector, Value cmd, const char* type) {
        const auto result = exec(vector, cmd);
        return !result.asObject() && vm.hasPendingException() && vm.exception == type;
    };
    if (!fails(false, text("/system/bin/sh\n"), "Ljava/io/IOException;") ||
        !fails(true, array({text("unavailable")}), "Ljava/io/IOException;") ||
        !fails(false, nil, "Ljava/lang/NullPointerException;") ||
        !fails(true, array({text("echo"), nil}), "Ljava/lang/NullPointerException;") ||
        !fails(true, array({}), "Ljava/lang/IndexOutOfBoundsException;") ||
        !fails(false, text(""), "Ljava/lang/IllegalArgumentException;")) return 9;
    std::puts("Runtime: 6 overloads, streams, exit status, guest process isolation OK");
    return 0;
}
