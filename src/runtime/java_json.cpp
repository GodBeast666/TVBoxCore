#include "runtime/java_json.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <vector>

#include "json/json_builder.h"
#include "runtime/java_list.h"
#include "runtime/java_string.h"
#include "utils/crypto_utils.h"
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

JsonValue toJsonValue(const Value& value, const InterpreterHost* host = nullptr, unsigned depth = 0,
                      const std::vector<const JavaObject*>* ancestors = nullptr);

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

// The parent is not in a guest register until deserialization returns. A nested
// constructor can trigger GC, so keep each incomplete container reachable.
class JsonRoot {
public:
    JsonRoot(InterpreterHost& host, Value value) : host_(host), value_(value) { host_.addRoot(&value_); }
    ~JsonRoot() { host_.removeRoot(&value_); }
    JsonRoot(const JsonRoot&) = delete;
    JsonRoot& operator=(const JsonRoot&) = delete;
private:
    InterpreterHost& host_;
    Value value_;
};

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
            const auto erased = parameter == std::string::npos ? descriptor : descriptor.substr(0, parameter) + ';';
            auto* array = host.newTypedArray(erased, json.size());
            if (!array) return {};
            JsonRoot root(host, Value::makeArray(array));
            for (size_t i = 0; i < json.size(); ++i) {
                const auto element = fromJsonValue(host, json.at(i), entry, depth + 1);
                if (host.callFailed()) return {};
                array->set(i, element);
            }
            return Value::makeArray(array);
        }
        auto* list = host.newList();
        JsonRoot root(host, Value::makeObject(list));
        if (descriptor == "Ljava/util/Set;" || descriptor == "Ljava/util/HashSet;" ||
            descriptor == "Ljava/util/LinkedHashSet;" || descriptor == "Ljava/util/TreeSet;") {
            list->class_name = descriptor == "Ljava/util/Set;" ? "Ljava/util/HashSet;" : descriptor;
        }
        const auto entry = genericArgument(signature, 0);
        for (const auto& item : json.items()) {
            const auto element = fromJsonValue(host, item, entry, depth + 1);
            if (host.callFailed()) return {};
            list->add(element);
        }
        return Value::makeObject(list);
    }
    if (json.isObject()) {
        if (untyped || descriptor == "Ljava/util/Map;" || descriptor == "Ljava/util/HashMap;" ||
            descriptor == "Ljava/util/LinkedHashMap;") {
            auto* map = host.newMap();
            JsonRoot root(host, Value::makeObject(map));
            if (descriptor == "Ljava/util/LinkedHashMap;") {
                map->class_name = descriptor;
                map->insertion_ordered = true;
            }
            const auto entry = genericArgument(signature, 1);
            for (const auto& [key, item] : json.members()) {
                const auto element = fromJsonValue(host, item, entry, depth + 1);
                if (host.callFailed()) return {};
                map->put(key, element);
            }
            return Value::makeObject(map);
        }
        auto* object = host.newJsonObject(descriptor);
        if (!object) return {};
        JsonRoot root(host, Value::makeObject(object));
        for (const auto& field : host.jsonFields(descriptor)) {
            if (!json.has(field.name)) continue;
            // Missing members preserve defaults. Explicit null only clears references.
            if (json.get(field.name).isNull() && field.descriptor.size() == 1) continue;
            const auto& type = field.generic_signature.empty() ? field.descriptor : field.generic_signature;
            const auto value = fromJsonValue(host, json.get(field.name), type, depth + 1);
            if (host.callFailed()) return {};
            object->setField(field.key, value);
        }
        return Value::makeObject(object);
    }
    if (untyped) {
        if (json.isBool()) return Value::makeBool(json.asBool());
        if (json.isNumber()) return Value::makeDouble(json.asDouble());
        return Value::makeString(json.asString());
    }
    host.throwException("Lcom/google/gson/JsonSyntaxException;", "JSON value does not match " + descriptor);
    TVBOX_LOGD("json", "fromJsonValue rejects descriptor=%s json_kind=%d", descriptor.c_str(),
               json.isObject() ? 1 : json.isArray() ? 2 : 3);
    return Value();
}

size_t gsonArraySize(const JavaGsonElement& array) {
    return array.value.size() + array.added_items.size();
}

Value gsonArrayItem(InterpreterHost& host, const JavaGsonElement& array, size_t index) {
    if (index < array.value.size()) {
        return Value::makeObject(host.heap().create<JavaGsonElement>(array.value.at(index)));
    }
    auto* item = array.added_items[index - array.value.size()];
    return Value::makeObject(item ? item : host.heap().create<JavaGsonElement>(JsonValue::makeNull()));
}

class GsonArrayIterator final : public JavaIterator {
public:
    explicit GsonArrayIterator(JavaGsonElement* array)
        : JavaIterator(nullptr), array_(array), initial_size_(gsonArraySize(*array)) {}

    bool hasNext() const override { return index < gsonArraySize(*array_); }

    Value next(InterpreterHost& host) override {
        if (gsonArraySize(*array_) != initial_size_) {
            host.throwException("Ljava/util/ConcurrentModificationException;", "Gson array modified during iteration");
            return Value();
        }
        if (!hasNext()) {
            host.throwException("Ljava/util/NoSuchElementException;", "Gson array iterator exhausted");
            return Value();
        }
        return gsonArrayItem(host, *array_, index++);
    }

    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(array_);
        return true;
    }

private:
    JavaGsonElement* array_;
    size_t initial_size_;
};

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
            std::string target;
            host.jsonTargetDescriptor(arg(args, 2), target);
            TVBOX_LOGD("json", "Gson.fromJson type_class=%s target=%s", type->class_name.c_str(),
                       target.c_str());
            Value result;
            if (const auto* tree = asGsonElement(arg(args, 1))) {
                result = fromJsonValue(host, tree->value, target);
            } else {
                const auto text = javaStringOf(arg(args, 1));
                if (str::trim(text).empty()) return Value::makeObject(nullptr);
                JsonValue json;
                if (!JsonParser::parse(text, json)) {
                    host.throwException("Lcom/google/gson/JsonSyntaxException;", "Invalid JSON");
                    return Value();
                }
                TVBOX_LOGD("json", "Gson.fromJson text_bytes=%zu json_kind=%d", text.size(),
                           json.isObject() ? 1 : json.isArray() ? 2 : 3);
                result = fromJsonValue(host, json, target);
            }
            TVBOX_LOGD("json", "Gson.fromJson result_type=%d pending=%d", static_cast<int>(result.type),
                       host.callFailed() ? 1 : 0);
            return result;
    };
    for (const auto* signature : {
             "(Ljava/lang/String;Ljava/lang/Class;)Ljava/lang/Object;",
             "(Ljava/lang/String;Ljava/lang/reflect/Type;)Ljava/lang/Object;",
             "(Lcom/google/gson/JsonElement;Ljava/lang/Class;)Ljava/lang/Object;",
             "(Lcom/google/gson/JsonElement;Ljava/lang/reflect/Type;)Ljava/lang/Object;"}) {
        registry.registerMethod(std::string(kGson) + "->fromJson" + signature, deserialize);
    }
    const std::string parser = "Lcom/google/gson/JsonParser;->";
    const std::string parse_descriptor = std::string("(Ljava/lang/String;)") + kGsonElement;
    registry.registerMethod(parser + "<init>()V", initialize);
    const auto parse_tree = [](InterpreterHost& host, const std::vector<Value>& args,
                               const std::string&, const std::string& method) {
        const auto& input = arg(args, method == "parse" ? 1 : 0);
        if (!input.isReference() || input.isNull()) {
            host.throwException("Ljava/lang/NullPointerException;", "Gson parser input");
            return Value();
        }
        const auto text = javaStringOf(input);
        JsonValue parsed;
        if (!str::trim(text).empty() && !JsonParser::parse(text, parsed)) {
            host.throwException("Lcom/google/gson/JsonSyntaxException;", "Invalid JSON");
            return Value();
        }
        return Value::makeObject(host.heap().create<JavaGsonElement>(parsed));
    };
    registry.registerMethod(parser + "parseString" + parse_descriptor, parse_tree);
    registry.registerMethod(parser + "parse" + parse_descriptor, parse_tree);
    const auto get_array =
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* element = asGsonElement(arg(args, 0));
            if (element == nullptr || !element->value.isArray()) {
                host.throwException("Ljava/lang/IllegalStateException;", "Not a JSON Array");
                return Value();
            }
            return arg(args, 0);
        };
    for (const auto* type : {kGsonElement, kGsonArray, kGsonObject, "Lcom/google/gson/JsonPrimitive;",
                             "Lcom/google/gson/JsonNull;"}) {
        registry.registerMethod(std::string(type) + "->toString()Ljava/lang/String;",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                return Value::makeString(toJson(toJsonValue(arg(args, 0), &host)));
            });
        for (const auto* method : {"isJsonArray", "isJsonObject", "isJsonPrimitive", "isJsonNull"}) {
            registry.registerMethod(std::string(type) + "->" + method + "()Z",
                [kind = std::string_view(method)](InterpreterHost& host, const std::vector<Value>& args,
                                                 const std::string&, const std::string&) {
                    const auto* element = asGsonElement(arg(args, 0));
                    if (!element) {
                        host.throwException("Ljava/lang/NullPointerException;", "Gson element receiver");
                        return Value();
                    }
                    const auto& value = element->value;
                    if (kind == "isJsonArray") return Value::makeBool(value.isArray());
                    if (kind == "isJsonObject") return Value::makeBool(value.isObject());
                    if (kind == "isJsonNull") return Value::makeBool(value.isNull());
                    return Value::makeBool(value.isString() || value.isNumber() || value.isBool());
                });
        }
        if (std::string_view(type) == "Lcom/google/gson/JsonNull;") continue;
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
    registry.registerMethod(std::string(kGsonObject) + "->entrySet()Ljava/util/Set;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* object = asGsonElement(arg(args, 0));
            auto* entries = host.newList();
            entries->class_name = "Ljava/util/LinkedHashSet;";
            for (const auto& key : object->value.keys()) {
                auto* entry = host.newObject("Ljava/util/Map$Entry;");
                entry->setField("getKey", Value::makeString(key));
                entry->setField("getValue", Value::makeObject(host.heap().create<JavaGsonElement>(object->value.get(key))));
                entries->add(Value::makeObject(entry));
            }
            return Value::makeObject(entries);
        });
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
                    const char* actual = entry.isNull() ? "null" : entry.isArray() ? "array" : entry.isObject() ? "object" :
                                         entry.isBool() ? "boolean" : entry.isNumber() ? "number" : "string";
                    host.throwException("Ljava/lang/ClassCastException;", std::string("Unexpected JSON member type: expected ") +
                                        (array ? "array" : "object") + ", got " + actual);
                    return Value();
                }
                return Value::makeObject(host.heap().create<JavaGsonElement>(entry));
            });
    }
    registry.registerMethod(kGsonArray, "get",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* array = asGsonElement(arg(args, 0));
            const auto index = static_cast<size_t>(arg(args, 1).asInt());
            if (array && index < gsonArraySize(*array)) return gsonArrayItem(host, *array, index);
            host.throwException("Ljava/lang/IndexOutOfBoundsException;", "JsonArray index");
            return Value();
        });
    registry.registerMethod(std::string(kGsonArray) + "-><init>(I)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (args[1].asInt() < 0) host.throwException("Ljava/lang/IllegalArgumentException;", "Negative JsonArray capacity");
            // Capacity is a hint. Grow on demand rather than committing guest-sized reserves.
            return Value();
        });
    registry.registerMethod(std::string(kGsonArray) + "->isEmpty()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* array = asGsonElement(arg(args, 0));
            return Value::makeBool(array && gsonArraySize(*array) == 0);
        });
    for (const std::string type : {"String", "Number", "Boolean", "Character"}) {
        registry.registerMethod(std::string(kGsonArray) + "->add(Ljava/lang/" + type + ";)V",
            [type](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* array = asGsonElement(args[0]);
                if (!array) {
                    host.throwException("Ljava/lang/IllegalStateException;", "Not a JSON Array");
                    return Value();
                }
                const auto& input = args[1];
                if (input.isNull() || (input.type == ValueType::INT && input.asInt() == 0)) {
                    array->added_items.push_back(nullptr);
                    return Value();
                }
                auto* box = static_cast<JavaObject*>(input.asObject());
                const auto value = box && box->hasField("value") ? box->getField("value") : input;
                const auto json = type == "String" ? JsonValue::makeString(javaStringOf(input)) :
                    type == "Character" ? JsonValue::makeString(str::utf16ToUtf8(std::u16string(1, static_cast<char16_t>(value.asInt())))) :
                    type == "Boolean" ? JsonValue::makeBool(value.asBool()) : toJsonValue(value, &host, 0);
                array->added_items.push_back(host.heap().create<JavaGsonElement>(json));
                return Value();
            });
    }
    registry.registerMethod(kGsonArray, "size",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* array = asGsonElement(arg(args, 0));
            return Value::makeInt(static_cast<int32_t>(gsonArraySize(*array)));
        });
    registry.registerMethod(std::string(kGsonArray) + "->iterator()Ljava/util/Iterator;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* array = asGsonElement(arg(args, 0));
            if (!array || !array->value.isArray()) {
                host.throwException("Ljava/lang/NullPointerException;", "Gson array receiver");
                return Value();
            }
            return Value::makeObject(host.heap().create<GsonArrayIterator>(array));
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
    // Gson 的 Number/Boolean 重载：把装箱数值按 Java 值转成 JSON 值。
    for (const auto* signature : {"(Ljava/lang/String;Ljava/lang/Number;)V",
                                  "(Ljava/lang/String;Ljava/lang/Boolean;)V",
                                  "(Ljava/lang/String;Ljava/lang/Character;)V"}) {
        registry.registerMethod(std::string(kGsonObject) + "->addProperty" + signature,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* element = asGsonElement(arg(args, 0));
                if (element == nullptr) {
                    host.throwException("Ljava/lang/IllegalStateException;", "Not a JSON Object");
                    return Value();
                }
                const Value& input = arg(args, 2);
                auto* object = input.type == ValueType::OBJECT
                                   ? static_cast<JavaObject*>(input.asObject()) : nullptr;
                const JsonValue property =
                    object != nullptr && object->getField("value").type != ValueType::VOID
                        ? toJsonValue(object->getField("value"), &host, 0) : toJsonValue(input, &host, 0);
                element->value.set(javaStringOf(arg(args, 1)), property);
                return Value();
            });
    }
    registry.registerMethod(std::string(kGsonObject) + "->add(Ljava/lang/String;Lcom/google/gson/JsonElement;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* element = asGsonElement(arg(args, 0));
            if (element == nullptr) {
                host.throwException("Ljava/lang/IllegalStateException;", "Not a JSON Object");
                return Value();
            }
            const auto* value = asGsonElement(arg(args, 2));
            element->value.set(javaStringOf(arg(args, 1)),
                               value != nullptr ? value->value : toJsonValue(arg(args, 2), &host, 0));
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
JsonValue toJsonValue(const Value& value, const InterpreterHost* host, unsigned depth,
                      const std::vector<const JavaObject*>* ancestors) {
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
            for (size_t i = 0; i < array->length(); ++i) {
                result.push(toJsonValue(array->get(i), host, depth + 1));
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
            const auto* identity = static_cast<JavaObject*>(value.asObject());
            const auto serializeChildren = [&](const auto& container, auto&& serialize) {
                if (container.children.empty()) return container.value;
                auto path = ancestors ? *ancestors : std::vector<const JavaObject*>{};
                if (std::find(path.begin(), path.end(), identity) != path.end()) return JsonValue::makeNull();
                path.push_back(identity);
                return serialize(path);
            };
            if (auto* object = asJsonObject(value)) {
                return serializeChildren(*object, [&](const auto& path) {
                    auto result = object->value;
                    for (const auto& [key, child] : object->children)
                        result.set(key, toJsonValue(child, host, depth + 1, &path));
                    return result;
                });
            }
            if (auto* array = asJsonArray(value)) {
                return serializeChildren(*array, [&](const auto& path) {
                    auto result = JsonValue::makeArray();
                    for (size_t i = 0; i < array->value.size(); ++i) {
                        const auto child = array->children.find(i);
                        result.push(child == array->children.end() ? array->value.at(i) :
                                    toJsonValue(child->second, host, depth + 1, &path));
                    }
                    return result;
                });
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

JsonValue materializeJson(const Value& value) {
    return toJsonValue(value);
}

JavaGsonElement::JavaGsonElement(const JsonValue& initial)
    : JavaObject(initial.isArray() ? kGsonArray : initial.isObject() ? kGsonObject : kGsonElement),
      value(initial) {}

bool createGsonObject(InterpreterHost& host, const std::string& class_name, Value& out) {
    if (class_name == kGson || class_name == kGsonBuilder) {
        out = Value::makeObject(host.newObject(class_name));
        return true;
    }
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

    constexpr auto kTokener = "Lorg/json/JSONTokener;";
    registry.registerMethod(std::string(kTokener) + "-><init>(Ljava/lang/String;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* tokener = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (!tokener) return Value();
            const auto& input = arg(args, 1);
            const auto text = javaStringOf(input);
            tokener->setField("json.input", Value::makeString(text));
            tokener->setField("json.offset", Value::makeLong(text.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0));
            return Value();
        });
    registry.registerMethod(std::string(kTokener) + "->nextValue()Ljava/lang/Object;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* tokener = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (!tokener) return Value();
            const auto input = tokener->getField("json.input");
            auto offset = static_cast<size_t>(tokener->getField("json.offset").asLong());
            JsonValue parsed;
            if (!JsonParser::parseNext(input.stringValue(), offset, parsed)) {
                host.throwException("Lorg/json/JSONException;", "JSONTokener expected a JSON value");
                return Value();
            }
            tokener->setField("json.offset", Value::makeLong(static_cast<int64_t>(offset)));
            return boxJsonValue(host, parsed);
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
            const auto text = javaStringOf(input);
            if (!JsonParser::parsePrefix(text, parsed) || !parsed.isObject()) {
                TVBOX_LOGD("json", "JSONObject rejected input bytes=%zu sha256=%s",
                           text.size(), crypto::sha256Hex(text).c_str());
                host.throwException("Lorg/json/JSONException;", "Expected a JSON object");
                return Value();
            }
            object->children.clear();
            object->value = std::move(parsed);
            return Value();
        });

    registry.registerMethod(kObject, "put", [](InterpreterHost&, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        if (object == nullptr) return Value::makeObject(nullptr);

        const auto key = javaStringOf(arg(args, 1));
        const auto& child = arg(args, 2);
        if (asJsonObject(child) || asJsonArray(child)) {
            object->value.set(key, JsonValue::makeNull());
            object->children.insert_or_assign(key, child);
        } else {
            object->children.erase(key);
            object->value.set(key, toJsonValue(child));
        }
        return arg(args, 0);
    });
    registry.registerMethod(kObject + "->put(Ljava/lang/String;Z)Lorg/json/JSONObject;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* object = asJsonObject(arg(args, 0));
            if (object == nullptr) return Value::makeObject(nullptr);
            const auto key = javaStringOf(arg(args, 1));
            object->children.erase(key);
            object->value.set(key, JsonValue::makeBool(arg(args, 2).asBool()));
            return arg(args, 0);
        });

    // 统一的取值：先定位键，再按类型转换
    registry.registerMethod(kObject, "getString", [](InterpreterHost&, const std::vector<Value>& args,
                                                     const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        if (object == nullptr) return Value::makeString("");

        const auto key = javaStringOf(arg(args, 1));
        if (const auto child = object->children.find(key); child != object->children.end())
            return Value::makeString(toJson(toJsonValue(child->second)));
        const JsonValue& value = object->value.path(key);
        if (value.isArray() || value.isObject()) return Value::makeString(toJson(value));
        return Value::makeString(value.isNull() ? std::string() : value.asString());
    });

    registry.registerMethod(kObject, "optString", [](InterpreterHost&, const std::vector<Value>& args,
                                                     const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        const std::string fallback = args.size() > 2 ? javaStringOf(arg(args, 2)) : std::string();
        if (object == nullptr) return Value::makeString(fallback);

        const auto key = javaStringOf(arg(args, 1));
        if (const auto child = object->children.find(key); child != object->children.end())
            return Value::makeString(toJson(toJsonValue(child->second)));
        const JsonValue& value = object->value.path(key);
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
        registry.registerMethod(kObject, name, [want_array, required = name[0] == 'g'](
                InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            JavaJsonObject* object = asJsonObject(arg(args, 0));
            if (object == nullptr) return Value::makeObject(nullptr);

            if (!arg(args, 1).isNull()) {
                const auto key = javaStringOf(arg(args, 1));
                if (const auto it = object->children.find(key); it != object->children.end()) {
                    if (want_array ? asJsonArray(it->second) != nullptr : asJsonObject(it->second) != nullptr)
                        return it->second;
                } else {
                    const JsonValue& value = object->value.get(key);
                    if (want_array ? value.isArray() : value.isObject()) {
                        auto child = boxJsonValue(host, value);
                        object->children.emplace(key, child);
                        return child;
                    }
                }
            }
            if (required) host.throwException("Lorg/json/JSONException;", "Missing or invalid JSON child");
            return Value::makeObject(nullptr);
        });
    };

    registerChildGetter("getJSONObject", false);
    registerChildGetter("optJSONObject", false);
    registerChildGetter("getJSONArray", true);
    registerChildGetter("optJSONArray", true);

    const auto get_object_member = [](InterpreterHost& host, const std::vector<Value>& args,
                                      const std::string&, const std::string& method) {
        auto* object = asJsonObject(arg(args, 0));
        const auto key = javaStringOf(arg(args, 1));
        if (object && !arg(args, 1).isNull() && object->value.has(key)) {
            if (const auto it = object->children.find(key); it != object->children.end()) return it->second;
            const auto& value = object->value.get(key);
            const auto child = boxJsonValue(host, value);
            if (value.isArray() || value.isObject()) object->children.emplace(key, child);
            return child;
        }
        if (method == "get") host.throwException("Lorg/json/JSONException;", "JSON object member not found");
        return Value::makeObject(nullptr);
    };
    for (const std::string method : {"get", "opt"}) {
        registry.registerMethod(kObject + "->" + method + "(Ljava/lang/String;)Ljava/lang/Object;", get_object_member);
    }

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

        const auto key = javaStringOf(arg(args, 1));
        if (object->children.count(key)) return Value::makeBool(false);
        const JsonValue& value = object->value.path(key);
        return Value::makeBool(value.isNull());
    });

    registry.registerMethod(kObject, "remove", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
        JavaJsonObject* object = asJsonObject(arg(args, 0));
        if (object != nullptr) {
            const auto key = javaStringOf(arg(args, 1));
            object->children.erase(key);
            object->value.remove(key);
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
        return Value::makeString(toJson(toJsonValue(arg(args, 0))));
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
            array->children.clear();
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

        const auto& child = arg(args, 1);
        if (asJsonObject(child) || asJsonArray(child)) {
            array->children.emplace(array->value.size(), child);
            array->value.push(JsonValue::makeNull());
        } else {
            array->value.push(toJsonValue(child));
        }
        return arg(args, 0);
    });

    const auto array_member = [](InterpreterHost& host, const std::vector<Value>& args,
                                 const std::string&, const std::string& method) {
        auto* array = asJsonArray(arg(args, 0));
        const auto index = static_cast<size_t>(arg(args, 1).asInt());
        if (!array || index >= array->value.size()) {
            if (method == "get") host.throwException("Lorg/json/JSONException;", "JSON array index out of bounds");
            return Value::makeObject(nullptr);
        }
        if (const auto it = array->children.find(index); it != array->children.end()) return it->second;
        const auto& item = array->value.at(index);
        const auto child = boxJsonValue(host, item);
        if (item.isObject() || item.isArray()) array->children.emplace(index, child);
        return child;
    };
    for (const std::string method : {"get", "opt"}) {
        registry.registerMethod(kArray + "->" + method + "(I)Ljava/lang/Object;", array_member);
    }

    auto registerArrayGetter = [&registry, &kArray](const std::string& name, int kind) {
        registry.registerMethod(kArray, name, [kind, required = name[0] == 'g'](
                InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            JavaJsonArray* array = asJsonArray(arg(args, 0));
            if (array == nullptr) {
                return kind == 0 ? Value::makeString("") : Value::makeObject(nullptr);
            }

            const auto index = static_cast<size_t>(arg(args, 1).asInt());
            if (const auto it = array->children.find(index); it != array->children.end()) {
                if (kind == 0) return Value::makeString(toJson(toJsonValue(it->second)));
                if (kind == 3 && asJsonObject(it->second)) return it->second;
                if (kind == 4 && asJsonArray(it->second)) return it->second;
            }
            const JsonValue& item = array->value.at(index);
            switch (kind) {
                case 0: return Value::makeString(item.toStringValue());
                case 1: return Value::makeInt(static_cast<int32_t>(item.asInt()));
                case 2: return Value::makeBool(item.asBool());
                default:
                    if (kind == 3 ? !item.isObject() : !item.isArray()) {
                        if (required) host.throwException("Lorg/json/JSONException;", "Missing or invalid JSON child");
                        return Value::makeObject(nullptr);
                    }
                    auto child = boxJsonValue(host, item);
                    array->children.emplace(index, child);
                    return child;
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
        return Value::makeString(toJson(toJsonValue(arg(args, 0))));
    });
}

} // namespace tvbox
