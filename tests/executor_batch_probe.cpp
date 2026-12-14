#include <chrono>
#include <iostream>
#include <limits>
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
    ObjectHeap heap;
    BytecodeInterpreter vm(bundle, heap);
    for (const char* name : {"futureThread", "futurePool", "futureCancel", "futureFailure",
                             "directPool", "handoff", "linkedDrain", "latch", "invalidPool", "lockAndPermits", "timeout", "rejectAfterShutdown"}) {
        const auto result = vm.invokeByName("LExecutorBatchProbe;", name, "()I", {});
        std::cout << name << '=' << result.asInt() << ' ' << vm.lastError() << std::endl;
        if (vm.callFailed() || result.asInt() != 42) return 1;
    }
    const auto value = vm.invokeByName("LExecutorBatchProbe;", "batch", "()I", {});
    std::cout << "batch=" << value.asInt() << ' ' << vm.lastError() << '\n';
    if (vm.callFailed() || value.type != ValueType::INT || value.asInt() != 137) return 1;
    const auto executed = vm.invokeByName("LExecutorBatchProbe;", "executeBatch", "()I", {});
    std::cout << "executed=" << executed.asInt() << ' ' << vm.lastError() << '\n';
    if (vm.callFailed() || executed.asInt() != 42) return 1;
    const auto poll_start = std::chrono::steady_clock::now();
    const auto polled = vm.invokeByName("LExecutorBatchProbe;", "timedCompletionPoll", "()I", {});
    const auto poll_elapsed = std::chrono::steady_clock::now() - poll_start;
    std::cout << "polled=" << polled.asInt() << ' ' << vm.lastError() << '\n';
    if (vm.callFailed() || polled.asInt() != 42 || poll_elapsed < std::chrono::milliseconds(19)) return 1;
    const auto long_poll = vm.invokeByName("LExecutorBatchProbe;", "longCompletionPoll", "()I", {});
    std::cout << "long_poll=" << long_poll.asInt() << ' ' << vm.lastError() << '\n';
    if (vm.callFailed() || long_poll.asInt() != 1) return 1;
    const auto cached = vm.invokeByName("LExecutorBatchProbe;", "cachedFactory", "()I", {});
    std::cout << "cached=" << cached.asInt() << ' ' << vm.lastError() << '\n';
    if (vm.callFailed() || cached.asInt() != 42) return 1;
    const auto single = vm.invokeByName("LExecutorBatchProbe;", "singleExecutor", "()I", {});
    std::cout << "single=" << single.asInt() << ' ' << vm.lastError() << '\n';
    if (vm.callFailed() || single.asInt() != 23) return 1;
    const auto factory = vm.invokeByName("LExecutorBatchProbe;", "singleFactory", "()I", {});
    std::cout << "single_factory=" << factory.asInt() << ' ' << vm.lastError() << '\n';
    if (vm.callFailed() || factory.asInt() != 42) return 1;
    vm.invokeByName("LExecutorBatchProbe;", "nullSingleFactory", "()V", {});
    if (!vm.callFailed() || vm.lastError().find("NullPointerException") == std::string::npos) return 1;
    vm.clearError();
    const auto atomic = vm.invokeByName("LExecutorBatchProbe;", "atomicLong", "()J", {});
    std::cout << "atomic_long=" << atomic.asLong() << ' ' << vm.lastError() << '\n';
    if (vm.callFailed() || atomic.type != ValueType::LONG || atomic.asLong() != std::numeric_limits<int64_t>::min()) return 1;
    const auto start = std::chrono::steady_clock::now();
    const auto cancelled = vm.invokeByName("LExecutorBatchProbe;", "interruptBatch", "()I", {});
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    std::cout << "cancelled=" << cancelled.asInt() << " elapsed_ms=" << elapsed.count() << ' ' << vm.lastError() << '\n';
    return !vm.callFailed() && cancelled.asInt() == 1 && elapsed < std::chrono::seconds(3) ? 0 : 1;
}
