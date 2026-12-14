#include "dex/guard_config.h"

#include <algorithm>
#include <map>
#include <numeric>

#include "utils/string_utils.h"

namespace tvbox {
namespace {

uint64_t littleEndian(const std::vector<uint8_t>& bytes, size_t offset, size_t width) {
    uint64_t value = 0;
    for (size_t i = 0; i < width; ++i) value |= uint64_t{bytes[offset + i]} << (8 * i);
    return value;
}

struct Segment {
    uint64_t address;
    size_t offset;
    size_t size;
    uint32_t flags;

    bool contains(uint64_t start, size_t length) const {
        return start >= address && length <= size && start - address <= size - length;
    }
};

int64_t signedImmediate(uint32_t bits, unsigned width) {
    const int64_t sign = int64_t{1} << (width - 1);
    return (static_cast<int64_t>(bits) ^ sign) - sign;
}

} // namespace

std::optional<GuardConfig> GuardConfig::fromArm64Library(const std::vector<uint8_t>& elf) {
    // Only read file-backed segments of a little-endian AArch64 shared object.
    if (elf.size() < 64 || littleEndian(elf, 0, 4) != 0x464c457f || elf[4] != 2 || elf[5] != 1 ||
        littleEndian(elf, 16, 2) != 3 || littleEndian(elf, 18, 2) != 183) return std::nullopt;
    const uint64_t headers = littleEndian(elf, 32, 8);
    const auto entry_size = littleEndian(elf, 54, 2);
    const auto count = littleEndian(elf, 56, 2);
    if (entry_size != 56 || count > 128 || headers > elf.size() ||
        count * entry_size > elf.size() - headers) return std::nullopt;

    std::vector<Segment> mapped;
    for (size_t i = 0; i < count; ++i) {
        const size_t header = static_cast<size_t>(headers + i * entry_size);
        if (littleEndian(elf, header, 4) != 1) continue;
        const auto flags = static_cast<uint32_t>(littleEndian(elf, header + 4, 4));
        const auto offset = littleEndian(elf, header + 8, 8);
        const auto address = littleEndian(elf, header + 16, 8);
        const auto length = littleEndian(elf, header + 32, 8);
        if (offset > elf.size() || length > elf.size() - offset || address > UINT64_MAX - length) {
            return std::nullopt;
        }
        mapped.push_back({address, static_cast<size_t>(offset), static_cast<size_t>(length), flags});
    }

    // The encoder and decoder pass the same linked data and length to the stream cipher.
    // Resolve the AArch64 ADRP/ADD pair rather than assuming a file offset or JAR hash.
    std::map<std::pair<size_t, uint64_t>, unsigned> references;
    for (const auto& code : mapped) {
        if (!(code.flags & 1) || code.size < 16) continue;
        const size_t alignment = static_cast<size_t>((4 - (code.address & 3)) & 3);
        for (size_t i = alignment; i <= code.size - 16; i += 4) {
            const size_t start = code.offset + i;
            const auto page = static_cast<uint32_t>(littleEndian(elf, start, 4));
            if ((page & 0x9f00001f) != 0x90000002 || littleEndian(elf, start + 4, 4) != 0x528001a3) continue;
            const auto add = static_cast<uint32_t>(littleEndian(elf, start + 8, 4));
            const auto branch = static_cast<uint32_t>(littleEndian(elf, start + 12, 4));
            if ((add & 0xffc003ff) != 0x91000042 || (branch & 0xfc000000) != 0x94000000) continue;
            const auto pc = code.address + i;
            const auto page_bits = (((page >> 5) & 0x7ffff) << 2) | ((page >> 29) & 3);
            const auto data_address = (pc & ~uint64_t{0xfff}) + signedImmediate(page_bits, 21) * 4096 +
                ((add >> 10) & 0xfff);
            const auto callee = pc + 12 + signedImmediate(branch & 0x3ffffff, 26) * 4;
            if (!code.contains(callee, 4)) continue;
            for (const auto& data : mapped) {
                if (!(data.flags & 2) || !data.contains(data_address, 13)) continue;
                const size_t key_offset = data.offset + static_cast<size_t>(data_address - data.address);
                ++references[{key_offset, callee}];
            }
        }
    }
    std::optional<GuardConfig> config;
    for (const auto& [reference, count] : references) {
        if (count < 2) continue;
        if (config) return std::nullopt;
        config.emplace();
        for (size_t i = 0; i < config->key_.size(); ++i) {
            config->key_[i] = elf[reference.first + i] ^ 0x15;
        }
    }
    return config;
}

void GuardConfig::transform(std::string& bytes) const {
    std::array<uint8_t, 256> state{};
    std::iota(state.begin(), state.end(), 0u);
    size_t j = 0;
    for (size_t i = 0; i < state.size(); ++i) {
        j = (j + state[i] + key_[i % key_.size()]) & 255;
        std::swap(state[i], state[j]);
    }
    j = 0;
    size_t i = 0;
    for (char& byte : bytes) {
        i = (i + 1) & 255;
        j = (j + state[i]) & 255;
        std::swap(state[i], state[j]);
        byte ^= static_cast<char>(state[(state[i] + state[j]) & 255]);
    }
}

std::optional<std::string> GuardConfig::encrypt(const std::string& input) const {
    if (!str::isValidUtf8(input)) return std::nullopt;
    auto text = str::utf8ToUtf16(input);
    for (auto& ch : text) {
        if (ch >= 0xfffe) return std::nullopt;
        ch = static_cast<char16_t>(ch + 2);
    }
    auto bytes = str::utf16ToUtf8(text);
    transform(bytes);
    return str::base64Encode(bytes);
}

std::optional<std::string> GuardConfig::decrypt(const std::string& input) const {
    std::string bytes;
    if (!str::base64Decode(input, bytes)) return std::nullopt;

    transform(bytes);
    if (!str::isValidUtf8(bytes)) return std::nullopt;
    auto text = str::utf8ToUtf16(bytes);
    for (char16_t& ch : text) {
        if (ch < 2) return std::nullopt;
        ch = static_cast<char16_t>(ch - 2);
    }
    return str::utf16ToUtf8(text);
}

} // namespace tvbox
