#pragma once

#include <mutex>
#include <thread>
#include "runtime/builtin_methods.h"

namespace tvbox {

// java.util.concurrent.Semaphore as a counting permit pool. Blocking acquire()
// would deadlock the single-threaded guest, so it is modelled: acquire consumes a
// permit when available and otherwise returns immediately (spiders use it to cap
// concurrency, not to synchronise ordering).
class JavaSemaphore final : public JavaObject {
public:
    explicit JavaSemaphore(int permits)
        : JavaObject("Ljava/util/concurrent/Semaphore;"), permits(permits) {}
    std::mutex mutex;
    int permits = 0;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(JavaSemaphore);
    }
};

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
Value localeConstant(InterpreterHost& host, const std::string& name);
class DexBundle;
const DexBundle* childLoaderBundle(JavaObject* loader);
bool readChildLoaderResource(JavaObject& loader, const std::string& name, std::vector<uint8_t>& bytes);
bool javaNullReference(const Value& value);
bool javaObjectEquals(InterpreterHost& host, const Value& left, const Value& right);
int32_t javaObjectHash(InterpreterHost& host, const Value& value);
bool createReader(InterpreterHost& host, const std::string& type, Value& result);

// Consumes the remaining bytes of an in-memory Java input stream.
Value makeBufferedInputStream(InterpreterHost& host, std::string bytes);
Value makeSharedInputStream(InterpreterHost& host, const Value& bytes);
bool drainByteArrayInputStream(JavaObject* stream, std::string& body);
bool drainBufferedProxyPipe(JavaObject* stream, std::string& body);
int readByteArrayInputStream(JavaObject* stream);

} // namespace tvbox
