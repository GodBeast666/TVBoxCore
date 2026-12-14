#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "dex/dex_format.h"

namespace tvbox {

// LEB128 解码工具
class Leb128 {
public:
    // 读取 unsigned LEB128（uleb128）
    static uint32_t readUnsigned(const uint8_t** data);

    // 读取 unsigned LEB128（带额外的 1 bit 符号扩展）
    static uint32_t readUnsignedP1(const uint8_t** data);

    // 读取 signed LEB128（sleb128）
    static int32_t readSigned(const uint8_t** data);
};

// MUTF-8 字符串解码（Modified UTF-8）
class Mutf8 {
public:
    // 解码 MUTF-8 字节序列为 UTF-8 字符串（不读长度前缀，遇到 0 结束）
    static std::string decode(const uint8_t* data, size_t length);

    // 编码为 MUTF-8（U+0000 编码为 C0 80，增补平面拆为代理对）
    static std::vector<uint8_t> encode(const std::string& str);
};

// 读取 DEX 字符串（先跳过 uleb128 长度前缀）；end 用于边界保护，可为 nullptr
std::string readDexString(const uint8_t* data, const uint8_t* end = nullptr);

// 指令信息查询（全 256 项覆盖，未定义的操作码返回 "unused"）
const char* getOpcodeName(DexOpcode opcode);
DexOpcodeFormat getOpcodeFormat(DexOpcode opcode);
int getOpcodeWidth(DexOpcode opcode);
bool isDefinedOpcode(DexOpcode opcode);

// 按格式返回指令宽度（单位：16 位代码单元）
int getFormatWidth(DexOpcodeFormat format);

// 字节序转换
inline uint16_t swapU2(uint16_t value) {
    return static_cast<uint16_t>((value >> 8) | (value << 8));
}

inline uint32_t swapU4(uint32_t value) {
    return ((value & 0xff000000) >> 24) |
           ((value & 0x00ff0000) >> 8) |
           ((value & 0x0000ff00) << 8) |
           ((value & 0x000000ff) << 24);
}

inline uint64_t swapU8(uint64_t value) {
    return ((value & 0xff00000000000000ULL) >> 56) |
           ((value & 0x00ff000000000000ULL) >> 40) |
           ((value & 0x0000ff0000000000ULL) >> 24) |
           ((value & 0x000000ff00000000ULL) >> 8) |
           ((value & 0x00000000ff000000ULL) << 8) |
           ((value & 0x0000000000ff0000ULL) << 24) |
           ((value & 0x000000000000ff00ULL) << 40) |
           ((value & 0x00000000000000ffULL) << 56);
}

} // namespace tvbox
