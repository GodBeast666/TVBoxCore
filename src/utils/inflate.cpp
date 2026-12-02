#include "utils/inflate.h"

#include <cstring>

namespace tvbox {

namespace {

constexpr size_t kMaxInflatedSize = 256u << 20;

// ---------------------------------------------------------------- 位读取器
class BitReader {
public:
    BitReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

    bool read(int bits, uint32_t& value) {
        if (!ensure(bits)) return false;
        value = buffer_ & ((1u << bits) - 1u);
        buffer_ >>= bits;
        count_ -= bits;
        return true;
    }

    void alignToByte() {
        const int drop = count_ % 8;
        buffer_ >>= drop;
        count_ -= drop;
    }

    // 读取对齐后的原始字节（用于 stored 块）
    bool readBytes(uint8_t* out, size_t length) {
        if (count_ != 0) return false;
        if (position_ + length > size_) return false;
        std::memcpy(out, data_ + position_, length);
        position_ += length;
        return true;
    }

    bool skipBytes(size_t length) {
        if (count_ != 0) return false;
        if (position_ + length > size_) return false;
        position_ += length;
        return true;
    }

    size_t bytesConsumed() const { return position_; }

private:
    bool ensure(int bits) {
        while (count_ < bits) {
            if (position_ >= size_) return false;
            buffer_ |= static_cast<uint32_t>(data_[position_++]) << count_;
            count_ += 8;
        }
        return true;
    }

    const uint8_t* data_;
    size_t size_;
    size_t position_ = 0;
    uint32_t buffer_ = 0;
    int count_ = 0;
};

// ---------------------------------------------------------------- 霍夫曼表
constexpr int kMaxBits = 15;
constexpr int kMaxSymbols = 288;

struct HuffmanTable {
    uint16_t counts[kMaxBits + 1] = {0};
    uint16_t symbols[kMaxSymbols] = {0};

    // 用码长数组构建规范霍夫曼表（puff 算法）
    bool build(const uint8_t* lengths, int symbol_count) {
        std::memset(counts, 0, sizeof(counts));

        for (int i = 0; i < symbol_count; ++i) {
            ++counts[lengths[i]];
        }
        counts[0] = 0;

        if (counts[0] == symbol_count) return true;     // 全零，合法（空树）

        // 检查是否为完整前缀码
        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= counts[len];
            if (left < 0) return false;
        }

        uint16_t offsets[kMaxBits + 2] = {0};
        for (int len = 1; len <= kMaxBits; ++len) {
            offsets[len + 1] = static_cast<uint16_t>(offsets[len] + counts[len]);
        }
        for (int i = 0; i < symbol_count; ++i) {
            if (lengths[i] != 0) {
                symbols[offsets[lengths[i]]++] = static_cast<uint16_t>(i);
            }
        }
        return true;
    }

    bool decode(BitReader& reader, int& symbol) const {
        int code = 0;
        int first = 0;
        int index = 0;

        for (int len = 1; len <= kMaxBits; ++len) {
            uint32_t bit = 0;
            if (!reader.read(1, bit)) return false;

            code |= static_cast<int>(bit);
            const int count = counts[len];
            if (code - first < count) {
                symbol = symbols[index + (code - first)];
                return true;
            }
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        return false;
    }
};

// ---------------------------------------------------------------- 长度/距离码表
constexpr uint16_t kLengthBase[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
    67, 83, 99, 115, 131, 163, 195, 227, 258};

constexpr uint8_t kLengthExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
    4, 4, 4, 4, 5, 5, 5, 5, 0};

constexpr uint16_t kDistanceBase[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};

constexpr uint8_t kDistanceExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

constexpr uint8_t kCodeLengthOrder[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

// ---------------------------------------------------------------- 块解码

bool inflateStoredBlock(BitReader& reader, std::vector<uint8_t>& output) {
    reader.alignToByte();

    uint8_t header[4];
    if (!reader.readBytes(header, 4)) return false;

    const uint16_t length = static_cast<uint16_t>(header[0] | (header[1] << 8));
    const uint16_t complement = static_cast<uint16_t>(header[2] | (header[3] << 8));
    if (static_cast<uint16_t>(length ^ 0xFFFF) != complement) return false;
    if (length > kMaxInflatedSize - output.size()) return false;

    const size_t start = output.size();
    output.resize(start + length);
    return reader.readBytes(output.data() + start, length);
}

bool inflateHuffmanBlock(BitReader& reader, std::vector<uint8_t>& output,
                         const HuffmanTable& literals, const HuffmanTable& distances) {
    while (true) {
        int symbol = 0;
        if (!literals.decode(reader, symbol)) return false;

        if (symbol < 256) {
            if (output.size() == kMaxInflatedSize) return false;
            output.push_back(static_cast<uint8_t>(symbol));
            continue;
        }
        if (symbol == 256) return true;     // 块结束

        const int length_index = symbol - 257;
        if (length_index < 0 || length_index >= 29) return false;

        uint32_t extra = 0;
        if (kLengthExtra[length_index] > 0 &&
            !reader.read(kLengthExtra[length_index], extra)) {
            return false;
        }
        const size_t length = kLengthBase[length_index] + extra;

        int distance_symbol = 0;
        if (!distances.decode(reader, distance_symbol)) return false;
        if (distance_symbol < 0 || distance_symbol >= 30) return false;

        extra = 0;
        if (kDistanceExtra[distance_symbol] > 0 &&
            !reader.read(kDistanceExtra[distance_symbol], extra)) {
            return false;
        }
        const size_t distance = kDistanceBase[distance_symbol] + extra;

        if (distance == 0 || distance > output.size()) return false;
        if (length > kMaxInflatedSize - output.size()) return false;

        // LZ77 回溯复制（支持重叠）
        const size_t start = output.size() - distance;
        output.reserve(output.size() + length);
        for (size_t i = 0; i < length; ++i) {
            output.push_back(output[start + i]);
        }
    }
}

bool buildFixedTables(HuffmanTable& literals, HuffmanTable& distances) {
    uint8_t literal_lengths[288];
    for (int i = 0; i < 144; ++i) literal_lengths[i] = 8;
    for (int i = 144; i < 256; ++i) literal_lengths[i] = 9;
    for (int i = 256; i < 280; ++i) literal_lengths[i] = 7;
    for (int i = 280; i < 288; ++i) literal_lengths[i] = 8;

    uint8_t distance_lengths[30];
    for (int i = 0; i < 30; ++i) distance_lengths[i] = 5;

    return literals.build(literal_lengths, 288) && distances.build(distance_lengths, 30);
}

bool buildDynamicTables(BitReader& reader, HuffmanTable& literals, HuffmanTable& distances) {
    uint32_t value = 0;
    if (!reader.read(5, value)) return false;
    const int literal_count = static_cast<int>(value) + 257;
    if (!reader.read(5, value)) return false;
    const int distance_count = static_cast<int>(value) + 1;
    if (!reader.read(4, value)) return false;
    const int code_length_count = static_cast<int>(value) + 4;

    if (literal_count > 286 || distance_count > 30) return false;

    uint8_t code_lengths[19] = {0};
    for (int i = 0; i < code_length_count; ++i) {
        if (!reader.read(3, value)) return false;
        code_lengths[kCodeLengthOrder[i]] = static_cast<uint8_t>(value);
    }

    HuffmanTable code_table;
    if (!code_table.build(code_lengths, 19)) return false;

    uint8_t lengths[286 + 30] = {0};
    const int total = literal_count + distance_count;
    int index = 0;

    while (index < total) {
        int symbol = 0;
        if (!code_table.decode(reader, symbol)) return false;

        if (symbol < 16) {
            lengths[index++] = static_cast<uint8_t>(symbol);
            continue;
        }

        int repeat = 0;
        uint8_t repeat_value = 0;

        if (symbol == 16) {
            if (index == 0) return false;
            repeat_value = lengths[index - 1];
            if (!reader.read(2, value)) return false;
            repeat = 3 + static_cast<int>(value);
        } else if (symbol == 17) {
            if (!reader.read(3, value)) return false;
            repeat = 3 + static_cast<int>(value);
        } else {
            if (!reader.read(7, value)) return false;
            repeat = 11 + static_cast<int>(value);
        }

        if (index + repeat > total) return false;
        for (int i = 0; i < repeat; ++i) {
            lengths[index++] = repeat_value;
        }
    }

    if (lengths[256] == 0) return false;    // 缺少块结束符

    return literals.build(lengths, literal_count) &&
           distances.build(lengths + literal_count, distance_count);
}

} // namespace

bool inflateRaw(const uint8_t* input, size_t input_size, std::vector<uint8_t>& output,
                size_t size_hint) {
    if (input == nullptr || input_size == 0) return false;

    output.clear();
    if (size_hint > 0 && size_hint < (256u << 20)) {
        output.reserve(size_hint);
    }

    BitReader reader(input, input_size);
    bool last_block = false;

    while (!last_block) {
        uint32_t final_bit = 0;
        if (!reader.read(1, final_bit)) return false;
        last_block = (final_bit == 1);

        uint32_t type = 0;
        if (!reader.read(2, type)) return false;

        switch (type) {
            case 0: {   // 未压缩
                if (!inflateStoredBlock(reader, output)) return false;
                break;
            }
            case 1: {   // 固定霍夫曼
                HuffmanTable literals;
                HuffmanTable distances;
                if (!buildFixedTables(literals, distances)) return false;
                if (!inflateHuffmanBlock(reader, output, literals, distances)) return false;
                break;
            }
            case 2: {   // 动态霍夫曼
                HuffmanTable literals;
                HuffmanTable distances;
                if (!buildDynamicTables(reader, literals, distances)) return false;
                if (!inflateHuffmanBlock(reader, output, literals, distances)) return false;
                break;
            }
            default:
                return false;   // type 3 非法
        }
    }

    return true;
}

bool inflateZlib(const uint8_t* input, size_t input_size, std::vector<uint8_t>& output,
                 size_t size_hint) {
    if (input == nullptr || input_size < 6) return false;

    // zlib 头：CMF(1) FLG(1)，CMF 低 4 位必须是 8（deflate）
    if ((input[0] & 0x0F) != 8) return false;
    if (((input[0] << 8) | input[1]) % 31 != 0) return false;

    if ((input[1] & 0x20) != 0) return false;   // 不支持预置字典

    return inflateRaw(input + 2, input_size - 2, output, size_hint);
}

} // namespace tvbox
