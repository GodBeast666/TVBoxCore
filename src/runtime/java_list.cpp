#include "runtime/java_list.h"

#include <algorithm>
#include <vector>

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

JavaArrayDeque* asDeque(const Value& value) {
    return dynamic_cast<JavaArrayDeque*>(static_cast<JavaObject*>(value.asObject()));
}

constexpr auto kUnmodifiableList = "Ljava/util/Collections$UnmodifiableList;";
constexpr auto kUnmodifiableIterator = "Ljava/util/Collections$UnmodifiableCollection$1;";

void registerUnmodifiableList(BuiltinRegistry& registry) {
    registry.registerMethod("Ljava/util/Collections;->unmodifiableList(Ljava/util/List;)Ljava/util/List;",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            const auto& backing = arg(args, 0);
            if (backing.asObject() == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "Collections.unmodifiableList list");
                return Value();
            }
            auto* view = host.newObject(kUnmodifiableList);
            view->setField("backing", backing);
            return Value::makeObject(view);
        });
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
    register_read(kUnmodifiableList, "size", "()I");
    register_read(kUnmodifiableList, "isEmpty", "()Z");
    register_read(kUnmodifiableList, "get", "(I)Ljava/lang/Object;");
    register_read(kUnmodifiableList, "contains", "(Ljava/lang/Object;)Z");
    register_read(kUnmodifiableList, "indexOf", "(Ljava/lang/Object;)I");
    register_read(kUnmodifiableList, "toString", "()Ljava/lang/String;");
    register_read(kUnmodifiableList, "toArray", "()[Ljava/lang/Object;");
    register_read(kUnmodifiableList, "toArray", "([Ljava/lang/Object;)[Ljava/lang/Object;");
    register_read(kUnmodifiableList, "iterator", "()Ljava/util/Iterator;");
    register_read(kUnmodifiableIterator, "hasNext", "()Z");
    register_read(kUnmodifiableIterator, "next", "()Ljava/lang/Object;");

    const auto reject_write = [](InterpreterHost& host, const std::vector<Value>&,
                                 const std::string&, const std::string&) {
        host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only list");
        return Value();
    };
    for (const char* method : {"add", "addAll", "clear", "remove", "removeAll", "removeIf", "replaceAll",
                              "retainAll", "set", "sort"}) {
        registry.registerMethod(kUnmodifiableList, method, reject_write);
    }
    registry.registerMethod(kUnmodifiableIterator, "remove()V", reject_write);
}

const char* const kListClasses[] = {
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

} // namespace

JavaIterator::JavaIterator(JavaList* list)
    : JavaObject("Ljava/util/Iterator;"), source(list) {}

bool JavaIterator::hasNext() const {
    return source != nullptr && index < source->items.size();
}

Value JavaIterator::next() {
    if (!hasNext()) return Value::makeObject(nullptr);
    return source->items[index++];
}

void registerListBuiltins(BuiltinRegistry& registry) {
    registerUnmodifiableList(registry);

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
        if (size > (128u << 20) / sizeof(Value)) {
            host.throwException("Ljava/lang/OutOfMemoryError;", "Arrays." + method + " length");
            return Value();
        }
        const auto offset = static_cast<size_t>(start);
        auto* result = host.newArray(source->element_type, size);
        result->class_name = source->class_name;
        std::copy_n(source->elements.begin() + offset,
                    std::min(size, source->length() - offset), result->elements.begin());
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
            std::fill(array->elements.begin(), array->elements.end(), Value::makeInt(byte));
            return Value();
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
            if (array->element_type == ValueType::CHAR) {
                comparison = value.asInt() - key.asInt();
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
    registry.registerMethod("Ljava/util/Arrays;->binarySearch([CC)I", binarySearch);
    registry.registerMethod("Ljava/util/Arrays;->binarySearch([Ljava/lang/Object;Ljava/lang/Object;)I", binarySearch);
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
    const auto sort_list = [](InterpreterHost& host, const std::vector<Value>& args,
                              const std::string&, const std::string&) {
            const auto* target = static_cast<JavaObject*>(arg(args, 0).asObject());
            if (target && target->class_name == kUnmodifiableList) {
                host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only list");
                return Value();
            }
            auto* list = asList(arg(args, 0));
            auto* comparator = static_cast<JavaObject*>(arg(args, 1).asObject());
            if (list == nullptr) {
                host.throwException("Ljava/lang/NullPointerException;", "Collections.sort list");
                return Value();
            }
            if (list->getField("java.util.Collections.readOnly").asBool()) {
                host.throwException("Ljava/lang/UnsupportedOperationException;", "read-only list");
                return Value();
            }
            std::stable_sort(list->items.begin(), list->items.end(), [&](const Value& left, const Value& right) {
                if (comparator == nullptr) return javaStringOf(left) < javaStringOf(right);
                return host.callMethod(comparator->class_name, "compare",
                                       "(Ljava/lang/Object;Ljava/lang/Object;)I",
                                       {Value::makeObject(comparator), left, right}).asInt() < 0;
            });
            return Value();
    };
    registry.registerMethod("Ljava/util/Collections;->sort(Ljava/util/List;Ljava/util/Comparator;)V", sort_list);
    registry.registerMethod("Ljava/util/List;->sort(Ljava/util/Comparator;)V", sort_list);
    registry.registerMethod("Ljava/util/Collections;->synchronizedList(Ljava/util/List;)Ljava/util/List;",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return args.empty() ? Value::makeObject(nullptr) : args[0];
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

        registry.registerMethod(cls, "get", [](InterpreterHost&, const std::vector<Value>& args,
                                               const std::string&, const std::string&) {
            JavaList* list = asList(arg(args, 0));
            if (list == nullptr) return Value::makeObject(nullptr);

            const int32_t index = arg(args, 1).asInt();
            if (index < 0 || static_cast<size_t>(index) >= list->items.size()) {
                return Value::makeObject(nullptr);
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
            return Value::makeObject(host.heap().create<JavaIterator>(list));
        });
    }

    // ---------------- Iterator ----------------

    registry.registerMethod("Ljava/util/Iterator;", "hasNext",
                            [](InterpreterHost&, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
        auto* iterator = dynamic_cast<JavaIterator*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        return Value::makeBool(iterator != nullptr && iterator->hasNext());
    });

    registry.registerMethod("Ljava/util/Iterator;", "next",
                            [](InterpreterHost&, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
        auto* iterator = dynamic_cast<JavaIterator*>(
            static_cast<JavaObject*>(arg(args, 0).asObject()));
        if (iterator == nullptr) return Value::makeObject(nullptr);
        return iterator->next();
    });

    registry.registerMethod("Ljava/util/Iterator;", "remove",
                            [](InterpreterHost&, const std::vector<Value>&,
                               const std::string&, const std::string&) { return Value(); });
}

} // namespace tvbox
