#pragma once

#include <string>
#include <vector>

// TVBox spider 常用的对称/非对称加解密 + 散列接口
// 底层基于 OpenSSL EVP（随 libcurl 分发，Windows 上无需额外依赖）。
//
// 所有函数均为静态方法，无状态，线程安全。
// 二进制数据用 std::string 表示（可含 \0），调用方按需 base64 编解码。

namespace tvbox {

class CryptoApi {
public:
    // ---- AES CBC -------------------------------------------------------

    // AES-128-CBC 加密（key 16 字节，iv 16 字节，PKCS#7 填充）
    // 返回密文（原始字节），失败返回空串
    static std::string aes128CbcEncrypt(const std::string& plaintext,
                                         const std::string& key,
                                         const std::string& iv);

    // AES-128-CBC 解密
    static std::string aes128CbcDecrypt(const std::string& ciphertext,
                                         const std::string& key,
                                         const std::string& iv);

    // AES-256-CBC 加密（key 32 字节，iv 16 字节）
    static std::string aes256CbcEncrypt(const std::string& plaintext,
                                         const std::string& key,
                                         const std::string& iv);

    // AES-256-CBC 解密
    static std::string aes256CbcDecrypt(const std::string& ciphertext,
                                         const std::string& key,
                                         const std::string& iv);

    // ---- AES ECB -------------------------------------------------------
    // 部分 spider 用 ECB 模式（无 iv）

    static std::string aes128EcbEncrypt(const std::string& plaintext,
                                         const std::string& key);
    static std::string aes128EcbDecrypt(const std::string& ciphertext,
                                         const std::string& key);
    static std::string aes256EcbEncrypt(const std::string& plaintext,
                                         const std::string& key);
    static std::string aes256EcbDecrypt(const std::string& ciphertext,
                                         const std::string& key);

    // ---- RSA -----------------------------------------------------------
    // key 为 PEM 格式字符串

    // 公钥加密（PKCS1 填充）
    static std::string rsaPublicEncrypt(const std::string& plaintext,
                                         const std::string& pem_public_key);
    // 私钥解密（PKCS1 填充）
    static std::string rsaPrivateDecrypt(const std::string& ciphertext,
                                          const std::string& pem_private_key);
    // 私钥加密（用于签名场景，部分国内 spider 用此替代 sign）
    static std::string rsaPrivateEncrypt(const std::string& plaintext,
                                          const std::string& pem_private_key);
    // 公钥解密
    static std::string rsaPublicDecrypt(const std::string& ciphertext,
                                         const std::string& pem_public_key);

    // RSA-SHA256 签名（私钥，返回原始字节），验签（公钥）
    static std::string rsaSign(const std::string& message,
                                const std::string& pem_private_key);
    static bool        rsaVerify(const std::string& message,
                                  const std::string& signature,
                                  const std::string& pem_public_key);

    // ---- 散列 ----------------------------------------------------------

    static std::string sha1(const std::string& data);    // 返回 40 位小写十六进制
    static std::string sha256(const std::string& data);  // 返回 64 位小写十六进制

    // HMAC-SHA1 / HMAC-SHA256（返回原始字节，调用方 base64/hex 按需转换）
    static std::string hmacSha1(const std::string& data, const std::string& key);
    static std::string hmacSha256(const std::string& data, const std::string& key);

    // 便捷：HMAC-SHA256 返回小写十六进制
    static std::string hmacSha256Hex(const std::string& data, const std::string& key);
};

} // namespace tvbox


// ---- C API -------------------------------------------------------------
#ifdef __cplusplus
extern "C" {
#endif

// AES CBC（key/iv 为原始字节字符串；输入密文/明文为原始字节；返回原始字节）
// 调用方通常在此之上做 base64 编解码
const char* crypto_aes128_cbc_encrypt(const char* plain,  int plain_len,
                                       const char* key,    int key_len,
                                       const char* iv,     int iv_len,
                                       int* out_len);
const char* crypto_aes128_cbc_decrypt(const char* cipher, int cipher_len,
                                       const char* key,    int key_len,
                                       const char* iv,     int iv_len,
                                       int* out_len);
const char* crypto_aes256_cbc_encrypt(const char* plain,  int plain_len,
                                       const char* key,    int key_len,
                                       const char* iv,     int iv_len,
                                       int* out_len);
const char* crypto_aes256_cbc_decrypt(const char* cipher, int cipher_len,
                                       const char* key,    int key_len,
                                       const char* iv,     int iv_len,
                                       int* out_len);

// RSA（pem_key 为 PEM 字符串）
const char* crypto_rsa_public_encrypt(const char* plain,  int plain_len,
                                       const char* pem_key,
                                       int* out_len);
const char* crypto_rsa_private_decrypt(const char* cipher, int cipher_len,
                                        const char* pem_key,
                                        int* out_len);

// 散列（返回小写十六进制字符串）
const char* crypto_sha1(const char* data, int len);
const char* crypto_sha256(const char* data, int len);
const char* crypto_hmac_sha256_hex(const char* data, int data_len,
                                    const char* key,  int key_len);

#ifdef __cplusplus
}
#endif
