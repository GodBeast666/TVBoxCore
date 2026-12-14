#pragma once

#include <cstddef>
#include <deque>

#include "runtime/builtin_methods.h"

namespace tvbox {

class JavaArrayDeque final : public JavaObject {
public:
    JavaArrayDeque() : JavaObject("Ljava/util/ArrayDeque;") {}

    std::deque<Value> items;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        for (const auto& item : items) tracer.visit(item);
        return typeid(*this) == typeid(JavaArrayDeque);
    }
};

// java.util.Iterator 的宿主实现
class JavaIterator : public JavaObject {
public:
    explicit JavaIterator(JavaList* source);

    JavaList* source = nullptr;
    size_t index = 0;

    virtual bool hasNext() const;
    virtual Value next(InterpreterHost& host);
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(source);
        return typeid(*this) == typeid(JavaIterator);
    }
};

// 注册 List / ArrayList / LinkedList / Vector / Set / Iterator 的内置方法
void registerListBuiltins(BuiltinRegistry& registry);

} // namespace tvbox
