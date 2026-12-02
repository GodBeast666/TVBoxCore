#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <new>
#include <thread>
#include <string>
#include <type_traits>
#include <vector>

#include "interpreter/value.h"

namespace tvbox {

// Java 对象堆：所有 new-instance / new-array 产生的对象都从这里分配。
// Objects are owned individually. sweep() frees those the collector did not mark in the current
// epoch; collect() and the destructor free everything, newest first.
class ObjectHeap {
public:
    ObjectHeap();
    ~ObjectHeap();

    ObjectHeap(const ObjectHeap&) = delete;
    ObjectHeap& operator=(const ObjectHeap&) = delete;

    template <typename T, typename... Args>
    T* create(Args&&... args) {
        T* object = nullptr;
        try {
            object = new T(std::forward<Args>(args)...);
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
        size_t bytes = sizeof(T);
        if constexpr (std::is_base_of_v<JavaArray, T>) bytes += object->elements.capacity() * sizeof(Value);
        track(object, bytes);
        return object;
    }

    JavaObject* createInstance(const std::string& class_name);
    JavaString* createString(const std::string& value);
    JavaStringBuilder* createStringBuilder(const std::string& initial = std::string());
    JavaList* createList();
    JavaMap* createMap();
    JavaArray* createArray(ValueType element_type, size_t size);
    JavaArray* createArray(ValueType element_type, size_t size, const std::string& class_name);

    void collect();
    size_t usedBytes() const { return used_bytes_; }
    size_t objectCount() const { return objects_.size(); }

    // Collector support. beginMark() starts an epoch; mark() returns true the first time an
    // object is seen in it; sweep() frees unmarked objects and returns how many were freed.
    uint32_t beginMark();
    bool mark(const JavaObject* object) const {
        if (object == nullptr || object->gc_mark == epoch_) return false;
        object->gc_mark = epoch_;
        return true;
    }
    size_t sweep();
    // Bytes allocated since the last sweep, estimated from object and array sizes.
    size_t allocatedSinceSweep() const { return allocated_since_sweep_; }
    size_t liveBytesAfterSweep() const { return live_after_sweep_; }

private:
    struct Entry {
        JavaObject* object;
        size_t bytes;
    };
    void track(JavaObject* object, size_t bytes);
    void releaseAll();
    // Unreachable objects are destroyed on a helper thread so sweeps do not stall execution.
    // Their destructors touch only their own members. Falls back to inline deletion.
    void retire(std::vector<JavaObject*> dead);
    void drainRetired();
    void reaperLoop();

    std::vector<Entry> objects_;
    std::mutex reaper_mutex_;
    std::condition_variable reaper_wake_;
    std::condition_variable reaper_idle_;
    std::deque<std::vector<JavaObject*>> retired_;
    bool reaper_busy_ = false;
    bool reaper_stop_ = false;
    std::thread reaper_;
    size_t used_bytes_ = 0;
    size_t allocated_since_sweep_ = 0;
    size_t live_after_sweep_ = 0;
    uint32_t epoch_ = 0;
};

} // namespace tvbox
