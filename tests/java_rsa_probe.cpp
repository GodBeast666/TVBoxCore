#include <cstdio>
#include <string>

#include "dex/dex_bundle.h"
#include "interpreter/bytecode_interpreter.h"
#include "runtime/builtin_methods.h"
#include "utils/string_utils.h"

namespace {
// Public test fixture: generated with Python cryptography, not an account or service key.
constexpr char publicDer[] =
    "MIGfMA0GCSqGSIb3DQEBAQUAA4GNADCBiQKBgQC7qmz7NM6Tlyvc6csfDo66tNutQP47aAO31NthVYhDhQo6fLBC"
    "wK6bGK8yfYjy9F6hMwaD2X86sPoJcJP/E7rQfeiiO1KuFJq0Xy1vuiH0DF+tUMKym2y8m5Hbu6jYewugxlpdyqv4"
    "38WCEmNeRRegvCTQiiXldCKCcczB1XFewQIDAQAB";

constexpr char privateDer[] =
    "MIICdgIBADANBgkqhkiG9w0BAQEFAASCAmAwggJcAgEAAoGBALuqbPs0zpOXK9zpyx8Ojrq0261A/jtoA7fU22FV"
    "iEOFCjp8sELArpsYrzJ9iPL0XqEzBoPZfzqw+glwk/8TutB96KI7Uq4UmrRfLW+6IfQMX61QwrKbbLybkdu7qNh7"
    "C6DGWl3Kq/jfxYISY15FF6C8JNCKJeV0IoJxzMHVcV7BAgMBAAECgYAPBxazBweDyhc5GX+qfP/w84qj1RCGsU2a"
    "6vCmWrMOtRicll+G+OcChHeDE4pj6i2puuxKoqANkx5yoxE2292ZsSde71hgGnA3Ey73hf3UQZurQqw7KsQ+Ccym"
    "tYI1Fi0J8HI5kGHAJZIWStv3vzYMZpO7bXaWWi4Bwxy0GseYAQJBAPVo/YAVuvX8FMtis1b6p5FuUMqjR/k7XApB"
    "ngsLYBWeDaCL6t8PLz2hhmcBFCOLbwyCZN3E0ADtWI+I//wKZlUCQQDDw4qlzu2E2RYLsTztCeu6Kn1ioqTULEPI"
    "/LQ3/CxHqnJ9aH9H8EYnfriyTE8MlP5WpwF3/P7HSad84EiCMoq9AkApR8/ci8s3NYAJ9kBUkTU+sV/FtlGVCvcg"
    "gokjMnanLD7+koqfmt5Hb7Q7/2Jz2DCF2ik9ZK3YehQ7kL/+lYFBAkABIpUfOP/vkUKrdq+fwDr5rV1kwQSrpkYO"
    "WEjDOlcXY0meqIh0ZlRBzl5Lyl16+TIwVm+PvovLpAWwl6xT9O8RAkEAzrgssNMhZsuoWc7bHr7xOKN+EBZyTycu"
    "OLKeaq1bZVUk1K8JjidCQroQRGlV3k0gNwL+SO7uk6QQ0SnFu8HozQ==";

constexpr char knownCiphertext[] =
    "ouyuHbn+EdgVTidoJcy2ZJDaNHrjjqmE2erutGUxnSPeMwx9d7xcnJAQRm98AXJIRZkhrU9JpHiCiptEvqMyDvMd"
    "/Isgkw1LKgT3QnXsQfvyTlKLxQxak9ruTMPqXsvlodiSa6LSu3TMCoCHZOAPlnWiOey3kS5DhY0EOIXDBeA=";
}

int main() {
    using namespace tvbox;
    DexBundle bundle;
    ObjectHeap heap;
    BytecodeInterpreter host(bundle, heap);
    const std::string factoryClass = "Ljava/security/KeyFactory;";
    const std::string cipherClass = "Ljavax/crypto/Cipher;";
    const auto factory = host.callMethod(factoryClass, "getInstance", "(Ljava/lang/String;)Ljava/security/KeyFactory;",
                                         {Value::makeString("RSA")});
    const auto bytes = [&](const std::string& input) {
        auto* array = heap.createArray(ValueType::BYTE, input.size(), "[B");
        for (size_t i = 0; i < input.size(); ++i) array->set(i, Value::makeInt(static_cast<unsigned char>(input[i])));
        return Value::makeObject(array);
    };
    {
        const auto aes = host.callMethod(cipherClass, "getInstance", "(Ljava/lang/String;)" + cipherClass,
                                         {Value::makeString("AES/CBC/PKCS5Padding")});
        const auto iv = [&] { return host.callMethod(cipherClass, "getIV", "()[B", {aes}); };
        if (!iv().isNull()) return 31;
        host.callMethod(cipherClass, "init", "(ILjava/security/Key;)V", {aes, Value::makeInt(1), Value::makeString(std::string(16, 'x'))});
        const auto first = iv(), second = iv();
        if (!first.asObject() || first.asObject() == second.asObject() || static_cast<JavaArray*>(first.asObject())->length() != 16 ||
            !host.callMethod("Ljava/security/MessageDigest;", "isEqual", "([B[B)Z", {first, second}).asBool() || host.callFailed()) return 32;
    }
    const std::string digestClass = "Ljava/security/MessageDigest;";
    const auto md5 = host.callMethod(digestClass, "getInstance", "(Ljava/lang/String;)Ljava/security/MessageDigest;",
                                     {Value::makeString("MD5")});
    const Value buffer = bytes("xabc!");
    host.callMethod(digestClass, "update", "([BII)V", {md5, buffer, Value::makeInt(1), Value::makeInt(2)});
    host.callMethod(digestClass, "update", "([BII)V", {md5, buffer, Value::makeInt(3), Value::makeInt(1)});
    const auto hash = host.callMethod(digestClass, "digest", "()[B", {md5});
    const auto knownMd5 = bytes(std::string("\x90\x01\x50\x98\x3c\xd2\x4f\xb0\xd6\x96\x3f\x7d\x28\xe1\x7f\x72", 16));
    if (!host.callMethod(digestClass, "isEqual", "([B[B)Z", {hash, knownMd5}).asBool() || host.callFailed()) {
        std::fputs("MD5 of sliced buffers differs from MD5(abc)\n", stderr);
        return 1;
    }
    const auto getKey = [&](bool isPrivate, const std::string& der) {
        const std::string type = isPrivate ? "Ljava/security/spec/PKCS8EncodedKeySpec;" :
                                              "Ljava/security/spec/X509EncodedKeySpec;";
        Value spec;
        if (!createBuiltinObject(host, type, spec)) return Value();
        host.callMethod(type, "<init>", "([B)V", {spec, bytes(der)});
        if (host.callFailed()) return Value();
        return host.callMethod(factoryClass, isPrivate ? "generatePrivate" : "generatePublic",
            isPrivate ? "(Ljava/security/spec/KeySpec;)Ljava/security/PrivateKey;" :
                        "(Ljava/security/spec/KeySpec;)Ljava/security/PublicKey;", {factory, spec});
    };
    std::string pub, priv, known;
    if (!factory.asObject() || !str::base64Decode(publicDer, pub) || !str::base64Decode(privateDer, priv) ||
        !str::base64Decode(knownCiphertext, known)) return 1;
    auto publicKey = getKey(false, pub);
    auto privateKey = getKey(true, priv);
    if (!publicKey.asObject() || !privateKey.asObject() || host.callFailed()) {
        std::fputs("RSA DER key import failed\n", stderr);
        return 1;
    }
    const auto cipher = [&](int mode, const Value& key, const char* transformation) {
        auto result = host.callMethod(cipherClass, "getInstance", "(Ljava/lang/String;)Ljavax/crypto/Cipher;",
                                      {Value::makeString(transformation)});
        host.callMethod(cipherClass, "init", "(ILjava/security/Key;)V", {result, Value::makeInt(mode), key});
        return result;
    };
    const std::string clear("tvbox\0rsa\xff", 10);
    const auto encryptor = cipher(1, publicKey, "RSA/ECB/PKCS1Padding");
    const auto encrypted = host.callMethod(cipherClass, "doFinal", "([BII)[B",
        {encryptor, bytes("x" + clear + "y"), Value::makeInt(1), Value::makeInt(static_cast<int>(clear.size()))});
    const auto decryptor = cipher(2, privateKey, "RSA/None/PKCS1Padding");
    const auto decrypts = [&](const Value& input) {
        const auto result = host.callMethod(cipherClass, "doFinal", "([B)[B", {decryptor, input});
        const auto* array = dynamic_cast<const JavaArray*>(static_cast<const JavaObject*>(result.asObject()));
        if (host.callFailed() || !array || array->length() != clear.size()) return false;
        for (size_t i = 0; i < clear.size(); ++i) {
            if (static_cast<unsigned char>(array->get(i).asInt()) != static_cast<unsigned char>(clear[i])) return false;
        }
        return true;
    };
    if (!decrypts(bytes(known)) || !decrypts(encrypted)) {
        std::fputs("RSA PKCS#1 known ciphertext or round-trip failed\n", stderr);
        return 1;
    }
    if (getKey(true, pub).asObject() || !host.callFailed()) {
        std::fputs("RSA accepted an invalid private key format\n", stderr);
        return 1;
    }
    return 0;
}
