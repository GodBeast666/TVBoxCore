#include <cstdio>
#include "dex/dex_bundle.h"
#include "interpreter/bytecode_interpreter.h"
#include "runtime/java_net_crypto.h"
#include "runtime/java_object.h"

using namespace tvbox;

static bool check(BytecodeInterpreter& host, const std::string& raw, bool stream_first) {
    auto* body = makeHttpResponseBody(host, raw, "application/octet-stream");
    const auto call = [&](const char* name, const char* descriptor) {
        return host.callMethod(body->class_name, name, descriptor, {Value::makeObject(body)});
    };
    if (call("contentLength", "()J").asLong() != static_cast<int64_t>(raw.size()) ||
        call("string", "()Ljava/lang/String;").stringValue() != raw || body->hasField("bytes")) return false;
    const auto stream = stream_first ? call("byteStream", "()Ljava/io/InputStream;") : Value();
    if (body->hasField("bytes")) return false;
    const auto bytes = call("bytes", "()[B");
    auto* array = dynamic_cast<JavaArray*>(static_cast<JavaObject*>(bytes.asObject()));
    if (!array || array->length() != raw.size() || call("bytes", "()[B").asObject() != array) return false;
    const auto input = stream_first ? stream : call("byteStream", "()Ljava/io/InputStream;");
    if (!input.asObject()) return false;
    const auto read = [&] { return host.callMethod("Ljava/io/ByteArrayInputStream;", "read", "()I", {input}).asInt(); };
    for (size_t i = 0; i < raw.size(); ++i) {
        if (array->get(i).asInt() != static_cast<int8_t>(raw[i]) || read() != static_cast<unsigned char>(raw[i])) return false;
    }
    return read() == -1 && !host.callFailed();
}

int main() {
    DexBundle bundle;
    ObjectHeap heap;
    BytecodeInterpreter host(bundle, heap);
    for (bool stream_first : {false, true}) {
        if (!check(host, "", stream_first) || !check(host, std::string("A\0\xff\x80", 4), stream_first)) {
            std::fputs("ResponseBody changed text, byte or stream semantics\n", stderr);
            return 1;
        }
    }
#ifdef _WIN32
    const auto charset = host.callMethod("Ljava/nio/charset/Charset;", "forName",
        "(Ljava/lang/String;)Ljava/nio/charset/Charset;", {Value::makeString("gb2312")});
    const std::string type = "Lokhttp3/FormBody$Builder;";
    const auto builder = Value::makeObject(host.newObject(type));
    host.callMethod(type, "<init>", "(Ljava/nio/charset/Charset;)V", {builder, charset});
    host.callMethod(type, "add", "(Ljava/lang/String;Ljava/lang/String;)Lokhttp3/FormBody$Builder;",
                    {builder, Value::makeString("q"), Value::makeString(u8"中文 +")});
    const auto form = host.callMethod(type, "build", "()Lokhttp3/FormBody;", {builder});
    if (host.callFailed() || !form.asObject() || static_cast<JavaObject*>(form.asObject())->getField("bytes").asString()
            != "q=%D6%D0%CE%C4%20%2B") return 31;
    const auto gbk = host.callMethod("Ljava/nio/charset/Charset;", "forName",
        "(Ljava/lang/String;)Ljava/nio/charset/Charset;", {Value::makeString("GBK")});
    const auto second_builder = Value::makeObject(host.newObject(type));
    host.callMethod(type, "<init>", "(Ljava/nio/charset/Charset;)V", {second_builder, gbk});
    host.callMethod(type, "addEncoded", "(Ljava/lang/String;Ljava/lang/String;)Lokhttp3/FormBody$Builder;",
                    {second_builder, Value::makeString(u8"丄"), Value::makeString("%41+")});
    if (host.callFailed() || static_cast<JavaObject*>(second_builder.asObject())->getField("bytes").asString()
            != "%81%41=%41+") return 37;
    const std::string raw = "\xd6\xd0\xce\xc4";
    for (const char* mime : {"text/html; CHARSET = \"GB2312\"; foo=bar", "text/plain;charset=gbk"}) {
        auto* response = makeHttpResponseBody(host, raw, mime);
        const auto value = Value::makeObject(response);
        if (host.callMethod(response->class_name, "string", "()Ljava/lang/String;", {value}).asString() != u8"中文" ||
            response->hasField("bytes") || response->getField("string").asString() != raw) return 32;
        const auto octets = host.callMethod(response->class_name, "bytes", "()[B", {value});
        Value decoded;
        createBuiltinObject(host, "Ljava/lang/String;", decoded);
        host.callMethod("Ljava/lang/String;", "<init>", "([BLjava/nio/charset/Charset;)V", {decoded, octets, charset});
        if (host.callFailed() || decoded.asString() != u8"中文") return 34;
        const auto encoded = host.callMethod("Ljava/lang/String;", "getBytes", "(Ljava/lang/String;)[B",
                                             {decoded, Value::makeString("GBK")});
        auto* bytes = static_cast<JavaArray*>(encoded.asObject());
        if (host.callFailed()) return 35;
        if (!bytes || bytes->length() != raw.size()) return 36;
        if (bytes->bytes != static_cast<JavaArray*>(octets.asObject())->bytes) return 33;
    }
#endif
    // A large binary stream shares storage and supports independent cursors.
    std::string binary(12 * 1024 * 1024, '\0');
    binary.front() = static_cast<char>(255);
    binary.back() = 'Z';
    auto* large = makeHttpResponseBody(host, binary, "application/octet-stream");
    const auto stream = [&] {
        return host.callMethod(large->class_name, "byteStream", "()Ljava/io/InputStream;", {Value::makeObject(large)});
    };
    const auto first = stream(), second = stream();
    const auto block = Value::makeArray(host.newArray(ValueType::BYTE, 16));
    const auto bulk = host.callMethod("Ljava/io/InputStream;", "read", "([BII)I",
                                     {first, block, Value::makeInt(2), Value::makeInt(12)});
    const auto initial = host.callMethod("Ljava/io/ByteArrayInputStream;", "read", "()I", {second});
    const auto* array = static_cast<JavaArray*>(block.asObject());
    std::string drained;
    if (host.callFailed() || large->hasField("bytes") || bulk.asInt() != 12 || initial.asInt() != 255 ||
        array->get(2).asInt() != -1 || !drainByteArrayInputStream(static_cast<JavaObject*>(first.asObject()), drained) ||
        drained.size() != binary.size() - 12 || drained.back() != 'Z') return 2;

    // A text-only homepage must not allocate a DEX array proportional to its length.
    const std::string html(682336, 'x');
    auto* body = makeHttpResponseBody(host, html, "text/html");
    const auto text = host.callMethod(body->class_name, "string", "()Ljava/lang/String;", {Value::makeObject(body)});
    if (text.stringValue() != html || body->hasField("bytes") || host.callFailed()) return 1;
    std::printf("text bytes=%zu, array element storage avoided=%zu bytes\n", html.size(), html.size() * sizeof(Value));
    // The XZ reader uses a DataInputStream to fill the header at a byte-array offset.
    const std::string data_type = "Ljava/io/DataInputStream;";
    const auto input = makeBufferedInputStream(host, std::string("ABC\xff", 4));
    const std::string byte_stream = "Ljava/io/ByteArrayInputStream;";
    if (host.callMethod(byte_stream, "available", "()I", {input}).asInt() != 4) return 13;
    const auto data = Value::makeObject(host.newObject(data_type));
    host.callMethod(data_type, "<init>", "(Ljava/io/InputStream;)V", {data, input});
    auto* header = host.newArray(ValueType::BYTE, 5);
    const auto bytes = Value::makeArray(header);
    host.callMethod(data_type, "readFully", "([BII)V", {data, bytes, Value::makeInt(1), Value::makeInt(3)});
    if (host.callFailed() || header->get(0).asInt() != 0 || header->get(1).asInt() != 'A' ||
        header->get(3).asInt() != 'C' || header->get(4).asInt() != 0) return 8;
    if (host.callMethod(byte_stream, "available", "()I", {input}).asInt() != 1) return 14;
    const auto sliced = Value::makeObject(host.newObject(byte_stream));
    host.callMethod(byte_stream, "<init>", "([BII)V", {sliced, bytes, Value::makeInt(1), Value::makeInt(2)});
    if (host.callFailed() || host.callMethod(byte_stream, "read", "()I", {sliced}).asInt() != 'A' ||
        host.callMethod(byte_stream, "available", "()I", {sliced}).asInt() != 1) return 15;
    const std::string crc_type = "Ljava/util/zip/CRC32;";
    const auto crc = Value::makeObject(host.newObject(crc_type));
    host.callMethod(crc_type, "<init>", "()V", {crc});
    host.callMethod(crc_type, "update", "([BII)V", {crc, bytes, Value::makeInt(1), Value::makeInt(2)});
    host.callMethod(crc_type, "update", "(I)V", {crc, Value::makeInt('C')});
    if (host.callFailed() || host.callMethod(crc_type, "getValue", "()J", {crc}).asLong() != 0xa3830348LL) return 10;
    host.callMethod(crc_type, "reset", "()V", {crc});
    if (host.callFailed() || host.callMethod(crc_type, "getValue", "()J", {crc}).asLong() != 0) return 11;
    if (host.callMethod(data_type, "readUnsignedByte", "()I", {data}).asInt() != 255 || host.callFailed()) return 12;
    const auto big_endian = makeBufferedInputStream(host, std::string("\xff\xfe\x80\x01\x02\x03", 6));
    host.callMethod(data_type, "<init>", "(Ljava/io/InputStream;)V", {data, big_endian});
    if (host.callMethod(data_type, "readUnsignedShort", "()I", {data}).asInt() != 65534 ||
        host.callMethod(data_type, "readInt", "()I", {data}).asInt() != static_cast<int32_t>(0x80010203u) ||
        host.callFailed()) return 16;
    constexpr size_t dictionary_size = 64u << 20;
    auto* dictionary = host.newArray(ValueType::BYTE, dictionary_size);
    if (!dictionary || dictionary->length() != dictionary_size || dictionary->storageBytes() != dictionary_size ||
        dictionary->get(dictionary_size - 1).asInt() != 0) return 17;
    dictionary->set(dictionary_size - 1, Value::makeInt(255));
    if (dictionary->get(dictionary_size - 1).asInt() != -1) return 18;
    const std::string arrays = "Ljava/util/Arrays;";
    auto* probabilities = host.newArray(ValueType::SHORT, 32);
    host.callMethod(arrays, "fill", "([SS)V", {Value::makeArray(probabilities), Value::makeInt(1024)});
    auto* equal_header = host.newArray(ValueType::BYTE, header->length());
    equal_header->bytes = header->bytes;
    const auto equal = [&] {
        return host.callMethod(arrays, "equals", "([B[B)Z", {bytes, Value::makeArray(equal_header)}).asBool();
    };
    if (host.callFailed() || probabilities->get(31).asInt() != 1024 || !equal()) return 19;
    equal_header->set(0, Value::makeInt(-1));
    if (equal() || host.callFailed()) return 20;
    const std::string checked_type = "Ljava/util/zip/CheckedInputStream;";
    const auto checked = Value::makeObject(host.newObject(checked_type));
    const auto check_input = makeBufferedInputStream(host, std::string("ABC"));
    host.callMethod(checked_type, "<init>", "(Ljava/io/InputStream;Ljava/util/zip/Checksum;)V",
                    {checked, check_input, crc});
    if (host.callMethod(checked_type, "read", "()I", {checked}).asInt() != 'A' ||
        host.callMethod(checked_type, "read", "([BII)I",
                        {checked, bytes, Value::makeInt(1), Value::makeInt(3)}).asInt() != 2 ||
        header->get(1).asInt() != 'B' || header->get(2).asInt() != 'C' ||
        host.callMethod(checked_type, "read", "()I", {checked}).asInt() != -1 ||
        host.callMethod(crc_type, "getValue", "()J", {crc}).asLong() != 0xa3830348LL ||
        host.callFailed()) return 21;
    host.callMethod(data_type, "readFully", "([B)V", {data, bytes});
    if (!host.callFailed()) return 9;
    return 0;
}
