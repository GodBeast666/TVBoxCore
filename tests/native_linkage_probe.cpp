#include <iostream>
#include <string>
#include <cstdlib>
#include "utils/logger.h"
#include "interpreter/bytecode_interpreter.h"

int main(int argc, char** argv) {
    using namespace tvbox;
    if (argc != 2) return 2;
    if (std::getenv("TVBOX_NATIVE_LINKAGE_DEBUG")) {
        Logger::instance().setLevel(LogLevel::Debug);
        Logger::instance().setConsole(true);
    }
    DexBundle bundle;
    std::string error;
    if (!bundle.load(argv[1], error)) {
        std::cerr << error << '\n';
        return 1;
    }
    std::cout << "assignable LinkageError=" << bundle.isAssignable("Ljava/lang/UnsatisfiedLinkError;", "Ljava/lang/LinkageError;") << '\n';
    ObjectHeap heap;
    BytecodeInterpreter vm(bundle, heap);
    constexpr auto type = "LNativeLinkageProbe;";
    bool ok = true;
    for (const auto* method : {"specific", "inherited", "uncaught"}) {
        vm.clearError();
        const auto result = vm.invokeByName(type, method, "()I", {});
        const auto detail = vm.lastError();
        const bool passed = std::string(method) == "uncaught"
            ? vm.callFailed() && detail.find("Ljava/lang/UnsatisfiedLinkError;") != std::string::npos &&
                detail.find("missing(JJ)I") != std::string::npos
            : !vm.callFailed() && result.type == ValueType::INT && result.asInt() == 1;
        std::cout << method << ' ' << (passed ? "PASS" : "FAIL") << ' ' << detail << '\n';
        ok = ok && passed;
    }
    vm.clearError();
    vm.invokeByName(type, "missing", "(JJ)I", {Value::makeLong(0), Value::makeLong(0)});
    const bool direct = vm.callFailed() && vm.lastError().find("Ljava/lang/UnsatisfiedLinkError;") != std::string::npos;
    std::cout << "direct " << (direct ? "PASS" : "FAIL") << ' ' << vm.lastError() << '\n';
    return ok && direct ? 0 : 1;
}
