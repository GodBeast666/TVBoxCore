#include "dex/dex_bundle.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <stdexcept>

#include "dex/arm64_elf.h"
#include "utils/string_utils.h"

namespace tvbox {
namespace {
void appendJniName(std::string& symbol, const std::string& value) {
    for (char16_t ch : str::utf8ToUtf16(value)) {
        if (ch == '/') symbol += '_';
        else if (ch == '_') symbol += "_1";
        else if (ch == ';') symbol += "_2";
        else if (ch == '[') symbol += "_3";
        else if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))
            symbol += static_cast<char>(ch);
        else {
            symbol += "_0";
            for (int shift = 12; shift >= 0; shift -= 4) symbol += "0123456789abcdef"[(ch >> shift) & 15];
        }
    }
}
} // namespace

std::string jniLongSymbol(const MethodInfo& method) {
    std::string symbol = "Java_";
    appendJniName(symbol, method.class_name.substr(1, method.class_name.size() - 2));
    symbol += '_';
    appendJniName(symbol, method.name);
    symbol += "__";
    appendJniName(symbol, method.descriptor.substr(1, method.descriptor.find(')') - 1));
    return symbol;
}

namespace {

// ADRP + ADD: reconstruct the literal address relative to each instruction's page.
bool literal(const Arm64Elf& elf, uint64_t pc, uint32_t page, uint32_t add,
             unsigned reg, std::string_view expected) {
    if ((page & 0x9f00001f) != (0x90000000 | reg) ||
        (add & 0xffc003ff) != (0x91000000 | reg << 5 | reg)) return false;
    const uint32_t imm = ((page >> 5 & 0x7ffff) << 2) | (page >> 29 & 3);
    const int64_t pages = static_cast<int64_t>(imm ^ 0x100000) - 0x100000;
    const uint64_t va = (pc & ~uint64_t{4095}) + pages * 4096 + (add >> 10 & 4095);
    const auto* data = elf.read(va, expected.size() + 1);
    return data && data[expected.size()] == 0 && !std::memcmp(data, expected.data(), expected.size());
}

// The generated resolver selects GetMethodID / GetStaticMethodID by w3. Do not
// accept an arbitrary reachable helper just because it has the same arguments.
bool methodResolver(const Arm64Elf& elf, uint64_t address, bool paired) {
    constexpr uint32_t lookup[] = {
        0x7200031f, 0x52802108, 0x52807109, // tst w24,1; JNI table slots 33 / 113
        0xf94002c1, 0x9a881128, 0xf94002e9, // class, select slot, JNI table
        0xaa1703e0, 0xaa1503e2, 0xaa1403e3, // env, name, descriptor
        0xf8686928, 0xd63f0100, 0xf9000260  // indirect call and save method ID
    };
    constexpr uint32_t paired_lookup[] = {
        0xf9400348, 0x7200033f, 0x52802109, 0x5280710a, // JNI table, tst w25,1, slots 33 / 113
        0xf9400301, 0xaa1a03e0, 0x9a891149, 0xaa1503e2, 0xaa1403e3,
        0xf8696908, 0xd63f0100, 0xf9000260
    };
    static_assert(sizeof(lookup) == sizeof(paired_lookup));
    const auto* pattern = paired ? paired_lookup : lookup;
    // Bound the lookahead and stop at a return rather than searching other functions.
    for (unsigned offset = 0; offset < 512; offset += 4) {
        const auto* code = elf.read(address + offset, sizeof(lookup), 5);
        if (!code) break;
        uint32_t word;
        std::memcpy(&word, code, sizeof(word));
        if (word == 0xd65f03c0) break;
        if (word == pattern[0] && !std::memcmp(code, pattern, sizeof(lookup))) return true;
    }
    return false;
}

// Each layout pins the entire normal path except the three address loads and
// the resolver displacement. No inference from symbol name or size alone.
bool matches(const Arm64Elf& elf, const Arm64Symbol& function, std::string_view parent,
             std::string_view descriptor) {
    const bool with_int = descriptor == "(I)V";
    const bool paired = function.size == (with_int ? 256 : 248);
    if ((!paired && (!with_int || function.size != 228)) || function.value % 4) return false;
    uint32_t op[64];
    const auto* code = elf.read(function.value, function.size, 5);
    if (!code) return false;
    std::memcpy(op, code, function.size); // little-endian Windows x64

    // NewLocalRef(this), preserve env and (where applicable) the incoming jint.
    constexpr uint32_t grouped_entry[] = {
        0xd10143ff, 0xa9027bfd, 0x910083fd, 0xa90357f6, 0xa9044ff4, 0xd53bd056,
        0x2a0203f4, 0xf94016c8, 0xaa0003f3, 0xf81f83a8, 0xf9400008, 0xa9007fff,
        0xf9406508, 0xd63f0100, 0xb4000360
    };
    constexpr uint32_t paired_entry[] = {
        0xd10143ff, 0xa9027bfd, 0xa90357f6, 0xa9044ff4, 0x910083fd, 0xd53bd056,
        0x2a0203f4, 0xaa0003f3, 0xf94016c8, 0xf81f83a8, 0xf9400008, 0xa9007fff,
        0xf9406508, 0xd63f0100, 0xb4000460, 0xaa0003f5
    };
    constexpr uint32_t empty_entry[] = {
        0xd10143ff, 0xa9027bfd, 0xf9001bf5, 0xa9044ff4, 0x910083fd, 0xd53bd055,
        0xaa0003f3, 0xf94016a8, 0xf81f83a8, 0xf9400008, 0xa9007fff, 0xf9406508,
        0xd63f0100, 0xb4000440, 0xaa0003f4
    };
    // Resolver failure branches to the epilogue. Otherwise CallVoidMethodA
    // receives this and jvalue[0].i (if present), followed by ExceptionCheck.
    constexpr uint32_t grouped_call[] = {
        0x37000280, 0xf9400268, 0x910043e3, 0xf94003e2, 0xaa1303e0, 0xaa1503e1,
        0xb90013f4, 0xf940fd08, 0xd63f0100, 0xf9400268, 0xaa1303e0, 0xf9439108,
        0xd63f0100, 0x14000007
    };
    constexpr uint32_t paired_call[] = {
        0x370001a0, 0xf9400268, 0xf94003e2, 0x910043e3, 0xaa1303e0, 0xaa1503e1,
        0xb90013f4, 0xf940fd08, 0xd63f0100, 0xf9400268, 0xaa1303e0, 0xf9439108, 0xd63f0100
    };
    constexpr uint32_t empty_call[] = {
        0x37000180, 0xf9400268, 0xf94003e2, 0x910043e3, 0xaa1303e0, 0xaa1403e1,
        0xf940fd08, 0xd63f0100, 0xf9400268, 0xaa1303e0, 0xf9439108, 0xd63f0100
    };
    const auto at = [&](unsigned index, const auto& pattern) {
        return std::equal(std::begin(pattern), std::end(pattern), op + index);
    };
    if (!paired) {
        if (!at(0, grouped_entry) || op[18] != 0xaa0003f5 || !at(27, grouped_call)) return false;
    } else if (with_int) {
        if (!at(0, paired_entry) || !at(27, paired_call)) return false;
    } else if (!at(0, empty_entry) || !at(26, empty_call)) return false;

    const unsigned end = !paired ? 47 : with_int ? 40 : 38;
    const uint32_t finish[] = {
        with_int ? 0xf94016c8u : 0xf94016a8u, 0xf85f83a9, 0xeb09011f,
        paired ? 0x54000281u : 0x540000c1u, 0xa9444ff4, with_int ? 0xa94357f6u : 0xf9401bf5u,
        0xa9427bfd, 0x910143ff, 0xd65f03c0
    };
    constexpr uint32_t setup[] = {0x910023e1, 0x910003e2, 0xaa1303e0, 0x2a1f03e3};
    const unsigned branch = with_int ? 26 : 25;
    if (!at(end, finish) || !at(branch - 4, setup) || (op[branch] & 0xfc000000) != 0x94000000 ||
        (op[function.size / 4 - 1] & 0xfc000000) != 0x94000000) return false;
    const int64_t delta = static_cast<int64_t>((op[branch] & 0x03ffffff) ^ 0x02000000) - 0x02000000;
    const auto resolver = function.value + branch * 4 + delta * 4;
    if ((resolver >= function.value && resolver - function.value < function.size) ||
        !methodResolver(elf, resolver, paired)) return false;
    const std::string_view args[] = {parent, "<init>", descriptor};
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned page = paired ? branch - 10 + 2 * i : 15 + i;
        if (!literal(elf, function.value + page * 4, op[page], op[paired ? page + 1 : 19 + i], 4 + i, args[i]))
            return false;
    }
    return true;
}

bool forwardsTo(const DexBundle& bundle, const ClassInfo& child, const MethodInfo& method) {
    const auto symbol = jniLongSymbol(method);
    const auto parent = std::string_view(child.super_name).substr(1, child.super_name.size() - 2);
    for (const auto& library : bundle.arm64Libraries()) {
        try {
            const auto image = bundle.arm64Image(library);
            if (!image) continue;
            const auto& elf = *image;
            for (size_t i = 0; i < elf.symbols().size(); ++i) {
                const auto& sym = elf.symbols()[i];
                if (sym.section && sym.info == 0x12 && elf.name(i) == symbol) // GLOBAL FUNC
                    return matches(elf, sym, parent, method.descriptor);
            }
        } catch (const std::runtime_error&) {
            // An unsupported ELF is not evidence that the method forwards.
        }
    }
    return false;
}
} // namespace

bool DexBundle::forwardsConstructor(const DexFile& dex, const MethodInfo& method) const {
    if (!method.is_native || method.is_static || method.name != "<init>" ||
        (method.descriptor != "(I)V" && method.descriptor != "()V") || findDex(method.class_name) != &dex)
        return false;
    const auto* child = dex.findClass(method.class_name);
    if (!child || child->name.size() < 3 || child->super_name.size() < 3) return false;
    const auto key = child->name + method.descriptor;
    {
        std::lock_guard<std::mutex> lock(archive_mutex_);
        const auto it = constructor_forwarders_.find(key);
        if (it != constructor_forwarders_.end()) return it->second;
    }
    const bool verified = forwardsTo(*this, *child, method);
    // Cache the layout verdict per overload, never an interpreter-specific host binding.
    std::lock_guard<std::mutex> lock(archive_mutex_);
    return constructor_forwarders_.emplace(key, verified).first->second;
}
} // namespace tvbox
