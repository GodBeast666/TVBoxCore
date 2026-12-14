#include "utils/crypto_utils.h"

#include <cstring>
#include <limits>
#include <random>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#endif

namespace tvbox {
namespace crypto {

namespace {

// ============================================================================
// 通用
// ============================================================================

inline uint32_t rotl32(uint32_t value, int bits) {
    return (value << bits) | (value >> (32 - bits));
}

inline uint32_t rotr32(uint32_t value, int bits) {
    return (value >> bits) | (value << (32 - bits));
}

inline uint32_t loadBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline uint32_t loadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline void storeBE32(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value >> 24);
    p[1] = static_cast<uint8_t>(value >> 16);
    p[2] = static_cast<uint8_t>(value >> 8);
    p[3] = static_cast<uint8_t>(value);
}

inline void storeLE32(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value);
    p[1] = static_cast<uint8_t>(value >> 8);
    p[2] = static_cast<uint8_t>(value >> 16);
    p[3] = static_cast<uint8_t>(value >> 24);
}

// ============================================================================
// MD5（RFC 1321）
// ============================================================================

const uint32_t kMd5K[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613,
    0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193,
    0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d,
    0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
    0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122,
    0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
    0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244,
    0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb,
    0xeb86d391};

const int kMd5Shift[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                           5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                           4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                           6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

std::string md5RawImpl(const std::string& data) {
    uint32_t h0 = 0x67452301, h1 = 0xefcdab89, h2 = 0x98badcfe, h3 = 0x10325476;

    // 填充：0x80 + 若干 0 + 64 位长度（小端）
    std::vector<uint8_t> message(data.begin(), data.end());
    const uint64_t bit_length = static_cast<uint64_t>(data.size()) * 8;
    message.push_back(0x80);
    while (message.size() % 64 != 56) message.push_back(0);

    uint8_t length_bytes[8];
    for (int i = 0; i < 8; ++i) length_bytes[i] = static_cast<uint8_t>(bit_length >> (8 * i));
    message.insert(message.end(), length_bytes, length_bytes + 8);

    for (size_t offset = 0; offset < message.size(); offset += 64) {
        uint32_t m[16];
        for (int i = 0; i < 16; ++i) m[i] = loadLE32(&message[offset + i * 4]);

        uint32_t a = h0, b = h1, c = h2, d = h3;

        for (int i = 0; i < 64; ++i) {
            uint32_t f = 0;
            int g = 0;

            if (i < 16) {
                f = (b & c) | (~b & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | (~d & c);
                g = (5 * i + 1) % 16;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3 * i + 5) % 16;
            } else {
                f = c ^ (b | ~d);
                g = (7 * i) % 16;
            }

            const uint32_t temp = d;
            d = c;
            c = b;
            b = b + rotl32(a + f + kMd5K[i] + m[g], kMd5Shift[i]);
            a = temp;
        }

        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
    }

    std::string result(16, '\0');
    storeLE32(reinterpret_cast<uint8_t*>(&result[0]) + 0, h0);
    storeLE32(reinterpret_cast<uint8_t*>(&result[0]) + 4, h1);
    storeLE32(reinterpret_cast<uint8_t*>(&result[0]) + 8, h2);
    storeLE32(reinterpret_cast<uint8_t*>(&result[0]) + 12, h3);
    return result;
}

// ============================================================================
// SHA-1（RFC 3174）
// ============================================================================

std::string sha1RawImpl(const std::string& data) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};

    std::vector<uint8_t> message(data.begin(), data.end());
    const uint64_t bit_length = static_cast<uint64_t>(data.size()) * 8;
    message.push_back(0x80);
    while (message.size() % 64 != 56) message.push_back(0);

    uint8_t length_bytes[8];
    for (int i = 0; i < 8; ++i) length_bytes[i] = static_cast<uint8_t>(bit_length >> (56 - 8 * i));
    message.insert(message.end(), length_bytes, length_bytes + 8);

    for (size_t offset = 0; offset < message.size(); offset += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) w[i] = loadBE32(&message[offset + i * 4]);
        for (int i = 16; i < 80; ++i) {
            w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];

        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }

            const uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl32(b, 30);
            b = a;
            a = temp;
        }

        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }

    std::string result(20, '\0');
    for (int i = 0; i < 5; ++i) {
        storeBE32(reinterpret_cast<uint8_t*>(&result[0]) + i * 4, h[i]);
    }
    return result;
}

// ============================================================================
// SHA-256（FIPS 180-4）
// ============================================================================

const uint32_t kSha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
    0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
    0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
    0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
    0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
    0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2};

// 单个 64 字节分组压缩，直接更新中继状态 h。
void sha256Compress(uint32_t h[8], const uint8_t* block) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = loadBE32(block + i * 4);
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];

    for (int i = 0; i < 64; ++i) {
        const uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t temp1 = hh + s1 + ch + kSha256K[i] + w[i];
        const uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = s0 + maj;

        hh = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

std::string sha256RawImpl(const std::string& data) {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(data.data());
    const size_t full = data.size() / 64;
    for (size_t block = 0; block < full; ++block) sha256Compress(h, bytes + block * 64);

    // 尾部分组与填充：剩余字节不超过 55 时只需一个分组。
    uint8_t tail[128] = {};
    const size_t remainder = data.size() % 64;
    if (remainder != 0) std::memcpy(tail, bytes + full * 64, remainder);
    tail[remainder] = 0x80;
    const size_t blocks = remainder + 1 + 8 <= 64 ? 1 : 2;
    const uint64_t bit_length = static_cast<uint64_t>(data.size()) * 8;
    for (int i = 0; i < 8; ++i) {
        tail[blocks * 64 - 8 + i] = static_cast<uint8_t>(bit_length >> (56 - 8 * i));
    }
    sha256Compress(h, tail);
    if (blocks == 2) sha256Compress(h, tail + 64);

    std::string result(32, '\0');
    for (int i = 0; i < 8; ++i) {
        storeBE32(reinterpret_cast<uint8_t*>(&result[0]) + i * 4, h[i]);
    }
    return result;
}

// ============================================================================
// HMAC（RFC 2104）
// ============================================================================

// hash 函数签名：输入原始数据，返回原始摘要
using HashFn = std::string (*)(const std::string&);

std::string hmacImpl(HashFn hash, size_t block_size, const std::string& data,
                     const std::string& key) {
    std::string normalized = key;
    if (normalized.size() > block_size) normalized = hash(normalized);
    normalized.resize(block_size, '\0');

    std::string inner(block_size, '\0');
    std::string outer(block_size, '\0');
    for (size_t i = 0; i < block_size; ++i) {
        inner[i] = static_cast<char>(static_cast<uint8_t>(normalized[i]) ^ 0x36);
        outer[i] = static_cast<char>(static_cast<uint8_t>(normalized[i]) ^ 0x5C);
    }

    return hash(outer + hash(inner + data));
}

// ============================================================================
// AES（FIPS 197）
// ============================================================================

const uint8_t kSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16};

const uint8_t kInvSbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d};

const uint8_t kRcon[11] = {0x8d, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36};

inline uint8_t xtime(uint8_t value) {
    return static_cast<uint8_t>((value << 1) ^ ((value >> 7) * 0x1B));
}

inline uint8_t gmul(uint8_t a, uint8_t b) {
    uint8_t result = 0;
    while (b != 0) {
        if (b & 1) result ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return result;
}

struct AesContext {
    uint8_t round_key[240] = {0};
    int rounds = 10;          // 10 / 12 / 14
};

bool aesInit(AesContext& context, const std::string& key) {
    const size_t length = key.size();
    if (length != 16 && length != 24 && length != 32) return false;

    context.rounds = static_cast<int>(length / 4) + 6;
    const int total_words = 4 * (context.rounds + 1);

    for (size_t i = 0; i < length; ++i) context.round_key[i] = static_cast<uint8_t>(key[i]);

    for (int word = static_cast<int>(length / 4); word < total_words; ++word) {
        uint8_t temp[4];
        std::memcpy(temp, &context.round_key[(word - 1) * 4], 4);

        if (word % (length / 4) == 0) {
            // RotWord + SubWord + Rcon
            const uint8_t first = temp[0];
            temp[0] = kSbox[temp[1]];
            temp[1] = kSbox[temp[2]];
            temp[2] = kSbox[temp[3]];
            temp[3] = kSbox[first];
            temp[0] ^= kRcon[word / static_cast<int>(length / 4)];
        } else if (length == 32 && word % 8 == 4) {
            for (int i = 0; i < 4; ++i) temp[i] = kSbox[temp[i]];
        }

        for (int i = 0; i < 4; ++i) {
            context.round_key[word * 4 + i] =
                static_cast<uint8_t>(context.round_key[(word - static_cast<int>(length / 4)) * 4 + i] ^
                                     temp[i]);
        }
    }
    return true;
}

void addRoundKey(uint8_t state[16], const uint8_t* round_key) {
    for (int i = 0; i < 16; ++i) state[i] ^= round_key[i];
}

void subBytes(uint8_t state[16], const uint8_t* box) {
    for (int i = 0; i < 16; ++i) state[i] = box[state[i]];
}

void shiftRows(uint8_t state[16]) {
    uint8_t temp = 0;
    // 第 1 行左移 1
    temp = state[1];
    state[1] = state[5]; state[5] = state[9]; state[9] = state[13]; state[13] = temp;
    // 第 2 行左移 2
    temp = state[2]; state[2] = state[10]; state[10] = temp;
    temp = state[6]; state[6] = state[14]; state[14] = temp;
    // 第 3 行左移 3
    temp = state[15];
    state[15] = state[11]; state[11] = state[7]; state[7] = state[3]; state[3] = temp;
}

void invShiftRows(uint8_t state[16]) {
    uint8_t temp = 0;
    temp = state[13];
    state[13] = state[9]; state[9] = state[5]; state[5] = state[1]; state[1] = temp;
    temp = state[2]; state[2] = state[10]; state[10] = temp;
    temp = state[6]; state[6] = state[14]; state[14] = temp;
    temp = state[3];
    state[3] = state[7]; state[7] = state[11]; state[11] = state[15]; state[15] = temp;
}

void mixColumns(uint8_t state[16]) {
    for (int column = 0; column < 4; ++column) {
        uint8_t* s = &state[column * 4];
        const uint8_t a0 = s[0], a1 = s[1], a2 = s[2], a3 = s[3];
        s[0] = static_cast<uint8_t>(gmul(a0, 2) ^ gmul(a1, 3) ^ a2 ^ a3);
        s[1] = static_cast<uint8_t>(a0 ^ gmul(a1, 2) ^ gmul(a2, 3) ^ a3);
        s[2] = static_cast<uint8_t>(a0 ^ a1 ^ gmul(a2, 2) ^ gmul(a3, 3));
        s[3] = static_cast<uint8_t>(gmul(a0, 3) ^ a1 ^ a2 ^ gmul(a3, 2));
    }
}

void invMixColumns(uint8_t state[16]) {
    for (int column = 0; column < 4; ++column) {
        uint8_t* s = &state[column * 4];
        const uint8_t a0 = s[0], a1 = s[1], a2 = s[2], a3 = s[3];
        s[0] = static_cast<uint8_t>(gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9));
        s[1] = static_cast<uint8_t>(gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13));
        s[2] = static_cast<uint8_t>(gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11));
        s[3] = static_cast<uint8_t>(gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14));
    }
}

void encryptBlock(const AesContext& context, uint8_t block[16]) {
    addRoundKey(block, context.round_key);
    for (int round = 1; round < context.rounds; ++round) {
        subBytes(block, kSbox);
        shiftRows(block);
        mixColumns(block);
        addRoundKey(block, context.round_key + round * 16);
    }
    subBytes(block, kSbox);
    shiftRows(block);
    addRoundKey(block, context.round_key + context.rounds * 16);
}

void decryptBlock(const AesContext& context, uint8_t block[16]) {
    addRoundKey(block, context.round_key + context.rounds * 16);
    for (int round = context.rounds - 1; round >= 1; --round) {
        invShiftRows(block);
        subBytes(block, kInvSbox);
        addRoundKey(block, context.round_key + round * 16);
        invMixColumns(block);
    }
    invShiftRows(block);
    subBytes(block, kInvSbox);
    addRoundKey(block, context.round_key);
}

std::string pkcs7Pad(const std::string& data) {
    const size_t padding = 16 - (data.size() % 16);
    std::string result = data;
    result.append(padding, static_cast<char>(padding));
    return result;
}

bool pkcs7Unpad(const std::string& data, std::string& out) {
    if (data.empty() || data.size() % 16 != 0) return false;

    const uint8_t padding = static_cast<uint8_t>(data.back());
    if (padding == 0 || padding > 16 || padding > data.size()) return false;

    for (size_t i = data.size() - padding; i < data.size(); ++i) {
        if (static_cast<uint8_t>(data[i]) != padding) return false;
    }
    out = data.substr(0, data.size() - padding);
    return true;
}

std::string aesCbc(const std::string& input, const std::string& key, const std::string& iv,
                   bool encrypting, bool padding) {
    AesContext context;
    if (!aesInit(context, key) || iv.size() != 16) return std::string();

    std::string data = encrypting && padding ? pkcs7Pad(input) : input;
    if (data.size() % 16 != 0) return std::string();

    uint8_t chain[16];
    std::memcpy(chain, iv.data(), 16);

    std::string output(data.size(), '\0');
    for (size_t offset = 0; offset < data.size(); offset += 16) {
        uint8_t block[16];
        std::memcpy(block, data.data() + offset, 16);

        if (encrypting) {
            for (int i = 0; i < 16; ++i) block[i] ^= chain[i];
            encryptBlock(context, block);
            std::memcpy(chain, block, 16);
        } else {
            uint8_t cipher_block[16];
            std::memcpy(cipher_block, block, 16);
            decryptBlock(context, block);
            for (int i = 0; i < 16; ++i) block[i] ^= chain[i];
            std::memcpy(chain, cipher_block, 16);
        }
        std::memcpy(&output[offset], block, 16);
    }

    if (!encrypting && padding) {
        std::string unpadded;
        if (!pkcs7Unpad(output, unpadded)) return std::string();
        return unpadded;
    }
    return output;
}

std::string aesEcb(const std::string& input, const std::string& key, bool encrypting, bool padding) {
    AesContext context;
    if (!aesInit(context, key)) return std::string();

    std::string data = encrypting && padding ? pkcs7Pad(input) : input;
    if (data.size() % 16 != 0) return std::string();

    std::string output(data.size(), '\0');
    for (size_t offset = 0; offset < data.size(); offset += 16) {
        uint8_t block[16];
        std::memcpy(block, data.data() + offset, 16);
        if (encrypting) encryptBlock(context, block);
        else decryptBlock(context, block);
        std::memcpy(&output[offset], block, 16);
    }

    if (!encrypting && padding) {
        std::string unpadded;
        if (!pkcs7Unpad(output, unpadded)) return std::string();
        return unpadded;
    }
    return output;
}

} // namespace

// ============================================================================
// 固定前缀的 SHA-256 状态（供工作量证明扫描复用）
// ============================================================================

Sha256Prefix::Sha256Prefix()
    : state_{0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
             0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u} {}

Sha256Prefix::Sha256Prefix(std::string_view prefix) : Sha256Prefix() {
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(prefix.data());
    const size_t full = prefix.size() / 64;
    for (size_t block = 0; block < full; ++block) sha256Compress(state_, bytes + block * 64);
    pending_len_ = prefix.size() % 64;
    if (pending_len_ != 0) std::memcpy(pending_, bytes + full * 64, pending_len_);
    prefix_size_ = prefix.size();
    prefix_bits_ = static_cast<uint64_t>(prefix.size()) * 8;
}

void Sha256Prefix::digest(std::string_view tail, uint8_t* out) const {
    uint32_t h[8];
    std::memcpy(h, state_, sizeof h);

    uint8_t block[64];
    size_t fill = pending_len_;
    if (fill != 0) std::memcpy(block, pending_, fill);

    size_t pos = 0;
    const uint8_t* tail_bytes = reinterpret_cast<const uint8_t*>(tail.data());
    // 先补齐前缀残留所在的分组。
    while (fill < 64 && pos < tail.size()) block[fill++] = tail_bytes[pos++];
    if (fill == 64) {
        sha256Compress(h, block);
        fill = 0;
    }
    // 整块消费尾部。
    while (tail.size() - pos >= 64) {
        sha256Compress(h, tail_bytes + pos);
        pos += 64;
    }
    while (pos < tail.size()) block[fill++] = tail_bytes[pos++];

    // 填充：总长度 = 前缀字节数 + 尾部字节数。
    const uint64_t bit_length = prefix_bits_ + static_cast<uint64_t>(tail.size()) * 8;
    block[fill++] = 0x80;
    if (fill > 56) {
        while (fill < 64) block[fill++] = 0;
        sha256Compress(h, block);
        fill = 0;
    }
    while (fill < 56) block[fill++] = 0;
    for (int i = 0; i < 8; ++i) {
        block[56 + i] = static_cast<uint8_t>(bit_length >> (56 - 8 * i));
    }
    sha256Compress(h, block);

    for (int i = 0; i < 8; ++i) storeBE32(out + i * 4, h[i]);
}
// ============================================================================
// 公开接口
// ============================================================================

std::string toHex(const std::string& raw) {
    static const char kHexDigits[] = "0123456789abcdef";
    std::string result;
    result.reserve(raw.size() * 2);
    for (unsigned char c : raw) {
        result.push_back(kHexDigits[c >> 4]);
        result.push_back(kHexDigits[c & 0x0F]);
    }
    return result;
}

bool fromHex(const std::string& hex, std::string& raw) {
    raw.clear();
    if (hex.size() % 2 != 0) return false;
    raw.reserve(hex.size() / 2);

    auto value = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };

    for (size_t i = 0; i < hex.size(); i += 2) {
        const int high = value(hex[i]);
        const int low = value(hex[i + 1]);
        if (high < 0 || low < 0) return false;
        raw.push_back(static_cast<char>((high << 4) | low));
    }
    return true;
}

std::string md5Raw(const std::string& data) { return md5RawImpl(data); }
std::string md5Hex(const std::string& data) { return toHex(md5RawImpl(data)); }

std::string sha1Raw(const std::string& data) { return sha1RawImpl(data); }
std::string sha1Hex(const std::string& data) { return toHex(sha1RawImpl(data)); }

std::string sha256Raw(const std::string& data) {
#ifdef _WIN32
    struct Sha256Provider {
        BCRYPT_ALG_HANDLE handle = nullptr;

        Sha256Provider() {
            BCryptOpenAlgorithmProvider(&handle, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
        }

        ~Sha256Provider() {
            if (handle) BCryptCloseAlgorithmProvider(handle, 0);
        }
    };
    static const Sha256Provider provider;

    if (provider.handle && data.size() <= std::numeric_limits<ULONG>::max()) {
        BCRYPT_HASH_HANDLE hash = nullptr;
        std::string result(32, '\0');
        NTSTATUS status = BCryptCreateHash(provider.handle, &hash, nullptr, 0, nullptr, 0, 0);
        if (status == 0 && !data.empty()) {
            status = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                                    static_cast<ULONG>(data.size()), 0);
        }
        if (status == 0) {
            status = BCryptFinishHash(hash, reinterpret_cast<PUCHAR>(result.data()),
                                      static_cast<ULONG>(result.size()), 0);
        }
        if (hash) BCryptDestroyHash(hash);
        if (status == 0) return result;
    }
#endif
    return sha256RawImpl(data);
}

std::string sha256Bytes(std::string_view data) {
#ifdef _WIN32
    if (data.size() <= std::numeric_limits<ULONG>::max()) {
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
            BCRYPT_HASH_HANDLE hash = nullptr;
            std::string result(32, '\0');
            auto status = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
            if (status == 0 && !data.empty()) {
                status = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                                        static_cast<ULONG>(data.size()), 0);
            }
            if (status == 0) {
                status = BCryptFinishHash(hash, reinterpret_cast<PUCHAR>(result.data()), 32, 0);
            }
            if (hash) BCryptDestroyHash(hash);
            BCryptCloseAlgorithmProvider(algorithm, 0);
            if (status == 0) return toHex(result);
        }
    }
#endif
    return toHex(sha256RawImpl(std::string(data)));
}

std::string sha256Hex(const std::string& data) { return sha256Bytes(data); }

std::string hmacSha1Raw(const std::string& data, const std::string& key) {
    return hmacImpl(sha1RawImpl, 64, data, key);
}

std::string hmacSha256Raw(const std::string& data, const std::string& key) {
    return hmacImpl(sha256RawImpl, 64, data, key);
}

std::string hmacSha1Hex(const std::string& data, const std::string& key) {
    return toHex(hmacSha1Raw(data, key));
}

std::string hmacSha256Hex(const std::string& data, const std::string& key) {
    return toHex(hmacSha256Raw(data, key));
}

std::string aesCbcEncrypt(const std::string& plaintext, const std::string& key,
                          const std::string& iv, bool padding) {
    return aesCbc(plaintext, key, iv, true, padding);
}

std::string aesCbcDecrypt(const std::string& ciphertext, const std::string& key,
                          const std::string& iv, bool padding) {
    return aesCbc(ciphertext, key, iv, false, padding);
}

std::string aesEcbEncrypt(const std::string& plaintext, const std::string& key, bool padding) {
    return aesEcb(plaintext, key, true, padding);
}

std::string aesEcbDecrypt(const std::string& ciphertext, const std::string& key, bool padding) {
    return aesEcb(ciphertext, key, false, padding);
}

std::string randomBytes(size_t count) {
    static std::mt19937 engine{std::random_device{}()};
    std::string result(count, '\0');
    for (size_t i = 0; i < count; ++i) result[i] = static_cast<char>(engine() & 0xFF);
    return result;
}

} // namespace crypto
} // namespace tvbox
