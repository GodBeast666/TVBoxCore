#pragma once

#include <string>
#include "http/http_request.h"
#include "runtime/builtin_methods.h"

namespace tvbox {

// Internal OkHttp bridge; the body owns the original HTTP octets.
JavaObject* makeHttpResponseBody(InterpreterHost& host, std::string bytes, const std::string& content_type);

inline constexpr char kDohClass[] = "Lokhttp3/dnsoverhttps/DnsOverHttps;";

struct DohOptions {
    std::string endpoint;
    std::vector<std::string> bootstrap;
    Value system_dns;
    bool include_ipv6 = true;
    bool post = false;
};

class JavaOkDns : public JavaObject {
public:
    JavaOkDns() : JavaObject(kCatVodDnsClass) {}
    DnsOverrides overrides;
    DohOptions fallback;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(fallback.system_dns);
        return typeid(*this) == typeid(JavaOkDns);
    }
};

class JavaDoh : public JavaObject {
public:
    JavaDoh(const std::string& class_name, const DohOptions& options = {})
        : JavaObject(class_name), options(options) {}
    DohOptions options;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(options.system_dns);
        return typeid(*this) == typeid(JavaDoh);
    }
};

// ============================================================================
// javax.crypto.Cipher 宿主对象
//   transformation 格式："AES/CBC/PKCS5Padding"、"AES/ECB/PKCS5Padding" 等
//   mode           : 1 = ENCRYPT_MODE, 2 = DECRYPT_MODE
// ============================================================================
class JavaCipher : public JavaObject {
public:
    JavaCipher();

    std::string transformation;
    int         mode       = 0;
    std::string key_bytes;
    std::string iv_bytes;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(JavaCipher);
    }
};

// ============================================================================
// java.security.MessageDigest 宿主对象
//   algorithm : "MD5" / "SHA-1" / "SHA-256"
//   pending   : update() 累积的数据
// ============================================================================
class JavaMessageDigest : public JavaObject {
public:
    explicit JavaMessageDigest(const std::string& algorithm);

    std::string algorithm;
    std::string pending;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(JavaMessageDigest);
    }
};

// ============================================================================
// javax.crypto.spec.SecretKeySpec 宿主对象
// ============================================================================
class JavaSecretKeySpec : public JavaObject {
public:
    JavaSecretKeySpec();

    std::string key_bytes;
    std::string algorithm;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(JavaSecretKeySpec);
    }
};

// ============================================================================
// javax.crypto.spec.IvParameterSpec 宿主对象
// ============================================================================
class JavaIvParameterSpec : public JavaObject {
public:
    JavaIvParameterSpec();

    std::string iv_bytes;
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        return typeid(*this) == typeid(JavaIvParameterSpec);
    }
};

// ============================================================================
// 注册以下类的全部内置方法：
//   com.github.catvod.net.OkHttp   (TVBox HTTP)
//   javax.crypto.Cipher
//   javax.crypto.spec.SecretKeySpec
//   javax.crypto.spec.IvParameterSpec
//   java.security.MessageDigest
//   android.util.Base64
//   java.net.URLEncoder
//   java.net.URL
// ============================================================================
void registerNetCryptoBuiltins(BuiltinRegistry& registry);

// 配合 createBuiltinObject 使用：为 net/crypto 类创建宿主对象
bool createNetCryptoObject(InterpreterHost& host,
                           const std::string& class_name, Value& out);

} // namespace tvbox
