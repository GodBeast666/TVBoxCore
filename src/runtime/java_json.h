#pragma once

#include <unordered_map>

#include "json/json_parser.h"
#include "runtime/builtin_methods.h"

namespace tvbox {

// org.json.JSONObject 的宿主实现
class JavaJsonObject : public JavaObject {
public:
    JavaJsonObject();
    explicit JavaJsonObject(const JsonValue& initial);

    JsonValue value;    // 始终是 Object 类型
    std::unordered_map<std::string, Value> children;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        for (const auto& entry : children) tracer.visit(entry.second);
        return typeid(*this) == typeid(JavaJsonObject);
    }
};

// org.json.JSONArray 的宿主实现
class JavaJsonArray : public JavaObject {
public:
    JavaJsonArray();
    explicit JavaJsonArray(const JsonValue& initial);

    JsonValue value;    // 始终是 Array 类型
    std::unordered_map<size_t, Value> children;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        for (const auto& entry : children) tracer.visit(entry.second);
        return typeid(*this) == typeid(JavaJsonArray);
    }
};

class JavaGsonElement : public JavaObject {
public:
    explicit JavaGsonElement(const JsonValue& initial);

    JsonValue value;
    std::vector<JavaGsonElement*> added_items;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        for (const auto* item : added_items) tracer.visit(item);
        return typeid(*this) == typeid(JavaGsonElement);
    }
};

JsonValue materializeJson(const Value& value);

bool createGsonObject(InterpreterHost& host, const std::string& class_name, Value& out);

// 注册 org.json.JSONObject / JSONArray 的内置方法
void registerJsonBuiltins(BuiltinRegistry& registry);

} // namespace tvbox
