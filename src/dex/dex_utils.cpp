#include "dex/dex_utils.h"
#include "dex/dex_format.h"

#include <cstring>

namespace tvbox {

// ============================================================================
// Dalvik 指令表（0x00 - 0xff 全覆盖）
// ============================================================================

namespace {

struct OpcodeEntry {
    const char* name;       // nullptr 表示该操作码未定义
    uint8_t format;         // DexOpcodeFormat
};

const OpcodeEntry kOpcodeTable[256] = {
    {"nop", kFmt10x},
    {"move", kFmt12x},
    {"move/from16", kFmt22x},
    {"move/16", kFmt32x},
    {"move-wide", kFmt12x},
    {"move-wide/from16", kFmt22x},
    {"move-wide/16", kFmt32x},
    {"move-object", kFmt12x},
    {"move-object/from16", kFmt22x},
    {"move-object/16", kFmt32x},
    {"move-result", kFmt11x},
    {"move-result-wide", kFmt11x},
    {"move-result-object", kFmt11x},
    {"move-exception", kFmt11x},
    {"return-void", kFmt10x},
    {"return", kFmt11x},
    {"return-wide", kFmt11x},
    {"return-object", kFmt11x},
    {"const/4", kFmt11n},
    {"const/16", kFmt21s},
    {"const", kFmt31i},
    {"const/high16", kFmt21h},
    {"const-wide/16", kFmt21s},
    {"const-wide/32", kFmt31i},
    {"const-wide", kFmt51l},
    {"const-wide/high16", kFmt21h},
    {"const-string", kFmt21c},
    {"const-string/jumbo", kFmt31c},
    {"const-class", kFmt21c},
    {"monitor-enter", kFmt11x},
    {"monitor-exit", kFmt11x},
    {"check-cast", kFmt21c},
    {"instance-of", kFmt22c},
    {"array-length", kFmt12x},
    {"new-instance", kFmt21c},
    {"new-array", kFmt22c},
    {"filled-new-array", kFmt35c},
    {"filled-new-array/range", kFmt3rc},
    {"fill-array-data", kFmt31t},
    {"throw", kFmt11x},
    {"goto", kFmt10t},
    {"goto/16", kFmt20t},
    {"goto/32", kFmt30t},
    {"packed-switch", kFmt31t},
    {"sparse-switch", kFmt31t},
    {"cmpl-float", kFmt23x},
    {"cmpg-float", kFmt23x},
    {"cmpl-double", kFmt23x},
    {"cmpg-double", kFmt23x},
    {"cmp-long", kFmt23x},
    {"if-eq", kFmt22t},
    {"if-ne", kFmt22t},
    {"if-lt", kFmt22t},
    {"if-ge", kFmt22t},
    {"if-gt", kFmt22t},
    {"if-le", kFmt22t},
    {"if-eqz", kFmt21t},
    {"if-nez", kFmt21t},
    {"if-ltz", kFmt21t},
    {"if-gez", kFmt21t},
    {"if-gtz", kFmt21t},
    {"if-lez", kFmt21t},
    {nullptr, kFmt10x},  // 0x3e 未使用
    {nullptr, kFmt10x},  // 0x3f 未使用
    {nullptr, kFmt10x},  // 0x40 未使用
    {nullptr, kFmt10x},  // 0x41 未使用
    {nullptr, kFmt10x},  // 0x42 未使用
    {nullptr, kFmt10x},  // 0x43 未使用
    {"aget", kFmt23x},
    {"aget-wide", kFmt23x},
    {"aget-object", kFmt23x},
    {"aget-boolean", kFmt23x},
    {"aget-byte", kFmt23x},
    {"aget-char", kFmt23x},
    {"aget-short", kFmt23x},
    {"aput", kFmt23x},
    {"aput-wide", kFmt23x},
    {"aput-object", kFmt23x},
    {"aput-boolean", kFmt23x},
    {"aput-byte", kFmt23x},
    {"aput-char", kFmt23x},
    {"aput-short", kFmt23x},
    {"iget", kFmt22c},
    {"iget-wide", kFmt22c},
    {"iget-object", kFmt22c},
    {"iget-boolean", kFmt22c},
    {"iget-byte", kFmt22c},
    {"iget-char", kFmt22c},
    {"iget-short", kFmt22c},
    {"iput", kFmt22c},
    {"iput-wide", kFmt22c},
    {"iput-object", kFmt22c},
    {"iput-boolean", kFmt22c},
    {"iput-byte", kFmt22c},
    {"iput-char", kFmt22c},
    {"iput-short", kFmt22c},
    {"sget", kFmt21c},
    {"sget-wide", kFmt21c},
    {"sget-object", kFmt21c},
    {"sget-boolean", kFmt21c},
    {"sget-byte", kFmt21c},
    {"sget-char", kFmt21c},
    {"sget-short", kFmt21c},
    {"sput", kFmt21c},
    {"sput-wide", kFmt21c},
    {"sput-object", kFmt21c},
    {"sput-boolean", kFmt21c},
    {"sput-byte", kFmt21c},
    {"sput-char", kFmt21c},
    {"sput-short", kFmt21c},
    {"invoke-virtual", kFmt35c},
    {"invoke-super", kFmt35c},
    {"invoke-direct", kFmt35c},
    {"invoke-static", kFmt35c},
    {"invoke-interface", kFmt35c},
    {nullptr, kFmt10x},  // 0x73 未使用
    {"invoke-virtual/range", kFmt3rc},
    {"invoke-super/range", kFmt3rc},
    {"invoke-direct/range", kFmt3rc},
    {"invoke-static/range", kFmt3rc},
    {"invoke-interface/range", kFmt3rc},
    {nullptr, kFmt10x},  // 0x79 未使用
    {nullptr, kFmt10x},  // 0x7a 未使用
    {"neg-int", kFmt12x},
    {"not-int", kFmt12x},
    {"neg-long", kFmt12x},
    {"not-long", kFmt12x},
    {"neg-float", kFmt12x},
    {"neg-double", kFmt12x},
    {"int-to-long", kFmt12x},
    {"int-to-float", kFmt12x},
    {"int-to-double", kFmt12x},
    {"long-to-int", kFmt12x},
    {"long-to-float", kFmt12x},
    {"long-to-double", kFmt12x},
    {"float-to-int", kFmt12x},
    {"float-to-long", kFmt12x},
    {"float-to-double", kFmt12x},
    {"double-to-int", kFmt12x},
    {"double-to-long", kFmt12x},
    {"double-to-float", kFmt12x},
    {"int-to-byte", kFmt12x},
    {"int-to-char", kFmt12x},
    {"int-to-short", kFmt12x},
    {"add-int", kFmt23x},
    {"sub-int", kFmt23x},
    {"mul-int", kFmt23x},
    {"div-int", kFmt23x},
    {"rem-int", kFmt23x},
    {"and-int", kFmt23x},
    {"or-int", kFmt23x},
    {"xor-int", kFmt23x},
    {"shl-int", kFmt23x},
    {"shr-int", kFmt23x},
    {"ushr-int", kFmt23x},
    {"add-long", kFmt23x},
    {"sub-long", kFmt23x},
    {"mul-long", kFmt23x},
    {"div-long", kFmt23x},
    {"rem-long", kFmt23x},
    {"and-long", kFmt23x},
    {"or-long", kFmt23x},
    {"xor-long", kFmt23x},
    {"shl-long", kFmt23x},
    {"shr-long", kFmt23x},
    {"ushr-long", kFmt23x},
    {"add-float", kFmt23x},
    {"sub-float", kFmt23x},
    {"mul-float", kFmt23x},
    {"div-float", kFmt23x},
    {"rem-float", kFmt23x},
    {"add-double", kFmt23x},
    {"sub-double", kFmt23x},
    {"mul-double", kFmt23x},
    {"div-double", kFmt23x},
    {"rem-double", kFmt23x},
    {"add-int/2addr", kFmt12x},
    {"sub-int/2addr", kFmt12x},
    {"mul-int/2addr", kFmt12x},
    {"div-int/2addr", kFmt12x},
    {"rem-int/2addr", kFmt12x},
    {"and-int/2addr", kFmt12x},
    {"or-int/2addr", kFmt12x},
    {"xor-int/2addr", kFmt12x},
    {"shl-int/2addr", kFmt12x},
    {"shr-int/2addr", kFmt12x},
    {"ushr-int/2addr", kFmt12x},
    {"add-long/2addr", kFmt12x},
    {"sub-long/2addr", kFmt12x},
    {"mul-long/2addr", kFmt12x},
    {"div-long/2addr", kFmt12x},
    {"rem-long/2addr", kFmt12x},
    {"and-long/2addr", kFmt12x},
    {"or-long/2addr", kFmt12x},
    {"xor-long/2addr", kFmt12x},
    {"shl-long/2addr", kFmt12x},
    {"shr-long/2addr", kFmt12x},
    {"ushr-long/2addr", kFmt12x},
    {"add-float/2addr", kFmt12x},
    {"sub-float/2addr", kFmt12x},
    {"mul-float/2addr", kFmt12x},
    {"div-float/2addr", kFmt12x},
    {"rem-float/2addr", kFmt12x},
    {"add-double/2addr", kFmt12x},
    {"sub-double/2addr", kFmt12x},
    {"mul-double/2addr", kFmt12x},
    {"div-double/2addr", kFmt12x},
    {"rem-double/2addr", kFmt12x},
    {"add-int/lit16", kFmt22s},
    {"rsub-int", kFmt22s},
    {"mul-int/lit16", kFmt22s},
    {"div-int/lit16", kFmt22s},
    {"rem-int/lit16", kFmt22s},
    {"and-int/lit16", kFmt22s},
    {"or-int/lit16", kFmt22s},
    {"xor-int/lit16", kFmt22s},
    {"add-int/lit8", kFmt22b},
    {"rsub-int/lit8", kFmt22b},
    {"mul-int/lit8", kFmt22b},
    {"div-int/lit8", kFmt22b},
    {"rem-int/lit8", kFmt22b},
    {"and-int/lit8", kFmt22b},
    {"or-int/lit8", kFmt22b},
    {"xor-int/lit8", kFmt22b},
    {"shl-int/lit8", kFmt22b},
    {"shr-int/lit8", kFmt22b},
    {"ushr-int/lit8", kFmt22b},
    {nullptr, kFmt10x},  // 0xe3 未使用
    {nullptr, kFmt10x},  // 0xe4 未使用
    {nullptr, kFmt10x},  // 0xe5 未使用
    {nullptr, kFmt10x},  // 0xe6 未使用
    {nullptr, kFmt10x},  // 0xe7 未使用
    {nullptr, kFmt10x},  // 0xe8 未使用
    {nullptr, kFmt10x},  // 0xe9 未使用
    {nullptr, kFmt10x},  // 0xea 未使用
    {nullptr, kFmt10x},  // 0xeb 未使用
    {nullptr, kFmt10x},  // 0xec 未使用
    {nullptr, kFmt10x},  // 0xed 未使用
    {nullptr, kFmt10x},  // 0xee 未使用
    {nullptr, kFmt10x},  // 0xef 未使用
    {nullptr, kFmt10x},  // 0xf0 未使用
    {nullptr, kFmt10x},  // 0xf1 未使用
    {nullptr, kFmt10x},  // 0xf2 未使用
    {nullptr, kFmt10x},  // 0xf3 未使用
    {nullptr, kFmt10x},  // 0xf4 未使用
    {nullptr, kFmt10x},  // 0xf5 未使用
    {nullptr, kFmt10x},  // 0xf6 未使用
    {nullptr, kFmt10x},  // 0xf7 未使用
    {nullptr, kFmt10x},  // 0xf8 未使用
    {nullptr, kFmt10x},  // 0xf9 未使用
    {"invoke-polymorphic", kFmt45cc},
    {"invoke-polymorphic/range", kFmt4rcc},
    {"invoke-custom", kFmt35c},
    {"invoke-custom/range", kFmt3rc},
    {"const-method-handle", kFmt21c},
    {"const-method-type", kFmt21c},
};

} // namespace

const char* getOpcodeName(DexOpcode opcode) {
    const OpcodeEntry& entry = kOpcodeTable[static_cast<uint8_t>(opcode)];
    return entry.name != nullptr ? entry.name : "unused";
}

DexOpcodeFormat getOpcodeFormat(DexOpcode opcode) {
    return static_cast<DexOpcodeFormat>(kOpcodeTable[static_cast<uint8_t>(opcode)].format);
}

bool isDefinedOpcode(DexOpcode opcode) {
    return kOpcodeTable[static_cast<uint8_t>(opcode)].name != nullptr;
}

int getOpcodeWidth(DexOpcode opcode) {
    return getFormatWidth(getOpcodeFormat(opcode));
}

int getFormatWidth(DexOpcodeFormat format) {
    switch (format) {
        case kFmt10x:
        case kFmt12x:
        case kFmt11n:
        case kFmt11x:
        case kFmt10t:
            return 1;

        case kFmt20t:
        case kFmt20bc:
        case kFmt22x:
        case kFmt21t:
        case kFmt21s:
        case kFmt21h:
        case kFmt21c:
        case kFmt23x:
        case kFmt22b:
        case kFmt22t:
        case kFmt22s:
        case kFmt22c:
        case kFmt22cs:
            return 2;

        case kFmt30t:
        case kFmt32x:
        case kFmt31i:
        case kFmt31t:
        case kFmt31c:
        case kFmt35c:
        case kFmt3rc:
            return 3;

        case kFmt45cc:
        case kFmt4rcc:
            return 4;

        case kFmt51l:
            return 5;
    }
    return 1;
}

// ============================================================================
// Leb128
// ============================================================================

uint32_t Leb128::readUnsigned(const uint8_t** data) {
    const uint8_t* ptr = *data;
    uint32_t result = 0;
    int shift = 0;

    while (true) {
        uint8_t byte = *ptr++;
        result |= static_cast<uint32_t>(byte & 0x7F) << shift;
        if ((byte & 0x80) == 0) break;
        shift += 7;
        if (shift > 35) break;      // 异常编码保护
    }

    *data = ptr;
    return result;
}

uint32_t Leb128::readUnsignedP1(const uint8_t** data) {
    return readUnsigned(data) - 1;
}

int32_t Leb128::readSigned(const uint8_t** data) {
    const uint8_t* ptr = *data;
    int32_t result = 0;
    int shift = 0;
    uint8_t byte;

    do {
        byte = *ptr++;
        result |= static_cast<int32_t>(byte & 0x7F) << shift;
        shift += 7;
    } while (byte & 0x80);

    if (shift < 32 && (byte & 0x40)) {
        result |= -(1 << shift);      // 符号扩展
    }

    *data = ptr;
    return result;
}

// ============================================================================
// MUTF-8
// ============================================================================

namespace {

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

} // namespace

std::string Mutf8::decode(const uint8_t* data, size_t length) {
    std::string out;
    if (data == nullptr || length == 0) return out;
    // length is the remaining DEX buffer, not the size of this string.

    const uint8_t* p = data;
    const uint8_t* end = data + length;

    while (p < end) {
        uint8_t b0 = *p++;
        if (b0 == 0) break;

        uint32_t cp = 0;
        if ((b0 & 0x80) == 0) {
            cp = b0;
        } else if ((b0 & 0xE0) == 0xC0) {
            if (p >= end) break;
            cp = (static_cast<uint32_t>(b0 & 0x1F) << 6) | (*p++ & 0x3F);
        } else if ((b0 & 0xF0) == 0xE0) {
            if (p + 1 >= end) break;
            cp = (static_cast<uint32_t>(b0 & 0x0F) << 12) |
                 (static_cast<uint32_t>(p[0] & 0x3F) << 6) | (p[1] & 0x3F);
            p += 2;
        } else if ((b0 & 0xF8) == 0xF0) {
            if (p + 2 >= end) break;
            cp = (static_cast<uint32_t>(b0 & 0x07) << 18) |
                 (static_cast<uint32_t>(p[0] & 0x3F) << 12) |
                 (static_cast<uint32_t>(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            p += 3;
        } else {
            cp = 0xFFFD;
        }

        // 代理对合并（CESU-8 -> 标准 UTF-8）
        if (cp >= 0xD800 && cp <= 0xDBFF && p + 2 < end && (p[0] & 0xF0) == 0xE0) {
            uint32_t low = (static_cast<uint32_t>(p[0] & 0x0F) << 12) |
                           (static_cast<uint32_t>(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                p += 3;
            }
        }

        // Java String 以 UTF-16 码元为单位：落单代理项必须保留为 WTF-8 三字节序列，
        // 不能丢弃。DEX 里的加固字符串常把密文塞进代理项，丢弃会少掉码元，
        // 使 String.length()/charAt() 的索引与 keystream 位移错位。
        if (cp >= 0xD800 && cp <= 0xDFFF) {
            appendUtf8(out, cp);    // 与 str::utf16ToUtf8 对落单代理项的编码一致
            continue;
        }
        appendUtf8(out, cp);
    }

    return out;
}

std::vector<uint8_t> Mutf8::encode(const std::string& str) {
    std::vector<uint8_t> out;
    out.reserve(str.size() + 8);

    size_t i = 0;
    const size_t n = str.size();
    const auto* p = reinterpret_cast<const uint8_t*>(str.data());

    while (i < n) {
        uint32_t cp = 0;
        uint8_t b0 = p[i];
        size_t extra = 0;

        if (b0 < 0x80) {
            cp = b0;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < n) {
            cp = (static_cast<uint32_t>(b0 & 0x1F) << 6) | (p[i + 1] & 0x3F);
            extra = 1;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < n) {
            cp = (static_cast<uint32_t>(b0 & 0x0F) << 12) |
                 (static_cast<uint32_t>(p[i + 1] & 0x3F) << 6) | (p[i + 2] & 0x3F);
            extra = 2;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < n) {
            cp = (static_cast<uint32_t>(b0 & 0x07) << 18) |
                 (static_cast<uint32_t>(p[i + 1] & 0x3F) << 12) |
                 (static_cast<uint32_t>(p[i + 2] & 0x3F) << 6) | (p[i + 3] & 0x3F);
            extra = 3;
        } else {
            out.push_back(b0);      // 非法序列原样保留
            ++i;
            continue;
        }
        i += extra + 1;

        // MUTF-8 用两字节编码 U+0000
        if (cp == 0) {
            out.push_back(0xC0);
            out.push_back(0x80);
        } else if (cp < 0x80) {
            out.push_back(static_cast<uint8_t>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<uint8_t>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<uint8_t>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<uint8_t>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<uint8_t>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<uint8_t>(0x80 | (cp & 0x3F)));
        } else {
            // 增补平面拆成一对代理项（CESU-8 风格）
            uint32_t v = cp - 0x10000;
            uint32_t high = 0xD800 + (v >> 10);
            uint32_t low = 0xDC00 + (v & 0x3FF);

            out.push_back(static_cast<uint8_t>(0xE0 | (high >> 12)));
            out.push_back(static_cast<uint8_t>(0x80 | ((high >> 6) & 0x3F)));
            out.push_back(static_cast<uint8_t>(0x80 | (high & 0x3F)));
            out.push_back(static_cast<uint8_t>(0xE0 | (low >> 12)));
            out.push_back(static_cast<uint8_t>(0x80 | ((low >> 6) & 0x3F)));
            out.push_back(static_cast<uint8_t>(0x80 | (low & 0x3F)));
        }
    }

    return out;
}

// ============================================================================
// DEX 字符串
// ============================================================================

std::string readDexString(const uint8_t* data, const uint8_t* end) {
    if (data == nullptr) return std::string();

    const uint8_t* ptr = data;
    Leb128::readUnsigned(&ptr);              // 跳过 UTF-16 长度前缀
    if (end != nullptr && ptr >= end) return std::string();

    return Mutf8::decode(ptr, end != nullptr ? static_cast<size_t>(end - ptr) : 0xFFFFFFF);
}

} // namespace tvbox
