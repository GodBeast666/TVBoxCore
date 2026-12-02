#pragma once

#include <mutex>
#include <thread>
#include "runtime/builtin_methods.h"

namespace tvbox {

class JavaReentrantLock final : public JavaObject {
public:
    JavaReentrantLock() : JavaObject("Ljava/util/concurrent/locks/ReentrantLock;") {}
    std::recursive_mutex mutex;
    std::mutex state_mutex;
    std::thread::id owner;
    int hold_count = 0;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(JavaReentrantLock);
    }
};

// 注册 java.lang.Object / System / Math / 包装类 / Class 的内置方法
void registerObjectBuiltins(BuiltinRegistry& registry);
bool createReader(InterpreterHost& host, const std::string& type, Value& result);

// Consumes the remaining bytes of an in-memory Java input stream.
Value makeBufferedInputStream(InterpreterHost& host, std::string bytes);
bool drainByteArrayInputStream(JavaObject* stream, std::string& body);
int readByteArrayInputStream(JavaObject* stream);

} // namespace tvbox
