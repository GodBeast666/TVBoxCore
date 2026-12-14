#include "runtime/java_map.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "runtime/java_object.h"
#include "runtime/java_string.h"
#include <optional>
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
    if (const auto* object = static_cast<const JavaObject*>(value.asObject()); object && object->hasField("value")) {
        // These prefixes cannot occur in UTF-8 string keys.
        if (object->class_name == "Ljava/lang/Character;") {
            return "\xff" + std::to_string(object->getField("value").asInt());
        }
        if (object->class_name == "Ljava/lang/Integer;") {
            return "\xffI" + std::to_string(object->getField("value").asInt());
        }
    }
    return javaStringOf(value);
}

// Retain the bridge's existing textual encoding for host-facing keys. Generic
// hash maps must invoke Java hashCode/equals for other reference keys.
std::optional<std::string> mapSlot(InterpreterHost& host, JavaMap& map, const Value& key, bool insert = false) {
    const auto* object = static_cast<const JavaObject*>(key.asObject());
    if ((!object && !javaNullReference(key)) || dynamic_cast<const JavaString*>(object) ||
        (object && (object->class_name == "Ljava/lang/Integer;" || object->class_name == "Ljava/lang/Character;")) ||
        map.class_name == "Ljava/util/TreeMap;") {
        return keyOf(key);
    }
    const Value reference = javaNullReference(key) ? Value::makeObject(nullptr) : key;
    const auto hash = javaObjectHash(host, reference);
    if (host.callFailed()) return std::nullopt;
    // Java callbacks may reenter the map, so do not hold bucket iterators across them.
    for (const auto& slot : map.objectKeySlots(hash)) {
        const auto existing = map.objectKey(slot);
        if (existing.type != ValueType::VOID && javaObjectEquals(host, reference, existing) &&
            !host.callFailed() && map.containsKey(slot)) return slot;
        if (host.callFailed()) return std::nullopt;
    }
    if (insert) return map.addObjectKey(hash, reference);
    return std::nullopt;
}

Value mapKeyValue(InterpreterHost& host, const JavaMap& map, const std::string& key) {
    if (!key.empty() && key.front() == '\xfe') return map.objectKey(key);
    if (key.compare(0, 2, "\xffI") == 0) {
        return host.callMethod("Ljava/lang/Integer;", "valueOf", "(I)Ljava/lang/Integer;",
                               {Value::makeInt(str::parseInt(key.substr(2)))});
    }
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
    // EnumMap：java8.util 的 StreamOpFlag 等类用它在类初始化时构建掩码表，
    // 缺了它遍历永远是空的，取出 Integer 为 null，随后拆箱 NPE。
    "Ljava/util/EnumMap;", "Ljava/util/Properties;",
};

} // namespace

void registerMapBuiltins(BuiltinRegistry& registry) {
    registry.registerMethod("Ljava/util/Collections;->emptyMap()Ljava/util/Map;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return host.emptyMap();
        });
    // Collections.singletonMap / singletonList 的 Map 版：返回只含一个条目的只读映射。
    registry.registerMethod("Ljava/util/Collections;->singletonMap(Ljava/lang/Object;Ljava/lang/Object;)Ljava/util/Map;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* map = host.newMap();
            if (map != nullptr) map->class_name = "Ljava/util/Collections$SingletonMap;";
            if (map != nullptr) {
                const auto slot = mapSlot(host, *map, arg(args, 0), true);
                if (slot) map->put(*slot, arg(args, 1));
            }
            return Value::makeObject(map);
        });
    constexpr auto kUnmodifiableMap = "Ljava/util/Collections$UnmodifiableMap;";
    constexpr auto kUnmodifiableEntry = "Ljava/util/Collections$UnmodifiableMap$UnmodifiableEntrySet$UnmodifiableEntry;";
    constexpr auto kCollections = "Ljava/util/Collections;";
    registry.registerMethod("Ljava/util/Collections;->unmodifiableMap(Ljava/util/Map;)Ljava/util/Map;",
        [kUnmodifiableMap](InterpreterHost& host, const std::vector<Value>& args,
                           const std::string&, const std::string&) {
            if (arg(args, 0).asObject() == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "null unmodifiableMap backing");
                return Value();
            }
            auto* view = host.newObject(kUnmodifiableMap);
            view->setField("backing", args[0]);
            return Value::makeObject(view);
        });
    const auto reject_map_write = [](InterpreterHost& host, const std::vector<Value>&,
                                     const std::string&, const std::string&) {
        host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only map");
        return Value();
    };
    for (const auto* method : {"put", "putAll", "clear", "remove", "putIfAbsent", "compute", "computeIfAbsent",
                               "computeIfPresent", "merge", "replace", "replaceAll"}) {
        registry.registerMethod(kUnmodifiableMap, method, reject_map_write);
    }
    registry.registerMethod(kUnmodifiableEntry, "setValue", reject_map_write);
    for (const auto* accessor : {"getKey", "getValue"}) {
        registry.registerMethod(kUnmodifiableEntry, accessor,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* entry = static_cast<JavaObject*>(arg(args, 0).asObject());
                return host.callInterfaceMethod("Ljava/util/Map$Entry;", name, "()Ljava/lang/Object;",
                                                {entry->getField("backing")});
            });
    }
    for (const auto& member : {
            std::pair{"get", "(Ljava/lang/Object;)Ljava/lang/Object;"},
            std::pair{"getOrDefault", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;"},
            std::pair{"containsKey", "(Ljava/lang/Object;)Z"}, std::pair{"containsValue", "(Ljava/lang/Object;)Z"},
            std::pair{"size", "()I"}, std::pair{"isEmpty", "()Z"}, std::pair{"toString", "()Ljava/lang/String;"},
            std::pair{"entrySet", "()Ljava/util/Set;"}, std::pair{"keySet", "()Ljava/util/Set;"},
            std::pair{"values", "()Ljava/util/Collection;"},
        }) {
        const std::string descriptor = member.second;
        registry.registerMethod(std::string(kUnmodifiableMap) + "->" + member.first + descriptor,
            [descriptor, kCollections, kUnmodifiableEntry](InterpreterHost& host, const std::vector<Value>& args,
                                                          const std::string&, const std::string& method) {
                auto forwarded = args;
                auto* view = static_cast<JavaObject*>(arg(args, 0).asObject());
                forwarded[0] = view->getField("backing");
                const auto result = host.callInterfaceMethod("Ljava/util/Map;", method, descriptor, forwarded);
                if (host.callFailed()) return Value();
                if (method == "keySet") {
                    return host.callMethod(kCollections, "unmodifiableSet", "(Ljava/util/Set;)Ljava/util/Set;", {result});
                }
                if (method == "values") {
                    return host.callMethod(kCollections, "unmodifiableCollection",
                                           "(Ljava/util/Collection;)Ljava/util/Collection;", {result});
                }
                if (method != "entrySet") return result;

                // Match the native map's enumeration snapshot without exposing mutable entries.
                const auto iterator = host.callInterfaceMethod("Ljava/util/Set;", "iterator", "()Ljava/util/Iterator;", {result});
                if (host.callFailed()) return Value();
                auto* entries = host.newList();
                entries->class_name = "Ljava/util/LinkedHashSet;";
                while (host.callInterfaceMethod("Ljava/util/Iterator;", "hasNext", "()Z", {iterator}).asBool() && !host.callFailed()) {
                    const auto value = host.callInterfaceMethod("Ljava/util/Iterator;", "next", "()Ljava/lang/Object;", {iterator});
                    if (host.callFailed()) return Value();
                    auto* entry = host.newObject(kUnmodifiableEntry);
                    entry->setField("backing", value);
                    entries->add(Value::makeObject(entry));
                }
                if (host.callFailed()) return Value();
                return host.callMethod(kCollections, "unmodifiableSet", "(Ljava/util/Set;)Ljava/util/Set;",
                                       {Value::makeObject(entries)});
            });
    }
    constexpr auto kSynchronizedMap = "Ljava/util/Collections$SynchronizedMap;";
    registry.registerMethod("Ljava/util/Collections;->synchronizedMap(Ljava/util/Map;)Ljava/util/Map;",
        [kSynchronizedMap](InterpreterHost& host, const std::vector<Value>& args,
                           const std::string&, const std::string&) {
            if (arg(args, 0).asObject() == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "null synchronizedMap backing");
                return Value();
            }
            auto* view = host.newObject(kSynchronizedMap);
            if (view == nullptr) {
                host.throwException("Ljava/lang/OutOfMemoryError;", "synchronizedMap view");
                return Value();
            }
            // 显式钉住类名：newObject 走 heap 创建时可能保留临时名，
            // 后面的 callInterfaceMethod 依赖真实类名分派到 SynchronizedMap 的转发方法。
            view->class_name = kSynchronizedMap;
            view->setField("backing", args[0]);
            return Value::makeObject(view);
        });
    // Route to the backing object's override (if any), under the same monitor that
    // DEX synchronized blocks on the wrapper acquire.
    for (const auto& member : {
            std::pair{"get", "(Ljava/lang/Object;)Ljava/lang/Object;"},
            std::pair{"getOrDefault", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;"},
            std::pair{"put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;"},
            std::pair{"putAll", "(Ljava/util/Map;)V"},
            std::pair{"remove", "(Ljava/lang/Object;)Ljava/lang/Object;"},
            std::pair{"containsKey", "(Ljava/lang/Object;)Z"},
            std::pair{"containsValue", "(Ljava/lang/Object;)Z"},
            std::pair{"size", "()I"}, std::pair{"isEmpty", "()Z"}, std::pair{"clear", "()V"},
            std::pair{"entrySet", "()Ljava/util/Set;"}, std::pair{"keySet", "()Ljava/util/Set;"},
            std::pair{"values", "()Ljava/util/Collection;"},
        }) {
        const std::string descriptor = member.second;
        registry.registerMethod(std::string(kSynchronizedMap) + "->" + member.first + descriptor,
            [descriptor](InterpreterHost& host, const std::vector<Value>& args,
                         const std::string&, const std::string& method) {
                auto* view = static_cast<JavaObject*>(arg(args, 0).asObject());
                return host.withMonitor(view, [&] {
                    auto forwarded = args;
                    forwarded[0] = view->getField("backing");
                    return host.callInterfaceMethod("Ljava/util/Map;", method, descriptor, forwarded);
                });
            });
    }
    for (const auto* accessor : {"getKey", "getValue"}) {
        registry.registerMethod("Ljava/util/Map$Entry;", accessor,
            [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* entry = static_cast<JavaObject*>(arg(args, 0).asObject());
                return entry->getField(name);
            });
    }
    // Map.Entry.setValue：改条目值并返回旧值。entrySet() 生成的条目带有 entry_map/entry_key，
    // 因此还能同步写回所属 Map（Java 语义要求视图条目写穿透）。
    registry.registerMethod("Ljava/util/Map$Entry;->setValue(Ljava/lang/Object;)Ljava/lang/Object;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* entry = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (entry == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "Map.Entry.setValue");
                return Value();
            }
            const Value previous = entry->getField("getValue");
            const Value updated = arg(args, 1);
            entry->setField("getValue", updated);
            auto* map = asMap(entry->getField("entry_map"));
            const std::string key = javaStringOf(entry->getField("entry_key"));
            if (map != nullptr && !key.empty()) map->put(key, updated);
            return previous;
        });
    registry.registerMethod("Ljava/util/LinkedHashMap;-><init>(IFZ)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* map = asMap(arg(args, 0));
            float factor = arg(args, 2).asFloat();
            if (arg(args, 2).type == ValueType::INT) {
                const auto bits = arg(args, 2).asInt();
                std::memcpy(&factor, &bits, sizeof(factor));
            }
            if (arg(args, 1).asInt() < 0 || !(factor > 0.0f)) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "invalid LinkedHashMap capacity or load factor");
            } else if (map) {
                map->insertion_ordered = true;
                map->access_ordered = arg(args, 3).asBool();
            }
            return Value();
        });
    const auto putEntry = [](InterpreterHost& host, JavaMap& map, const std::string& key, const Value& value) {
        const bool replacing = map.insertion_ordered && map.containsKey(key);
        map.put(key, value);
        if (replacing) {
            map.recordAccess(key);
        } else if (map.insertion_ordered && map.class_name != "Ljava/util/LinkedHashMap;") {
            if (const auto* first = map.eldestKey()) {
                const std::string eldest = *first;
                auto* entry = host.newObject("Ljava/util/Map$Entry;");
                entry->setField("getKey", mapKeyValue(host, map, eldest));
                entry->setField("getValue", map.get(eldest));
                if (host.removeEldestMapEntry(map, Value::makeObject(entry))) map.remove(eldest);
            }
        }
    };
    for (const char* class_name : kMapClasses) {
        const std::string cls = class_name;

        registry.registerMethod(cls, "<init>", [](InterpreterHost&, const std::vector<Value>&,
                                                  const std::string&, const std::string&) {
            return Value();
        });
        // EnumMap(Class)：Java 语义是「以该枚举类型的常量数为容量、遍历按枚举声明顺序」。
        // 这里用插入有序映射承接，JAR 按声明顺序 put 时遍历序即为枚举序。
        registry.registerMethod(cls + "-><init>(Ljava/lang/Class;)V",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&,
               const std::string&) {
                auto* map = asMap(arg(args, 0));
                const auto* type = static_cast<const JavaObject*>(arg(args, 1).asObject());
                if (type == nullptr) {
                    host.throwException("Ljava/lang/NullPointerException;", "EnumMap class");
                    return Value();
                }
                if (map != nullptr) map->insertion_ordered = true;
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
            for (const auto& key : source->keySet()) {
                if (key.empty() || key.front() != '\xfe') target->put(key, source->get(key));
                else if (const auto slot = mapSlot(host, *target, source->objectKey(key), true))
                    target->put(*slot, source->get(key));
                if (host.callFailed()) break;
            }
            return Value();
        };
        registry.registerMethod(cls + "-><init>(Ljava/util/Map;)V", copy_map);
        if (cls == "Ljava/util/TreeMap;") {
            registry.registerMethod(cls + "-><init>(Ljava/util/SortedMap;)V", copy_map);
        }

        registry.registerMethod(cls, "put", [putEntry](InterpreterHost& host, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            if (map == nullptr) return Value::makeObject(nullptr);
            if (map->class_name == "Ljava/util/Collections$EmptyMap;") {
                host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only map");
                return Value();
            }

            const auto slot = mapSlot(host, *map, arg(args, 1), true);
            if (!slot) return Value::makeObject(nullptr);
            Value previous = map->get(*slot);
            const auto& value = arg(args, 2);
            // A DEX const-zero register passed to put(Object, Object) is a null reference.
            putEntry(host, *map, *slot, value.type == ValueType::INT && value.asInt() == 0
                ? Value::makeObject(nullptr) : value);
            return previous.type == ValueType::VOID ? Value::makeObject(nullptr) : previous;
        });

        registry.registerMethod(cls, "putAll", [putEntry](InterpreterHost& host, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            JavaMap* target = asMap(arg(args, 0));
            JavaMap* source = asMap(arg(args, args.size() > 1 ? 1 : 0));
            if (target != nullptr && source != nullptr) {
                if (target->class_name == "Ljava/util/Collections$EmptyMap;" && !source->entries.empty()) {
                    host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only map");
                    return Value();
                }
                for (const auto& key : source->keySet()) {
                    if (key.empty() || key.front() != '\xfe') putEntry(host, *target, key, source->get(key));
                    else if (const auto slot = mapSlot(host, *target, source->objectKey(key), true))
                        putEntry(host, *target, *slot, source->get(key));
                    if (host.callFailed()) break;
                }
            }
            return Value();
        });

        registry.registerMethod(cls, "get", [](InterpreterHost& host, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            if (map == nullptr) return Value::makeObject(nullptr);

            const auto slot = mapSlot(host, *map, arg(args, 1));
            Value value = slot ? map->get(*slot) : Value();
            if (value.type != ValueType::VOID) map->recordAccess(*slot);
            if (value.type == ValueType::VOID) return Value::makeObject(nullptr);
            return value;
        });

        registry.registerMethod(cls, "getOrDefault", [](InterpreterHost& host,
                                                        const std::vector<Value>& args,
                                                        const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            if (map == nullptr) return arg(args, 2);

            const auto slot = mapSlot(host, *map, arg(args, 1));
            Value value = slot ? map->get(*slot) : Value();
            if (value.type != ValueType::VOID) map->recordAccess(*slot);
            if (value.type == ValueType::VOID) return arg(args, 2);
            return value;
        });

        registry.registerMethod(cls, "containsKey", [](InterpreterHost& host,
                                                       const std::vector<Value>& args,
                                                       const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            const auto slot = map ? mapSlot(host, *map, arg(args, 1)) : std::nullopt;
            return Value::makeBool(slot && map->containsKey(*slot));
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

        registry.registerMethod(cls, "remove", [](InterpreterHost& host, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            JavaMap* map = asMap(arg(args, 0));
            if (map == nullptr) return Value::makeObject(nullptr);

            const auto slot = mapSlot(host, *map, arg(args, 1));
            if (!slot) return Value::makeObject(nullptr);
            Value previous = map->get(*slot);
            map->remove(*slot);
            return previous.type == ValueType::VOID ? Value::makeObject(nullptr) : previous;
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
                    keys->items.push_back(mapKeyValue(host, *map, key));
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
                item->setField("getKey", mapKeyValue(host, *map, key));
                item->setField("getValue", map->get(key));
                item->setField("entry_map", Value::makeObject(const_cast<JavaMap*>(map)));
                item->setField("entry_key", Value::makeString(key));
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
                if (key.compare(0, 2, "\xffI") == 0) text += key.substr(2);
                else if (!key.empty() && key.front() == '\xfe') {
                    const auto original = map->objectKey(key);
                    text += original.isNull() ? "null" : javaStringOf(original);
                } else if (!key.empty() && key.front() == '\xff') {
                    text += str::utf16ToUtf8(std::u16string(1, static_cast<char16_t>(str::parseInt(key.substr(1)))));
                } else text += key;
                text += "=" + javaStringOf(entry.second);
            }
            text += "}";
            return Value::makeString(text);
        });
    }
}

} // namespace tvbox
