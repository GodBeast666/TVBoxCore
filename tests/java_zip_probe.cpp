#include <cstdio>
#include "dex/dex_bundle.h"
#include "exception_probe_host.h"

using namespace tvbox;

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    DexBundle bundle;
    ObjectHeap heap;
    BytecodeInterpreter host(bundle, heap);
    const std::string inflater = "Ljava/util/zip/Inflater;";
    for (const bool raw : {false, true}) {
        Value decoder;
        if (!createBuiltinObject(host, inflater, decoder)) return 10;
        host.callMethod(inflater, "<init>", raw ? "(Z)V" : "()V", raw ? std::vector<Value>{decoder, Value::makeBool(true)} : std::vector<Value>{decoder});
        auto* compressed = host.newArray(ValueType::BYTE, 14);
        constexpr int encoded[] = {120, 156, 203, 72, 205, 201, 201, 7, 0, 6, 44, 2, 21, 0};
        for (int i = 0; i < 14; ++i) compressed->set(i, Value::makeInt(encoded[i]));
        auto* decoded = host.newArray(ValueType::BYTE, 4);
        for (int round = 0; round < 2; ++round) {
            host.callMethod(inflater, "setInput", "([BII)V", {decoder, Value::makeArray(compressed),
                            Value::makeInt(raw ? 2 : 0), Value::makeInt(raw ? 8 : 14)});
            std::string text;
            for (int i = 0; i < 5 && !host.callMethod(inflater, "finished", "()Z", {decoder}).asBool(); ++i) {
                const int n = host.callMethod(inflater, "inflate", "([BII)I", {decoder, Value::makeArray(decoded),
                                              Value::makeInt(1), Value::makeInt(2)}).asInt();
                if (host.callFailed() || n > 2) return 11;
                for (int j = 0; j < n; ++j) text += static_cast<char>(decoded->get(1 + j).asInt());
            }
            if (text != "hello" || !host.callMethod(inflater, "finished", "()Z", {decoder}).asBool() ||
                host.callMethod(inflater, "getRemaining", "()I", {decoder}).asInt() != 1 ||
                host.callMethod(inflater, "getBytesWritten", "()J", {decoder}).asLong() != 5) return 12;
            host.callMethod(inflater, "reset", "()V", {decoder});
        }
        host.callMethod(inflater, "end", "()V", {decoder});
        host.callMethod(inflater, "end", "()V", {decoder});
        if (host.callFailed()) return 13;
    }
    {
        ExceptionProbeHost error(bundle, heap);
        Value decoder;
        if (!createBuiltinObject(error, inflater, decoder)) return 14;
        error.callMethod(inflater, "<init>", "()V", {decoder});
        auto* invalid = error.newArray(ValueType::BYTE, 4);
        error.callMethod(inflater, "setInput", "([B)V", {decoder, Value::makeArray(invalid)});
        error.callMethod(inflater, "inflate", "([B)I", {decoder, Value::makeArray(error.newArray(ValueType::BYTE, 8))});
        if (!error.hasPendingException() || error.exception != "Ljava/util/zip/DataFormatException;") return 15;
    }
    constexpr auto file_type = "Ljava/io/File;";
    constexpr auto zip_type = "Ljava/util/zip/ZipFile;";
    constexpr auto entry_type = "Ljava/util/zip/ZipEntry;";
    const auto file = Value::makeObject(host.newObject(file_type));
    host.callMethod(file_type, "<init>", "(Ljava/lang/String;)V", {file, Value::makeString(argv[1])});
    Value zip;
    if (host.callFailed() || !createBuiltinObject(host, zip_type, zip)) return 2;
    host.callMethod(zip_type, "<init>", "(Ljava/io/File;)V", {zip, file});
    if (host.callFailed()) return 3;
    const auto lookup = [&](const char* name) {
        return host.callMethod(zip_type, "getEntry", "(Ljava/lang/String;)Ljava/util/zip/ZipEntry;",
                               {zip, Value::makeString(name)});
    };
    const auto directory = [&](const Value& entry) {
        return host.callMethod(entry_type, "isDirectory", "()Z", {entry});
    };
    struct Case { const char* name; bool expected; };
    for (const Case test : {Case{"dir/", true}, {"dir", true}, {"dir/empty", false}, {"dir/data.bin", false}}) {
        const auto entry = lookup(test.name);
        if (host.callFailed() || !entry.asObject()) return 4;
        const auto result = directory(entry);
        if (host.callFailed() || result.type != ValueType::BOOLEAN || result.asBool() != test.expected) {
            std::fprintf(stderr, "isDirectory(%s), expected %d: %s\n", test.name, test.expected, host.lastError().c_str());
            return 5;
        }
    }
    if (!lookup("missing").isNull() || host.callFailed()) return 6;
    const auto data = lookup("dir/data.bin");
    const auto stream = host.callMethod(zip_type, "getInputStream", "(Ljava/util/zip/ZipEntry;)Ljava/io/InputStream;", {zip, data});
    auto* input = static_cast<JavaObject*>(stream.asObject());
    if (!input || host.callFailed()) return 7;
    for (int expected : {0, 255, -1}) {
        const auto byte = host.callMethod(input->class_name, "read", "()I", {stream});
        if (host.callFailed() || byte.asInt() != expected) return 8;
    }
    const auto dir = lookup("dir");
    host.callMethod(zip_type, "close", "()V", {zip});
    if (host.callFailed() || !directory(dir).asBool() || host.callFailed()) return 9;
    return 0;
}
