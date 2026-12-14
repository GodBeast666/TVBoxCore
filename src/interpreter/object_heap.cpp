#include "interpreter/object_heap.h"

#include <algorithm>

namespace tvbox {

ObjectHeap::ObjectHeap() = default;

ObjectHeap::~ObjectHeap() {
    releaseAll();
    if (reaper_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(reaper_mutex_);
            reaper_stop_ = true;
        }
        reaper_wake_.notify_all();
        reaper_.join();
    }
}

void ObjectHeap::reaperLoop() {
    std::unique_lock<std::mutex> lock(reaper_mutex_);
    for (;;) {
        reaper_wake_.wait(lock, [&] { return reaper_stop_ || !retired_.empty(); });
        if (retired_.empty()) return;
        auto batch = std::move(retired_.front());
        retired_.pop_front();
        reaper_busy_ = true;
        lock.unlock();
        for (auto* object : batch) delete object;
        lock.lock();
        reaper_busy_ = false;
        if (retired_.empty()) reaper_idle_.notify_all();
    }
}

void ObjectHeap::retire(std::vector<JavaObject*> dead) {
    if (dead.empty()) return;
    try {
        if (!reaper_.joinable()) reaper_ = std::thread([this] { reaperLoop(); });
        {
            std::lock_guard<std::mutex> lock(reaper_mutex_);
            retired_.push_back(std::move(dead));
        }
        reaper_wake_.notify_one();
        return;
    } catch (...) {
    }
    for (auto* object : dead) delete object;
}

void ObjectHeap::drainRetired() {
    if (!reaper_.joinable()) return;
    std::unique_lock<std::mutex> lock(reaper_mutex_);
    reaper_idle_.wait(lock, [&] { return retired_.empty() && !reaper_busy_; });
}

void ObjectHeap::track(JavaObject* object, size_t bytes) {
    try {
        objects_.push_back({object, bytes});
    } catch (...) {
        delete object;
        throw;
    }
    used_bytes_ += bytes;
    allocated_since_sweep_ += bytes;
}

JavaObject* ObjectHeap::createInstance(const std::string& class_name) {
    return create<JavaObject>(class_name);
}

JavaString* ObjectHeap::createString(const std::string& value) {
    return create<JavaString>(value);
}

JavaStringBuilder* ObjectHeap::createStringBuilder(const std::string& initial) {
    return initial.empty() ? create<JavaStringBuilder>() : create<JavaStringBuilder>(initial);
}

JavaList* ObjectHeap::createList() {
    return create<JavaList>();
}

JavaMap* ObjectHeap::createMap() {
    return create<JavaMap>();
}

JavaArray* ObjectHeap::createArray(ValueType element_type, size_t size) {
    return create<JavaArray>(element_type, size);
}

JavaArray* ObjectHeap::createArray(ValueType element_type, size_t size, const std::string& class_name) {
    return create<JavaArray>(element_type, size, class_name);
}

void ObjectHeap::releaseAll() {
    drainRetired();
    // 逆序析构，符合栈式生命周期
    for (auto it = objects_.rbegin(); it != objects_.rend(); ++it) delete it->object;
    objects_.clear();
    used_bytes_ = 0;
    allocated_since_sweep_ = 0;
    live_after_sweep_ = 0;
}

void ObjectHeap::collect() {
    releaseAll();
}

uint32_t ObjectHeap::beginMark() {
    if (++epoch_ == 0) {
        // Wrapped: reset every mark so stale values cannot match the new epoch.
        for (auto& entry : objects_) entry.object->gc_mark = 0;
        epoch_ = 1;
    }
    return epoch_;
}

size_t ObjectHeap::sweep() {
    std::vector<JavaObject*> dead;
    // Newest first, like releaseAll: a destructor never outlives an object created before it.
    for (auto it = objects_.rbegin(); it != objects_.rend(); ++it) {
        if (it->object->gc_mark == epoch_) {
            // Marking is complete, and dead objects have not yet been retired.
            if (it->object->has_weak_referent) {
                auto& slot = it->object->fields.at(JavaObject::kWeakReferent);
                const auto* target = static_cast<const JavaObject*>(slot.asObject());
                if (target && target->gc_mark != epoch_) slot = Value::makeObject(nullptr);
            }
            continue;
        }
        used_bytes_ -= it->bytes;
        dead.push_back(it->object);
        it->object = nullptr;
    }
    const size_t freed = dead.size();
    objects_.erase(std::remove_if(objects_.begin(), objects_.end(),
                                  [](const Entry& entry) { return entry.object == nullptr; }),
                   objects_.end());
    allocated_since_sweep_ = 0;
    live_after_sweep_ = used_bytes_;
    retire(std::move(dead));
    return freed;
}

} // namespace tvbox
