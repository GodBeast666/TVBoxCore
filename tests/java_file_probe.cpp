#include <chrono>
#include <string>
#include "dex/dex_bundle.h"
#include "interpreter/bytecode_interpreter.h"
#include "utils/file_utils.h"

using namespace tvbox;

int main() {
    const auto temp = fsutil::joinPath(fsutil::tempDirectory(), "tvbox-java-file-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto parent = fsutil::joinPath(temp, "nested");
    const auto dir = fsutil::joinPath(parent, "dir");
    const auto path = fsutil::joinPath(dir, u8"\u6837\u672c.bin");
    if (!fsutil::createNewDirectories(temp)) return 1;
    struct Cleanup {
        std::string file, dir, parent, root;
        ~Cleanup() {
            for (const auto* item : {&file, &dir, &parent, &root}) fsutil::removeFile(*item);
        }
    } cleanup{path, dir, parent, temp};

    DexBundle bundle;
    ObjectHeap heap;
    BytecodeInterpreter host(bundle, heap);
    const char* file = "Ljava/io/File;";
    const auto call = [&](const char* name, const char* sig, const std::vector<Value>& args) {
        return host.callMethod(file, name, sig, args);
    };
    const auto str = [](const std::string& value) { return Value::makeString(value); };
    const auto make = [&] { return Value::makeObject(host.newObject(file)); };
    const auto directory = make();
    call("<init>", "(Ljava/lang/String;Ljava/lang/String;)V", {directory, str(temp), str("nested/dir")});
    if (host.callFailed() || !call("mkdirs", "()Z", {directory}).asBool() || !fsutil::isDirectory(dir)) return 2;
    if (call("mkdirs", "()Z", {directory}).asBool() ||
        call("createNewFile", "()Z", {directory}).asBool() || host.callFailed()) return 3;
    const auto parent_file = call("getParentFile", "()Ljava/io/File;", {directory});
    if (host.callFailed() || !parent_file.asObject() ||
        call("getAbsolutePath", "()Ljava/lang/String;", {parent_file}).asString() != fsutil::absolutePath(parent)) return 10;
    const auto lexical = make();
    call("<init>", "(Ljava/lang/String;)V", {lexical, str("nested/relative/")});
    if (call("getParent", "()Ljava/lang/String;", {lexical}).asString() != "nested" || host.callFailed()) return 11;
    for (const auto* value : {"leaf", "", "/"}) {
        call("<init>", "(Ljava/lang/String;)V", {lexical, str(value)});
        if (!call("getParentFile", "()Ljava/io/File;", {lexical}).isNull() || host.callFailed()) return 12;
    }
    const auto target = make();
    call("<init>", "(Ljava/io/File;Ljava/lang/String;)V", {target, directory, str(u8"\u6837\u672c.bin")});
    if (host.callFailed() || call("length", "()J", {target}).asLong() != 0 ||
        !call("createNewFile", "()Z", {target}).asBool() || !fsutil::exists(path)) return 4;
    if (!fsutil::writeFile(path, "data") || call("createNewFile", "()Z", {target}).asBool() || host.callFailed() ||
        call("mkdirs", "()Z", {target}).asBool() || call("length", "()J", {target}).asLong() != 4) return 5;
    const auto writer = [&](const char* type) {
        Value instance;
        createBuiltinObject(host, type, instance);
        return instance;
    };
    const char* file_writer = "Ljava/io/FileWriter;";
    const char* buffered_writer = "Ljava/io/BufferedWriter;";
    const char* writer_type = "Ljava/io/Writer;";
    const auto output = writer(file_writer);
    host.callMethod(file_writer, "<init>", "(Ljava/io/File;Z)V", {output, target, Value::makeBool(true)});
    if (host.callFailed()) return 20;
    const auto buffered = writer(buffered_writer);
    host.callMethod(buffered_writer, "<init>", "(Ljava/io/Writer;)V", {buffered, output});
    if (host.callFailed()) return 21;
    host.callMethod(writer_type, "write", "(Ljava/lang/String;)V", {buffered, str("+")});
    if (host.callFailed()) return 22;
    host.callMethod(buffered_writer, "write", "(Ljava/lang/String;II)V",
                    {buffered, str(u8"x\u4e2d\U0001f600z"), Value::makeInt(1), Value::makeInt(3)});
    if (host.callFailed()) return 23;
    host.callMethod(writer_type, "flush", "()V", {buffered});
    std::string written;
    if (host.callFailed() || !fsutil::readFile(path, written) || written != u8"data+\u4e2d\U0001f600") return 24;
    host.callMethod(buffered_writer, "write", "(I)V", {buffered, Value::makeInt('!')});
    host.callMethod(writer_type, "close", "()V", {buffered});
    if (host.callFailed() || !fsutil::readFile(path, written) || written != u8"data+\u4e2d\U0001f600!") return 25;
    const auto stream = writer("Ljava/io/FileOutputStream;");
    host.callMethod("Ljava/io/FileOutputStream;", "<init>", "(Ljava/io/File;)V", {stream, target});
    const auto charset = host.callMethod("Ljava/nio/charset/Charset;", "forName",
        "(Ljava/lang/String;)Ljava/nio/charset/Charset;", {str("UTF-16LE")});
    const char* stream_writer = "Ljava/io/OutputStreamWriter;";
    const auto encoder = writer(stream_writer);
    host.callMethod(stream_writer, "<init>", "(Ljava/io/OutputStream;Ljava/nio/charset/Charset;)V", {encoder, stream, charset});
    host.callMethod(stream_writer, "write", "(I)V", {encoder, Value::makeInt(0xd83d)});
    host.callMethod(writer_type, "flush", "()V", {encoder});
    host.callMethod(stream_writer, "write", "(I)V", {encoder, Value::makeInt(0xde00)});
    host.callMethod(writer_type, "close", "()V", {encoder});
    if (host.callFailed() || !fsutil::readFile(path, written) || written != std::string("\x3d\xd8\x00\xde", 4)) return 26;
    // Match WriterContractProbe.java on the reference JVM.
    const auto utf16 = host.callMethod("Ljava/nio/charset/Charset;", "forName",
        "(Ljava/lang/String;)Ljava/nio/charset/Charset;", {str("UTF-16")});
    const auto charset_file = writer(file_writer);
    host.callMethod(file_writer, "<init>", "(Ljava/io/File;Ljava/nio/charset/Charset;Z)V",
        {charset_file, target, utf16, Value::makeBool(false)});
    if (host.callFailed() || host.callMethod(file_writer, "getEncoding", "()Ljava/lang/String;",
                                           {charset_file}).asString() != "UTF-16") return 27;
    const auto outer = writer(buffered_writer);
    host.callMethod(buffered_writer, "<init>", "(Ljava/io/Writer;I)V", {outer, charset_file, Value::makeInt(2)});
    const auto append = [&](const char* sig, const std::vector<Value>& args) {
        return host.callInterfaceMethod("Ljava/lang/Appendable;", "append", sig, args);
    };
    if (append("(Ljava/lang/CharSequence;II)Ljava/lang/Appendable;",
            {outer, Value::makeObject(nullptr), Value::makeInt(1), Value::makeInt(3)}).asObject() != outer.asObject() ||
        append("(C)Ljava/lang/Appendable;", {outer, Value::makeInt('!')}).asObject() != outer.asObject() || host.callFailed()) return 28;
    auto* chars = host.newArray(ValueType::CHAR, 4);
    for (size_t i = 0; i < 4; ++i) chars->set(i, Value::makeInt(u"x\U0001f600z"[i]));
    host.callMethod(buffered_writer, "write", "([CII)V",
        {outer, Value::makeArray(chars), Value::makeInt(1), Value::makeInt(2)});
    host.callMethod(buffered_writer, "newLine", "()V", {outer});
    if (!bundle.isAssignable(buffered_writer, "Ljava/lang/AutoCloseable;")) return 29;
    host.callInterfaceMethod("Ljava/lang/AutoCloseable;", "close", "()V", {outer});
    host.callInterfaceMethod("Ljava/io/Closeable;", "close", "()V", {outer});
    if (host.callFailed() || !host.callMethod(file_writer, "getEncoding", "()Ljava/lang/String;", {charset_file}).isNull() ||
        !fsutil::readFile(path, written) || written != std::string("\xfe\xff\x00u\x00l\x00!\xd8\x3d\xde\x00\x00\n", 14)) return 30;

    const auto ascii = host.callMethod("Ljava/nio/charset/Charset;", "forName",
        "(Ljava/lang/String;)Ljava/nio/charset/Charset;", {str("US-ASCII")});
    const auto strict = host.callMethod("Ljava/nio/charset/Charset;", "newEncoder",
        "()Ljava/nio/charset/CharsetEncoder;", {ascii});
    const auto reopened = writer("Ljava/io/FileOutputStream;");
    host.callMethod("Ljava/io/FileOutputStream;", "<init>", "(Ljava/io/File;)V", {reopened, target});
    const auto strict_out = writer(stream_writer);
    host.callMethod(stream_writer, "<init>", "(Ljava/io/OutputStream;Ljava/nio/charset/CharsetEncoder;)V", {strict_out, reopened, strict});
    if (host.callFailed()) return 31;
    BytecodeInterpreter strict_host(bundle, heap);
    strict_host.callMethod(stream_writer, "write", "(I)V", {strict_out, Value::makeInt(0x4e2d)});
    if (!strict_host.callFailed()) return 32;
    host.callMethod(stream_writer, "write", "(I)V", {strict_out, Value::makeInt('A')});
    host.callMethod(stream_writer, "flush", "()V", {strict_out});
    if (host.callFailed() || !fsutil::readFile(path, written) || written != "A") return 37;
    host.callMethod(stream_writer, "close", "()V", {strict_out});
    const auto malformed_stream = writer("Ljava/io/FileOutputStream;");
    host.callMethod("Ljava/io/FileOutputStream;", "<init>", "(Ljava/io/File;)V", {malformed_stream, target});
    const auto malformed_descriptor = host.callMethod("Ljava/io/FileOutputStream;", "getFD",
        "()Ljava/io/FileDescriptor;", {malformed_stream});
    const auto utf8 = host.callMethod("Ljava/nio/charset/Charset;", "forName",
        "(Ljava/lang/String;)Ljava/nio/charset/Charset;", {str("UTF-8")});
    const auto default_charset = [&] {
        return host.callMethod("Ljava/nio/charset/Charset;", "defaultCharset", "()Ljava/nio/charset/Charset;", {});
    };
    const auto android_charset = default_charset();
    if (host.callFailed() || android_charset.isNull() || android_charset.asObject() != default_charset().asObject() ||
        host.callMethod("Ljava/nio/charset/Charset;", "name", "()Ljava/lang/String;", {android_charset}).asString() != "UTF-8") return 48;
    const auto decoded = writer("Ljava/lang/String;");
    const auto bytes = host.callMethod("Ljava/lang/String;", "getBytes", "()[B", {str(u8"\u4e2d\U0001f600")});
    host.callMethod("Ljava/lang/String;", "<init>", "([BLjava/nio/charset/Charset;)V", {decoded, bytes, android_charset});
    if (host.callFailed() || decoded.asString() != u8"\u4e2d\U0001f600") return 49;
    const auto utf8_encoder = host.callMethod("Ljava/nio/charset/Charset;", "newEncoder",
        "()Ljava/nio/charset/CharsetEncoder;", {utf8});
    const auto malformed_out = writer(stream_writer);
    host.callMethod(stream_writer, "<init>", "(Ljava/io/OutputStream;Ljava/nio/charset/CharsetEncoder;)V",
        {malformed_out, malformed_stream, utf8_encoder});
    host.callMethod(stream_writer, "write", "(I)V", {malformed_out, Value::makeInt('A')});
    host.callMethod(stream_writer, "write", "(I)V", {malformed_out, Value::makeInt(0xd83d)});
    if (host.callFailed()) return 38;
    BytecodeInterpreter malformed_host(bundle, heap);
    malformed_host.callMethod(stream_writer, "close", "()V", {malformed_out});
    if (!malformed_host.callFailed()) return 39;
    if (host.callMethod("Ljava/io/FileDescriptor;", "valid", "()Z", {malformed_descriptor}).asBool()) return 40;

    // A descriptor aliases one cursor. An empty close after flush must not
    // resurrect a closed descriptor or overwrite another wrapper's output.
    const char* fos = "Ljava/io/FileOutputStream;";
    const char* fd_type = "Ljava/io/FileDescriptor;";
    const auto empty_fd = writer(fd_type);
    host.callMethod(fd_type, "<init>", "()V", {empty_fd});
    if (host.callMethod(fd_type, "valid", "()Z", {empty_fd}).asBool() || host.callFailed()) return 41;
    const auto original = writer(fos);
    host.callMethod(fos, "<init>", "(Ljava/io/File;)V", {original, target});
    const auto fd = host.callMethod(fos, "getFD", "()Ljava/io/FileDescriptor;", {original});
    const auto alias = writer(fos);
    host.callMethod(fos, "<init>", "(Ljava/io/FileDescriptor;)V", {alias, fd});
    if (host.callMethod(fos, "getFD", "()Ljava/io/FileDescriptor;", {alias}).asObject() != fd.asObject() ||
        !host.callMethod(fd_type, "valid", "()Z", {fd}).asBool() || host.callFailed()) return 42;
    host.callMethod(fos, "write", "(I)V", {original, Value::makeInt('a')});
    host.callMethod(fos, "write", "(I)V", {alias, Value::makeInt('b')});
    const auto paired = writer(stream_writer);
    host.callMethod(stream_writer, "<init>", "(Ljava/io/OutputStream;Ljava/nio/charset/CharsetEncoder;)V",
                    {paired, alias, utf8_encoder});
    host.callMethod(stream_writer, "write", "(I)V", {paired, Value::makeInt(0xd83d)});
    host.callMethod(stream_writer, "flush", "()V", {paired});
    if (host.callFailed() || !fsutil::readFile(path, written) || written != "ab") return 43;
    host.callMethod(stream_writer, "write", "(I)V", {paired, Value::makeInt(0xde00)});
    host.callMethod(stream_writer, "flush", "()V", {paired});
    host.callMethod(stream_writer, "close", "()V", {paired});
    if (host.callMethod(fd_type, "valid", "()Z", {fd}).asBool() || host.callFailed() ||
        !fsutil::readFile(path, written) || written != u8"ab\U0001f600") return 44;
    BytecodeInterpreter after_close(bundle, heap);
    after_close.callMethod(fos, "write", "(I)V", {original, Value::makeInt('!')});
    if (!after_close.hasPendingException()) return 45;
    if (!fsutil::writeFile(path, "replacement")) return 46;
    host.callMethod(fos, "close", "()V", {original});
    if (host.callFailed() || !fsutil::readFile(path, written) || written != "replacement") return 47;

    const auto shared_stream = writer("Ljava/io/FileOutputStream;");
    host.callMethod("Ljava/io/FileOutputStream;", "<init>", "(Ljava/io/File;)V", {shared_stream, target});

    const auto descriptor = host.callMethod("Ljava/io/FileOutputStream;", "getFD", "()Ljava/io/FileDescriptor;", {shared_stream});
    const auto valid = [&] { return host.callMethod("Ljava/io/FileDescriptor;", "valid", "()Z", {descriptor}).asBool(); };
    const auto shared = writer(file_writer);
    host.callMethod(file_writer, "<init>", "(Ljava/io/FileDescriptor;)V", {shared, descriptor});
    if (!valid() || host.callFailed()) return 33;
    host.callMethod(file_writer, "write", "(Ljava/lang/String;)V", {shared, str("moved")});
    host.callMethod(file_writer, "close", "()V", {shared});
    if (valid() || host.callFailed()) return 34;
    BytecodeInterpreter close_host(bundle, heap);
    close_host.callMethod(file_writer, "write", "(I)V", {shared, Value::makeInt('!')});
    if (!close_host.hasPendingException()) return 35;

    const auto renamed = make();
    call("<init>", "(Ljava/io/File;Ljava/lang/String;)V", {renamed, directory, str("published.bin")});
    const auto renamed_path = fsutil::joinPath(dir, "published.bin");
    struct RenamedCleanup {
        const std::string& path;
        ~RenamedCleanup() { fsutil::removeFile(path); }
    } renamed_cleanup{renamed_path};
    if (!call("renameTo", "(Ljava/io/File;)Z", {target, renamed}).asBool() ||
        call("renameTo", "(Ljava/io/File;)Z", {target, renamed}).asBool() ||
        call("getName", "()Ljava/lang/String;", {renamed}).asString() != "published.bin" ||
        fsutil::exists(path) || !fsutil::readFile(renamed_path, written) || written != "moved" ||
        !call("delete", "()Z", {renamed}).asBool() || call("delete", "()Z", {renamed}).asBool() || host.callFailed()) return 36;
    const auto missing = make();
    call("<init>", "(Ljava/lang/String;Ljava/lang/String;)V", {missing, Value::makeObject(nullptr), str(path + "/child")});
    if (host.callFailed() || call("getPath", "()Ljava/lang/String;", {missing}).asString() != path + "/child") return 6;
    call("createNewFile", "()Z", {missing});
    if (!host.callFailed()) return 7;
    ObjectHeap storage_heap;
    BytecodeInterpreter storage_host(bundle, storage_heap);
    const auto app = storage_host.newObject("Landroid/app/Application;");
    app->setField("cacheDir", str(temp));
    storage_host.setApplication(Value::makeObject(app));
    const auto storage_path = fsutil::joinPath(temp, "sdcard");
    struct StorageCleanup {
        const std::string& path;
        ~StorageCleanup() { fsutil::removeFile(path); }
    } storage_cleanup{storage_path};
    const auto storage = storage_host.callMethod("Landroid/os/Environment;", "getExternalStorageDirectory",
                                         "()Ljava/io/File;", {});
    if (!storage.asObject() || storage_host.callFailed() || !fsutil::isDirectory(storage_path)) return 8;
    const auto absolute = storage_host.callMethod(file, "getAbsolutePath", "()Ljava/lang/String;", {storage});
    if (absolute.asString() != fsutil::absolutePath(storage_path) || storage_host.callFailed()) return 9;
    return 0;
}

