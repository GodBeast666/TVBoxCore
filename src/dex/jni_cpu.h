#pragma once
#include "dex/arm64_elf.h"
#include <array>
#include <string>

namespace tvbox::jni64 {
constexpr uint64_t base = 0x10000000, env = 0x20000000;
enum Register { X0, X1, X2, X3, X4, X5, X6, X7, LR = 30, SP, TPIDR_EL0 };
// No host executable mapping. Only ELF code can be fetched, and only the
// private data segments and scratch memory are writable.
class Cpu {
public:
    explicit Cpu(const Arm64Elf& elf);
    uint64_t reg(unsigned i) const { return x[i]; }
    void set(unsigned i, uint64_t value) { x[i] = value; }
    void setDouble(uint64_t bits) { v[0] = {bits, 0}; }
    void word(uint64_t addr, uint64_t value) { write(addr, &value, 8); }
    void read(uint64_t addr, void* data, size_t size) const;
    void write(uint64_t addr, const void* data, size_t size);
    std::string text(uint64_t addr, size_t limit = 512) const;
    uint64_t step(uint64_t pc);
private:
    struct Region {
        uint64_t begin, size;
        const uint8_t* source;
        std::vector<uint8_t> storage;
        bool executable;
        bool contains(uint64_t addr, size_t count) const {
            return addr >= begin && count <= size && addr - begin <= size - count;
        }
    };
    std::vector<Region> regions;
    const Region* code = nullptr;
    uint64_t x[33]{};
    uint64_t reservation = 0;
    unsigned reserved_size = 0;
    using Vec = std::array<uint64_t, 2>;
    Vec v[32]{};
    bool n = false, z = false, c = false, overflow = false;
    bool condition(unsigned cond) const;
    bool vectorOp(uint32_t ins);
};
} // namespace tvbox::jni64
