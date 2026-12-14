#include "dex/jni_cpu.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace tvbox::jni64 {
namespace {
using U = uint64_t;
U low(unsigned bits) { return ~U{0} >> (64 - bits); }
double scalar(const U& raw, bool wide) {
    if (wide) {
        double value;
        std::memcpy(&value, &raw, sizeof(value));
        return value;
    }
    float value;
    std::memcpy(&value, &raw, sizeof(value));
    return value;
}
U extend(U value, unsigned bits) {
    const U sign = U{1} << (bits - 1);
    return ((value & low(bits)) ^ sign) - sign;
}
U rotate(U value, unsigned amount, unsigned bits) {
    value &= low(bits);
    return amount ? ((value >> amount) | (value << (bits - amount))) & low(bits) : value;
}
U shifted(U value, unsigned kind, unsigned amount, unsigned bits) {
    if (amount >= bits) throw std::runtime_error("invalid JNI shift");
    switch (kind) {
        case 0: return value << amount;
        case 1: return (value & low(bits)) >> amount;
        case 2: return static_cast<int64_t>(extend(value, bits)) >> amount;
        default: return rotate(value, amount, bits);
    }
}
U logicalMask(uint32_t ins, unsigned bits) {
    const unsigned s = ins >> 10 & 63, r = ins >> 16 & 63;
    unsigned width = 64;
    const unsigned len = ((ins >> 16) & 64) | (~s & 63);
    while (width > len) width >>= 1;
    if (width < 2 || width > bits || (s & (width - 1)) == width - 1)
        throw std::runtime_error("invalid JNI logical mask");
    U value = rotate(low((s & (width - 1)) + 1), r & (width - 1), width);
    for (; width < bits; width *= 2) value |= value << width;
    return value;
}
} // namespace

Cpu::Cpu(const Arm64Elf& elf) {
    // Native methods in bundled Android libraries may allocate temporary C++
    // strings and response objects. Keep those allocations in the private
    // guest address space, with headroom independent of the JNI table layout.
    constexpr uint64_t kPrivateGuestSize = 4u << 20;
    regions.push_back({env, kPrivateGuestSize, nullptr,
                       std::vector<uint8_t>(kPrivateGuestSize), false});
    for (const auto& seg : elf.loads()) {
        if (seg.va + seg.memory_size > (64u << 20) || (seg.flags & 3) == 3 || regions.size() > 64)
            throw std::runtime_error("unsupported JNI image layout");
        const auto* data = seg.file_size ? elf.read(seg.va, seg.file_size, 0) : nullptr;
        Region region{base + seg.va, seg.memory_size, data, {}, (seg.flags & 1) != 0};
        if (seg.flags & 2) {
            region.storage.resize(seg.memory_size);
            if (data) std::memcpy(region.storage.data(), data, seg.file_size);
        } else if (seg.file_size != seg.memory_size || !data) {
            throw std::runtime_error("unsupported JNI readonly segment");
        }
        regions.push_back(std::move(region));
    }
}
void Cpu::read(U addr, void* data, size_t size) const {
    for (const auto& r : regions) if (r.contains(addr, size)) {
        const auto* p = r.storage.empty() ? r.source : r.storage.data();
        std::memcpy(data, p + (addr - r.begin), size);
        return;
    }
    throw std::runtime_error("JNI read outside mapped memory");
}
void Cpu::write(U addr, const void* data, size_t size) {
    reserved_size = 0;
    for (auto& r : regions) if (!r.storage.empty() && r.contains(addr, size)) {
        std::memcpy(r.storage.data() + (addr - r.begin), data, size);
        return;
    }
    throw std::runtime_error("JNI write outside writable memory");
}
std::string Cpu::text(U addr, size_t limit) const {
    for (const auto& r : regions) if (r.contains(addr, 1)) {
        const auto* p = reinterpret_cast<const char*>(r.storage.empty() ? r.source : r.storage.data()) + (addr - r.begin);
        const size_t count = std::min<U>(limit, r.size - (addr - r.begin));
        if (auto* end = static_cast<const char*>(std::memchr(p, 0, count))) return {p, end};
        break;
    }
    throw std::runtime_error("invalid or unterminated JNI string");
}
bool Cpu::condition(unsigned cond) const {
    const bool flags[] = {z, c, n, overflow, c && !z, n == overflow, !z && n == overflow, true};
    return cond >= 14 || (flags[cond / 2] != bool(cond & 1));
}

// Read through a temporary when destination aliases an input.
bool Cpu::vectorOp(uint32_t ins) {
    const unsigned d = ins & 31, a = ins >> 5 & 31, b = ins >> 16 & 31;
    const uint32_t unary = ins & 0xfffffc00, binary = ins & 0xffe0fc00;
    Vec out{};
    auto* dest = reinterpret_cast<uint8_t*>(out.data());
    const auto* left = reinterpret_cast<const uint8_t*>(v[a].data());
    const auto* right = reinterpret_cast<const uint8_t*>(v[b].data());
    if ((ins & 0xbfff2000) == 0x0d400000 || (ins & 0xbfff2000) == 0x0d000000) {
        // LD1/ST1 single lane, no writeback. Other lanes must survive LD1.
        const unsigned scale = ins >> 14 & 3;
        const unsigned index = (ins >> 27 & 8) | (ins >> 10 & 7);
        if (scale == 3 || (scale == 1 && (index & 1)) || (scale == 2 && (index & 2))) return false;
        const unsigned width = scale == 2 && (index & 1) ? 8 : 1u << scale;
        if (width == 8 && (index & 4)) return false;
        auto* lane = reinterpret_cast<uint8_t*>(v[d].data()) + (index & ~(width - 1));
        if (ins & (1u << 22)) read(x[a], lane, width);
        else write(x[a], lane, width);
        return true;
    } else if ((ins & 0xbfe0fc00) == 0x0e003c00) { // UMOV
        const unsigned width = b & -b;
        if (!width || width > 8 || (width == 8) != bool(ins & (1u << 30))) return false;
        U value = 0;
        std::memcpy(&value, left + (b - width) / 2, width);
        if (d != 31) x[d] = value;
        return true;
    } else if ((ins & 0xfff8fc00) == 0x6f00e400) { // MOVI .2D, byte mask
        const unsigned imm = (ins >> 11 & 224) | a;
        for (int i = 0; i < 16; ++i) dest[i] = imm & (1 << (i % 8)) ? 255 : 0;
    } else if (unary == 0x2f08a400 || unary == 0x0e212800) {
        for (int i = 0; i < 8; ++i) {
            if (unary == 0x2f08a400) dest[2*i] = left[i]; // USHLL
            else dest[i] = left[2*i]; // XTN
        }
    } else if ((binary & ~0x6000u) == 0x4e000000) { // TBL
        const unsigned length = 16 * (1 + (ins >> 13 & 3));
        for (unsigned i = 0; i < 16; ++i) {
            const unsigned j = right[i];
            if (j < length) dest[i] = reinterpret_cast<const uint8_t*>(v[(a + j / 16) & 31].data())[j % 16];
        }
    } else if (unary == 0x6e180400) out = {v[d][0], v[a][0]};
    else if (unary == 0x4e080c00) out.fill(a == 31 ? 0 : x[a]);
    else for (unsigned i = 0; i < 2; ++i) {
        const U l = v[a][i], r = v[b][i];
        if (binary == 0x4e201c00) out[i] = l & r;
        else if (binary == 0x4ea01c00) out[i] = l | r;
        else if (binary == 0x6e201c00 || binary == 0x2e201c00) out[i] = i && !(ins & (1u<<30)) ? 0 : l ^ r;
        else if (binary == 0x4ee08400) out[i] = l + r;
        else if (unary == 0x6ee0b800) out[i] = -l;
        else if ((ins & 0xffc0fc00) == 0x4f405400) out[i] = l << (ins >> 16 & 63);
        else if (binary == 0x6ee04400) {
            const int shift = static_cast<int8_t>(r);
            out[i] = shift <= -64 || shift >= 64 ? 0 : shift < 0 ? l >> -shift : l << shift;
        } else return false;
    }
    v[d] = out;
    return true;
}

U Cpu::step(U pc) {
    if (!code || !code->contains(pc, 4)) {
        code = nullptr;
        for (const auto& r : regions) if (r.executable && r.contains(pc, 4)) { code = &r; break; }
    }
    if (!code || (pc & 3)) throw std::runtime_error("invalid JNI instruction address");
    uint32_t op;
    std::memcpy(&op, code->source + (pc - code->begin), 4);
    const unsigned d = op & 31, a = op >> 5 & 31, b = op >> 16 & 31;
    const unsigned bits = op >> 31 ? 64 : 32, amount = op >> 10 & 63, mode = op >> 22 & 3;
    const U mask = low(bits), sign = U{1} << (bits - 1), next = pc + 4;
    const auto src = [&](unsigned i) -> U { return i == 31 ? 0 : x[i]; };
    const auto put = [&](U value, bool sp = false) { if (d != 31 || sp) x[d] = value & mask; };
    const auto match = [&](uint32_t m, uint32_t val) { return (op & m) == val; };
    const auto branch = [&](unsigned width) { return pc + 4 * extend(op >> 5, width); };
    if (match(0x7c000000, 0x14000000)) {
        if (op >> 31) x[LR] = next;
        return pc + 4 * extend(op, 26);
    }
    if (match(0xfffffc1f, 0xd61f0000) || match(0xfffffc1f, 0xd63f0000) || match(0xfffffc1f, 0xd65f0000)) {
        const auto target = src(a);
        if (op & (1u << 21)) x[LR] = next;
        return target;
    }
    if (match(0xff000010, 0x54000000)) return condition(op & 15) ? branch(19) : next;
    if (match(0x7e000000, 0x34000000)) return bool(src(d) & mask) == bool(op & (1u<<24)) ? branch(19) : next;
    if (match(0x7e000000, 0x36000000)) {
        const unsigned bit = (op >> 31) * 32 + (op >> 19 & 31);
        return ((src(d) >> bit) & 1) == (op >> 24 & 1) ? branch(14) : next;
    }
    if (match(0x1f000000, 0x10000000)) { // ADR, ADRP
        const U delta = extend(((op >> 5 & 0x7ffff) << 2) | (op >> 29 & 3), 21);
        if (d != 31) x[d] = op >> 31 ? (pc & ~U{4095}) + delta * 4096 : pc + delta;
    } else if (match(0x3ffffc00, 0x08dffc00) || match(0x3ffffc00, 0x085ffc00)) {
        // LDAR / LDAXR. Each invocation has a single private guest thread.
        const unsigned size = 1u << (op >> 30);
        U value = 0;
        read(x[a], &value, size);
        if (!(op & (1u<<23))) { reservation = x[a]; reserved_size = size; }
        if (d != 31) x[d] = value;
    } else if (match(0x3ffffc00, 0x089ffc00) || match(0x3fe0fc00, 0x0800fc00)) {
        const unsigned size = 1u << (op >> 30);
        const bool exclusive = !(op & (1u<<23));
        const bool ok = !exclusive || (reserved_size == size && reservation == x[a]);
        const U value = src(d);
        if (ok) write(x[a], &value, size);
        reserved_size = 0;
        if (exclusive && b != 31) x[b] = !ok;
    } else if (match(0x3a000000, 0x28000000) || match(0x3a000000, 0x38000000)) {
        const bool pair = !(op & (1u<<28)), simd = op & (1u<<26);
        unsigned scale = op >> 30;
        bool load = mode & 1, signed_load = false;
        U addr = x[a], offset = 0;
        unsigned update = 2; // 1 post-index, 2 offset, 3 pre-index
        if (pair) {
            if (scale == 3 || (!simd && scale == 1)) throw std::runtime_error("unsupported JNI pair");
            scale = simd ? scale + 2 : 2 + scale / 2;
            offset = extend(op >> 15, 7) << scale;
            update = op >> 23 & 3;
        } else {
            if (simd && mode >= 2) {
                if (scale) throw std::runtime_error("invalid JNI vector size");
                scale = 4;
            } else if (!simd && mode >= 2) {
                if (scale == 3 || (scale == 2 && mode == 3)) throw std::runtime_error("unsupported JNI load");
                signed_load = load = true;
            }
            if (op & (1u<<24)) offset = U(op >> 10 & 4095) << scale;
            else if (op & (1u<<21)) {
                if ((op >> 10 & 3) != 2 || !(op & (1u<<14))) throw std::runtime_error("unsupported JNI address mode");
                offset = src(b);
                if (!(op & (1u<<13))) offset &= 0xffffffff;
                if (match(0xe000, 0xc000)) offset = extend(offset, 32);
                if (op & (1u<<12)) offset <<= scale;
            } else {
                offset = extend(op >> 12, 9);
                update = op >> 10 & 3;
            }
        }
        if (update != 1) addr += offset;
        const unsigned size = 1u << scale;
        const auto transfer = [&](unsigned index, U pos) {
            if (simd) {
                if (load) { v[index] = {}; read(pos, v[index].data(), size); }
                else write(pos, v[index].data(), size);
            } else if (load) {
                U value = 0;
                read(pos, &value, size);
                if (signed_load) value = extend(value, size * 8) & (mode == 3 ? 0xffffffff : ~U{0});
                if (index != 31) x[index] = value;
            } else {
                U value = src(index);
                write(pos, &value, size);
            }
        };
        transfer(d, addr);
        if (pair) transfer(amount & 31, addr + size);
        if (update & 1) x[a] += offset;
    } else if (match(0x1f800000, 0x12800000)) { // MOVN, MOVZ, MOVK
        const unsigned shift = (op >> 21 & 3) * 16, kind = op >> 29 & 3;
        if (shift >= bits || kind == 1) throw std::runtime_error("invalid JNI move");
        const U imm = U(op >> 5 & 65535) << shift;
        put(!kind ? ~imm : kind == 2 ? imm : (src(d) & ~(U{65535} << shift)) | imm);
    } else if (match(0x1f800000, 0x11000000) || match(0x1f200000, 0x0b000000)) {
        const bool immediate = op & (1u<<28), sub = op & (1u<<30), flags = op & (1u<<29);
        if (!immediate && mode == 3) throw std::runtime_error("invalid JNI add shift");
        const U l = (immediate ? x[a] : src(a)) & mask;
        const U r = immediate ? U(op >> 10 & 4095) << (mode * 12) : shifted(src(b), mode, amount, bits) & mask;
        const U value = (sub ? l - r : l + r) & mask;
        if (flags) {
            n = value & sign; z = !value; c = sub ? l >= r : value < l;
            overflow = ((sub ? (l ^ r) : ~(l ^ r)) & (l ^ value) & sign) != 0;
        }
        put(value, immediate && !flags);
    } else if (match(0x1f800000, 0x12000000) || match(0x1f000000, 0x0a000000)) {
        const bool immediate = op & (1u<<28);
        const unsigned kind = op >> 29 & 3;
        U r = immediate ? logicalMask(op, bits) : shifted(src(b), mode, amount, bits);
        if (!immediate && (op & (1u<<21))) r = ~r;
        const U l = src(a), result = (kind == 1 ? l | r : kind == 2 ? l ^ r : l & r) & mask;
        if (kind == 3) { n = result & sign; z = !result; c = overflow = false; }
        put(result, immediate && kind != 3);
    } else if (match(0x3fe00410, 0x3a400000)) { // CCMP, CCMN
        if (condition(op >> 12 & 15)) {
            const U l = src(a) & mask, r = (op & 0x800) ? b : src(b) & mask;
            const bool sub = op & (1u<<30);
            const U value = (sub ? l - r : l + r) & mask;
            n = value & sign; z = !value; c = sub ? l >= r : value < l;
            overflow = ((sub ? (l ^ r) : ~(l ^ r)) & (l ^ value) & sign) != 0;
        } else { n = op & 8; z = op & 4; c = op & 2; overflow = op & 1; }
    } else if (match(0x3fe00800, 0x1a800000)) { // CSEL family
        U alt = src(b);
        if (op & (1u<<30)) alt = ~alt;
        put(condition(op >> 12 & 15) ? src(a) : alt + (op >> 10 & 1));
    } else if (match(0x1f800000, 0x13000000)) { // SBFM, BFM, UBFM
        const unsigned kind = op >> 29 & 3, r = op >> 16 & 63;
        if (kind == 3 || r >= bits || amount >= bits || (op >> 22 & 1) != (op >> 31))
            throw std::runtime_error("invalid JNI bitfield");
        const unsigned count = amount >= r ? amount - r + 1 : amount + 1, shift = amount >= r ? 0 : bits - r;
        U value = (src(a) >> (shift ? 0 : r)) & low(count);
        if (!kind) value = extend(value, count);
        put((value << shift) | (kind == 1 ? src(d) & ~(low(count) << shift) : 0));
    } else if (match(0xffbffc00, 0x1e204000)) { // FMOV S/S or D/D
        v[d] = {v[a][0] & low(mode ? 64 : 32), 0};
    } else if (match(0xffa0fc1f, 0x1e202000) || match(0xffbffc1f, 0x1e202008)) {
        const double l = scalar(v[a][0], mode), r = d ? 0.0 : scalar(v[b][0], mode);
        // FCMP: unordered sets C and V, ordered comparisons set NZC normally.
        n = l < r; z = l == r; c = !n; overflow = l != l || r != r;
    } else if (match(0x7fbffc00, 0x1e380000)) { // FCVTZS, saturate before converting
        const double value = scalar(v[a][0], mode), limit = static_cast<double>(sign);
        put(value != value ? 0 : value >= limit ? sign - 1 : value <= -limit ? sign :
            static_cast<U>(static_cast<int64_t>(value)));
    } else if (match(0xfffffc00, 0x9e670000) || match(0xfffffc00, 0x1e270000)) {
        v[d] = {src(a) & mask, 0};
    } else if (match(0xfffffc00, 0x9e660000) || match(0xfffffc00, 0x1e260000)) {
        put(v[a][0]);
    } else if (match(0xffffffe0, 0xd53bd040)) {
        if (d != 31) x[d] = x[TPIDR_EL0];
    } else if (op != 0xd503201f && op != 0xd503233f && op != 0xd50323bf &&
               !match(0xffffff1f, 0xd503241f) && !vectorOp(op)) {
        char msg[100];
        std::snprintf(msg, sizeof(msg), "unsupported JNI instruction %08x pc=+%llx", op,
                      static_cast<unsigned long long>(pc - base));
        throw std::runtime_error(msg);
    }
    return next;
}
} // namespace tvbox::jni64
