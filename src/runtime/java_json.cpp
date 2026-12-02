#include "runtime/java_json.h"

#include <charconv>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <vector>

#include "json/json_builder.h"
#include "runtime/java_list.h"
#include "runtime/java_string.h"
#include "utils/logger.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

constexpr auto kGsonArray = "Lcom/google/gson/JsonArray;";
constexpr auto kGsonObject = "Lcom/google/gson/JsonObject;";
constexpr auto kGsonElement = "Lcom/google/gson/JsonElement;";
constexpr auto kGson = "Lcom/google/gson/Gson;";
constexpr auto kGsonBuilder = "Lcom/google/gson/GsonBuilder;";

const Value& arg(const std::vector<Value>& args, size_t index) {
    static const Value empty;
    return index < args.size() ? args[index] : empty;
}

JavaGsonElement* asGsonElement(const Value& value) {
    return dynamic_cast<JavaGsonElement*>(static_cast<JavaObject*>(value.asObject()));
}

JsonValue toJsonValue(const Value& value, const InterpreterHost* host = nullptr, unsigned depth = 0);

std::string genericArgument(const std::string& signature, unsigned index) {
    const auto opening = signature.find('<');
    if (opening == std::string::npos) return {};
    size_t position = opening + 1;
    for (unsigned argument = 0; position < signature.size() && signature[position] != '>'; ++argument) {
        if (signature[position] == '+' || signature[position] == '-') ++position;
        const size_t first = position;
        while (position < signature.size() && signature[position] == '[') ++position;
        if (position == signature.size()) break;
        const char kind = signature[position++];
        if (kind == 'L' || kind == 'T') {
            unsigned nested = 0;
            while (position < signature.size()) {
                const char c = signature[position++];
                if (c == '<') ++nested;
                if (c == '>' && nested > 0) --nested;
                if (c == ';' && nested == 0) break;
            }
        }
        if (argument == index) return signature.substr(first, position - first);
    }
    return {};
}

Value fromJsonValue(InterpreterHost& host, const JsonValue& json, const std::string& signature,
                    unsigned depth = 0) {
    if (json.isNull() || depth >= 64) return Value::makeObject(nullptr);
    const auto parameter = signature.find('<');
    const auto descriptor = parameter == std::string::npos || signature.front() == '[' ?
        signature : signature.substr(0, parameter) + ';';
    if (descriptor == kGsonElement || descriptor == kGsonArray || descriptor == kGsonObject ||
        descriptor == "Lcom/google/gson/JsonPrimitive;") {
        return Value::makeObject(host.heap().create<JavaGsonElement>(json));
    }
    if (descriptor == "Ljava/lang/String;") return Value::makeString(json.toStringValue());
    if (descriptor == "Z") return Value::makeBool(json.isString() ? json.asString() == "true" : json.asBool());
    if (descriptor == "J") return Value::makeLong(json.asInt());
    if (descriptor == "F") return Value::makeFloat(static_cast<float>(json.asDouble()));
    if (descriptor == "D") return Value::makeDouble(json.asDouble());
    if (descriptor.size() == 1 && descriptor != "*") return Value::makeInt(static_cast<int32_t>(json.asInt()));

    const std::pair<const char*, const char*> wrappers[] = {
        {"Ljava/lang/Boolean;", "Z"}, {"Ljava/lang/Integer;", "I"}, {"Ljava/lang/Long;", "J"},
        {"Ljava/lang/Float;", "F"}, {"Ljava/lang/Double;", "D"}, {"Ljava/lang/Short;", "S"},
        {"Ljava/lang/Byte;", "B"}
    };
    for (const auto& [boxed, primitive] : wrappers) {
        if (descriptor != boxed) continue;
        auto* object = host.newObject(boxed);
        object->setField("value", fromJsonValue(host, json, primitive, depth + 1));
        return Value::makeObject(object);
    }

    const bool untyped = descriptor.empty() || descriptor == "Ljava/lang/Object;" ||
                         descriptor.front() == 'T' || descriptor == "*";
    if (json.isArray()) {
        if (!descriptor.empty() && descriptor.front() == '[') {
            const auto entry = signature.substr(1);
            auto* array = host.newArray(ValueType::OBJECT, json.size());
            array->class_name = descriptor;
            for (size_t i = 0; i < json.size(); ++i) {
                array->set(i, fromJsonValue(host, json.at(i), entry, depth + 1));
            }
            return Value::makeArray(array);
        }
        auto* list = host.newList();
        if (descriptor == "Ljava/util/Set;" || descriptor == "Ljava/util/HashSet;" ||
            descriptor == "Ljava/util/LinkedHashSet;" || descriptor == "Ljava/util/TreeSet;") {
            list->class_name = descriptor == "Ljava/util/Set;" ? "Ljava/util/HashSet;" : descriptor;
        }
        const auto entry = genericArgument(signature, 0);
        for (const auto& item : json.items()) list->add(fromJsonValue(host, item, entry, depth + 1));
        return Value::makeObject(list);
    }
    if (json.isObject()) {
        if (untyped || descriptor == "Ljava/util/Map;" || descriptor == "Ljava/util/HashMap;" ||
            descriptor == "Ljava/util/LinkedHashMap;") {
            auto* map = host.newMap();
            if (descriptor == "Ljava/util/LinkedHashMap;") {
                map->class_name = descriptor;
                map->insertion_ordered = true;
            }
            const auto entry = genericArgument(signature, 1);
            for (const auto& [key, item] : json.members()) map->put(key, fromJsonValue(host, item, entry, depth + 1));
            return Value::makeObject(map);
        }
        auto* object = host.newObject(descriptor);
        for (const auto& field : host.jsonFields(descriptor)) {
            if (!json.has(field.name) || json.get(field.name).isNull()) continue;
            const auto& type = field.generic_signature.empty() ? field.descriptor : field.generic_signature;
            object->setField(field.key, fromJsonValue(host, json.get(field.name), type, depth + 1));
        }
        return Value::makeObject(object);
    }
    if (untyped) {
        if (json.isBool()) return Value::makeBool(json.asBool());
        if (json.isNumber()) return Value::makeDouble(json.asDouble());
        return Value::makeString(json.asString());
    }
    host.throwException("Lcom/google/gson/JsonSyntaxException;", "JSON value does not match " + descriptor);
    return Value();
}

void registerGsonBuiltins(BuiltinRegistry& registry) {
    const auto initialize = [](InterpreterHost&, const std::vector<Value>&,
                               const std::string&, const std::string&) { return Value(); };
    for (auto type : {kGson, kGsonBuilder, kGsonArray, kGsonObject}) {
        registry.registerMethod(std::string(type) + "-><init>()V", initialize);
    }
    const auto copyConfiguration = [](InterpreterHost& host, const std::vector<Value>& args,
                                      const std::string&, const std::string& method) {
        const auto* source = static_cast<JavaObject*>(arg(args, 0).asObject());
        auto* result = host.newObject(method == "create" ? kGson : kGsonBuilder);
        result->setField("htmlEscapingDisabled", source->getField("htmlEscapingDisabled"));
        return Value::makeObject(result);
    };
    registry.registerMethod(kGson, "newBuilder", copyConfiguration);
    registry.registerMethod(kGsonBuilder, "create", copyConfiguration);
    registry.registerMethod(kGsonBuilder, "disableHtmlEscaping",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            static_cast<JavaObject*>(arg(args, 0).asObject())->setField("htmlEscapingDisabled", Value::makeBool(true));
            return arg(args, 0);
        });
    constexpr auto type_token = "Lcom/google/gson/reflect/TypeToken;";
    registry.registerMethod(type_token, "<init>", initialize);
    registry.registerMethod(type_token, "getType",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* token = static_cast<JavaObject*>(arg(args, 0).asObject());
            const auto signature = genericArgument(host.genericSuperclass(token->class_name), 0);
            if (signature.empty()) {
                host.throwException("Ljava/lang/IllegalStateException;", "Missing TypeToken generic type");
                return Value();
            }
            auto* type = host.newObject("Ljava/lang/reflect/Type;");
            type->setField("name", Value::makeString(signature));
            return Value::makeObject(type);
        });
    registry.registerMethod(std::string(kGson) + "->toJson(Ljava/lang/Object;)Ljava/lang/String;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* gson = static_cast<JavaObject*>(arg(args, 0).asObject());
            std::string json = toJson(toJsonValue(arg(args, 1), &host));
            if (!gson->getField("htmlEscapingDisabled").asBool()) {
                for (const auto& [character, escaped] : {
                         std::pair{"<", "\\u003c"}, {">", "\\u003e"}, {"&", "\\u0026"},
                         {"=", "\\u003d"}, {"'", "\\u0027"}}) {
                    json = str::replaceAll(json, character, escaped);
                }
            }
            return Value::makeString(json);
        });
    const auto deserialize = [](InterpreterHost& host, const std::vector<Value>& args,
                                const std::string&, const std::string&) {
            const auto* type = static_cast<JavaObject*>(arg(args, 2).asObject());
            if (type == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "Gson target class");
                return Value();
            }
            if (const auto* tree = asGsonElement(arg(args, 1))) {
                return fromJsonValue(host, tree->value, type->getField("name").asString());
            }
            const auto text = javaStringOf(arg(args, 1));
            if (str::trim(text).empty()) return Value::makeObject(nullptr);
            JsonValue json;
            if (!JsonParser::parse(text, json)) {
                host.throwException("Lcom/google/gson/JsonSyntaxException;", "Invalid JSON");
                return Value();
            }
            return fromJsonValue(host, json, type->getField("name").asString());
    };
    for (const auto* signature : {
             "(Ljava/lang/String;Ljava/lang/Class;)Ljava/lang/Object;",
             "(Ljava/lang/String;Ljava/lang/reflect/Type;)Ljava/lang/Object;",
             "(Lcom/google/gson/JsonElement;Ljava/lang/Class;)Ljava/lang/Object;",
             "(Lcom/google/gson/JsonElement;Ljava/lang/reflect/Type;)Ljava/lang/Object;"}) {
        registry.registerMethod(std::string(kGson) + "->fromJson" + signature, deserialize);
    }
    registry.registerMethod("Lcom/google/gson/JsonParser;->parseString(Ljava/lang/String;)Lcom/google/gson/JsonElement;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            JsonValue parsed;
            if (!JsonParser::parse(javaStringOf(arg(args, 0)), parsed)) {
                host.throwException("Lcom/google/gson/JsonSyntaxException;", "Invalid JSON");
                return Value();
            }
            return Value::makeObject(host.heap().create<JavaGsonElement>(parsed));
        });
    const auto get_array =
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* element = asGsonElement(arg(args, 0));
            if (element == nullptr || !element->value.isArray()) {
                host.throwException("Ljava/lang/IllegalStateException;", "Not a JSON Array");
                return Value();
            }
            return arg(args, 0);
        };
    for (const auto* type : {kGsonElement, kGsonArray, kGsonObject, "Lcom/google/gson/JsonPrimitive;"}) {
        registry.registerMethod(std::string(type) + "->getAsJsonArray()Lcom/google/gson/JsonArray;", get_array);
        registry.registerMethod(type, "getAsJsonObject",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto* element = asGsonElement(arg(args, 0));
                if (element != nullptr && element->value.isObject()) return arg(args, 0);
                host.throwException("Ljava/lang/IllegalStateException;", "Not a JSON Object");
                return Value();
            });
        registry.registerMethod(type, "getAsString",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto* element = asGsonElement(arg(args, 0));
                if (element != nullptr && (element->value.isString() || element->value.isNumber() ||
                                           element->value.isBool())) {
                    return Value::makeString(element->value.toStringValue());
                }
                host.throwException("Ljava/lang/UnsupportedOperationException;", "Not a JSON primitive");
                return Value();
            });
        for (const auto* method : {"getAsInt", "getAsLong", "getAsDouble", "getAsBoolean"}) {
            registry.registerMethod(type, method,
                [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                    const auto* element = asGsonElement(arg(args, 0));
                    if (!element || (!element->value.isString() && !element->value.isNumber() &&
                                     !element->value.isBool())) {
                        host.throwException("Ljava/lang/UnsupportedOperationException;", "Not a JSON primitive");
                        return Value();
                    }
                    const auto& value = element->value;
                    if (name == "getAsBoolean") {
                        return Value::makeBool(value.isBool() ? value.asBool() :
                                               str::toLower(value.toStringValue()) == "true");
                    }
                    if (name == "getAsDouble") {
                        if (value.isNumber()) return Value::makeDouble(value.asDouble());
                        std::istringstream number(value.toStringValue());
                        number.imbue(std::locale::classic());
                        double parsed = 0.0;
                        if ((number >> parsed) && number.peek() == std::char_traits<char>::eof()) {
                            return Value::makeDouble(parsed);
                        }
                    } else if (value.isNumber()) {
                        return name == "getAsLong" ? Value::makeLong(value.asInt())
                                                   : Value::makeInt(static_cast<int32_t>(value.asInt()));
                    } else {
                        const auto number = value.toStringValue();
                        const char* begin = number.data() + (!number.empty() && number.front() == '+');
                        int64_t parsed = 0;
                        const auto parsed_end = std::from_chars(begin, number.data() + number.size(), parsed);
                        if (parsed_end.ec == std::errc{} && parsed_end.ptr == number.data() + number.size()) {
                            if (name == "getAsLong") return Value::makeLong(parsed);
                            if (parsed >= INT32_MIN && parsed <= INT32_MAX) return Value::makeInt(static_cast<int32_t>(parsed));
                        }
                    }
                    host.throwException("Ljava/lang/NumberFormatException;", "Invalid JSON number");
                    return Value();
                });
        }
    }
    registry.registerMethod(kGsonObject, "get",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* element = asGsonElement(arg(args, 0));
            const auto key = javaStringOf(arg(args, 1));
            if (!element->value.has(key)) return Value::makeObject(nullptr);
            return Value::makeObject(host.heap().create<JavaGsonElement>(element->value.get(key)));
        });
    registry.registerMethod(kGsonObject, "has",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeBool(asGsonElement(arg(args, 0))->value.has(javaStringOf(arg(args, 1))));
        });
    for (const auto* type : {kGsonArray, kGsonObject}) {
        const std::string method = type == kGsonArray ? "getAsJsonArray" : "getAsJsonObject";
        registry.registerMethod(std::string(kGsonObject) + "->" + method + "(Ljava/lang/String;)" + type,
            [array = type == kGsonArray](InterpreterHost& host, const std::vector<Value>& args,
                                         const std::string&, const std::string&) {
                const auto* object = asGsonElement(arg(args, 0));
                const auto key = javaStringOf(arg(args, 1));
                if (!object->value.has(key)) return Value::makeObject(nullptr);
                const auto& entry = object->value.get(key);
                if (array ? !entry.isArray() : !entry.isObject()) {
                    host.throwException("Ljava/lang/ClassCastException;", "Unexpected JSON member type");
                    return Value();
                }
                return Value::makeObject(host.heap().create<JavaGsonElement>(entry));
            });
    }
    registry.registerMethod(kGsonArray, "get",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* array = asGsonElement(arg(args, 0));
            const auto index = static_cast<size_t>(arg(args, 1).asInt());
            if (index < array->value.size()) return Value::makeObject(host.heap().create<JavaGsonElement>(array->value.at(index)));
            const auto appended = index - array->value.size();
            if (appended < array->added_items.size()) return Value::makeObject(array->added_items[appended]);
            host.throwException("Ljava/lang/IndexOutOfBoundsException;", "JsonArray index");
            return Value();
        });
    registry.registerMethod(kGsonArray, "size",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* array = asGsonElement(arg(args, 0));
            return Value::makeInt(static_cast<int32_t>(array->value.size() + array->added_items.size()));
        });
    registry.registerMethod(std::string(kGsonObject) + "->addProperty(Ljava/lang/String;Ljava/lang/String;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* element = asGsonElement(arg(args, 0));
            if (element == nullptr) {
                host.throwException("Ljava/lang/IllegalStateException;", "Not a JSON Object");
                return Value();
            }
            const Value& input = arg(args, 2);
            const JsonValue property = (input.isNull() || input.type == ValueType::INT)
                ? JsonValue::makeNull() : JsonValue::makeString(javaStringOf(input));
            element->value.set(javaStringOf(arg(args, 1)), property);
            return Value();
        });
    registry.registerMethod(std::string(kGsonArray) + "->add(Lcom/google/gson/JsonElement;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* element = asGsonElement(arg(args, 0));
            if (element == nullptr) {
                host.throwException("Ljava/lang/IllegalStateException;", "Not a JSON Array");
                return Value();
            }
            element->added_items.push_back(asGsonElement(arg(args, 1)));
            return Value();
        });
}

JavaJsonObject* asJsonObject(const Value& value) {
    return dynamic_cast<JavaJsonObject*>(static_cast<JavaObject*>(value.asObject()));
}

JavaJsonArray* asJsonArray(const Value& value) {
    return dynamic_cast<JavaJsonArray*>(static_cast<JavaObject*>(value.asObject()));
}

Value boxJsonValue(InterpreterHost& host, const JsonValue& value) {
    if (value.isObject()) return Value::makeObject(host.heap().create<JavaJsonObject>(value));
    if (value.isArray()) return Value::makeObject(host.heap().create<JavaJsonArray>(value));
    if (value.isString()) return Value::makeString(value.asString());
    if (value.isNull()) return host.jsonNull();

    const char* type;
    Value primitive;
    if (value.isBool()) {
        type = "Ljava/lang/Boolean;";
        primitive = Value::makeBool(value.asBool());
    } else if (value.isIntegral()) {
        const auto integer = value.asInt();
        if (integer >= std::numeric_limits<int32_t>::min() && integer <= std::numeric_limits<int32_t>::max()) {
            type = "Ljava/lang/Integer;";
            primitive = Value::makeInt(static_cast<int32_t>(integer));
        } else {
            type = "Ljava/lang/Long;";
            primitive = Value::makeLong(integer);
        }
    } else {
        type = "Ljava/lang/Double;";
        primitive = Value::makeDouble(value.asDouble());
    }
    auto* boxed = host.newObject(type);
    boxed->setField("value", primitive);
    return Value::makeObject(boxed);
}

// Java 值 -> JSON 值
JsonValue toJsonValue(const Value& value, const InterpreterHost* host, unsigned depth) {
    if (depth >= 64) return JsonValue::makeNull();
    switch (value.type) {
        case ValueType::BOOLEAN:
            return JsonValue::makeBool(value.data.z);
        case ValueType::INT:
        case ValueType::BYTE:
        case ValueType::SHORT:
        case ValueType::CHAR:
            return JsonValue::makeInt(value.asInt());
        case ValueType::LONG:
            return JsonValue::makeInt(value.asLong());
        case ValueType::FLOAT:
        case ValueType::DOUBLE:
            return JsonValue::makeDouble(value.asDouble());
        case ValueType::STRING:
            return JsonValue::makeString(value.stringValue());
        case ValueType::ARRAY: {
            auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(value.asObject()));
            if (array == nullptr) return JsonValue::makeNull();

            JsonValue result = JsonValue::makeArray();
            for (const auto& item : array->elements) {
                result.push(toJsonValue(item, host, depth + 1));
            }
            return result;
        }
        case ValueType::OBJECT: {
            if (auto* string = dynamic_cast<JavaString*>(static_cast<JavaObject*>(value.asObject()))) {
                return JsonValue::makeString(string->value);
            }
            if (auto* gson = asGsonElement(value)) {
                auto result = gson->value;
                for (auto* item : gson->added_items) {
                    result.push(item == nullptr ? JsonValue::makeNull() :
                                toJsonValue(Value::makeObject(item), host, depth + 1));
                }
                return result;
            }
            if (auto* object = dynamic_cast<JavaJsonObject*>(
                    static_cast<JavaObject*>(value.asObject()))) {
                return object->value;
            }
            if (auto* array = dynamic_cast<JavaJsonArray*>(
                    static_cast<JavaObject*>(value.asObject()))) {
                return array->value;
            }
            if (auto* list = dynamic_cast<JavaList*>(
                    static_cast<JavaObject*>(value.asObject()))) {
                JsonValue result = JsonValue::makeArray();
                for (const auto& item : list->items) {
                    result.push(toJsonValue(item, host, depth + 1));
                }
                return result;
            }
            if (auto* map = dynamic_cast<JavaMap*>(
                    static_cast<JavaObject*>(value.asObject()))) {
                JsonValue result = JsonValue::makeObject();
                for (const auto& entry : map->entries) {
                    result.set(entry.first, toJsonValue(entry.second, host, depth + 1));
                }
                return result;
            }
            if (auto* object = static_cast<JavaObject*>(value.asObject())) {
                if (object->class_name == kJsonNullClass) return JsonValue::makeNull();
                if (object->class_name == "Ljava/lang/Integer;" || object->class_name == "Ljava/lang/Long;" ||
                    object->class_name == "Ljava/lang/Boolean;" || object->class_name == "Ljava/lang/Double;" ||
                    object->class_name == "Ljava/lang/Float;" || object->class_name == "Ljava/lang/Short;" ||
                    object->class_name == "Ljava/lang/Byte;") {
                    return toJsonValue(object->getField("value"), host, depth + 1);
                }
                if (host != nullptr) {
                    JsonValue result = JsonValue::makeObject();
                    for (const auto& info : host->jsonFields(object->class_name)) {
                        auto field = object->getField(info.key);
                        const char kind = info.descriptor.empty() ? '\0' : info.descriptor.front();
                        if (kind == 'Z') field = Value::makeBool(field.asBool());
                        if (kind == 'C') {
                            field = Value::makeString(str::utf16ToUtf8(std::u16string(1, static_cast<char16_t>(field.asInt()))));
                        } else if (info.descriptor.size() == 1 && field.type == ValueType::VOID) {
                            field = Value::makeInt(0);
                        }
                        if ((kind == 'L' || kind == '[') && field.type == ValueType::INT && field.asInt() == 0) continue;
                        if (field.asObject() == object) continue;
                        auto encoded = toJsonValue(field, host, depth + 1);
                        if (!encoded.isNull()) result.set(info.name, encoded);
                    }
                    return result;
                }
                return JsonValue::makeString(object->toString());
            }
            return JsonValue::makeNull();
        }
        default:
            return JsonValue::makeNull();
    }
}

} // namespace

JavaGsonElement::JavaGsonElement(const JsonValue& initial)
    : JavaObject(initial.isArray() ? kGsonArray : initial.isObject() ? kGsonObject : kGsonElement),
      value(initial) {}

bool createGsonObject(InterpreterHost& host, const std::string& class_name, Value& out) {
    if (class_name != kGsonArray && class_name != kGsonObject) return false;
    const JsonValue initial = class_name == kGsonArray ? JsonValue::makeArray() : JsonValue::makeObject();
    out = Value::makeObject(host.heap().create<JavaGsonElement>(initial));
    return true;
}

JavaJsonObject::JavaJsonObject()
    : JavaObject("Lorg/json/JSONObject;"), value(JsonValue::makeObject()) {}

JavaJsonObject::JavaJsonObject(const JsonValue& initial)
    : JavaObject("Lorg/json/JSONObject;"), value(initial) {
    if (!value.isObject()) {
        value = JsonValue::makeObject();
    }
}

JavaJsonArray::JavaJsonArray()
    : JavaObject("Lorg/json/JSONArray;"), value(JsonValue::makeArray()) {}

JavaJsonArray::JavaJsonArray(const JsonValue& initial)
    : JavaObject("Lorg/json/JSONArray;"), value(initial) {
    if (!value.isArray()) {
        value = JsonValue::makeArray();
    }
}

void registerJsonBuiltins(BuiltinRegistry& registry) {
    registerGsonBuiltins(registry);
    const std::string kObject = "Lorg/json/JSONObject;";
    const std::string kArray = "Lorg/json/JSONArray;";

    registry.registerMethod(kJsonNullClass, "equals", [](InterpreterHost&, const std::vector<Value>& args,
                                                        const std::string&, const std::string&) {
        const auto& value = arg(args, 1);
        return Value::makeBool(value.isNull() || (value.type == ValueType::INT && value.asInt() == 0) ||
                               value.asObject() == arg(args, 0).asObject());
    });
    registry.registerMethod(kJsonNullClass, "toString", [](InterpreterHost&, const std::vector<Value>&,
                                                          const std::string&, const std::string&) {
        return Value::makeString("null");
    });

    // ---------------- JSONObject ----------------

    registry.registerMethod(kObject + "->quote(Ljava/lang/String;)Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto quoted = toJson(JsonValue::makeString(javaStringOf(arg(args, 0))));
            return Value::makeString(str::replaceAll(quoted, "</", "<\\/"));
        });

    registry.registerMethod(kObject + "-><init>(Ljava/util/Map;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* object = asJsonObject(arg(args, 0));
            const auto* map = dynamic_cast<const JavaMap*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
            if (object == nullptr || map == nullptr) return Value();
            for (const auto& key : map->keySet()) {
                const auto member = map->get(key);
                if (!member.isNull()) object->value.set(key, toJsonValue(member, &host));
            }
            return Value();
        });

    registry.registerMethod(kObject, "<init>",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
    registry.registerMethod(kObject + "-><init>(Ljava/lang/String;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* object = asJsonObject(arg(args, 0));
            if (object == nullptr) return Value();
            const auto& input = arg(args, 1);
            if (input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)) {
                host.throwException("Ljava/lang/NullPointerException;", "JSONObject source");
                return Value();
            }
            JsonValue parsed;
            if (!JsonParser::parsePrefix(javaStringOf(input), parsed) || !parsed.isObject()) {
                host.throwException("Lorg/json/JSONException;", "Expected a JSON object");
                return Value();
            }
            object->value = std::move(parsed);
            return Value();
        });

    registry.registerMethod(kObject, "put", [](InterpreterHost&, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        if (object == nullptr) return Value::makeObject(nullptr);

        object->value.set(javaStringOf(arg(args, 1)), toJsonValue(arg(args, 2)));
        return arg(args, 0);
    });
    registry.registerMethod(kObject + "->put(Ljava/lang/String;Z)Lorg/json/JSONObject;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* object = asJsonObject(arg(args, 0));
            if (object == nullptr) return Value::makeObject(nullptr);
            object->value.set(javaStringOf(arg(args, 1)), JsonValue::makeBool(arg(args, 2).asBool()));
            return arg(args, 0);
        });

    // 统一的取值：先定位键，再按类型转换
    registry.registerMethod(kObject, "getString", [](InterpreterHost&, const std::vector<Value>& args,
                                                     const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        if (object == nullptr) return Value::makeString("");

        const JsonValue& value = object->value.path(javaStringOf(arg(args, 1)));
        if (value.isArray() || value.isObject()) return Value::makeString(toJson(value));
        return Value::makeString(value.isNull() ? std::string() : value.asString());
    });

    registry.registerMethod(kObject, "optString", [](InterpreterHost&, const std::vector<Value>& args,
                                                     const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        const std::string fallback = args.size() > 2 ? javaStringOf(arg(args, 2)) : std::string();
        if (object == nullptr) return Value::makeString(fallback);

        const JsonValue& value = object->value.path(javaStringOf(arg(args, 1)));
        if (value.isArray() || value.isObject()) return Value::makeString(toJson(value));
        return Value::makeString(value.isNull() ? fallback : value.asString(fallback));
    });

    auto registerNumberGetter = [&registry, &kObject](const std::string& name, bool as_long,
                                                      bool opt) {
        registry.registerMethod(kObject, name, [name, as_long, opt](
                                                  InterpreterHost&,
                                                  const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            JavaJsonObject* object = asJsonObject(arg(args, 0));
            const int64_t fallback = args.size() > 2 ? arg(args, 2).asLong() : 0;

            if (object == nullptr) {
                return as_long ? Value::makeLong(fallback) : Value::makeInt(static_cast<int32_t>(fallback));
            }

            const JsonValue& value = object->value.path(javaStringOf(arg(args, 1)));
            if (value.isNull() && !opt) {
                return as_long ? Value::makeLong(0) : Value::makeInt(0);
            }
            return as_long ? Value::makeLong(value.asInt(fallback))
                           : Value::makeInt(static_cast<int32_t>(value.asInt(fallback)));
        });
    };

    registerNumberGetter("getInt", false, false);
    registerNumberGetter("optInt", false, true);
    registerNumberGetter("getLong", true, false);
    registerNumberGetter("optLong", true, true);

    auto registerDoubleGetter = [&registry, &kObject](const std::string& name) {
        registry.registerMethod(kObject, name, [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            JavaJsonObject* object = asJsonObject(arg(args, 0));
            const double fallback = args.size() > 2 ? arg(args, 2).asDouble() : 0.0;
            if (object == nullptr) return Value::makeDouble(fallback);

            const JsonValue& value = object->value.path(javaStringOf(arg(args, 1)));
            return Value::makeDouble(value.isNull() ? fallback : value.asDouble(fallback));
        });
    };

    registerDoubleGetter("getDouble");
    registerDoubleGetter("optDouble");

    auto registerBoolGetter = [&registry, &kObject](const std::string& name) {
        registry.registerMethod(kObject, name, [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            JavaJsonObject* object = asJsonObject(arg(args, 0));
            const bool fallback = args.size() > 2 ? arg(args, 2).asBool() : false;
            if (object == nullptr) return Value::makeBool(fallback);

            const JsonValue& value = object->value.path(javaStringOf(arg(args, 1)));
            return Value::makeBool(value.isNull() ? fallback : value.asBool(fallback));
        });
    };

    registerBoolGetter("getBoolean");
    registerBoolGetter("optBoolean");

    auto registerChildGetter = [&registry, &kObject](const std::string& name, bool want_array) {
        registry.registerMethod(kObject, name, [want_array](InterpreterHost& host,
                                                            const std::vector<Value>& args,
                                                            const std::string&,
                                                            const std::string&) {
            JavaJsonObject* object = asJsonObject(arg(args, 0));
            if (object == nullptr) return Value::makeObject(nullptr);

            const JsonValue& value = object->value.path(javaStringOf(arg(args, 1)));
            if (want_array) {
                if (!value.isArray()) return Value::makeObject(nullptr);
                return Value::makeObject(host.heap().create<JavaJsonArray>(value));
            }
            if (!value.isObject()) return Value::makeObject(nullptr);
            return Value::makeObject(host.heap().create<JavaJsonObject>(value));
        });
    };

    registerChildGetter("getJSONObject", false);
    registerChildGetter("optJSONObject", false);
    registerChildGetter("getJSONArray", true);
    registerChildGetter("optJSONArray", true);

    registry.registerMethod(kObject + "->opt(Ljava/lang/String;)Ljava/lang/Object;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* object = asJsonObject(arg(args, 0));
            const auto key = javaStringOf(arg(args, 1));
            if (!object || !object->value.has(key)) return Value::makeObject(nullptr);
            return boxJsonValue(host, object->value.get(key));
        });

    registry.registerMethod(kObject, "has", [](InterpreterHost&, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        return Value::makeBool(object != nullptr &&
                               object->value.has(javaStringOf(arg(args, 1))));
    });

    registry.registerMethod(kObject, "isNull", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        if (object == nullptr) return Value::makeBool(true);

        const JsonValue& value = object->value.path(javaStringOf(arg(args, 1)));
        return Value::makeBool(value.isNull());
    });

    registry.registerMethod(kObject, "remove", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        if (object != nullptr) {
            object->value.remove(javaStringOf(arg(args, 1)));
        }
        return Value();
    });

    registry.registerMethod(kObject, "length", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        return Value::makeInt(object != nullptr ? static_cast<int32_t>(object->value.size()) : 0);
    });

    registry.registerMethod(kObject, "keys", [](InterpreterHost& host,
                                                const std::vector<Value>& args,
                                                const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        JavaList* keys = host.newList();
        if (keys == nullptr) return Value::makeObject(nullptr);

        if (object != nullptr) {
            for (const auto& key : object->value.keys()) {
                keys->items.push_back(Value::makeString(key));
            }
        }
        return Value::makeObject(host.heap().create<JavaIterator>(keys));
    });
    registry.registerMethod(std::string(kObject) + "->names()Lorg/json/JSONArray;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* object = asJsonObject(arg(args, 0));
            if (!object || object->value.size() == 0) return Value::makeObject(nullptr);
            auto names = JsonValue::makeArray();
            for (const auto& key : object->value.keys()) names.push(JsonValue::makeString(key));
            return Value::makeObject(host.heap().create<JavaJsonArray>(names));
        });

    registry.registerMethod(kObject, "toString", [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        if (object == nullptr) return Value::makeString("{}");
        return Value::makeString(toJson(object->value));
    });

    // ---------------- JSONArray ----------------

    registry.registerMethod(kArray + "-><init>()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value();
        });
    registry.registerMethod(kArray + "-><init>(Ljava/lang/String;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* array = asJsonArray(arg(args, 0));
            if (array == nullptr) return Value();
            JsonValue parsed;
            if (!JsonParser::parsePrefix(javaStringOf(arg(args, 1)), parsed) || !parsed.isArray()) {
                host.throwException("Lorg/json/JSONException;", "Expected a JSON array");
                return Value();
            }
            array->value = std::move(parsed);
            return Value();
        });

    registry.registerMethod(kArray, "length", [](InterpreterHost&, const std::vector<Value>& args,
                                                 const std::string&, const std::string&) {
        JavaJsonArray* array = asJsonArray(arg(args, 0));
        return Value::makeInt(array != nullptr ? static_cast<int32_t>(array->value.size()) : 0);
    });

    registry.registerMethod(kArray, "put", [](InterpreterHost&, const std::vector<Value>& args,
                                              const std::string&, const std::string&) {
        JavaJsonArray* array = asJsonArray(arg(args, 0));
        if (array == nullptr) return Value::makeObject(nullptr);

        array->value.push(toJsonValue(arg(args, 1)));
        return arg(args, 0);
    });

    registry.registerMethod(kArray, "get", [](InterpreterHost& host,
                                              const std::vector<Value>& args,
                                              const std::string&, const std::string&) {
        JavaJsonArray* array = asJsonArray(arg(args, 0));
        if (array == nullptr) return Value::makeObject(nullptr);

        const JsonValue& item = array->value.at(static_cast<size_t>(arg(args, 1).asInt()));
        if (item.isObject()) return Value::makeObject(host.heap().create<JavaJsonObject>(item));
        if (item.isArray()) return Value::makeObject(host.heap().create<JavaJsonArray>(item));
        return Value::makeString(item.toStringValue());
    });

    auto registerArrayGetter = [&registry, &kArray](const std::string& name, int kind) {
        registry.registerMethod(kArray, name, [kind](InterpreterHost& host,
                                                     const std::vector<Value>& args,
                                                     const std::string&, const std::string&) {
            JavaJsonArray* array = asJsonArray(arg(args, 0));
            if (array == nullptr) {
                return kind == 0 ? Value::makeString("") : Value::makeObject(nullptr);
            }

            const JsonValue& item = array->value.at(static_cast<size_t>(arg(args, 1).asInt()));
            switch (kind) {
                case 0: return Value::makeString(item.toStringValue());
                case 1: return Value::makeInt(static_cast<int32_t>(item.asInt()));
                case 2: return Value::makeBool(item.asBool());
                case 3:
                    if (!item.isObject()) return Value::makeObject(nullptr);
                    return Value::makeObject(host.heap().create<JavaJsonObject>(item));
                default:
                    if (!item.isArray()) return Value::makeObject(nullptr);
                    return Value::makeObject(host.heap().create<JavaJsonArray>(item));
            }
        });
    };

    registerArrayGetter("getString", 0);
    registerArrayGetter("optString", 0);
    registerArrayGetter("getInt", 1);
    registerArrayGetter("optInt", 1);
    registerArrayGetter("getBoolean", 2);
    registerArrayGetter("optBoolean", 2);
    registerArrayGetter("getJSONObject", 3);
    registerArrayGetter("optJSONObject", 3);
    registerArrayGetter("getJSONArray", 4);
    registerArrayGetter("optJSONArray", 4);

    registry.registerMethod(kArray, "toString", [](InterpreterHost&, const std::vector<Value>& args,
                                                   const std::string&, const std::string&) {
        JavaJsonArray* array = asJsonArray(arg(args, 0));
        if (array == nullptr) return Value::makeString("[]");
        return Value::makeString(toJson(array->value));
    });
}

} // namespace tvbox
