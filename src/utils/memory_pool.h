#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>
#include <vector>

namespace tvbox {

// 轻量 arena 分配器：一次性申请大块内存，按对象的对齐要求分配。
// reset() 会先按构造逆序调用所有托管控件的析构函数，再回收内存。
// 适合生命周期整齐划一的场景（如一次 Java 方法调用产生的对象图）。
//
// 注意：reset() 之后所有由本池分配的指针立即失效。
class MemoryPool {
public:
    explicit MemoryPool(size_t block_size = 256 * 1024);
    ~MemoryPool();

    MemoryPool(const MemoryPool&) = delete;
    MemoryPool& operator=(const MemoryPool&) = delete;

    void* alloc(size_t size, size_t alignment = alignof(std::max_align_t));

    // 在池中构造对象，析构函数由池负责调用
    template <typename T, typename... Args>
    T* create(Args&&... args) {
        void* memory = alloc(sizeof(T), alignof(T));
        if (memory == nullptr) return nullptr;

        T* object = new (memory) T(std::forward<Args>(args)...);
        destructors_.push_back({object, [](void* p) { static_cast<T*>(p)->~T(); }});
        return object;
    }

    void reset();

    size_t usedBytes() const { return used_bytes_; }
    size_t capacityBytes() const { return capacity_bytes_; }
    size_t blockCount() const { return blocks_.size(); }

private:
    struct Block {
        uint8_t* data = nullptr;
        size_t capacity = 0;
    };

    struct DestructorEntry {
        void* object = nullptr;
        void (*destroy)(void*) = nullptr;
    };

    bool addBlock(size_t at_least);

    std::vector<Block> blocks_;
    size_t block_size_ = 256 * 1024;
    size_t current_block_ = 0;
    size_t current_offset_ = 0;
    size_t used_bytes_ = 0;
    size_t capacity_bytes_ = 0;
    std::vector<DestructorEntry> destructors_;
};

} // namespace tvbox
