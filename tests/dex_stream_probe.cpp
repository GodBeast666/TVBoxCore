#include <chrono>
#include <cstdlib>
#include "utils/logger.h"
#include <iostream>
#include <string>
#include "interpreter/bytecode_interpreter.h"
#include "runtime/java_object.h"
#include "utils/file_utils.h"
#include "platform/common/platform.h"

// Offline diagnostic: run a DEX InputStream implementation against trusted fixture files.
int main(int argc, char** argv) {
    using namespace tvbox;
    if (argc != 5) {
        std::cerr << "usage: tvbox_dex_stream_probe carrier.jar stream-class compressed expected\n";
        return 2;
    }
    if (std::getenv("TVBOX_DEX_STREAM_DEBUG")) {
        Logger::instance().setLevel(LogLevel::Debug);
        Logger::instance().setConsole(true);
    }
    std::string compressed, expected, error;
    DexBundle bundle;
    if (!fsutil::readFile(argv[3], compressed) || !fsutil::readFile(argv[4], expected) ||
        !bundle.load(argv[1], error)) {
        std::cerr << "fixture load failed: " << error << '\n';
        return 1;
    }
    ObjectHeap heap;
    BytecodeInterpreter vm(bundle, heap);
    vm.setInstructionLimit(2'000'000'000);
    vm.setCpuTimeLimit(20000);
    const std::string type = argv[2];
    const auto source = makeBufferedInputStream(vm, std::move(compressed));
    auto* decoder = vm.newObject(type);
    auto* buffer = vm.newArray(ValueType::BYTE, 4096);
    if (!decoder || !buffer || vm.callFailed()) return 1;
    const auto object = Value::makeObject(decoder);
    const auto bytes = Value::makeArray(buffer);
    vm.addRoot(&source);
    vm.addRoot(&object);
    vm.addRoot(&bytes);
    vm.resetInstructionCount();
    const auto start = std::chrono::steady_clock::now();
    const auto cpu = platform::threadCpuTicks();
    vm.invokeByName(type, "<init>", "(Ljava/io/InputStream;)V", {object, source});
    size_t offset = 0;
    bool ok = false;
    while (!vm.callFailed()) {
        const auto count = vm.invokeByName(type, "read", "([BII)I",
            {object, bytes, Value::makeInt(0), Value::makeInt(4096)}).asInt();
        if (vm.callFailed()) break;
        if (count == -1) { ok = offset == expected.size(); break; }
        if (count <= 0 || count > 4096 || static_cast<size_t>(count) > expected.size() - offset ||
            expected.compare(offset, count, reinterpret_cast<const char*>(buffer->bytes.data()), count) != 0) break;
        offset += count;
    }
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const auto end_cpu = platform::threadCpuTicks();
    std::cout << "match=" << ok << " bytes=" << offset << " expected=" << expected.size()
              << " instructions=" << vm.instructionCount() << " wall_ms=" << elapsed
              << " cpu_ms=" << (cpu < 0 || end_cpu < 0 ? -1.0 : (end_cpu-cpu)/10000.0) << '\n';
    if (vm.callFailed()) std::cerr << vm.lastError() << '\n';
    return ok ? 0 : 1;
}
