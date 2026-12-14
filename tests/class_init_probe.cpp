#include <chrono>
#include <iostream>
#include <string>
#include "interpreter/bytecode_interpreter.h"

int main(int argc, char** argv) {
    using namespace tvbox;
    if (argc != 2) return 2;
    DexBundle bundle;
    std::string error;
    if (!bundle.load(argv[1], error)) {
        std::cerr << error << '\n';
        return 1;
    }
    auto check = [](BytecodeInterpreter& vm, const char* name, int expected) {
        const auto result = vm.invokeByName("LInitProbe;", name, "()I", {});
        std::cout << name << '=' << result.asInt() << ' ' << vm.lastError() << '\n';
        return !vm.callFailed() && result.type == ValueType::INT && result.asInt() == expected;
    };
    ObjectHeap heap, restored_heap, direct_heap;
    BytecodeInterpreter vm(bundle, heap), restored(bundle, restored_heap), direct(bundle, direct_heap);
    vm.setGcThreshold(0);
    if (!check(vm, "gsonDefaults", 42)) return 1;
    vm.setGcThreshold(32u << 20);
    if (!check(vm, "localeConstants", 42)) return 1;
#ifdef _WIN32
    const auto start = std::chrono::steady_clock::now();
    if (!check(vm, "scriptTimeout", 1)) return 1;
    const auto elapsed = std::chrono::steady_clock::now() - start;
    if (elapsed < std::chrono::seconds(1) || elapsed > std::chrono::seconds(10)) return 1;
    if (!check(vm, "scriptScope", 42)) return 1;
#endif
    if (!check(vm, "guestAbi", 42) || !check(vm, "first", 42) || !check(vm, "repeat", 1) || !check(vm, "child", 42) ||
        !check(vm, "error", 1) || !vm.copyHostTo(restored) || !check(restored, "repeat", 1) ||
        !check(restored, "child", 42) || !check(restored, "guestAbi", 42) ||
        !check(restored, "localeConstants", 42)) return 1;
    // Spider.init can recover from the original exception, but must never read
    // partially initialized fields. The application hook uses normal Java semantics.
    const auto bootstrap = bundle.declaredMethod("LInitProbe;", "bootstrap", "()I");
    if (!bootstrap) return 1;
    for (bool app_hook : {false, true}) {
        ObjectHeap local_heap;
        BytecodeInterpreter local(bundle, local_heap);
        const auto result = local.invokeSpiderInit(bootstrap, {}, app_hook);
        std::cout << "bootstrap app_hook=" << app_hook << " " << local.lastError() << '\n';
        if (app_hook) {
            if (local.lastError().find("ExceptionInInitializerError") == std::string::npos) return 1;
        } else if (local.callFailed() || result.type != ValueType::INT || result.asInt() != 42) {
            return 1;
        }
        local.clearError();
        local.invokeByName("LInitBroken;", "read", "()I", {});
        if (local.lastError().find("NoClassDefFoundError") == std::string::npos ||
            local.lastError().find("NullPointerException") == std::string::npos) return 1;
    }
    for (const auto* type : {"ExceptionInInitializerError", "NoClassDefFoundError"}) {
        direct.clearError();
        direct.invokeByName("LInitBroken;", "read", "()I", {});
        std::cout << "direct: " << direct.lastError() << '\n';
        if (direct.hasPendingException() || direct.lastError().find(type) == std::string::npos ||
            direct.lastError().find("NullPointerException") == std::string::npos) return 1;
    }
    return 0;
}
