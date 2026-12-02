#include "runtime/java_map.h"

#include <algorithm>
#include <string>
#include <vector>

#include "runtime/java_string.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

const Value& arg(const std::vector<Value>& args, size_t index) {
    static const Value empty;
    return index < args.size() ? args[index] : empty;
}

JavaMap* asMap(const Value& value) {
    return dynamic_cast<JavaMap*>(static_cast<JavaObject*>(value.asObject()));
}

std::string keyOf(const Value& value) {
    if (const auto* object = static_cast<const JavaObject*>(value.asObject());
        object && object->class_name == "Ljava/lang/Character;" && object->hasField("value")) {
        // Keep character keys distinct from UTF-8 string keys.
        return "\xff" + std::to_string(object->getField("value").asInt());
    }
    return javaStringOf(value);
}

Value mapKeyValue(InterpreterHost& host, const std::string& key) {
    if (!key.empty() && key.front() == '\xff') {
        return host.callMethod("Ljava/lang/Character;", "valueOf", "(C)Ljava/lang/Character;",
                               {Value::makeInt(str::parseInt(key.substr(1)))});
    }
    return Value::makeString(key);
}

const char* const kMapClasses[] = {
    "Ljava/util/Map;",         "Ljava/util/HashMap;",      "Ljava/util/LinkedHashMap;",
    "Ljava/util/TreeMap;",     "Ljava/util/Hashtable;",    "Ljava/util/concurrent/ConcurrentHashMap;",
    "Ljava/util/concurrent/ConcurrentMap;", "Ljava/util/Collections$EmptyMap;",
};

} // namespace

void registerMapBuiltins(BuiltinRegistry& registry) {
    registry.registerMethod("Ljava/util/Collections;->emptyMap()Ljava/util/Map;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return host.emptyMap();
        });
    for (const auto* accessor : {"getKey", "getValue"}) {
        registry.registerMethod("Ljava/util/Map$Entry;", accessor,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* entry = static_cast<JavaObject*>(arg(args, 0).asObject());
                return entry->getField(name);
            });
    }
    for (const char* class_name : kMapClasses) {
        const std::string cls = class_name;

        registry.registerMethod(cls, "<init>", [](InterpreterHost&, const std::vector<Value>&,
                                                  const std::string&, const std::string&) {
            return Value();
        });
        const auto copy_map = [](InterpreterHost& host, const std::vector<Value>& args,
                                 const std::string&, const std::string&) {
            auto* target = asMap(arg(args, 0));
            const auto* source = asMap(arg(args, 1));
            if (source == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "Map constructor source");
                return Value();
            }
            for (const auto& key : source->keySet()) target->put(key, source->get(key));
            return Value();
        };
        registry.registerMethod(cls + "-><init>(Ljava/util/Map;)V", copy_map);
        if (cls == "Ljava/util/TreeMap;") {
            registry.registerMethod(cls + "-><init>(Ljava/util/SortedMap;)V", copy_map);
        }

        registry.registerMethod(cls, "put", [](InterpreterHost& host, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            if (map == nullptr) return Value::makeObject(nullptr);
            if (map->class_name == "Ljava/util/Collections$EmptyMap;") {
                host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only map");
                return Value();
            }

            const std::string key = keyOf(arg(args, 1));
            Value previous = map->get(key);
            const auto& value = arg(args, 2);
            // A DEX const-zero register passed to put(Object, Object) is a null reference.
            map->put(key, value.type == ValueType::INT && value.asInt() == 0
                ? Value::makeObject(nullptr) : value);
            return previous;
        });

        registry.registerMethod(cls, "putAll", [](InterpreterHost& host, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            JavaMap* target = asMap(arg(args, 0));
            JavaMap* source = asMap(arg(args, args.size() > 1 ? 1 : 0));
            if (target != nullptr && source != nullptr) {
                if (target->class_name == "Ljava/util/Collections$EmptyMap;" && !source->entries.empty()) {
                    host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only map");
                    return Value();
                }
                for (const auto& key : source->keySet()) {
                    target->put(key, source->get(key));
                }
            }
            return Value();
        });

        registry.registerMethod(cls, "get", [](InterpreterHost&, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            if (map == nullptr) return Value::makeObject(nullptr);

            Value value = map->get(keyOf(arg(args, 1)));
            if (value.type == ValueType::VOID) return Value::makeObject(nullptr);
            return value;
        });

        registry.registerMethod(cls, "getOrDefault", [](InterpreterHost&,
                                                        const std::vector<Value>& args,
                                                        const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            if (map == nullptr) return arg(args, 2);

            Value value = map->get(keyOf(arg(args, 1)));
            if (value.type == ValueType::VOID) return arg(args, 2);
            return value;
        });

        registry.registerMethod(cls, "containsKey", [](InterpreterHost&,
                                                       const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            return Value::makeBool(map != nullptr && map->containsKey(keyOf(arg(args, 1))));
        });

        registry.registerMethod(cls, "containsValue", [](InterpreterHost&,
                                                         const std::vector<Value>& args,
                                                         const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            if (map == nullptr) return Value::makeBool(false);

            const std::string target = keyOf(arg(args, 1));
            for (const auto& entry : map->entries) {
                if (keyOf(entry.second) == target) return Value::makeBool(true);
            }
            return Value::makeBool(false);
        });

        registry.registerMethod(cls, "remove", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            if (map == nullptr) return Value::makeObject(nullptr);

            const std::string key = keyOf(arg(args, 1));
            Value previous = map->get(key);
            map->remove(key);
            return previous;
        });

        registry.registerMethod(cls, "size", [](InterpreterHost&, const std::vector<Value>& args,
                                                const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            return Value::makeInt(map != nullptr ? static_cast<int32_t>(map->entries.size()) : 0);
        });

        registry.registerMethod(cls, "isEmpty", [](InterpreterHost&, const std::vector<Value>& args,
                                                   const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            return Value::makeBool(map == nullptr || map->entries.empty());
        });

        registry.registerMethod(cls, "clear", [](InterpreterHost&, const std::vector<Value>& args,
                                                 const std::string&, const std::string&) {
            if (JavaMap* map = asMap(arg(args, 0))) {
                map->clear();
            }
            return Value();
        });

        // keySet / values 以 List 形式返回，支持 iterator 与 size 遍历
        registry.registerMethod(cls, "keySet", [](InterpreterHost& host,
                                                  const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            JavaList* keys = host.newList();
            if (keys == nullptr) return Value::makeObject(nullptr);
            keys->class_name = "Ljava/util/HashSet;";
            if (map != nullptr) {
                for (const auto& key : map->keySet()) {
                    keys->items.push_back(mapKeyValue(host, key));
                }
            }
            return Value::makeObject(keys);
        });

        registry.registerMethod(cls, "values", [](InterpreterHost& host,
                                                  const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            JavaList* values = host.newList();
            if (values == nullptr) return Value::makeObject(nullptr);
            if (map != nullptr) {
                for (const auto& key : map->keySet()) {
                    values->items.push_back(map->get(key));
                }
            }
            return Value::makeObject(values);
        });

        registry.registerMethod(cls, "entrySet", [](InterpreterHost& host, const std::vector<Value>& args,
                                                   const std::string&, const std::string&) {
            const auto* map = asMap(arg(args, 0));
            auto* entries = host.newList();
            if (map == nullptr) return Value::makeObject(entries);
            entries->class_name = "Ljava/util/LinkedHashSet;";

            for (const auto& key : map->keySet()) {
                auto* item = host.newObject("Ljava/util/Map$Entry;");
                item->setField("getKey", mapKeyValue(host, key));
                item->setField("getValue", map->get(key));
                entries->add(Value::makeObject(item));
            }
            return Value::makeObject(entries);
        });

        registry.registerMethod(cls, "toString", [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            if (map == nullptr) return Value::makeString("{}");

            std::string text = "{";
            bool first = true;
            for (const auto& entry : map->entries) {
                if (!first) text += ", ";
                first = false;
                const auto& key = entry.first;
                text += !key.empty() && key.front() == '\xff'
                    ? str::utf16ToUtf8(std::u16string(1, static_cast<char16_t>(str::parseInt(key.substr(1))))) : key;
                text += "=" + javaStringOf(entry.second);
            }
            text += "}";
            return Value::makeString(text);
        });
    }
}

} // namespace tvbox
