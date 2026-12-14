#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// 自包含的散列与对称加密实现（无第三方依赖）。
//
// 覆盖 TVBox spider 实际最常用的部分：
//   MD5 / SHA-1 / SHA-256 / HMAC-SHA1 / HMAC-SHA256 / AES-CBC / AES-ECB
// 二进制数据一律用 std::string 承载（允许内含 '\0'）。
//
// 注意：这是为兼容性实现的功能子集，未做侧信道防护，
//       不要用于需要密码学强度的新场景。

namespace tvbox {
namespace crypto {

// ---------------- 散列（返回小写十六进制） ----------------

std::string md5Hex(const std::string& data);
std::string sha1Hex(const std::string& data);
std::string sha256Hex(const std::string& data);
std::string sha256Bytes(std::string_view data);

// 原始字节形式的摘要
std::string md5Raw(const std::string& data);
std::string sha1Raw(const std::string& data);
std::string sha256Raw(const std::string& data);

// 固定前缀的 SHA-256 预计算状态，用于对同一前缀反复求摘要（工作量证明扫描等）。
//
// 构造时把 prefix 的完整 64 字节分组压缩进内部状态，之后每次 digest(tail)
// 只处理 tail 与填充，不再重复压缩前缀。实例可跨线程只读共享。
class Sha256Prefix {
public:
    Sha256Prefix();
    explicit Sha256Prefix(std::string_view prefix);

    // 计算 prefix || tail 的 SHA-256 原始摘要，写入 32 字节。
    void digest(std::string_view tail, std::uint8_t* out) const;

    std::size_t prefixSize() const { return prefix_size_; }

private:
    std::uint32_t state_[8];
    std::uint8_t pending_[64];
    std::size_t pending_len_ = 0;
    std::size_t prefix_size_ = 0;
    std::uint64_t prefix_bits_ = 0;
};

// ---------------- HMAC（返回原始字节） ----------------

std::string hmacSha1Raw(const std::string& data, const std::string& key);
std::string hmacSha256Raw(const std::string& data, const std::string& key);
std::string hmacSha1Hex(const std::string& data, const std::string& key);
std::string hmacSha256Hex(const std::string& data, const std::string& key);

// ---------------- AES ----------------
// key 长度 16（AES-128）或 32（AES-256），iv 固定 16 字节。
// CBC 使用 PKCS#7 填充；解密时自动去填充。

std::string aesCbcEncrypt(const std::string& plaintext, const std::string& key,
                          const std::string& iv, bool padding = true);
std::string aesCbcDecrypt(const std::string& ciphertext, const std::string& key,
                          const std::string& iv, bool padding = true);

std::string aesEcbEncrypt(const std::string& plaintext, const std::string& key, bool padding = true);
std::string aesEcbDecrypt(const std::string& ciphertext, const std::string& key, bool padding = true);

// ---------------- 辅助 ----------------

std::string toHex(const std::string& raw);          // 小写十六进制
bool fromHex(const std::string& hex, std::string& raw);
std::string randomBytes(size_t count);              // 伪随机，用于 iv 生成

} // namespace crypto
} // namespace tvbox
