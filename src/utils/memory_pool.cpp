#include "utils/memory_pool.h"

#include <cstdlib>
#include <limits>

namespace tvbox {

namespace {
constexpr size_t kMinBlockSize = 4096;
} // namespace

MemoryPool::MemoryPool(size_t block_size) {
    block_size_ = block_size < kMinBlockSize ? kMinBlockSize : block_size;
}

MemoryPool::~MemoryPool() {
    reset();
    for (Block& block : blocks_) {
        std::free(block.data);
    }
    blocks_.clear();
    capacity_bytes_ = 0;
}

bool MemoryPool::addBlock(size_t at_least) {
    size_t size = block_size_;
    if (size < at_least) size = at_least;

    uint8_t* data = static_cast<uint8_t*>(std::malloc(size));
    if (data == nullptr) return false;

    blocks_.push_back({data, size});
    capacity_bytes_ += size;
    current_block_ = blocks_.size() - 1;
    current_offset_ = 0;
    return true;
}

void* MemoryPool::alloc(size_t size, size_t alignment) {
    if (size == 0 || alignment == 0 || (alignment & (alignment - 1)) != 0 ||
        size > (std::numeric_limits<size_t>::max)() - (alignment - 1)) return nullptr;

    const auto paddingFor = [&](const Block& block) {
        const auto address = reinterpret_cast<uintptr_t>(block.data + current_offset_);
        return static_cast<size_t>((0 - address) & (alignment - 1));
    };
    if (blocks_.empty()) {
        if (!addBlock(size + alignment - 1)) return nullptr;
    }
    size_t padding = paddingFor(blocks_[current_block_]);
    const size_t remaining = blocks_[current_block_].capacity - current_offset_;
    if (padding > remaining || size > remaining - padding) {
        if (!addBlock(size + alignment - 1)) return nullptr;
        padding = paddingFor(blocks_[current_block_]);
    }
    uint8_t* pointer = blocks_[current_block_].data + current_offset_ + padding;
    current_offset_ += padding + size;
    used_bytes_ += padding + size;
    return pointer;
}

void MemoryPool::reset() {
    // 逆序析构，符合栈式生命周期
    for (auto it = destructors_.rbegin(); it != destructors_.rend(); ++it) {
        if (it->destroy != nullptr && it->object != nullptr) {
            it->destroy(it->object);
        }
    }
    destructors_.clear();

    // 保留第一块，其余释放，避免反复分配
    for (size_t i = 1; i < blocks_.size(); ++i) {
        capacity_bytes_ -= blocks_[i].capacity;
        std::free(blocks_[i].data);
    }
    if (!blocks_.empty()) {
        blocks_.resize(1);
    }

    current_block_ = 0;
    current_offset_ = 0;
    used_bytes_ = 0;
}

} // namespace tvbox
