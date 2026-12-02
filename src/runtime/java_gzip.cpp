#include <typeinfo>
#include "runtime/java_gzip.h"

#include <array>
#include <zlib.h>

namespace tvbox {
namespace {

constexpr char kGzip[] = "Ljava/util/zip/GZIPOutputStream;";
constexpr char kByteStream[] = "Ljava/io/ByteArrayOutputStream;";

class JavaGzipOutputStream final : public JavaObject {
public:
    JavaGzipOutputStream() : JavaObject(kGzip) {}
    ~JavaGzipOutputStream() override { end(); }

    bool init(JavaArray& output) {
        if (destination || deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                                        15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
        destination = &output;
        header.os = 255;
        return deflateSetHeader(&stream, &header) == Z_OK && deflateBytes(nullptr, 0, Z_NO_FLUSH);
    }

    bool deflateBytes(Bytef* data, uInt size, int flush) {
        stream.next_in = data;
        stream.avail_in = size;
        std::array<Bytef, 4096> output;
        do {
            stream.next_out = output.data();
            stream.avail_out = static_cast<uInt>(output.size());
            const int status = deflate(&stream, flush);
            if (status == Z_BUF_ERROR && flush == Z_NO_FLUSH && stream.avail_in == 0) return true;
            if (status != Z_OK && status != Z_STREAM_END) return false;
            const auto count = output.size() - stream.avail_out;
            for (size_t i = 0; i < count; ++i) {
                destination->elements.push_back(Value::makeInt(static_cast<int8_t>(output[i])));
            }
            if (status == Z_STREAM_END) return true;
        } while (stream.avail_in > 0 || stream.avail_out == 0 || flush == Z_FINISH);
        return true;
    }

    void end() {
        if (destination) deflateEnd(&stream);
        destination = nullptr;
    }

    JavaArray* destination = nullptr;
    bool finished = false;
    bool closed = false;

private:
    z_stream stream{};
    gz_header header{};
public:
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(destination);
        return typeid(*this) == typeid(JavaGzipOutputStream);
    }
};

JavaObject* object(const Value& value) {
    return static_cast<JavaObject*>(value.asObject());
}

JavaArray* byteStreamBuffer(JavaObject* receiver) {
    if (!receiver || receiver->class_name != kByteStream) return nullptr;
    return dynamic_cast<JavaArray*>(object(receiver->getField("buf")));
}

Value writeBytes(InterpreterHost& host, const std::vector<Value>& args) {
    auto* receiver = object(args[0]);
    auto* gzip = dynamic_cast<JavaGzipOutputStream*>(receiver);
    auto* buffer = byteStreamBuffer(receiver);
    if ((!gzip && !buffer) || (gzip && (!gzip->destination || gzip->finished || gzip->closed))) {
        host.throwException("Ljava/io/IOException;", "Output stream is unavailable");
        return Value();
    }
    const auto* input = dynamic_cast<const JavaArray*>(object(args[1]));
    if (!input || input->element_type != ValueType::BYTE) {
        host.throwException("Ljava/lang/NullPointerException;", "Output stream input array");
        return Value();
    }
    const auto offset = args.size() == 4 ? args[2].asInt() : 0;
    const auto length = args.size() == 4 ? args[3].asInt() : static_cast<int32_t>(input->length());
    if (offset < 0 || length < 0 || static_cast<size_t>(offset) > input->length() ||
        static_cast<size_t>(length) > input->length() - offset) {
        host.throwException("Ljava/lang/IndexOutOfBoundsException;", "Output stream byte array range");
        return Value();
    }
    if (length == 0) return Value();
    if (buffer) {
        const auto begin = input->elements.begin() + offset;
        buffer->elements.insert(buffer->elements.end(), begin, begin + length);
        return Value();
    }
    std::vector<Bytef> bytes(length);
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<Bytef>(input->get(offset + i).asInt());
    if (!gzip->deflateBytes(bytes.data(), static_cast<uInt>(bytes.size()), Z_NO_FLUSH)) {
        host.throwException("Ljava/io/IOException;", "GZIP write failed");
    }
    return Value();
}

} // namespace

bool createGzipOutputStream(InterpreterHost& host, const std::string& class_name, Value& out) {
    if (class_name != kGzip) return false;
    out = Value::makeObject(host.heap().create<JavaGzipOutputStream>());
    return true;
}

void registerGzipBuiltins(BuiltinRegistry& registry) {
    registry.registerMethod(std::string(kGzip) + "-><init>(Ljava/io/OutputStream;)V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* gzip = dynamic_cast<JavaGzipOutputStream*>(object(args[0]));
            auto* destination = byteStreamBuffer(object(args[1]));
            if (!gzip || !destination || !gzip->init(*destination)) {
                host.throwException("Ljava/io/IOException;", "GZIP destination is unavailable");
            }
            return Value();
        });

    const auto write = [](InterpreterHost& host, const std::vector<Value>& args,
                          const std::string&, const std::string&) { return writeBytes(host, args); };
    for (const char* type : {kGzip, kByteStream, "Ljava/io/OutputStream;"}) {
        registry.registerMethod(std::string(type) + "->write([B)V", write);
        registry.registerMethod(std::string(type) + "->write([BII)V", write);
    }

    const auto finish = [](InterpreterHost& host, const std::vector<Value>& args,
                           const std::string&, const std::string& method) {
        auto* gzip = dynamic_cast<JavaGzipOutputStream*>(object(args[0]));
        if (!gzip || gzip->closed) return Value();
        if (!gzip->finished) {
            if (!gzip->destination || !gzip->deflateBytes(nullptr, 0, Z_FINISH)) {
                host.throwException("Ljava/io/IOException;", "GZIP finish failed");
                return Value();
            }
            gzip->finished = true;
        }
        if (method == "close") {
            gzip->end();
            gzip->closed = true;
        }
        return Value();
    };
    registry.registerMethod(std::string(kGzip) + "->finish()V", finish);
    registry.registerMethod(std::string(kGzip) + "->close()V", finish);
    registry.registerMethod("Ljava/io/OutputStream;->close()V", finish);
}

} // namespace tvbox
