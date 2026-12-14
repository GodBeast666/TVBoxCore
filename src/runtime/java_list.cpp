#include "runtime/java_list.h"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <vector>

#include "runtime/java_object.h"
#include "runtime/java_string.h"
#include "utils/string_utils.h"

namespace tvbox {

namespace {

const Value& arg(const std::vector<Value>& args, size_t index) {
    static const Value empty;
    return index < args.size() ? args[index] : empty;
}

JavaList* asList(const Value& value) {
    return dynamic_cast<JavaList*>(static_cast<JavaObject*>(value.asObject()));
}

constexpr auto kReverseComparator = "Ljava/util/Collections$ReverseComparator;";

int compareNaturally(InterpreterHost& host, const Value& left, const Value& right) {
    const auto* l = static_cast<JavaObject*>(left.asObject());
    const auto* r = static_cast<JavaObject*>(right.asObject());
    if (left.isNull() || right.isNull() || left.type == ValueType::VOID || right.type == ValueType::VOID ||
            (left.type == ValueType::INT && left.asInt() == 0) ||
            (right.type == ValueType::INT && right.asInt() == 0)) {
        host.throwException("Ljava/lang/NullPointerException;", "Natural ordering element");
        return 0;
    }
    const bool left_string = left.type == ValueType::STRING || dynamic_cast<const JavaString*>(l);
    const bool right_string = right.type == ValueType::STRING || dynamic_cast<const JavaString*>(r);
    if (left_string && right_string) {
        std::u16string left_scratch, right_scratch;
        if (left.type != ValueType::STRING) left_scratch = str::utf8ToUtf16(javaStringOf(left));
        if (right.type != ValueType::STRING) right_scratch = str::utf8ToUtf16(javaStringOf(right));
        const auto& a = left.type == ValueType::STRING ? left.stringUnits(left_scratch) : left_scratch;
        const auto& b = right.type == ValueType::STRING ? right.stringUnits(right_scratch) : right_scratch;
        return a.compare(b);
    }
    if (l && l->class_name != "Ljava/lang/String;" && !left_string) {
        const std::string_view type = l->class_name;
        const bool floating = type == "Ljava/lang/Double;" || type == "Ljava/lang/Float;";
        const bool integral = type == "Ljava/lang/Byte;" || type == "Ljava/lang/Short;" ||
            type == "Ljava/lang/Integer;" || type == "Ljava/lang/Long;" ||
            type == "Ljava/lang/Character;" || type == "Ljava/lang/Boolean;";
        if (!floating && !integral) {
            return host.callInterfaceMethod("Ljava/lang/Comparable;", "compareTo", "(Ljava/lang/Object;)I",
                                            {left, right}).asInt();
        }
        if (r && r->class_name == type) {
            const auto a = l->getField("value"), b = r->getField("value");
            if (integral) return (a.asLong() > b.asLong()) - (a.asLong() < b.asLong());
            const double x = a.asDouble(), y = b.asDouble();
            if (x != y) {
                if (std::isnan(x) || std::isnan(y)) return int(std::isnan(x)) - int(std::isnan(y));
                return x < y ? -1 : 1;
            }
            return int(std::signbit(y)) - int(std::signbit(x));
        }
    }
    host.throwException("Ljava/lang/ClassCastException;", "Natural ordering element types");
    return 0;
}

// Sort a snapshot: Java comparator callbacks may throw or re-enter the runtime.
bool sortObjects(InterpreterHost& host, std::vector<Value>& ordered, const Value& comparator) {
    struct ComparisonFailed {};
    try {
        std::stable_sort(ordered.begin(), ordered.end(), [&](const Value& left, const Value& right) {
            const auto cmp = !comparator.asObject() ? compareNaturally(host, left, right) :
                host.callInterfaceMethod("Ljava/util/Comparator;", "compare",
                    "(Ljava/lang/Object;Ljava/lang/Object;)I",
                    {comparator, left, right}).asInt();
            if (host.callFailed()) throw ComparisonFailed{};
            return cmp < 0;
        });
    } catch (const ComparisonFailed&) {
        return false;
    }
    return true;
}

JavaArrayDeque* asDeque(const Value& value) {
    return dynamic_cast<JavaArrayDeque*>(static_cast<JavaObject*>(value.asObject()));
}

constexpr auto kUnmodifiableList = "Ljava/util/Collections$UnmodifiableList;";
constexpr auto kUnmodifiableCollection = "Ljava/util/Collections$UnmodifiableCollection;";
constexpr auto kUnmodifiableSet = "Ljava/util/Collections$UnmodifiableSet;";
constexpr auto kUnmodifiableIterator = "Ljava/util/Collections$UnmodifiableCollection$1;";

void registerUnmodifiableCollections(BuiltinRegistry& registry) {
    const auto register_view = [&](const char* signature, const char* owner) {
        registry.registerMethod(signature,
            [owner](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                const auto& backing = arg(args, 0);
                if (backing.asObject() == nullptr) {
                    host.throwException("Ljava/lang/NullPointerException;", "null collection backing");
                    return Value();
                }
                auto* view = host.newObject(owner);
                view->setField("backing", backing);
                return Value::makeObject(view);
            });
    };
    register_view("Ljava/util/Collections;->unmodifiableList(Ljava/util/List;)Ljava/util/List;", kUnmodifiableList);
    register_view("Ljava/util/Collections;->unmodifiableCollection(Ljava/util/Collection;)Ljava/util/Collection;",
                  kUnmodifiableCollection);
    register_view("Ljava/util/Collections;->unmodifiableSet(Ljava/util/Set;)Ljava/util/Set;", kUnmodifiableSet);
    const auto register_read = [&](const std::string& owner, const std::string& name,
                                   const std::string& descriptor) {
        registry.registerMethod(owner + "->" + name + descriptor,
            [descriptor](InterpreterHost& host, const std::vector<Value>& args,
                         const std::string&, const std::string& method) {
                auto forwarded = args;
                const auto* view = static_cast<JavaObject*>(arg(args, 0).asObject());
                if (!view) return Value();
                forwarded[0] = view->getField("backing");
                const auto* backing = static_cast<JavaObject*>(forwarded[0].asObject());
                if (!backing) return Value();
                const auto result = host.callMethod(backing->class_name, method, descriptor, forwarded);
                if (method != "iterator" || result.asObject() == nullptr) return result;
                auto* iterator = host.newObject(kUnmodifiableIterator);
                iterator->setField("backing", result);
                return Value::makeObject(iterator);
            });
    };
    for (const char* owner : {kUnmodifiableList, kUnmodifiableSet, kUnmodifiableCollection}) {
        register_read(owner, "size", "()I");
        register_read(owner, "isEmpty", "()Z");
        register_read(owner, "contains", "(Ljava/lang/Object;)Z");
        register_read(owner, "toString", "()Ljava/lang/String;");
        register_read(owner, "toArray", "()[Ljava/lang/Object;");
        register_read(owner, "toArray", "([Ljava/lang/Object;)[Ljava/lang/Object;");
        register_read(owner, "iterator", "()Ljava/util/Iterator;");
    }
    register_read(kUnmodifiableList, "get", "(I)Ljava/lang/Object;");
    register_read(kUnmodifiableList, "indexOf", "(Ljava/lang/Object;)I");
    register_read(kUnmodifiableIterator, "hasNext", "()Z");
    register_read(kUnmodifiableIterator, "next", "()Ljava/lang/Object;");

    const auto reject_write = [](InterpreterHost& host, const std::vector<Value>&,
                                 const std::string&, const std::string&) {
        host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only collection");
        return Value();
    };
    for (const char* method : {"add", "addAll", "clear", "remove", "removeAll", "removeIf", "replaceAll",
                              "retainAll", "set", "sort"}) {
        registry.registerMethod(kUnmodifiableList, method, reject_write);
        registry.registerMethod(kUnmodifiableSet, method, reject_write);
        registry.registerMethod(kUnmodifiableCollection, method, reject_write);
    }
    registry.registerMethod(kUnmodifiableIterator, "remove()V", reject_write);
}

constexpr char kCopyOnWriteList[] = "Ljava/util/concurrent/CopyOnWriteArrayList;";
constexpr char kSnapshotIterator[] = "Ljava/util/concurrent/CopyOnWriteArrayList$COWIterator;";

const char* const kListClasses[] = {
    kCopyOnWriteList,
    "Ljava/util/List;",       "Ljava/util/ArrayList;",  "Ljava/util/LinkedList;",
    "Ljava/util/Vector;",     "Ljava/util/Stack;",      "Ljava/util/Collection;",
    "Ljava/lang/Iterable;",
    "Ljava/util/Arrays$ArrayList;",
    "Ljava/util/Set;",        "Ljava/util/HashSet;",    "Ljava/util/LinkedHashSet;",
    "Ljava/util/TreeSet;",
};

bool canResize(InterpreterHost& host, const JavaList& list) {
    if (!list.fixed_size) return true;
    host.throwException("Ljava/lang/UnsupportedOperationException;", "fixed-size list");
    return false;
}

bool isHashSet(const JavaList& list) {
    return list.class_name == "Ljava/util/HashSet;" || list.class_name == "Ljava/util/LinkedHashSet;";
}

bool collectionContains(const JavaList& list, const Value& value) {
    const auto* object = static_cast<const JavaObject*>(value.asObject());
    const bool is_string = value.type == ValueType::STRING || dynamic_cast<const JavaString*>(object);
    return std::any_of(list.items.begin(), list.items.end(), [&](const Value& item) {
        const auto* member = static_cast<const JavaObject*>(item.asObject());
        if (is_string) {
            return (item.type == ValueType::STRING || dynamic_cast<const JavaString*>(member)) &&
                javaStringOf(value) == javaStringOf(item);
        }
        if (object != nullptr) return object->equals(member);
        return value.isNull() && item.isNull();
    });
}

bool appendCollection(JavaList& target, const JavaList& source) {
    if (isHashSet(target)) {
        if (&target == &source) return false;
        bool changed = false;
        for (const auto& item : source.items) {
            if (!collectionContains(target, item)) {
                target.items.push_back(item);
                changed = true;
            }
        }
        return changed;
    }
    if (&target == &source) {
        const auto items = source.items;
        target.items.insert(target.items.end(), items.begin(), items.end());
    } else {
        target.items.insert(target.items.end(), source.items.begin(), source.items.end());
    }
    return !source.items.empty();
}

void registerObjectStreams(BuiltinRegistry& registry) {
    const std::string stream = "Ljava/util/stream/Stream;";
    const std::string collector = "Ljava/util/stream/Collector;";
    const std::string collectors = "Ljava/util/stream/Collectors;->";
    const std::string spliterator = "Ljava/util/Spliterator;";
    const auto object = [](const Value& v) { return static_cast<JavaObject*>(v.asObject()); };
    registry.registerMethod("Ljava/util/Spliterators;->spliteratorUnknownSize(Ljava/util/Iterator;I)" + spliterator,
        [object, spliterator](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (!object(arg(args, 0))) {
                host.throwException("Ljava/lang/NullPointerException;", "Spliterator iterator");
                return Value();
            }
            auto* source = host.newObject(spliterator);
            source->setField("iterator", args[0]);
            return Value::makeObject(source);
        });
    registry.registerMethod("Ljava/util/stream/StreamSupport;->stream(" + spliterator + "Z)" + stream,
        [object, stream](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* source = object(arg(args, 0));
            if (!source || !source->hasField("iterator")) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Unsupported spliterator");
                return Value();
            }
            auto* result = host.newObject(stream);
            result->setField("iterator", source->getField("iterator"));
            return Value::makeObject(result);
        });
    for (const auto* name : {"filter", "map"}) {
        const bool filter = std::string_view(name) == "filter";
        registry.registerMethod(stream + "->" + name + "(Ljava/util/function/" + (filter ? "Predicate;" : "Function;") + ")" + stream,
            [object, stream, filter](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* previous = object(arg(args, 0));
                if (previous->getField("used").asBool()) {
                    host.throwException("Ljava/lang/IllegalStateException;", "Stream has already been used");
                    return Value();
                }
                if (!object(arg(args, 1))) {
                    host.throwException("Ljava/lang/NullPointerException;", "Stream operation");
                    return Value();
                }
                previous->setField("used", Value::makeBool(true));
                auto* stage = host.newObject(stream);
                stage->setField("previous", args[0]);
                stage->setField("callback", args[1]);
                stage->setField("filter", Value::makeBool(filter));
                return Value::makeObject(stage);
            });
    }
    for (const auto& [signature, field] : {
             std::pair<std::string, std::string>{"toList()", ""},
             {"toCollection(Ljava/util/function/Supplier;)", "supplier"},
             {"collectingAndThen(" + collector + "Ljava/util/function/Function;)", "downstream"}}) {
        registry.registerMethod(collectors + signature + collector,
            [collector, field = field, object](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                for (const auto& value : args) {
                    if (!object(value)) {
                        host.throwException("Ljava/lang/NullPointerException;", "Collector argument");
                        return Value();
                    }
                }
                auto* result = host.newObject(collector);
                if (!field.empty()) result->setField(field, args[0]);
                if (field == "downstream") result->setField("finisher", args[1]);
                return Value::makeObject(result);
            });
    }
    const std::string optional = "Ljava/util/Optional;";
    registry.registerMethod(optional + "->orElse(Ljava/lang/Object;)Ljava/lang/Object;",
        [object](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* value = object(arg(args, 0));
            return value->hasField("value") ? value->getField("value") : arg(args, 1);
        });
    const auto terminal = [object, optional](InterpreterHost& host, const std::vector<Value>& args,
                                             const std::string&, const std::string& method) {
        auto* current = object(arg(args, 0));
        const bool for_each = method == "forEach" || method == "forEachOrdered";
        if (!current || (for_each && !object(arg(args, 1)))) {
            host.throwException("Ljava/lang/NullPointerException;", !current ? "Stream receiver" : "Stream consumer");
            return Value();
        }
        if (current->getField("used").asBool()) {
            host.throwException("Ljava/lang/IllegalStateException;", "Stream has already been used");
            return Value();
        }
        current->setField("used", Value::makeBool(true));
        std::vector<const JavaObject*> operations;
        for (; current->hasField("previous"); current = object(current->getField("previous"))) {
            operations.push_back(current);
        }
        const auto iterator = current->getField("iterator");
        const bool first = method == "findFirst";
        Value result;
        std::vector<Value> finishers;
        if (first) {
            result = Value::makeObject(host.newObject(optional));
        } else if (!for_each) {
            auto* spec = object(arg(args, 1));
            if (!spec) {
                host.throwException("Ljava/lang/NullPointerException;", "Stream collector");
                return Value();
            }
            for (; spec->hasField("downstream"); spec = object(spec->getField("downstream"))) {
                finishers.push_back(spec->getField("finisher"));
            }
            result = spec->hasField("supplier") ? host.callInterfaceMethod("Ljava/util/function/Supplier;", "get",
                "()Ljava/lang/Object;", {spec->getField("supplier")}) : Value::makeObject(host.newList());
            if (host.callFailed()) return Value();
        }
        while (host.callInterfaceMethod("Ljava/util/Iterator;", "hasNext", "()Z", {iterator}).asBool()) {
            auto item = host.callInterfaceMethod("Ljava/util/Iterator;", "next", "()Ljava/lang/Object;", {iterator});
            if (host.callFailed()) return Value();
            bool keep = true;
            for (auto it = operations.rbegin(); it != operations.rend() && keep; ++it) {
                const auto callback = (*it)->getField("callback");
                if ((*it)->getField("filter").asBool()) {
                    keep = host.callInterfaceMethod("Ljava/util/function/Predicate;", "test",
                                                   "(Ljava/lang/Object;)Z", {callback, item}).asBool();
                } else {
                    item = host.callInterfaceMethod("Ljava/util/function/Function;", "apply",
                                                   "(Ljava/lang/Object;)Ljava/lang/Object;", {callback, item});
                }
                if (host.callFailed()) return Value();
            }
            if (!keep) continue;
            if (first) {
                if (item.isNull()) {
                    host.throwException("Ljava/lang/NullPointerException;", "Stream.findFirst element");
                    return Value();
                }
                object(result)->setField("value", item);
                break;
            }
            if (for_each) {
                host.callInterfaceMethod("Ljava/util/function/Consumer;", "accept", "(Ljava/lang/Object;)V", {args[1], item});
            } else {
                host.callInterfaceMethod("Ljava/util/Collection;", "add", "(Ljava/lang/Object;)Z", {result, item});
            }
            if (host.callFailed()) return Value();
        }
        if (host.callFailed()) return Value();
        for (auto it = finishers.rbegin(); it != finishers.rend(); ++it) {
            result = host.callInterfaceMethod("Ljava/util/function/Function;", "apply",
                                              "(Ljava/lang/Object;)Ljava/lang/Object;", {*it, result});
            if (host.callFailed()) return Value();
        }
        return result;
    };
    // Stream.parallel()/sequential()/unordered()：桌面上都是同一顺序流，原样返回。
    // DEX 里的声明返回 BaseStream 而不是 Stream，按"类+方法名"注册以忽略返回类型差异。
    for (const char* method : {"parallel", "sequential", "unordered"}) {
        registry.registerMethod(stream, method,
            [object](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* receiver = object(arg(args, 0));
                if (receiver == nullptr) {
                    host.throwException("Ljava/lang/NullPointerException;", "Stream receiver");
                    return Value();
                }
                return arg(args, 0);
            });
    }
    registry.registerMethod(stream, "isParallel",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeBool(false);
        });
    registry.registerMethod(stream + "->count()J",
        [object](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* current = object(arg(args, 0));
            if (current == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "Stream receiver");
                return Value();
            }
            std::vector<const JavaObject*> operations;
            for (; current->hasField("previous"); current = object(current->getField("previous")))
                operations.push_back(current);
            const auto iterator = current->getField("iterator");
            int64_t count = 0;
            while (host.callInterfaceMethod("Ljava/util/Iterator;", "hasNext", "()Z", {iterator}).asBool()) {
                auto item = host.callInterfaceMethod("Ljava/util/Iterator;", "next",
                                                     "()Ljava/lang/Object;", {iterator});
                if (host.callFailed()) return Value();
                bool keep = true;
                for (auto it = operations.rbegin(); it != operations.rend() && keep; ++it) {
                    const auto callback = (*it)->getField("callback");
                    if ((*it)->getField("filter").asBool()) {
                        keep = host.callInterfaceMethod("Ljava/util/function/Predicate;", "test",
                                                        "(Ljava/lang/Object;)Z", {callback, item}).asBool();
                    } else {
                        item = host.callInterfaceMethod("Ljava/util/function/Function;", "apply",
                                                        "(Ljava/lang/Object;)Ljava/lang/Object;", {callback, item});
                    }
                    if (host.callFailed()) return Value();
                }
                if (keep) ++count;
            }
            if (host.callFailed()) return Value();
            return Value::makeLong(count);
        });
    registry.registerMethod(stream + "->forEach(Ljava/util/function/Consumer;)V", terminal);
    registry.registerMethod(stream + "->forEachOrdered(Ljava/util/function/Consumer;)V", terminal);
    registry.registerMethod(stream + "->findFirst()" + optional, terminal);
    registry.registerMethod(stream + "->collect(" + collector + ")Ljava/lang/Object;", terminal);

    // Collection/List.stream()：以集合自身的 iterator() 建立基础 Stream。
    const auto makeStream = [object, stream](InterpreterHost& host, const std::vector<Value>& args,
                                             const std::string&, const std::string&) {
        auto* source = object(arg(args, 0));
        if (source == nullptr) {
            host.throwException("Ljava/lang/NullPointerException;", "Collection.stream receiver");
            return Value();
        }
        const auto iterator = host.callMethod(source->class_name, "iterator",
                                              "()Ljava/util/Iterator;", {arg(args, 0)});
        if (host.callFailed() || object(iterator) == nullptr) return Value();
        auto* result = host.newObject(stream);
        result->setField("iterator", iterator);
        return Value::makeObject(result);
    };
    for (const char* cls : kListClasses) {
        registry.registerMethod(std::string(cls) + "->stream()" + stream, makeStream);
    }

    // anyMatch / allMatch / noneMatch：按 Stream 语义短路求值。
    const auto matchTerminal = [object](InterpreterHost& host, const std::vector<Value>& args,
                                        const std::string&, const std::string& method) -> Value {
        auto* current = object(arg(args, 0));
        if (current == nullptr) {
            host.throwException("Ljava/lang/NullPointerException;", "Stream receiver");
            return Value();
        }
        if (current->getField("used").asBool()) {
            host.throwException("Ljava/lang/IllegalStateException;", "Stream has already been used");
            return Value();
        }
        current->setField("used", Value::makeBool(true));
        std::vector<const JavaObject*> operations;
        for (; current->hasField("previous"); current = object(current->getField("previous")))
            operations.push_back(current);
        const auto iterator = current->getField("iterator");
        const auto predicate = arg(args, 1);
        if (object(predicate) == nullptr) {
            host.throwException("Ljava/lang/NullPointerException;", "Stream predicate");
            return Value();
        }
        const bool any = method == "anyMatch";
        const bool none = method == "noneMatch";
        while (host.callInterfaceMethod("Ljava/util/Iterator;", "hasNext", "()Z", {iterator}).asBool()) {
            auto item = host.callInterfaceMethod("Ljava/util/Iterator;", "next",
                                                 "()Ljava/lang/Object;", {iterator});
            if (host.callFailed()) return Value();
            bool keep = true;
            for (auto it = operations.rbegin(); it != operations.rend() && keep; ++it) {
                const auto callback = (*it)->getField("callback");
                if ((*it)->getField("filter").asBool()) {
                    keep = host.callInterfaceMethod("Ljava/util/function/Predicate;", "test",
                                                    "(Ljava/lang/Object;)Z", {callback, item}).asBool();
                } else {
                    item = host.callInterfaceMethod("Ljava/util/function/Function;", "apply",
                                                    "(Ljava/lang/Object;)Ljava/lang/Object;", {callback, item});
                }
                if (host.callFailed()) return Value();
            }
            if (!keep) continue;
            const bool matched = host.callInterfaceMethod("Ljava/util/function/Predicate;", "test",
                                                          "(Ljava/lang/Object;)Z", {predicate, item}).asBool();
            if (host.callFailed()) return Value();
            if (matched && any) return Value::makeBool(true);
            if (matched && none) return Value::makeBool(false);
            if (!matched && !any && !none) return Value::makeBool(false);
        }
        if (host.callFailed()) return Value();
        // 流耗尽：anyMatch=false；allMatch/noneMatch=true。
        return Value::makeBool(!any);
    };
    for (const char* method : {"anyMatch", "allMatch", "noneMatch"}) {
        registry.registerMethod(stream + "->" + method + "(Ljava/util/function/Predicate;)Z", matchTerminal);
    }
}

} // namespace

JavaIterator::JavaIterator(JavaList* list)
    : JavaObject("Ljava/util/Iterator;"), source(list) {}

bool JavaIterator::hasNext() const {
    return source != nullptr && index < source->items.size();
}

Value JavaIterator::next(InterpreterHost&) {
    if (!hasNext()) return Value::makeObject(nullptr);
    return source->items[index++];
}

void registerListBuiltins(BuiltinRegistry& registry) {
    registerUnmodifiableCollections(registry);
    registerObjectStreams(registry);

    const std::string linked = "Ljava/util/LinkedList;->";
    for (const std::string method : {"poll", "pollFirst", "pollLast", "peek", "peekFirst", "peekLast",
                                     "element", "getFirst", "getLast", "removeFirst", "removeLast", "pop"}) {
        registry.registerMethod(linked + method + "()Ljava/lang/Object;",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* list = asList(arg(args, 0));
                const bool peek = name.rfind("peek", 0) == 0;
                if (!list || list->items.empty()) {
                    if (peek || name.rfind("poll", 0) == 0) return Value::makeObject(nullptr);
                    host.throwException("Ljava/util/NoSuchElementException;", "LinkedList is empty");
                    return Value();
                }
                const auto pos = name.find("Last") != name.npos ? list->items.end() - 1 : list->items.begin();
                const Value item = *pos;
                if (!peek && name != "element" && name != "getFirst" && name != "getLast") list->items.erase(pos);
                return item;
            });
    }
    for (const std::string method : {"offer", "offerFirst", "offerLast", "addFirst", "addLast", "push"}) {
        const bool offer = method.rfind("offer", 0) == 0;
        registry.registerMethod(linked + method + "(Ljava/lang/Object;)" + (offer ? "Z" : "V"),
            [offer](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* list = asList(arg(args, 0));
                if (!list) return Value();
                if (name == "push" || name == "offerFirst" || name == "addFirst") list->items.insert(list->items.begin(), args[1]);
                else list->items.push_back(args[1]);
                return offer ? Value::makeBool(true) : Value();
            });
    }
    const std::string deque = "Ljava/util/ArrayDeque;->";
    const auto deque_constructor = [](InterpreterHost&, const std::vector<Value>&,
                                      const std::string&, const std::string&) { return Value(); };
    registry.registerMethod(deque + "<init>()V", deque_constructor);
    registry.registerMethod(deque + "<init>(I)V", deque_constructor);
    registry.registerMethod(deque + "size()I",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* queue = asDeque(arg(args, 0));
            return Value::makeInt(queue ? static_cast<int32_t>(queue->items.size()) : 0);
        });
    registry.registerMethod(deque + "isEmpty()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* queue = asDeque(arg(args, 0));
            return Value::makeBool(!queue || queue->items.empty());
        });
    const auto add_end = [](InterpreterHost& host, const std::vector<Value>& args,
                           const std::string&, const std::string& name) {
        auto* queue = asDeque(arg(args, 0));
        if (!queue) return Value();
        const auto& item = arg(args, 1);
        if (item.isNull() || (item.type == ValueType::INT && item.asInt() == 0)) {
            host.throwException("Ljava/lang/NullPointerException;", "ArrayDeque element");
            return Value();
        }
        if (name == "addFirst") queue->items.push_front(item);
        else queue->items.push_back(item);
        return Value();
    };
    registry.registerMethod(deque + "addFirst(Ljava/lang/Object;)V", add_end);
    registry.registerMethod(deque + "addLast(Ljava/lang/Object;)V", add_end);
    registry.registerMethod(deque + "addAll(Ljava/util/Collection;)Z",
        [add_end](InterpreterHost& host, const std::vector<Value>& args,
                  const std::string& owner, const std::string&) {
            const auto& target = arg(args, 0);
            const auto& source = arg(args, 1);
            if (!source.asObject()) {
                host.throwException("Ljava/lang/NullPointerException;", "ArrayDeque.addAll source");
                return Value();
            }
            bool changed = false;
            const auto append = [&](const Value& item) {
                add_end(host, {target, item}, owner, "addLast");
                if (host.callFailed()) return false;
                changed = true;
                return true;
            };
            if (const auto* list = asList(source)) {
                for (const auto& item : list->items) if (!append(item)) return Value();
            } else if (const auto* queue = asDeque(source)) {
                // Append the original range only, even when source and target alias.
                const size_t count = queue->items.size();
                for (size_t i = 0; i < count; ++i) {
                    if (!append(queue->items[i])) return Value();
                }
            } else {
                const auto iterator = host.callInterfaceMethod("Ljava/util/Collection;", "iterator",
                    "()Ljava/util/Iterator;", {source});
                if (host.callFailed()) return Value();
                if (!iterator.asObject()) {
                    host.throwException("Ljava/lang/NullPointerException;", "Collection.iterator returned null");
                    return Value();
                }
                while (host.callInterfaceMethod("Ljava/util/Iterator;", "hasNext", "()Z", {iterator}).asBool()) {
                    const auto item = host.callInterfaceMethod("Ljava/util/Iterator;", "next",
                                                              "()Ljava/lang/Object;", {iterator});
                    if (host.callFailed() || !append(item)) return Value();
                }
                if (host.callFailed()) return Value();
            }
            return Value::makeBool(changed);
        });
    const auto remove_end = [](InterpreterHost& host, const std::vector<Value>& args,
                              const std::string&, const std::string& name) {
        auto* queue = asDeque(arg(args, 0));
        if (!queue || queue->items.empty()) {
            if (name == "pollFirst" || name == "pollLast") return Value::makeObject(nullptr);
            host.throwException("Ljava/util/NoSuchElementException;", "ArrayDeque is empty");
            return Value();
        }
        if (name == "removeFirst" || name == "pollFirst") {
            const auto item = queue->items.front();
            queue->items.pop_front();
            return item;
        }
        const auto item = queue->items.back();
        queue->items.pop_back();
        return item;
    };
    registry.registerMethod(deque + "removeFirst()Ljava/lang/Object;", remove_end);
    registry.registerMethod(deque + "removeLast()Ljava/lang/Object;", remove_end);
    registry.registerMethod(deque + "pollFirst()Ljava/lang/Object;", remove_end);
    registry.registerMethod(deque + "pollLast()Ljava/lang/Object;", remove_end);
    // push/pop/peek 是 Deque 的标准栈语义（都在队首操作），大量 JAR 与 java8.util 依赖它们。
    registry.registerMethod(deque + "push(Ljava/lang/Object;)V",
        [add_end](InterpreterHost& host, const std::vector<Value>& args,
                  const std::string& owner, const std::string&) {
            if (!asDeque(arg(args, 0))) return Value();
            return add_end(host, args, owner, "addFirst");
        });
    registry.registerMethod(deque + "pop()Ljava/lang/Object;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* queue = asDeque(arg(args, 0));
            if (!queue) return Value::makeObject(nullptr);
            if (queue->items.empty()) return Value::makeObject(nullptr);
            const auto item = queue->items.front();
            queue->items.pop_front();
            return item;
        });
    registry.registerMethod(deque + "peek()Ljava/lang/Object;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* queue = asDeque(arg(args, 0));
            return queue == nullptr || queue->items.empty() ? Value::makeObject(nullptr) : queue->items.front();
        });
    registry.registerMethod(deque + "peekFirst()Ljava/lang/Object;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* queue = asDeque(arg(args, 0));
            return queue == nullptr || queue->items.empty() ? Value::makeObject(nullptr) : queue->items.front();
        });
    registry.registerMethod(deque + "peekLast()Ljava/lang/Object;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* queue = asDeque(arg(args, 0));
            return queue == nullptr || queue->items.empty() ? Value::makeObject(nullptr) : queue->items.back();
        });
    registry.registerMethod(deque + "poll()Ljava/lang/Object;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* queue = asDeque(arg(args, 0));
            if (queue == nullptr || queue->items.empty()) return Value::makeObject(nullptr);
            const auto item = queue->items.front();
            queue->items.pop_front();
            return item;
        });
    registry.registerMethod(deque + "offer(Ljava/lang/Object;)Z",
        [add_end](InterpreterHost& host, const std::vector<Value>& args,
                  const std::string& owner, const std::string&) {
            add_end(host, args, owner, "addLast");
            return Value::makeBool(!host.callFailed());
        });
    registry.registerMethod(deque + "element()Ljava/lang/Object;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* queue = asDeque(arg(args, 0));
            if (queue == nullptr || queue->items.empty()) {
                host.throwException("Ljava/util/NoSuchElementException;", "ArrayDeque.element");
                return Value();
            }
            return queue->items.front();
        });

    registry.registerMethod("Ljava/util/Stack;->empty()Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* stack = asList(arg(args, 0));
            return Value::makeBool(stack && stack->items.empty());
        });
    registry.registerMethod("Ljava/util/Stack;->push(Ljava/lang/Object;)Ljava/lang/Object;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto& item = arg(args, 1);
            if (auto* stack = asList(arg(args, 0))) stack->items.push_back(item);
            return item;
        });
    const auto top = [](InterpreterHost& host, const std::vector<Value>& args,
                        const std::string&, const std::string& name) {
        auto* stack = asList(arg(args, 0));
        if (!stack || stack->items.empty()) {
            host.throwException("Ljava/util/EmptyStackException;", "Stack is empty");
            return Value();
        }
        const Value value = stack->items.back();
        if (name == "pop") stack->items.pop_back();
        return value;
    };
    registry.registerMethod("Ljava/util/Stack;->pop()Ljava/lang/Object;", top);
    registry.registerMethod("Ljava/util/Stack;->peek()Ljava/lang/Object;", top);

    const auto copyArray = [](InterpreterHost& host, const std::vector<Value>& args,
                              const std::string&, const std::string& method) {
        const bool range = method == "copyOfRange";
        const auto start = range ? arg(args, 1).asInt() : 0;
        const auto end = arg(args, range ? 2 : 1).asInt();
        const auto length = static_cast<int64_t>(end) - start;
        if (range && length < 0) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "Arrays.copyOfRange: from > to");
            return Value();
        }
        const auto* source = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!source) {
            host.throwException("Ljava/lang/NullPointerException;", "Arrays." + method + " source");
            return Value();
        }
        if (length < 0) {
            host.throwException("Ljava/lang/NegativeArraySizeException;", "Arrays.copyOf length");
            return Value();
        }
        if (start < 0 || static_cast<size_t>(start) > source->length()) {
            host.throwException("Ljava/lang/ArrayIndexOutOfBoundsException;", "Arrays.copyOfRange start");
            return Value();
        }
        const auto size = static_cast<size_t>(length);
        if (size > JavaArray::maxLength(source->element_type)) {
            host.throwException("Ljava/lang/OutOfMemoryError;", "Arrays." + method + " length");
            return Value();
        }
        const auto offset = static_cast<size_t>(start);
        auto* result = host.newArray(source->element_type, size);
        if (!result) {
            host.throwException("Ljava/lang/OutOfMemoryError;", "Arrays copy allocation");
            return Value();
        }
        result->class_name = source->class_name;
        const auto count = std::min(size, source->length() - offset);
        if (source->element_type == ValueType::BYTE)
            std::copy_n(source->bytes.begin() + offset, count, result->bytes.begin());
        else
            std::copy_n(source->elements.begin() + offset, count, result->elements.begin());
        return Value::makeArray(result);
    };
    for (const std::string type : {"[Ljava/lang/Object;", "[Z", "[B", "[C", "[S", "[I", "[J", "[F", "[D"}) {
        registry.registerMethod("Ljava/util/Arrays;->copyOf(" + type + "I)" + type, copyArray);
        registry.registerMethod("Ljava/util/Arrays;->copyOfRange(" + type + "II)" + type, copyArray);
    }

    registry.registerMethod("Ljava/util/Arrays;->fill([BB)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (!array) {
                host.throwException("Ljava/lang/NullPointerException;", "Arrays.fill array");
                return Value();
            }
            const auto byte = static_cast<int8_t>(arg(args, 1).asInt());
            std::fill(array->bytes.begin(), array->bytes.end(), byte);
            return Value();
        });

    registry.registerMethod("Ljava/util/Arrays;->fill([SS)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (!array) {
                host.throwException("Ljava/lang/NullPointerException;", "Arrays.fill array");
                return Value();
            }
            std::fill(array->elements.begin(), array->elements.end(),
                      Value::makeInt(static_cast<int16_t>(arg(args, 1).asInt())));
            return Value();
        });
    // char / int / long / float / double / boolean / object 的 fill 是 Arrays 的标准重载，
    // java8.util 的 StreamOpFlag 等类初始化会用到 [C 版本。
    for (const auto& fill : std::initializer_list<std::pair<const char*, const char*>>{
             {"[C", "C"}, {"[I", "I"}, {"[J", "J"}, {"[F", "F"}, {"[D", "D"}, {"[Z", "Z"},
             {"[Ljava/lang/Object;", "Ljava/lang/Object;"}}) {
        registry.registerMethod(std::string("Ljava/util/Arrays;->fill(") + fill.first + fill.second + ")V",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
                auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                if (!array) {
                    host.throwException("Ljava/lang/NullPointerException;", "Arrays.fill array");
                    return Value();
                }
                const auto& value = arg(args, 1);
                std::fill(array->elements.begin(), array->elements.end(), value);
                return Value();
            });
    }
    registry.registerMethod("Ljava/util/Arrays;->equals([B[B)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* a = dynamic_cast<const JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            const auto* b = dynamic_cast<const JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
            return Value::makeBool(a == b || (a && b && a->bytes == b->bytes));
        });

    registry.registerMethod("Ljava/util/Arrays;->equals([Ljava/lang/Object;[Ljava/lang/Object;)Z",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* a = dynamic_cast<const JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            const auto* b = dynamic_cast<const JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
            if (a == b) return Value::makeBool(true);
            if (!a || !b || a->length() != b->length()) return Value::makeBool(false);
            for (size_t i = 0; i < a->length(); ++i) {
                if (!javaObjectEquals(host, a->get(i), b->get(i)) || host.callFailed()) return Value::makeBool(false);
            }
            return Value::makeBool(true);
        });
    registry.registerMethod("Ljava/util/Arrays;->hashCode([Ljava/lang/Object;)I",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* array = dynamic_cast<const JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (!array) return Value::makeInt(0);
            uint32_t hash = 1;
            for (size_t i = 0; i < array->length(); ++i) {
                hash = 31u * hash + static_cast<uint32_t>(javaObjectHash(host, array->get(i)));
                if (host.callFailed()) return Value();
            }
            return Value::makeInt(static_cast<int32_t>(hash));
        });

    const auto binarySearch = [](InterpreterHost& host, const std::vector<Value>& args,
                                 const std::string&, const std::string&) {
        const auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (array == nullptr) {
            host.throwException("Ljava/lang/NullPointerException;", "Arrays.binarySearch array");
            return Value();
        }
        const auto& key = arg(args, 1);
        int32_t low = 0;
        int32_t high = static_cast<int32_t>(array->length()) - 1;
        while (low <= high) {
            const int32_t mid = low + (high - low) / 2;
            const auto value = array->get(mid);
            int comparison = 0;
            if (array->element_type == ValueType::CHAR || array->element_type == ValueType::INT) {
                comparison = (value.asInt() > key.asInt()) - (value.asInt() < key.asInt());
            } else {
                const auto* receiver = static_cast<JavaObject*>(value.asObject());
                if (value.type == ValueType::STRING || dynamic_cast<const JavaString*>(receiver)) {
                    if (key.type != ValueType::STRING && !dynamic_cast<const JavaString*>(
                            static_cast<JavaObject*>(key.asObject()))) {
                        host.throwException(key.isNull() ? "Ljava/lang/NullPointerException;" :
                            "Ljava/lang/ClassCastException;", "Arrays.binarySearch key");
                        return Value();
                    }
                    comparison = str::utf8ToUtf16(javaStringOf(value)).compare(str::utf8ToUtf16(javaStringOf(key)));
                } else {
                    if (receiver == nullptr) {
                        host.throwException("Ljava/lang/NullPointerException;", "Arrays.binarySearch element");
                        return Value();
                    }
                    comparison = host.callMethod(receiver->class_name, "compareTo", "(Ljava/lang/Object;)I",
                                                 {value, key}).asInt();
                }
            }
            if (comparison < 0) low = mid + 1;
            else if (comparison > 0) high = mid - 1;
            else return Value::makeInt(mid);
        }
        return Value::makeInt(-low - 1);
    };
    registry.registerMethod("Ljava/util/Arrays;->binarySearch([II)I", binarySearch);
    registry.registerMethod("Ljava/util/Arrays;->binarySearch([CC)I", binarySearch);
    registry.registerMethod("Ljava/util/Arrays;->binarySearch([Ljava/lang/Object;Ljava/lang/Object;)I", binarySearch);
    const auto sort_array = [](InterpreterHost& host, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
        auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (!array) {
            host.throwException("Ljava/lang/NullPointerException;", "Arrays.sort array");
            return Value();
        }
        const bool range = args.size() >= 3;
        const int32_t first = range ? args[1].asInt() : 0;
        const int32_t last = range ? args[2].asInt() : static_cast<int32_t>(array->elements.size());
        if (first > last) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "Arrays.sort fromIndex > toIndex");
        } else if (first < 0 || static_cast<size_t>(last) > array->elements.size()) {
            host.throwException("Ljava/lang/ArrayIndexOutOfBoundsException;", "Arrays.sort range");
        } else if (last - first > 1) {
            std::vector<Value> ordered(array->elements.begin() + first, array->elements.begin() + last);
            if (sortObjects(host, ordered, arg(args, range ? 3 : 1))) {
                std::move(ordered.begin(), ordered.end(), array->elements.begin() + first);
            }
        }
        return Value();
    };
    for (const char* suffix : {")V", "Ljava/util/Comparator;)V", "II)V", "IILjava/util/Comparator;)V"}) {
        registry.registerMethod(std::string("Ljava/util/Arrays;->sort([Ljava/lang/Object;") + suffix, sort_array);
    }
    registry.registerMethod("Ljava/util/Arrays;->sort([C)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (array == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "Arrays.sort array");
                return Value();
            }
            std::sort(array->elements.begin(), array->elements.end(), [](const Value& a, const Value& b) {
                return static_cast<uint16_t>(a.asInt()) < static_cast<uint16_t>(b.asInt());
            });
            return Value();
        });

    registry.registerMethod("Ljava/util/Collections;->emptyList()Ljava/util/List;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return host.emptyList();
        });
    registry.registerMethod("Ljava/util/Collections;->singletonList(Ljava/lang/Object;)Ljava/util/List;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* backing = host.newArray(ValueType::OBJECT, 1);
            backing->set(0, arg(args, 0));
            return Value::makeObject(host.heap().create<JavaList>(*backing));
        });
    registry.registerMethod("Ljava/util/Collections;->nCopies(ILjava/lang/Object;)Ljava/util/List;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto count = arg(args, 0).asInt();
            if (count < 0) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Collections.nCopies count");
                return Value();
            }
            auto* backing = host.newArray(ValueType::OBJECT, static_cast<size_t>(count));
            if (backing == nullptr || backing->length() != static_cast<size_t>(count)) {
                host.throwException("Ljava/lang/OutOfMemoryError;", "Collections.nCopies count");
                return Value();
            }
            const auto item = arg(args, 1);
            std::fill(backing->elements.begin(), backing->elements.end(), item);
            auto* list = host.heap().create<JavaList>(*backing);
            if (list != nullptr) list->setField("java.util.Collections.readOnly", Value::makeBool(true));
            return Value::makeObject(list);
        });
    constexpr auto int_key_comparator = "Ltvbox/runtime/IntKeyComparator;";
    registry.registerMethod("Ljava/util/Comparator;->comparingInt(Ljava/util/function/ToIntFunction;)Ljava/util/Comparator;",
        [int_key_comparator](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto extractor = arg(args, 0);
            if (extractor.isNull()) {
                host.throwException("Ljava/lang/NullPointerException;", "comparingInt keyExtractor");
                return Value();
            }
            auto* comparator = host.newObject(int_key_comparator);
            if (comparator) comparator->setField("keyExtractor", extractor);
            return Value::makeObject(comparator);
        });
    registry.registerMethod(std::string(int_key_comparator) + "->compare(Ljava/lang/Object;Ljava/lang/Object;)I",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto extractor = static_cast<JavaObject*>(arg(args, 0).asObject())->getField("keyExtractor");
            const auto key = [&](const Value& item) {
                return host.callInterfaceMethod("Ljava/util/function/ToIntFunction;", "applyAsInt",
                    "(Ljava/lang/Object;)I", {extractor, item}).asInt();
            };
            const auto left = key(arg(args, 1));
            if (host.callFailed()) return Value();
            const auto right = key(arg(args, 2));
            return host.callFailed() ? Value() : Value::makeInt((left > right) - (left < right));
        });
    registry.registerMethod("Ljava/util/Collections;->reverseOrder()Ljava/util/Comparator;",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            return Value::makeObject(host.newObject(kReverseComparator));
        });
    registry.registerMethod(std::string(kReverseComparator) + "->compare(Ljava/lang/Object;Ljava/lang/Object;)I",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeInt(compareNaturally(host, arg(args, 2), arg(args, 1)));
        });
    registry.registerMethod("Ljava/util/Collections;->reverse(Ljava/util/List;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto& target = arg(args, 0);
            if (target.isNull()) {
                host.throwException("Ljava/lang/NullPointerException;", "Collections.reverse list");
                return Value();
            }
            if (auto* list = asList(target)) {
                if (list->size() < 2) return Value();
                if (list->getField("java.util.Collections.readOnly").asBool()) {
                    host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only list");
                    return Value();
                }
                std::reverse(list->items.begin(), list->items.end());
                return Value();
            }
            constexpr auto list_type = "Ljava/util/List;";
            const auto size = host.callInterfaceMethod(list_type, "size", "()I", {target}).asInt();
            if (host.callFailed()) return Value();
            for (int i = 0; i < size / 2; ++i) {
                const auto left = Value::makeInt(i);
                const auto right = Value::makeInt(size - i - 1);
                const auto first = host.callInterfaceMethod(list_type, "get", "(I)Ljava/lang/Object;", {target, left});
                if (host.callFailed()) break;
                constexpr auto set_signature = "(ILjava/lang/Object;)Ljava/lang/Object;";
                const auto last = host.callInterfaceMethod(list_type, "set", set_signature, {target, right, first});
                if (host.callFailed()) break;
                host.callInterfaceMethod(list_type, "set", set_signature, {target, left, last});
                if (host.callFailed()) break;
            }
            return Value();
        });
    const auto sort_list = [](InterpreterHost& host, const std::vector<Value>& args,
                              const std::string&, const std::string&) {
            const auto* target = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (target && target->class_name == kUnmodifiableList) {
                host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only list");
                return Value();
            }
            auto* list = asList(arg(args, 0));
            if (list == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "Collections.sort list");
                return Value();
            }
            if (list->getField("java.util.Collections.readOnly").asBool()) {
                host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only list");
                return Value();
            }
            // Keep the live list rooted and unmodified while Java comparison code runs.
            std::vector<Value> ordered(list->items.begin(), list->items.end());
            if (!sortObjects(host, ordered, arg(args, 1))) return Value();
            if (list->items.size() != ordered.size()) {
                host.throwException("Ljava/util/ConcurrentModificationException;", "List modified while sorting");
                return Value();
            }
            std::move(ordered.begin(), ordered.end(), list->items.begin());
            return Value();
    };
    registry.registerMethod("Ljava/util/Collections;->sort(Ljava/util/List;)V", sort_list);
    registry.registerMethod("Ljava/util/Collections;->sort(Ljava/util/List;Ljava/util/Comparator;)V", sort_list);
    for (const std::string_view owner : {"Ljava/util/List;", "Ljava/util/ArrayList;", "Ljava/util/LinkedList;",
                                         "Ljava/util/Vector;", "Ljava/util/Stack;", "Ljava/util/Arrays$ArrayList;", kCopyOnWriteList}) {
        registry.registerMethod(std::string(owner) + "->sort(Ljava/util/Comparator;)V", sort_list);
    }
    registry.registerMethod("Ljava/util/Collections;->synchronizedList(Ljava/util/List;)Ljava/util/List;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return args.empty() ? Value::makeObject(nullptr) : args[0];
        });
    registry.registerMethod("Ljava/util/Arrays;->toString([Ljava/lang/Object;)Ljava/lang/String;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (!array) return Value::makeString("null");
            std::string text = "[";
            for (size_t i = 0; i < array->length(); ++i) {
                if (i) text += ", ";
                const auto& item = array->elements[i];
                text += item.isNull() || item.type == ValueType::VOID ? "null" : javaStringOf(item);
            }
            text += ']';
            return Value::makeString(std::move(text));
        });
    registry.registerMethod("Ljava/util/Arrays;->asList([Ljava/lang/Object;)Ljava/util/List;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
            if (array == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "Arrays.asList array");
                return Value();
            }
            return Value::makeObject(host.heap().create<JavaList>(*array));
        });
    for (const char* class_name : kListClasses) {
        const std::string cls = class_name;

        // List.subList(from, to)：Java 里返回视图，这里返回等值拷贝。
        // 分页类 JAR（分类翻页、弹幕分片）普遍依赖它，缺失会直接抛出未实现并丢结果。
        registry.registerMethod(cls + "->subList(II)Ljava/util/List;",
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&,
               const std::string&) {
                const auto* source = asList(arg(args, 0));
                if (source == nullptr) {
                    host.throwException("Ljava/lang/NullPointerException;", "subList list");
                    return Value();
                }
                const int from = arg(args, 1).asInt();
                const int to = arg(args, 2).asInt();
                const int size = static_cast<int>(source->items.size());
                if (from < 0 || to > size || from > to) {
                    host.throwException("Ljava/lang/IndexOutOfBoundsException;", "subList range");
                    return Value();
                }
                auto* slice = host.newList();
                slice->items.assign(source->items.begin() + from, source->items.begin() + to);
                return Value::makeObject(slice);
            });

        registry.registerMethod(cls, "<init>", [](InterpreterHost&, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            if (auto* list = asList(arg(args, 0))) {
                if (const auto* initial = asList(arg(args, 1))) appendCollection(*list, *initial);
            }
            return Value();
        });

        registry.registerMethod(cls, "toArray", [](InterpreterHost& host, const std::vector<Value>& args,
                                                   const std::string&, const std::string&) {
            const auto* list = asList(arg(args, 0));
            if (list == nullptr) return Value::makeObject(nullptr);
            auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(arg(args, 1).asObject()));
            if (args.size() > 1 && array == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "Collection.toArray array");
                return Value();
            }
            const auto type = array == nullptr ? "[Ljava/lang/Object;" : array->class_name;
            if (array == nullptr || array->length() < list->items.size()) {
                array = host.newArray(ValueType::OBJECT, list->items.size());
                array->class_name = type;
            }
            for (size_t i = 0; i < list->items.size(); ++i) array->set(i, list->items[i]);
            if (array->length() > list->items.size()) array->set(list->items.size(), Value::makeObject(nullptr));
            return Value::makeArray(array);
        });

        registry.registerMethod(cls, "size", [](InterpreterHost&, const std::vector<Value>& args,
                                                const std::string&, const std::string&) {
            JavaList* list = asList(arg(args, 0));
            return Value::makeInt(list != nullptr ? static_cast<int32_t>(list->items.size()) : 0);
        });

        registry.registerMethod(cls, "isEmpty", [](InterpreterHost&, const std::vector<Value>& args,
                                                   const std::string&, const std::string&) {
            JavaList* list = asList(arg(args, 0));
            return Value::makeBool(list == nullptr || list->items.empty());
        });

        registry.registerMethod(cls, "add", [](InterpreterHost& host, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
            JavaList* list = asList(arg(args, 0));
            if (list == nullptr) return Value::makeBool(false);
            if (!canResize(host, *list)) return Value();

            if (args.size() >= 3) {     // add(int, Object)
                const int32_t index = arg(args, 1).asInt();
                const Value& value = arg(args, 2);
                if (index < 0 || static_cast<size_t>(index) >= list->items.size()) {
                    list->items.push_back(value);
                } else {
                    list->items.insert(list->items.begin() + index, value);
                }
                return Value();
            }

            const auto& item = arg(args, 1);
            if (isHashSet(*list) && collectionContains(*list, item)) return Value::makeBool(false);
            list->items.push_back(item);
            return Value::makeBool(true);
        });

        registry.registerMethod(cls, "addAll", [](InterpreterHost& host, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            JavaList* target = asList(arg(args, 0));
            JavaList* source = asList(arg(args, args.size() > 1 ? 1 : 0));
            if (target == nullptr || source == nullptr) return Value::makeBool(false);
            if (source->items.empty()) return Value::makeBool(false);
            if (!canResize(host, *target)) return Value();

            return Value::makeBool(appendCollection(*target, *source));
        });

        registry.registerMethod(cls, "retainAll", [](InterpreterHost& host, const std::vector<Value>& args,
                                                     const std::string&, const std::string&) {
            auto* target = asList(arg(args, 0));
            auto* retained = static_cast<JavaObject*>(arg(args, 1).asObject());
            if (!target || !retained) {
                host.throwException("Ljava/lang/NullPointerException;", "Collection.retainAll");
                return Value();
            }
            auto* source = dynamic_cast<JavaList*>(retained);
            if (!source) {
                host.throwException("Ljava/lang/IllegalArgumentException;", "Unsupported collection");
                return Value();
            }
            if (target == source) return Value::makeBool(false);
            std::vector<Value> kept;
            kept.reserve(target->items.size());
            for (const auto& item : target->items) {
                if (collectionContains(*source, item)) kept.push_back(item);
            }
            if (kept.size() == target->items.size()) return Value::makeBool(false);
            if (!canResize(host, *target)) return Value();
            target->items = std::move(kept);
            return Value::makeBool(true);
        });

        registry.registerMethod(cls, "get", [](InterpreterHost& host, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
            JavaList* list = asList(arg(args, 0));
            if (list == nullptr) return Value::makeObject(nullptr);

            const int32_t index = arg(args, 1).asInt();
            if (index < 0 || static_cast<size_t>(index) >= list->items.size()) {
                host.throwException("Ljava/lang/IndexOutOfBoundsException;", "List.get index " + std::to_string(index) + " size " + std::to_string(list->items.size()));
                return Value();
            }
            return list->items[static_cast<size_t>(index)];
        });

        registry.registerMethod(cls, "set", [](InterpreterHost& host, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
            JavaList* list = asList(arg(args, 0));
            if (list == nullptr) return Value::makeObject(nullptr);
            if (list->getField("java.util.Collections.readOnly").asBool()) {
                host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only list");
                return Value();
            }

            const int32_t index = arg(args, 1).asInt();
            if (index < 0 || static_cast<size_t>(index) >= list->items.size()) {
                return Value::makeObject(nullptr);
            }
            Value previous = list->items[static_cast<size_t>(index)];
            list->items[static_cast<size_t>(index)] = arg(args, 2);
            return previous;
        });

        registry.registerMethod(cls, "remove", [](InterpreterHost& host, const std::vector<Value>& args,
                                                  const std::string&, const std::string&) {
            JavaList* list = asList(arg(args, 0));
            if (list == nullptr) return Value::makeBool(false);

            const int32_t index = arg(args, 1).asInt();
            if (index < 0 || static_cast<size_t>(index) >= list->items.size()) {
                return Value::makeBool(false);
            }
            if (!canResize(host, *list)) return Value();
            Value removed = list->items[static_cast<size_t>(index)];
            list->items.erase(list->items.begin() + index);
            return removed;
        });

        registry.registerMethod(cls, "clear", [](InterpreterHost& host, const std::vector<Value>& args,
                                                 const std::string&, const std::string&) {
            if (JavaList* list = asList(arg(args, 0)); list != nullptr && !list->items.empty() &&
                canResize(host, *list)) {
                list->items.clear();
            }
            return Value();
        });

        registry.registerMethod(cls, "contains", [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
            const auto* list = asList(arg(args, 0));
            const auto& needle = arg(args, 1);
            if (list && list->class_name == "Ljava/util/TreeSet;" && list->getField("ignoreAsciiCase").asBool()) {
                if (needle.type != ValueType::STRING) return Value::makeBool(false);
                const auto lower = str::toLower(needle.stringValue());
                return Value::makeBool(std::any_of(list->items.begin(), list->items.end(), [&](const Value& item) {
                    return item.type == ValueType::STRING && str::toLower(item.stringValue()) == lower;
                }));
            }
            return Value::makeBool(list && collectionContains(*list, arg(args, 1)));
        });

        registry.registerMethod(cls, "indexOf", [](InterpreterHost&, const std::vector<Value>& args,
                                                   const std::string&, const std::string&) {
            JavaList* list = asList(arg(args, 0));
            if (list == nullptr) return Value::makeInt(-1);

            const Value& target = arg(args, 1);
            for (size_t i = 0; i < list->items.size(); ++i) {
                const Value& item = list->items[i];
                if (target.type == ValueType::STRING) {
                    if (item.type == ValueType::STRING && item.stringValue() == target.stringValue()) {
                        return Value::makeInt(static_cast<int32_t>(i));
                    }
                } else if (item.asObject() != nullptr && item.asObject() == target.asObject()) {
                    return Value::makeInt(static_cast<int32_t>(i));
                }
            }
            return Value::makeInt(-1);
        });

        registry.registerMethod(cls, "toString", [](InterpreterHost&, const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
            JavaList* list = asList(arg(args, 0));
            if (list == nullptr) return Value::makeString("[]");

            std::string text = "[";
            for (size_t i = 0; i < list->items.size(); ++i) {
                if (i > 0) text += ", ";
                text += javaStringOf(list->items[i]);
            }
            text += "]";
            return Value::makeString(text);
        });

        registry.registerMethod(cls, "iterator", [](InterpreterHost& host,
                                                    const std::vector<Value>& args,
                                                    const std::string&, const std::string&) {
            JavaList* list = asList(arg(args, 0));
            if (list == nullptr) return Value::makeObject(nullptr);
            if (list->class_name != kCopyOnWriteList)
                return Value::makeObject(host.heap().create<JavaIterator>(list));
            auto* snapshot = host.newList();
            snapshot->items = list->items;
            auto* iterator = host.heap().create<JavaIterator>(snapshot);
            iterator->class_name = kSnapshotIterator;
            return Value::makeObject(iterator);
        });
    }

    registry.registerMethod(std::string(kCopyOnWriteList) + "->addIfAbsent(Ljava/lang/Object;)Z",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* list = asList(arg(args, 0));
            const auto& item = arg(args, 1);
            if (!list || collectionContains(*list, item)) return Value::makeBool(false);
            list->items.push_back(item);
            return Value::makeBool(true);
        });
    for (const auto* signature : {"hasNext()Z", "next()Ljava/lang/Object;"}) {
        registry.registerMethod(std::string(kSnapshotIterator) + "->" + signature,
            [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string& name) {
                auto* iterator = dynamic_cast<JavaIterator*>(static_cast<JavaObject*>(arg(args, 0).asObject()));
                if (name == "hasNext") return Value::makeBool(iterator && iterator->hasNext());
                if (iterator && iterator->hasNext()) return iterator->next(host);
                host.throwException("Ljava/util/NoSuchElementException;", "Snapshot iterator exhausted");
                return Value();
            });
    }
    registry.registerMethod(std::string(kSnapshotIterator) + "->remove()V",
        [](InterpreterHost& host, const std::vector<Value>&, const std::string&, const std::string&) {
            host.throwException("Ljava/lang/UnsupportedOperationException;", "Snapshot iterator is read-only");
            return Value();
        });

    // ---------------- Iterator ----------------

    registry.registerMethod("Ljava/util/Iterator;", "hasNext",
                            [](InterpreterHost&, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
        auto* iterator = dynamic_cast<JavaIterator*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        return Value::makeBool(iterator != nullptr && iterator->hasNext());
    });

    registry.registerMethod("Ljava/util/Iterator;", "next",
                            [](InterpreterHost& host, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
        auto* iterator = dynamic_cast<JavaIterator*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (iterator == nullptr) return Value::makeObject(nullptr);
        return iterator->next(host);
    });

    registry.registerMethod("Ljava/util/Iterator;", "remove",
                            [](InterpreterHost&, const std::vector<Value>&,
                               const std::string&, const std::string&) { return Value(); });
}

} // namespace tvbox
