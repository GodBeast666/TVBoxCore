#include <typeinfo>
#include <cstdlib>
#include <cstdio>
#include "runtime/java_gzip.h"
#include "dex/jar_reader.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <zlib.h>

namespace tvbox {
namespace {

constexpr char kGzipInput[] = "Ljava/util/zip/GZIPInputStream;";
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
                destination->bytes.push_back(static_cast<int8_t>(output[i]));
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

constexpr char kInflater[] = "Ljava/util/zip/Inflater;";
constexpr char kZipInput[] = "Ljava/util/zip/ZipInputStream;";

// Use the same ZIP parser as the JAR loader. Keep only one expanded entry,
// with independent cursor and ownership for each Java stream.
class JavaZipInput final : public JavaObject {
public:
    JavaZipInput() : JavaObject(kZipInput) {}
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(source);
        return true;
    }
    JavaObject* source = nullptr;
    JarReader reader;
    std::vector<uint8_t> bytes;
    std::vector<size_t> order;
    size_t cursor = 0, pos = 0;
    bool loaded = false;

    bool load(InterpreterHost& host) {
        constexpr size_t limit = 64u << 20;
        auto* block = host.newArray(ValueType::BYTE, 16384);
        if (!block) return false;
        std::vector<uint8_t> data;
        for (;;) {
            auto n = host.callMethod(source->class_name, "read", "([BII)I", {Value::makeObject(source),
                Value::makeArray(block), Value::makeInt(0), Value::makeInt(16384)}).asInt();
            if (host.callFailed()) return false;
            if (n == -1) break;
            if (n <= 0 || n > 16384 || data.size() + n > limit) {
                host.throwException("Ljava/io/IOException;", "Invalid ZIP source read or archive too large");
                return false;
            }
            data.insert(data.end(), block->bytes.begin(), block->bytes.begin() + n);
        }
        if (data.size() < 4 || std::memcmp(data.data(), "PK\003\004", 4)) return true;
        if (!reader.openMemory(std::move(data))) {
            host.throwException("Ljava/util/zip/ZipException;", "Invalid ZIP directory");
            return false;
        }
        for (size_t i = 0; i < reader.entries().size(); ++i) order.push_back(i);
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return reader.entries()[a].local_header_offset < reader.entries()[b].local_header_offset;
        });
        return true;
    }
};

Value zipInputCall(InterpreterHost& host, const std::vector<Value>& args,
                   const std::string&, const std::string& name) {
    auto* self = dynamic_cast<JavaZipInput*>(object(args[0]));
    if (!self) {
        host.throwException("Ljava/lang/NullPointerException;", "ZIP stream receiver");
        return {};
    }
    if (name == "<init>") {
        self->source = object(args[1]);
        if (!self->source) host.throwException("Ljava/lang/NullPointerException;", "ZIP stream source");
        return {};
    }
    if (name == "close") {
        auto* source = self->source;
        self->source = nullptr;
        self->reader = {};
        self->bytes = std::vector<uint8_t>();
        if (source && source->class_name != "Ljava/io/ByteArrayInputStream;")
            host.callMethod(source->class_name, "close", "()V", {Value::makeObject(source)});
        return {};
    }
    if (!self->source) {
        host.throwException("Ljava/io/IOException;", "Stream closed");
        return {};
    }
    if (name == "getNextEntry" || name == "closeEntry") {
        self->pos = 0;
        self->bytes.clear();
        if (name == "closeEntry") return {};
        if (!self->loaded && !self->load(host)) return {};
        self->loaded = true;
        if (self->cursor == self->order.size()) return Value::makeObject(nullptr);
        const auto& entry = self->reader.entries()[self->order[self->cursor++]];
        if (entry.uncompressed_size > (64u << 20) || !self->reader.extract(entry, self->bytes) ||
            self->bytes.size() != entry.uncompressed_size ||
            ::crc32(0, self->bytes.data(), entry.uncompressed_size) != entry.crc32) {
            self->bytes.clear();
            host.throwException("Ljava/util/zip/ZipException;", "Invalid or oversized ZIP entry");
            return {};
        }
        auto* info = host.newObject("Ljava/util/zip/ZipEntry;");
        if (!info) return {};
        info->setField("name", Value::makeString(entry.name));
        info->setField("size", Value::makeInt(entry.uncompressed_size));
        return Value::makeObject(info);
    }
    const auto left = self->bytes.size() - self->pos;
    if (name == "available") return Value::makeInt(left ? 1 : 0);
    if (name == "skip") {
        const auto amount = args[1].asLong();
        if (amount < 0) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "Negative skip");
            return {};
        }
        const auto count = std::min<size_t>(left, amount);
        self->pos += count;
        return Value::makeLong(count);
    }
    if (args.size() == 1) return Value::makeInt(left ? self->bytes[self->pos++] : -1);
    auto* output = dynamic_cast<JavaArray*>(object(args[1]));
    if (!output || output->element_type != ValueType::BYTE) {
        host.throwException("Ljava/lang/NullPointerException;", "ZIP read buffer");
        return {};
    }
    const size_t offset = args.size() == 4 ? args[2].asInt() : 0;
    const size_t length = args.size() == 4 ? args[3].asInt() : output->length();
    if (offset > output->length() || length > output->length() - offset) {
        host.throwException("Ljava/lang/IndexOutOfBoundsException;", "ZIP buffer range");
        return {};
    }
    const auto count = std::min(left, length);
    if (count) std::memcpy(output->bytes.data() + offset, self->bytes.data() + self->pos, count);
    self->pos += count;
    return Value::makeInt(!count && length ? -1 : static_cast<int32_t>(count));
}

class JavaInflater final : public JavaObject {
public:
    JavaInflater() : JavaObject(kInflater) {}
    ~JavaInflater() override { end(); }
    void end() {
        if (active) inflateEnd(&stream);
        active = false;
        input = nullptr;
    }
    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(input);
        return true;
    }
    z_stream stream{};
    JavaArray* input = nullptr;
    size_t offset = 0;
    uInt remaining = 0;
    int64_t consumed = 0, produced = 0;
    bool active = false, finished = false, dictionary = false;
};

Value inflaterCall(InterpreterHost& host, const std::vector<Value>& args,
                   const std::string&, const std::string& name) {
    auto* self = dynamic_cast<JavaInflater*>(object(args[0]));
    if (!self) {
        host.throwException("Ljava/lang/NullPointerException;", "Inflater receiver");
        return {};
    }
    auto& stream = self->stream;
    if (name == "<init>") {
        const bool raw = args.size() == 2 && args[1].asBool();
        if (!self->active) self->active = inflateInit2(&stream, raw ? -MAX_WBITS : MAX_WBITS) == Z_OK;
        if (!self->active) host.throwException("Ljava/lang/OutOfMemoryError;", "Inflater initialization");
        return {};
    }
    if (name == "end") { self->end(); return {}; }
    if (name == "finished") return Value::makeBool(self->finished);
    if (name == "needsDictionary") return Value::makeBool(self->dictionary);
    if (name == "needsInput") return Value::makeBool(!self->remaining);
    if (name == "getRemaining") return Value::makeInt(self->remaining);
    if (!self->active) {
        host.throwException("Ljava/lang/NullPointerException;", "Inflater closed");
        return {};
    }
    if (name == "reset") {
        inflateReset(&stream);
        self->finished = self->dictionary = false;
        self->offset = self->remaining = 0;
        self->consumed = self->produced = 0;
        self->input = nullptr;
        return {};
    }
    if (name == "getBytesRead") return Value::makeLong(self->consumed);
    if (name == "getBytesWritten") return Value::makeLong(self->produced);
    if (name == "getTotalIn") return Value::makeInt(static_cast<int32_t>(self->consumed));
    if (name == "getTotalOut") return Value::makeInt(static_cast<int32_t>(self->produced));
    if (name == "getAdler") return Value::makeInt(static_cast<int32_t>(stream.adler));
    auto* bytes = dynamic_cast<JavaArray*>(object(args[1]));
    if (!bytes || bytes->element_type != ValueType::BYTE) {
        host.throwException("Ljava/lang/NullPointerException;", "Inflater byte array");
        return {};
    }
    const auto offset = args.size() == 4 ? args[2].asInt() : 0;
    const auto count = args.size() == 4 ? args[3].asInt() : static_cast<int32_t>(bytes->length());
    if (offset < 0 || count < 0 || static_cast<size_t>(offset) > bytes->length() ||
        static_cast<size_t>(count) > bytes->length() - offset) {
        host.throwException("Ljava/lang/ArrayIndexOutOfBoundsException;", "Inflater byte range");
        return {};
    }
    if (name == "setInput") {
        self->input = bytes;
        self->offset = offset;
        self->remaining = count;
        return {};
    }
    Bytef empty = 0;
    auto* data = count ? reinterpret_cast<Bytef*>(bytes->bytes.data() + offset) : &empty;
    if (name == "setDictionary") {
        if (inflateSetDictionary(&stream, data, count) == Z_OK) self->dictionary = false;
        else host.throwException("Ljava/lang/IllegalArgumentException;", "Invalid inflate dictionary");
        return {};
    }
    // Keep only managed references across calls, never pointers into resizable array storage.
    stream.next_in = self->remaining ? reinterpret_cast<Bytef*>(self->input->bytes.data() + self->offset) : nullptr;
    stream.avail_in = self->remaining;
    stream.next_out = data;
    stream.avail_out = count;
    const int status = inflate(&stream, Z_NO_FLUSH);
    stream.next_in = stream.next_out = nullptr;
    const auto used = self->remaining - stream.avail_in;
    const auto written = count - stream.avail_out;
    self->offset += used;
    self->remaining = stream.avail_in;
    self->consumed += used;
    self->produced += written;
    if (status == Z_STREAM_END) self->finished = true;
    else if (status == Z_NEED_DICT) self->dictionary = true;
    else if (status == Z_MEM_ERROR) host.throwException("Ljava/lang/OutOfMemoryError;", "Inflater allocation");
    else if (status != Z_OK && status != Z_BUF_ERROR)
        host.throwException("Ljava/util/zip/DataFormatException;", "Invalid compressed data");
    return Value::makeInt(static_cast<int32_t>(written));
}

class JavaGzipInputStream final : public JavaObject {
public:
    JavaGzipInputStream() : JavaObject(kGzipInput) {}
    ~JavaGzipInputStream() override { end(); }

    void init(InterpreterHost& host, JavaObject* input, int32_t size) {
        if (active_) {
            host.throwException("Ljava/io/IOException;", "GZIP stream already initialized");
            return;
        }
        header_ = {};
        if (!input) {
            host.throwException("Ljava/lang/NullPointerException;", "GZIP input stream");
            return;
        }
        if (size <= 0) {
            host.throwException("Ljava/lang/IllegalArgumentException;", "GZIP buffer size");
            return;
        }
        source_ = input;
        // Capacity is an implementation detail. Bound the native and managed read buffers.
        compressed_.resize(std::min(size, 8192));
        transfer_ = host.newArray(ValueType::BYTE, compressed_.size());
        if (!transfer_ || inflateInit2(&stream_, 15 + 16) != Z_OK) {
            host.throwException("Ljava/io/IOException;", "GZIP initialization failed");
            return;
        }
        active_ = true;
        // Z_BLOCK stops immediately after a gzip header, making header errors
        // observable from the constructor without consuming decoded data.
        inflateGetHeader(&stream_, &header_);
        while (!header_.done) {
            if (!refill(host)) {
                if (!host.callFailed()) incomplete(host);
                break;
            }
            stream_.next_out = output_.data();
            stream_.avail_out = static_cast<uInt>(output_.size());
            if (inflate(&stream_, Z_BLOCK) != Z_OK) {
                malformed(host);
                break;
            }
        }
        if (host.callFailed()) {
            end();
            source_ = nullptr;
            transfer_ = nullptr;
        }
    }

    size_t read(InterpreterHost& host, size_t count) {
        if (position_ == length_ && count != 0 && !eof_) {
            position_ = length_ = 0;
            while (length_ == 0 && !eof_) {
                const bool input = refill(host);
                if (host.callFailed()) return 0;
                if (member_ended_) {
                    if (!input) {
                        eof_ = true;
                        break;
                    }
                    if (inflateReset(&stream_) != Z_OK) {
                        malformed(host);
                        break;
                    }
                    member_ended_ = false;
                }
                stream_.next_out = output_.data();
                stream_.avail_out = static_cast<uInt>(output_.size());
                const int status = inflate(&stream_, Z_NO_FLUSH);
                if (status == Z_STREAM_END) member_ended_ = true;
                else if (status == Z_BUF_ERROR && !input) {
                    // 输入已耗尽却没有更多输出：这是"流结束但未见到 Z_STREAM_END"的情形。
                    // 若此前已收到 Z_STREAM_END（member_ended_），属于正常尾部，不应报错；
                    // 只有从未结束过才判定为截断。
                    if (!member_ended_) incomplete(host);
                    else { eof_ = true; break; }
                }
                else if (status != Z_OK) malformed(host);
                if (host.callFailed()) return 0;
                length_ = output_.size() - stream_.avail_out;
            }
        }
        return std::min(count, length_ - position_);
    }

    unsigned char take() { return output_[position_++]; }

    bool ensureOpen(InterpreterHost& host) const {
        if (active_) return true;
        host.throwException("Ljava/io/IOException;", "GZIP stream is closed");
        return false;
    }

    bool eof() const { return eof_; }

    void close(InterpreterHost& host) {
        if (!active_) return;
        end();
        host.callMethod(source_->class_name, "close", "()V", {Value::makeObject(source_)});
        source_ = nullptr;
        transfer_ = nullptr;
    }

    bool traceReferences(HeapTracer& tracer) const override {
        traceObjectFields(tracer);
        tracer.visit(source_);
        tracer.visit(transfer_);
        return true;
    }

private:
    bool refill(InterpreterHost& host) {
        if (stream_.avail_in != 0) return true;
        const auto result = host.callMethod(source_->class_name, "read", "([BII)I",
            {Value::makeObject(source_), Value::makeArray(transfer_), Value::makeInt(0),
             Value::makeInt(static_cast<int32_t>(compressed_.size()))});
        // 底层源读到 EOF（-1）是正常终止条件。注意 InterpreterHost 没有清除失败的接口，
        // 因此这里必须"EOF 优先"：只要返回 -1 就当作正常结束，不再把 callFailed 当作错误，
        // 避免把"EOF"误报成"读失败"。
        if (result.asInt() == -1) return false;
        if (host.callFailed()) return false;
        const int32_t count = result.asInt();
        if (count <= 0 || static_cast<size_t>(count) > compressed_.size()) {
            host.throwException("Ljava/io/IOException;", "Invalid GZIP source read count");
            return false;
        }
        for (int32_t i = 0; i < count; ++i)
            compressed_[i] = static_cast<Bytef>(transfer_->get(i).asInt());
        stream_.next_in = compressed_.data();
        stream_.avail_in = static_cast<uInt>(count);
        return true;
    }

    void end() {
        if (active_) inflateEnd(&stream_);
        active_ = false;
    }

    static void incomplete(InterpreterHost& host) {
        host.throwException("Ljava/io/EOFException;", "Unexpected end of GZIP stream");
    }

    static void malformed(InterpreterHost& host) {
        host.throwException("Ljava/util/zip/ZipException;", "Invalid GZIP stream");
    }

    JavaObject* source_ = nullptr;
    JavaArray* transfer_ = nullptr;
    z_stream stream_{};
    gz_header header_{};
    std::vector<Bytef> compressed_;
    std::array<Bytef, 4096> output_{};
    size_t position_ = 0;
    size_t length_ = 0;
    bool active_ = false;
    bool member_ended_ = false;
    bool eof_ = false;
};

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
        const auto begin = input->bytes.begin() + offset;
        buffer->bytes.insert(buffer->bytes.end(), begin, begin + length);
        return Value();
    }
    std::vector<Bytef> bytes(length);
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<Bytef>(input->get(offset + i).asInt());
    if (!gzip->deflateBytes(bytes.data(), static_cast<uInt>(bytes.size()), Z_NO_FLUSH)) {
        host.throwException("Ljava/io/IOException;", "GZIP write failed");
    }
    return Value();
}

JavaGzipInputStream* gzipInputReceiver(InterpreterHost& host, const Value& value) {
    auto* receiver = dynamic_cast<JavaGzipInputStream*>(object(value));
    if (!receiver) host.throwException("Ljava/io/IOException;", "Unsupported GZIP receiver");
    return receiver;
}

} // namespace

bool createGzipStream(InterpreterHost& host, const std::string& class_name, Value& out) {
    if (class_name == kInflater) out = Value::makeObject(host.heap().create<JavaInflater>());
    else if (class_name == kZipInput) out = Value::makeObject(host.heap().create<JavaZipInput>());
    else if (class_name == kGzip) out = Value::makeObject(host.heap().create<JavaGzipOutputStream>());
    else if (class_name == kGzipInput) out = Value::makeObject(host.heap().create<JavaGzipInputStream>());
    else return false;
    return true;
}

void registerGzipBuiltins(BuiltinRegistry& registry) {
    for (const auto* sig : {"<init>(Ljava/io/InputStream;)V", "getNextEntry()Ljava/util/zip/ZipEntry;",
            "closeEntry()V", "read()I", "read([B)I", "read([BII)I", "available()I", "skip(J)J", "close()V"})
        registry.registerMethod(std::string(kZipInput) + "->" + sig, zipInputCall);
    for (const auto* sig : {"<init>()V", "<init>(Z)V", "end()V", "reset()V", "finished()Z", "needsInput()Z",
                            "needsDictionary()Z", "getRemaining()I", "getAdler()I", "getTotalIn()I", "getTotalOut()I",
                            "getBytesRead()J", "getBytesWritten()J", "setInput([B)V", "setInput([BII)V",
                            "setDictionary([B)V", "setDictionary([BII)V", "inflate([B)I", "inflate([BII)I"}) {
        registry.registerMethod(std::string(kInflater) + "->" + sig, inflaterCall);
    }
    const std::string crc = "Ljava/util/zip/CRC32;";
    const auto reset_crc = [](InterpreterHost&, const std::vector<Value>& args,
                              const std::string&, const std::string&) {
        object(args[0])->setField("crc", Value::makeLong(0));
        return Value();
    };
    registry.registerMethod(crc + "-><init>()V", reset_crc);
    registry.registerMethod(crc + "->reset()V", reset_crc);
    registry.registerMethod(crc + "->getValue()J",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            return Value::makeLong(object(args[0])->getField("crc").asLong());
        });
    const auto update_crc = [](InterpreterHost& host, const std::vector<Value>& args,
                               const std::string&, const std::string&) {
        auto* self = object(args[0]);
        auto value = static_cast<uLong>(self->getField("crc").asLong());
        if (args[1].type == ValueType::INT) {
            const Bytef byte = static_cast<Bytef>(args[1].asInt());
            value = ::crc32(value, &byte, 1);
        } else {
            const auto* bytes = dynamic_cast<JavaArray*>(object(args[1]));
            if (!bytes) {
                host.throwException("Ljava/lang/NullPointerException;", "CRC32 byte array");
                return Value();
            }
            const int32_t offset = args.size() == 4 ? args[2].asInt() : 0;
            const int32_t length = args.size() == 4 ? args[3].asInt() : static_cast<int32_t>(bytes->length());
            if (offset < 0 || length < 0 || static_cast<size_t>(offset) > bytes->length() ||
                static_cast<size_t>(length) > bytes->length() - offset) {
                host.throwException("Ljava/lang/ArrayIndexOutOfBoundsException;", "CRC32 byte range");
                return Value();
            }
            std::array<Bytef, 4096> block;
            for (int32_t done = 0; done < length;) {
                const auto count = std::min(length - done, static_cast<int32_t>(block.size()));
                for (int32_t i = 0; i < count; ++i) block[i] = static_cast<Bytef>(bytes->get(offset + done + i).asInt());
                value = ::crc32(value, block.data(), static_cast<uInt>(count));
                done += count;
            }
        }
        self->setField("crc", Value::makeLong(static_cast<int64_t>(value)));
        return Value();
    };
    for (const auto* signature : {"->update(I)V", "->update([B)V", "->update([BII)V"}) {
        registry.registerMethod(crc + signature, update_crc);
    }

    const std::string checked = "Ljava/util/zip/CheckedInputStream;";
    registry.registerMethod(checked + "-><init>(Ljava/io/InputStream;Ljava/util/zip/Checksum;)V",
        [](InterpreterHost&, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = object(args[0]);
            self->setField("in", args[1]);
            self->setField("checksum", args[2]);
            return Value();
        });
    const auto checked_read = [](InterpreterHost& host, const std::vector<Value>& args,
                                  const std::string&, const std::string&) {
        const auto* self = object(args[0]);
        const auto input = self->getField("in");
        const auto checksum = self->getField("checksum");
        const auto* stream = object(input);
        const auto* check = object(checksum);
        if (!stream || !check) {
            host.throwException("Ljava/lang/NullPointerException;", "CheckedInputStream source or checksum");
            return Value();
        }
        if (args.size() == 1) {
            const auto result = host.callMethod(stream->class_name, "read", "()I", {input});
            if (!host.callFailed() && result.asInt() >= 0)
                host.callMethod(check->class_name, "update", "(I)V", {checksum, result});
            return result;
        }
        const auto* buffer = dynamic_cast<const JavaArray*>(object(args[1]));
        if (!buffer) {
            host.throwException("Ljava/lang/NullPointerException;", "CheckedInputStream byte array");
            return Value();
        }
        const auto offset = args.size() == 4 ? args[2] : Value::makeInt(0);
        const auto length = args.size() == 4 ? args[3] : Value::makeInt(static_cast<int32_t>(buffer->length()));
        const auto result = host.callMethod(stream->class_name, "read", "([BII)I", {input, args[1], offset, length});
        if (!host.callFailed() && result.asInt() > 0)
            host.callMethod(check->class_name, "update", "([BII)V", {checksum, args[1], offset, result});
        return result;
    };
    for (const auto* signature : {"->read()I", "->read([B)I", "->read([BII)I"}) {
        registry.registerMethod(checked + signature, checked_read);
    }

    const std::string gzip_input = kGzipInput;
    const auto init = [](InterpreterHost& host, const std::vector<Value>& args,
                         const std::string&, const std::string&) {
        auto* self = gzipInputReceiver(host, args[0]);
        if (self) self->init(host, object(args[1]), args.size() == 3 ? args[2].asInt() : 512);
        return Value();
    };
    registry.registerMethod(gzip_input + "-><init>(Ljava/io/InputStream;)V", init);
    registry.registerMethod(gzip_input + "-><init>(Ljava/io/InputStream;I)V", init);
    registry.registerMethod(gzip_input + "->read()I",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = gzipInputReceiver(host, args[0]);
            if (!self || !self->ensureOpen(host)) return Value();
            return Value::makeInt(self->read(host, 1) ? self->take() : -1);
        });
    const auto read = [](InterpreterHost& host, const std::vector<Value>& args,
                         const std::string&, const std::string&) {
        auto* self = gzipInputReceiver(host, args[0]);
        if (!self || !self->ensureOpen(host)) return Value();
        auto* output = dynamic_cast<JavaArray*>(object(args[1]));
        if (!output) {
            host.throwException("Ljava/lang/NullPointerException;", "GZIP output buffer");
            return Value();
        }
        const auto offset = args.size() == 4 ? static_cast<size_t>(args[2].asInt()) : 0;
        const auto length = args.size() == 4 ? static_cast<size_t>(args[3].asInt()) : output->length();
        if (offset > output->length() || length > output->length() - offset) {
            host.throwException("Ljava/lang/IndexOutOfBoundsException;", "GZIP output buffer range");
            return Value();
        }
        if (!length) return Value::makeInt(0);
        const auto count = self->read(host, length);
        // 读到 0 时统一按 Java 的 -1 返回（上层会把 0 当作"有效但空"从而判为异常）。
        for (size_t i = 0; i < count; ++i)
            output->set(offset + i, Value::makeInt(static_cast<int8_t>(self->take())));
        if (count > 0) return Value::makeInt(static_cast<int32_t>(count));
        return Value::makeInt(-1);
    };
    registry.registerMethod(gzip_input + "->read([B)I", read);
    registry.registerMethod(gzip_input + "->read([BII)I", read);
    registry.registerMethod(gzip_input + "->available()I",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            auto* self = gzipInputReceiver(host, args[0]);
            if (!self || !self->ensureOpen(host)) return Value();
            return Value::makeInt(self->eof() ? 0 : 1);
        });
    registry.registerMethod(gzip_input + "->close()V",
        [](InterpreterHost& host, const std::vector<Value>& args, const std::string&, const std::string&) {
            if (auto* self = gzipInputReceiver(host, args[0])) self->close(host);
            return Value();
        });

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
    registry.registerMethod("Ljava/io/OutputStream;->flush()V",
        [](InterpreterHost&, const std::vector<Value>&, const std::string&, const std::string&) { return Value(); });
    registry.registerMethod("Ljava/io/OutputStream;->close()V", finish);
}

} // namespace tvbox
