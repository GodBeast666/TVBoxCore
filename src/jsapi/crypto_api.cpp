#include "jsapi/crypto_api.h"
#include "utils/crypto_utils.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace tvbox {

// ================================================================
// AES CBC  —  委托给 crypto_utils（支持 AES-128 / AES-256）
// ================================================================

std::string CryptoApi::aes128CbcEncrypt(const std::string& p, const std::string& k, const std::string& iv) {
    return crypto::aesCbcEncrypt(p, k, iv);
}
std::string CryptoApi::aes128CbcDecrypt(const std::string& c, const std::string& k, const std::string& iv) {
    return crypto::aesCbcDecrypt(c, k, iv);
}
std::string CryptoApi::aes256CbcEncrypt(const std::string& p, const std::string& k, const std::string& iv) {
    return crypto::aesCbcEncrypt(p, k, iv);
}
std::string CryptoApi::aes256CbcDecrypt(const std::string& c, const std::string& k, const std::string& iv) {
    return crypto::aesCbcDecrypt(c, k, iv);
}

// ================================================================
// AES ECB  —  委托给 crypto_utils
// ================================================================

std::string CryptoApi::aes128EcbEncrypt(const std::string& p, const std::string& k) {
    return crypto::aesEcbEncrypt(p, k);
}
std::string CryptoApi::aes128EcbDecrypt(const std::string& c, const std::string& k) {
    return crypto::aesEcbDecrypt(c, k);
}
std::string CryptoApi::aes256EcbEncrypt(const std::string& p, const std::string& k) {
    return crypto::aesEcbEncrypt(p, k);
}
std::string CryptoApi::aes256EcbDecrypt(const std::string& c, const std::string& k) {
    return crypto::aesEcbDecrypt(c, k);
}

// ================================================================
// RSA  —  TVBox spider 场景极少用到 RSA；返回空以安全降级。
//         如后续需要完整 RSA，可接入 mbedtls 或 tiny-rsa。
// ================================================================

std::string CryptoApi::rsaPublicEncrypt(const std::string& /*p*/, const std::string& /*k*/) {
    return {};
}
std::string CryptoApi::rsaPrivateDecrypt(const std::string& /*c*/, const std::string& /*k*/) {
    return {};
}
std::string CryptoApi::rsaPrivateEncrypt(const std::string& /*p*/, const std::string& /*k*/) {
    return {};
}
std::string CryptoApi::rsaPublicDecrypt(const std::string& /*c*/, const std::string& /*k*/) {
    return {};
}
std::string CryptoApi::rsaSign(const std::string& /*msg*/, const std::string& /*pem_priv*/) {
    return {};
}
bool CryptoApi::rsaVerify(const std::string& /*msg*/, const std::string& /*sig*/,
                           const std::string& /*pem_pub*/) {
    return false;
}

// ================================================================
// 散列  —  委托给 crypto_utils（返回小写十六进制）
// ================================================================

std::string CryptoApi::sha1(const std::string& d)  { return crypto::sha1Hex(d);   }
std::string CryptoApi::sha256(const std::string& d) { return crypto::sha256Hex(d); }

// ================================================================
// HMAC  —  委托给 crypto_utils
// ================================================================

std::string CryptoApi::hmacSha1(const std::string& d, const std::string& k) {
    return crypto::hmacSha1Raw(d, k);
}
std::string CryptoApi::hmacSha256(const std::string& d, const std::string& k) {
    return crypto::hmacSha256Raw(d, k);
}
std::string CryptoApi::hmacSha256Hex(const std::string& d, const std::string& k) {
    return crypto::hmacSha256Hex(d, k);
}

} // namespace tvbox

// ================================================================
// C API  —  与原版签名完全相同，不改变调用方代码
// ================================================================

static thread_local std::string tl_crypto_buf;

static const char* tl_cstr(const std::string& s, int* out_len) {
    tl_crypto_buf = s;
    if (out_len) *out_len = (int)s.size();
    return tl_crypto_buf.c_str();
}

const char* crypto_aes128_cbc_encrypt(const char* plain, int plain_len,
                                       const char* key, int key_len,
                                       const char* iv,  int iv_len, int* out_len) {
    return tl_cstr(tvbox::CryptoApi::aes128CbcEncrypt(
        {plain, (size_t)plain_len}, {key, (size_t)key_len}, {iv, (size_t)iv_len}), out_len);
}
const char* crypto_aes128_cbc_decrypt(const char* cipher, int cipher_len,
                                       const char* key, int key_len,
                                       const char* iv,  int iv_len, int* out_len) {
    return tl_cstr(tvbox::CryptoApi::aes128CbcDecrypt(
        {cipher, (size_t)cipher_len}, {key, (size_t)key_len}, {iv, (size_t)iv_len}), out_len);
}
const char* crypto_aes256_cbc_encrypt(const char* plain, int plain_len,
                                       const char* key, int key_len,
                                       const char* iv,  int iv_len, int* out_len) {
    return tl_cstr(tvbox::CryptoApi::aes256CbcEncrypt(
        {plain, (size_t)plain_len}, {key, (size_t)key_len}, {iv, (size_t)iv_len}), out_len);
}
const char* crypto_aes256_cbc_decrypt(const char* cipher, int cipher_len,
                                       const char* key, int key_len,
                                       const char* iv,  int iv_len, int* out_len) {
    return tl_cstr(tvbox::CryptoApi::aes256CbcDecrypt(
        {cipher, (size_t)cipher_len}, {key, (size_t)key_len}, {iv, (size_t)iv_len}), out_len);
}
const char* crypto_rsa_public_encrypt(const char* plain, int /*plain_len*/,
                                       const char* /*pem_key*/, int* out_len) {
    (void)plain;
    return tl_cstr({}, out_len);
}
const char* crypto_rsa_private_decrypt(const char* cipher, int /*cipher_len*/,
                                        const char* /*pem_key*/, int* out_len) {
    (void)cipher;
    return tl_cstr({}, out_len);
}
const char* crypto_sha1(const char* data, int len) {
    return tl_cstr(tvbox::CryptoApi::sha1({data, (size_t)len}), nullptr);
}
const char* crypto_sha256(const char* data, int len) {
    return tl_cstr(tvbox::CryptoApi::sha256({data, (size_t)len}), nullptr);
}
const char* crypto_hmac_sha256_hex(const char* data, int data_len,
                                    const char* key,  int key_len) {
    return tl_cstr(tvbox::CryptoApi::hmacSha256Hex(
        {data, (size_t)data_len}, {key, (size_t)key_len}), nullptr);
}
