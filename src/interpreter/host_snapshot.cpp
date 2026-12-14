#include "interpreter/bytecode_interpreter.h"

#include <stdexcept>
#include <typeinfo>

#include "runtime/java_json.h"
#include "runtime/java_net_crypto.h"
#include "runtime/java_object.h"
#include "runtime/java_regex.h"
#include "utils/logger.h"

namespace tvbox {
namespace {
struct UnsupportedState { std::string reason; };

// Copy only objects reachable at the end of JAR startup. Install a shell for each
// object before visiting its fields so aliases, class loaders and cycles survive.
class HostGraph {
public:
    explicit HostGraph(ObjectHeap& heap) : heap_(heap) {}

    Value value(const Value& old) {
        if (old.type != ValueType::OBJECT && old.type != ValueType::ARRAY) return old;
        Value result = old;
        result.data.ptr = object(static_cast<JavaObject*>(old.data.ptr));
        return result;
    }

    JavaObject* object(const JavaObject* old) {
        if (!old) return nullptr;
        if (auto it = copies_.find(old); it != copies_.end()) return it->second;
        JavaObject* copy = nullptr;
        if (typeid(*old) == typeid(JavaObject)) copy = heap_.createInstance(old->class_name);
        else if (typeid(*old) == typeid(JavaArray)) {
            const auto* array = static_cast<const JavaArray*>(old);
            copy = heap_.createArray(array->element_type, array->element_type == ValueType::BYTE ? array->length() : 0);
        }
        else if (typeid(*old) == typeid(JavaList)) {
            auto* backing = static_cast<const JavaList*>(old)->backing_array;
            copy = backing ? heap_.create<JavaList>(*static_cast<JavaArray*>(object(backing))) : heap_.createList();
        }
        else if (typeid(*old) == typeid(JavaMap)) copy = heap_.createMap();
        else if (typeid(*old) == typeid(JavaJsonObject)) copy = heap_.create<JavaJsonObject>(static_cast<const JavaJsonObject*>(old)->value);
        else if (typeid(*old) == typeid(JavaJsonArray)) copy = heap_.create<JavaJsonArray>(static_cast<const JavaJsonArray*>(old)->value);
        else if (typeid(*old) == typeid(JavaString)) copy = heap_.createString(static_cast<const JavaString*>(old)->value);
        else if (typeid(*old) == typeid(JavaStringBuilder)) copy = heap_.createStringBuilder(static_cast<const JavaStringBuilder*>(old)->buffer);
        else if (typeid(*old) == typeid(JavaOkDns)) copy = heap_.create<JavaOkDns>();
        else if (typeid(*old) == typeid(JavaPattern)) copy = heap_.create<JavaPattern>(*static_cast<const JavaPattern*>(old));
        else if (auto* lock = dynamic_cast<const JavaReentrantLock*>(old); lock && lock->hold_count == 0)
            copy = heap_.create<JavaReentrantLock>();
        else throw UnsupportedState{old->class_name};
        if (!copy) throw std::bad_alloc();
        copy->class_name = old->class_name;
        copies_.emplace(old, copy);
        pending_.push_back(old);
        return copy;
    }

    void fill() {
        for (size_t i = 0; i < pending_.size(); ++i) {
            const auto* old = pending_[i];
            auto* copy = copies_.at(old);
            copy->defining_loader = object(old->defining_loader);
            for (const auto& [key, field] : old->fields) copy->setField(key, value(field));
            if (auto* array = dynamic_cast<const JavaArray*>(old)) {
                auto* destination = static_cast<JavaArray*>(copy);
                if (array->element_type == ValueType::BYTE) destination->bytes = array->bytes;
                else for (const auto& item : array->elements) destination->elements.push_back(value(item));
            } else if (auto* list = dynamic_cast<const JavaList*>(old)) {
                if (!list->backing_array) {
                    for (const auto& item : list->items) static_cast<JavaList*>(copy)->items.push_back(value(item));
                }
            } else if (auto* map = dynamic_cast<const JavaMap*>(old)) {
                // Stored Java hashes may depend on object identity. Re-run startup
                // rather than copying stale hashes into a different heap.
                if (map->hasObjectKeys()) throw UnsupportedState{"Map with object keys"};
                auto* dest = static_cast<JavaMap*>(copy);
                dest->insertion_ordered = map->insertion_ordered;
                dest->access_ordered = map->access_ordered;
                for (const auto& key : map->keySet()) dest->put(key, value(map->get(key)));
            } else if (auto* json = dynamic_cast<const JavaJsonObject*>(old)) {
                auto* dest = static_cast<JavaJsonObject*>(copy);
                for (const auto& [key, child] : json->children) dest->children.emplace(key, value(child));
            } else if (auto* json = dynamic_cast<const JavaJsonArray*>(old)) {
                auto* dest = static_cast<JavaJsonArray*>(copy);
                for (const auto& [index, child] : json->children) dest->children.emplace(index, value(child));
            } else if (auto* dns = dynamic_cast<const JavaOkDns*>(old)) {
                auto* dest = static_cast<JavaOkDns*>(copy);
                dest->overrides = dns->overrides;
                dest->fallback = dns->fallback;
                dest->fallback.system_dns = value(dns->fallback.system_dns);
            }
        }
    }

private:
    ObjectHeap& heap_;
    std::unordered_map<const JavaObject*, JavaObject*> copies_;
    std::vector<const JavaObject*> pending_;
};
}

bool BytecodeInterpreter::copyHostTo(BytecodeInterpreter& dest) const {
    if (!threads_.empty() || !monitors_.empty() || !linked_call_sites_.empty() ||
        !dex_native_constructing_.empty() || !dex_native_spiders_.empty() ||
        !initializing_classes_.empty() || main_execution_.exception_pending || hasError()) return false;
    HostGraph graph(dest.heap_);
    try {
        dest.application_ = graph.value(application_);
        dest.spider_api_ = graph.value(spider_api_);
        dest.system_dns_ = graph.value(system_dns_);
        dest.safe_dns_ = graph.value(safe_dns_);
        dest.dex_native_loader_ = graph.value(dex_native_loader_);
        std::unordered_map<std::string, std::string> prefixes;
        auto loaderCopy = [&](JavaObject* loader) {
            auto* copy = graph.object(loader);
            prefixes.emplace(std::to_string(reinterpret_cast<uintptr_t>(loader)),
                             std::to_string(reinterpret_cast<uintptr_t>(copy)));
            return copy;
        };
        loaderCopy(static_cast<JavaObject*>(dex_native_loader_.asObject()));
        auto copyClasses = [&](const auto& table, auto& target) {
            for (const auto& [loader, classes] : table) {
                auto& into = target[loaderCopy(loader)];
                for (const auto& [name, klass] : classes) into.emplace(name, graph.value(klass));
            }
        };
        copyClasses(class_objects_, dest.class_objects_);
        copyClasses(loaded_classes_, dest.loaded_classes_);
        auto stateKey = [&](const std::string& key) {
            if (key.empty() || key.front() < '0' || key.front() > '9') return key;
            const auto colon = key.find(':');
            const auto found = prefixes.find(key.substr(0, colon));
            if (colon == key.npos || found == prefixes.end()) throw UnsupportedState{"unknown defining loader"};
            return found->second + key.substr(colon);
        };
        for (const auto& [name, klass] : bootstrap_class_objects_) dest.bootstrap_class_objects_.emplace(name, graph.value(klass));
        for (const auto& [key, field] : static_fields_) dest.static_fields_.emplace(stateKey(key), graph.value(field));
        for (const auto& [text, value] : interned_strings_) dest.interned_strings_.emplace(text, graph.value(value));
        for (const auto& [key, failure] : failed_initializations_)
            dest.failed_initializations_.emplace(stateKey(key), graph.value(failure));
        for (const auto& key : initialized_classes_) dest.initialized_classes_.insert(stateKey(key));
        dest.resolved_system_classes_ = resolved_system_classes_;
        dest.initialized_system_classes_ = initialized_system_classes_;
        for (const auto& [executor, pool] : executor_pools_) {
            if (pool.workers || !pool.pending.empty()) throw UnsupportedState{"active executor"};
            dest.executor_pools_.emplace(graph.object(executor), pool);
        }
        for (const auto& [key, queue] : completion_queues_) {
            auto& into = dest.completion_queues_[graph.object(key)];
            into.executor = graph.object(queue.executor);
            for (const auto& completed : queue.completed) into.completed.push_back(graph.value(completed));
        }
        dest.main_execution_.current_thread = graph.value(main_execution_.current_thread);
        for (const auto& [key, entry] : main_execution_.thread_locals)
            dest.main_execution_.thread_locals.emplace(graph.object(key), graph.value(entry));
        graph.fill();
        return true;
    } catch (const UnsupportedState& state) {
        TVBOX_LOGD("loader", "JAR host requires independent startup: %s", state.reason.c_str());
        return false;
    }
}
} // namespace tvbox
