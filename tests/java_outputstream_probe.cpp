// 离线 fixture：证明 ByteArrayOutputStream/OutputStream 的 write([B)V / write([BII)V
// 由 registerGzipBuiltins 已注册，并且 dispatch 行为符合 Java 语义。
//
// 运行在进程内的 BytecodeInterpreter 上（不需要 DEX、不需要网络），用来回答两个问题：
//   1) BAOS 的 write(byte[]) 是否真能追加（R24 报告曾判定"缺失"，需撤回或缩小）；
//   2) 该实现是否和 GZIPOutputStream / OutputStream 共用同一注册、没有重复注册导致语义变化。
//
// 期望：退出码 0。

#include <cstdio>
#include <string>
#include <vector>

#include "dex/dex_bundle.h"
#include "exception_probe_host.h"

using namespace tvbox;

namespace {

constexpr auto kBaos = "Ljava/io/ByteArrayOutputStream;";
constexpr auto kOut = "Ljava/io/OutputStream;";
constexpr auto kGzip = "Ljava/util/zip/GZIPOutputStream;";

int failures = 0;

void expect(bool ok, const char* what, BytecodeInterpreter& host) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL %s: %s\n", what, host.lastError().c_str());
}

Value bytesOf(BytecodeInterpreter& host, std::initializer_list<int> values) {
    auto* array = host.newArray(ValueType::BYTE, 0);
    for (int v : values) array->bytes.push_back(static_cast<int8_t>(v));
    return Value::makeObject(array);
}

std::string asBytes(BytecodeInterpreter& host, const Value& array) {
    const auto* bytes = dynamic_cast<const JavaArray*>(static_cast<JavaObject*>(array.asObject()));
    if (!bytes) return {};
    std::string out;
    for (const auto raw : bytes->bytes) out.push_back(static_cast<char>(raw & 0xff));
    return out;
}

// 注册表层面：三个类键都必须解析到 handler，且 BAOS 的实现与 OutputStream 的实现
// 来自同一次注册（registerGzipBuiltins 的同一个 lambda，行为必须一致）。
int checkRegistry() {
    const auto& registry = BuiltinRegistry::instance();
    const auto* baos = registry.find(kBaos, "write", "([B)V");
    const auto* out = registry.find(kOut, "write", "([B)V");
    const auto* baosSlice = registry.find(kBaos, "write", "([BII)V");
    const auto* gzip = registry.find(kGzip, "write", "([B)V");
    if (!baos || !out || !baosSlice || !gzip) {
        std::fprintf(stderr, "FAIL registry: baos=%p out=%p baosSlice=%p gzip=%p\n",
                     static_cast<const void*>(baos), static_cast<const void*>(out),
                     static_cast<const void*>(baosSlice), static_cast<const void*>(gzip));
        return 1;
    }
    // 同一个 signature-key 重复注册只会覆盖，不会叠加；BAOS 与 OutputStream 的行为一致
    // 即可证明没有第二份"只认 FileOutputStream"的实现在生效。
    return 0;
}

} // namespace

int main() {
    if (checkRegistry() != 0) return 2;

    DexBundle bundle;
    ObjectHeap heap;
    BytecodeInterpreter host(bundle, heap);

    // ---- case 1: BAOS.write(byte[]) 追加 ----
    const Value baos = Value::makeObject(host.newObject(kBaos));
    host.callMethod(kBaos, "<init>", "()V", {baos});
    const auto chunk = bytesOf(host, {0x66, 0x69, 0x78, 0x74, 0x75, 0x72, 0x65, 0x00}); // "fixture\0"
    host.callMethod(kBaos, "write", "([B)V", {baos, chunk});
    expect(!host.callFailed(), "baos.write([B)V", host);
    host.callMethod(kBaos, "write", "([B)V", {baos, chunk});
    expect(!host.callFailed(), "baos.write([B)V twice", host);
    host.callMethod(kBaos, "write", "(I)V", {baos, Value::makeInt(0x21)}); // '!'
    expect(!host.callFailed(), "baos.write(I)V", host);
    const auto collected = host.callMethod(kBaos, "toByteArray", "()[B", {baos});
    expect(!host.callFailed(), "baos.toByteArray", host);
    const std::string got = asBytes(host, collected);
    const std::string want = std::string("fixture\0fixture\0", 16) + "!";
    if (got != want) {
        ++failures;
        std::fprintf(stderr, "FAIL baos bytes: got %zu want %zu\n", got.size(), want.size());
    }

    const auto decoded = host.callMethod(kBaos, "toString", "()Ljava/lang/String;", {baos});
    expect(!host.callFailed() && decoded.asString() == want, "toString embedded NUL", host);
    host.callMethod(kBaos, "reset", "()V", {baos});
    host.callMethod(kBaos, "write", "([B)V", {baos, bytesOf(host, {0xff, 0xfe, 0x2d, 0x4e})});
    const auto utf16 = host.callMethod(kBaos, "toString", "(Ljava/lang/String;)Ljava/lang/String;",
                                       {baos, Value::makeString("UTF-16")});
    expect(!host.callFailed() && utf16.asString() == "\xe4\xb8\xad", "toString UTF-16 BOM", host);
    auto* charset = host.newObject("Ljava/nio/charset/Charset;");
    charset->setField("name", Value::makeString("US-ASCII"));
    const auto ascii = host.callMethod(kBaos, "toString", "(Ljava/nio/charset/Charset;)Ljava/lang/String;",
                                       {baos, Value::makeObject(charset)});
    expect(!host.callFailed() && ascii.asString() == "\xef\xbf\xbd\xef\xbf\xbd-N", "toString ASCII replacement", host);
    for (const bool missing : {false, true}) {
        ExceptionProbeHost error(bundle, heap);
        error.callMethod(kBaos, "toString", "(Ljava/lang/String;)Ljava/lang/String;",
                         {baos, missing ? Value::makeObject(nullptr) : Value::makeString("not-a-charset")});
        const auto* expected = missing ? "Ljava/lang/NullPointerException;" : "Ljava/io/UnsupportedEncodingException;";
        expect(error.hasPendingException() && error.exception == expected, expected, error);
    }

    // ---- case 2: BAOS.write(byte[], int, int) 偏移切片 ----
    const Value baos2 = Value::makeObject(host.newObject(kBaos));
    host.callMethod(kBaos, "<init>", "()V", {baos2});
    host.callMethod(kBaos, "write", "([BII)V",
                    {baos2, chunk, Value::makeInt(2), Value::makeInt(3)}); // "xtu"
    expect(!host.callFailed(), "baos.write([BII)V", host);
    const auto sliced = host.callMethod(kBaos, "toByteArray", "()[B", {baos2});
    expect(!host.callFailed(), "baos.toByteArray after slice", host);
    if (asBytes(host, sliced) != std::string("xtu", 3)) {
        ++failures;
        std::fprintf(stderr, "FAIL baos slice bytes\n");
    }

    // ---- case 3: 通过 OutputStream 超类型分派，落到同一个实现 ----
    const Value viaOut = Value::makeObject(host.newObject(kBaos));
    host.callMethod(kBaos, "<init>", "()V", {viaOut});
    host.callMethod(kOut, "write", "([B)V", {viaOut, chunk});
    expect(!host.callFailed(), "OutputStream.write([B)V on a BAOS receiver", host);
    const auto viaOutBytes = host.callMethod(kBaos, "toByteArray", "()[B", {viaOut});
    if (asBytes(host, viaOutBytes) != want.substr(0, 8)) {
        ++failures;
        std::fprintf(stderr, "FAIL OutputStream dispatch bytes\n");
    }

    // ---- case 4: GZIPOutputStream 仍然可用（没有因为共用注册而退化） ----
    const Value dest = Value::makeObject(host.newObject(kBaos));
    Value gz;
    host.callMethod(kBaos, "<init>", "()V", {dest});
    if (!createBuiltinObject(host, kGzip, gz)) return 7;
    host.callMethod(kGzip, "<init>", "(Ljava/io/OutputStream;)V", {gz, dest});
    expect(!host.callFailed(), "gzip ctor", host);
    host.callMethod(kGzip, "write", "([B)V", {gz, chunk});
    expect(!host.callFailed(), "gzip.write([B)V", host);
    host.callMethod(kGzip, "close", "()V", {gz});
    expect(!host.callFailed(), "gzip.close", host);
    const auto gzOut = host.callMethod(kBaos, "toByteArray", "()[B", {dest});
    const std::string gzBytes = asBytes(host, gzOut);
    if (gzBytes.size() < 2 || static_cast<uint8_t>(gzBytes[0]) != 0x1f ||
        static_cast<uint8_t>(gzBytes[1]) != 0x8b) {
        ++failures;
        std::fprintf(stderr, "FAIL gzip magic: %zu bytes\n", gzBytes.size());
    }

    if (failures == 0) {
        std::printf("baos.write([B)V ok, write([BII)V ok, OutputStream dispatch ok, gzip ok\n");
        std::printf("collected=%zu bytes gzip=%zu bytes\n", got.size(), gzBytes.size());
        return 0;
    }
    return 1;
}
